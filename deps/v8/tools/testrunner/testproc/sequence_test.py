#!/usr/bin/env python3
# Copyright 2021 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""
Test integrating the sequence processor into a simple test pipeline.
"""

import os
import sys
import unittest

# Needed because the test runner contains relative imports.
TOOLS_PATH = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.append(TOOLS_PATH)

from testrunner.testproc.loader import LoadProc
from testrunner.testproc.sequence import SequenceProc
from testrunner.utils.test_utils import (
    FakeExecutionProc,
    FakeResultObserver,
    FakeTest,
)


class TestSequenceProc(unittest.TestCase):

  def _test(self, tests, batch_size, max_heavy):
    # Set up a simple processing pipeline:
    # Loader -> observe results -> sequencer -> execution.
    loader = LoadProc(iter(tests), initial_batch_size=batch_size)
    results = FakeResultObserver()
    sequence_proc = SequenceProc(max_heavy)
    execution = FakeExecutionProc()
    loader.connect_to(results)
    results.connect_to(sequence_proc)
    sequence_proc.connect_to(execution)

    # Fill the execution queue (with the number of tests potentially
    # executed in parallel).
    loader.load_initial_tests()

    # Simulate the execution test by test.
    while execution.tests:
      # Assert the invariant of maximum heavy tests executed simultaneously.
      self.assertLessEqual(
          sum(int(test.is_heavy) for test in execution.tests), max_heavy)

      # As in the real pipeline, running a test and returning its result
      # will add another test into the pipeline.
      execution.complete(index=-1)

    # Ensure that all tests are processed and deliver results.
    self.assertEqual(
        set(test.name for test in tests),
        set(test.name for test, _ in results.results))

  def test_wrong_usage(self):
    with self.assertRaises(Exception):
      SequenceProc(0)

  def test_no_tests(self):
    self._test([], 1, 1)

  def test_large_batch_light(self):
    self._test([
        FakeTest(0, False),
        FakeTest(1, False),
        FakeTest(2, False),
    ], 4, 1)

  def test_small_batch_light(self):
    self._test([
        FakeTest(0, False),
        FakeTest(1, False),
        FakeTest(2, False),
    ], 2, 1)

  def test_large_batch_heavy(self):
    self._test([
        FakeTest(0, True),
        FakeTest(1, True),
        FakeTest(2, True),
    ], 4, 1)

  def test_small_batch_heavy(self):
    self._test([
        FakeTest(0, True),
        FakeTest(1, True),
        FakeTest(2, True),
    ], 2, 1)

  def test_large_batch_mixed(self):
    self._test([
        FakeTest(0, True),
        FakeTest(1, False),
        FakeTest(2, True),
        FakeTest(3, False),
    ], 4, 1)

  def test_small_batch_mixed(self):
    self._test([
        FakeTest(0, True),
        FakeTest(1, False),
        FakeTest(2, True),
        FakeTest(3, False),
    ], 2, 1)

  def test_large_batch_more_heavy(self):
    self._test([
        FakeTest(0, True),
        FakeTest(1, True),
        FakeTest(2, True),
        FakeTest(3, False),
        FakeTest(4, True),
        FakeTest(5, True),
        FakeTest(6, False),
    ], 4, 2)

  def test_small_batch_more_heavy(self):
    self._test([
        FakeTest(0, True),
        FakeTest(1, True),
        FakeTest(2, True),
        FakeTest(3, False),
        FakeTest(4, True),
        FakeTest(5, True),
        FakeTest(6, False),
    ], 2, 2)


if __name__ == '__main__':
  unittest.main()
