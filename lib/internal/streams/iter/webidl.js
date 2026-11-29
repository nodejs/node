'use strict';

const {
  ArrayBufferIsView,
} = primordials;

const {
  converters: baseConverters,
  convertToInt,
  createDictionaryConverter,
  createEnumConverter,
  createSequenceConverter,
} = require('internal/webidl');
// Load AbortSignal to register its Web IDL converter in baseConverters.
require('internal/abort_controller');
const { isAnyArrayBuffer, isUint8Array } = require('internal/util/types');

const converters = { __proto__: null };

function enforceRangeUnsignedLongLong(value, options = { __proto__: null }) {
  return convertToInt(value, 64, 'unsigned', {
    __proto__: null,
    prefix: options.prefix,
    context: options.context,
    code: options.code,
    enforceRange: true,
  });
}

converters.AbortSignal = baseConverters.AbortSignal;
converters.BackpressurePolicy = createEnumConverter('BackpressurePolicy', [
  'strict',
  'unbounded',
  'drop-oldest',
  'drop-newest',
]);
converters.enforceRangeUnsignedLongLong = enforceRangeUnsignedLongLong;
// typedef ([AllowShared, AllowResizable] ArrayBufferView or
//          [AllowResizable] ArrayBuffer or
//          [AllowResizable] SharedArrayBuffer or USVString) WriterChunk;
converters.WriterChunk = (value, options = { __proto__: null }) => {
  // With [AllowShared] and [AllowResizable], the buffer source conversions
  // cannot reject a value these checks accept, and return the same object,
  // so skip them: writes are hot, and the conversions would need their own
  // options objects. Uint8Array, the common case, is checked first.
  if (isUint8Array(value) ||
      (typeof value === 'object' && value !== null &&
       (ArrayBufferIsView(value) || isAnyArrayBuffer(value)))) {
    return value;
  }
  // Any other value is converted to a string, as for a union.
  return baseConverters.USVString(value, options);
};
converters.WriterChunkSequence = createSequenceConverter(
  converters.WriterChunk);

const signalMember = {
  __proto__: null,
  key: 'signal',
  converter: converters.AbortSignal,
};
// [EnforceRange] unsigned long long: negative, non-finite, and out of range
// values throw a TypeError here; a budget of 0 is rejected afterwards with
// a RangeError by validateBudget().
const budgetMember = {
  __proto__: null,
  key: 'budget',
  converter: converters.enforceRangeUnsignedLongLong,
};
const backpressureMember = {
  __proto__: null,
  key: 'backpressure',
  converter: converters.BackpressurePolicy,
  defaultValue: () => 'strict',
};
const limitMember = {
  __proto__: null,
  key: 'limit',
  converter: converters.enforceRangeUnsignedLongLong,
};

converters.WriteOptions = createDictionaryConverter('WriteOptions', [
  signalMember,
]);
converters.PushStreamOptions = createDictionaryConverter(
  'PushStreamOptions', [budgetMember, backpressureMember, signalMember]);
converters.PullOptions = createDictionaryConverter('PullOptions', [
  signalMember,
]);
converters.PipeToOptions = createDictionaryConverter('PipeToOptions', [
  {
    __proto__: null,
    key: 'preventClose',
    converter: baseConverters.boolean,
    defaultValue: () => false,
  },
  {
    __proto__: null,
    key: 'preventFail',
    converter: baseConverters.boolean,
    defaultValue: () => false,
  },
  signalMember,
]);
converters.PipeToSyncOptions = createDictionaryConverter(
  'PipeToSyncOptions', [
    // Node.js extension.
    {
      __proto__: null,
      key: 'failOnIncompleteClose',
      converter: baseConverters.boolean,
      defaultValue: () => false,
    },
    {
      __proto__: null,
      key: 'preventClose',
      converter: baseConverters.boolean,
      defaultValue: () => false,
    },
    {
      __proto__: null,
      key: 'preventFail',
      converter: baseConverters.boolean,
      defaultValue: () => false,
    },
  ]);
converters.ConsumeOptions = createDictionaryConverter('ConsumeOptions', [
  limitMember,
  signalMember,
]);
converters.ConsumeSyncOptions = createDictionaryConverter(
  'ConsumeSyncOptions', [limitMember]);
const encodingMember = {
  __proto__: null,
  key: 'encoding',
  converter: baseConverters.DOMString,
  defaultValue: () => 'utf-8',
};
converters.TextConsumeOptions = createDictionaryConverter(
  'TextConsumeOptions', [
    [limitMember, signalMember],
    [encodingMember],
  ]);
converters.TextConsumeSyncOptions = createDictionaryConverter(
  'TextConsumeSyncOptions', [
    [limitMember],
    [encodingMember],
  ]);
converters.MergeOptions = createDictionaryConverter('MergeOptions', [
  signalMember,
]);
converters.BroadcastOptions = createDictionaryConverter(
  'BroadcastOptions', [budgetMember, backpressureMember, signalMember]);
converters.ShareOptions = createDictionaryConverter(
  'ShareOptions', [budgetMember, backpressureMember, signalMember]);
converters.ShareSyncOptions = createDictionaryConverter(
  'ShareSyncOptions', [budgetMember, backpressureMember]);
converters.DuplexDirectionOptions = createDictionaryConverter(
  'DuplexDirectionOptions', [
    budgetMember,
    {
      __proto__: null,
      key: 'backpressure',
      converter: converters.BackpressurePolicy,
    },
  ]);
converters.DuplexOptions = createDictionaryConverter('DuplexOptions', [
  {
    __proto__: null,
    key: 'a',
    converter: converters.DuplexDirectionOptions,
  },
  {
    __proto__: null,
    key: 'b',
    converter: converters.DuplexDirectionOptions,
  },
  budgetMember,
  backpressureMember,
  signalMember,
]);

module.exports = { converters };
