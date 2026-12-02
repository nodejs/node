'use strict';

// Public entry point for tar archive support in `node:zlib`. The
// implementation is split across `internal/tar/`:
//
//   header         decoding of 512-byte header blocks
//   pax            pax extended header records
//   parser         TarParser, the push parser everything else is built on
//   decompress     compression detection and synchronous decompression
//   pool           recycled read and decompression buffers
//   source         feeding files, buffers, streams and iterables to a parser
//   entries        tarEntries(), the pull-based reader
//   paths          sanitizing of entry paths for extraction
//   unpack-common  what synchronous and asynchronous extraction share
//   unpack-sync    extractTarSync()
//   unpack         extractTar() and createTarExtractStream()
//   api            argument validation and wiring
//
// This barrel re-exports only the surface `lib/zlib.js` consumes.

const { TarEntry, TarParser } = require('internal/tar/parser');
const {
  createTarExtractStream,
  extractTar,
  extractTarSync,
  listTar,
  listTarSync,
  tarEntries,
} = require('internal/tar/api');

module.exports = {
  TarEntry,
  TarParser,
  createTarExtractStream,
  extractTar,
  extractTarSync,
  listTar,
  listTarSync,
  tarEntries,
};
