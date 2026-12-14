// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {Protocol} = InspectorTest.start(
    'Tests that serializing deeply nested objects returns an error instead of crashing.');

function makeNestedObjectExpression(depth) {
  return `(() => {
    const root = {};
    let object = root;
    for (let i = 0; i < ${depth}; i++) object = object.next = {i};
    return root;
  })()`;
}

function logResult(label, response) {
  if (response.error) {
    const message = response.error.message.replace(
        /at position \d+/, 'at position <pos>');
    InspectorTest.log(`${label}: error ${response.error.code}: ${message}`);
  } else {
    InspectorTest.log(`${label}: ok`);
  }
}

(async () => {
  // CBOR-to-JSON conversion enforces a 300-level nesting limit (kStackLimit).
  // Deep serialization emits 3 CBOR containers per JS object level (the
  // {type, value} map, the value array, and the [key, value] entry array), so
  // 200 levels exceed the 300-level limit.
  logResult('deep 200', await Protocol.Runtime.evaluate({
    expression: makeNestedObjectExpression(200),
    serializationOptions: {serialization: 'deep'},
  }));
  // returnByValue emits 1 CBOR map per JS object level, so 350 levels exceed
  // the 300-level limit.
  logResult('returnByValue 350', await Protocol.Runtime.evaluate({
    expression: makeNestedObjectExpression(350),
    returnByValue: true,
  }));
  // 90 levels produce ~270 CBOR containers, which stays within the 300-level
  // limit.
  logResult('deep 90', await Protocol.Runtime.evaluate({
    expression: makeNestedObjectExpression(90),
    serializationOptions: {serialization: 'deep'},
  }));
  InspectorTest.completeTest();
})();
