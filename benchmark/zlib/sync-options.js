'use strict';
const common = require('../common.js');
const zlib = require('zlib');

// Small one-shot calls that only limit the output size or set zstd parameters.
const bench = common.createBenchmark(main, {
  method: ['inflateSync', 'zstdDecompressSync', 'zstdCompressSync'],
  options: ['none', 'maxOutputLength', 'params'],
  inputLen: [1024, 16 * 1024],
  n: [1e5],
}, {
  combinationFilter: ({ method, options }) =>
    options !== 'params' || method === 'zstdCompressSync',
});

function main({ n, method, options, inputLen }) {
  let input = Buffer.alloc(inputLen, JSON.stringify(process.versions));
  if (method === 'inflateSync')
    input = zlib.deflateSync(input);
  else if (method === 'zstdDecompressSync')
    input = zlib.zstdCompressSync(input);

  const opts = {
    none: undefined,
    maxOutputLength: { maxOutputLength: 2 * inputLen },
    params: { params: { [zlib.constants.ZSTD_c_compressionLevel]: 1 } },
  }[options];

  const fn = zlib[method];
  bench.start();
  for (let i = 0; i < n; i++)
    fn(input, opts);
  bench.end(n);
}
