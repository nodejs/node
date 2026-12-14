#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import os
import sys
import unittest

# Needed because the test runner contains relative imports.
TOOLS_PATH = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.append(TOOLS_PATH)

from testrunner.testproc import base


class FakeSink(base.TestProc):
  """Last processor of a pipeline, accepting and recording all tests."""

  def __init__(self):
    super(FakeSink, self).__init__()
    self.tests = []

  def next_test(self, test):
    self.tests.append(test)
    return True


class TestProcTest(unittest.TestCase):

  def setUp(self):
    self.first = base.TestProc()
    self.observer = base.TestProcObserver()
    self.sink = FakeSink()
    self.first.connect_to(self.observer)
    self.observer.connect_to(self.sink)

  def test_send_test(self):
    self.assertTrue(self.first._send_test('a'))
    self.assertEqual(['a'], self.sink.tests)

  def test_send_no_test_after_stop(self):
    # Stopping any processor stops the whole pipeline.
    self.sink.stop()
    self.assertFalse(self.first._send_test('a'))
    self.assertFalse(self.observer.next_test('b'))
    self.assertEqual([], self.sink.tests)


if __name__ == '__main__':
  unittest.main()
