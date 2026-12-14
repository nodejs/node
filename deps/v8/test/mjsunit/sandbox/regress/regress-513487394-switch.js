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

function buildPromptTypes(builder) {
  const structType = builder.addStruct([makeField(kWasmI64, true)]);
  const tagSig = builder.addType(makeSig([], [wasmRefType(structType)]));
  const entrySig = builder.addType(makeSig([], [wasmRefType(structType)]));
  const entryCont = builder.addCont(entrySig);
  return {structType, tagSig, entrySig, entryCont};
}

// Export a tag of signature ([] -> [i64]).
const i64TagBuilder = new WasmModuleBuilder();
const i64TagSig = i64TagBuilder.addType(makeSig([], [kWasmI64]));
const i64TagIdx = i64TagBuilder.addTag(i64TagSig);
i64TagBuilder.addExportOfKind('t', kExternalTag, i64TagIdx);
const i64TagInst = i64TagBuilder.instantiate();

// Switcher module: imports the ([] -> [i64]) tag and switches to a target
// continuation that returns a raw i64 value pointing outside the sandbox.
const switchBuilder = new WasmModuleBuilder();
const swTagSig = switchBuilder.addType(makeSig([], [kWasmI64]));
const swTag = switchBuilder.addImportedTag('m', 't', swTagSig);
const swRetSig = switchBuilder.addType(makeSig([], [kWasmI64]));
const swRetCont = switchBuilder.addCont(swRetSig);
const swTargetSig =
    switchBuilder.addType(makeSig([wasmRefNullType(swRetCont)], [kWasmI64]));
const swTargetCont = switchBuilder.addCont(swTargetSig);
const targetFn = switchBuilder.addFunction('target', swTargetSig).addBody([
  ...wasmI64Const(0x414141414141n),
]);
switchBuilder.addDeclarativeElementSegment([targetFn.index]);
switchBuilder.addFunction('worker', kSig_v_v)
    .addBody([
      kExprRefFunc,
      targetFn.index,
      kExprContNew,
      swTargetCont,
      kExprSwitch,
      swTargetCont,
      swTag,
      kExprUnreachable,
    ])
    .exportFunc();

// Probe module exporting a tag of signature ([] -> [(ref $S)]) so we can read
// its canonical_type_index.
const probeBuilder = new WasmModuleBuilder();
const pT = buildPromptTypes(probeBuilder);
const probeTagIdx = probeBuilder.addTag(pT.tagSig);
probeBuilder.addExportOfKind('t', kExternalTag, probeTagIdx);
const probeInst = probeBuilder.instantiate();

// Prompt module expecting an imported tag of signature ([] -> [(ref $S)]).
const promptBuilder = new WasmModuleBuilder();
const cT = buildPromptTypes(promptBuilder);
const cTag = promptBuilder.addImportedTag('m', 't', cT.tagSig);
const cWorker = promptBuilder.addImport('m', 'worker', kSig_v_v);
const entryFn = promptBuilder.addFunction('entry', cT.entrySig).addBody([
  kExprCallFunction,
  cWorker,
  kExprUnreachable,
]);
promptBuilder.addDeclarativeElementSegment([entryFn.index]);
promptBuilder.addFunction('main', kSig_v_v)
    .addBody([
      kExprRefFunc,
      entryFn.index,
      kExprContNew,
      cT.entryCont,
      kExprResume,
      cT.entryCont,
      1,
      kOnSwitch,
      cTag,
      ...wasmI64Const(0x42424242n),
      kGCPrefix,
      kExprStructSet,
      cT.structType,
      0,
    ])
    .exportFunc();

// Instantiate the switcher with the ([] -> [i64]) tag, then corrupt that tag's
// in-sandbox canonical_type_index to match ([] -> [(ref $S)]) so the prompt
// imports the same WasmExceptionTag under a conflicting return signature.
const swTagObj = i64TagInst.exports.t;
const switchInst = switchBuilder.instantiate({m: {t: swTagObj}});
const structCanonIdx =
    read32(addrOf(probeInst.exports.t) + kCanonicalTypeIndexOffset);
write32(addrOf(swTagObj) + kCanonicalTypeIndexOffset, structCanonIdx);

const promptInst = promptBuilder.instantiate(
    {m: {t: swTagObj, worker: switchInst.exports.worker}});

// Switching must detect the mismatched canonical tag signatures between
// switcher and prompt and abort safely via SBXCHECK rather than writing out of
// the sandbox.
promptInst.exports.main();
assertUnreachable('Process should have been killed.');
