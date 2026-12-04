'use strict';

const common = require('../common');
const assert = require('assert');
const { Duplex, duplexPair } = require('stream');

{
  const pair = duplexPair();

  assert(pair[0] instanceof Duplex);
  assert(pair[1] instanceof Duplex);
  assert.notStrictEqual(pair[0], pair[1]);
}

{
  // Verify that the iterable for array assignment works
  const [ clientSide, serverSide ] = duplexPair();
  assert(clientSide instanceof Duplex);
  assert(serverSide instanceof Duplex);
  clientSide.on(
    'data',
    common.mustCall((d) => assert.strictEqual(`${d}`, 'foo'))
  );
  clientSide.on('end', common.mustNotCall());
  serverSide.write('foo');
}

{
  const [ clientSide, serverSide ] = duplexPair();
  assert(clientSide instanceof Duplex);
  assert(serverSide instanceof Duplex);
  serverSide.on(
    'data',
    common.mustCall((d) => assert.strictEqual(`${d}`, 'foo'))
  );
  serverSide.on('end', common.mustCall());
  clientSide.end('foo');
}

{
  const [ serverSide, clientSide ] = duplexPair();
  serverSide.cork();
  serverSide.write('abc');
  serverSide.write('12');
  serverSide.end('\n');
  serverSide.uncork();
  let characters = '';
  clientSide.on('readable', function() {
    for (let segment; (segment = this.read()) !== null;)
      characters += segment;
  });
  clientSide.on('end', common.mustCall(function() {
    assert.strictEqual(characters, 'abc12\n');
  }));
}

// Test the case where the _write never calls [kCallback]
// because a zero-size push doesn't trigger a _read
{
  const [ serverSide, clientSide ] = duplexPair();
  serverSide.write('');
  serverSide.write('12');
  serverSide.write('');
  serverSide.write('');
  serverSide.end('\n');
  let characters = '';
  clientSide.on('readable', function() {
    for (let segment; (segment = this.read()) !== null;)
      characters += segment;
  });
  clientSide.on('end', common.mustCall(function() {
    assert.strictEqual(characters, '12\n');
  }));
}

// Test objectMode with zero-length objects and undefined
{
  const [ serverSide, clientSide ] = duplexPair({ objectMode: true });
  const expected = [{ length: 0 }, [], '', 0, false, undefined, 'ok'];
  const received = [];

  clientSide.on('data', (chunk) => {
    received.push(chunk);
  });
  clientSide.on('end', common.mustCall(() => {
    assert.deepStrictEqual(received, expected);
  }));

  for (const chunk of expected) {
    serverSide.write(chunk);
  }
  serverSide.end();
}

// Test writableObjectMode with a byte-mode peer
{
  const [ serverSide, clientSide ] = duplexPair({
    writableObjectMode: true,
    readableHighWaterMark: 0,
  });
  serverSide.write('', common.mustSucceed(() => {
    serverSide.write([], common.mustSucceed(() => {
      serverSide.write(undefined, common.mustSucceed(() => {
        serverSide.end('ok');

        let characters = '';
        clientSide.on('data', (chunk) => {
          characters += chunk;
        });
        clientSide.on('end', common.mustCall(() => {
          assert.strictEqual(characters, 'ok');
        }));
      }));
    }));
  }));
}

// Test readableObjectMode with a byte-mode writer
{
  const [ serverSide, clientSide ] = duplexPair({ readableObjectMode: true });
  const received = [];

  clientSide.on('data', (chunk) => {
    received.push(chunk);
  });
  clientSide.on('end', common.mustCall(() => {
    assert.deepStrictEqual(received, [Buffer.alloc(0), Buffer.from('ok')]);
  }));

  serverSide.write('');
  serverSide.end('ok');
}
