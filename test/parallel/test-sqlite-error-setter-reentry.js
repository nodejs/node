'use strict';

const { skipIfSQLiteMissing, mustNotCall } = require('../common');
skipIfSQLiteMissing();
const assert = require('node:assert');
const { test } = require('node:test');
const { Database } = require('node:sqlite');

// Errors thrown by node:sqlite define `code` as an own property without
// running setters found on the prototype chain. A setter on
// Error.prototype therefore cannot run (for example, closing the database)
// while run() or get() is building the error.
function withCodeSetter(fn) {
  Object.defineProperty(Error.prototype, 'code', {
    __proto__: null,
    configurable: true,
    get: undefined,
    set: mustNotCall(),
  });
  try {
    return fn();
  } finally {
    delete Error.prototype.code;
  }
}

const cases = [
  {
    name: 'statement.run() failing in sqlite3_step()',
    sql: 'INSERT INTO t VALUES (1)',
    call: (db, sql) => db.prepare(sql).run(),
    error: { message: 'UNIQUE constraint failed: t.x', code: 'ERR_SQLITE_ERROR' },
  },
  {
    name: 'statement.get() failing to convert a row',
    sql: 'SELECT 9007199254740993',
    call: (db, sql) => db.prepare(sql).get(),
    error: { name: 'RangeError', message: /too large/, code: 'ERR_OUT_OF_RANGE' },
  },
  {
    name: 'tag store run() failing in sqlite3_step()',
    call: (db) => db.createTagStore().run`INSERT INTO t VALUES (1)`,
    error: { message: 'UNIQUE constraint failed: t.x', code: 'ERR_SQLITE_ERROR' },
  },
  {
    name: 'tag store get() failing to convert a row',
    call: (db) => db.createTagStore().get`SELECT 9007199254740993`,
    error: { name: 'RangeError', message: /too large/, code: 'ERR_OUT_OF_RANGE' },
  },
];

for (const { name, sql, call, error } of cases) {
  test(`error setter is not called during ${name}`, () => {
    const db = new Database(':memory:');
    db.exec('CREATE TABLE t (x UNIQUE); INSERT INTO t VALUES (1);');

    assert.throws(() => withCodeSetter(() => call(db, sql)), (err) => {
      assert.ok(Object.hasOwn(err, 'code'));
      assert.throws(() => { throw err; }, error);
      return true;
    });
    assert.strictEqual(db.isOpen, true);
    db.close();
  });
}
