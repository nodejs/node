'use strict';
const { skipIfSQLiteMissing } = require('../common');
skipIfSQLiteMissing();

const { test } = require('node:test');
const { Database } = require('node:sqlite');
const { existsSync } = require('node:fs');
const { pathToFileURL } = require('node:url');
const { nextDb } = require('../sqlite/next-db.js');

function cannotEnableWal(mode) {
  return `Cannot enable WAL mode for this database (journal_mode is "${mode}").`;
}
const kReadOnlyConflict =
  'The "options.wal" option cannot be true when "options.readOnly" is true.';

function journalMode(db) {
  return db.prepare('PRAGMA journal_mode').get().journal_mode;
}

test('file database stays in delete mode by default', (t) => {
  const db = new Database(nextDb());
  t.after(() => db.close());
  t.assert.strictEqual(journalMode(db), 'delete');
});

test('in-memory database stays in memory mode by default', (t) => {
  const db = new Database(':memory:');
  t.after(() => db.close());
  t.assert.strictEqual(journalMode(db), 'memory');
});

test('options.wal enables WAL mode on a file database', (t) => {
  const db = new Database(nextDb(), { wal: true });
  t.after(() => db.close());
  t.assert.strictEqual(journalMode(db), 'wal');

  db.exec(`
    CREATE TABLE todos (
      id INTEGER PRIMARY KEY,
      title TEXT NOT NULL,
      completed INTEGER NOT NULL
    );
    INSERT INTO todos (title, completed) VALUES ('buy milk', 0);
  `);
  const row = db.prepare('SELECT title, completed FROM todos').get();
  t.assert.strictEqual(row.title, 'buy milk');
  t.assert.strictEqual(row.completed, 0);
});

test('options.wal false leaves the default journal mode unchanged', (t) => {
  const db = new Database(nextDb(), { wal: false });
  t.after(() => db.close());
  t.assert.strictEqual(journalMode(db), 'delete');
});

test('options.wal is applied when the database is opened later', (t) => {
  const db = new Database(nextDb(), { wal: true, open: false });
  t.after(() => {
    if (db.isOpen) db.close();
  });
  t.assert.strictEqual(db.isOpen, false);
  db.open();
  t.assert.strictEqual(journalMode(db), 'wal');
});

test('options.wal is applied again across close() and open()', (t) => {
  const db = new Database(nextDb(), { wal: true });
  t.after(() => {
    if (db.isOpen) db.close();
  });
  db.exec('PRAGMA journal_mode = DELETE');
  t.assert.strictEqual(journalMode(db), 'delete');
  db.close();
  db.open();
  t.assert.strictEqual(journalMode(db), 'wal');
});

test('options.wal false does not disable WAL on an existing database', (t) => {
  const path = nextDb();
  const created = new Database(path, { wal: true });
  created.close();

  const db = new Database(path);
  t.after(() => db.close());
  t.assert.strictEqual(journalMode(db), 'wal');

  const explicit = new Database(path, { wal: false });
  t.after(() => explicit.close());
  t.assert.strictEqual(journalMode(explicit), 'wal');
});

test('options.wal true rejects an in-memory database', (t) => {
  t.assert.throws(() => {
    new Database(':memory:', { wal: true });
  }, {
    code: 'ERR_INVALID_ARG_VALUE',
    message: cannotEnableWal('memory'),
  });
});

test('options.wal true rejects a memory URI', (t) => {
  t.assert.throws(() => {
    new Database('file:mem?mode=memory', { wal: true });
  }, {
    code: 'ERR_INVALID_ARG_VALUE',
    message: cannotEnableWal('memory'),
  });
});

test('options.wal true is rejected when open() is deferred', (t) => {
  const db = new Database(':memory:', { wal: true, open: false });
  t.after(() => {
    if (db.isOpen) db.close();
  });
  t.assert.throws(() => {
    db.open();
  }, {
    code: 'ERR_INVALID_ARG_VALUE',
    message: cannotEnableWal('memory'),
  });
  t.assert.strictEqual(db.isOpen, false);
});

test('options.wal reports the journal mode SQLite kept', (t) => {
  const path = nextDb();
  const created = new Database(path);
  created.close();
  // Percent-encode the path. The unusual-characters rerun puts '?' in the
  // directory name, which would otherwise start the URI query and drop
  // immutable=1.
  const url = pathToFileURL(path);
  url.searchParams.set('immutable', '1');
  t.assert.throws(() => {
    new Database(url.toString(), { wal: true });
  }, {
    code: 'ERR_INVALID_ARG_VALUE',
    message: cannotEnableWal('delete'),
  });
});

test('propagates an error thrown by the options.wal getter', (t) => {
  const path = nextDb();
  const error = new Error('wal getter failed');
  t.assert.throws(() => {
    new Database(path, {
      get wal() {
        throw error;
      },
    });
  }, error);
  t.assert.strictEqual(existsSync(path), false);
});

test('options.wal cannot be combined with readOnly', (t) => {
  const path = nextDb();
  t.assert.throws(() => {
    new Database(path, { wal: true, readOnly: true, open: false });
  }, {
    code: 'ERR_INVALID_ARG_VALUE',
    message: kReadOnlyConflict,
  });
  t.assert.strictEqual(existsSync(path), false);
});

test('options.wal must be a boolean', (t) => {
  t.assert.throws(() => {
    new Database(nextDb(), { wal: 'yes' });
  }, {
    code: 'ERR_INVALID_ARG_TYPE',
    message: 'The "options.wal" argument must be a boolean.',
  });
});
