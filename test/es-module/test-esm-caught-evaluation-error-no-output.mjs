import '../common/index.mjs';
import { spawnSyncAndAssert } from '../common/child_process.js';
import * as fixtures from '../common/fixtures.mjs';

const fixtureForImport = fixtures.fileURL('es-module-loaders',
                                          'throw-undefined.mjs');
const fixtureForRequire = fixtures.path('es-module-loaders',
                                        'throw-undefined.mjs');

spawnSyncAndAssert(process.execPath, [
  '--no-warnings',
  '--input-type=module',
  '--eval',
  `try { await import(${JSON.stringify(fixtureForImport.href)}) } catch {}`,
], {}, { stdout: '', stderr: '' });

spawnSyncAndAssert(process.execPath, [
  '--no-warnings',
  '--input-type=commonjs',
  '--eval',
  `try { require(${JSON.stringify(fixtureForRequire)}) } catch {}`,
], {}, { stdout: '', stderr: '' });
