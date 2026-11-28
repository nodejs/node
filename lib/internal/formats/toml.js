'use strict';

const {
  ArrayIsArray,
  FunctionPrototypeSymbolHasInstance,
  Int32Array,
  ObjectGetPrototypeOf,
  ObjectPrototype,
  globalThis: {
    Temporal,
  },
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_STATE,
    ERR_TOML_PARSE,
  },
} = require('internal/errors');
const {
  isAnyArrayBuffer,
  isArrayBufferView,
} = require('internal/util/types');
const { kEmptyObject } = require('internal/util');
const {
  validateBoolean,
  validateObject,
} = require('internal/validators');

const {
  parse: parseBinding,
  stringify: stringifyBinding,
} = internalBinding('toml');

const kOffsetDateTime = 0;
const kLocalDateTime = 1;
const kLocalDate = 2;
const kLocalTime = 3;

const datetimeFields = new Int32Array(9);

const {
  TemporalInstant,
  TemporalPlainDate,
  TemporalPlainDateFrom,
  TemporalPlainDateTime,
  TemporalPlainDateTimeFrom,
  TemporalPlainTime,
  TemporalPlainTimeFrom,
  TemporalZonedDateTime,
  TemporalZonedDateTimeFrom,
} = (() => {
  if (!Temporal) return { __proto__: null };
  return {
    TemporalInstant: Temporal.Instant,
    TemporalPlainDate: Temporal.PlainDate,
    TemporalPlainDateFrom: Temporal.PlainDate.from,
    TemporalPlainDateTime: Temporal.PlainDateTime,
    TemporalPlainDateTimeFrom: Temporal.PlainDateTime.from,
    TemporalPlainTime: Temporal.PlainTime,
    TemporalPlainTimeFrom: Temporal.PlainTime.from,
    TemporalZonedDateTime: Temporal.ZonedDateTime,
    TemporalZonedDateTimeFrom: Temporal.ZonedDateTime.from,
  };
})();

function createDatetime(kind, str) {
  if (!Temporal) {
    throw new ERR_INVALID_STATE('Temporal is not available');
  }
  switch (kind) {
    case kOffsetDateTime:
      return TemporalZonedDateTimeFrom(str);
    case kLocalDateTime:
      return TemporalPlainDateTimeFrom(str);
    case kLocalDate:
      return TemporalPlainDateFrom(str);
    case kLocalTime:
      return TemporalPlainTimeFrom(str);
  }
}

function throwParseError(message, line, column) {
  const err = new ERR_TOML_PARSE(message, line, column);
  err.line = line;
  err.column = column;
  throw err;
}

function validateYear(year) {
  if (year < 0 || year > 9999) {
    throw new ERR_INVALID_ARG_VALUE('value', year, 'year must be between 0000 and 9999');
  }
}

function extractTemporal(value) {
  if (!Temporal) {
    return false;
  }

  if (FunctionPrototypeSymbolHasInstance(TemporalZonedDateTime, value)) {
    const iso = value.calendarId === 'iso8601' ? value : value.withCalendar('iso8601');
    validateYear(iso.year);
    const offsetNs = iso.offsetNanoseconds;
    if (offsetNs % 60_000_000_000 !== 0) {
      throw new ERR_INVALID_ARG_VALUE('value', value, 'offset must be a whole number of minutes');
    }
    const offsetMinutes = offsetNs / 60_000_000_000;
    if (offsetMinutes < -1439 || offsetMinutes > 1439) {
      throw new ERR_INVALID_ARG_VALUE('value', value, 'offset is out of range');
    }
    datetimeFields[0] = kOffsetDateTime;
    datetimeFields[1] = iso.year;
    datetimeFields[2] = iso.month;
    datetimeFields[3] = iso.day;
    datetimeFields[4] = iso.hour;
    datetimeFields[5] = iso.minute;
    datetimeFields[6] = iso.second;
    datetimeFields[7] = iso.millisecond * 1_000_000 + iso.microsecond * 1_000 + iso.nanosecond;
    datetimeFields[8] = offsetMinutes;
    return true;
  }

  if (FunctionPrototypeSymbolHasInstance(TemporalInstant, value)) {
    const zdt = value.toZonedDateTimeISO('UTC');
    validateYear(zdt.year);
    datetimeFields[0] = kOffsetDateTime;
    datetimeFields[1] = zdt.year;
    datetimeFields[2] = zdt.month;
    datetimeFields[3] = zdt.day;
    datetimeFields[4] = zdt.hour;
    datetimeFields[5] = zdt.minute;
    datetimeFields[6] = zdt.second;
    datetimeFields[7] = zdt.millisecond * 1_000_000 + zdt.microsecond * 1_000 + zdt.nanosecond;
    datetimeFields[8] = 0;
    return true;
  }

  if (FunctionPrototypeSymbolHasInstance(TemporalPlainDateTime, value)) {
    const iso = value.calendarId === 'iso8601' ? value : value.withCalendar('iso8601');
    validateYear(iso.year);
    datetimeFields[0] = kLocalDateTime;
    datetimeFields[1] = iso.year;
    datetimeFields[2] = iso.month;
    datetimeFields[3] = iso.day;
    datetimeFields[4] = iso.hour;
    datetimeFields[5] = iso.minute;
    datetimeFields[6] = iso.second;
    datetimeFields[7] = iso.millisecond * 1_000_000 + iso.microsecond * 1_000 + iso.nanosecond;
    datetimeFields[8] = 0;
    return true;
  }

  if (FunctionPrototypeSymbolHasInstance(TemporalPlainDate, value)) {
    const iso = value.calendarId === 'iso8601' ? value : value.withCalendar('iso8601');
    validateYear(iso.year);
    datetimeFields[0] = kLocalDate;
    datetimeFields[1] = iso.year;
    datetimeFields[2] = iso.month;
    datetimeFields[3] = iso.day;
    datetimeFields[4] = 0;
    datetimeFields[5] = 0;
    datetimeFields[6] = 0;
    datetimeFields[7] = 0;
    datetimeFields[8] = 0;
    return true;
  }

  if (FunctionPrototypeSymbolHasInstance(TemporalPlainTime, value)) {
    datetimeFields[0] = kLocalTime;
    datetimeFields[1] = 0;
    datetimeFields[2] = 0;
    datetimeFields[3] = 0;
    datetimeFields[4] = value.hour;
    datetimeFields[5] = value.minute;
    datetimeFields[6] = value.second;
    datetimeFields[7] = value.millisecond * 1_000_000 + value.microsecond * 1_000 + value.nanosecond;
    datetimeFields[8] = 0;
    return true;
  }

  return false;
}

function parse(input, options = kEmptyObject) {
  if (typeof input !== 'string' && !isArrayBufferView(input) && !isAnyArrayBuffer(input)) {
    throw new ERR_INVALID_ARG_TYPE(
      'input',
      ['string', 'ArrayBuffer', 'SharedArrayBuffer', 'TypedArray', 'DataView'],
      input,
    );
  }

  validateObject(options, 'options');
  const { bigint = false } = options;
  validateBoolean(bigint, 'options.bigint');

  return parseBinding(input, bigint, createDatetime, throwParseError);
}

function stringify(value) {
  if (typeof value !== 'object' || value === null || ArrayIsArray(value)) {
    throw new ERR_INVALID_ARG_TYPE('value', 'Object', value);
  }
  const proto = ObjectGetPrototypeOf(value);
  if (proto !== null &&
      proto !== ObjectPrototype &&
      ObjectGetPrototypeOf(proto) !== null) {
    throw new ERR_INVALID_ARG_TYPE('value', 'Object', value);
  }
  return stringifyBinding(value, ObjectPrototype, extractTemporal, datetimeFields);
}

module.exports = {
  parse,
  stringify,
};
