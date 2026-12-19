// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import {expect} from 'chai';
import {describe, it} from 'mocha';

import {DataTarget, TurboshaftCustomDataPhase} from '../src/phases/turboshaft-custom-data-phase';
import {TurboshaftGraphOperation} from '../src/phases/turboshaft-graph-phase/turboshaft-graph-operation';

function makeOp(title: string, properties: string): TurboshaftGraphOperation {
  const op = new TurboshaftGraphOperation(
      1, title, null, null, null, null, '🁣🁣 🁣🁣 🁣🁣 🁣 _ _ _', properties);
  const customData = new TurboshaftCustomDataPhase(
      'Properties', DataTarget.Nodes, [{key: 1, value: properties}]);
  op.propertiesChanged(customData);
  return op;
}

describe('TurboshaftGraphOperation compact printing', () => {
  it('strips hex bits from non-NaN float constants inline', () => {
    const f64 = makeOp('Constant', '[float64: 1.5 (0x3ff8000000000000)]');
    expect(f64.compactPrinter).to.not.be.null;
    expect(f64.compactPrinter.IsFullyInlined()).to.be.true;
    expect(f64.compactPrinter.PrintInLine()).to.include('1.5<tspan');
    expect(f64.compactPrinter.PrintInLine())
        .to.not.include('0x3ff8000000000000');
    expect(f64.getTitle()).to.include('0x3ff8000000000000');

    const f32 = makeOp('Constant', '[float32: -0 (0x80000000)]');
    expect(f32.compactPrinter).to.not.be.null;
    expect(f32.compactPrinter.PrintInLine()).to.include('-0<tspan');
    expect(f32.compactPrinter.PrintInLine()).to.not.include('0x80000000');
  });

  it('preserves NaN hex bits on float constants', () => {
    const nan = makeOp('Constant', '[float64: nan (0x7ff8000000000000)]');
    expect(nan.compactPrinter).to.not.be.null;
    expect(nan.compactPrinter.PrintInLine())
        .to.include('nan (0x7ff8000000000000)');

    const holeNan =
        makeOp('Constant', '[float64: nan (hole nan: 0xfff7ffff7fffffff)]');
    expect(holeNan.compactPrinter).to.not.be.null;
    expect(holeNan.compactPrinter.PrintInLine())
        .to.include('nan (hole nan: 0xfff7ffff7fffffff)');
  });

  it('parses Load options with trailing flags', () => {
    const noOffset =
        makeOp('Load', '[raw, trapping, Int32, Word32, not load eliminable]');
    expect(noOffset.compactPrinter).to.not.be.null;

    const full = makeOp(
        'Load',
        '[tagged base, unaligned, trapping, immutable, atomic with memory order SeqCst, ' +
            'TaggedPointer, Tagged, element size: 2^3, offset: 16, not load eliminable, shared_base]');
    expect(full.compactPrinter).to.not.be.null;
  });

  it('parses Store options with trailing flags', () => {
    const noInit =
        makeOp('Store', '[raw, Float64, NoWriteBarrier, not load eliminable]');
    expect(noInit.compactPrinter).to.not.be.null;

    const withInit = makeOp(
        'Store',
        '[tagged base, unaligned, TaggedPointer, PointerWriteBarrier, ' +
            'element size: 2^2, offset: 8, initializing, not load eliminable]');
    expect(withInit.compactPrinter).to.not.be.null;
  });
});
