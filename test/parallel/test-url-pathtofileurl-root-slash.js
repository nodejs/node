'use strict';

// path.resolve() keeps a trailing separator only for a root. pathToFileURL()
// puts that separator back for other directories. The separator has to be the
// one for the platform selected by options.windows, not the host path.sep.
// Otherwise "C:\" on a POSIX host becomes file:///C://, and "/" on a Windows
// host with { windows: false } becomes file:////.

require('../common');
const assert = require('node:assert');
const url = require('node:url');

assert.strictEqual(url.pathToFileURL('C:\\', { windows: true }).href, 'file:///C:/');
assert.strictEqual(url.pathToFileURL('C:/', { windows: true }).href, 'file:///C:/');
// win32.resolve('C:\\foo\\..\\') is 'C:\\'. The original trailing separator
// must not add a second slash on top of the root.
assert.strictEqual(url.pathToFileURL('C:\\foo\\..\\', { windows: true }).href, 'file:///C:/');

assert.strictEqual(url.pathToFileURL('/', { windows: false }).href, 'file:///');

// Non-root directories still keep exactly one trailing slash.
assert.strictEqual(url.pathToFileURL('C:\\dir\\', { windows: true }).href, 'file:///C:/dir/');
assert.strictEqual(url.pathToFileURL('/dir/', { windows: false }).href, 'file:///dir/');
