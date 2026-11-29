'use strict';

const assert = require('node:assert/strict');
const { afterEach, beforeEach, describe, test } = require('node:test');

const vsql = require('..');

describe('createVirtualTable', () => {
  let db;
  beforeEach(() => {
    db = vsql.connect(':memory:');
  });
  afterEach(() => {
    db.close();
  });

  test('returns the rows each time it is read', () => {
    let reads = 0;
    db.createVirtualTable('CREATE VIRTUAL TABLE numbers (n INTEGER, word VARCHAR(10))', () => {
      reads++;
      return [[1, 'one'], [2, 'two']];
    });

    assert.deepEqual(db.all('SELECT * FROM numbers ORDER BY n'),
      [{ N: 1, WORD: 'one' }, { N: 2, WORD: 'two' }]);
    // A join of the table with itself reads it twice.
    assert.deepEqual(db.all('SELECT a.n AS x, b.n AS y FROM numbers a JOIN numbers b ON a.n = b.n + 1'),
      [{ X: 2, Y: 1 }]);
    assert.equal(reads, 3);
  });

  test('is the example in the README', () => {
    db.createVirtualTable(
      'CREATE VIRTUAL TABLE produce (name VARCHAR(50), price NUMERIC(5, 2), organic BOOLEAN, picked DATE)',
      () => [
        ['Apple', '0.42', true, vsql.date('2026-11-20')],
        ['Banana', '0.28', false, vsql.date('2026-11-25')],
        ['Avocado', '1.67', true, null],
      ],
    );

    assert.deepEqual(db.all('SELECT name, price, picked FROM produce WHERE organic ORDER BY price'), [
      { NAME: 'Apple', PRICE: '0.42', PICKED: '2026-11-20' },
      { NAME: 'Avocado', PRICE: '1.67', PICKED: null },
    ]);
  });

  test('takes any iterable', () => {
    db.createVirtualTable('CREATE VIRTUAL TABLE t (n INTEGER, b BOOLEAN, x VARBINARY(10))', function* rows() {
      yield [1, true, Buffer.from([1])];
      yield ['2', null, null];
    });
    db.createVirtualTable('CREATE VIRTUAL TABLE nothing (n INTEGER)', () => new Set());

    assert.deepEqual(db.all('SELECT * FROM t'), [
      { N: 1, B: true, X: Buffer.from([1]) },
      { N: 2, B: null, X: null },
    ]);
    assert.deepEqual(db.all('SELECT * FROM nothing'), []);
  });

  test('has a Date as the type of its column', () => {
    const d = new Date('2026-11-28T10:20:30.5Z');
    db.createVirtualTable(`CREATE VIRTUAL TABLE "a (table" (d DATE, t TIME(3), z TIME(3) WITH TIME ZONE,
      s TIMESTAMP(3), w TIMESTAMP(3) WITH TIME ZONE, v VARCHAR(50))`, () => [[d, d, d, d, d, d]]);

    assert.deepEqual(db.all('SELECT * FROM "a (table"'), [{
      D: '2026-11-28', T: '10:20:30.500', Z: '10:20:30.500+00:00',
      S: '2026-11-28T10:20:30.500', W: '2026-11-28T10:20:30.500+00:00',
      V: '2026-11-28 10:20:30.500+00:00',
    }]);
  });

  test('has NULL for the columns that a row does not have', () => {
    db.createVirtualTable('CREATE VIRTUAL TABLE t (a INTEGER, b INTEGER)', () => [[1], []]);
    assert.deepEqual(db.all('SELECT * FROM t'), [{ A: 1, B: null }, { A: null, B: null }]);

    db.createVirtualTable('CREATE VIRTUAL TABLE u (a INTEGER)', () => [[1, 2]]);
    assert.throws(() => db.all('SELECT * FROM u'), { sqlstate: '07009' });
  });

  test('fails the statement with the error that it throws', () => {
    const error = new vsql.VsqlError('22000', 'no rows today');
    db.createVirtualTable('CREATE VIRTUAL TABLE t (a INTEGER)', () => {
      throw error;
    });
    db.createVirtualTable('CREATE VIRTUAL TABLE u (a INTEGER)', () => [1]);
    db.createVirtualTable('CREATE VIRTUAL TABLE v (a INTEGER)', () => [[Symbol('x')]]);

    assert.throws(() => db.all('SELECT * FROM t'),
      { sqlstate: '22000', message: 'no rows today (SQLSTATE 22000)', cause: error });
    assert.throws(() => db.all('SELECT * FROM u'), (e) => e.sqlstate === '38000'
      && e.message === 'each row of a virtual table must be an array (SQLSTATE 38000)'
      && e.cause instanceof TypeError);
    assert.throws(() => db.all('SELECT * FROM v'), (e) => e.sqlstate === '38000'
      && e.message === 'unsupported type symbol (SQLSTATE 38000)');
  });

  test("can't use its own connection", () => {
    db.createVirtualTable('CREATE VIRTUAL TABLE t (a INTEGER)', () => [[db.get('VALUES 1').COL1]]);

    assert.throws(() => db.all('SELECT * FROM t'), (e) => e.sqlstate === '38000'
      && e.cause instanceof TypeError);
  });

  test('throws for a CREATE VIRTUAL TABLE that is not valid', () => {
    db.run('CREATE TABLE t (a INTEGER)');
    assert.throws(() => db.createVirtualTable('CREATE VIRTUAL TABLE t (a INTEGER)', () => []),
      { sqlstate: '42P07' });
    assert.throws(() => db.createVirtualTable('CREATE TABLE u (a INTEGER)', () => []), {
      sqlstate: '42601',
      message: 'syntax error: must provide a CREATE VIRTUAL TABLE statement (SQLSTATE 42601)' });
    for (const sql of ['CREATE VIRTUAL TABL u (a INTEGER)',
      'CREATE VIRTUAL TABLE u (a INTEGER NOT NULL)']) {
      assert.throws(() => db.createVirtualTable(sql, () => []), { sqlstate: '42601' });
    }
    // It's only for registering a virtual table.
    assert.throws(() => db.run('CREATE VIRTUAL TABLE u (a INTEGER)'), { sqlstate: '42601' });
    assert.throws(() => db.createVirtualTable(1, () => []), {
      name: 'TypeError', message: 'the CREATE VIRTUAL TABLE must be a string' });
    assert.throws(() => db.createVirtualTable('CREATE VIRTUAL TABLE u (a INTEGER)'), {
      name: 'TypeError', message: 'fn must be a function' });
  });
});
