# Zlib

<!--introduced_in=v0.10.0-->

> Stability: 2 - Stable

<!-- source_link=lib/zlib.js -->

The `node:zlib` module provides compression functionality implemented using
Gzip, Deflate/Inflate, Brotli, and Zstd.

To access it:

```mjs
import zlib from 'node:zlib';
```

```cjs
const zlib = require('node:zlib');
```

Compression and decompression are built around the Node.js [Streams API][].

Compressing or decompressing a stream (such as a file) can be accomplished by
piping the source stream through a `zlib` `Transform` stream into a destination
stream:

```mjs
import {
  createReadStream,
  createWriteStream,
} from 'node:fs';
import process from 'node:process';
import { createGzip } from 'node:zlib';
import { pipeline } from 'node:stream';

const gzip = createGzip();
const source = createReadStream('input.txt');
const destination = createWriteStream('input.txt.gz');

pipeline(source, gzip, destination, (err) => {
  if (err) {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  }
});
```

```cjs
const {
  createReadStream,
  createWriteStream,
} = require('node:fs');
const { createGzip } = require('node:zlib');
const { pipeline } = require('node:stream');

const gzip = createGzip();
const source = createReadStream('input.txt');
const destination = createWriteStream('input.txt.gz');

pipeline(source, gzip, destination, (err) => {
  if (err) {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  }
});
```

Or, using the promise `pipeline` API:

```mjs
import {
  createReadStream,
  createWriteStream,
} from 'node:fs';
import { createGzip } from 'node:zlib';
import { pipeline } from 'node:stream/promises';

async function do_gzip(input, output) {
  const gzip = createGzip();
  const source = createReadStream(input);
  const destination = createWriteStream(output);
  await pipeline(source, gzip, destination);
}

await do_gzip('input.txt', 'input.txt.gz');
```

```cjs
const {
  createReadStream,
  createWriteStream,
} = require('node:fs');
const { createGzip } = require('node:zlib');
const { pipeline } = require('node:stream/promises');

async function do_gzip(input, output) {
  const gzip = createGzip();
  const source = createReadStream(input);
  const destination = createWriteStream(output);
  await pipeline(source, gzip, destination);
}

do_gzip('input.txt', 'input.txt.gz')
  .catch((err) => {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  });
```

It is also possible to compress or decompress data in a single step:

```mjs
import process from 'node:process';
import { Buffer } from 'node:buffer';
import { deflate, unzip } from 'node:zlib';

const input = '.................................';
deflate(input, (err, buffer) => {
  if (err) {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  }
  console.log(buffer.toString('base64'));
});

const buffer = Buffer.from('eJzT0yMAAGTvBe8=', 'base64');
unzip(buffer, (err, buffer) => {
  if (err) {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  }
  console.log(buffer.toString());
});

// Or, Promisified

import { promisify } from 'node:util';
const do_unzip = promisify(unzip);

const unzippedBuffer = await do_unzip(buffer);
console.log(unzippedBuffer.toString());
```

```cjs
const { deflate, unzip } = require('node:zlib');

const input = '.................................';
deflate(input, (err, buffer) => {
  if (err) {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  }
  console.log(buffer.toString('base64'));
});

const buffer = Buffer.from('eJzT0yMAAGTvBe8=', 'base64');
unzip(buffer, (err, buffer) => {
  if (err) {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  }
  console.log(buffer.toString());
});

// Or, Promisified

const { promisify } = require('node:util');
const do_unzip = promisify(unzip);

do_unzip(buffer)
  .then((buf) => console.log(buf.toString()))
  .catch((err) => {
    console.error('An error occurred:', err);
    process.exitCode = 1;
  });
```

## Threadpool usage and performance considerations

All `zlib` APIs, except those that are explicitly synchronous, use the Node.js
internal threadpool. This can lead to surprising effects and performance
limitations in some applications.

Creating and using a large number of zlib objects simultaneously can cause
significant memory fragmentation.

```mjs
import zlib from 'node:zlib';
import { Buffer } from 'node:buffer';

const payload = Buffer.from('This is some data');

// WARNING: DO NOT DO THIS!
for (let i = 0; i < 30000; ++i) {
  zlib.deflate(payload, (err, buffer) => {});
}
```

```cjs
const zlib = require('node:zlib');

const payload = Buffer.from('This is some data');

// WARNING: DO NOT DO THIS!
for (let i = 0; i < 30000; ++i) {
  zlib.deflate(payload, (err, buffer) => {});
}
```

In the preceding example, 30,000 deflate instances are created concurrently.
Because of how some operating systems handle memory allocation and
deallocation, this may lead to significant memory fragmentation.

It is strongly recommended that the results of compression
operations be cached to avoid duplication of effort.

## Compressing HTTP requests and responses

The `node:zlib` module can be used to implement support for the `gzip`, `deflate`,
`br`, and `zstd` content-encoding mechanisms defined by
[HTTP](https://tools.ietf.org/html/rfc7230#section-4.2).

The HTTP [`Accept-Encoding`][] header is used within an HTTP request to identify
the compression encodings accepted by the client. The [`Content-Encoding`][]
header is used to identify the compression encodings actually applied to a
message.

The examples given below are drastically simplified to show the basic concept.
Using `zlib` encoding can be expensive, and the results ought to be cached.
See [Memory usage tuning][] for more information on the speed/memory/compression
tradeoffs involved in `zlib` usage.

```mjs
// Client request example
import fs from 'node:fs';
import zlib from 'node:zlib';
import http from 'node:http';
import process from 'node:process';
import { pipeline } from 'node:stream';

const request = http.get({ host: 'example.com',
                           path: '/',
                           port: 80,
                           headers: { 'Accept-Encoding': 'br,gzip,deflate,zstd' } });
request.on('response', (response) => {
  const output = fs.createWriteStream('example.com_index.html');

  const onError = (err) => {
    if (err) {
      console.error('An error occurred:', err);
      process.exitCode = 1;
    }
  };

  switch (response.headers['content-encoding']) {
    case 'br':
      pipeline(response, zlib.createBrotliDecompress(), output, onError);
      break;
    // Or, just use zlib.createUnzip() to handle both of the following cases:
    case 'gzip':
      pipeline(response, zlib.createGunzip(), output, onError);
      break;
    case 'deflate':
      pipeline(response, zlib.createInflate(), output, onError);
      break;
    case 'zstd':
      pipeline(response, zlib.createZstdDecompress(), output, onError);
      break;
    default:
      pipeline(response, output, onError);
      break;
  }
});
```

```cjs
// Client request example
const zlib = require('node:zlib');
const http = require('node:http');
const fs = require('node:fs');
const { pipeline } = require('node:stream');

const request = http.get({ host: 'example.com',
                           path: '/',
                           port: 80,
                           headers: { 'Accept-Encoding': 'br,gzip,deflate,zstd' } });
request.on('response', (response) => {
  const output = fs.createWriteStream('example.com_index.html');

  const onError = (err) => {
    if (err) {
      console.error('An error occurred:', err);
      process.exitCode = 1;
    }
  };

  switch (response.headers['content-encoding']) {
    case 'br':
      pipeline(response, zlib.createBrotliDecompress(), output, onError);
      break;
    // Or, just use zlib.createUnzip() to handle both of the following cases:
    case 'gzip':
      pipeline(response, zlib.createGunzip(), output, onError);
      break;
    case 'deflate':
      pipeline(response, zlib.createInflate(), output, onError);
      break;
    case 'zstd':
      pipeline(response, zlib.createZstdDecompress(), output, onError);
      break;
    default:
      pipeline(response, output, onError);
      break;
  }
});
```

```mjs
// server example
// Running a gzip operation on every request is quite expensive.
// It would be much more efficient to cache the compressed buffer.
import zlib from 'node:zlib';
import http from 'node:http';
import fs from 'node:fs';
import { pipeline } from 'node:stream';

http.createServer((request, response) => {
  const raw = fs.createReadStream('index.html');
  // Store both a compressed and an uncompressed version of the resource.
  response.setHeader('Vary', 'Accept-Encoding');
  const acceptEncoding = request.headers['accept-encoding'] || '';

  const onError = (err) => {
    if (err) {
      // If an error occurs, there's not much we can do because
      // the server has already sent the 200 response code and
      // some amount of data has already been sent to the client.
      // The best we can do is terminate the response immediately
      // and log the error.
      response.end();
      console.error('An error occurred:', err);
    }
  };

  // Note: This is not a conformant accept-encoding parser.
  // See https://www.w3.org/Protocols/rfc2616/rfc2616-sec14.html#sec14.3
  if (/\bdeflate\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'deflate' });
    pipeline(raw, zlib.createDeflate(), response, onError);
  } else if (/\bgzip\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'gzip' });
    pipeline(raw, zlib.createGzip(), response, onError);
  } else if (/\bbr\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'br' });
    pipeline(raw, zlib.createBrotliCompress(), response, onError);
  } else if (/\bzstd\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'zstd' });
    pipeline(raw, zlib.createZstdCompress(), response, onError);
  } else {
    response.writeHead(200, {});
    pipeline(raw, response, onError);
  }
}).listen(1337);
```

```cjs
// server example
// Running a gzip operation on every request is quite expensive.
// It would be much more efficient to cache the compressed buffer.
const zlib = require('node:zlib');
const http = require('node:http');
const fs = require('node:fs');
const { pipeline } = require('node:stream');

http.createServer((request, response) => {
  const raw = fs.createReadStream('index.html');
  // Store both a compressed and an uncompressed version of the resource.
  response.setHeader('Vary', 'Accept-Encoding');
  const acceptEncoding = request.headers['accept-encoding'] || '';

  const onError = (err) => {
    if (err) {
      // If an error occurs, there's not much we can do because
      // the server has already sent the 200 response code and
      // some amount of data has already been sent to the client.
      // The best we can do is terminate the response immediately
      // and log the error.
      response.end();
      console.error('An error occurred:', err);
    }
  };

  // Note: This is not a conformant accept-encoding parser.
  // See https://www.w3.org/Protocols/rfc2616/rfc2616-sec14.html#sec14.3
  if (/\bdeflate\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'deflate' });
    pipeline(raw, zlib.createDeflate(), response, onError);
  } else if (/\bgzip\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'gzip' });
    pipeline(raw, zlib.createGzip(), response, onError);
  } else if (/\bbr\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'br' });
    pipeline(raw, zlib.createBrotliCompress(), response, onError);
  } else if (/\bzstd\b/.test(acceptEncoding)) {
    response.writeHead(200, { 'Content-Encoding': 'zstd' });
    pipeline(raw, zlib.createZstdCompress(), response, onError);
  } else {
    response.writeHead(200, {});
    pipeline(raw, response, onError);
  }
}).listen(1337);
```

By default, the `zlib` methods will throw an error when decompressing
truncated data. However, if it is known that the data is incomplete, or
the desire is to inspect only the beginning of a compressed file, it is
possible to suppress the default error handling by changing the flushing
method that is used to decompress the last chunk of input data:

```js
// This is a truncated version of the buffer from the above examples
const buffer = Buffer.from('eJzT0yMA', 'base64');

zlib.unzip(
  buffer,
  // For Brotli, the equivalent is zlib.constants.BROTLI_OPERATION_FLUSH.
  // For Zstd, the equivalent is zlib.constants.ZSTD_e_flush.
  { finishFlush: zlib.constants.Z_SYNC_FLUSH },
  (err, buffer) => {
    if (err) {
      console.error('An error occurred:', err);
      process.exitCode = 1;
    }
    console.log(buffer.toString());
  });
```

This will not change the behavior in other error-throwing situations, e.g.
when the input data has an invalid format. Using this method, it will not be
possible to determine whether the input ended prematurely or lacks the
integrity checks, making it necessary to manually check that the
decompressed result is valid.

## Memory usage tuning

<!--type=misc-->

### For zlib-based streams

From `zlib/zconf.h`, modified for Node.js usage:

The memory requirements for deflate are (in bytes):

```js
(1 << (windowBits + 2)) + (1 << (memLevel + 9));
```

That is: 128K for `windowBits` = 15 + 128K for `memLevel` = 8
(default values) plus a few kilobytes for small objects.

For example, to reduce the default memory requirements from 256K to 128K, the
options should be set to:

```js
const options = { windowBits: 14, memLevel: 7 };
```

This will, however, generally degrade compression.

The memory requirements for inflate are (in bytes) `1 << windowBits`.
That is, 32K for `windowBits` = 15 (default value) plus a few kilobytes
for small objects.

This is in addition to a single internal output slab buffer of size
`chunkSize`, which defaults to 16K.

The speed of `zlib` compression is affected most dramatically by the
`level` setting. A higher level will result in better compression, but
will take longer to complete. A lower level will result in less
compression, but will be much faster.

In general, greater memory usage options will mean that Node.js has to make
fewer calls to `zlib` because it will be able to process more data on
each `write` operation. So, this is another factor that affects the
speed, at the cost of memory usage.

### For Brotli-based streams

There are equivalents to the zlib options for Brotli-based streams, although
these options have different ranges than the zlib ones:

* zlib's `level` option matches Brotli's `BROTLI_PARAM_QUALITY` option.
* zlib's `windowBits` option matches Brotli's `BROTLI_PARAM_LGWIN` option.

See [below][Brotli parameters] for more details on Brotli-specific options.

### For Zstd-based streams

> Stability: 1 - Experimental

There are equivalents to the zlib options for Zstd-based streams, although
these options have different ranges than the zlib ones:

* zlib's `level` option matches Zstd's `ZSTD_c_compressionLevel` option.
* zlib's `windowBits` option matches Zstd's `ZSTD_c_windowLog` option.

See [below][Zstd parameters] for more details on Zstd-specific options.

## Flushing

Calling [`.flush()`][] on a compression stream will make `zlib` return as much
output as currently possible. This may come at the cost of degraded compression
quality, but can be useful when data needs to be available as soon as possible.

In the following example, `flush()` is used to write a compressed partial
HTTP response to the client:

```mjs
import zlib from 'node:zlib';
import http from 'node:http';
import { pipeline } from 'node:stream';

http.createServer((request, response) => {
  // For the sake of simplicity, the Accept-Encoding checks are omitted.
  response.writeHead(200, { 'content-encoding': 'gzip' });
  const output = zlib.createGzip();
  let i;

  pipeline(output, response, (err) => {
    if (err) {
      // If an error occurs, there's not much we can do because
      // the server has already sent the 200 response code and
      // some amount of data has already been sent to the client.
      // The best we can do is terminate the response immediately
      // and log the error.
      clearInterval(i);
      response.end();
      console.error('An error occurred:', err);
    }
  });

  i = setInterval(() => {
    output.write(`The current time is ${Date()}\n`, () => {
      // The data has been passed to zlib, but the compression algorithm may
      // have decided to buffer the data for more efficient compression.
      // Calling .flush() will make the data available as soon as the client
      // is ready to receive it.
      output.flush();
    });
  }, 1000);
}).listen(1337);
```

```cjs
const zlib = require('node:zlib');
const http = require('node:http');
const { pipeline } = require('node:stream');

http.createServer((request, response) => {
  // For the sake of simplicity, the Accept-Encoding checks are omitted.
  response.writeHead(200, { 'content-encoding': 'gzip' });
  const output = zlib.createGzip();
  let i;

  pipeline(output, response, (err) => {
    if (err) {
      // If an error occurs, there's not much we can do because
      // the server has already sent the 200 response code and
      // some amount of data has already been sent to the client.
      // The best we can do is terminate the response immediately
      // and log the error.
      clearInterval(i);
      response.end();
      console.error('An error occurred:', err);
    }
  });

  i = setInterval(() => {
    output.write(`The current time is ${Date()}\n`, () => {
      // The data has been passed to zlib, but the compression algorithm may
      // have decided to buffer the data for more efficient compression.
      // Calling .flush() will make the data available as soon as the client
      // is ready to receive it.
      output.flush();
    });
  }, 1000);
}).listen(1337);
```

## Constants

<!-- YAML
added: v0.5.8
-->

<!--type=misc-->

### zlib constants

All of the constants defined in `zlib.h` are also defined on
`require('node:zlib').constants`. In the normal course of operations, it will
not be necessary to use these constants. They are documented so that their
presence is not surprising. This section is taken almost directly from the
[zlib documentation][].

Previously, the constants were available directly from `require('node:zlib')`,
for instance `zlib.Z_NO_FLUSH`. Accessing the constants directly from the module
is currently still possible but is deprecated.

Allowed flush values.

* `zlib.constants.Z_NO_FLUSH`
* `zlib.constants.Z_PARTIAL_FLUSH`
* `zlib.constants.Z_SYNC_FLUSH`
* `zlib.constants.Z_FULL_FLUSH`
* `zlib.constants.Z_FINISH`
* `zlib.constants.Z_BLOCK`

Return codes for the compression/decompression functions. Negative
values are errors, positive values are used for special but normal
events.

* `zlib.constants.Z_OK`
* `zlib.constants.Z_STREAM_END`
* `zlib.constants.Z_NEED_DICT`
* `zlib.constants.Z_ERRNO`
* `zlib.constants.Z_STREAM_ERROR`
* `zlib.constants.Z_DATA_ERROR`
* `zlib.constants.Z_MEM_ERROR`
* `zlib.constants.Z_BUF_ERROR`
* `zlib.constants.Z_VERSION_ERROR`

Compression levels.

* `zlib.constants.Z_NO_COMPRESSION`
* `zlib.constants.Z_BEST_SPEED`
* `zlib.constants.Z_BEST_COMPRESSION`
* `zlib.constants.Z_DEFAULT_COMPRESSION`

Compression strategy.

* `zlib.constants.Z_FILTERED`
* `zlib.constants.Z_HUFFMAN_ONLY`
* `zlib.constants.Z_RLE`
* `zlib.constants.Z_FIXED`
* `zlib.constants.Z_DEFAULT_STRATEGY`

### Brotli constants

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

There are several options and other constants available for Brotli-based
streams:

#### Flush operations

The following values are valid flush operations for Brotli-based streams:

* `zlib.constants.BROTLI_OPERATION_PROCESS` (default for all operations)
* `zlib.constants.BROTLI_OPERATION_FLUSH` (default when calling `.flush()`)
* `zlib.constants.BROTLI_OPERATION_FINISH` (default for the last chunk)
* `zlib.constants.BROTLI_OPERATION_EMIT_METADATA`
  * This particular operation may be hard to use in a Node.js context,
    as the streaming layer makes it hard to know which data will end up
    in this frame. Also, there is currently no way to consume this data through
    the Node.js API.

#### Compressor options

There are several options that can be set on Brotli encoders, affecting
compression efficiency and speed. Both the keys and the values can be accessed
as properties of the `zlib.constants` object.

The most important options are:

* `BROTLI_PARAM_MODE`
  * `BROTLI_MODE_GENERIC` (default)
  * `BROTLI_MODE_TEXT`, adjusted for UTF-8 text
  * `BROTLI_MODE_FONT`, adjusted for WOFF 2.0 fonts
* `BROTLI_PARAM_QUALITY`
  * Ranges from `BROTLI_MIN_QUALITY` to `BROTLI_MAX_QUALITY`,
    with a default of `BROTLI_DEFAULT_QUALITY`.
* `BROTLI_PARAM_SIZE_HINT`
  * Integer value representing the expected input size;
    defaults to `0` for an unknown input size.

The following flags can be set for advanced control over the compression
algorithm and memory usage tuning:

* `BROTLI_PARAM_LGWIN`
  * Ranges from `BROTLI_MIN_WINDOW_BITS` to `BROTLI_MAX_WINDOW_BITS`,
    with a default of `BROTLI_DEFAULT_WINDOW`, or up to
    `BROTLI_LARGE_MAX_WINDOW_BITS` if the `BROTLI_PARAM_LARGE_WINDOW` flag
    is set.
* `BROTLI_PARAM_LGBLOCK`
  * Ranges from `BROTLI_MIN_INPUT_BLOCK_BITS` to `BROTLI_MAX_INPUT_BLOCK_BITS`.
* `BROTLI_PARAM_DISABLE_LITERAL_CONTEXT_MODELING`
  * Boolean flag that decreases compression ratio in favour of
    decompression speed.
* `BROTLI_PARAM_LARGE_WINDOW`
  * Boolean flag enabling “Large Window Brotli” mode (not compatible with the
    Brotli format as standardized in [RFC 7932][]).
* `BROTLI_PARAM_NPOSTFIX`
  * Ranges from `0` to `BROTLI_MAX_NPOSTFIX`.
* `BROTLI_PARAM_NDIRECT`
  * Ranges from `0` to `15 << NPOSTFIX` in steps of `1 << NPOSTFIX`.

#### Decompressor options

These advanced options are available for controlling decompression:

* `BROTLI_DECODER_PARAM_DISABLE_RING_BUFFER_REALLOCATION`
  * Boolean flag that affects internal memory allocation patterns.
* `BROTLI_DECODER_PARAM_LARGE_WINDOW`
  * Boolean flag enabling “Large Window Brotli” mode (not compatible with the
    Brotli format as standardized in [RFC 7932][]).

### Zstd constants

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

There are several options and other constants available for Zstd-based
streams:

#### Flush operations

The following values are valid flush operations for Zstd-based streams:

* `zlib.constants.ZSTD_e_continue` (default for all operations)
* `zlib.constants.ZSTD_e_flush` (default when calling `.flush()`)
* `zlib.constants.ZSTD_e_end` (default for the last chunk)

#### Compressor options

There are several options that can be set on Zstd encoders, affecting
compression efficiency and speed. Both the keys and the values can be accessed
as properties of the `zlib.constants` object.

The most important options are:

* `ZSTD_c_compressionLevel`
  * Set compression parameters according to pre-defined cLevel table. Default
    level is ZSTD\_CLEVEL\_DEFAULT==3.
* `ZSTD_c_strategy`
  * Select the compression strategy.
  * Possible values are listed in the strategy options section below.

#### Strategy options

The following constants can be used as values for the `ZSTD_c_strategy`
parameter:

* `zlib.constants.ZSTD_fast`
* `zlib.constants.ZSTD_dfast`
* `zlib.constants.ZSTD_greedy`
* `zlib.constants.ZSTD_lazy`
* `zlib.constants.ZSTD_lazy2`
* `zlib.constants.ZSTD_btlazy2`
* `zlib.constants.ZSTD_btopt`
* `zlib.constants.ZSTD_btultra`
* `zlib.constants.ZSTD_btultra2`

Example:

```js
const stream = zlib.createZstdCompress({
  params: {
    [zlib.constants.ZSTD_c_strategy]: zlib.constants.ZSTD_btultra,
  },
});
```

#### Pledged Source Size

It's possible to specify the expected total size of the uncompressed input via
`opts.pledgedSrcSize`, which must be a non-negative safe integer. If the size
doesn't match at the end of the input, compression will fail with the code
`ZSTD_error_srcSize_wrong`.

[`zlib.zstdCompress()`][] defaults `opts.pledgedSrcSize` to the byte length of
its input.

#### Decompressor options

These advanced options are available for controlling decompression:

* `ZSTD_d_windowLogMax`
  * Select a size limit (in power of 2) beyond which the streaming API will
    refuse to allocate memory buffer in order to protect the host from
    unreasonable memory requirements.

## Class: `Options`

<!-- YAML
added: v0.11.1
changes:
  - version:
     - v26.5.0
     - v24.19.0
    pr-url: https://github.com/nodejs/node/pull/64023
    description: The `rejectGarbageAfterEnd` option was added.
  - version:
    - v14.5.0
    - v12.19.0
    pr-url: https://github.com/nodejs/node/pull/33516
    description: The `maxOutputLength` option is supported now.
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `dictionary` option can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `dictionary` option can be an `Uint8Array` now.
  - version: v5.11.0
    pr-url: https://github.com/nodejs/node/pull/6069
    description: The `finishFlush` option is supported now.
-->

<!--type=misc-->

Each zlib-based class takes an `options` object. No options are required.

Some options are only relevant when compressing and are
ignored by the decompression classes.

* `flush` {integer} **Default:** `zlib.constants.Z_NO_FLUSH`
* `finishFlush` {integer} **Default:** `zlib.constants.Z_FINISH`
* `chunkSize` {integer} **Default:** `16 * 1024`
* `windowBits` {integer}
* `level` {integer} (compression only)
* `memLevel` {integer} (compression only)
* `strategy` {integer} (compression only)
* `dictionary` {Buffer|TypedArray|DataView|ArrayBuffer} (deflate/inflate only,
  empty dictionary by default)
* `info` {boolean} (If `true`, returns an object with `buffer` and `engine`.)
* `maxOutputLength` {integer} Limits output size when using
  [convenience methods][]. On streaming instances created via
  `zlib.create*Decompress()`, this option bounds per-chunk internal buffer
  growth rather than cumulative stream output. **Default:**
  [`buffer.kMaxLength`][]
* `rejectGarbageAfterEnd` {boolean} If `true`, decompression fails when
  trailing input is detected after the end of the compressed stream. This
  includes unreadable bytes and, when decompressing gzip, additional gzip
  members following the first member. **Default:** `false`

See the [`deflateInit2` and `inflateInit2`][] documentation for more
information.

## Class: `BrotliOptions`

<!-- YAML
added: v11.7.0
changes:
  - version:
     - v26.5.0
     - v24.19.0
    pr-url: https://github.com/nodejs/node/pull/64023
    description: The `rejectGarbageAfterEnd` option was added.
  - version:
    - v14.5.0
    - v12.19.0
    pr-url: https://github.com/nodejs/node/pull/33516
    description: The `maxOutputLength` option is supported now.
-->

<!--type=misc-->

Each Brotli-based class takes an `options` object. All options are optional.

* `flush` {integer} **Default:** `zlib.constants.BROTLI_OPERATION_PROCESS`
* `finishFlush` {integer} **Default:** `zlib.constants.BROTLI_OPERATION_FINISH`
* `chunkSize` {integer} **Default:** `16 * 1024`
* `params` {Object} Key-value object containing indexed [Brotli parameters][].
* `maxOutputLength` {integer} Limits output size when using
  [convenience methods][]. On streaming instances created via
  `zlib.create*Decompress()`, this option bounds per-chunk internal buffer
  growth rather than cumulative stream output. **Default:**
  [`buffer.kMaxLength`][]
* `info` {boolean} If `true`, returns an object with `buffer` and `engine`. **Default:** `false`
* `rejectGarbageAfterEnd` {boolean} If `true`, decompression fails when
  input remains after the first complete compressed stream. **Default:** `false`

For example:

```js
const stream = zlib.createBrotliCompress({
  chunkSize: 32 * 1024,
  params: {
    [zlib.constants.BROTLI_PARAM_MODE]: zlib.constants.BROTLI_MODE_TEXT,
    [zlib.constants.BROTLI_PARAM_QUALITY]: 4,
    [zlib.constants.BROTLI_PARAM_SIZE_HINT]: fs.statSync(inputFile).size,
  },
});
```

## Class: `zlib.BrotliCompress`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* Extends: [`ZlibBase`][]

Compress data using the Brotli algorithm.

## Class: `zlib.BrotliDecompress`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* Extends: [`ZlibBase`][]

Decompress data using the Brotli algorithm.

## Class: `zlib.Deflate`

<!-- YAML
added: v0.5.8
-->

* Extends: [`ZlibBase`][]

Compress data using deflate.

## Class: `zlib.DeflateRaw`

<!-- YAML
added: v0.5.8
-->

* Extends: [`ZlibBase`][]

Compress data using deflate, and do not append a `zlib` header.

## Class: `zlib.Gunzip`

<!-- YAML
added: v0.5.8
changes:
  - version: v6.0.0
    pr-url: https://github.com/nodejs/node/pull/5883
    description: Trailing garbage at the end of the input stream will now
                 result in an `'error'` event.
  - version: v5.9.0
    pr-url: https://github.com/nodejs/node/pull/5120
    description: Multiple concatenated gzip file members are supported now.
  - version: v5.0.0
    pr-url: https://github.com/nodejs/node/pull/2595
    description: A truncated input stream will now result in an `'error'` event.
-->

* Extends: [`ZlibBase`][]

Decompress a gzip stream.

## Class: `zlib.Gzip`

<!-- YAML
added: v0.5.8
-->

* Extends: [`ZlibBase`][]

Compress data using gzip.

## Class: `zlib.Inflate`

<!-- YAML
added: v0.5.8
changes:
  - version: v5.0.0
    pr-url: https://github.com/nodejs/node/pull/2595
    description: A truncated input stream will now result in an `'error'` event.
-->

* Extends: [`ZlibBase`][]

Decompress a deflate stream.

## Class: `zlib.InflateRaw`

<!-- YAML
added: v0.5.8
changes:
  - version: v6.8.0
    pr-url: https://github.com/nodejs/node/pull/8512
    description: Custom dictionaries are now supported by `InflateRaw`.
  - version: v5.0.0
    pr-url: https://github.com/nodejs/node/pull/2595
    description: A truncated input stream will now result in an `'error'` event.
-->

* Extends: [`ZlibBase`][]

Decompress a raw deflate stream.

## Class: `zlib.TarEntry`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this class among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

An entry of a tar archive, as passed to the callbacks of [`zlib.TarParser`][],
[`zlib.listTar()`][] and [`zlib.extractTar()`][], and as yielded by
[`zlib.tarEntries()`][]. The static methods of this class create the entries
that [`zlib.createTarArchive()`][] writes.

The [v7][], [ustar][], [pax][] and [GNU][] formats are understood. Pax extended
headers and GNU long names are not entries of their own: they are already
applied to the entry that they describe.

Archives that tar implementations read differently from one another are read
as [node-tar][] reads them, so that an archive does not show different entries
to the two:

* A directory has no content, whatever its size field says, and a file whose
  path ends with `/` is a directory.
* Numeric header fields are read up to the first byte that is not an octal
  digit, after optional white space and a sign. A negative size is `0`.
* Of a GNU long name and a pax `path` for the same entry, the last one in the
  archive wins.
* A global pax header does not set the `path` of the entries that follow it.
* An entry without a path, a link without a link path, and any other entry
  with a link path are dropped, and reported as [`ERR_TAR_INVALID_ENTRY`][]
  warnings. What follows the header of a dropped entry is read as a header,
  and the extended headers that preceded it apply to the next entry.

### Static method: `zlib.TarEntry.create(path, data[, options])`

<!-- YAML
added: REPLACEME
-->

* `path` {string} The path of the entry within the archive. A trailing `/`
  makes a directory entry.
* `data` {Buffer|TypedArray|DataView|ArrayBuffer} The whole content of the
  entry. Must be empty when `path` names a directory.
* `options` {Object}
  * `mode` {integer} The permission bits. **Default:** `0o644` (`0o755` for
    directories).
  * `mtime` {Date} The modification time. It is written in whole seconds.
    **Default:** the current time.
  * `uid` {integer} The numeric user id of the owner. **Default:** `0`.
  * `gid` {integer} The numeric group id of the owner. **Default:** `0`.
  * `uname` {string} The user name of the owner. **Default:** `''`.
  * `gname` {string} The group name of the owner. **Default:** `''`.
* Returns: {TarEntry}

Creates the entry of a file or of a directory. There is no asynchronous work
to do, such as compressing the content, so there is no `Promise`-returning
variant.

The entry keeps a view of `data`, not a copy: do not change `data` before the
archive is written. An entry created this way can be written to more than one
archive.

### Static method: `zlib.TarEntry.createLink(path, target[, options])`

<!-- YAML
added: REPLACEME
-->

* `path` {string} The path of the entry within the archive.
* `target` {string} The path, within the archive, of the entry to link to.
* `options` {Object} See [`zlib.TarEntry.create()`][]. The default `mode` is
  `0o644`.
* Returns: {TarEntry}

Creates the entry of a hard link. The entry that `target` names must come
earlier in the archive, for the link to be created when the archive is
extracted.

### Static method: `zlib.TarEntry.createStream(path, source, options)`

<!-- YAML
added: REPLACEME
-->

* `path` {string} The path of the entry within the archive. Must not end with
  `/`.
* `source` {AsyncIterable|Iterable} Yields the content of the entry, as
  `Uint8Array` chunks.
* `options` {Object}
  * `size` {integer} The number of bytes that `source` yields. Required.
  * `mode`, `mtime`, `uid`, `gid`, `uname`, `gname`: see
    [`zlib.TarEntry.create()`][].
* Returns: {TarEntry}

Creates the entry of a file whose content is read from `source` when the
archive is written, without buffering it in memory. In a tar archive the size
of an entry is written before its content, so it must be known up front.
[`zlib.createTarArchive()`][] fails with an [`ERR_TAR_INVALID_ENTRY`][] error
when `source` yields more or fewer bytes than `size`.

`source` is read once: such an entry can be written to one archive only.
[`zlib.createTarArchiveSync()`][] accepts it only if `source` is a synchronous
`Iterable`.

Because `source` may hold an operating system resource (a file read stream,
say), the entry is disposable: its `Symbol.dispose` and `Symbol.asyncDispose`
methods destroy `source` if it was not read. An entry given to an archive is
disposed of by that archive (see [`zlib.createTarArchive()`][]); dispose of an
entry directly only when it was created but never given to one. Disposing of
any other kind of entry does nothing.

### Static method: `zlib.TarEntry.createSymlink(path, target[, options])`

<!-- YAML
added: REPLACEME
-->

* `path` {string} The path of the entry within the archive.
* `target` {string} The target of the symbolic link.
* `options` {Object} See [`zlib.TarEntry.create()`][]. The default `mode` is
  `0o777`.
* Returns: {TarEntry}

Creates the entry of a symbolic link. `target` is stored as is: when the
archive is read, treat it as untrusted.

### `tarEntry.atime`

<!-- YAML
added: REPLACEME
-->

* Type: {Date|null}

The access time of the entry, or `null` when the archive does not record it.
Only pax and GNU archives can.

### `tarEntry.body`

<!-- YAML
added: REPLACEME
-->

* Type: {Object|null}

The content of the entry. It is only set on the entries yielded by
[`zlib.tarEntries()`][], and is `null` everywhere else. The object is async
iterable, yielding {Buffer} chunks, and has the following members:

* `buffer()` Returns: {Promise} Fulfills with the whole content as a
  {Buffer}.
* `text([encoding])` Returns: {Promise} Fulfills with the whole content as a
  string, decoded with `encoding`. **Default:** `'utf8'`.
* `skip()` Returns: {Promise} Fulfills once the rest of the content has been
  skipped.

The content can be read only once: a second call to `buffer()` or `text()`, or
a second iteration, rejects with [`ERR_INVALID_STATE`][].

### `tarEntry.ctime`

<!-- YAML
added: REPLACEME
-->

* Type: {Date|null}

The status change time of the entry, or `null` when the archive does not
record it.

### `tarEntry.devmajor`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The major device number of a `'CharacterDevice'` or `'BlockDevice'` entry, and
`0` for any other type.

### `tarEntry.devminor`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The minor device number of a `'CharacterDevice'` or `'BlockDevice'` entry, and
`0` for any other type.

### `tarEntry.gid`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The numeric identifier of the group that owns the entry.

### `tarEntry.gname`

<!-- YAML
added: REPLACEME
-->

* Type: {string}

The name of the group that owns the entry, or `''`.

### `tarEntry.linkpath`

<!-- YAML
added: REPLACEME
-->

* Type: {string}

The target of a `'SymbolicLink'` or `'Link'` entry, and `''` for any other
type. The target of a `'Link'` (a hard link) is the path of another entry of
the archive.

### `tarEntry.mode`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The permission bits of the entry.

### `tarEntry.mtime`

<!-- YAML
added: REPLACEME
-->

* Type: {Date|null}

The modification time of the entry, or `null` when the archive holds a value
that a `Date` cannot represent.

### `tarEntry.offset`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The position of the header of the entry in the (uncompressed) archive, in
bytes. The content of the entry starts 512 bytes later.

### `tarEntry.path`

<!-- YAML
added: REPLACEME
-->

* Type: {string}

The path of the entry, exactly as the archive stores it: it may be absolute,
contain `..` components, or end with a `/`. Never use it to build a file system
path without checking it. [`zlib.extractTar()`][] does those checks.

### `tarEntry.pax`

<!-- YAML
added: REPLACEME
-->

* Type: {Object|null}

The pax extended header records that apply to the entry, global ones included,
as an object without `Object.prototype` in its prototype chain, whose values
are strings. `null` when there are none.

### `tarEntry.size`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The size of the content of the entry, in bytes.

### `tarEntry.type`

<!-- YAML
added: REPLACEME
-->

* Type: {string}

The type of the entry: `'File'`, `'Directory'`, `'SymbolicLink'`, `'Link'`
(a hard link), `'CharacterDevice'`, `'BlockDevice'`, `'FIFO'`,
`'ContiguousFile'`, one of the less common `'SolarisACL'`, `'GNUDumpDir'`,
`'Inode'`, `'ContinuationFile'`, `'OldGnuLongPath'`, `'SparseFile'` and
`'TapeVolumeHeader'`, or `'Unsupported'` for anything else.

### `tarEntry.uid`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The numeric identifier of the user that owns the entry.

### `tarEntry.uname`

<!-- YAML
added: REPLACEME
-->

* Type: {string}

The name of the user that owns the entry, or `''`.

## Class: `zlib.TarParser`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this class among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

The push parser that the rest of the tar archive API is built on. It does no
I/O, does not decompress, and creates no streams: it is fed chunks of an
uncompressed archive with [`tarParser.write()`][], and calls back
synchronously for what it finds in them.

```mjs
import { TarParser } from 'node:zlib';
import { readFileSync } from 'node:fs';

const parser = new TarParser({
  onentry(entry) {
    console.log(entry.path, entry.size);
    // Only the content of package.json is wanted.
    return entry.path === 'package/package.json';
  },
  ondata(chunk, entry) {
    console.log(chunk.toString());
  },
});
parser.write(readFileSync('package.tar'));
parser.end();
```

```cjs
const { TarParser } = require('node:zlib');
const { readFileSync } = require('node:fs');

const parser = new TarParser({
  onentry(entry) {
    console.log(entry.path, entry.size);
    // Only the content of package.json is wanted.
    return entry.path === 'package/package.json';
  },
  ondata(chunk, entry) {
    console.log(chunk.toString());
  },
});
parser.write(readFileSync('package.tar'));
parser.end();
```

### `new zlib.TarParser([options])`

<!-- YAML
added: REPLACEME
-->

* `options` {Object}
  * `onentry` {Function} Called with each {TarEntry}. Return `false` to skip
    the content of the entry.
  * `ondata` {Function} Called with a {Buffer} and the {TarEntry} it belongs
    to, for each part of the content of an entry that was not skipped. The
    buffer is a view of the chunk given to [`tarParser.write()`][]: copy it to
    keep it past the call if the chunk may be reused. Without this callback,
    the content of every entry is skipped.
  * `onentryend` {Function} Called with the {TarEntry}, after the last part of
    its content. It is not called for the entries that were skipped.
  * `onwarn` {Function} Called with an {Error} for each problem that the parser
    recovers from, such as a header with an invalid checksum
    ([`ERR_TAR_INVALID_ENTRY`][]).
  * `strict` {boolean} Throw those errors instead. **Default:** `false`.
  * `maxMetaSize` {integer} The largest pax extended header or GNU long name
    that is kept in memory, in bytes. Larger ones are skipped, with a warning.
    **Default:** `1048576` (1 MiB).

Errors thrown by the callbacks are thrown by [`tarParser.write()`][]. The
parser must not be used after it has thrown.

### `tarParser.done`

<!-- YAML
added: REPLACEME
-->

* Type: {boolean}

`true` once the end of the archive has been found: its end marker, or the end
of the input. What is written afterwards is ignored.

### `tarParser.end()`

<!-- YAML
added: REPLACEME
-->

Tells the parser that there is no more input. Throws
[`ERR_TAR_INVALID_ARCHIVE`][] if the archive is truncated. A missing end
marker, and missing padding after the last entry, are accepted.

### `tarParser.skip(n)`

<!-- YAML
added: REPLACEME
-->

* `n` {integer} A number of bytes, at most [`tarParser.skippable`][].

Tells the parser that the next `n` bytes of the archive will not be written,
because the source of the archive moved past them.

### `tarParser.skipBody()`

<!-- YAML
added: REPLACEME
-->

* Returns: {boolean} `false` if no content is being delivered.

Skips the rest of the content of the entry that is being delivered. `ondata`
and `onentryend` are not called for it anymore.

### `tarParser.skippable`

<!-- YAML
added: REPLACEME
-->

* Type: {number}

The number of bytes that the parser would ignore if they were written next:
what is left of the content of a skipped entry, and its padding. A source that
can seek, such as a file, can jump over them instead of reading them, and call
[`tarParser.skip()`][].

### `tarParser.write(chunk)`

<!-- YAML
added: REPLACEME
-->

* `chunk` {Buffer|TypedArray|DataView} The next part of the uncompressed
  archive, of any size.

Parses `chunk`, calling the callbacks. The parser copies what it needs to keep
between calls, so `chunk` can be reused once the call returns.

## Class: `zlib.Unzip`

<!-- YAML
added: v0.5.8
-->

* Extends: [`ZlibBase`][]

Decompress either a Gzip- or Deflate-compressed stream by auto-detecting
the header.

## Class: `zlib.ZipBuffer`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this class among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

An in-memory, **zero-copy** view over the entries of a ZIP archive already
held in a `Buffer`, `TypedArray`, `DataView`, or `ArrayBuffer`. Its set of
entries can be edited - entries added or removed - but, unlike [`ZipFile`][],
those edits are **not** written into the source buffer: a newly added entry is
held as a separate in-memory [`ZipEntry`][] (the passed buffer is a fixed-size
view with no room to append to), and removal just drops the entry from
`ZipBuffer`'s index. The original bytes are never modified.
[`zipBuffer.toBuffer()`][] serializes the current set of entries into a fresh
archive.

`ZipBuffer` does not copy the archive you hand it. It keeps a view onto that
memory and reads each entry's content lazily and directly from it, which is
what makes construction cheap regardless of archive size. The trade-off is
that you **must not modify or reuse** that memory - including the
`ArrayBuffer` backing a `TypedArray`/`DataView` - while the `ZipBuffer`, or
any [`ZipEntry`][] obtained from it, is still in use: a later read would
observe the change and may fail or return corrupt data. Pass a copy (for
example `Buffer.from(source)`) if the source might be mutated or reused.

`add()` and `toBuffer()` each have a `*Sync` counterpart
([`addSync()`][`zipBuffer.addSync()`], [`toBufferSync()`][`zipBuffer.toBufferSync()`])
that performs the same compression work synchronously. As with the
synchronous `node:fs` APIs, these block the Node.js event loop and further
JavaScript execution until the operation completes; use them only where
synchronous execution is appropriate (for example, short-lived scripts or
startup code), not in code that must stay responsive.

```mjs
import { ZipBuffer } from 'node:zlib';
import { readFileSync, writeFileSync } from 'node:fs';
import { Buffer } from 'node:buffer';

const zip = new ZipBuffer(readFileSync('archive.zip'));
for (const [name, entry] of zip) {
  console.log(name, entry.size);
}
await zip.add('hello.txt', Buffer.from('Hello, world!'));
zip.delete('unwanted.txt');
writeFileSync('archive.zip', await zip.toBuffer());
```

```cjs
const { ZipBuffer } = require('node:zlib');
const { readFileSync, writeFileSync } = require('node:fs');

async function main() {
  const zip = new ZipBuffer(readFileSync('archive.zip'));
  for (const [name, entry] of zip) {
    console.log(name, entry.size);
  }
  await zip.add('hello.txt', Buffer.from('Hello, world!'));
  zip.delete('unwanted.txt');
  writeFileSync('archive.zip', await zip.toBuffer());
}
main();
```

### `new zlib.ZipBuffer(buffer)`

<!-- YAML
added: v26.8.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer} A complete ZIP archive.

Parses the archive's central directory. Throws an [`ERR_ZIP_INVALID_ARCHIVE`][]
or [`ERR_ZIP_UNSUPPORTED_FEATURE`][] error if `buffer` is not a well-formed,
supported archive.

`buffer` is **not copied**: the `ZipBuffer` retains a zero-copy view of it (for
a `TypedArray`, `DataView`, or `ArrayBuffer`, of the underlying `ArrayBuffer`)
and reads entry content directly from it on demand. Do not mutate or reuse that
memory while the `ZipBuffer` or any entry read from it is still live; pass a
copy if it might change.

### `zipBuffer.add(filename, data[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive. A trailing `/`
  marks a directory entry.
* `data` {Buffer|TypedArray|DataView|ArrayBuffer} The entry's complete,
  uncompressed content.
* `options` {Object} See [`zlib.ZipEntry.create()`][].
* Returns: {Promise} Fulfilled with the created {ZipEntry}.

Equivalent to `zipBuffer.addEntry(await zlib.ZipEntry.create(filename, data,
options))`.

### `zipBuffer.addSync(filename, data[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive. A trailing `/`
  marks a directory entry.
* `data` {Buffer|TypedArray|DataView|ArrayBuffer} The entry's complete,
  uncompressed content.
* `options` {Object} See [`zlib.ZipEntry.createSync()`][].
* Returns: {ZipEntry} The created entry.

The synchronous version of [`zipBuffer.add()`][]. Equivalent to
`zipBuffer.addEntry(zlib.ZipEntry.createSync(filename, data, options))`.

### `zipBuffer.addEntry(entry)`

<!-- YAML
added: v26.8.0
-->

* `entry` {ZipEntry}
* Returns: {ZipEntry} `entry`.

Adds an already-built entry, keyed by its own [`zipEntry.name`][]. Replaces
any existing entry of that name.

### `zipBuffer.clear()`

<!-- YAML
added: v26.8.0
-->

Removes every entry.

### `zipBuffer.comment`

<!-- YAML
added: v26.8.0
-->

* Type: {string}

The archive-level comment, preserved byte-for-byte across
[`zipBuffer.toBuffer()`][] calls unless overridden. The bytes are decoded as
UTF-8 when they are valid UTF-8 and as CP437 otherwise (the field carries no
encoding flag of its own).

### `zipBuffer.delete(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {boolean} `true` if an entry named `name` existed and was removed.

### `zipBuffer.entries()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of `[name, entry]` pairs, where `entry` is a
  [`ZipEntry`][].

### `zipBuffer.forEach(callback[, thisArg])`

<!-- YAML
added: v26.8.0
-->

* `callback` {Function}
* `thisArg` {any}

Calls `callback` once for each entry, in the order the archive lists them.

### `zipBuffer.get(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {ZipEntry}

Throws [`ERR_ZIP_ENTRY_NOT_FOUND`][] if the archive has no entry named `name`.

### `zipBuffer.has(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {boolean}

### `zipBuffer.keys()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of entry names.

### `zipBuffer.size`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

The number of entries in the archive.

### `zipBuffer.toBuffer([options])`

<!-- YAML
added: v26.8.0
-->

* `options` {string|Object} An archive comment, as a shorthand for
  `{ comment: options }`.
  * `comment` {string} An archive comment. **Default:** [`zipBuffer.comment`][].
  * `baseOffset` {number} Shifts every offset the archive records by this
    many bytes, so the serialized archive is self-describing even when it is
    written somewhere other than the start of its eventual file - for example,
    after `baseOffset` bytes of other content already written to the same
    output. **Default:** `0`.
* Returns: {Promise} Fulfilled with a {Buffer} containing the serialized
  archive.

Serializes the current set of entries - in the order they were added or
read - into a fresh archive, switching to Zip64 structures automatically as
needed (see [`zlib.createZipArchive()`][]).

### `zipBuffer.toBufferSync([options])`

<!-- YAML
added: v26.8.0
-->

* `options` {string|Object} See [`zipBuffer.toBuffer()`][].
* Returns: {Buffer} The serialized archive.

The synchronous version of [`zipBuffer.toBuffer()`][] (see
[`zlib.createZipArchiveSync()`][]).

### `zipBuffer.values()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of [`ZipEntry`][].

### `zipBuffer.writable`

<!-- YAML
added: v26.8.0
-->

* Type: {boolean}

Always `true`.

## Class: `zlib.ZipEntry`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this class among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

A single file or directory inside a ZIP archive. Instances are produced by
[`ZipBuffer`][] and [`ZipFile`][], or created directly for writing with
`ZipEntry.create()`/`ZipEntry.createStream()`.

`create()` and `content()` each have a `*Sync` counterpart (the streaming
`contentIterator()` does not). As with the synchronous `node:fs` APIs, these
block the
Node.js event loop and further JavaScript execution until the operation
(including any deflate/inflate pass) completes; use them only where
synchronous execution is appropriate (for example, short-lived scripts or
startup code), not in code that must stay responsive.

### Static method: `zlib.ZipEntry.create(filename, data[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive. A trailing `/`
  marks a directory entry.
* `data` {Buffer|TypedArray|DataView|ArrayBuffer} The entry's complete,
  uncompressed content. Must be empty when `filename` names a directory.
* `options` {Object}
  * `comment` {string} An entry comment.
  * `mode` {integer} Unix permission bits. **Default:** `0o644` (`0o755` for
    directories).
  * `modified` {Date} The entry's modification time. **Default:** the
    current time.
  * `method` {string} One of `'deflate'`, `'store'`, or `'zstd'`. **Default:**
    `'deflate'`, except for directories and empty content, which are always
    stored.
* Returns: {Promise} Fulfilled with a {ZipEntry}.

Compresses `data` (unless `method` is `'store'`, or compression would not
reduce its size) and computes its CRC-32.

When the entry ends up stored uncompressed (because `method` is `'store'`,
or because compression would not reduce the size), the entry retains a
zero-copy view of `data` rather than a copy, and its CRC-32 has already been
recorded. Do not mutate `data` after creating the entry; pass a copy if it
might change.

The MS-DOS date/time fields ZIP uses for `modified` have 2-second resolution
and no time zone. When `modified` does not fall on a whole 2-second
boundary, an Info-ZIP extended-timestamp extra field is written as well,
recording the whole (UTC) second so the time round-trips more precisely (see
[`zipEntry.modified`][]). This applies to every entry-creation path.

### Static method: `zlib.ZipEntry.createStream(filename, source[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive. Must not end
  in `/`.
* `source` {AsyncIterable} Yields the entry's uncompressed content as
  `Uint8Array` chunks.
* `options` {Object}
  * `comment` {string} An entry comment.
  * `mode` {integer} Unix permission bits. **Default:** `0o644`.
  * `modified` {Date} The entry's modification time. **Default:** the
    current time.
  * `method` {string} One of `'deflate'`, `'store'`, or `'zstd'`. **Default:**
    `'deflate'`.
* Returns: {ZipEntry}

Creates an entry whose content is compressed on the fly as it is serialized
by [`zlib.createZipArchive()`][], without buffering `source` in memory. Its
`size`, `compressedSize`, and `crc32` only become available once
serialization has finished. There is no synchronous counterpart: streaming
entries only make sense with an asynchronous, incrementally-produced
`source`.

`source` is drained exactly once, during serialization. Until that happens
the entry has no readable content, so [`zipEntry.content()`][],
[`zipEntry.contentSync()`][], and [`zipEntry.contentIterator()`][] throw
[`ERR_INVALID_STATE`][]. If the entry is serialized by adding it to a writable
[`ZipFile`][] with [`zipFile.addEntry()`][] (or `addEntrySync()`), it is then
**promoted in place** to a file-backed entry pointing at the copy just written,
so it becomes readable (and can be serialized again) for as long as that
`ZipFile` stays open. Serializing it any other way (for example directly
through [`zlib.createZipArchive()`][]) leaves it spent and unreadable.

Because `source` may hold an operating-system resource (a file read stream,
say), a streaming entry is disposable: its `Symbol.dispose` and
`Symbol.asyncDispose` methods destroy `source` if it has not been consumed.
An entry passed to an archive is disposed by that archive (see
[`zlib.createZipArchive()`][]); dispose an entry directly only when it was
built but never handed to one. Disposal is a no-op for non-streaming entries -
in particular a file-backed entry never closes the [`ZipFile`][] descriptor it
borrows.

### Static method: `zlib.ZipEntry.createSymlink(filename, target[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive.
* `target` {string} The symbolic link's target path.
* `options` {Object}
  * `comment` {string} An entry comment.
  * `mode` {integer} Unix permission bits. **Default:** `0o777`.
  * `modified` {Date} The entry's modification time. **Default:** the current
    time.
* Returns: {ZipEntry}

Creates a symbolic-link entry: a stored entry whose content is `target` and
whose Unix mode type bits mark it as a symlink, so [`zipEntry.isSymlink`][] is
`true` when it is read back. Extraction tools that honor symlink entries
recreate the link; treat `target` as untrusted (see [`zipEntry.name`][] on
path safety).

### Static method: `zlib.ZipEntry.createSync(filename, data[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive. A trailing `/`
  marks a directory entry.
* `data` {Buffer|TypedArray|DataView|ArrayBuffer} The entry's complete,
  uncompressed content. Must be empty when `filename` names a directory.
* `options` {Object} See [`zlib.ZipEntry.create()`][].
* Returns: {ZipEntry}

The synchronous version of [`zlib.ZipEntry.create()`][].

### Static method: `zlib.ZipEntry.read(buffer)`

<!-- YAML
added: v26.8.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer} A complete ZIP archive.
* Returns: {Iterator} of {ZipEntry}.

Parses every entry out of `buffer` directly, without indexing it into a
[`ZipBuffer`][]. Like [`ZipBuffer`][], the yielded entries hold zero-copy views
of `buffer` rather than copies of their content, so the same rule applies: do
not mutate or reuse `buffer` while any of them is still in use.

### `zipEntry.comment`

<!-- YAML
added: v26.8.0
-->

* Type: {string}

### `zipEntry.compressed`

<!-- YAML
added: v26.8.0
-->

* Type: {boolean}

`true` if the entry's content is stored in compressed form (any compression
method, currently deflate or Zstandard); `false` if it is stored
uncompressed.

### `zipEntry.compressedSize`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

### `zipEntry.content([options])`

<!-- YAML
added: v26.8.0
-->

* `options` {Object}
  * `verify` {boolean} Verify the entry's CRC-32 checksum. **Default:** `true`.
  * `maxSize` {number} Reject content declaring more than this many
    uncompressed bytes, before allocating anything. **Default:**
    [`zlib.getMaxZipContentSize()`][].
* Returns: {Promise} Fulfilled with a {Buffer} containing the entry's
  decompressed content. The buffer is a fresh copy that shares no memory
  with the archive or with data the entry was created from.

Throws an [`ERR_ZIP_ENTRY_TOO_LARGE`][] error if the entry's declared size
exceeds `maxSize`, an [`ERR_ZIP_ENTRY_CORRUPT`][] error if the content fails
CRC-32 verification or does not match its declared size, and an
[`ERR_INVALID_STATE`][] error for a streaming entry
([`zlib.ZipEntry.createStream()`][]) whose content is not yet available (see
that method for when a streaming entry becomes readable).

### `zipEntry.contentSync([options])`

<!-- YAML
added: v26.8.0
-->

* `options` {Object} See [`zipEntry.content()`][].
* Returns: {Buffer} The entry's decompressed content.

The synchronous version of [`zipEntry.content()`][].

### `zipEntry.contentIterator([options])`

<!-- YAML
added: v26.8.0
-->

* `options` {Object}
  * `verify` {boolean} Verify the entry's CRC-32 checksum. **Default:** `true`.
  * `maxSize` {number} Reject content declaring more than this many
    uncompressed bytes, before decompressing anything. **Default:** no limit.
* Returns: {AsyncIterator} of {Buffer} chunks of the entry's decompressed
  content.

Unlike [`zipEntry.content()`][], this does not buffer the whole member in
memory. For a file-backed entry (one returned by [`zipFile.get()`][]) the
compressed bytes are read from disk as the iterator is consumed and nothing is
retained; the entry is valid only while its `ZipFile` is open.

Because streaming is the bounded-memory path for arbitrarily large members, it
is **not** capped by [`zlib.getMaxZipContentSize()`][] the way
[`zipEntry.content()`][] is - that default guards a single large allocation,
which streaming never makes. Output is still bounded per chunk to the declared
uncompressed size; pass `maxSize` to impose an explicit ceiling.

For an in-memory entry stored without compression, the yielded chunks are
zero-copy views of the entry's retained content; do not mutate them.

The yielded chunks are **provisional until the iterator completes**. CRC-32
verification (and the final declared-size check) can only run once every byte
has been read, so a corrupt or truncated entry is reported by the iterator
throwing _after_ the last chunk, not before the first. Each chunk is still
bounded so the total never exceeds the declared size or `maxSize`, but a
consumer that must not act on unverified bytes should buffer them (or use
[`zipEntry.content()`][], which verifies before returning anything) rather than
processing chunks as they arrive.

### `zipEntry.crc32`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

### `zipEntry.flags`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

The entry's raw general-purpose bit flag.

### `zipEntry.isDirectory`

<!-- YAML
added: v26.8.0
-->

* Type: {boolean}

`true` if the entry is a directory (its name ends with `/`).

### `zipEntry.isFile`

<!-- YAML
added: v26.8.0
-->

* Type: {boolean}

`true` if the entry is a regular file — that is, neither a directory nor a
symbolic link.

### `zipEntry.isSymlink`

<!-- YAML
added: v26.8.0
-->

* Type: {boolean}

`true` if the entry is a symbolic link (its Unix mode type bits are
`S_IFLNK`); its content is the link target. Always `false` for archives not
written on a Unix-like system. When extracting, treat a symlink's target as
untrusted — see [`zipEntry.name`][] on path safety.

### `zipEntry.mode`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

The entry's Unix mode permission bits, including the setuid, setgid, and
sticky bits (the low 12 bits, `0o7777`), or `0` if the archive was not written
on a Unix-like system. The file-type bits are not included here; use
[`zipEntry.isDirectory`][] / [`zipEntry.isSymlink`][] for the type.

### `zipEntry.modified`

<!-- YAML
added: v26.8.0
-->

* Type: {Date}

The entry's last-modification time. When the archive carries a higher-fidelity
timestamp in an extra field — an NTFS (`0x000a`), Info-ZIP extended (`0x5455`),
or Info-ZIP Unix (`0x5855`) field, as most modern tools write — that absolute
(UTC) time is used; otherwise the coarse, local-time MS-DOS date/time field
(2-second resolution) is used.

Some tools store their high-fidelity timestamp only in the local file header,
so on a file-backed entry (one returned by [`zipFile.get()`][]) the first read
of this property may perform a small synchronous positioned disk read to
resolve that header. If that read fails, the value silently falls back to the
central-directory data.

### `zipEntry.method`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

The entry's raw compression method: `0` for stored, `8` for deflate, `93`
for Zstandard.

### `zipEntry.name`

<!-- YAML
added: v26.8.0
-->

* Type: {string}

The entry's name, decoded from the central directory, which is treated as
authoritative — a local file header that disagrees is ignored, so a
mismatched-header ("ZIP-confusion") archive cannot make `name` disagree with
what is read. The bytes are decoded from a valid Info-ZIP Unicode Path extra
field (`0x7075`) when one is present; otherwise as UTF-8 when the
language-encoding flag (general-purpose bit 11) is set **or the bytes are
valid UTF-8** (plenty of tools wrote UTF-8 names without ever setting the
flag); and as CP437 — the historical default — only when they are not.
See [`zipEntry.nameBuffer`][] for the raw bytes.

The name is returned **verbatim**: it is never normalized, and a name
containing `..`, a leading `/`, a drive letter, or backslashes is neither
rewritten nor rejected. A `ZipFile`/`ZipBuffer` never writes to disk, so
guarding against path traversal ("Zip Slip") when extracting is the caller's
responsibility.

### `zipEntry.nameBuffer`

<!-- YAML
added: v26.8.0
-->

* Type: {Buffer}

The entry's raw name bytes, before any character decoding. Useful when the
archive's names are in an encoding other than UTF-8 or CP437 and the caller
wants to decode them itself.

### `zipEntry.rawContent([options])`

<!-- YAML
added: v26.8.0
-->

* `options` {Object}
  * `maxSize` {number} Reject content with more than this many compressed
    bytes, before allocating anything. **Default:**
    [`zlib.getMaxZipContentSize()`][].
* Returns: {Promise} Fulfilled with a {Buffer} containing the entry's raw
  content: the bytes as stored in the archive, still compressed if
  [`zipEntry.compressed`][] is `true`. The buffer is a fresh copy that shares
  no memory with the archive or with data the entry was created from.

The content is neither decompressed nor checked against
[`zipEntry.crc32`][], which covers the uncompressed bytes.

Throws an [`ERR_ZIP_ENTRY_TOO_LARGE`][] error if the entry's compressed size
exceeds `maxSize`, and an [`ERR_INVALID_STATE`][] error for a streaming entry
([`zlib.ZipEntry.createStream()`][]) whose content is not yet available.

### `zipEntry.rawContentSync([options])`

<!-- YAML
added:
 - v27.0.0-alpha.0.0.0
 - v26.14.0
-->

* `options` {Object} See [`zipEntry.rawContent()`][].
* Returns: {Buffer} The entry's raw content.

The synchronous version of [`zipEntry.rawContent()`][].

### `zipEntry.rawContentIterator([options])`

<!-- YAML
added:
 - v27.0.0-alpha.0.0.0
 - v26.14.0
-->

* `options` {Object}
  * `maxSize` {number} Reject content with more than this many compressed
    bytes, before reading anything. **Default:** no limit.
* Returns: {AsyncIterator} of {Buffer} chunks of the entry's raw content.

Unlike [`zipEntry.rawContent()`][], this does not buffer the whole member in
memory. For a file-backed entry (one returned by [`zipFile.get()`][]) the
bytes are read from disk as the iterator is consumed and nothing is retained;
the entry is valid only while its `ZipFile` is open. For an in-memory entry,
the yielded chunk is a zero-copy view of the entry's retained content; do not
mutate it.

### `zipEntry.size`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

The entry's uncompressed size, in bytes.

## Class: `zlib.ZipFile`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this class among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

A random-access view over the entries of a ZIP archive on disk. Only the
archive's tail and central directory are read up front; member content is
read from disk lazily, on demand. Writable when opened with
`{ writable: true }`: [`zipFile.addEntry()`][]/[`zipFile.add()`][] append the
new member's data where the central directory used to be, then rewrite the
central directory immediately after it; [`zipFile.delete()`][] just rewrites
the central directory. Both mean the file is altered as soon as the method's
returned `Promise` fulfills. Deleted or replaced members are left behind as
dead space; [`zipFile.compact()`][] produces a stream with none.

These in-place edits are **not crash-atomic**. Rewriting the central directory
happens in place, so a write that fails partway - the disk fills, the device
disconnects, the process is killed - can leave the archive on disk with a
partial or missing central directory, i.e. unreadable, even though the member
data before it is intact. The rejected call surfaces the underlying error and
the `ZipFile` object is left usable (its in-memory view is not discarded, so a
caller can attempt recovery - for example re-writing the entries elsewhere with
[`zipFile.compact()`][]), but that in-memory view may no longer match the bytes
on disk. Write to a copy, or `compact()` into a fresh file, when durability
across a failure matters.

Every method has a `*Sync` counterpart. As with the synchronous `node:fs`
APIs, these block the Node.js event loop and further JavaScript execution
until the operation completes; use them only where synchronous execution is
appropriate (for example, short-lived scripts or startup code), not in code
that must stay responsive. A synchronous method throws `ERR_INVALID_STATE`
if called while an asynchronous `add()`, `addEntry()`, `delete()`, or
`close()` on the same `ZipFile` has not settled yet, since letting the two
interleave could corrupt the archive.

```mjs
import { ZipFile } from 'node:zlib';
import { Buffer } from 'node:buffer';

const zip = await ZipFile.open('archive.zip', { writable: true });
try {
  const entry = await zip.get('member.txt');
  console.log((await entry.content()).toString());
  for await (const chunk of await zip.stream('huge.bin')) {
    // Process each chunk without buffering the whole member.
  }
  await zip.add('new.txt', Buffer.from('hello'));
  await zip.delete('unwanted.txt');
} finally {
  await zip.close();
}
```

```cjs
const { ZipFile } = require('node:zlib');

async function main() {
  const zip = await ZipFile.open('archive.zip', { writable: true });
  try {
    const entry = await zip.get('member.txt');
    console.log((await entry.content()).toString());
    for await (const chunk of await zip.stream('huge.bin')) {
      // Process each chunk without buffering the whole member.
    }
    await zip.add('new.txt', Buffer.from('hello'));
    await zip.delete('unwanted.txt');
  } finally {
    await zip.close();
  }
}
main();
```

### Static method: `zlib.ZipFile.open(filename[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string}
* `options` {Object}
  * `writable` {boolean} Open the underlying file for both reading and
    writing (`'r+'`), enabling [`zipFile.addEntry()`][]/[`zipFile.add()`][]/
    [`zipFile.delete()`][]. **Default:** `false`.
* Returns: {Promise} Fulfilled with a {ZipFile}.

Throws an [`ERR_ZIP_ARCHIVE_TOO_LARGE`][] error if the archive's central
directory is too large to buffer in memory.

### Static method: `zlib.ZipFile.openSync(filename[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string}
* `options` {Object} See [`zlib.ZipFile.open()`][].
* Returns: {ZipFile}

The synchronous version of [`zlib.ZipFile.open()`][].

### `zipFile.add(filename, data[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive. A trailing `/`
  marks a directory entry.
* `data` {Buffer|TypedArray|DataView|ArrayBuffer} The entry's complete,
  uncompressed content.
* `options` {Object} See [`zlib.ZipEntry.create()`][].
* Returns: {Promise} Fulfilled with the created {ZipEntry}.

Equivalent to `zipFile.addEntry(await zlib.ZipEntry.create(filename, data,
options))`.

### `zipFile.addEntry(entry)`

<!-- YAML
added: v26.8.0
-->

* `entry` {ZipEntry}
* Returns: {Promise} Fulfilled with `entry`.

Writes `entry` where the central directory currently starts, then rewrites
the central directory to include it, replacing any existing entry of the
same name. Throws [`ERR_ZIP_NOT_WRITABLE`][] if the `ZipFile` was not opened
with `{ writable: true }`.

The returned (same) `entry` is left readable: a streaming entry created with
[`zlib.ZipEntry.createStream()`][], which would otherwise be spent once
serialized, is promoted in place to a file-backed entry pointing at the copy
just written (valid while this `ZipFile` is open). In-memory entries keep their
own buffer unchanged.

### `zipFile.addEntrySync(entry)`

<!-- YAML
added: v26.8.0
-->

* `entry` {ZipEntry}
* Returns: {ZipEntry} `entry`.

The synchronous version of [`zipFile.addEntry()`][]. `entry` must not be a
pending streaming entry (one created with
[`zlib.ZipEntry.createStream()`][]) - there is no synchronous way to drain
its asynchronous source.

### `zipFile.addSync(filename, data[, options])`

<!-- YAML
added: v26.8.0
-->

* `filename` {string} The entry's name within the archive. A trailing `/`
  marks a directory entry.
* `data` {Buffer|TypedArray|DataView|ArrayBuffer} The entry's complete,
  uncompressed content.
* `options` {Object} See [`zlib.ZipEntry.createSync()`][].
* Returns: {ZipEntry} The created entry.

The synchronous version of [`zipFile.add()`][]. Equivalent to
`zipFile.addEntrySync(zlib.ZipEntry.createSync(filename, data, options))`.

### `zipFile.close()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Promise}

Closes the underlying file handle.

Closing does not invalidate outstanding objects: `ZipEntry` objects previously
returned by [`zipFile.get()`][] and the `ZipFile`'s own methods will fail with
system-level errors (for example `EBADF`) if used after close, rather than a
dedicated Node.js error code. The same applies to [`zipFile.closeSync()`][].

### `zipFile.closeSync()`

<!-- YAML
added: v26.8.0
-->

The synchronous version of [`zipFile.close()`][].

### `zipFile.comment`

<!-- YAML
added: v26.8.0
-->

* Type: {string}

The archive-level comment, preserved byte-for-byte across
[`zipFile.addEntry()`][]/[`zipFile.delete()`][] calls. The bytes are decoded
as UTF-8 when they are valid UTF-8 and as CP437 otherwise (the field carries
no encoding flag of its own).

### `zipFile.compact([comment])`

<!-- YAML
added: v26.8.0
-->

* `comment` {string} An archive comment. **Default:** [`zipFile.comment`][].
* Returns: {stream.Readable} A stream of the currently live entries,
  serialized as a fresh archive with no dead space left by prior
  [`zipFile.addEntry()`][]/[`zipFile.delete()`][] calls.

Does not modify the open file; pipe the result into a new one:

```mjs
import { createWriteStream } from 'node:fs';
zip.compact().pipe(createWriteStream('compacted.zip'));
```

### `zipFile.compactSync([comment])`

<!-- YAML
added: v26.8.0
-->

* `comment` {string} An archive comment. **Default:** [`zipFile.comment`][].
* Returns: {Buffer} The currently live entries, serialized as a fresh
  archive with no dead space left by prior
  [`zipFile.addEntry()`][]/[`zipFile.delete()`][] calls.

The synchronous version of [`zipFile.compact()`][]. Does not modify the
open file.

### `zipFile.delete(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {Promise} Fulfilled with `true` if an entry named `name` existed
  and was removed, `false` otherwise.

Rewrites the central directory without writing any new content - the
archive does not grow. Throws [`ERR_ZIP_NOT_WRITABLE`][] if the `ZipFile` was
not opened with `{ writable: true }`.

### `zipFile.deleteSync(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {boolean} `true` if an entry named `name` existed and was
  removed, `false` otherwise.

The synchronous version of [`zipFile.delete()`][].

### `zipFile.entries()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of `[name, entry]` pairs, where `entry` is a
  {Promise} fulfilled with a [`ZipEntry`][].

### `zipFile.entriesSync()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of `[name, entry]` pairs, where `entry` is a resolved
  [`ZipEntry`][] (not a `Promise`).

The synchronous version of [`zipFile.entries()`][].

### `zipFile.forEach(callback[, thisArg])`

<!-- YAML
added: v26.8.0
-->

* `callback` {Function}
* `thisArg` {any}

### `zipFile.forEachSync(callback[, thisArg])`

<!-- YAML
added: v26.8.0
-->

* `callback` {Function}
* `thisArg` {any}

The synchronous version of [`zipFile.forEach()`][]: `callback` is invoked
with a resolved [`ZipEntry`][] instead of a `Promise`.

### `zipFile.get(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {Promise} Fulfilled with a {ZipEntry}.

Returns a lazy, file-backed [`ZipEntry`][] for `name`. Nothing is read from
disk here and no content is buffered: the returned entry reads (and, for
[`zipEntry.content()`][], decompresses) its member straight from the file on
each access, and the `ZipFile` retains no member content. The entry is valid
only while this `ZipFile` is open. Reading its content later may throw
[`ERR_ZIP_ENTRY_TOO_LARGE`][] if the member is too large to hold in a single
buffer; use [`zipEntry.contentIterator()`][] (or [`zipFile.stream()`][])
instead. Throws [`ERR_ZIP_ENTRY_NOT_FOUND`][] if the archive has no entry
named `name`.

### `zipFile.getSync(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {ZipEntry}

The synchronous version of [`zipFile.get()`][]. Like `get()`, it reads
nothing up front and only builds the lazy handle, so it does not itself block
on I/O - but reads performed later through the returned entry (such as
[`zipEntry.contentSync()`][]) do; see the note above on synchronous methods.

### `zipFile.has(name)`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* Returns: {boolean}

### `zipFile.keys()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of entry names.

### `zipFile.size`

<!-- YAML
added: v26.8.0
-->

* Type: {number}

The number of entries in the archive.

### `zipFile.stream(name[, options])`

<!-- YAML
added: v26.8.0
-->

* `name` {string}
* `options` {Object}
  * `verify` {boolean} Verify the entry's CRC-32 checksum. **Default:** `true`.
  * `maxSize` {number} Reject content declaring more than this many
    uncompressed bytes. **Default:** no limit.
* Returns: {Promise} Fulfilled with a {stream.Readable} of the member's
  decompressed content, without buffering the whole member in memory.

Convenience wrapper that resolves to a `Readable` over
[`zipEntry.contentIterator()`][] of [`zipFile.get()`][]`(name)`; the
compressed bytes are read from disk as the stream is consumed. The returned
promise rejects with [`ERR_ZIP_ENTRY_NOT_FOUND`][] if the archive has no entry
named `name`.

### `zipFile.values()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of {Promise} objects, each fulfilled with a
  [`ZipEntry`][].

### `zipFile.valuesSync()`

<!-- YAML
added: v26.8.0
-->

* Returns: {Iterator} of resolved [`ZipEntry`][] values (not `Promise`s).

The synchronous version of [`zipFile.values()`][].

### `zipFile.writable`

<!-- YAML
added: v26.8.0
-->

* Type: {boolean}

Whether this `ZipFile` was opened with `{ writable: true }`.

## Class: `zlib.ZlibBase`

<!-- YAML
added: v0.5.8
changes:
  - version:
     - v11.7.0
     - v10.16.0
    pr-url: https://github.com/nodejs/node/pull/24939
    description: This class was renamed from `Zlib` to `ZlibBase`.
-->

* Extends: [`stream.Transform`][]

Not exported by the `node:zlib` module. It is documented here because it is the
base class of the compressor/decompressor classes.

This class inherits from [`stream.Transform`][], allowing `node:zlib` objects to
be used in pipes and similar stream operations.

### `zlib.bytesWritten`

<!-- YAML
added: v10.0.0
-->

* Type: {number}

The `zlib.bytesWritten` property specifies the number of bytes written to
the engine, before the bytes are processed (compressed or decompressed,
as appropriate for the derived class).

### `zlib.close([callback])`

<!-- YAML
added: v0.9.4
-->

* `callback` {Function}

Close the underlying handle.

### `zlib.flush([kind, ]callback)`

<!-- YAML
added: v0.5.8
-->

* `kind` **Default:** `zlib.constants.Z_FULL_FLUSH` for zlib-based streams,
  `zlib.constants.BROTLI_OPERATION_FLUSH` for Brotli-based streams, and
  `zlib.constants.ZSTD_e_flush` for Zstd-based streams.
* `callback` {Function}

Flush pending data. Don't call this frivolously, premature flushes negatively
impact the effectiveness of the compression algorithm.

Calling this only flushes data from the internal `zlib` state, and does not
perform flushing of any kind on the streams level. Rather, it behaves like a
normal call to `.write()`, i.e. it will be queued up behind other pending
writes and will only produce output when data is being read from the stream.

### `zlib.params(level, strategy, callback)`

<!-- YAML
added: v0.11.4
-->

* `level` {integer}
* `strategy` {integer}
* `callback` {Function}

This function is only available for zlib-based streams, i.e. not Brotli.

Dynamically update the compression level and compression strategy.
Only applicable to deflate algorithm.

### `zlib.reset()`

<!-- YAML
added: v0.7.0
changes:
  - version:
     - v26.11.0
     - v24.23.0
    pr-url: https://github.com/nodejs/node/pull/66157
    description: Brotli streams preserve parameters and dictionary on reset.
-->

For inflate and deflate streams, reset the compressor/decompressor to factory
defaults.

For Brotli streams, start a new compression or decompression session while
preserving the configured parameters and dictionary.

For Zstd streams, cancel the current frame and start a new session while
preserving the configured parameters and dictionary. If `pledgedSrcSize` was
configured for a Zstd compressor, it applies again to the next frame.

Resetting a gzip stream after it has emitted output for an incomplete member
causes the stream to error with `ERR_ZLIB_INCOMPLETE_FRAME`. Resetting at
that point would discard the member state while the bytes already written out
remain at the start of the output stream, leaving it undecodable. Call
`.end()`, or start over with a new gzip stream, instead.
zlib-wrapped deflate may still `reset()` after a flush; callers that reuse
the compressor discard the first output. Raw deflate has no wrapper header,
so `reset()` after a flush still concatenates.

Calling `reset()` while a write is in progress throws an `Error`.

Resetting an incomplete Zstd compression frame after it has emitted output
causes the stream to error with `ERR_ZLIB_INCOMPLETE_FRAME`. Resetting at
that point would discard the frame state while the bytes already written
out remain at the start of the output stream, leaving it undecodable. Call
`.end()`, or start over with a new stream, instead.

## Class: `ZstdOptions`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
changes:
  - version:
     - v26.7.0
     - v24.20.0
    pr-url: https://github.com/nodejs/node/pull/64599
    description: The `dictionary` option can be a `TypedArray`, `DataView`, or
                 `ArrayBuffer`.
  - version:
     - v26.5.0
     - v24.19.0
    pr-url: https://github.com/nodejs/node/pull/64023
    description: The `rejectGarbageAfterEnd` option was added.
-->

<!--type=misc-->

Each Zstd-based class takes an `options` object. All options are optional.

* `flush` {integer} **Default:** `zlib.constants.ZSTD_e_continue`
* `finishFlush` {integer} **Default:** `zlib.constants.ZSTD_e_end`
* `chunkSize` {integer} **Default:** `16 * 1024`
* `params` {Object} Key-value object containing indexed [Zstd parameters][].
* `pledgedSrcSize` {number} Expected total size of the uncompressed input. It
  must be a non-negative safe integer and must match the input size when
  compression finishes. Only applicable to Zstd compressors.
* `maxOutputLength` {integer} Limits output size when using
  [convenience methods][]. On streaming instances created via
  `zlib.create*Decompress()`, this option bounds per-chunk internal buffer
  growth rather than cumulative stream output. **Default:**
  [`buffer.kMaxLength`][]
* `info` {boolean} If `true`, returns an object with `buffer` and `engine`. **Default:** `false`
* `dictionary` {Buffer|TypedArray|DataView|ArrayBuffer} Optional dictionary used
  to improve compression efficiency when compressing or decompressing data that
  shares common patterns with the dictionary.
* `rejectGarbageAfterEnd` {boolean} If `true`, decompression fails when
  input remains after a complete sequence of Zstd frames. **Default:** `false`

For example:

```js
const stream = zlib.createZstdCompress({
  chunkSize: 32 * 1024,
  params: {
    [zlib.constants.ZSTD_c_compressionLevel]: 10,
    [zlib.constants.ZSTD_c_checksumFlag]: 1,
  },
});
```

## Class: `zlib.ZstdCompress`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

Compress data using the Zstd algorithm.

## Class: `zlib.ZstdDecompress`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

Decompress data using the Zstd algorithm. Concatenated Zstd and skippable frames
are decoded as a single stream.

## `zlib.constants`

<!-- YAML
added: v7.0.0
-->

Provides an object enumerating Zlib-related constants.

## `zlib.crc32(data[, value])`

<!-- YAML
added:
  - v22.2.0
  - v20.15.0
-->

* `data` {string|Buffer|TypedArray|DataView} When `data` is a string,
  it will be encoded as UTF-8 before being used for computation.
* `value` {integer} An optional starting value. It must be a 32-bit unsigned
  integer. **Default:** `0`
* Returns: {integer} A 32-bit unsigned integer containing the checksum.

Computes a 32-bit [Cyclic Redundancy Check][] checksum of `data`. If
`value` is specified, it is used as the starting value of the checksum,
otherwise, 0 is used as the starting value.

The CRC algorithm is designed to compute checksums and to detect error
in data transmission. It's not suitable for cryptographic authentication.

To be consistent with other APIs, if the `data` is a string, it will
be encoded with UTF-8 before being used for computation. If users only
use Node.js to compute and match the checksums, this works well with
other APIs that uses the UTF-8 encoding by default.

Some third-party JavaScript libraries compute the checksum on a
string based on `str.charCodeAt()` so that it can be run in browsers.
If users want to match the checksum computed with this kind of library
in the browser, it's better to use the same library in Node.js
if it also runs in Node.js. If users have to use `zlib.crc32()` to
match the checksum produced by such a third-party library:

1. If the library accepts `Uint8Array` as input, use `TextEncoder`
   in the browser to encode the string into a `Uint8Array` with UTF-8
   encoding, and compute the checksum based on the UTF-8 encoded string
   in the browser.
2. If the library only takes a string and compute the data based on
   `str.charCodeAt()`, on the Node.js side, convert the string into
   a buffer using `Buffer.from(str, 'utf16le')`.

```mjs
import zlib from 'node:zlib';
import { Buffer } from 'node:buffer';

let crc = zlib.crc32('hello');  // 907060870
crc = zlib.crc32('world', crc);  // 4192936109

crc = zlib.crc32(Buffer.from('hello', 'utf16le'));  // 1427272415
crc = zlib.crc32(Buffer.from('world', 'utf16le'), crc);  // 4150509955
```

```cjs
const zlib = require('node:zlib');
const { Buffer } = require('node:buffer');

let crc = zlib.crc32('hello');  // 907060870
crc = zlib.crc32('world', crc);  // 4192936109

crc = zlib.crc32(Buffer.from('hello', 'utf16le'));  // 1427272415
crc = zlib.crc32(Buffer.from('world', 'utf16le'), crc);  // 4150509955
```

## `zlib.crc32c(data[, value])`

<!-- YAML
added:
 - v27.0.0-alpha.0.0.0
 - v26.14.0
-->

* `data` {string|Buffer|TypedArray|DataView} When `data` is a string,
  it will be encoded as UTF-8 before being used for computation.
* `value` {integer} An optional starting value. It must be a 32-bit unsigned
  integer. **Default:** `0`
* Returns: {integer} A 32-bit unsigned integer containing the checksum.

Computes a 32-bit [Cyclic Redundancy Check][] checksum of `data` using the
Castagnoli polynomial (CRC-32C, [RFC 3720][] section 12.1). If `value` is
specified, it is used as the starting value of the checksum, otherwise, 0 is
used as the starting value. Passing the result of a previous call as `value`
continues the checksum, as with [`zlib.crc32()`][].

CRC-32C is a different checksum from the CRC-32 computed by
[`zlib.crc32()`][]; the two produce different results for the same input.
CRC-32C is used by protocols and formats such as iSCSI, SCTP, ext4, Btrfs,
and the Snappy framing format, and has better error detection properties than
CRC-32.

The CRC algorithm is designed to compute checksums and to detect error
in data transmission. It's not suitable for cryptographic authentication.

Strings are encoded as UTF-8, in the same way as [`zlib.crc32()`][].

```mjs
import zlib from 'node:zlib';

let crc = zlib.crc32c('hello');  // 2591144780
crc = zlib.crc32c('world', crc);  // 1456190592
```

```cjs
const zlib = require('node:zlib');

let crc = zlib.crc32c('hello');  // 2591144780
crc = zlib.crc32c('world', crc);  // 1456190592
```

## `zlib.createBrotliCompress([options])`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* `options` {brotli options}

Creates and returns a new [`BrotliCompress`][] object.

## `zlib.createBrotliDecompress([options])`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* `options` {brotli options}

Creates and returns a new [`BrotliDecompress`][] object.

## `zlib.createDeflate([options])`

<!-- YAML
added: v0.5.8
-->

* `options` {zlib options}

Creates and returns a new [`Deflate`][] object.

## `zlib.createDeflateRaw([options])`

<!-- YAML
added: v0.5.8
-->

* `options` {zlib options}

Creates and returns a new [`DeflateRaw`][] object.

An upgrade of zlib from 1.2.8 to 1.2.11 changed behavior when `windowBits`
is set to 8 for raw deflate streams. zlib would automatically set `windowBits`
to 9 if was initially set to 8. Newer versions of zlib will throw an exception,
so Node.js restored the original behavior of upgrading a value of 8 to 9,
since passing `windowBits = 9` to zlib actually results in a compressed stream
that effectively uses an 8-bit window only.

## `zlib.createGunzip([options])`

<!-- YAML
added: v0.5.8
-->

* `options` {zlib options}

Creates and returns a new [`Gunzip`][] object.

## `zlib.createGzip([options])`

<!-- YAML
added: v0.5.8
-->

* `options` {zlib options}

Creates and returns a new [`Gzip`][] object.
See [example][zlib.createGzip example].

## `zlib.createInflate([options])`

<!-- YAML
added: v0.5.8
-->

* `options` {zlib options}

Creates and returns a new [`Inflate`][] object.

## `zlib.createInflateRaw([options])`

<!-- YAML
added: v0.5.8
-->

* `options` {zlib options}

Creates and returns a new [`InflateRaw`][] object.

## `zlib.createTarArchive(entries[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `entries` {Iterable|AsyncIterable} of [`TarEntry`][].
* `options` {Object}
  * `compression` {string} When `'gzip'`, the archive is compressed as it is
    written, as described below. **Default:** `undefined`, the archive is not
    compressed.
  * `level` {integer} The compression level, from `0` to `9`, or `-1` for the
    default of zlib. Only used with `compression`. **Default:** `-1`.
* Returns: {stream.Readable} A byte stream of the archive.

Writes `entries` to a tar archive. By default the archive is not compressed:
pipe it through [`zlib.createGzip()`][], for example, to make a `.tar.gz`
file.

```mjs
import { createWriteStream } from 'node:fs';
import { pipeline } from 'node:stream/promises';
import { Buffer } from 'node:buffer';
import { TarEntry, createGzip, createTarArchive } from 'node:zlib';

const entries = [
  TarEntry.create('pkg/', Buffer.alloc(0)),
  TarEntry.create('pkg/hello.txt', Buffer.from('Hello, world!')),
  TarEntry.createSymlink('pkg/link', 'hello.txt'),
];
await pipeline(
  createTarArchive(entries),
  createGzip(),
  createWriteStream('archive.tar.gz'),
);
```

```cjs
const { createWriteStream } = require('node:fs');
const { pipeline } = require('node:stream/promises');
const { TarEntry, createGzip, createTarArchive } = require('node:zlib');

const entries = [
  TarEntry.create('pkg/', Buffer.alloc(0)),
  TarEntry.create('pkg/hello.txt', Buffer.from('Hello, world!')),
  TarEntry.createSymlink('pkg/link', 'hello.txt'),
];
pipeline(
  createTarArchive(entries),
  createGzip(),
  createWriteStream('archive.tar.gz'),
);
```

Entries are written in iteration order, as ustar headers. What such a header
cannot hold is written to a pax extended header before it: a path that is too
long or not ASCII, a size of 8 GiB or more, large user and group ids, and
modification times before 1970. Nothing deduplicates paths, and nothing
creates the entries of the parent directories of an entry.

The fields of an entry can be changed before it is written, and are checked
then. The entries that [`zlib.tarEntries()`][] yields can be written too, as
long as their [`tarEntry.body`][] was not read. This rewrites an archive
without holding it in memory:

```mjs
import { createWriteStream } from 'node:fs';
import { pipeline } from 'node:stream/promises';
import { createTarArchive, tarEntries } from 'node:zlib';

async function* withoutTests() {
  for await (const entry of tarEntries('package.tgz')) {
    if (!entry.path.startsWith('package/test/')) yield entry;
  }
}
await pipeline(createTarArchive(withoutTests()), createWriteStream('small.tar'));
```

The entries are owned by the returned stream, and must not be reused, except
for the ones that hold their data (see [`zlib.TarEntry.create()`][]). If the
stream is destroyed before its end, or fails, it destroys the source of the
entry that it was writing, and disposes of every entry that is still queued,
so that no file descriptor leaks. An `AsyncIterable` of entries is closed
instead (its `return()` method is called), without being read any further.

### Parallel compression

A gzip stream is compressed sequentially, so piping an archive through
[`zlib.createGzip()`][] uses one thread however many are available, and is
usually what limits the speed of writing a `.tar.gz` file. With the
`compression` option set to `'gzip'`, the archive is cut into blocks of
1 MiB instead. Each block is compressed on its own, several at a time on the
libuv thread pool, and the results are written in order:

```mjs
import { createWriteStream } from 'node:fs';
import { pipeline } from 'node:stream/promises';
import { tarFiles } from 'node:zlib';

await pipeline(
  tarFiles([['./build/index.js', 'app/index.js']], { compression: 'gzip' }),
  createWriteStream('app.tar.gz'),
);
```

```cjs
const { createWriteStream } = require('node:fs');
const { pipeline } = require('node:stream/promises');
const { tarFiles } = require('node:zlib');

pipeline(
  tarFiles([['./build/index.js', 'app/index.js']], { compression: 'gzip' }),
  createWriteStream('app.tar.gz'),
);
```

The output is a _multi-member_ gzip stream: one gzip member for each block,
one after the other. This is valid gzip ([RFC 1952][]), and `gzip`, `tar`,
[`zlib.gunzip()`][], [`zlib.createGunzip()`][] and the tar functions of this
module read it as a single archive. Some gzip readers stop at the end of the
first member, though, and would only see the beginning of the archive: this
is why the option has to be asked for. Pipe an uncompressed archive through
[`zlib.createGzip()`][] to get a single-member stream that every reader
accepts. A multi-member stream is also slightly larger, as no block can refer
to the data of the one before it.

At most 8 blocks are compressed at a time, and no more of the archive is
buffered than that. How many are compressed in parallel depends on the size
of the thread pool (see [`UV_THREADPOOL_SIZE`][]), which the compression
shares with the file system operations.

## `zlib.createTarArchiveSync(entries[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `entries` {Iterable} of [`TarEntry`][].
* `options` {Object}
  * `compression` {string} When `'gzip'`, the archive is compressed.
    **Default:** `undefined`, the archive is not compressed.
  * `level` {integer} The compression level, from `0` to `9`, or `-1` for the
    default of zlib. Only used with `compression`. **Default:** `-1`.
* Returns: {Iterator} of the {Buffer} chunks of the archive.

The synchronous version of [`zlib.createTarArchive()`][]. An entry created
with [`zlib.TarEntry.createStream()`][] is accepted only if its source is a
synchronous `Iterable`; otherwise an [`ERR_INVALID_STATE`][] error is thrown
when its turn comes.

```cjs
const { writeFileSync } = require('node:fs');
const { TarEntry, createTarArchiveSync } = require('node:zlib');

const chunks = createTarArchiveSync([
  TarEntry.create('hello.txt', Buffer.from('Hello, world!')),
]);
writeFileSync('archive.tar', Buffer.concat([...chunks]));
```

As with [`zlib.createTarArchive()`][], the entries are owned by the returned
iterator: if the iteration stops early, the entry that stopped it and the
ones that are still queued are disposed of.

With the `compression` option, the archive has the format that
[`zlib.createTarArchive()`][] writes with it, a multi-member gzip stream of
blocks of 1 MiB, but the blocks are compressed one after the other, on the
calling thread.

## `zlib.createTarExtractStream([options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `options` {Object} The options of [`zlib.extractTar()`][]. Brotli is not
  detected: set `compression` to `'brotli'` for it.
* Returns: {stream.Writable}

Creates a writable stream that extracts the archive written to it. It finishes
once everything has been written to the file system, and is destroyed with the
error if the extraction fails.

```mjs
import { createTarExtractStream } from 'node:zlib';
import { pipeline } from 'node:stream/promises';

const response = await fetch('https://example.org/archive.tar.gz');
await pipeline(response.body, createTarExtractStream({ cwd: 'out' }));
```

```cjs
const { createTarExtractStream } = require('node:zlib');
const { pipeline } = require('node:stream/promises');

(async () => {
  const response = await fetch('https://example.org/archive.tar.gz');
  await pipeline(response.body, createTarExtractStream({ cwd: 'out' }));
})();
```

## `zlib.createUnzip([options])`

<!-- YAML
added: v0.5.8
-->

* `options` {zlib options}

Creates and returns a new [`Unzip`][] object.

## `zlib.createZipArchive(entries[, options])`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `entries` {Iterable|AsyncIterable} of [`ZipEntry`][].
* `options` {string|Object} An archive comment, as a shorthand for
  `{ comment: options }`.
  * `comment` {string} An archive comment.
  * `baseOffset` {number} Shifts every local/central header offset the
    archive records by this many bytes, so the emitted stream is
    self-describing even when something else is written before it - for
    example, appending the archive after `baseOffset` bytes already written to
    the same file, rather than at its start. **Default:** `0`.
* Returns: {stream.Readable} A byte stream of the serialized archive.

Serializes `entries` into a ZIP archive, switching to Zip64 structures
automatically once the entry count, or any offset or size, exceeds what the
classic 32-/16-bit ZIP fields can hold. The returned `Readable` is also an
`AsyncIterable` of the same {Buffer} chunks it streams.

Entries are written in iteration order and nothing deduplicates names: an
iterable that yields two entries with the same name produces an archive
containing both, and most extraction tools keep the one that appears later.
[`ZipBuffer`][] and [`ZipFile`][] `add()` methods replace entries by name
instead.

The entries are owned by the returned stream: each is consumed as the archive
is produced and must not be reused afterwards. This matters for streaming
entries (from [`zlib.ZipEntry.createStream()`][]), which hold an underlying
source such as a file read stream. If the returned stream is destroyed before
it is fully consumed - for example, the destination of a [`pipeline()`][]
fails - it disposes the entry it was serializing and every entry still queued
behind it, destroying their sources so no descriptor leaks. Consume the stream
to the end, or destroy it (directly, through a failed `pipeline()`, or with
`await using`), to guarantee this cleanup; a stream that is neither consumed
nor destroyed cannot release anything. A [`ZipEntry`][] that is never handed to
an archive can be released directly with `Symbol.dispose` / `Symbol.asyncDispose`.

Throws an [`ERR_ZIP_ARCHIVE_TOO_LARGE`][] error if the archive comment
exceeds 65,535 bytes when encoded as UTF-8.

```mjs
import { createWriteStream } from 'node:fs';
import { pipeline } from 'node:stream/promises';
import { Buffer } from 'node:buffer';
import { ZipEntry, createZipArchive } from 'node:zlib';

const entries = [
  await ZipEntry.create('hello.txt', Buffer.from('Hello, world!')),
  await ZipEntry.create('data/', Buffer.alloc(0)),
];
await pipeline(
  createZipArchive(entries, 'created by node:zlib'),
  createWriteStream('archive.zip'),
);
```

```cjs
const { createWriteStream } = require('node:fs');
const { pipeline } = require('node:stream/promises');
const { ZipEntry, createZipArchive } = require('node:zlib');

async function main() {
  const entries = [
    await ZipEntry.create('hello.txt', Buffer.from('Hello, world!')),
    await ZipEntry.create('data/', Buffer.alloc(0)),
  ];
  await pipeline(
    createZipArchive(entries, 'created by node:zlib'),
    createWriteStream('archive.zip'),
  );
}
main();
```

Passing `options.baseOffset` produces an archive that is valid immediately
when placed after other content in the same file, without relying on a
reader's self-extracting-archive detection to compensate for the shift:

```mjs
import { createWriteStream } from 'node:fs';
import { Buffer } from 'node:buffer';
import { ZipEntry, createZipArchive } from 'node:zlib';

const prefix = Buffer.from('#!/bin/sh\nexit 0\n');
const entries = [await ZipEntry.create('hello.txt', Buffer.from('Hello, world!'))];
const out = createWriteStream('self-extracting.zip');
out.write(prefix);
createZipArchive(entries, { baseOffset: prefix.byteLength }).pipe(out);
```

## `zlib.createZipArchiveSync(entries[, options])`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `entries` {Iterable} of [`ZipEntry`][].
* `options` {string|Object} See [`zlib.createZipArchive()`][].
* Returns: {Iterator} of {Buffer} chunks making up the serialized archive.

The synchronous version of [`zlib.createZipArchive()`][]. Blocks the
Node.js event loop and further JavaScript execution until the whole
archive (including any deflate passes) has been produced; use only where
synchronous execution is appropriate (for example, short-lived scripts or
startup code), not in code that must stay responsive. `entries` must be a
plain (synchronous) `Iterable` - a streaming entry created with
[`zlib.ZipEntry.createStream()`][] throws when its turn to serialize comes
up, since draining its asynchronous source has no synchronous equivalent.

As with [`zlib.createZipArchive()`][], the entries are owned by the returned
iterator and must not be reused. If iteration stops early - including the
throw on a streaming entry - the entry that stopped it and every entry still
queued behind it are disposed, releasing any sources they hold.

## `zlib.zipFiles(files[, options])`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `files` {Iterable} of `[sourcePath, entryName]` string pairs. Any iterable
  works — an array, a `Map`, the result of `Object.entries()`, a generator.
* `options` {string|Object}
  * `followSymlinks` {boolean} Resolve a symbolic link and archive the file it
    points to, rather than storing the link itself. **Default:** `true`.
  * `comment` {string} An archive comment; a string `options` is shorthand for
    `{ comment: options }`.
  * `baseOffset` {number} See [`zlib.createZipArchive()`][].
* Returns: {stream.Readable} of {Buffer} chunks making up the serialized
  archive.

Builds an archive from files on disk. For each `[sourcePath, entryName]` pair
it reads `sourcePath` and adds an entry named `entryName`, capturing the file's
Unix mode and modification time. A directory becomes a directory entry; a
regular file's contents are streamed in (as a [`zlib.ZipEntry.createStream()`][]
entry) without being buffered in memory. Directory contents are not walked
recursively — list each path you want included.

When `followSymlinks` is `true` (the default) a symbolic link is resolved and
archived as its target file; when it is `false` the link itself is stored as a
symbolic-link entry whose content is the target path (see
[`zlib.ZipEntry.createSymlink()`][]).

```mjs
import { zipFiles } from 'node:zlib';
import { createWriteStream } from 'node:fs';
import { pipeline } from 'node:stream/promises';

await pipeline(
  zipFiles([
    ['/data/report.pdf', 'report.pdf'],
    ['/data/notes.txt', 'docs/notes.txt'],
  ]),
  createWriteStream('archive.zip'),
);
```

## `zlib.createZstdCompress([options])`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

* `options` {zstd options}

Creates and returns a new [`ZstdCompress`][] object.

## `zlib.createZstdDecompress([options])`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

* `options` {zstd options}

Creates and returns a new [`ZstdDecompress`][] object.

## `zlib.extractTar(source[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `source` {string|URL|Buffer|TypedArray|DataView|ArrayBuffer|Blob|ReadableStream|Iterable|AsyncIterable}
  The archive. A string or a {URL} is the path of an archive file. Anything
  else is the content of the archive: all of it, or its chunks, as an iterable
  or an async iterable such as a {stream.Readable}.
* `options` {Object}
  * `cwd` {string|URL} The directory to extract into. It is created if needed.
    **Default:** `process.cwd()`.
  * `compression` {string|boolean} `'gzip'`, `'zstd'` or `'brotli'` to
    decompress the archive, `true` for gzip, or `false` for an archive that is
    not compressed. **Default:** detected: gzip and zstd from the first bytes
    of the archive, brotli from a `source` path ending with `.br` or `.tbr`.
  * `strip` {integer} The number of leading path components to remove from
    the entry paths. Entries with fewer components are not extracted.
    **Default:** `0`.
  * `filter` {Function} Called with the path and the {TarEntry} of each entry.
    Return `false` to leave the entry out.
  * `onentry` {Function} Called with each {TarEntry} that passed the filter,
    before it is extracted.
  * `onwarn` {Function} Called with an {Error} and, when there is one, the
    {TarEntry} that it is about, for each problem that does not stop the
    extraction. See below.
  * `strict` {boolean} Fail on those problems instead. **Default:** `false`.
  * `keep` {boolean} Do not replace the files that already exist.
    **Default:** `false`.
  * `newer` {boolean} Replace the files that already exist only when the entry
    is newer. **Default:** `false`.
  * `noMtime` {boolean} Do not set the modification times from the archive.
    **Default:** `false`.
  * `preserveOwner` {boolean} Set the owner of what is extracted from the
    numeric identifiers in the archive. **Default:** `true` when the process
    runs as root, `false` otherwise.
  * `uid` {integer} Set this user as the owner of everything that is extracted.
  * `gid` {integer} Set this group as the owner of everything that is
    extracted.
  * `chmod` {boolean} Set the modes exactly as `umask` gives them, rather than
    letting the umask of the process apply. **Default:** `false`.
  * `umask` {integer|string} The bits to remove from the modes.
    **Default:** `process.umask()`.
  * `fmode` {integer|string} The mode of the files whose entry has none.
    **Default:** `0o666`.
  * `dmode` {integer|string} The mode of the directories whose entry has none,
    and of the directories that no entry describes. **Default:** `0o777`.
  * `maxDepth` {number} The deepest path that is extracted, in components.
    **Default:** `1024`.
  * `preservePaths` {boolean} Allow absolute paths, `..` components and
    extraction through symbolic links. Never set it for an archive that is not
    trusted. **Default:** `false`.
  * `maxMetaSize` {integer} See [`new zlib.TarParser()`][].
  * `jobs` {integer} The most files that are written at the same time.
    **Default:** `64`.
  * `highWaterMark` {integer} How much file content may wait in memory to be
    written, in bytes, before the archive stops being read.
    **Default:** `33554432` (32 MiB).
* Returns: {Promise} Fulfills with `undefined` once the archive is extracted.

Extracts a tar archive into a directory. Regular files, directories, symbolic
links and hard links are extracted; entries of any other type are reported
with [`ERR_TAR_UNSUPPORTED_FEATURE`][] and left out. What already exists at
the path of an entry is replaced, unless `keep` or `newer` says otherwise.

```mjs
import { extractTar } from 'node:zlib';

// The compression is detected.
await extractTar('package.tgz', { cwd: 'out', strip: 1 });

// From a stream.
const response = await fetch('https://example.org/archive.tar.zst');
await extractTar(response.body, {
  cwd: 'out',
  filter: (path) => !path.endsWith('.map'),
  onwarn: (err, entry) => console.warn(entry?.path, err.message),
});
```

```cjs
const { extractTar } = require('node:zlib');

(async () => {
  // The compression is detected.
  await extractTar('package.tgz', { cwd: 'out', strip: 1 });

  // From a stream.
  const response = await fetch('https://example.org/archive.tar.zst');
  await extractTar(response.body, {
    cwd: 'out',
    filter: (path) => !path.endsWith('.map'),
    onwarn: (err, entry) => console.warn(entry?.path, err.message),
  });
})();
```

Archives are untrusted input. Unless `preservePaths` is set, extraction never
writes outside of `cwd`:

* entries whose path contains a `..` component are not extracted
  ([`ERR_TAR_UNSAFE_ENTRY`][]), and absolute paths are made relative to `cwd`;
* nothing is written through a symbolic link, whether the archive made it or it
  was there before: files are created exclusively (an existing file, link or
  symbolic link is removed first), and every directory on the way to an entry
  must be a real directory;
* hard links to a target outside of `cwd`, or to a target reached through a
  symbolic link, are not made;
* paths deeper than `maxDepth` are not extracted.

Symbolic links are made with the target that the archive gives, which can be
anywhere: what reads the extracted tree afterwards has to take that into
account. The sizes of the entries are not bounded either. Use `filter` to
enforce a policy on them.

A problem with one entry (an unsafe path, an unsupported type, a file system
error) does not stop the extraction: it is passed to `onwarn`, and the
extraction goes on with the next entry. With `strict`, the first such problem
rejects the promise instead; an absolute path that was made relative is the
exception, and is still only passed to `onwarn`. A truncated or corrupt archive
always rejects with [`ERR_TAR_INVALID_ARCHIVE`][]. In both cases, what was
extracted before the failure is left in place.

The archive is decompressed and parsed on the main thread, in slices, while the
file system operations run concurrently in the libuv thread pool. The order of
the entries is kept wherever it matters, so the result is the same as
extracting them one after the other.

## `zlib.extractTarSync(source[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `source` {string|URL|Buffer|TypedArray|DataView|ArrayBuffer|Iterable} The
  archive. A string or a {URL} is the path of an archive file. Anything else
  is the content of the archive: all of it, or an iterable of its chunks.
* `options` {Object} The options of [`zlib.extractTar()`][], except `jobs` and
  `highWaterMark`.

The synchronous version of [`zlib.extractTar()`][], with the same guarantees.
Problems that stop the extraction are thrown. As with the synchronous
`node:fs` APIs, it blocks the Node.js event loop until the archive is
extracted.

```mjs
import { extractTarSync } from 'node:zlib';

extractTarSync('archive.tar', { cwd: 'out' });
```

```cjs
const { extractTarSync } = require('node:zlib');

extractTarSync('archive.tar', { cwd: 'out' });
```

## `zlib.getMaxZipContentSize()`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* Returns: {number}

The current default ceiling, in bytes, applied by [`zipEntry.content()`][]
when no explicit `maxSize` is given. **Default:** `268435456` (256 MiB).

## `zlib.listTar(source[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `source` {string|URL|Buffer|TypedArray|DataView|ArrayBuffer|Blob|ReadableStream|Iterable|AsyncIterable}
  The archive. See [`zlib.extractTar()`][].
* `options` {Object}
  * `compression` {string|boolean} See [`zlib.extractTar()`][].
  * `filter` {Function} Called with the path and the {TarEntry} of each entry.
    Return `false` to leave the entry out.
  * `onentry` {Function} Called with each {TarEntry} that passed the filter,
    as it is found. When it is given, the entries are not collected.
  * `onwarn` {Function} Called with an {Error} for each problem that the
    parser recovers from. See [`new zlib.TarParser()`][].
  * `strict` {boolean} Reject on those problems instead. **Default:** `false`.
  * `maxMetaSize` {integer} See [`new zlib.TarParser()`][].
* Returns: {Promise} Fulfills with a {TarEntry\[]}, or with `undefined` when
  `onentry` is given.

Lists the entries of a tar archive, without reading their content. When
`source` is the path of an archive that is not compressed, the content of the
entries is not even read from the file.

```mjs
import { listTar } from 'node:zlib';

for (const entry of await listTar('archive.tar.gz')) {
  console.log(entry.type, entry.size, entry.path);
}
```

```cjs
const { listTar } = require('node:zlib');

(async () => {
  for (const entry of await listTar('archive.tar.gz')) {
    console.log(entry.type, entry.size, entry.path);
  }
})();
```

## `zlib.listTarSync(source[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `source` {string|URL|Buffer|TypedArray|DataView|ArrayBuffer|Iterable} The
  archive. See [`zlib.extractTarSync()`][].
* `options` {Object} The options of [`zlib.listTar()`][].
* Returns: {TarEntry\[]|undefined} `undefined` when `onentry` is given.

The synchronous version of [`zlib.listTar()`][].

## `zlib.setMaxZipContentSize(size)`

<!-- YAML
added: v26.8.0
-->

> Stability: 1.0 - Early development

The ZIP archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `size` {number}

Sets the default ceiling used by [`zipEntry.content()`][] when no explicit
`maxSize` option is given. This is a guard against zip bombs: an archive
whose central directory declares a member larger than this is rejected
before allocating memory for it. Streaming reads
([`zipEntry.contentIterator()`][], [`zipFile.stream()`][]) are bounded-memory
by design and are not affected by this setting.

## `zlib.tarEntries(source[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `source` {string|URL|Buffer|TypedArray|DataView|ArrayBuffer|Blob|ReadableStream|Iterable|AsyncIterable}
  The archive. See [`zlib.extractTar()`][].
* `options` {Object}
  * `compression` {string|boolean} See [`zlib.extractTar()`][].
  * `filter` {Function} Called with the path and the {TarEntry} of each entry.
    Return `false` to leave the entry out.
  * `onwarn` {Function} Called with an {Error} for each problem that the
    parser recovers from. See [`new zlib.TarParser()`][].
  * `strict` {boolean} Fail on those problems instead. **Default:** `false`.
  * `maxMetaSize` {integer} See [`new zlib.TarParser()`][].
* Returns: {AsyncIterator} of {TarEntry}, each with its
  [`body`][`tarEntry.body`].

Reads the entries of a tar archive one at a time, with their content. The
archive is read as the iteration goes on, and no further than needed: the
content of an entry has to be read before asking for the next entry, and what
is left unread is skipped.

```mjs
import { tarEntries } from 'node:zlib';

for await (const entry of tarEntries('package.tgz')) {
  if (entry.path === 'package/package.json') {
    console.log(JSON.parse(await entry.body.text()).version);
    break;
  }
}
```

```cjs
const { tarEntries } = require('node:zlib');

(async () => {
  for await (const entry of tarEntries('package.tgz')) {
    if (entry.path === 'package/package.json') {
      console.log(JSON.parse(await entry.body.text()).version);
      break;
    }
  }
})();
```

Leaving the loop early, as above, stops reading the archive and releases it.
An iterator that is driven by hand has to be closed with its `return()` method
for that, unless it is run to its end.

## `zlib.tarFiles(files[, options])`

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

The tar archive API is experimental. Using any part of it (this function among
them) emits an experimental warning the first time; merely importing
`node:zlib` does not.

* `files` {Iterable|AsyncIterable} of `[sourcePath, entryPath]` pairs: an
  array, a `Map`, the result of `Object.entries()`, a generator, and so on.
* `options` {Object}
  * `followSymlinks` {boolean} When `true`, a symbolic link is archived as the
    file or directory that it points to. When `false`, it is archived as a
    symbolic link. **Default:** `true`.
  * `compression` {string} When `'gzip'`, the archive is compressed as it is
    written, into a multi-member gzip stream: see
    [`zlib.createTarArchive()`][]. **Default:** `undefined`, the archive is
    not compressed.
  * `level` {integer} The compression level, from `0` to `9`, or `-1` for the
    default of zlib. Only used with `compression`. **Default:** `-1`.
* Returns: {stream.Readable} A byte stream of the archive.

Creates an archive from files on disk, with [`zlib.createTarArchive()`][].
Each entry records the permission bits, the modification time and the numeric
owner of its file. A directory becomes a directory entry: what it contains is
not added, so list every file to archive.

The entries are written in the order of `files`, but the files are read ahead
of the one that is being written, several at a time. A regular file of up to
1 MiB is read whole; a larger one is streamed, not buffered in memory. At
most 16 files are read ahead, so at most 16 MiB of content waits in memory,
and `files` is not iterated further than that: it can be a lazy or an endless
iterable. If a file cannot be read, the entries of the files before it are
still written before the archive fails.

Anything other than a regular file, a directory or a symbolic link (a FIFO or
a device, for example) fails the archive with an
[`ERR_TAR_UNSUPPORTED_FEATURE`][] error. So does a file that gets shorter
while it is read, with an [`ERR_TAR_INVALID_ENTRY`][] error; a file that grows
is archived up to the size that it had when it was opened.

```mjs
import { createWriteStream } from 'node:fs';
import { pipeline } from 'node:stream/promises';
import { createGzip, tarFiles } from 'node:zlib';

await pipeline(
  tarFiles([
    ['./build', 'app'],
    ['./build/index.js', 'app/index.js'],
    ['./README.md', 'app/README.md'],
  ]),
  createGzip(),
  createWriteStream('app.tar.gz'),
);
```

## Convenience methods

<!--type=misc-->

All of these take a {Buffer}, {TypedArray}, {DataView}, {ArrayBuffer}, or string
as the first argument, an optional second argument
to supply options to the `zlib` classes and will call the supplied callback
with `callback(error, result)`.

Every method has a `*Sync` counterpart, which accept the same arguments, but
without a callback.

Unlike [convenience methods][], streaming decompressors (`zlib.createGunzip()`,
`zlib.createBrotliDecompress()`, `zlib.createZstdDecompress()`, and related
classes) do not enforce a cumulative output limit via `maxOutputLength`. To cap
total decoded bytes across a stream, count chunk lengths inside a
[`pipeline()`][] [`stream.Transform`][] stage:

```mjs
import { Transform } from 'node:stream';
import { pipeline } from 'node:stream/promises';
import { createGunzip } from 'node:zlib';

function createDecodedByteLimit(maxTotalBytes) {
  let total = 0;
  return new Transform({
    transform(chunk, _encoding, callback) {
      total += chunk.length;
      if (total > maxTotalBytes) {
        const err = new RangeError(
          `Decoded output exceeded ${maxTotalBytes} bytes`,
        );
        callback(err);
        return;
      }
      callback(null, chunk);
    },
  });
}

await pipeline(
  source,
  createGunzip(),
  createDecodedByteLimit(64 * 1024),
  destination,
);
```

```cjs
const { Transform } = require('node:stream');
const { pipeline } = require('node:stream/promises');
const { createGunzip } = require('node:zlib');

function createDecodedByteLimit(maxTotalBytes) {
  let total = 0;
  return new Transform({
    transform(chunk, _encoding, callback) {
      total += chunk.length;
      if (total > maxTotalBytes) {
        const err = new RangeError(
          `Decoded output exceeded ${maxTotalBytes} bytes`,
        );
        callback(err);
        return;
      }
      callback(null, chunk);
    },
  });
}

pipeline(
  source,
  createGunzip(),
  createDecodedByteLimit(64 * 1024),
  destination,
).catch((err) => {
  console.error('An error occurred:', err);
  process.exitCode = 1;
});
```

### `zlib.brotliCompress(buffer[, options], callback)`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {brotli options}
* `callback` {Function}

### `zlib.brotliCompressSync(buffer[, options])`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {brotli options}

Compress a chunk of data with [`BrotliCompress`][].

### `zlib.brotliDecompress(buffer[, options], callback)`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {brotli options}
* `callback` {Function}

### `zlib.brotliDecompressSync(buffer[, options])`

<!-- YAML
added:
 - v11.7.0
 - v10.16.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {brotli options}

Decompress a chunk of data with [`BrotliDecompress`][].

### `zlib.deflate(buffer[, options], callback)`

<!-- YAML
added: v0.6.0
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}
* `callback` {Function}

### `zlib.deflateSync(buffer[, options])`

<!-- YAML
added: v0.11.12
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}

Compress a chunk of data with [`Deflate`][].

### `zlib.deflateRaw(buffer[, options], callback)`

<!-- YAML
added: v0.6.0
changes:
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}
* `callback` {Function}

### `zlib.deflateRawSync(buffer[, options])`

<!-- YAML
added: v0.11.12
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}

Compress a chunk of data with [`DeflateRaw`][].

### `zlib.gunzip(buffer[, options], callback)`

<!-- YAML
added: v0.6.0
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}
* `callback` {Function}

### `zlib.gunzipSync(buffer[, options])`

<!-- YAML
added: v0.11.12
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}

Decompress a chunk of data with [`Gunzip`][].

### `zlib.gzip(buffer[, options], callback)`

<!-- YAML
added: v0.6.0
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}
* `callback` {Function}

### `zlib.gzipSync(buffer[, options])`

<!-- YAML
added: v0.11.12
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}

Compress a chunk of data with [`Gzip`][].

### `zlib.inflate(buffer[, options], callback)`

<!-- YAML
added: v0.6.0
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}
* `callback` {Function}

### `zlib.inflateSync(buffer[, options])`

<!-- YAML
added: v0.11.12
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}

Decompress a chunk of data with [`Inflate`][].

### `zlib.inflateRaw(buffer[, options], callback)`

<!-- YAML
added: v0.6.0
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}
* `callback` {Function}

### `zlib.inflateRawSync(buffer[, options])`

<!-- YAML
added: v0.11.12
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}

Decompress a chunk of data with [`InflateRaw`][].

### `zlib.unzip(buffer[, options], callback)`

<!-- YAML
added: v0.6.0
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}
* `callback` {Function}

### `zlib.unzipSync(buffer[, options])`

<!-- YAML
added: v0.11.12
changes:
  - version: v9.4.0
    pr-url: https://github.com/nodejs/node/pull/16042
    description: The `buffer` parameter can be an `ArrayBuffer`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12223
    description: The `buffer` parameter can be any `TypedArray` or `DataView`.
  - version: v8.0.0
    pr-url: https://github.com/nodejs/node/pull/12001
    description: The `buffer` parameter can be an `Uint8Array` now.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zlib options}

Decompress a chunk of data with [`Unzip`][].

### `zlib.zstdCompress(buffer[, options], callback)`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
changes:
  - version: v26.11.0
    pr-url: https://github.com/nodejs/node/pull/66358
    description: The `pledgedSrcSize` option defaults to the byte length of
                 `buffer`.
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zstd options}
* `callback` {Function}

### `zlib.zstdCompressSync(buffer[, options])`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zstd options}

Compress a chunk of data with [`ZstdCompress`][].

### `zlib.zstdDecompress(buffer[, options], callback)`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zstd options}
* `callback` {Function}

### `zlib.zstdDecompressSync(buffer[, options])`

> Stability: 1 - Experimental

<!-- YAML
added:
  - v23.8.0
  - v22.15.0
-->

* `buffer` {Buffer|TypedArray|DataView|ArrayBuffer|string}
* `options` {zstd options}

Decompress a chunk of data with [`ZstdDecompress`][].

## Iterable Compression

<!-- YAML
added: v25.9.0
-->

> Stability: 1 - Experimental

The `node:zlib/iter` module provides compression and decompression transforms
for use with the [`node:stream/iter`][] iterable streams API.

This module is available only when the `--experimental-stream-iter` CLI flag
is enabled.

Each algorithm has both an async variant (stateful async generator, for use
with [`pull()`][] and [`pipeTo()`][]) and a sync variant (stateful sync
generator, for use with `pullSync()` and `pipeToSync()`).

The async transforms run compression on the libuv threadpool, overlapping
I/O with JavaScript execution. The sync transforms run compression directly
on the main thread.

> Note: The defaults for these transforms are tuned for streaming throughput,
> and differ from the defaults in `node:zlib`. In particular, gzip/deflate
> default to level 4 (not 6) and memLevel 9 (not 8), and Brotli defaults to
> quality 6 (not 11). These choices match common HTTP server configurations
> and provide significantly faster compression with only a small reduction in
> compression ratio. All defaults can be overridden via options.

```mjs
import { from, pull, bytes, text } from 'node:stream/iter';
import { compressGzip, decompressGzip } from 'node:zlib/iter';

// Async round-trip
const compressed = await bytes(pull(from('hello'), compressGzip()));
const original = await text(pull(from(compressed), decompressGzip()));
console.log(original); // 'hello'
```

```cjs
const { from, pull, bytes, text } = require('node:stream/iter');
const { compressGzip, decompressGzip } = require('node:zlib/iter');

async function run() {
  const compressed = await bytes(pull(from('hello'), compressGzip()));
  const original = await text(pull(from(compressed), decompressGzip()));
  console.log(original); // 'hello'
}

run().catch(console.error);
```

```mjs
import { fromSync, pullSync, textSync } from 'node:stream/iter';
import { compressGzipSync, decompressGzipSync } from 'node:zlib/iter';

// Sync round-trip
const compressed = pullSync(fromSync('hello'), compressGzipSync());
const original = textSync(pullSync(compressed, decompressGzipSync()));
console.log(original); // 'hello'
```

```cjs
const { fromSync, pullSync, textSync } = require('node:stream/iter');
const { compressGzipSync, decompressGzipSync } = require('node:zlib/iter');

const compressed = pullSync(fromSync('hello'), compressGzipSync());
const original = textSync(pullSync(compressed, decompressGzipSync()));
console.log(original); // 'hello'
```

### `compressBrotli([options])`

### `compressBrotliSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `params` {Object} Key-value object where keys and values are
    `zlib.constants` entries. The most important compressor parameters are:
    * `BROTLI_PARAM_MODE` -- `BROTLI_MODE_GENERIC` (default),
      `BROTLI_MODE_TEXT`, or `BROTLI_MODE_FONT`.
    * `BROTLI_PARAM_QUALITY` -- ranges from `BROTLI_MIN_QUALITY` to
      `BROTLI_MAX_QUALITY`. **Default:** `6` (not `BROTLI_DEFAULT_QUALITY`
      which is 11). Quality 6 is appropriate for streaming; quality 11 is
      intended for offline/build-time compression.
    * `BROTLI_PARAM_SIZE_HINT` -- expected input size. **Default:** `0`
      (unknown).
    * `BROTLI_PARAM_LGWIN` -- window size (log2). **Default:** `20` (1 MB).
      The Brotli library default is 22 (4 MB); the reduced default saves
      memory without significant compression impact for streaming workloads.
    * `BROTLI_PARAM_LGBLOCK` -- input block size (log2).
      See the [Brotli compressor options][] in the zlib documentation for the
      full list.
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a Brotli compression transform. Output is compatible with
`zlib.brotliDecompress()` and `decompressBrotli()`/`decompressBrotliSync()`.

### `compressDeflate([options])`

### `compressDeflateSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `level` {number} Compression level (`0`-`9`). **Default:** `4`.
  * `windowBits` {number} **Default:** `Z_DEFAULT_WINDOWBITS` (15).
  * `memLevel` {number} **Default:** `9`.
  * `strategy` {number} **Default:** `Z_DEFAULT_STRATEGY`.
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a deflate compression transform. Output is compatible with
`zlib.inflate()` and `decompressDeflate()`/`decompressDeflateSync()`.

### `compressGzip([options])`

### `compressGzipSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `level` {number} Compression level (`0`-`9`). **Default:** `4`.
  * `windowBits` {number} **Default:** `Z_DEFAULT_WINDOWBITS` (15).
  * `memLevel` {number} **Default:** `9`.
  * `strategy` {number} **Default:** `Z_DEFAULT_STRATEGY`.
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a gzip compression transform. Output is compatible with `zlib.gunzip()`
and `decompressGzip()`/`decompressGzipSync()`.

### `compressZstd([options])`

### `compressZstdSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `params` {Object} Key-value object where keys and values are
    `zlib.constants` entries. The most important compressor parameters are:
    * `ZSTD_c_compressionLevel` -- **Default:** `ZSTD_CLEVEL_DEFAULT` (3).
    * `ZSTD_c_checksumFlag` -- generate a checksum. **Default:** `0`.
    * `ZSTD_c_strategy` -- compression strategy. Values include
      `ZSTD_fast`, `ZSTD_dfast`, `ZSTD_greedy`, `ZSTD_lazy`,
      `ZSTD_lazy2`, `ZSTD_btlazy2`, `ZSTD_btopt`, `ZSTD_btultra`,
      `ZSTD_btultra2`.
      See the [Zstd compressor options][] in the zlib documentation for the
      full list.
  * `pledgedSrcSize` {number} Expected uncompressed size as a non-negative safe
    integer (optional hint).
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a Zstandard compression transform. Output is compatible with
`zlib.zstdDecompress()` and `decompressZstd()`/`decompressZstdSync()`.

### `decompressBrotli([options])`

### `decompressBrotliSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `params` {Object} Key-value object where keys and values are
    `zlib.constants` entries. Available decompressor parameters:
    * `BROTLI_DECODER_PARAM_DISABLE_RING_BUFFER_REALLOCATION` -- boolean
      flag affecting internal memory allocation.
    * `BROTLI_DECODER_PARAM_LARGE_WINDOW` -- boolean flag enabling "Large
      Window Brotli" mode (not compatible with [RFC 7932][]).
      See the [Brotli decompressor options][] in the zlib documentation for
      details.
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a Brotli decompression transform.

### `decompressDeflate([options])`

### `decompressDeflateSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `windowBits` {number} **Default:** `Z_DEFAULT_WINDOWBITS` (15).
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a deflate decompression transform.

### `decompressGzip([options])`

### `decompressGzipSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `windowBits` {number} **Default:** `Z_DEFAULT_WINDOWBITS` (15).
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a gzip decompression transform.

### `decompressZstd([options])`

### `decompressZstdSync([options])`

<!-- YAML
added: v25.9.0
-->

* `options` {Object}
  * `chunkSize` {number} Output buffer size. **Default:** `65536` (64 KB).
  * `params` {Object} Key-value object where keys and values are
    `zlib.constants` entries. Available decompressor parameters:
    * `ZSTD_d_windowLogMax` -- maximum window size (log2) the decompressor
      will allocate. Limits memory usage against malicious input.
      See the [Zstd decompressor options][] in the zlib documentation for
      details.
  * `dictionary` {Buffer|TypedArray|DataView}
* Returns: {Object} A stateful transform.

Create a Zstandard decompression transform.

[Brotli compressor options]: #compressor-options
[Brotli decompressor options]: #decompressor-options
[Brotli parameters]: #brotli-constants
[Cyclic redundancy check]: https://en.wikipedia.org/wiki/Cyclic_redundancy_check
[GNU]: https://www.gnu.org/software/tar/manual/html_node/Standard.html
[Memory usage tuning]: #memory-usage-tuning
[RFC 1952]: https://www.rfc-editor.org/rfc/rfc1952.html
[RFC 3720]: https://www.rfc-editor.org/rfc/rfc3720.html
[RFC 7932]: https://www.rfc-editor.org/rfc/rfc7932.html
[Streams API]: stream.md
[Zstd compressor options]: #compressor-options-1
[Zstd decompressor options]: #decompressor-options-1
[Zstd parameters]: #zstd-constants
[`.flush()`]: #zlibflushkind-callback
[`Accept-Encoding`]: https://www.w3.org/Protocols/rfc2616/rfc2616-sec14.html#sec14.3
[`BrotliCompress`]: #class-zlibbrotlicompress
[`BrotliDecompress`]: #class-zlibbrotlidecompress
[`Content-Encoding`]: https://www.w3.org/Protocols/rfc2616/rfc2616-sec14.html#sec14.11
[`DeflateRaw`]: #class-zlibdeflateraw
[`Deflate`]: #class-zlibdeflate
[`ERR_INVALID_STATE`]: errors.md#err_invalid_state
[`ERR_TAR_INVALID_ARCHIVE`]: errors.md#err_tar_invalid_archive
[`ERR_TAR_INVALID_ENTRY`]: errors.md#err_tar_invalid_entry
[`ERR_TAR_UNSAFE_ENTRY`]: errors.md#err_tar_unsafe_entry
[`ERR_TAR_UNSUPPORTED_FEATURE`]: errors.md#err_tar_unsupported_feature
[`ERR_ZIP_ARCHIVE_TOO_LARGE`]: errors.md#err_zip_archive_too_large
[`ERR_ZIP_ENTRY_CORRUPT`]: errors.md#err_zip_entry_corrupt
[`ERR_ZIP_ENTRY_NOT_FOUND`]: errors.md#err_zip_entry_not_found
[`ERR_ZIP_ENTRY_TOO_LARGE`]: errors.md#err_zip_entry_too_large
[`ERR_ZIP_INVALID_ARCHIVE`]: errors.md#err_zip_invalid_archive
[`ERR_ZIP_NOT_WRITABLE`]: errors.md#err_zip_not_writable
[`ERR_ZIP_UNSUPPORTED_FEATURE`]: errors.md#err_zip_unsupported_feature
[`Gunzip`]: #class-zlibgunzip
[`Gzip`]: #class-zlibgzip
[`InflateRaw`]: #class-zlibinflateraw
[`Inflate`]: #class-zlibinflate
[`TarEntry`]: #class-zlibtarentry
[`UV_THREADPOOL_SIZE`]: cli.md#uv_threadpool_sizesize
[`Unzip`]: #class-zlibunzip
[`ZipBuffer`]: #class-zlibzipbuffer
[`ZipEntry`]: #class-zlibzipentry
[`ZipFile`]: #class-zlibzipfile
[`ZlibBase`]: #class-zlibzlibbase
[`ZstdCompress`]: #class-zlibzstdcompress
[`ZstdDecompress`]: #class-zlibzstddecompress
[`buffer.kMaxLength`]: buffer.md#bufferkmaxlength
[`deflateInit2` and `inflateInit2`]: https://zlib.net/manual.html#Advanced
[`new zlib.TarParser()`]: #new-zlibtarparseroptions
[`node:stream/iter`]: stream_iter.md
[`pipeTo()`]: stream_iter.md#pipetosource-transforms-writer-options
[`pipeline()`]: stream.md#streampipelinesource-transforms-destination-callback
[`pull()`]: stream_iter.md#pullsource-transforms-options
[`stream.Transform`]: stream.md#class-streamtransform
[`tarEntry.body`]: #tarentrybody
[`tarParser.skip()`]: #tarparserskipn
[`tarParser.skippable`]: #tarparserskippable
[`tarParser.write()`]: #tarparserwritechunk
[`zipBuffer.add()`]: #zipbufferaddfilename-data-options
[`zipBuffer.addSync()`]: #zipbufferaddsyncfilename-data-options
[`zipBuffer.comment`]: #zipbuffercomment
[`zipBuffer.toBuffer()`]: #zipbuffertobufferoptions
[`zipBuffer.toBufferSync()`]: #zipbuffertobuffersyncoptions
[`zipEntry.compressed`]: #zipentrycompressed
[`zipEntry.content()`]: #zipentrycontentoptions
[`zipEntry.contentIterator()`]: #zipentrycontentiteratoroptions
[`zipEntry.contentSync()`]: #zipentrycontentsyncoptions
[`zipEntry.crc32`]: #zipentrycrc32
[`zipEntry.isDirectory`]: #zipentryisdirectory
[`zipEntry.isSymlink`]: #zipentryissymlink
[`zipEntry.modified`]: #zipentrymodified
[`zipEntry.nameBuffer`]: #zipentrynamebuffer
[`zipEntry.name`]: #zipentryname
[`zipEntry.rawContent()`]: #zipentryrawcontentoptions
[`zipFile.add()`]: #zipfileaddfilename-data-options
[`zipFile.addEntry()`]: #zipfileaddentryentry
[`zipFile.close()`]: #zipfileclose
[`zipFile.closeSync()`]: #zipfileclosesync
[`zipFile.comment`]: #zipfilecomment
[`zipFile.compact()`]: #zipfilecompactcomment
[`zipFile.delete()`]: #zipfiledeletename
[`zipFile.entries()`]: #zipfileentries
[`zipFile.forEach()`]: #zipfileforeachcallback-thisarg
[`zipFile.get()`]: #zipfilegetname
[`zipFile.stream()`]: #zipfilestreamname-options
[`zipFile.values()`]: #zipfilevalues
[`zlib.TarEntry.create()`]: #static-method-zlibtarentrycreatepath-data-options
[`zlib.TarEntry.createStream()`]: #static-method-zlibtarentrycreatestreampath-source-options
[`zlib.TarParser`]: #class-zlibtarparser
[`zlib.ZipEntry.create()`]: #static-method-zlibzipentrycreatefilename-data-options
[`zlib.ZipEntry.createStream()`]: #static-method-zlibzipentrycreatestreamfilename-source-options
[`zlib.ZipEntry.createSymlink()`]: #static-method-zlibzipentrycreatesymlinkfilename-target-options
[`zlib.ZipEntry.createSync()`]: #static-method-zlibzipentrycreatesyncfilename-data-options
[`zlib.ZipFile.open()`]: #static-method-zlibzipfileopenfilename-options
[`zlib.crc32()`]: #zlibcrc32data-value
[`zlib.createGunzip()`]: #zlibcreategunzipoptions
[`zlib.createGzip()`]: #zlibcreategzipoptions
[`zlib.createTarArchive()`]: #zlibcreatetararchiveentries-options
[`zlib.createTarArchiveSync()`]: #zlibcreatetararchivesyncentries-options
[`zlib.createZipArchive()`]: #zlibcreateziparchiveentries-options
[`zlib.createZipArchiveSync()`]: #zlibcreateziparchivesyncentries-options
[`zlib.extractTar()`]: #zlibextracttarsource-options
[`zlib.extractTarSync()`]: #zlibextracttarsyncsource-options
[`zlib.getMaxZipContentSize()`]: #zlibgetmaxzipcontentsize
[`zlib.gunzip()`]: #zlibgunzipbuffer-options-callback
[`zlib.listTar()`]: #zliblisttarsource-options
[`zlib.tarEntries()`]: #zlibtarentriessource-options
[`zlib.zstdCompress()`]: #zlibzstdcompressbuffer-options-callback
[convenience methods]: #convenience-methods
[node-tar]: https://github.com/isaacs/node-tar
[pax]: https://pubs.opengroup.org/onlinepubs/9799919799/utilities/pax.html#tag_20_94_13_01
[ustar]: https://pubs.opengroup.org/onlinepubs/9799919799/utilities/pax.html#tag_20_94_13_06
[v7]: https://man.freebsd.org/cgi/man.cgi?query=tar&sektion=5
[zlib documentation]: https://zlib.net/manual.html#Constants
[zlib.createGzip example]: #zlib
