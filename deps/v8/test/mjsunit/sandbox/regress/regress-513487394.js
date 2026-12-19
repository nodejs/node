// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --wasm-wasmfx

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const addrOf = obj => Sandbox.getAddressOf(obj);
const read32 = addr => memory.getUint32(addr, true);
const write32 = (addr, val) => memory.setUint32(addr, val, true);

const kWasmTagObjectType = Sandbox.getInstanceTypeIdFor('WASM_TAG_OBJECT_TYPE');
const kCanonicalTypeIndexOffset =
    Sandbox.getFieldOffset(kWasmTagObjectType, 'canonical_type_index');

function buildCatcherTypes(builder) {
  const structType = builder.addStruct([makeField(kWasmI64, true)]);
  const tagSig = builder.addType(makeSig([wasmRefType(structType)], []));
  const fnSig = builder.addType(kSig_v_v);
  const contType = builder.addCont(fnSig);
  const blockSig = builder.addType(
      makeSig([], [wasmRefType(structType), wasmRefType(contType)]));
  return {structType, tagSig, fnSig, contType, blockSig};
}

// Suspender module: imports an (i64) tag and suspends with a raw i64 value
// pointing outside the sandbox.
const suspBuilder = new WasmModuleBuilder();
const suspTagSig = suspBuilder.addType(makeSig([kWasmI64], []));
const suspTag = suspBuilder.addImportedTag('m', 't', suspTagSig);
suspBuilder.addFunction('worker', kSig_v_v)
    .addBody([
      ...wasmI64Const(0x414141414141n),
      kExprSuspend,
      suspTag,
    ])
    .exportFunc();

// Probe module exporting a tag of signature ((ref $S)) so we can read its
// canonical_type_index.
const probeBuilder = new WasmModuleBuilder();
const pT = buildCatcherTypes(probeBuilder);
const probeTagIdx = probeBuilder.addTag(pT.tagSig);
probeBuilder.addExportOfKind('t', kExternalTag, probeTagIdx);
const probeInst = probeBuilder.instantiate();

// Catcher module expecting an imported tag of signature ((ref $S)).
const catchBuilder = new WasmModuleBuilder();
const cT = buildCatcherTypes(catchBuilder);
const cTag = catchBuilder.addImportedTag('m', 't', cT.tagSig);
const cWorker = catchBuilder.addImport('m', 'worker', cT.fnSig);
catchBuilder.addDeclarativeElementSegment([cWorker]);
catchBuilder.addFunction('main', kSig_v_v)
    .addBody([
      kExprBlock,
      cT.blockSig,
      kExprRefFunc,
      cWorker,
      kExprContNew,
      cT.contType,
      kExprResume,
      cT.contType,
      1,
      kOnSuspend,
      cTag,
      0,
      kExprReturn,
      kExprEnd,
      kExprDrop,
      ...wasmI64Const(0x42424242n),
      kGCPrefix,
      kExprStructSet,
      cT.structType,
      0,
    ])
    .exportFunc();

// Instantiate the suspender with an (i64) tag, then corrupt that tag's
// in-sandbox canonical_type_index to match ((ref $S)) so the catcher imports
// the same WasmExceptionTag under a conflicting signature.
const jsTag = new WebAssembly.Tag({parameters: ['i64']});
const suspInst = suspBuilder.instantiate({m: {t: jsTag}});
const structCanonIdx =
    read32(addrOf(probeInst.exports.t) + kCanonicalTypeIndexOffset);
write32(addrOf(jsTag) + kCanonicalTypeIndexOffset, structCanonIdx);

const catchInst =
    catchBuilder.instantiate({m: {t: jsTag, worker: suspInst.exports.worker}});

// Suspending must detect the mismatched canonical tag signatures between
// suspender and handler and abort safely via SBXCHECK rather than writing
// out of the sandbox.
catchInst.exports.main();
assertUnreachable('Process should have been killed.');
