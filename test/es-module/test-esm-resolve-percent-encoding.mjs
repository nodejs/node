// A file must resolve to the same URL no matter how the specifier spells the
// characters that pathToFileURL() encodes but the URL parser leaves alone.
import '../common/index.mjs';
import tmpdir from '../common/tmpdir.js';
import assert from 'node:assert';
import { writeFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';

tmpdir.refresh();

const file = tmpdir.resolve('[id]~.mjs');
const importer = tmpdir.resolve('importer.mjs');
writeFileSync(file, 'export const { url } = import.meta;\n');
writeFileSync(importer, 'export * as ns from "./[id]~.mjs";\n');

const direct = await import(pathToFileURL(file));
const { ns: relative } = await import(pathToFileURL(importer));

assert.strictEqual(relative.url, pathToFileURL(file).href);
assert.strictEqual(relative, direct);
