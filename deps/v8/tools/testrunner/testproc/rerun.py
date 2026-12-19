# Copyright 2018 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import collections
import logging

from . import base
from .result import RerunResult


class RerunProc(base.TestProcProducer):
  @staticmethod
  def create(options):
    if not options.rerun_failures_count:
      return None
    return RerunProc(options.rerun_failures_count,
                     options.rerun_failures_max)

  def __init__(self, rerun_max, rerun_max_total=None):
    super(RerunProc, self).__init__('Rerun')
    self._requirement = base.DROP_OUTPUT

    # TODO(https://crbug.com/592153003): Merge these three dicts keyed by
    # procid into one.
    self._rerun = {}
    self._results = collections.defaultdict(list)
    # Tests with failing attempts, for which a rerun is still ongoing.
    self._tests = {}
    self._rerun_max = rerun_max
    self._rerun_total_left = rerun_max_total

  def flush(self):
    """Reports the attempts of all tests whose rerun didn't finish.

    To be called after the execution has ended. If the run stopped early, e.g.
    on a SIGTERM due to an outer timeout, the results of ongoing reruns never
    arrive. The failing attempts that led to those reruns would otherwise be
    dropped and the tests wouldn't be reported at all.

    The reported attempts can't tell if a test is flaky. A test that would
    have passed in a rerun is reported like a test failing all attempts.
    """
    # TODO(https://crbug.com/592153003): Mark results with interrupted reruns.
    for procid, test in list(self._tests.items()):
      results = self._results[procid]
      logging.warning(
          'Rerun of %s did not finish. Reporting %d earlier attempt(s).',
          test.procid, len(results))
      self._finalize_test(test)
      self._send_result(test, RerunResult.create(results))

  def _next_test(self, test):
    return self._send_next_subtest(test)

  def _result_for(self, test, subtest, result):
    # First result
    if subtest.procid[-2:] == '-1':
      # Passed, no reruns
      if not result.has_unexpected_output:
        self._send_result(test, result)
        return

      self._rerun[test.procid] = 0
      self._tests[test.procid] = test

    results = self._results[test.procid]
    results.append(result)

    if not self.is_stopped and self._needs_rerun(test, result):
      self._rerun[test.procid] += 1
      if self._rerun_total_left is not None:
        self._rerun_total_left -= 1
      self._send_next_subtest(test, self._rerun[test.procid])
    else:
      result = RerunResult.create(results)
      self._finalize_test(test)
      self._send_result(test, result)

  def _needs_rerun(self, test, result):
    # TODO(majeski): Limit reruns count for slow tests.
    return ((self._rerun_total_left is None or self._rerun_total_left > 0) and
            self._rerun[test.procid] < self._rerun_max and
            result.has_unexpected_output)

  def _send_next_subtest(self, test, run=0):
    subtest = test.create_subtest(self, str(run + 1), keep_output=(run != 0))
    return self._send_test(subtest)

  def _finalize_test(self, test):
    del self._rerun[test.procid]
    del self._results[test.procid]
    del self._tests[test.procid]
