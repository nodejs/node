// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

let ta = {};
let tb = {};
const owner = {x: 1.5, v: 1};

class Guard extends null {
  constructor(value) {
    return value;
  }
}

async function dead(a, b, skip) {
  if (skip) return;
  new Guard(a);
  with (b) {
    for (;;) {
      if (1 === 2) continue;
      {
        let y = this.x;
        await 0;
        let z =
            (y - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1) < 2147483647
                ? y
                : (this.v & 1);
        return z - 2147483648;
        function capture() {
          return y;
        }
      }
    }
  }
}

function f(v, branch, out, port, skip, hole, callback, spin) {
  let box = {t: 1e11};
  let t;
  while (true) {
    t = box.t - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 -
        1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1 - 1;
    if (!spin) break;
    while (t) {}
  }
  let x = v & 0x7fffffff;
  let a = t ? x : ta;
  let c = t ? x : tb;
  if (branch) return dead.call(owner, a, c, skip);

  let z = x - 2147483648;
  let value;
  switch (hole) {
    default:
      value = z + 134217728;
      break;
    case true:
      let checked = owner;
    case false:
      value = checked;
  }
  if (port) return port(callback, value, undefined, skip);
  out.parcel = value;
  return z + 2147483647;
}

function noop(a, b) {
  return b;
}
function noopOther(a, b) {
  return b;
}
const ports = [noop, noopOther];
const view = new Uint32Array(128);
const channel = {parcel: view};
channel.parcel = {};
channel.parcel = view;

function size(holder) {
  return holder.parcel.length;
}

%PrepareFunctionForOptimization(Guard);
%PrepareFunctionForOptimization(dead);
%PrepareFunctionForOptimization(f);
%PrepareFunctionForOptimization(size);

async function test() {
  for (let i = 0; i < 4; i++) {
    owner.x = i % 2 ? i + 0.5 : 3e9;
    await dead.call(owner, ta, tb, false);
    ports[i & 1](0, owner, 0, false);
    f(2147483647, true, 0, 0, true);
    f(-2147483648, false, 0, ports[i & 1], true);
    size(channel);
    f(2147483647, false, channel, 0, false, true);
    channel.parcel = view;
  }

  %OptimizeFunctionOnNextCall(f);
  const observed = f(2147483647, false, channel, 0, false, true);
  channel.parcel = view;
  assertEquals(2147483646, observed);

  f(0x7f000000, false, channel, 0, false);
  %OptimizeFunctionOnNextCall(size);
  assertEquals(undefined, size(channel));
}

assertPromiseResult(test());
