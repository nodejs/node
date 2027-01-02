import test from 'node:test';
import { f } from './compiled.mjs';
test('a', () => { f(false); });
