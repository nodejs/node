#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""
Test integrating the rerun processor into a simple test pipeline.
"""

import os
import sys
import unittest

# Needed because the test runner contains relative imports.
TOOLS_PATH = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.append(TOOLS_PATH)

from testrunner.testproc.loader import LoadProc
from testrunner.testproc.rerun import RerunProc
from testrunner.testproc.result import Result
from testrunner.utils.test_utils import (
    FakeExecutionProc,
    FakeResultObserver,
    FakeTest,
)


class TestRerunProc(unittest.TestCase):

  def _create_pipeline(self, names, batch_size=1, rerun_max=2):
    # Set up a simple processing pipeline:
    # Loader -> observe results -> rerun -> execution.
    self.loader = LoadProc(
        iter([FakeTest(name) for name in names]), initial_batch_size=batch_size)
    self.observer = FakeResultObserver()
    self.rerun = RerunProc(rerun_max)
    self.execution = FakeExecutionProc()
    self.loader.connect_to(self.observer)
    self.observer.connect_to(self.rerun)
    self.rerun.connect_to(self.execution)
    self.loader.load_initial_tests()

  def _complete(self, failed):
    """Simulates the execution of the test that was queued first."""
    self.execution.complete(Result(failed, None))

  def _results(self):
    """Returns the results sent back through the pipeline as tuples
    (test name, list with one boolean per attempt telling if it failed).
    """
    return [(test.name, [r.has_unexpected_output
                         for r in result.as_list])
            for test, result in self.observer.results]

  def _flush(self, expected_warnings):
    """Flushes the rerun processor and checks the logged warnings."""
    if not expected_warnings:
      with self.assertNoLogs(level='WARNING'):
        self.rerun.flush()
      return
    with self.assertLogs(level='WARNING') as logs:
      self.rerun.flush()
    self.assertEqual(expected_warnings, [r.getMessage() for r in logs.records])

  def test_pass(self):
    self._create_pipeline(['a'])
    self._complete(failed=False)
    self.assertEqual([('a', [False])], self._results())
    self.assertFalse(self.execution.tests)

  def test_fail(self):
    self._create_pipeline(['a'])
    for _ in range(3):
      self.assertFalse(self._results())
      self._complete(failed=True)
    self.assertEqual([('a', [True, True, True])], self._results())
    self.assertFalse(self.execution.tests)

  def test_flake(self):
    self._create_pipeline(['a'])
    self._complete(failed=True)
    self._complete(failed=False)
    self.assertEqual([('a', [True, False])], self._results())
    self.assertFalse(self.execution.tests)

  def test_flush_without_pending_reruns(self):
    self._create_pipeline(['a', 'b'], batch_size=2)
    self._complete(failed=True)
    self._complete(failed=False)
    self._complete(failed=False)
    expected = [('b', [False]), ('a', [True, False])]
    self.assertEqual(expected, self._results())
    self._flush(expected_warnings=[])
    self.assertEqual(expected, self._results())

  def test_flush_after_one_attempt(self):
    self._create_pipeline(['a'])
    self._complete(failed=True)
    self.rerun.stop()
    self.assertFalse(self._results())
    self._flush(expected_warnings=[
        'Rerun of a did not finish. Reporting 1 earlier attempt(s).'
    ])
    self.assertEqual([('a', [True])], self._results())

    # Nothing is reported twice.
    self._flush(expected_warnings=[])
    self.assertEqual([('a', [True])], self._results())

  def test_flush_after_two_attempts(self):
    self._create_pipeline(['a'])
    self._complete(failed=True)
    self._complete(failed=True)
    self.rerun.stop()
    self.assertFalse(self._results())
    self._flush(expected_warnings=[
        'Rerun of a did not finish. Reporting 2 earlier attempt(s).'
    ])
    self.assertEqual([('a', [True, True])], self._results())

  def test_flush_skips_tests_without_results(self):
    self._create_pipeline(['a', 'b'], batch_size=2)
    # Only the first attempt of test a completes. The first attempt of test b
    # is still ongoing when the pipeline stops.
    self._complete(failed=True)
    self.rerun.stop()
    self._flush(expected_warnings=[
        'Rerun of a did not finish. Reporting 1 earlier attempt(s).'
    ])
    self.assertEqual([('a', [True])], self._results())


if __name__ == '__main__':
  unittest.main()
