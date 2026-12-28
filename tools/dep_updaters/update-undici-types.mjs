// Generate the subset of Undici's declarations exposed by Node.js when
// updating Undici. A source build also works with just the shared bundle.
import { readFileSync, writeFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { fileURLToPath } from 'node:url';

const root = new URL('../../', import.meta.url);
const undici = new URL('deps/undici/src/', root);
const require = createRequire(import.meta.url);
const ts = require(require.resolve('typescript', {
  paths: [fileURLToPath(undici), fileURLToPath(new URL('tools/doc/', root))],
}));
const omitted = new Set([
  'ping', 'WebSocketCloseInfo', 'WebSocketError', 'WebSocketStream', 'WebSocketStreamOptions',
]);

// Keep the instance and constructor in type space. NodeJS.Fetch is not
// a runtime namespace. The corresponding globals are declared separately.
function splitClass(node) {
  const name = node.name.text;
  const bases = node.heritageClauses?.flatMap((clause) => clause.types.map((type) => type.getText()));
  const heritage = bases?.length ? ` extends ${bases.join(', ')}` : '';
  const instance = [];
  const statics = [`readonly prototype: ${name}`];
  let hasConstructor = false;
  for (const member of node.members) {
    if (ts.isConstructorDeclaration(member)) {
      const args = member.parameters.map((param) => param.getText()).join(', ');
      statics.push(`new (${args}): ${name}`);
      hasConstructor = true;
      continue;
    }
    const isStatic = member.modifiers?.some((mod) => mod.kind === ts.SyntaxKind.StaticKeyword);
    const text = member.getText().replace(/^(?:public |static )+/, '');
    (isStatic ? statics : instance).push(text);
  }
  if (!hasConstructor) statics.push(`new (): ${name}`);
  const body = `interface ${name}${heritage} {\n  ${instance.join('\n  ')}\n}`;
  if (name === 'BodyMixin') return body;
  return `${body}\ninterface ${name}Constructor {\n  ${statics.join('\n  ')}\n}`;
}

function declarations(file) {
  const source = readFileSync(new URL(`types/${file}.d.ts`, undici), 'utf8');
  const page = ts.createSourceFile(`${file}.d.ts`, source, ts.ScriptTarget.Latest, true);
  const entries = [];
  for (const node of page.statements) {
    if (ts.isImportDeclaration(node) || ts.isFunctionDeclaration(node)) continue;
    if (ts.isVariableStatement(node)) {
      for (const declaration of node.declarationList.declarations) {
        const name = declaration.name.text;
        if (omitted.has(name)) continue;
        if (!ts.isTypeLiteralNode(declaration.type)) throw new Error(`Unexpected constructor: ${name}`);
        entries.push(`interface ${name}Constructor ${declaration.type.getText()}`);
      }
    } else if (ts.isClassDeclaration(node)) {
      entries.push(splitClass(node));
    } else if (ts.isInterfaceDeclaration(node) || ts.isTypeAliasDeclaration(node)) {
      if (omitted.has(node.name.text)) continue;
      entries.push(node.getText().replace(/^(?:export\s+|declare\s+)+/, ''));
    } else {
      throw new Error(`Unexpected declaration in ${file}: ${node.getText()}`);
    }
  }
  return entries.join('\n\n');
}

const files = ['utility', 'header', 'fetch', 'formdata', 'patch', 'websocket', 'eventsource'];
const body = files.map(declarations).join('\n\n')
  .replaceAll('NodeJS.ArrayBufferView', 'ArrayBufferView')
  .replace(/\bReadableStream\b/g, 'globalThis.ReadableStream')
  .replace(/\bDispatcher\b/g, 'object')
  .replace(/^(?=\S| +\S)/gm, '  ');
const output = `// Generated from Undici by tools/dep_updaters/update-undici-types.mjs.
// See deps/undici/LICENSE.
declare namespace NodeJS.Fetch {
${body}
}
`;
writeFileSync(new URL('typings/undici.d.ts', root), output);
