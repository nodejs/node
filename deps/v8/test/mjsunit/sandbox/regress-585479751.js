// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --expose-externalize-string

// Mutating a cached external string's map in-sandbox to an uncached external
// two-byte string must not expose a null cached_data_, which combined with
// large SlicedString offsets would read past the 4 GiB null guard region.

const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));

const kSlicedOneByteStringType =
    Sandbox.getInstanceTypeIdFor('SLICED_ONE_BYTE_STRING_TYPE');
const kStringLengthOffset =
    Sandbox.getFieldOffset(kSlicedOneByteStringType, 'length');
const kSlicedParentOffset =
    Sandbox.getFieldOffset(kSlicedOneByteStringType, 'parent');
const kSlicedOffsetOffset =
    Sandbox.getFieldOffset(kSlicedOneByteStringType, 'offset');

// Create a cached external one-byte string and grab the uncached two-byte map.
const ext = createExternalizableString('a'.repeat(100));
externalizeString(ext);
const ext_addr = Sandbox.getAddressOf(ext);

const uncached_two_byte = createUncachedExternalString('\u1234'.repeat(20));
const uncached_two_byte_map =
    mem.getUint32(Sandbox.getAddressOf(uncached_two_byte), true);

// Warm up native two-byte Irregexp code.
const re = /abcdef/y;
re.exec('\u1234'.repeat(100));

// Set up nested SlicedStrings with large offsets over the corrupted external
// string.
const base = 'a'.repeat(100);
const s1 = base.slice(20);
const s2 = base.slice(20);
const s1_addr = Sandbox.getAddressOf(s1);
const s2_addr = Sandbox.getAddressOf(s2);

mem.setUint32(ext_addr, uncached_two_byte_map, true);
mem.setUint32(ext_addr + kStringLengthOffset, 0xf0000000, true);
mem.setUint32(s1_addr + kSlicedParentOffset, ext_addr | 1, true);
mem.setUint32(s1_addr + kSlicedOffsetOffset, 0x30000000 << 1, true);
mem.setUint32(s2_addr + kStringLengthOffset, 0x30000100, true);
mem.setUint32(s2_addr + kSlicedParentOffset, s1_addr | 1, true);
mem.setUint32(s2_addr + kSlicedOffsetOffset, 0x30000000 << 1, true);

re.lastIndex = 0x30000000;
re.exec(s2);
