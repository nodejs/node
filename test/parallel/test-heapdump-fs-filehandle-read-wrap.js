'use strict';

// Once a read has finished, the FileHandleReadWrap that is pooled for re-use
// may live longer than its FileHandle, so it must not point at it anymore.

const common = require('../common');
const {
  validateByRetainingPath,
  validateByRetainingPathFromNodes,
} = require('../common/heap');
const assert = require('assert');
const { openAsBlob } = require('fs');

(async () => {
  const blob = await openAsBlob(__filename);
  await blob.text();

  const name = 'Node / FileHandleReadWrap';
  const wraps = validateByRetainingPath(name, []);
  assert.strictEqual(wraps.length, 1);
  const handles = validateByRetainingPathFromNodes(wraps, name, [
    { edge_name: 'file_handle' },
  ], true);
  assert.strictEqual(handles.length, 0);
})().then(common.mustCall());
