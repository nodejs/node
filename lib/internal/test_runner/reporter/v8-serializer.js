'use strict';

const {
  ArrayPrototypePush,
  TypedArrayPrototypeGetLength,
} = primordials;
const { DefaultSerializer } = require('v8');
const { Buffer } = require('buffer');
const { serializeError } = require('internal/error_serdes');

const kMaxEventsPerFrame = 64;


module.exports = async function* v8Reporter(source) {
  const headerSerializer = new DefaultSerializer();
  headerSerializer.writeHeader();
  const headerLength = TypedArrayPrototypeGetLength(headerSerializer.releaseBuffer());

  for await (const item of source) {
    // Send up to kMaxEventsPerFrame events that are already queued in the
    // same frame, as an array, so they share one serializer and one write.
    const items = [item];
    let next;
    while (items.length < kMaxEventsPerFrame && source.readableLength > 0 &&
           (next = source.read()) !== null) {
      ArrayPrototypePush(items, next);
    }
    const originalErrors = [];
    for (let i = 0; i < items.length; i++) {
      const originalError = items[i].data.details?.error;
      if (originalError) {
        // Error is overridden with a serialized version, so that it can be
        // deserialized in the parent process.
        // Error is restored after serialization.
        items[i].data.details.error = serializeError(originalError);
      }
      originalErrors[i] = originalError;
    }
    const serializer = new DefaultSerializer();
    serializer.writeHeader();
    // Add 4 bytes, to later populate with message length
    serializer.writeRawBytes(Buffer.allocUnsafe(4));
    serializer.writeHeader();
    serializer.writeValue(items);

    for (let i = 0; i < items.length; i++) {
      if (originalErrors[i]) {
        items[i].data.details.error = originalErrors[i];
      }
    }

    const serializedMessage = serializer.releaseBuffer();
    const serializedMessageLength = serializedMessage.length - (4 + headerLength);

    serializedMessage.set([
      serializedMessageLength >> 24 & 0xFF,
      serializedMessageLength >> 16 & 0xFF,
      serializedMessageLength >> 8 & 0xFF,
      serializedMessageLength & 0xFF,
    ], headerLength);
    yield serializedMessage;
  }
};
