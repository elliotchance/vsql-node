'use strict';

const assert = require('node:assert/strict');
const { afterEach, beforeEach, describe, test } = require('node:test');

const vsql = require('..');

// throwsWith asserts that fn throws a VsqlError with the SQLSTATE and message,
// and returns it.
function throwsWith(fn, sqlstate, message) {
  let error;
  assert.throws(fn, (e) => {
    error = e;
    return e instanceof vsql.VsqlError && e.sqlstate === sqlstate
      && e.message === `${message} (SQLSTATE ${sqlstate})`;
  });

  return error;
}

// create is the CREATE FUNCTION for a JavaScript function with the signature
// ("name(type, ...) RETURNS type").
function create(signature) {
  return `CREATE FUNCTION ${signature} LANGUAGE C NO SQL EXTERNAL`;
}

describe('createFunction', () => {
  let db;
  beforeEach(() => {
    db = vsql.connect(':memory:');
  });
  afterEach(() => {
    db.close();
  });

  test('is called with the arguments and returns the result', () => {
    db.createFunction(create('no_pennies(amount DOUBLE PRECISION) RETURNS DOUBLE PRECISION'), (amount) => {
      if (amount === null) {
        return null;
      }
      return Math.round(amount / 0.05) * 0.05;
    });

    assert.deepEqual(db.all('VALUES no_pennies(3.47), no_pennies(CAST(NULL AS FLOAT))'),
      [{ COL1: 3.45 }, { COL1: null }]);
    assert.deepEqual(db.get('VALUES no_pennies(?)', [5.99]), { COL1: 6 });
  });

  test('is the example in the README', () => {
    db.createFunction(`CREATE FUNCTION no_pennies(amount DOUBLE PRECISION)
      RETURNS DOUBLE PRECISION LANGUAGE C NO SQL EXTERNAL`, (amount) => {
      if (amount === null) {
        return null;
      }
      if (amount < 0) {
        throw new vsql.VsqlError('22003', 'amount is negative');
      }
      return Math.round(amount / 0.05) * 0.05;
    });
    db.run('CREATE TABLE products (product_name VARCHAR(100), price FLOAT)');
    db.run(`INSERT INTO products (product_name, price) VALUES ('Ice Cream', 5.99),
      ('Ham Sandwich', 3.47), ('Bagel', 1.25)`);

    assert.deepEqual(db.all('SELECT product_name, no_pennies(price) AS total FROM products')
      .map((r) => [r.PRODUCT_NAME, r.TOTAL.toFixed(2)]),
    [['Ice Cream', '6.00'], ['Ham Sandwich', '3.45'], ['Bagel', '1.25']]);
    throwsWith(() => db.get('VALUES no_pennies(-1.0)'), '22003', 'amount is negative');
  });

  test('converts each argument like a column', () => {
    const long = 'é'.repeat(300);
    const octets = Buffer.alloc(300, 7);
    let args;
    // Each argument is cast to its parameter type, so TIME(3) is 10:20:30.500 and
    // TIMESTAMP WITH TIME ZONE has 6 digits of fractional seconds (vsql#2092).
    // A DECFLOAT without a precision has a precision of 0 (vsql#1946).
    db.createFunction(create(`f(SMALLINT, a INTEGER, "b" BIGINT, c REAL, DOUBLE PRECISION, d NUMERIC(5, 2),
      DECFLOAT(34), BOOLEAN, e CHARACTER(2), VARCHAR(1000), CLOB, BINARY(2), x VARBINARY(1000),
      BLOB, DATE, t TIME(3), TIME WITH TIME ZONE, TIMESTAMP(3), TIMESTAMP WITH TIME ZONE)
      RETURNS INTEGER`),
    (...a) => {
      args = a;
      return a.length;
    });

    assert.deepEqual(db.get(`VALUES f(CAST(1 AS SMALLINT), 2, 3, 1.5, 2.5, 1.25, 1.5, TRUE,
      'ab', ?, 'z', X'0102', ?, X'03', DATE '2026-11-28',
      TIME '10:20:30.5', TIME '10:20:30+05:30', TIMESTAMP '2026-11-28 10:20:30.5',
      TIMESTAMP '2026-11-28 10:20:30+05:30')`,
    [long, octets]), { COL1: 19 });
    assert.deepEqual(args, [1, 2, 3, 1.5, 2.5, '1.25', '1.5', true, 'ab', long, 'z',
      Buffer.from([1, 2]), octets, Buffer.from([3]), '2026-11-28', '10:20:30.500',
      '10:20:30+05:30', '2026-11-28T10:20:30.500', '2026-11-28T10:20:30.000000+05:30']);
  });

  test('converts a NULL argument of each kind to null', () => {
    let args;
    db.createFunction(create('f(INTEGER, BIGINT, REAL, FLOAT, BOOLEAN, VARCHAR(10), VARBINARY(10), DATE) RETURNS INTEGER'),
      (...a) => {
        args = a;
      });

    assert.deepEqual(db.get(`VALUES f(CAST(NULL AS INTEGER), CAST(NULL AS BIGINT),
      CAST(NULL AS REAL), CAST(NULL AS FLOAT), CAST(NULL AS BOOLEAN), CAST(NULL AS VARCHAR(10)),
      CAST(NULL AS VARBINARY(10)), CAST(NULL AS DATE))`), { COL1: null });
    assert.deepEqual(args, [null, null, null, null, null, null, null, null]);
  });

  test('reads a BIGINT as a number, or a bigint with { bigint: true }', () => {
    db.createFunction(create('f(x BIGINT) RETURNS VARCHAR(100)'), (x) => `${typeof x} ${x}`);
    assert.deepEqual(db.get('VALUES f(9007199254740991)'), { COL1: 'number 9007199254740991' });
    assert.deepEqual(db.get('VALUES f(-9007199254740991)'), { COL1: 'number -9007199254740991' });

    const error = throwsWith(() => db.get('VALUES f(9007199254740992)'), '38000',
      'a BIGINT is out of the range of a number, connect with { bigint: true } to read it as a bigint');
    assert.ok(error.cause instanceof RangeError);
    throwsWith(() => db.get('VALUES f(-9007199254740992)'), '38000',
      'a BIGINT is out of the range of a number, connect with { bigint: true } to read it as a bigint');

    const big = vsql.connect(':memory:', { bigint: true });
    try {
      big.createFunction(create('f(x BIGINT) RETURNS VARCHAR(100)'), (x) => `${typeof x} ${x}`);
      assert.deepEqual(big.get('VALUES f(9007199254740993)'), { COL1: 'bigint 9007199254740993' });
    } finally {
      big.close();
    }
  });

  test('returns a value of each type', () => {
    db.createFunction(create('b() RETURNS BIGINT'), () => 9007199254740993n);
    db.createFunction(create('o() RETURNS BOOLEAN'), () => true);
    db.createFunction(create('x() RETURNS VARBINARY(10)'), () => Buffer.from([1, 2]));
    db.createFunction(create('d() RETURNS DATE'), () => vsql.date('2026-11-28'));
    // A function without arguments that returns a NUMERIC panics (vsql#1938).
    db.createFunction(create('n(x INTEGER) RETURNS NUMERIC(5, 2)'), () => '1.5');
    db.createFunction(create('i() RETURNS INTEGER'), () => '12');
    db.createFunction(create('u() RETURNS INTEGER'), () => undefined);
    db.createFunction(create('e() RETURNS VARCHAR(10)'), () => '');

    const big = vsql.connect(':memory:', { bigint: true });
    try {
      big.createFunction(create('b() RETURNS BIGINT'), () => 9007199254740993n);
      assert.deepEqual(big.get('VALUES b()'), { COL1: 9007199254740993n });
    } finally {
      big.close();
    }
    assert.deepEqual(db.get('VALUES (o(), x(), d(), n(1), i(), u(), e())'),
      { COL1: true, COL2: Buffer.from([1, 2]), COL3: '2026-11-28', COL4: '1.50', COL5: 12,
        COL6: null, COL7: '' });
  });

  test('returns a Date as the return type', () => {
    const d = new Date('2026-11-28T10:20:30.5Z');
    for (const [i, type] of ['DATE', 'TIME(3)', 'TIME(3) WITH TIME ZONE', 'TIMESTAMP(3)',
      'TIMESTAMP(3) WITH TIME ZONE', 'VARCHAR(50)'].entries()) {
      db.createFunction(create(`f${i + 1}(x INTEGER) RETURNS ${type}`), () => d);
    }
    db.createFunction(create('invalid(x INTEGER) RETURNS DATE'), () => new Date(NaN));
    db.createFunction(create('far(x INTEGER) RETURNS DATE'), () => new Date('+010000-01-01T00:00:00Z'));

    assert.deepEqual(db.get('VALUES (f1(1), f2(1), f3(1), f4(1), f5(1), f6(1))'), {
      COL1: '2026-11-28', COL2: '10:20:30.500', COL3: '10:20:30.500+00:00',
      COL4: '2026-11-28T10:20:30.500', COL5: '2026-11-28T10:20:30.500+00:00',
      COL6: '2026-11-28 10:20:30.500+00:00',
    });
    for (const name of ['invalid', 'far']) {
      assert.throws(() => db.get(`VALUES ${name}(1)`), (e) => e.sqlstate === '38000'
        && e.message.startsWith('invalid Date: ') && e.cause instanceof RangeError);
    }
  });

  test('can have the same name with other parameter types', () => {
    db.createFunction(create('f(x INTEGER) RETURNS VARCHAR(10)'), () => 'integer');
    db.createFunction(create('f(x VARCHAR(10)) RETURNS VARCHAR(10)'), () => 'varchar');
    db.createFunction(create('g() RETURNS INTEGER'), () => 1);

    assert.deepEqual(db.get("VALUES (f(1), f('a'), g())"),
      { COL1: 'integer', COL2: 'varchar', COL3: 1 });
    throwsWith(() => db.createFunction(create('f(y INTEGER) RETURNS INTEGER'), () => 1), '42723',
      'duplicate function: F(INTEGER)');
  });

  test('throws for a CREATE FUNCTION that is not valid', () => {
    throwsWith(() => db.createFunction('f() INTEGER', () => 1), '42601',
      'syntax error: unexpected identifier at line 1, column 1 near "f("');
    throwsWith(() => db.createFunction('CREATE FUNCTION f() RETURNS INTEGER NO SQL EXTERNAL', () => 1),
      '42601', 'syntax error: an EXTERNAL function must have a LANGUAGE other than SQL, '
        + 'such as LANGUAGE C');
    throwsWith(() => db.createFunction('CREATE FUNCTION f() RETURNS INTEGER LANGUAGE C EXTERNAL',
      () => 1), '42601',
    'syntax error: CREATE FUNCTION must have an <SQL-data access indication>, such as NO SQL');
    for (const sql of [
      create('f(nope) RETURNS INTEGER'),
      create('f(x nope) RETURNS INTEGER'),
      create('f(INTEGER RETURNS INTEGER'),
      create('f() RETURNS nope'),
      create('f()'),
    ]) {
      assert.throws(() => db.createFunction(sql, () => 1), { sqlstate: '42601' });
    }
    throwsWith(() => db.createFunction(create('f() RETURNS INTEGER DETERMINISTIC'), () => 1), '0A000',
      'DETERMINISTIC is not supported for CREATE FUNCTION');
    throwsWith(() => db.createFunction(create('other.f() RETURNS INTEGER'), () => 1), '0A000',
      'a function can only be in the VSQL schema');
    // It's only for registering a function.
    throwsWith(() => db.run(create('f() RETURNS INTEGER')), '0A000',
      'CREATE FUNCTION can only register a C function, see VSQLCreateFunction');
    assert.throws(() => db.createFunction(1, () => 1), {
      name: 'TypeError', message: 'the CREATE FUNCTION must be a string' });
    assert.throws(() => db.createFunction(create('f() RETURNS INTEGER'), 1), {
      name: 'TypeError', message: 'fn must be a function' });
  });

  test('has the characteristics of its CREATE FUNCTION', () => {
    const calls = [];
    db.createFunction(`CREATE FUNCTION VSQL."a (b"(x INTEGER) RETURNS INTEGER
      NO SQL RETURNS NULL ON NULL INPUT LANGUAGE C EXTERNAL NAME ab PARAMETER STYLE SQL
      EXTERNAL SECURITY DEFINER`, (x) => {
      calls.push(x);
      return x + 1;
    });
    db.createFunction(create('d(x INTEGER) RETURNS DATE CALLED ON NULL INPUT NOT DETERMINISTIC'),
      () => new Date('2026-11-28T10:20:30Z'));

    // RETURNS NULL ON NULL INPUT isn't called for a NULL.
    assert.deepEqual(db.all(`VALUES ("a (b"(CAST(NULL AS INTEGER)), d(CAST(NULL AS INTEGER))),
      ("a (b"(2), d(1))`),
      [{ COL1: null, COL2: '2026-11-28' }, { COL1: 3, COL2: '2026-11-28' }]);
    assert.deepEqual(calls, [2]);
    assert.deepEqual(db.all(`SELECT routine_name, external_name FROM information_schema.routines
      WHERE routine_name IN ('a (b', 'D') ORDER BY routine_name`),
    [{ ROUTINE_NAME: 'D', EXTERNAL_NAME: 'D' }, { ROUTINE_NAME: 'a (b', EXTERNAL_NAME: 'AB' }]);
  });

  test('converts an interval argument like a column', () => {
    let args;
    db.createFunction(create(`f(i INTERVAL DAY(3) TO SECOND(2), INTERVAL YEAR TO MONTH)
      RETURNS INTERVAL HOUR TO MINUTE`), (...a) => {
      args = a;
      return '3:04';
    });

    assert.deepEqual(db.get(`VALUES f(INTERVAL '1 02:03:04.5' DAY TO SECOND,
      INTERVAL '-1-02' YEAR TO MONTH)`), { COL1: '3:04' });
    // The argument is cast to INTERVAL DAY(3) TO SECOND(2) (vsql#2092).
    assert.deepEqual(args, ['1 02:03:04.50', '-1-02']);
  });

  test('returns an interval as a value or a literal', () => {
    db.createFunction(create('v(x INTEGER) RETURNS INTERVAL DAY(3) TO SECOND(2)'),
      () => '-3 04:05:06.5');
    db.createFunction(create('l() RETURNS INTERVAL YEAR TO MONTH'),
      () => "INTERVAL '1-2' YEAR TO MONTH");
    db.createFunction(create('s(x INTERVAL SECOND(2, 3)) RETURNS INTERVAL SECOND(2, 3)'),
      (x) => x);

    assert.deepEqual(db.get("VALUES (v(1), l(), s(INTERVAL '12.345' SECOND(2, 3)), s(?))",
      ['-1.5']), { COL1: '-3 04:05:06.50', COL2: '1-02', COL3: '12.345', COL4: '-1.500' });
    db.createFunction(create('x() RETURNS INTERVAL YEAR'), () => 'one year');
    throwsWith(() => db.get('VALUES x()'), '22006', 'invalid interval format');
  });

  test('is the interval example in the README', () => {
    db.createFunction(`CREATE FUNCTION weeks(n INTEGER) RETURNS INTERVAL DAY(5)
      LANGUAGE C NO SQL EXTERNAL`, (n) => `INTERVAL '${n * 7}' DAY`);
    db.createFunction(`CREATE FUNCTION days(i INTERVAL DAY(5)) RETURNS INTEGER
      LANGUAGE C NO SQL EXTERNAL`, (i) => Number(i));

    assert.deepEqual(db.get('VALUES (weeks(3), days(weeks(3)))'), { COL1: '21', COL2: 21 });
  });

  test('passes a character string as a CLOB and a binary string as a BLOB', () => {
    db.createFunction(create('c(x CLOB) RETURNS INTEGER'), (x) => x.length);
    db.createFunction(create('b(x BLOB) RETURNS INTEGER'), (x) => x.length);

    assert.deepEqual(db.get(`VALUES (c('abc'), c(CAST('ab' AS VARCHAR(10))), c(?),
      b(X'0102'), b(?))`, ['abcd', Buffer.from([1, 2, 3])]),
    { COL1: 3, COL2: 2, COL3: 4, COL4: 2, COL5: 3 });
  });

  test('fails the statement with the error that it throws', () => {
    const errors = [
      new vsql.VsqlError('22003', 'amount is negative'),
      new vsql.VsqlError('22012', 'division by zero'),
      new Error('no SQLSTATE'),
      // Only a VsqlError has its own SQLSTATE.
      Object.assign(new Error('not a VsqlError'), { sqlstate: '22003' }),
      new vsql.VsqlError('01000', 'a warning'),
      new vsql.VsqlError('02000', 'no data'),
      new vsql.VsqlError('00000', 'success'),
      new vsql.VsqlError('2200a', 'a lower case SQLSTATE'),
      'a string',
      null,
    ];
    let error;
    db.createFunction(create('f() RETURNS INTEGER'), () => {
      throw error;
    });

    const expected = [
      ['22003', 'amount is negative'],
      ['22012', 'division by zero'],
      ['38000', 'no SQLSTATE'],
      ['38000', 'not a VsqlError'],
      ['38000', 'a warning'],
      ['38000', 'no data'],
      ['38000', 'success'],
      ['38000', 'a lower case SQLSTATE'],
      ['38000', 'a string'],
      ['38000', 'null'],
    ];
    for (const [i, [sqlstate, message]] of expected.entries()) {
      error = errors[i];
      assert.equal(throwsWith(() => db.get('VALUES f()'), sqlstate, message).cause, error);
    }

    // The cause is only for the error that the function threw.
    const e = throwsWith(() => db.get('VALUES 1 / 0'), '22012', 'division by zero');
    assert.equal(e.cause, undefined);
  });

  test("can't be async", () => {
    db.createFunction(create('f() RETURNS INTEGER'), async () => 1);

    const error = throwsWith(() => db.get('VALUES f()'), '38000', 'unsupported type Promise');
    assert.ok(error.cause instanceof TypeError);
  });

  test("can't use its own connection", () => {
    db.run('CREATE TABLE t (x INTEGER)');
    db.run('INSERT INTO t (x) VALUES (1), (2)');
    const stmt = db.prepare('VALUES 1');
    const rows = db.prepare('SELECT x FROM t').iterate();
    rows.next();
    const uses = [
      () => db.get('VALUES 1'),
      () => db.close(),
      () => stmt.close(),
      () => rows.next(),
    ];
    let use;
    db.createFunction(create('f() RETURNS INTEGER'), () => use());

    for (use of uses) {
      const error = throwsWith(() => db.get('VALUES f()'), '38000',
        "a connection can't be used by its own functions or virtual tables");
      assert.ok(error.cause instanceof TypeError);
    }

    // Everything still works afterwards, except the iterator, which was
    // finished by the error.
    assert.deepEqual(rows.next(), { done: true, value: undefined });
    stmt.close();
    assert.deepEqual(db.get('VALUES 1'), { COL1: 1 });
    assert.equal(db.open, true);
  });

  test('can use another connection', () => {
    const other = vsql.connect(':memory:');
    try {
      db.createFunction(create('f() RETURNS INTEGER'), () => other.get('VALUES 5').COL1);
      assert.deepEqual(db.get('VALUES f()'), { COL1: 5 });
    } finally {
      other.close();
    }
  });

  test("can't be registered on a closed connection", () => {
    db.close();
    assert.throws(() => db.createFunction(create('f() RETURNS INTEGER'), () => 1), {
      name: 'TypeError', message: 'the connection is closed' });
  });

  test('is only on its own connection', () => {
    db.createFunction(create('f() RETURNS INTEGER'), () => 1);
    const other = vsql.connect(':memory:');
    try {
      assert.throws(() => other.get('VALUES f()'), { sqlstate: '42883' });
    } finally {
      other.close();
    }
  });
});
