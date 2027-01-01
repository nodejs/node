// Flags: --experimental-vm-modules

'use strict';

const common = require('../common');
const assert = require('assert');
const vm = require('vm');

// https://github.com/nodejs/node/issues/66938
// A dependency can finish linking while another importer is still waiting
// for the linker. It reports "unlinked" until instantiate(), so link()
// must remember that it already linked that dependency during this call.

function createRegistry(context, sources) {
  const modules = new Map();
  return function lookup(specifier) {
    let module = modules.get(specifier);
    if (module === undefined) {
      module = new vm.SourceTextModule(sources(specifier), {
        identifier: specifier,
        context,
      });
      modules.set(specifier, module);
    }
    return module;
  };
}

async function linksSharedDependencyOnce() {
  const context = vm.createContext({});
  const lookup = createRegistry(context, (specifier) => {
    switch (specifier) {
      case 'entry':
        return 'import { alpha } from "alpha";\n' +
          'import { beta } from "beta";\n' +
          'import { gamma } from "gamma";\n' +
          'export default alpha + beta + gamma;';
      case 'alpha':
        return 'import { core } from "core"; export const alpha = core;';
      case 'beta':
        return 'import { core } from "core"; export const beta = core + 1;';
      case 'gamma':
        return 'import { core } from "core"; export const gamma = core + 2;';
      case 'core':
        return 'import { unit } from "unit"; export const core = unit;';
      case 'unit':
        return 'export const unit = 4;';
      default:
        throw new Error(`unexpected specifier ${specifier}`);
    }
  });

  const seen = [];
  const entry = lookup('entry');
  await entry.link(async (specifier, referrer) => {
    seen.push(`${referrer.identifier}>${specifier}`);
    // Hold beta until alpha and gamma have already linked core.
    if (specifier === 'beta') {
      await new Promise((resolve) => setImmediate(resolve));
    }
    return lookup(specifier);
  });
  await entry.evaluate();

  assert.strictEqual(entry.namespace.default, 15);
  assert.deepStrictEqual(seen, [
    'entry>alpha',
    'entry>beta',
    'entry>gamma',
    'alpha>core',
    'gamma>core',
    'core>unit',
    'beta>core',
  ]);
}

async function keepsFanOutLinkerCallsLinear() {
  const width = 30;
  const context = vm.createContext({});
  const lookup = createRegistry(context, (specifier) => {
    if (specifier === 'root') {
      let source = 'import { head } from "head";\n';
      for (let i = 0; i < width; i++) {
        source += `import { v${i} } from "client${i}";\n`;
      }
      source += 'export default head';
      for (let i = 0; i < width; i++) {
        source += ` + v${i}`;
      }
      return `${source};`;
    }
    if (specifier === 'head') {
      return 'import { next } from "seg0"; export const head = next;';
    }
    if (specifier.startsWith('seg')) {
      const index = Number(specifier.slice(3));
      if (index === width - 1) {
        return 'export const next = 1;';
      }
      return `import { next } from "seg${index + 1}"; export { next };`;
    }
    if (specifier.startsWith('client')) {
      const index = Number(specifier.slice(6));
      return `import { head } from "head"; export const v${index} = head;`;
    }
    throw new Error(`unexpected specifier ${specifier}`);
  });

  let calls = 0;
  const root = lookup('root');
  await root.link(async (specifier) => {
    calls++;
    if (specifier.startsWith('client')) {
      await new Promise((resolve) => setImmediate(resolve));
    }
    return lookup(specifier);
  });
  await root.evaluate();

  assert.strictEqual(root.namespace.default, width + 1);
  // Root requests head and each client, head walks the segment chain,
  // and each client requests head once.
  const segmentLinks = width - 1;
  assert.strictEqual(calls, (width + 1) + 1 + segmentLinks + width);
}

async function retriesLinkAfterFailedInstantiate() {
  const context = vm.createContext({});
  const lookup = createRegistry(context, (specifier) => {
    switch (specifier) {
      case 'owner':
        return 'import { y } from "branch"; import { x } from "base"; export default x + y;';
      case 'branch':
        return 'import { missing } from "base"; export const y = 2;';
      case 'base':
        return 'export const x = 1;';
      default:
        throw new Error(`unexpected specifier ${specifier}`);
    }
  });

  const owner = lookup('owner');
  const branch = lookup('branch');

  async function linkOwner() {
    const seen = [];
    await assert.rejects(owner.link(async (specifier, referrer) => {
      seen.push(`${referrer.identifier}>${specifier}`);
      return lookup(specifier);
    }), {
      message: "The requested module 'base' does not provide an export named 'missing'",
    });
    return seen;
  }

  const first = await linkOwner();
  assert.strictEqual(owner.status, 'unlinked');
  assert.strictEqual(branch.status, 'unlinked');
  assert.deepStrictEqual(first, ['owner>branch', 'owner>base', 'branch>base']);

  const second = await linkOwner();
  assert.strictEqual(owner.status, 'unlinked');
  assert.strictEqual(branch.status, 'unlinked');
  assert.deepStrictEqual(second, ['owner>branch', 'owner>base', 'branch>base']);
}

async function main() {
  await linksSharedDependencyOnce();
  await keepsFanOutLinkerCallsLinear();
  await retriesLinkAfterFailedInstantiate();
}

main().then(common.mustCall());
