// binding.c is the vsql addon, the only code that calls libvsql (see
// libvsql.h), which is compiled into the addon from the amalgamation by
// binding.gyp. Each function is a thin wrapper around a libvsql routine, with
// handles as numbers. Everything else (such as converting values) is in
// JavaScript (see lib).
//
// The functions are synchronous: libvsql runs on the thread that called it.
//
// createFunction and createVirtualTable register JavaScript functions as
// custom functions and virtual tables (see callback), which libvsql calls on
// the same thread while a statement runs.
//
// When a routine fails, the error is made by the function given to
// setErrorFactory, from the SQLSTATE, message and other fields (see
// diag_fields) of the first diagnostic record, with the other records as
// "diagnostics". When it succeeds with warnings (SQL_SUCCESS_WITH_INFO), the
// records are given to the warning function given to setErrorFactory.

#include <stdlib.h>
#include <string.h>

#include <node_api.h>

#include "libvsql.h"

// libvsql initializes its garbage collector when the addon is loaded, and then
// unregisters the thread that loaded it, so that the collector only stops or
// scans a thread while it's in a libvsql routine (not while it's running
// JavaScript).
//
// Unlike Go, Node doesn't replace the signal handlers that the collector uses
// to stop threads on Linux (SIGPWR and SIGXCPU), unless the program listens
// for them with process.on.

// The largest integer that a number can hold exactly (2^53 - 1).
#define MAX_SAFE_INTEGER 9007199254740991LL

// A callback is a custom function or virtual table that's registered on a
// connection (by createFunction or createVirtualTable) until it's
// disconnected, which is when it's freed. fn is the JavaScript function that's
// called (see lib/connection.js), and kinds is how each argument of a custom
// function is read (see fetch).
typedef struct callback {
  napi_env env;
  napi_ref fn;
  SQLINTEGER dbc;
  char *kinds;
  size_t nkinds;
  struct callback *next;
} callback;

// The data of each instance of the addon (one for each thread that loads it).
typedef struct {
  napi_ref error_factory;
  napi_ref warn;
  callback *callbacks;
} instance;

// throw_napi_error throws an error for the Node-API call that just failed, unless
// it threw an exception itself. Most calls (such as napi_get_value_int32) only
// return a status, and returning without an exception would be undefined in
// JavaScript, as if the function worked.
static void throw_napi_error(napi_env env) {
  // The error info is only valid until the next Node-API call. Its message is
  // a constant, so it's still valid after that.
  const napi_extended_error_info *error = NULL;
  const char *message = "Node-API call failed";
  napi_status status = napi_generic_failure;
  if (napi_get_last_error_info(env, &error) == napi_ok && error != NULL) {
    status = error->error_code;
    if (error->error_message != NULL) {
      message = error->error_message;
    }
  }

  bool pending = false;
  if (napi_is_exception_pending(env, &pending) != napi_ok || pending) {
    return;
  }

  // An argument of the wrong type (such as a number that's a string).
  switch (status) {
  case napi_invalid_arg:
  case napi_object_expected:
  case napi_string_expected:
  case napi_number_expected:
  case napi_boolean_expected:
  case napi_array_expected:
  case napi_bigint_expected:
    napi_throw_type_error(env, NULL, message);
    return;
  default:
    napi_throw_error(env, NULL, message);
  }
}

// NAPI_CALL throws an error (see throw_napi_error) and returns NULL from the
// function if a Node-API call fails.
#define NAPI_CALL(call)                                                        \
  do {                                                                         \
    if ((call) != napi_ok) {                                                   \
      throw_napi_error(env);                                                        \
      return NULL;                                                             \
    }                                                                          \
  } while (0)

// throw_error throws the error for an SQLSTATE and message, with an object of
// the other diagnostic fields (or NULL).
static void throw_error_fields(napi_env env, const char *sqlstate, const char *message,
                               size_t length, napi_value fields) {
  instance *inst = NULL;
  napi_value factory = NULL;
  napi_get_instance_data(env, (void **)&inst);
  if (inst == NULL || inst->error_factory == NULL ||
      napi_get_reference_value(env, inst->error_factory, &factory) != napi_ok || factory == NULL) {
    napi_throw_error(env, sqlstate, message);
    return;
  }

  napi_value args[3], global, err;
  if (fields == NULL && napi_get_undefined(env, &fields) != napi_ok) {
    throw_napi_error(env);
    return;
  }
  args[2] = fields;
  if (napi_create_string_utf8(env, sqlstate, NAPI_AUTO_LENGTH, &args[0]) != napi_ok ||
      napi_create_string_utf8(env, message, length, &args[1]) != napi_ok ||
      napi_get_global(env, &global) != napi_ok ||
      napi_call_function(env, global, factory, 3, args, &err) != napi_ok) {
    throw_napi_error(env);
    return;
  }
  napi_throw(env, err);
}

static void throw_error(napi_env env, const char *sqlstate, const char *message, size_t length) {
  throw_error_fields(env, sqlstate, message, length, NULL);
}

// The string fields of a diagnostic record that are given to the error
// factory, when they aren't empty.
static const struct {
  const char *name;
  SQLSMALLINT field;
} diag_fields[] = {
    {"constraintCatalog", SQL_DIAG_CONSTRAINT_CATALOG},
    {"constraintSchema", SQL_DIAG_CONSTRAINT_SCHEMA},
    {"constraintName", SQL_DIAG_CONSTRAINT_NAME},
    {"catalogName", SQL_DIAG_CATALOG_NAME},
    {"schemaName", SQL_DIAG_SCHEMA_NAME},
    {"tableName", SQL_DIAG_TABLE_NAME},
    {"columnName", SQL_DIAG_COLUMN_NAME},
    {"cursorName", SQL_DIAG_CURSOR_NAME},
    {NULL, 0},
};

// get_diag_fields is an object of the diagnostic fields of a record (see
// diag_fields), and for the first record "more" (SQL_DIAG_MORE, a header
// field) if a condition was dropped. It's NULL if the fields can't be read.
static napi_value get_diag_fields(napi_env env, SQLSMALLINT handle_type, SQLINTEGER handle,
                                  SQLSMALLINT record) {
  napi_value result, value;
  if (napi_create_object(env, &result) != napi_ok) {
    return NULL;
  }

  // An identifier is at most 128 characters, of up to 4 octets each.
  SQLCHAR buf[4 * 128 + 1];
  for (int i = 0; diag_fields[i].name != NULL; i++) {
    SQLSMALLINT length = 0;
    SQLRETURN rc = SQLGetDiagField(handle_type, handle, record, diag_fields[i].field, buf,
                                   sizeof(buf), &length);
    if ((rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO) || length <= 0) {
      continue;
    }
    // A value that didn't fit was truncated.
    size_t n = length < (SQLSMALLINT)sizeof(buf) ? (size_t)length : sizeof(buf) - 1;
    if (napi_create_string_utf8(env, (const char *)buf, n, &value) != napi_ok ||
        napi_set_named_property(env, result, diag_fields[i].name, value) != napi_ok) {
      return NULL;
    }
  }

  SQLINTEGER more = 0;
  SQLRETURN rc = SQLGetDiagField(handle_type, handle, 0, SQL_DIAG_MORE, &more, 0, NULL);
  if (record == 1 && (rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO) && more) {
    if (napi_get_boolean(env, true, &value) != napi_ok ||
        napi_set_named_property(env, result, "more", value) != napi_ok) {
      return NULL;
    }
  }

  return result;
}

// get_message reads the SQLSTATE and message of a diagnostic record. The
// message must be freed. It returns -1 if there's no such record, or -2 if it's
// out of memory.
static int get_message(SQLSMALLINT handle_type, SQLINTEGER handle, SQLSMALLINT record,
                       SQLCHAR sqlstate[6], SQLCHAR **message, SQLSMALLINT *length) {
  SQLSMALLINT size = 512;
  for (;;) {
    *message = malloc(size);
    if (*message == NULL) {
      return -2;
    }

    SQLRETURN rc = SQLGetDiagRec(handle_type, handle, record, sqlstate, NULL, *message, size,
                                 length);
    if (rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO) {
      free(*message);
      *message = NULL;
      return -1;
    }

    // The message was truncated.
    if (*length >= size) {
      size = *length + 1;
      free(*message);
      continue;
    }

    return 0;
  }
}

// get_records is an array of the diagnostic records from first, each an object
// of its sqlstate, message and fields (see get_diag_fields). It's NULL if they
// can't be read.
static napi_value get_records(napi_env env, SQLSMALLINT handle_type, SQLINTEGER handle,
                              SQLSMALLINT first) {
  SQLINTEGER number = 0;
  SQLRETURN rc = SQLGetDiagField(handle_type, handle, 0, SQL_DIAG_NUMBER, &number, 0, NULL);
  if (rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO) {
    number = 0;
  }

  napi_value records;
  if (napi_create_array(env, &records) != napi_ok) {
    return NULL;
  }
  for (SQLINTEGER i = first; i <= number; i++) {
    SQLCHAR sqlstate[6], *message = NULL;
    SQLSMALLINT length = 0;
    if (get_message(handle_type, handle, (SQLSMALLINT)i, sqlstate, &message, &length) < 0) {
      break;
    }

    napi_value record = get_diag_fields(env, handle_type, handle, (SQLSMALLINT)i), value;
    napi_status status = record == NULL ? napi_generic_failure
                                        : napi_create_string_utf8(env, (const char *)message,
                                                                  length, &value);
    free(message);
    if (status != napi_ok || napi_set_named_property(env, record, "message", value) != napi_ok ||
        napi_create_string_utf8(env, (const char *)sqlstate, NAPI_AUTO_LENGTH, &value) !=
            napi_ok ||
        napi_set_named_property(env, record, "sqlstate", value) != napi_ok ||
        napi_set_element(env, records, (uint32_t)(i - first), record) != napi_ok) {
      return NULL;
    }
  }

  return records;
}

// warn gives the diagnostic records of a routine that succeeded with warnings
// to the warning function. It returns -1 if that throws.
static int warn(napi_env env, SQLSMALLINT handle_type, SQLINTEGER handle) {
  instance *inst = NULL;
  napi_value fn = NULL, records, global, result;
  napi_get_instance_data(env, (void **)&inst);
  if (inst == NULL || inst->warn == NULL ||
      napi_get_reference_value(env, inst->warn, &fn) != napi_ok || fn == NULL) {
    return 0;
  }

  records = get_records(env, handle_type, handle, 1);
  if (records == NULL) {
    return 0;
  }
  if (napi_get_global(env, &global) != napi_ok ||
      napi_call_function(env, global, fn, 1, &records, &result) != napi_ok) {
    return -1;
  }

  return 0;
}

// check_warn returns 0 for a return code that isn't an error (SQL_NO_DATA
// isn't), otherwise it throws the error from the diagnostics of the handle and
// returns -1. If warnings is 1, the warnings of SQL_SUCCESS_WITH_INFO are
// given to the warning function (see warn). It's 0 when the routine is
// expected to truncate a value (01004) that's then read in pieces.
static int check_warn(napi_env env, SQLRETURN rc, SQLSMALLINT handle_type, SQLINTEGER handle,
                      int warnings) {
  switch (rc) {
  case SQL_SUCCESS_WITH_INFO:
    return warnings ? warn(env, handle_type, handle) : 0;
  case SQL_SUCCESS:
  case SQL_NO_DATA:
    return 0;
  case SQL_INVALID_HANDLE:
    throw_error(env, "HY000", "invalid handle", NAPI_AUTO_LENGTH);
    return -1;
  }

  SQLCHAR sqlstate[6], *message = NULL;
  SQLSMALLINT length = 0;
  switch (get_message(handle_type, handle, 1, sqlstate, &message, &length)) {
  case -2:
    napi_throw_error(env, NULL, "out of memory");
    return -1;
  case -1:
    throw_error(env, "HY000", "unknown error", NAPI_AUTO_LENGTH);
    return -1;
  }

  // The other records (if any) are "diagnostics".
  napi_value fields = get_diag_fields(env, handle_type, handle, 1);
  napi_value records = fields == NULL ? NULL : get_records(env, handle_type, handle, 2);
  if (records != NULL) {
    napi_set_named_property(env, fields, "diagnostics", records);
  }
  throw_error_fields(env, (const char *)sqlstate, (const char *)message, length, fields);
  free(message);
  return -1;
}

static int check(napi_env env, SQLRETURN rc, SQLSMALLINT handle_type, SQLINTEGER handle) {
  return check_warn(env, rc, handle_type, handle, 1);
}

// CHECK returns NULL from the function if a libvsql routine fails.
#define CHECK(handle_type, handle, routine)                                    \
  do {                                                                         \
    if (check(env, (routine), (handle_type), (handle)) < 0) {                  \
      return NULL;                                                             \
    }                                                                          \
  } while (0)

// args gets the arguments of a function, which must have at least n.
static int args(napi_env env, napi_callback_info info, size_t n, napi_value *argv) {
  size_t argc = n;
  if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok) {
    throw_napi_error(env);
    return -1;
  }
  if (argc < n) {
    napi_throw_type_error(env, NULL, "not enough arguments");
    return -1;
  }

  return 0;
}

// ARGS gets the arguments of a function, or returns NULL.
#define ARGS(n)                                                                \
  napi_value argv[n];                                                          \
  if (args(env, info, (n), argv) < 0) {                                        \
    return NULL;                                                               \
  }

// get_string returns a string as UTF-8 (null terminated), which must be freed,
// or NULL if it isn't a string (which has thrown an exception).
static char *get_string(napi_env env, napi_value value, size_t *length) {
  if (napi_get_value_string_utf8(env, value, NULL, 0, length) != napi_ok) {
    throw_napi_error(env);
    return NULL;
  }

  char *s = malloc(*length + 1);
  if (s == NULL) {
    napi_throw_error(env, NULL, "out of memory");
    return NULL;
  }
  if (napi_get_value_string_utf8(env, value, s, *length + 1, length) != napi_ok) {
    throw_napi_error(env);
    free(s);
    return NULL;
  }

  return s;
}

static napi_value undefined(napi_env env) {
  napi_value result = NULL;
  napi_get_undefined(env, &result);
  return result;
}

static napi_value number(napi_env env, double n) {
  napi_value result;
  NAPI_CALL(napi_create_double(env, n, &result));
  return result;
}

// setErrorFactory(factory, warn) sets the function that makes errors, and the
// function that's called with the records of warnings.
static napi_value set_error_factory(napi_env env, napi_callback_info info) {
  ARGS(2);
  instance *inst = NULL;
  NAPI_CALL(napi_get_instance_data(env, (void **)&inst));
  if (inst->error_factory != NULL) {
    napi_delete_reference(env, inst->error_factory);
    inst->error_factory = NULL;
  }
  if (inst->warn != NULL) {
    napi_delete_reference(env, inst->warn);
    inst->warn = NULL;
  }
  NAPI_CALL(napi_create_reference(env, argv[0], 1, &inst->error_factory));
  NAPI_CALL(napi_create_reference(env, argv[1], 1, &inst->warn));

  return undefined(env);
}

// allocHandle(handleType, inputHandle) -> handle
static napi_value alloc_handle(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t handle_type, input;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &handle_type));
  NAPI_CALL(napi_get_value_int32(env, argv[1], &input));

  SQLINTEGER output = 0;
  SQLRETURN rc = SQLAllocHandle((SQLSMALLINT)handle_type, input, &output);

  // An environment doesn't have an input handle with diagnostics.
  if (handle_type == SQL_HANDLE_ENV) {
    if (rc != SQL_SUCCESS) {
      throw_error(env, "HY001", "can't allocate an environment", NAPI_AUTO_LENGTH);
      return NULL;
    }
  } else {
    CHECK(handle_type == SQL_HANDLE_DBC ? SQL_HANDLE_ENV : SQL_HANDLE_DBC, input, rc);
  }

  return number(env, output);
}

// freeHandle(handleType, handle)
static napi_value free_handle(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t handle_type, handle;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &handle_type));
  NAPI_CALL(napi_get_value_int32(env, argv[1], &handle));

  CHECK(handle_type, handle, SQLFreeHandle((SQLSMALLINT)handle_type, handle));
  return undefined(env);
}

static void free_callback(napi_env env, callback *cb) {
  napi_delete_reference(env, cb->fn);
  free(cb->kinds);
  free(cb);
}

// free_callbacks frees the callbacks of a connection, or all of them if dbc is
// SQL_NULL_HANDLE.
static void free_callbacks(napi_env env, instance *inst, SQLINTEGER dbc) {
  for (callback **next = &inst->callbacks; *next != NULL;) {
    callback *cb = *next;
    if (dbc == SQL_NULL_HANDLE || cb->dbc == dbc) {
      *next = cb->next;
      free_callback(env, cb);
    } else {
      next = &cb->next;
    }
  }
}

// connect(dbc, name)
static napi_value connect(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t dbc;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  size_t length;
  char *name = get_string(env, argv[1], &length);
  if (name == NULL) {
    return NULL;
  }

  SQLRETURN rc = SQLConnect(dbc, (SQLCHAR *)name, (SQLSMALLINT)length, NULL, 0, NULL, 0);
  free(name);
  CHECK(SQL_HANDLE_DBC, dbc, rc);
  return undefined(env);
}

// disconnect(dbc)
static napi_value disconnect(napi_env env, napi_callback_info info) {
  ARGS(1);
  int32_t dbc;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));

  CHECK(SQL_HANDLE_DBC, dbc, SQLDisconnect(dbc));

  // The connection's custom functions and virtual tables can't be called
  // anymore.
  instance *inst = NULL;
  if (napi_get_instance_data(env, (void **)&inst) == napi_ok) {
    free_callbacks(env, inst, dbc);
  }
  return undefined(env);
}

// setAutocommit(dbc, on)
static napi_value set_autocommit(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t dbc;
  bool on;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_value_bool(env, argv[1], &on));

  // libvsql reads the value after SQLSetConnectAttr returns, so it can't be
  // on the stack.
  static SQLINTEGER autocommit_on = SQL_AUTOCOMMIT_ON, autocommit_off = SQL_AUTOCOMMIT_OFF;
  CHECK(SQL_HANDLE_DBC, dbc,
        SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                          on ? (SQLPOINTER)&autocommit_on : (SQLPOINTER)&autocommit_off, 0));
  return undefined(env);
}

// setConnectAttr(dbc, attribute, value) sets an SQLINTEGER connection
// attribute, such as SQL_ATTR_VSQL_LOCK_TIMEOUT. libvsql reads the value before
// it returns.
static napi_value set_connect_attr(napi_env env, napi_callback_info info) {
  ARGS(3);
  int32_t dbc, attribute, value;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_value_int32(env, argv[1], &attribute));
  NAPI_CALL(napi_get_value_int32(env, argv[2], &value));

  SQLINTEGER v = value;
  CHECK(SQL_HANDLE_DBC, dbc, SQLSetConnectAttr(dbc, attribute, (SQLPOINTER)&v, 0));
  return undefined(env);
}

// startTran(dbc, accessMode, isolationLevel)
static napi_value start_tran(napi_env env, napi_callback_info info) {
  ARGS(3);
  int32_t dbc, access_mode, isolation_level;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_value_int32(env, argv[1], &access_mode));
  NAPI_CALL(napi_get_value_int32(env, argv[2], &isolation_level));

  CHECK(SQL_HANDLE_DBC, dbc, SQLStartTran(SQL_HANDLE_DBC, dbc, access_mode, isolation_level));
  return undefined(env);
}

// endTran(dbc, commit)
static napi_value end_tran(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t dbc;
  bool commit;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_value_bool(env, argv[1], &commit));

  CHECK(SQL_HANDLE_DBC, dbc, SQLEndTran(SQL_HANDLE_DBC, dbc, commit ? SQL_COMMIT : SQL_ROLLBACK));
  return undefined(env);
}

// endSavepoint(dbc, name, release) rolls back to (or releases) a savepoint
// that was made with SAVEPOINT.
static napi_value end_savepoint(napi_env env, napi_callback_info info) {
  ARGS(3);
  int32_t dbc;
  bool release;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_value_bool(env, argv[2], &release));
  size_t length;
  char *name = get_string(env, argv[1], &length);
  if (name == NULL) {
    return NULL;
  }

  SQLRETURN rc = SQLSetConnectAttr(dbc, SQL_ATTR_SAVEPOINT_NAME, name, (SQLINTEGER)length);
  if (rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO) {
    rc = SQLEndTran(SQL_HANDLE_DBC, dbc,
                    release ? SQL_SAVEPOINT_NAME_RELEASE : SQL_SAVEPOINT_NAME_ROLLBACK);
  }
  free(name);
  CHECK(SQL_HANDLE_DBC, dbc, rc);
  return undefined(env);
}

// transactionActive(dbc) -> bool is whether the connection has a transaction
// (SQL_DIAG_TRANSACTION_ACTIVE). vsql rolls back the whole transaction for
// some errors, so this is the only way to know after one.
static napi_value transaction_active(napi_env env, napi_callback_info info) {
  ARGS(1);
  int32_t dbc;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));

  SQLINTEGER active = 0;
  CHECK(SQL_HANDLE_DBC, dbc,
        SQLGetDiagField(SQL_HANDLE_DBC, dbc, 0, SQL_DIAG_TRANSACTION_ACTIVE, &active, 0, NULL));
  napi_value result;
  NAPI_CALL(napi_get_boolean(env, active != 0, &result));
  return result;
}

// getInfo(dbc, infoType, kind) -> value reads SQLGetInfo, as a string (kind
// "s") or an SQLSMALLINT ("h").
static napi_value get_info(napi_env env, napi_callback_info info) {
  ARGS(3);
  int32_t dbc, info_type;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_value_int32(env, argv[1], &info_type));
  char kind[2];
  size_t n;
  NAPI_CALL(napi_get_value_string_latin1(env, argv[2], kind, sizeof(kind), &n));

  napi_value result;
  if (kind[0] == 'h') {
    SQLSMALLINT v = 0;
    CHECK(SQL_HANDLE_DBC, dbc, SQLGetInfo(dbc, (SQLSMALLINT)info_type, &v, 0, NULL));
    return number(env, v);
  }

  SQLCHAR buf[1024];
  SQLSMALLINT length = 0;
  CHECK(SQL_HANDLE_DBC, dbc,
        SQLGetInfo(dbc, (SQLSMALLINT)info_type, buf, sizeof(buf), &length));
  // A value that didn't fit was truncated.
  size_t size = length < (SQLSMALLINT)sizeof(buf) ? (size_t)length : sizeof(buf) - 1;
  NAPI_CALL(napi_create_string_utf8(env, (const char *)buf, size, &result));
  return result;
}

// descField(stmt, descriptor, record, field, kind) -> number reads a numeric
// field of the IRD or IPD (the descriptor is SQL_ATTR_IMP_ROW_DESC or
// SQL_ATTR_IMP_PARAM_DESC) as an SQLSMALLINT (kind "h") or SQLINTEGER ("i"). It
// returns null if there's no such record, or the field isn't set (HY091).
static napi_value desc_field(napi_env env, napi_callback_info info) {
  ARGS(5);
  int32_t stmt, attr, record, field;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));
  NAPI_CALL(napi_get_value_int32(env, argv[1], &attr));
  NAPI_CALL(napi_get_value_int32(env, argv[2], &record));
  NAPI_CALL(napi_get_value_int32(env, argv[3], &field));
  char kind[2];
  size_t n;
  NAPI_CALL(napi_get_value_string_latin1(env, argv[4], kind, sizeof(kind), &n));

  SQLHDESC desc = 0;
  CHECK(SQL_HANDLE_STMT, stmt, SQLGetStmtAttr(stmt, attr, &desc, 0, NULL));

  SQLSMALLINT h = 0;
  SQLINTEGER i = 0;
  SQLRETURN rc = kind[0] == 'h'
                     ? SQLGetDescField(desc, (SQLSMALLINT)record, (SQLSMALLINT)field, &h, 0, NULL)
                     : SQLGetDescField(desc, (SQLSMALLINT)record, (SQLSMALLINT)field, &i, 0, NULL);
  napi_value result;
  if (rc == SQL_NO_DATA) {
    NAPI_CALL(napi_get_null(env, &result));
    return result;
  }
  if (rc == SQL_ERROR) {
    SQLCHAR sqlstate[6] = {0};
    if (SQLGetDiagRec(SQL_HANDLE_DESC, desc, 1, sqlstate, NULL, NULL, 0, NULL) == SQL_SUCCESS &&
        strcmp((const char *)sqlstate, "HY091") == 0) {
      NAPI_CALL(napi_get_null(env, &result));
      return result;
    }
  }
  CHECK(SQL_HANDLE_DESC, desc, rc);
  return number(env, kind[0] == 'h' ? h : i);
}

// prepare(stmt, query)
static napi_value prepare(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t stmt;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));
  size_t length;
  char *query = get_string(env, argv[1], &length);
  if (query == NULL) {
    return NULL;
  }

  SQLRETURN rc = SQLPrepare(stmt, (SQLCHAR *)query, (SQLINTEGER)length);
  free(query);
  CHECK(SQL_HANDLE_STMT, stmt, rc);
  return undefined(env);
}

// A parameter's value (see get_param), which must stay allocated until
// SQLExecute has read it. It's also the result of a custom function, or the
// value of a column of a virtual table.
typedef struct {
  SQLBIGINT i;
  SQLDOUBLE d;
  char *s;
  SQLINTEGER ind;
  int32_t value_type, parameter_type, column_size, decimal_digits;
  SQLPOINTER pointer;
  SQLINTEGER buffer_length;
} param;

// characters is the number of characters (code points) in UTF-8.
static SQLINTEGER characters(const char *s, size_t length) {
  SQLINTEGER n = 0;
  for (size_t i = 0; i < length; i++) {
    // Each character has one byte that isn't a continuation byte (10xxxxxx).
    if (((unsigned char)s[i] & 0xC0) != 0x80) {
      n++;
    }
  }

  return n;
}

// get_param reads a parameter, an array of [valueType, parameterType,
// columnSize, decimalDigits, value] (from toParam in lib/convert.js), where the
// value is null, a number or bigint (SQL_BIGINT), a number (SQL_DOUBLE), a
// string (SQL_CHAR) or a Uint8Array (SQL_BINARY). A columnSize of 0 for a
// string is its number of characters (at least 1), and for a Uint8Array its
// number of octets. p must be zeroed, and p->s freed afterwards.
static int get_param(napi_env env, napi_value array, param *p) {
  napi_value fields[5];
  for (uint32_t i = 0; i < 5; i++) {
    if (napi_get_element(env, array, i, &fields[i]) != napi_ok) {
      throw_napi_error(env);
      return -1;
    }
  }

  if (napi_get_value_int32(env, fields[0], &p->value_type) != napi_ok ||
      napi_get_value_int32(env, fields[1], &p->parameter_type) != napi_ok ||
      napi_get_value_int32(env, fields[2], &p->column_size) != napi_ok ||
      napi_get_value_int32(env, fields[3], &p->decimal_digits) != napi_ok) {
    throw_napi_error(env);
    return -1;
  }

  napi_valuetype type;
  if (napi_typeof(env, fields[4], &type) != napi_ok) {
    throw_napi_error(env);
    return -1;
  }

  if (type == napi_null || type == napi_undefined) {
    p->ind = SQL_NULL_DATA;
  } else if (p->value_type == SQL_BIGINT) {
    if (type == napi_bigint) {
      bool lossless;
      if (napi_get_value_bigint_int64(env, fields[4], &p->i, &lossless) != napi_ok) {
        throw_napi_error(env);
        return -1;
      }
    } else if (napi_get_value_int64(env, fields[4], &p->i) != napi_ok) {
      throw_napi_error(env);
      return -1;
    }
    p->pointer = &p->i;
    p->buffer_length = sizeof(SQLBIGINT);
  } else if (p->value_type == SQL_DOUBLE) {
    if (napi_get_value_double(env, fields[4], &p->d) != napi_ok) {
      throw_napi_error(env);
      return -1;
    }
    p->pointer = &p->d;
    p->buffer_length = sizeof(SQLDOUBLE);
  } else if (p->value_type == SQL_BINARY) {
    // The octets are only read while SQLExecute (or VSQLSetResult or
    // VSQLSetColumn) runs, when no JavaScript can run, so they don't need to be
    // copied.
    napi_typedarray_type array_type;
    size_t length;
    void *data;
    if (napi_get_typedarray_info(env, fields[4], &array_type, &length, &data, NULL, NULL) !=
        napi_ok) {
      throw_napi_error(env);
      return -1;
    }
    if (p->column_size == 0) {
      p->column_size = length == 0 ? 1 : (int32_t)length;
    }
    // libvsql rejects a length of 0, so no octets are one NUL with SQL_NTS.
    p->pointer = length == 0 ? (SQLPOINTER)"" : data;
    p->buffer_length = length == 0 ? 1 : (SQLINTEGER)length;
    p->ind = length == 0 ? SQL_NTS : (SQLINTEGER)length;
  } else {
    size_t length;
    p->s = get_string(env, fields[4], &length);
    if (p->s == NULL) {
      return -1;
    }
    if (p->column_size == 0) {
      p->column_size = characters(p->s, length);
      if (p->column_size == 0) {
        p->column_size = 1;
      }
    }
    p->pointer = p->s;
    p->buffer_length = (SQLINTEGER)length + 1;
    // A length of 0 isn't a valid length for a character string, so an empty
    // string is given as a null-terminated string instead.
    p->ind = length == 0 ? SQL_NTS : (SQLINTEGER)length;
  }

  return 0;
}

// bind_param binds one parameter (see get_param).
static int bind_param(napi_env env, SQLINTEGER stmt, SQLSMALLINT n, napi_value array, param *p) {
  if (get_param(env, array, p) < 0) {
    return -1;
  }

  return check(env,
               SQLBindParameter(stmt, n, SQL_PARAM_MODE_IN, (SQLSMALLINT)p->value_type,
                                (SQLSMALLINT)p->parameter_type, p->column_size,
                                (SQLSMALLINT)p->decimal_digits, p->pointer, p->buffer_length,
                                &p->ind),
               SQL_HANDLE_STMT, stmt);
}

// execute(stmt, params) executes the prepared statement with the parameters
// (see bind_param), which are bound for this execution only.
static napi_value execute(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t stmt;
  uint32_t n;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));
  NAPI_CALL(napi_get_array_length(env, argv[1], &n));

  param *params = calloc(n ? n : 1, sizeof(param));
  if (params == NULL) {
    napi_throw_error(env, NULL, "out of memory");
    return NULL;
  }

  napi_value result = NULL;
  for (uint32_t i = 0; i < n; i++) {
    napi_value array;
    if (napi_get_element(env, argv[1], i, &array) != napi_ok) {
      throw_napi_error(env);
      goto done;
    }
    if (bind_param(env, stmt, (SQLSMALLINT)(i + 1), array, &params[i]) < 0) {
      goto done;
    }
  }

  if (check(env, SQLExecute(stmt), SQL_HANDLE_STMT, stmt) == 0) {
    result = undefined(env);
  }

done:
  // The values are freed, so they can't stay bound for the next execution.
  if (n > 0) {
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
  }
  for (uint32_t i = 0; i < n; i++) {
    free(params[i].s);
  }
  free(params);

  return result;
}

// rowCount(stmt) -> number
static napi_value row_count(napi_env env, napi_callback_info info) {
  ARGS(1);
  int32_t stmt;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));

  SQLINTEGER n = 0;
  CHECK(SQL_HANDLE_STMT, stmt, SQLRowCount(stmt, &n));
  return number(env, n);
}

// numResultCols(stmt) -> number
static napi_value num_result_cols(napi_env env, napi_callback_info info) {
  ARGS(1);
  int32_t stmt;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));

  SQLSMALLINT n = 0;
  CHECK(SQL_HANDLE_STMT, stmt, SQLNumResultCols(stmt, &n));
  return number(env, n);
}

// describeCol(stmt, n) -> [name, dataType, columnSize, decimalDigits,
// nullable]
static napi_value describe_col(napi_env env, napi_callback_info info) {
  ARGS(2);
  int32_t stmt, n;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));
  NAPI_CALL(napi_get_value_int32(env, argv[1], &n));

  SQLSMALLINT size = 129, length = 0, data_type = 0, decimal_digits = 0, nullable = 0;
  SQLINTEGER column_size = 0;
  for (;;) {
    SQLCHAR *name = malloc(size);
    if (name == NULL) {
      napi_throw_error(env, NULL, "out of memory");
      return NULL;
    }

    SQLRETURN rc = SQLDescribeCol(stmt, (SQLSMALLINT)n, name, size, &length, &data_type,
                                  &column_size, &decimal_digits, &nullable);
    if (check_warn(env, rc, SQL_HANDLE_STMT, stmt, 0) < 0) {
      free(name);
      return NULL;
    }

    // The name was truncated.
    if (length >= size) {
      size = length + 1;
      free(name);
      continue;
    }

    napi_value result, values[5];
    napi_status status = napi_create_string_utf8(env, (const char *)name, length, &values[0]);
    free(name);
    NAPI_CALL(status);
    NAPI_CALL(napi_create_int32(env, data_type, &values[1]));
    NAPI_CALL(napi_create_int32(env, column_size, &values[2]));
    NAPI_CALL(napi_create_int32(env, decimal_digits, &values[3]));
    NAPI_CALL(napi_create_int32(env, nullable, &values[4]));
    NAPI_CALL(napi_create_array_with_length(env, 5, &result));
    for (uint32_t i = 0; i < 5; i++) {
      NAPI_CALL(napi_set_element(env, result, i, values[i]));
    }

    return result;
  }
}

// closeCursor(stmt)
static napi_value close_cursor(napi_env env, napi_callback_info info) {
  ARGS(1);
  int32_t stmt;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));

  CHECK(SQL_HANDLE_STMT, stmt, SQLCloseCursor(stmt));
  return undefined(env);
}

// A reader reads a value with SQLGetData (a column of the current row of a
// statement) or VSQLGetArgument (an argument of a custom function, which has no
// diagnostics, so its handle type is 0), which take the same arguments. When a
// value doesn't fit, SQLGetData reads the rest of it the next time, but
// VSQLGetArgument reads all of it again (whole is 1).
typedef struct {
  SQLRETURN (*get)(SQLINTEGER handle, SQLSMALLINT n, SQLSMALLINT type, SQLPOINTER value,
                   SQLINTEGER length, SQLINTEGER *ind);
  SQLSMALLINT handle_type;
  SQLINTEGER handle;
  int whole;
} reader;

static SQLRETURN get_data(SQLINTEGER stmt, SQLSMALLINT n, SQLSMALLINT type, SQLPOINTER value,
                          SQLINTEGER length, SQLINTEGER *ind) {
  return SQLGetData(stmt, n, type, value, length, ind);
}

static SQLRETURN get_argument(SQLINTEGER call, SQLSMALLINT n, SQLSMALLINT type, SQLPOINTER value,
                              SQLINTEGER length, SQLINTEGER *ind) {
  return VSQLGetArgument(call, n, type, value, length, ind);
}

// get_chars reads a value as SQL_CHAR into a string, or null. A string that
// doesn't fit in the buffer is read in pieces, into a buffer that's the size of
// the rest of it (or read again into a buffer that's the size of all of it, see
// reader).
static napi_value get_chars(napi_env env, const reader *r, SQLSMALLINT n) {
  char small[256];
  char *buf = small, *large = NULL;
  SQLINTEGER size = sizeof(small), ind = 0;
  size_t length = 0;
  for (;;) {
    SQLRETURN rc = r->get(r->handle, n, SQL_CHAR, buf + length, size - (SQLINTEGER)length, &ind);
    if (check_warn(env, rc, r->handle_type, r->handle, 0) < 0) {
      free(large);
      return NULL;
    }
    if (ind == SQL_NULL_DATA) {
      free(large);
      napi_value result;
      NAPI_CALL(napi_get_null(env, &result));
      return result;
    }

    // The rest of the string (ind) didn't fit, so the buffer is full: a piece
    // of it and the null terminator. The size of the piece comes from the size
    // of the buffer, not strlen, because the string can contain U+0000.
    if (rc == SQL_SUCCESS_WITH_INFO && ind >= size - (SQLINTEGER)length) {
      size_t piece = r->whole ? 0 : (size_t)size - length - 1;
      size_t new_size = length + piece + (size_t)ind + 1;
      char *grown = malloc(new_size);
      if (grown == NULL) {
        free(large);
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
      }
      memcpy(grown, buf, length + piece);
      free(large);
      buf = large = grown;
      length += piece;
      size = (SQLINTEGER)new_size;
      continue;
    }

    napi_value result;
    napi_status status = napi_create_string_utf8(env, buf, length + ind, &result);
    free(large);
    NAPI_CALL(status);
    return result;
  }
}

// get_octets reads a value as SQL_BINARY into a Buffer, or null. Like
// get_chars, a value that doesn't fit is read in pieces.
static napi_value get_octets(napi_env env, const reader *r, SQLSMALLINT n) {
  char small[256];
  char *buf = small, *large = NULL;
  SQLINTEGER size = sizeof(small), ind = 0;
  size_t length = 0;
  for (;;) {
    SQLRETURN rc =
        r->get(r->handle, n, SQL_BINARY, buf + length, size - (SQLINTEGER)length, &ind);
    if (check_warn(env, rc, r->handle_type, r->handle, 0) < 0) {
      free(large);
      return NULL;
    }
    if (ind == SQL_NULL_DATA) {
      free(large);
      napi_value result;
      NAPI_CALL(napi_get_null(env, &result));
      return result;
    }

    // The rest of the value (ind) didn't fit, so the buffer is full.
    SQLINTEGER room = size - (SQLINTEGER)length;
    if (rc == SQL_SUCCESS_WITH_INFO && ind > room) {
      size_t piece = r->whole ? 0 : (size_t)room;
      size_t new_size = length + (size_t)ind;
      char *grown = malloc(new_size);
      if (grown == NULL) {
        free(large);
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
      }
      memcpy(grown, buf, length + piece);
      free(large);
      buf = large = grown;
      length += piece;
      size = (SQLINTEGER)new_size;
      continue;
    }

    napi_value result;
    napi_status status = napi_create_buffer_copy(env, length + ind, buf, NULL, &result);
    free(large);
    NAPI_CALL(status);
    return result;
  }
}

// get_value reads a value (see fetch for the kinds).
static napi_value get_value(napi_env env, const reader *r, SQLSMALLINT n, char kind) {
  SQLINTEGER ind = 0;
  napi_value result;
  switch (kind) {
  case 'i':
  case 'I':
  case 'b': {
    SQLBIGINT v = 0;
    CHECK(r->handle_type, r->handle, r->get(r->handle, n, SQL_BIGINT, &v, sizeof(v), &ind));
    if (ind == SQL_NULL_DATA) {
      break;
    }
    if (kind == 'b') {
      NAPI_CALL(napi_create_bigint_int64(env, v, &result));
      return result;
    }
    if (v > MAX_SAFE_INTEGER || v < -MAX_SAFE_INTEGER) {
      napi_throw_range_error(env, NULL,
                             "a BIGINT is out of the range of a number, connect with "
                             "{ bigint: true } to read it as a bigint");
      return NULL;
    }
    return number(env, (double)v);
  }
  case 'd': {
    SQLDOUBLE v = 0;
    CHECK(r->handle_type, r->handle, r->get(r->handle, n, SQL_DOUBLE, &v, sizeof(v), &ind));
    if (ind == SQL_NULL_DATA) {
      break;
    }
    return number(env, v);
  }
  case 'r': {
    SQLREAL v = 0;
    CHECK(r->handle_type, r->handle, r->get(r->handle, n, SQL_REAL, &v, sizeof(v), &ind));
    if (ind == SQL_NULL_DATA) {
      break;
    }
    return number(env, v);
  }
  case 'o': {
    // TRUE or FALSE.
    char v[6] = {0};
    CHECK(r->handle_type, r->handle, r->get(r->handle, n, SQL_CHAR, v, sizeof(v), &ind));
    if (ind == SQL_NULL_DATA) {
      break;
    }
    NAPI_CALL(napi_get_boolean(env, v[0] == 'T', &result));
    return result;
  }
  case 'x':
    return get_octets(env, r, n);
  default:
    return get_chars(env, r, n);
  }

  NAPI_CALL(napi_get_null(env, &result));
  return result;
}

// fetch_rows fetches the rows for fetch, with the kind of each column.
static napi_value fetch_rows(napi_env env, SQLINTEGER stmt, const char *kinds, size_t n,
                             int32_t max) {
  napi_value rows;
  NAPI_CALL(napi_create_array(env, &rows));
  reader columns = {get_data, SQL_HANDLE_STMT, stmt, 0};
  for (uint32_t r = 0; max == 0 || r < (uint32_t)max; r++) {
    SQLRETURN rc = SQLFetch(stmt);
    if (rc == SQL_NO_DATA) {
      break;
    }
    CHECK(SQL_HANDLE_STMT, stmt, rc);

    napi_value row;
    NAPI_CALL(napi_create_array_with_length(env, n, &row));
    for (size_t i = 0; i < n; i++) {
      napi_value value = get_value(env, &columns, (SQLSMALLINT)(i + 1), kinds[i]);
      if (value == NULL) {
        return NULL;
      }
      NAPI_CALL(napi_set_element(env, row, (uint32_t)i, value));
    }
    NAPI_CALL(napi_set_element(env, rows, r, row));
  }

  return rows;
}

// fetch(stmt, kinds, max) -> rows fetches the next rows (at most max, or all
// of them if max is 0), each as an array. Fewer than max rows means that there
// are no more. kinds has a character for how each column is read:
//
//   i  SQL_BIGINT as a number
//   I  SQL_BIGINT as a number (a RangeError if it doesn't fit)
//   b  SQL_BIGINT as a bigint
//   d  SQL_DOUBLE as a number
//   r  SQL_REAL as a number
//   o  SQL_CHAR as a boolean
//   s  SQL_CHAR as a string
//   x  SQL_BINARY as a Buffer
//
// A NULL is null.
static napi_value fetch(napi_env env, napi_callback_info info) {
  ARGS(3);
  int32_t stmt, max;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &stmt));
  NAPI_CALL(napi_get_value_int32(env, argv[2], &max));

  // A query can have any number of columns, so kinds is allocated.
  size_t n;
  NAPI_CALL(napi_get_value_string_latin1(env, argv[1], NULL, 0, &n));
  char *kinds = malloc(n + 1);
  if (kinds == NULL) {
    napi_throw_error(env, NULL, "out of memory");
    return NULL;
  }
  if (napi_get_value_string_latin1(env, argv[1], kinds, n + 1, &n) != napi_ok) {
    throw_napi_error(env);
    free(kinds);
    return NULL;
  }

  napi_value rows = fetch_rows(env, stmt, kinds, n, max);
  free(kinds);
  return rows;
}

// new_callback makes a callback for a connection, which calls fn. kinds is a
// string (for a custom function), or NULL. It returns NULL (and throws) if it
// can't be made.
static callback *new_callback(napi_env env, SQLINTEGER dbc, napi_value fn, napi_value kinds) {
  callback *cb = calloc(1, sizeof(callback));
  if (cb == NULL) {
    napi_throw_error(env, NULL, "out of memory");
    return NULL;
  }
  cb->env = env;
  cb->dbc = dbc;
  if (kinds != NULL && (cb->kinds = get_string(env, kinds, &cb->nkinds)) == NULL) {
    free(cb);
    return NULL;
  }
  if (napi_create_reference(env, fn, 1, &cb->fn) != napi_ok) {
    throw_napi_error(env);
    free(cb->kinds);
    free(cb);
    return NULL;
  }

  return cb;
}

// add_callback keeps a callback once the routine that registered it (which
// returned rc) has succeeded, so that it's freed when its connection is
// disconnected. Otherwise, it's freed and the error is thrown.
static napi_value add_callback(napi_env env, instance *inst, callback *cb, SQLRETURN rc) {
  if (check(env, rc, SQL_HANDLE_DBC, cb->dbc) < 0) {
    free_callback(env, cb);
    return NULL;
  }
  cb->next = inst->callbacks;
  inst->callbacks = cb;

  return undefined(env);
}

// call_js calls the JavaScript function of a callback. It returns NULL if
// that fails.
static napi_value call_js(napi_env env, callback *cb, size_t argc, napi_value *argv) {
  napi_value fn, global, result;
  NAPI_CALL(napi_get_reference_value(env, cb->fn, &fn));
  NAPI_CALL(napi_get_global(env, &global));
  NAPI_CALL(napi_call_function(env, global, fn, argc, argv, &result));
  return result;
}

// set_error raises the exception condition from a string that the JavaScript
// function returned instead of a value, which is the SQLSTATE then the
// message. Call is a VSQLHFUNC or a VSQLHTABLE. It always returns SQL_ERROR.
static SQLRETURN set_error(napi_env env, SQLINTEGER call, napi_value error) {
  size_t length;
  char *s = get_string(env, error, &length);
  if (s == NULL) {
    return SQL_ERROR;
  }

  char sqlstate[6] = {0};
  memcpy(sqlstate, s, length < 5 ? length : 5);
  VSQLSetError(call, (SQLCHAR *)sqlstate, (SQLCHAR *)(length < 5 ? "" : s + 5), SQL_NTS);
  free(s);
  return SQL_ERROR;
}

// is_string is 1 if a value is a string, 0 if it isn't, or -1 if that can't
// be known.
static int is_string(napi_env env, napi_value value) {
  napi_valuetype type;
  if (napi_typeof(env, value, &type) != napi_ok) {
    return -1;
  }

  return type == napi_string;
}

// finish ends a call of a callback. An exception that's still pending (from a
// Node-API call that failed) is cleared, since it can't be thrown into
// libvsql. The statement fails with 38000 (external routine exception) instead,
// or the exception condition of a VSQL routine that failed.
static SQLRETURN finish(napi_env env, napi_handle_scope scope, SQLRETURN rc) {
  bool pending = false;
  napi_value exception;
  if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
    napi_get_and_clear_last_exception(env, &exception);
  }
  napi_close_handle_scope(env, scope);
  return rc;
}

// read_arguments reads the arguments of a custom function into an array, or
// returns NULL.
static napi_value read_arguments(napi_env env, callback *cb, VSQLHFUNC call, SQLSMALLINT n) {
  napi_value args;
  NAPI_CALL(napi_create_array_with_length(env, (size_t)n, &args));
  reader r = {get_argument, 0, call, 1};
  for (SQLSMALLINT i = 0; i < n; i++) {
    // Each argument has a kind, unless the CREATE FUNCTION was split differently.
    char kind = (size_t)i < cb->nkinds ? cb->kinds[i] : 's';
    napi_value value = get_value(env, &r, (SQLSMALLINT)(i + 1), kind);
    if (value == NULL) {
      return NULL;
    }
    NAPI_CALL(napi_set_element(env, args, (uint32_t)i, value));
  }

  return args;
}

// call_function is the C function of every custom function (a VSQLFUNCTION).
// It calls the JavaScript function with an array of the arguments, which
// returns the result (see get_param), or a string for an error (see set_error).
static SQLRETURN call_function(VSQLHFUNC call, SQLSMALLINT n, SQLPOINTER user_data) {
  callback *cb = user_data;
  napi_env env = cb->env;
  napi_handle_scope scope;
  if (napi_open_handle_scope(env, &scope) != napi_ok) {
    return SQL_ERROR;
  }

  napi_value args = read_arguments(env, cb, call, n);
  napi_value result = args == NULL ? NULL : call_js(env, cb, 1, &args);
  int string = result == NULL ? -1 : is_string(env, result);
  if (string < 0) {
    return finish(env, scope, SQL_ERROR);
  }
  if (string) {
    return finish(env, scope, set_error(env, call, result));
  }

  param p = {0};
  SQLRETURN rc = SQL_ERROR;
  if (get_param(env, result, &p) == 0) {
    rc = VSQLSetResult(call, (SQLSMALLINT)p.value_type, p.pointer, p.ind);
  }
  free(p.s);
  return finish(env, scope, rc);
}

// add_rows adds rows to a virtual table, each an array of the values of its
// columns (see get_param), and ends the read.
static SQLRETURN add_rows(napi_env env, VSQLHTABLE table, napi_value rows) {
  uint32_t n, columns;
  if (napi_get_array_length(env, rows, &n) != napi_ok) {
    return SQL_ERROR;
  }
  for (uint32_t i = 0; i < n; i++) {
    napi_value row;
    if (napi_get_element(env, rows, i, &row) != napi_ok ||
        napi_get_array_length(env, row, &columns) != napi_ok) {
      return SQL_ERROR;
    }
    for (uint32_t j = 0; j < columns; j++) {
      napi_value value;
      param p = {0};
      if (napi_get_element(env, row, j, &value) != napi_ok || get_param(env, value, &p) < 0) {
        free(p.s);
        return SQL_ERROR;
      }
      SQLRETURN rc =
          VSQLSetColumn(table, (SQLSMALLINT)(j + 1), (SQLSMALLINT)p.value_type, p.pointer, p.ind);
      free(p.s);
      if (rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO) {
        return SQL_ERROR;
      }
    }
    if (VSQLAddRow(table) != SQL_SUCCESS) {
      return SQL_ERROR;
    }
  }

  return VSQLEndTable(table);
}

// read_table is the C function of every virtual table (a VSQLTABLEFUNCTION).
// It calls the JavaScript function, which returns all of the rows (see
// add_rows), or a string for an error (see set_error), so there's only ever
// one batch.
static SQLRETURN read_table(VSQLHTABLE table, SQLINTEGER batch, SQLPOINTER user_data) {
  (void)batch;
  callback *cb = user_data;
  napi_env env = cb->env;
  napi_handle_scope scope;
  if (napi_open_handle_scope(env, &scope) != napi_ok) {
    return SQL_ERROR;
  }

  napi_value result = call_js(env, cb, 0, NULL);
  int string = result == NULL ? -1 : is_string(env, result);
  if (string < 0) {
    return finish(env, scope, SQL_ERROR);
  }
  if (string) {
    return finish(env, scope, set_error(env, table, result));
  }

  return finish(env, scope, add_rows(env, table, result));
}

// createFunction(dbc, sql, kinds, fn) registers a custom function, where
// kinds is how each argument is read (see fetch), and fn is called with an
// array of them (see call_function).
static napi_value create_function(napi_env env, napi_callback_info info) {
  ARGS(4);
  int32_t dbc;
  instance *inst = NULL;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_instance_data(env, (void **)&inst));
  size_t length;
  char *sql = get_string(env, argv[1], &length);
  if (sql == NULL) {
    return NULL;
  }
  callback *cb = new_callback(env, dbc, argv[3], argv[2]);
  if (cb == NULL) {
    free(sql);
    return NULL;
  }

  SQLRETURN rc = VSQLCreateFunction(dbc, (SQLCHAR *)sql, SQL_NTS, call_function, cb);
  free(sql);
  return add_callback(env, inst, cb, rc);
}

// createVirtualTable(dbc, createTable, fn) registers a virtual table, where fn
// returns its rows (see read_table).
static napi_value create_virtual_table(napi_env env, napi_callback_info info) {
  ARGS(3);
  int32_t dbc;
  instance *inst = NULL;
  NAPI_CALL(napi_get_value_int32(env, argv[0], &dbc));
  NAPI_CALL(napi_get_instance_data(env, (void **)&inst));
  size_t length;
  char *create_table = get_string(env, argv[1], &length);
  if (create_table == NULL) {
    return NULL;
  }
  callback *cb = new_callback(env, dbc, argv[2], NULL);
  if (cb == NULL) {
    free(create_table);
    return NULL;
  }

  SQLRETURN rc = VSQLCreateVirtualTable(dbc, (SQLCHAR *)create_table, SQL_NTS, read_table, cb);
  free(create_table);
  return add_callback(env, inst, cb, rc);
}

static void free_instance(napi_env env, void *data, void *hint) {
  instance *inst = data;
  free_callbacks(env, inst, SQL_NULL_HANDLE);
  if (inst->error_factory != NULL) {
    napi_delete_reference(env, inst->error_factory);
  }
  if (inst->warn != NULL) {
    napi_delete_reference(env, inst->warn);
  }
  free(inst);
}

// The constants that the JavaScript code needs.
static const struct {
  const char *name;
  int32_t value;
} constants[] = {
    {"SQL_HANDLE_ENV", SQL_HANDLE_ENV},
    {"SQL_HANDLE_DBC", SQL_HANDLE_DBC},
    {"SQL_HANDLE_STMT", SQL_HANDLE_STMT},
    {"SQL_NULL_HANDLE", SQL_NULL_HANDLE},
    {"SQL_CHAR", SQL_CHAR},
    {"SQL_NUMERIC", SQL_NUMERIC},
    {"SQL_DECIMAL", SQL_DECIMAL},
    {"SQL_INTEGER", SQL_INTEGER},
    {"SQL_SMALLINT", SQL_SMALLINT},
    {"SQL_FLOAT", SQL_FLOAT},
    {"SQL_REAL", SQL_REAL},
    {"SQL_DOUBLE", SQL_DOUBLE},
    {"SQL_VARCHAR", SQL_VARCHAR},
    {"SQL_BOOLEAN", SQL_BOOLEAN},
    {"SQL_BIGINT", SQL_BIGINT},
    {"SQL_TYPE_DATE", SQL_TYPE_DATE},
    {"SQL_TYPE_TIME", SQL_TYPE_TIME},
    {"SQL_TYPE_TIMESTAMP", SQL_TYPE_TIMESTAMP},
    {"SQL_TYPE_TIME_WITH_TIMEZONE", SQL_TYPE_TIME_WITH_TIMEZONE},
    {"SQL_TYPE_TIMESTAMP_WITH_TIMEZONE", SQL_TYPE_TIMESTAMP_WITH_TIMEZONE},
    {"SQL_DECFLOAT", SQL_DECFLOAT},
    {"SQL_BINARY", SQL_BINARY},
    {"SQL_VARBINARY", SQL_VARBINARY},
    {"SQL_BLOB", SQL_BLOB},
    {"SQL_CLOB", SQL_CLOB},
    {"SQL_JSON", SQL_JSON},
    {"SQL_INTERVAL_YEAR", SQL_INTERVAL_YEAR},
    {"SQL_INTERVAL_MONTH", SQL_INTERVAL_MONTH},
    {"SQL_INTERVAL_DAY", SQL_INTERVAL_DAY},
    {"SQL_INTERVAL_HOUR", SQL_INTERVAL_HOUR},
    {"SQL_INTERVAL_MINUTE", SQL_INTERVAL_MINUTE},
    {"SQL_INTERVAL_SECOND", SQL_INTERVAL_SECOND},
    {"SQL_INTERVAL_YEAR_TO_MONTH", SQL_INTERVAL_YEAR_TO_MONTH},
    {"SQL_INTERVAL_DAY_TO_HOUR", SQL_INTERVAL_DAY_TO_HOUR},
    {"SQL_INTERVAL_DAY_TO_MINUTE", SQL_INTERVAL_DAY_TO_MINUTE},
    {"SQL_INTERVAL_DAY_TO_SECOND", SQL_INTERVAL_DAY_TO_SECOND},
    {"SQL_INTERVAL_HOUR_TO_MINUTE", SQL_INTERVAL_HOUR_TO_MINUTE},
    {"SQL_INTERVAL_HOUR_TO_SECOND", SQL_INTERVAL_HOUR_TO_SECOND},
    {"SQL_INTERVAL_MINUTE_TO_SECOND", SQL_INTERVAL_MINUTE_TO_SECOND},
    {"SQL_TRANSACTION_READ_ONLY", SQL_TRANSACTION_READ_ONLY},
    {"SQL_TRANSACTION_READ_UNCOMMITTED", SQL_TRANSACTION_READ_UNCOMMITTED},
    {"SQL_TRANSACTION_REPEATABLE_READ", SQL_TRANSACTION_REPEATABLE_READ},
    {"SQL_TRANSACTION_SERIALIZABLE", SQL_TRANSACTION_SERIALIZABLE},
    {"SQL_ATTR_VSQL_LOCK_TIMEOUT", SQL_ATTR_VSQL_LOCK_TIMEOUT},
    {"SQL_ATTR_VSQL_CREATE_INDEX_TIMEOUT", SQL_ATTR_VSQL_CREATE_INDEX_TIMEOUT},
    {"SQL_ATTR_VSQL_ISOLATION_LEVEL", SQL_ATTR_VSQL_ISOLATION_LEVEL},
    {"SQL_ATTR_VSQL_CACHE_SIZE", SQL_ATTR_VSQL_CACHE_SIZE},
    {"SQL_ATTR_VSQL_PAGE_SIZE", SQL_ATTR_VSQL_PAGE_SIZE},
    {"SQL_ATTR_VSQL_FULL_FSYNC", SQL_ATTR_VSQL_FULL_FSYNC},
    {"SQL_TRUE", SQL_TRUE},
    {"SQL_FALSE", SQL_FALSE},
    {"SQL_ATTR_IMP_ROW_DESC", SQL_ATTR_IMP_ROW_DESC},
    {"SQL_ATTR_IMP_PARAM_DESC", SQL_ATTR_IMP_PARAM_DESC},
    {"SQL_DESC_COUNT", SQL_DESC_COUNT},
    {"SQL_DESC_KEY_TYPE", SQL_DESC_KEY_TYPE},
    {"SQL_DESC_KEY_MEMBER", SQL_DESC_KEY_MEMBER},
    {"SQL_DESC_TYPE", SQL_DESC_TYPE},
    {"SQL_DESC_DATETIME_INTERVAL_CODE", SQL_DESC_DATETIME_INTERVAL_CODE},
    {"SQL_DESC_DATETIME_INTERVAL_PRECISION", SQL_DESC_DATETIME_INTERVAL_PRECISION},
    {"SQL_DESC_LENGTH", SQL_DESC_LENGTH},
    {"SQL_DESC_OCTET_LENGTH", SQL_DESC_OCTET_LENGTH},
    {"SQL_DESC_PRECISION", SQL_DESC_PRECISION},
    {"SQL_DESC_SCALE", SQL_DESC_SCALE},
    {"SQL_DESC_NULLABLE", SQL_DESC_NULLABLE},
    {"SQL_DATETIME", SQL_DATETIME},
    {"SQL_INTERVAL", SQL_INTERVAL},
    {"SQL_DBMS_NAME", SQL_DBMS_NAME},
    {"SQL_DBMS_VERSION", SQL_DBMS_VERSION},
    {"SQL_VSQL_BUILD_VERSION", SQL_VSQL_BUILD_VERSION},
    {"SQL_VSQL_BUILD_COMMIT", SQL_VSQL_BUILD_COMMIT},
    {"SQL_VSQL_BUILD_DATE", SQL_VSQL_BUILD_DATE},
    {"SQL_VSQL_BUILD_V_VERSION", SQL_VSQL_BUILD_V_VERSION},
    {"SQL_VSQL_BUILD_V_COMMIT", SQL_VSQL_BUILD_V_COMMIT},
    {"SQL_VSQL_BUILD_C_COMPILER", SQL_VSQL_BUILD_C_COMPILER},
    {"SQL_VSQL_OPERATING_SYSTEM", SQL_VSQL_OPERATING_SYSTEM},
    {"SQL_VSQL_MACHINE", SQL_VSQL_MACHINE},
    {"SQL_VSQL_FILE_READ_VERSION", SQL_VSQL_FILE_READ_VERSION},
    {"SQL_VSQL_FILE_WRITE_VERSION", SQL_VSQL_FILE_WRITE_VERSION},
    {"SQL_NO_NULLS", SQL_NO_NULLS},
    {"SQL_NULLABLE", SQL_NULLABLE},
    {"SQL_TRANSACTION_READ_WRITE", SQL_TRANSACTION_READ_WRITE},
    {"SQL_TRANSACTION_READ_COMMITTED", SQL_TRANSACTION_READ_COMMITTED},
    {NULL, 0},
};

NAPI_MODULE_INIT() {
  instance *inst = calloc(1, sizeof(instance));
  if (inst == NULL) {
    napi_throw_error(env, NULL, "out of memory");
    return NULL;
  }
  if (napi_set_instance_data(env, inst, free_instance, NULL) != napi_ok) {
    free(inst);
    return NULL;
  }

  napi_property_descriptor functions[] = {
      {"setErrorFactory", NULL, set_error_factory, NULL, NULL, NULL, napi_default, NULL},
      {"allocHandle", NULL, alloc_handle, NULL, NULL, NULL, napi_default, NULL},
      {"freeHandle", NULL, free_handle, NULL, NULL, NULL, napi_default, NULL},
      {"connect", NULL, connect, NULL, NULL, NULL, napi_default, NULL},
      {"disconnect", NULL, disconnect, NULL, NULL, NULL, napi_default, NULL},
      {"setAutocommit", NULL, set_autocommit, NULL, NULL, NULL, napi_default, NULL},
      {"setConnectAttr", NULL, set_connect_attr, NULL, NULL, NULL, napi_default, NULL},
      {"startTran", NULL, start_tran, NULL, NULL, NULL, napi_default, NULL},
      {"endTran", NULL, end_tran, NULL, NULL, NULL, napi_default, NULL},
      {"endSavepoint", NULL, end_savepoint, NULL, NULL, NULL, napi_default, NULL},
      {"transactionActive", NULL, transaction_active, NULL, NULL, NULL, napi_default, NULL},
      {"getInfo", NULL, get_info, NULL, NULL, NULL, napi_default, NULL},
      {"descField", NULL, desc_field, NULL, NULL, NULL, napi_default, NULL},
      {"prepare", NULL, prepare, NULL, NULL, NULL, napi_default, NULL},
      {"execute", NULL, execute, NULL, NULL, NULL, napi_default, NULL},
      {"rowCount", NULL, row_count, NULL, NULL, NULL, napi_default, NULL},
      {"numResultCols", NULL, num_result_cols, NULL, NULL, NULL, napi_default, NULL},
      {"describeCol", NULL, describe_col, NULL, NULL, NULL, napi_default, NULL},
      {"closeCursor", NULL, close_cursor, NULL, NULL, NULL, napi_default, NULL},
      {"fetch", NULL, fetch, NULL, NULL, NULL, napi_default, NULL},
      {"createFunction", NULL, create_function, NULL, NULL, NULL, napi_default, NULL},
      {"createVirtualTable", NULL, create_virtual_table, NULL, NULL, NULL, napi_default, NULL},
  };
  NAPI_CALL(napi_define_properties(env, exports, sizeof(functions) / sizeof(functions[0]),
                                   functions));

  for (int i = 0; constants[i].name != NULL; i++) {
    napi_value value;
    NAPI_CALL(napi_create_int32(env, constants[i].value, &value));
    NAPI_CALL(napi_set_named_property(env, exports, constants[i].name, value));
  }

  return exports;
}
