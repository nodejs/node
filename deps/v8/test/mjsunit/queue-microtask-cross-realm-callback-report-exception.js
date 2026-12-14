// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// d8 version of WPT html/webappapis/microtask-queuing/
// queue-microtask-cross-realm-callback-report-exception.html

// Simulate 3 iframes.
frames = [];
for (let i = 0; i < 3; ++i) {
  frames[i] = Realm.global(Realm.createAllowCrossRealmAccess());
  frames[i].parent = globalThis;
}

const onerrorCalls = [];
globalThis.onerror = function() { onerrorCalls.push("top"); }
frames[0].onerror = () => { onerrorCalls.push("frame0"); };
frames[1].onerror = () => { onerrorCalls.push("frame1"); };
frames[2].onerror = () => { onerrorCalls.push("frame2"); };

(function test() {
  const throwingInFrame1 =
      new frames[1].Function(`throw new parent.frames[2].Error("PASS");`);
  frames[0].queueMicrotask(throwingInFrame1);
  // Proxy created in frame0 wrapping frame1's function should report in frame1.
  frames[0].queueMicrotask(new frames[0].Proxy(throwingInFrame1, {}));
  // Bound function created in frame0 wrapping frame1's function should report
  // in frame1.
  frames[0].queueMicrotask(
      frames[0].Function.prototype.bind.call(throwingInFrame1, null));

  setTimeout(() => {
    assertArrayEquals(onerrorCalls, ["frame1", "frame1", "frame1"]);
  });
})();
