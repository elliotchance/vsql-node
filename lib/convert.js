'use strict';

// Converting parameters to the values that lib.execute binds, and the values
// of columns to JavaScript.

const lib = require('./binding');

const BIGINT_MIN = -(2n ** 63n);
const BIGINT_MAX = 2n ** 63n - 1n;

// sqlValueToken is given to the constructor of SqlValue by sqlValue, which is
// only called by numeric, date, time and timestamp (after they check the
// value). SqlValue is exported (for instanceof), but can't be constructed
// without it.
const sqlValueToken = Symbol('SqlValue');

// SqlValue is a parameter that's sent as a particular SQL type, from numeric,
// date, time or timestamp. A string is cast to the type of the parameter
// (which vsql works out from where it's used), so these are only needed to send
// a value as a particular type.
class SqlValue {
  constructor(token, type, parameterType, columnSize, decimalDigits, value) {
    if (token !== sqlValueToken) {
      throw new TypeError('SqlValue can only be made by numeric, date, time or timestamp');
    }
    this.type = type;
    this.value = value;
    this.param = [lib.SQL_CHAR, parameterType, columnSize, decimalDigits, value];
    Object.freeze(this);
  }

  toString() {
    return this.value;
  }
}

function sqlValue(type, parameterType, columnSize, decimalDigits, value) {
  return new SqlValue(sqlValueToken, type, parameterType, columnSize, decimalDigits, value);
}

const numericRe = /^([+-]?)(\d*)(?:\.(\d*))?$/;

// numeric is a NUMERIC with the precision and scale of its digits, from a
// string (such as "-12.50"), number or bigint.
function numeric(value) {
  const s = String(value);
  const m = (typeof value === 'string' || typeof value === 'number' || typeof value === 'bigint')
    && numericRe.exec(s);
  if (!m || (m[2] === '' && !m[3])) {
    throw new RangeError(`invalid NUMERIC: ${JSON.stringify(s)}`);
  }

  // vsql counts at least one digit before the decimal point (so 0.25 is
  // NUMERIC(3, 2)).
  const sign = m[1] === '-' ? '-' : '';
  const integer = m[2].replace(/^0+(?=\d)/, '') || '0';
  const fraction = m[3] || '';
  const precision = (integer.replace(/^0+/, '').length || 1) + fraction.length;

  return sqlValue('NUMERIC', lib.SQL_NUMERIC, precision, fraction.length,
    sign + integer + (fraction && `.${fraction}`));
}

const dateRe = /^\d{4}-\d{2}-\d{2}$/;
const timeRe = /^(\d{2}:\d{2}:\d{2})(?:\.(\d{1,6}))?(Z|[+-]\d{2}:?\d{2})?$/;
const timestampRe = /^(\d{4}-\d{2}-\d{2})[T ](\d{2}:\d{2}:\d{2})(?:\.(\d{1,6}))?(Z|[+-]\d{2}:?\d{2})?$/;

function checkString(type, s, re) {
  const m = typeof s === 'string' && re.exec(s);
  if (!m) {
    throw new RangeError(`invalid ${type}: ${JSON.stringify(s)}`);
  }

  return m;
}

// offset is a time zone offset as vsql reads it (such as "+05:30"), from
// "Z", "+0530" or "+05:30".
function offset(s) {
  if (s === 'Z') {
    return '+00:00';
  }

  return s.length === 5 ? `${s.slice(0, 3)}:${s.slice(3)}` : s;
}

// date is a DATE, from "YYYY-MM-DD".
function date(s) {
  checkString('DATE', s, dateRe);

  return sqlValue('DATE', lib.SQL_TYPE_DATE, s.length, 0, s);
}

// time is a TIME, from "HH:MM:SS" with up to 6 fractional digits. It's WITH
// TIME ZONE if it has an offset (such as "+05:30" or "Z").
function time(s) {
  const [, hms, fraction = '', zone] = checkString('TIME', s, timeRe);
  const value = hms + (fraction && `.${fraction}`);
  if (zone === undefined) {
    return sqlValue('TIME', lib.SQL_TYPE_TIME, value.length, fraction.length, value);
  }

  const withZone = value + offset(zone);
  return sqlValue('TIME WITH TIME ZONE', lib.SQL_TYPE_TIME_WITH_TIMEZONE, withZone.length,
    fraction.length, withZone);
}

// timestamp is a TIMESTAMP, from "YYYY-MM-DD HH:MM:SS" (or with a "T") with up
// to 6 fractional digits. It's WITH TIME ZONE if it has an offset (such as
// "+05:30" or "Z").
function timestamp(s) {
  const [, ymd, hms, fraction = '', zone] = checkString('TIMESTAMP', s, timestampRe);
  const value = `${ymd} ${hms}${fraction && `.${fraction}`}`;
  if (zone === undefined) {
    return sqlValue('TIMESTAMP', lib.SQL_TYPE_TIMESTAMP, value.length, fraction.length, value);
  }

  const withZone = value + offset(zone);
  return sqlValue('TIMESTAMP WITH TIME ZONE', lib.SQL_TYPE_TIMESTAMP_WITH_TIMEZONE,
    withZone.length, fraction.length, withZone);
}

// toParams is the parameters for lib.execute, from an array of values.
function toParams(params) {
  if (params === undefined) {
    return [];
  }
  if (!Array.isArray(params)) {
    throw new TypeError('the parameters must be an array (named parameters are not supported)');
  }

  return params.map((value, i) => {
    try {
      return toParam(value);
    } catch (e) {
      e.message = `parameter ${i + 1}: ${e.message}`;
      throw e;
    }
  });
}

// toParam is an array of [valueType, parameterType, columnSize, decimalDigits,
// value] for lib.execute. The value is sent as an SQL type, which is cast to
// the type it's used as. A columnSize of 0 for a string is its number of
// characters.
function toParam(value) {
  // The type doesn't matter for a NULL, since it's cast to the type it's used
  // as.
  if (value === null || value === undefined) {
    return [lib.SQL_CHAR, lib.SQL_VARCHAR, 1, 0, null];
  }

  switch (typeof value) {
    case 'boolean':
      return [lib.SQL_CHAR, lib.SQL_BOOLEAN, 0, 0, value ? 'TRUE' : 'FALSE'];

    case 'number':
      if (Number.isSafeInteger(value)) {
        return [lib.SQL_BIGINT, lib.SQL_BIGINT, 0, 0, value];
      }
      // vsql doesn't have NaN or infinities (a DOUBLE PRECISION that overflows
      // is an error), and they couldn't be read back.
      if (!Number.isFinite(value)) {
        throw new RangeError(`invalid number: ${value}`);
      }
      return [lib.SQL_DOUBLE, lib.SQL_DOUBLE, 0, 0, value];

    case 'bigint':
      if (value >= BIGINT_MIN && value <= BIGINT_MAX) {
        return [lib.SQL_BIGINT, lib.SQL_BIGINT, 0, 0, value];
      }
      return numeric(value).param;

    case 'string':
      // A lone surrogate can't be converted to UTF-8 (it would be replaced
      // with U+FFFD), so a different string would be stored.
      if (!value.isWellFormed()) {
        throw new RangeError('a string has a lone surrogate');
      }
      return [lib.SQL_CHAR, lib.SQL_VARCHAR, 0, 0, value];

    default:
      break;
  }

  if (value instanceof SqlValue) {
    return value.param;
  }

  if (value instanceof Date) {
    const iso = Number.isNaN(value.getTime()) ? '' : value.toISOString();
    if (iso.length !== 24) {
      throw new RangeError(`invalid Date: ${value}`);
    }

    // "YYYY-MM-DDTHH:MM:SS.mmmZ" is "YYYY-MM-DD HH:MM:SS.mmm+00:00".
    return timestamp(iso).param;
  }

  // A binary string is sent as the octets of a Uint8Array (which a Buffer
  // is). The octets of any other view (or an ArrayBuffer) are sent as they are.
  if (value instanceof Uint8Array) {
    return [lib.SQL_BINARY, lib.SQL_VARBINARY, 0, 0, value];
  }
  if (ArrayBuffer.isView(value)) {
    return [lib.SQL_BINARY, lib.SQL_VARBINARY, 0, 0,
      new Uint8Array(value.buffer, value.byteOffset, value.byteLength)];
  }
  if (value instanceof ArrayBuffer || value instanceof SharedArrayBuffer) {
    return [lib.SQL_BINARY, lib.SQL_VARBINARY, 0, 0, new Uint8Array(value)];
  }

  const type = typeof value === 'object' ? value.constructor?.name ?? 'object' : typeof value;
  throw new TypeError(`unsupported type ${type}`);
}

// A DATE, TIME or TIMESTAMP is read as its literal (such as
// "TIMESTAMP '2022-01-02 15:04:05.5+05:30'"). The value is the string inside
// it, with a "T" between the date and time of a TIMESTAMP, so that it's ISO
// 8601 (and can be parsed by Date.parse).
function datetime(s) {
  return s.slice(s.indexOf("'") + 1, -1).replace(' ', 'T');
}

// An interval is also read as its literal (such as
// "INTERVAL '-1-02' YEAR(2) TO MONTH"), and the value is the string inside it.
function interval(s) {
  return s.slice(s.indexOf("'") + 1, s.lastIndexOf("'"));
}

// The name of each interval type, by its concise code.
const intervals = [
  [lib.SQL_INTERVAL_YEAR, 'INTERVAL YEAR'],
  [lib.SQL_INTERVAL_MONTH, 'INTERVAL MONTH'],
  [lib.SQL_INTERVAL_DAY, 'INTERVAL DAY'],
  [lib.SQL_INTERVAL_HOUR, 'INTERVAL HOUR'],
  [lib.SQL_INTERVAL_MINUTE, 'INTERVAL MINUTE'],
  [lib.SQL_INTERVAL_SECOND, 'INTERVAL SECOND'],
  [lib.SQL_INTERVAL_YEAR_TO_MONTH, 'INTERVAL YEAR TO MONTH'],
  [lib.SQL_INTERVAL_DAY_TO_HOUR, 'INTERVAL DAY TO HOUR'],
  [lib.SQL_INTERVAL_DAY_TO_MINUTE, 'INTERVAL DAY TO MINUTE'],
  [lib.SQL_INTERVAL_DAY_TO_SECOND, 'INTERVAL DAY TO SECOND'],
  [lib.SQL_INTERVAL_HOUR_TO_MINUTE, 'INTERVAL HOUR TO MINUTE'],
  [lib.SQL_INTERVAL_HOUR_TO_SECOND, 'INTERVAL HOUR TO SECOND'],
  [lib.SQL_INTERVAL_MINUTE_TO_SECOND, 'INTERVAL MINUTE TO SECOND'],
];

// For each data type (from lib.describeCol): its name, how lib.fetch reads it
// (see binding.c) and the function that converts that to its JavaScript value
// (null if it doesn't need to be converted). A BIGINT is read as 'I', or 'b'
// for a connection with { bigint: true }.
const types = new Map([
  [lib.SQL_SMALLINT, ['SMALLINT', 'i', null]],
  [lib.SQL_INTEGER, ['INTEGER', 'i', null]],
  [lib.SQL_BIGINT, ['BIGINT', 'I', null]],
  [lib.SQL_REAL, ['REAL', 'r', null]],
  [lib.SQL_FLOAT, ['DOUBLE PRECISION', 'd', null]],
  [lib.SQL_DOUBLE, ['DOUBLE PRECISION', 'd', null]],
  [lib.SQL_DECIMAL, ['DECIMAL', 's', null]],
  [lib.SQL_NUMERIC, ['NUMERIC', 's', null]],
  [lib.SQL_DECFLOAT, ['DECFLOAT', 's', null]],
  [lib.SQL_BINARY, ['BINARY', 'x', null]],
  [lib.SQL_VARBINARY, ['BINARY VARYING', 'x', null]],
  [lib.SQL_BLOB, ['BINARY LARGE OBJECT', 'x', null]],
  [lib.SQL_CHAR, ['CHARACTER', 's', null]],
  [lib.SQL_VARCHAR, ['CHARACTER VARYING', 's', null]],
  [lib.SQL_CLOB, ['CHARACTER LARGE OBJECT', 's', null]],
  [lib.SQL_BOOLEAN, ['BOOLEAN', 'o', null]],
  // A JSON value is read as its (compact) JSON text, without parsing it.
  [lib.SQL_JSON, ['JSON', 's', null]],
  [lib.SQL_TYPE_DATE, ['DATE', 's', datetime]],
  [lib.SQL_TYPE_TIME, ['TIME', 's', datetime]],
  [lib.SQL_TYPE_TIME_WITH_TIMEZONE, ['TIME WITH TIME ZONE', 's', datetime]],
  [lib.SQL_TYPE_TIMESTAMP, ['TIMESTAMP', 's', datetime]],
  [lib.SQL_TYPE_TIMESTAMP_WITH_TIMEZONE, ['TIMESTAMP WITH TIME ZONE', 's', datetime]],
  ...intervals.map(([code, name]) => [code, [name, 's', interval]]),
]);

// typeOf is the name, kind and converter of a data type (see types). It's
// read as a string with the name '' if it's a type that's newer than this
// package, and the name is null if vsql doesn't know the type (dataType is
// null).
function typeOf(dataType) {
  if (dataType === null) {
    return [null, 's', null];
  }

  return types.get(dataType) ?? ['', 's', null];
}

module.exports = { SqlValue, numeric, date, time, timestamp, toParam, toParams, typeOf };
