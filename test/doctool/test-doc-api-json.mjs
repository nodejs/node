import * as common from '../common/index.mjs';

import assert from 'node:assert';
import { existsSync } from 'node:fs';
import fs from 'node:fs/promises';
import path from 'node:path';

// This tests that `make doc` generates the JSON documentation properly.
// Note that for this test to pass, `make doc` must be run first.

if (common.isWindows) {
  common.skip('`make doc` does not run on Windows');
}

const entryKeys = [
  'title',
  'stability',
  'added',
  'deprecated',
  'removed',
  'napiVersion',
  'changes',
  'description',
  'summary',
  'examples',
];

const documentKeys = new Set([
  '$schema',
  'id',
  'path',
  'type',
  'module',
  'introducedIn',
  'sourceLink',
  'children',
  ...entryKeys,
]);

const documentTypes = new Set(['module', 'misc', 'global']);

const nodeKeys = ['kind', 'id', 'name', 'scope', 'overloadOf', 'children', ...entryKeys];

// The further keys of a heading, by `kind`.
const kindKeys = {
  __proto__: null,
  section: [],
  class: ['extends'],
  constructor: ['signature'],
  method: ['signature'],
  staticMethod: ['signature'],
  property: ['type', 'default'],
  event: ['parameters'],
};

const isStringOrNull = (value) => value === null || typeof value === 'string';

function validateVersions(versions) {
  assert.ok(Array.isArray(versions));
  for (const version of versions) assert.strictEqual(typeof version, 'string');
}

function validateType(type) {
  if (type === null) return;
  assert.strictEqual(typeof type.text, 'string');
  assert.ok(Array.isArray(type.links));
  for (const link of type.links) {
    assert.strictEqual(typeof link.name, 'string');
    assert.strictEqual(typeof link.href, 'string');
    assert.strictEqual(type.text.slice(link.start, link.end), link.name);
  }
}

function validateParameter(parameter) {
  assert.strictEqual(typeof parameter.name, 'string');
  validateType(parameter.type);
  assert.strictEqual(typeof parameter.description, 'string');
  assert.ok(isStringOrNull(parameter.default));
  assert.strictEqual(typeof parameter.optional, 'boolean');
  assert.strictEqual(typeof parameter.rest, 'boolean');
  assert.ok(Array.isArray(parameter.properties));
  parameter.properties.forEach(validateParameter);
}

function validateSignature(signature) {
  assert.ok(Array.isArray(signature.parameters));
  signature.parameters.forEach(validateParameter);
  if (signature.returns !== null) {
    validateType(signature.returns.type);
    assert.strictEqual(typeof signature.returns.description, 'string');
  }
}

// Counts of `deprecated` and `removed` metadata found in the current file's
// JSON output. Reset for each file and compared against the Markdown source.
let numberOfDeprecatedSections = 0;
let numberOfRemovedAPIs = 0;
let totalDeprecatedSections = 0;
let totalRemovedAPIs = 0;

function validateEntry(entry) {
  assert.strictEqual(typeof entry.title, 'string');
  assert.ok(entry.title);

  if (entry.stability !== null) {
    assert.match(entry.stability.index, /^[0-5](\.[0-9])?$/);
    assert.strictEqual(typeof entry.stability.description, 'string');
  }

  validateVersions(entry.added);
  validateVersions(entry.deprecated);
  validateVersions(entry.removed);
  if (entry.deprecated.length) numberOfDeprecatedSections++;
  if (entry.removed.length) numberOfRemovedAPIs++;

  assert.ok(Array.isArray(entry.napiVersion));
  for (const napiVersion of entry.napiVersion) assert.ok(Number(napiVersion));

  assert.ok(Array.isArray(entry.changes));
  for (const change of entry.changes) {
    validateVersions(change.versions);
    assert.ok(isStringOrNull(change.prUrl));
    assert.ok(isStringOrNull(change.commit));
    assert.strictEqual(typeof change.description, 'string');
  }

  assert.strictEqual(typeof entry.description, 'string');
  assert.strictEqual(typeof entry.summary, 'string');

  assert.ok(Array.isArray(entry.examples));
  for (const example of entry.examples) {
    assert.ok(isStringOrNull(example.language));
    assert.ok(isStringOrNull(example.displayName));
    assert.strictEqual(typeof example.code, 'string');
  }
}

function validateNode(node, ids) {
  assert.ok(Object.hasOwn(kindKeys, node.kind), `Unknown kind: ${node.kind}`);
  assert.deepStrictEqual(
    new Set(Object.keys(node)),
    new Set([...nodeKeys, ...kindKeys[node.kind]]),
    `Unexpected keys in the ${node.kind} ${node.id}`,
  );

  assert.strictEqual(typeof node.id, 'string');
  assert.ok(!ids.has(node.id), `Duplicate id: ${node.id}`);
  ids.add(node.id);
  assert.strictEqual(typeof node.name, 'string');
  assert.ok(['module', 'global'].includes(node.scope));
  assert.ok(isStringOrNull(node.overloadOf));

  validateEntry(node);

  switch (node.kind) {
    case 'class':
      validateType(node.extends);
      break;
    case 'constructor':
    case 'method':
    case 'staticMethod':
      validateSignature(node.signature);
      break;
    case 'property':
      validateType(node.type);
      assert.ok(isStringOrNull(node.default));
      break;
    case 'event':
      assert.ok(Array.isArray(node.parameters));
      node.parameters.forEach(validateParameter);
      break;
  }

  validateChildren(node, ids);
}

function validateChildren(parent, ids) {
  assert.ok(Array.isArray(parent.children));
  for (const child of parent.children) validateNode(child, ids);
}

// Collects every node of a document, to resolve `overloadOf` against.
function* allNodes(parent) {
  for (const child of parent.children) {
    yield child;
    yield* allNodes(child);
  }
}

// Counts the YAML metadata blocks in a Markdown source file that declare
// `deprecated` or `removed`, so the JSON output can be checked against them.
const yamlBlockRe = /<!--\s*YAML\r?\n([\s\S]*?)-->/g;
function countSourceMeta(markdown) {
  let deprecated = 0;
  let removed = 0;
  for (const { 1: body } of markdown.matchAll(yamlBlockRe)) {
    if (/^\s*deprecated:/m.test(body)) deprecated++;
    if (/^\s*removed:/m.test(body)) removed++;
  }
  return { deprecated, removed };
}

const outDir = new URL('../../out/doc/api/', import.meta.url);
const documents = new Map();

for await (const dirent of await fs.opendir(outDir)) {
  if (!dirent.name.endsWith('.md')) continue;

  const name = dirent.name.slice(0, -3);
  const jsonPath = path.join(dirent.parentPath, `${name}.json`);
  const expectedSource = `doc/api/${dirent.name}`;
  if (dirent.name === 'formats.md') {
    assert.ok(!existsSync(jsonPath)); // TOML is disabled by default, so are its docs
    continue;
  }
  if (dirent.name === 'quic.md') {
    assert.ok(!existsSync(jsonPath)); // QUIC documentation is not public yet
    continue;
  }

  console.log('testing', jsonPath, 'based on', expectedSource);

  const fileContent = await fs.readFile(jsonPath, 'utf8');
  // A proxy to check if the file is human readable is to count if it contains
  // at least 3 line return.
  assert.strictEqual(fileContent.split('\n', 3).length, 3);

  const json = JSON.parse(fileContent);
  documents.set(name, json);

  assert.deepStrictEqual(new Set(Object.keys(json)), documentKeys);
  assert.match(json.$schema, /\/api-doc\/\d+\.\d+\.\d+\.json$/);
  assert.strictEqual(json.id, name);
  assert.strictEqual(json.path, `/${name}`);
  assert.ok(documentTypes.has(json.type), `Unknown type: ${json.type}`);
  assert.ok(isStringOrNull(json.module));
  assert.strictEqual(typeof json.introducedIn, 'string');
  if (json.sourceLink !== null) {
    assert.ok(existsSync(new URL(`../../${json.sourceLink.path}`, import.meta.url)),
              `${json.sourceLink.path} does not exist`);
  }

  numberOfDeprecatedSections = 0;
  numberOfRemovedAPIs = 0;
  validateEntry(json);
  const ids = new Set();
  validateChildren(json, ids);
  for (const node of allNodes(json)) {
    assert.ok(node.overloadOf === null || ids.has(node.overloadOf),
              `${node.id} is an overload of a missing ${node.overloadOf}`);
  }

  const markdown = await fs.readFile(
    new URL(`../../${expectedSource}`, import.meta.url), 'utf8');
  assert.deepStrictEqual(
    { deprecated: numberOfDeprecatedSections, removed: numberOfRemovedAPIs },
    countSourceMeta(markdown),
    `deprecated/removed metadata in ${jsonPath} does not match ${expectedSource}`,
  );
  totalDeprecatedSections += numberOfDeprecatedSections;
  totalRemovedAPIs += numberOfRemovedAPIs;
}

// Guard against the source scan and the JSON output both silently finding
// nothing (e.g. if the YAML metadata format changes).
assert.ok(documents.size > 0);
assert.ok(totalDeprecatedSections > 0);
assert.ok(totalRemovedAPIs > 0);

// `all.json` bundles every document.
const all = JSON.parse(await fs.readFile(new URL('all.json', outDir), 'utf8'));
assert.deepStrictEqual(Object.keys(all).sort(), ['$schema', 'documents']);
assert.match(all.$schema, /\/api-doc-all\/\d+\.\d+\.\d+\.json$/);
assert.strictEqual(all.documents.length, documents.size);
for (const document of all.documents) {
  assert.deepStrictEqual(document, documents.get(document.id));
}
