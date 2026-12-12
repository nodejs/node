'use strict';

const { skipIfSQLiteMissing, mustCall, mustNotCall } = require('../common');
skipIfSQLiteMissing();
const assert = require('node:assert');
const { test } = require('node:test');
const { Database } = require('node:sqlite');

// Where setting `code` on a thrown error runs Error.prototype setters,
// closing the database there must not crash run() or get(). Errors created
// with the ERR_* helpers define `code` without running setters, so for those
// the setter must not be called at all.
function closeFromCodeSetter(db, fn, reentry) {
  const close = () => {
    delete Error.prototype.code;
    db.close();
  };
  Object.defineProperty(Error.prototype, 'code', {
    __proto__: null,
    configurable: true,
    get: undefined,
    set: reentry ? mustCall(close) : mustNotCall(),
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
    error: { message: 'UNIQUE constraint failed: t.x' },
    reentry: true,
  },
  {
    name: 'statement.get() failing to convert a row',
    sql: 'SELECT 9007199254740993',
    call: (db, sql) => db.prepare(sql).get(),
    error: { name: 'RangeError', message: /too large/, code: 'ERR_OUT_OF_RANGE' },
    reentry: false,
  },
  {
    name: 'tag store run() failing in sqlite3_step()',
    call: (db) => db.createTagStore().run`INSERT INTO t VALUES (1)`,
    error: { message: 'UNIQUE constraint failed: t.x' },
    reentry: true,
  },
  {
    name: 'tag store get() failing to convert a row',
    call: (db) => db.createTagStore().get`SELECT 9007199254740993`,
    error: { name: 'RangeError', message: /too large/, code: 'ERR_OUT_OF_RANGE' },
    reentry: false,
  },
];

for (const { name, sql, call, error, reentry } of cases) {
  test(`database.close() from an error setter during ${name}`, () => {
    const db = new Database(':memory:');
    db.exec('CREATE TABLE t (x UNIQUE); INSERT INTO t VALUES (1);');

    assert.throws(() => closeFromCodeSetter(db, () => call(db, sql), reentry),
                  error);
    assert.strictEqual(db.isOpen, !reentry);
    if (db.isOpen) db.close();
  });
}
