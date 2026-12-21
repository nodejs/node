import test from 'node:test';
import { f } from './compiled.mjs';
test('b', () => { f(true); });
