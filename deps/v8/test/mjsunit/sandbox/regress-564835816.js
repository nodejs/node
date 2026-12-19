// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-externalize-string --cache=after-execute

let s = createExternalizableString("A".repeat(32));
externalizeString(s, true);
let memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
let s_addr = Sandbox.getAddressOf(s);

function target() { return 1; }
target();

const kJSFunctionSfiOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE'), 'shared_function_info');
const kSfiScriptOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('SHARED_FUNCTION_INFO_TYPE'), 'script');
const kScriptSourceMappingUrlOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('SCRIPT_TYPE'), 'source_mapping_url');
const kStringLengthOffset =
    Sandbox.getFieldOffset(Sandbox.getInstanceTypeIdOf(s), 'length');

let sfi =
    memory.getUint32(Sandbox.getAddressOf(target) + kJSFunctionSfiOffset, true) - 1;
let script = memory.getUint32(sfi + kSfiScriptOffset, true) - 1;
// Attach external string s to script.source_mapping_url_
memory.setUint32(script + kScriptSourceMappingUrlOffset, s_addr + 1, true);

// Corrupt length of ExternalString s from 32 to 100000:
memory.setInt32(s_addr + kStringLengthOffset, 100000, true);
