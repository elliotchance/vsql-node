'use strict';

// Splitting the CREATE FUNCTION of a custom function (see Connection.function),
// to know the type of each argument and of its result.

const lib = require('./binding');

// The data type of each name of a type that vsql allows for a parameter or the
// result of a custom function, without its size or precision (which are in
// parentheses).
const typeNames = new Map([
  ['SMALLINT', lib.SQL_SMALLINT],
  ['INTEGER', lib.SQL_INTEGER],
  ['INT', lib.SQL_INTEGER],
  ['BIGINT', lib.SQL_BIGINT],
  ['REAL', lib.SQL_REAL],
  ['FLOAT', lib.SQL_FLOAT],
  ['DOUBLE PRECISION', lib.SQL_DOUBLE],
  ['DECIMAL', lib.SQL_DECIMAL],
  ['NUMERIC', lib.SQL_NUMERIC],
  ['DECFLOAT', lib.SQL_DECFLOAT],
  ['BOOLEAN', lib.SQL_BOOLEAN],
  ['CHARACTER', lib.SQL_CHAR],
  ['CHAR', lib.SQL_CHAR],
  ['CHARACTER VARYING', lib.SQL_VARCHAR],
  ['CHAR VARYING', lib.SQL_VARCHAR],
  ['VARCHAR', lib.SQL_VARCHAR],
  ['CHARACTER LARGE OBJECT', lib.SQL_CLOB],
  ['CHAR LARGE OBJECT', lib.SQL_CLOB],
  ['CLOB', lib.SQL_CLOB],
  ['BINARY', lib.SQL_BINARY],
  ['BINARY VARYING', lib.SQL_VARBINARY],
  ['VARBINARY', lib.SQL_VARBINARY],
  ['BINARY LARGE OBJECT', lib.SQL_BLOB],
  ['BLOB', lib.SQL_BLOB],
  ['DATE', lib.SQL_TYPE_DATE],
  ['TIME', lib.SQL_TYPE_TIME],
  ['TIME WITHOUT TIME ZONE', lib.SQL_TYPE_TIME],
  ['TIME WITH TIME ZONE', lib.SQL_TYPE_TIME_WITH_TIMEZONE],
  ['TIMESTAMP', lib.SQL_TYPE_TIMESTAMP],
  ['TIMESTAMP WITHOUT TIME ZONE', lib.SQL_TYPE_TIMESTAMP],
  ['TIMESTAMP WITH TIME ZONE', lib.SQL_TYPE_TIMESTAMP_WITH_TIMEZONE],
  ['INTERVAL YEAR', lib.SQL_INTERVAL_YEAR],
  ['INTERVAL MONTH', lib.SQL_INTERVAL_MONTH],
  ['INTERVAL DAY', lib.SQL_INTERVAL_DAY],
  ['INTERVAL HOUR', lib.SQL_INTERVAL_HOUR],
  ['INTERVAL MINUTE', lib.SQL_INTERVAL_MINUTE],
  ['INTERVAL SECOND', lib.SQL_INTERVAL_SECOND],
  ['INTERVAL YEAR TO MONTH', lib.SQL_INTERVAL_YEAR_TO_MONTH],
  ['INTERVAL DAY TO HOUR', lib.SQL_INTERVAL_DAY_TO_HOUR],
  ['INTERVAL DAY TO MINUTE', lib.SQL_INTERVAL_DAY_TO_MINUTE],
  ['INTERVAL DAY TO SECOND', lib.SQL_INTERVAL_DAY_TO_SECOND],
  ['INTERVAL HOUR TO MINUTE', lib.SQL_INTERVAL_HOUR_TO_MINUTE],
  ['INTERVAL HOUR TO SECOND', lib.SQL_INTERVAL_HOUR_TO_SECOND],
  ['INTERVAL MINUTE TO SECOND', lib.SQL_INTERVAL_MINUTE_TO_SECOND],
]);

// dataType is the data type of the name of a type (such as "NUMERIC(5, 2)" or
// "timestamp(3) with time zone"), or null if it isn't known.
function dataType(name) {
  const words = name.toUpperCase().replace(/\([^)]*\)/g, ' ').trim().split(/\s+/);

  return typeNames.get(words.join(' ')) ?? null;
}

// parameterType is the data type of a parameter of a CREATE FUNCTION,
// which is a type, or a name (which can be quoted) then a type.
function parameterType(param) {
  const type = dataType(param);
  if (type !== null) {
    return type;
  }

  const end = param.startsWith('"') ? param.indexOf('"', 1) + 1 : param.indexOf(' ');
  return end > 0 ? dataType(param.slice(end)) : null;
}

// returnType is the data type of the RETURNS of a CREATE FUNCTION (the rest of
// the statement after its parameters), which is the longest name of a type
// after RETURNS (the routine characteristics are after it), or null if it
// isn't known.
function returnType(rest) {
  const returns = /^\s*RETURNS\s/i.exec(rest);
  if (returns === null) {
    return null;
  }
  const words = rest.slice(returns[0].length).toUpperCase().replace(/\([^)]*\)/g, ' ').trim()
    .split(/\s+/);
  for (let n = Math.min(words.length, 4); n > 0; n--) {
    const type = typeNames.get(words.slice(0, n).join(' '));
    if (type !== undefined) {
      return type;
    }
  }

  return null;
}

// functionTypes is the data type of each parameter of a CREATE FUNCTION
// ("CREATE FUNCTION name(type, ...) RETURNS type ..."), and of its result,
// with null for a type that isn't known. The parameters are split in the same
// way as vsql splits them: at the commas that aren't inside the parentheses
// of a type (such as "NUMERIC(5, 2)").
function functionTypes(createFunction) {
  const name = /^\s*CREATE\s+FUNCTION\s+(?:"[^"]*"|[^"(])+\(/is.exec(createFunction);
  if (name === null) {
    return [[], null];
  }

  const params = [];
  let start = name[0].length;
  let depth = 0;
  let i = start;
  for (; i < createFunction.length && depth >= 0; i++) {
    if (createFunction[i] === '(') {
      depth++;
    } else if (createFunction[i] === ')') {
      depth--;
    }
    if (depth < 0 || (depth === 0 && createFunction[i] === ',')) {
      params.push(createFunction.slice(start, i));
      start = i + 1;
    }
  }

  return [params.map((p) => p.trim()).filter((p) => p !== '').map(parameterType),
    returnType(createFunction.slice(i))];
}

module.exports = { functionTypes };
