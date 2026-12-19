# Copyright Node.js contributors. All rights reserved.
# Use of this source code is governed by an MIT-style license that can be
# found in the LICENSE file.

import contextlib
import io
import os
import sys
import threading
import unittest
from unittest import mock

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'test'))
import test as runner
import testpy


class TestPyVariantsTest(unittest.TestCase):
  def setUp(self):
    self.stack = contextlib.ExitStack()
    self.addCleanup(self.stack.close)
    self.root = os.path.join(ROOT, 'test', 'parallel')
    self.sources = {}
    self.stack.enter_context(mock.patch.object(
      testpy, 'open',
      side_effect=lambda path, *args, **kwargs: io.StringIO(self.sources[path]),
    ))
    self.context = runner.Context(
      ROOT, False, sys.executable, [], False, 5, lambda args: args,
      False, False, 1, False)
    self.config = testpy.ParallelTestConfiguration(
      self.context, self.root, 'parallel')

  def _make_case(self, name, content, parallel=True):
    file_path = os.path.join(self.root, name)
    self.sources[file_path] = content
    stem = os.path.splitext(name)[0]
    case = testpy.SimpleTestCase(
      ['parallel', stem], file_path, 'x64', 'release',
      self.context, self.config)
    case.parallel = parallel
    case.outcomes = set([runner.PASS])
    case._status_env = {'mode': 'release', 'system': 'linux', 'arch': 'x64'}
    return case

  def _make_status_config(self, status_text):
    sections = []
    defs = {}
    with mock.patch.object(
      runner.utils, 'ReadLinesFrom', return_value=status_text.splitlines(),
    ):
      runner.ReadConfigurationInto('parallel.status', sections, defs)
    return runner.Configuration(sections, defs)

  def test_parse_variants_and_run_configuration(self):
    case = self._make_case(
      'test-variants.mjs',
      '// Flags: --no-warnings\n'
      '// Env: BASE_ENV=keep\n'
      '// Variant: MODE=a EXTRA=1\n'
      '// Variant: MODE=b EXTRA=2\n'
      '// This comment mentions // Variant: MODE=ignored inline\n',
    )
    variants = case.GetVariants()
    self.assertEqual(variants, [
      ('MODE=a EXTRA=1', {
        'NODE_TEST_VARIANT_MODE': 'a',
        'NODE_TEST_VARIANT_EXTRA': '1',
      }),
      ('MODE=b EXTRA=2', {
        'NODE_TEST_VARIANT_MODE': 'b',
        'NODE_TEST_VARIANT_EXTRA': '2',
      }),
    ])

    subcases = case.ExpandVariants()
    self.assertEqual(len(subcases), 2)
    self.assertEqual(subcases[0].weight, 0.5)
    self.assertEqual(subcases[1].weight, 0.5)
    self.assertEqual(subcases[0].path, ['parallel', 'test-variants', 'MODE=a,EXTRA=1'])
    self.assertEqual(subcases[1].path, ['parallel', 'test-variants', 'MODE=b,EXTRA=2'])
    self.assertEqual(subcases[0].GetName(), 'test-variants')
    self.assertEqual(subcases[0].GetLabel(), 'release test-variants [MODE=a EXTRA=1]')
    self.assertEqual(subcases[1].GetLabel(), 'release test-variants [MODE=b EXTRA=2]')

    cfg0 = subcases[0].GetRunConfiguration()
    cfg1 = subcases[1].GetRunConfiguration()
    self.assertIn('--no-warnings', cfg0['command'])
    self.assertEqual(cfg0['envs'], {
      'BASE_ENV': 'keep',
      'NODE_TEST_VARIANT_MODE': 'a',
      'NODE_TEST_VARIANT_EXTRA': '1',
    })
    self.assertEqual(cfg1['envs'], {
      'BASE_ENV': 'keep',
      'NODE_TEST_VARIANT_MODE': 'b',
      'NODE_TEST_VARIANT_EXTRA': '2',
    })

  def test_non_variant_test_is_unchanged(self):
    case = self._make_case('test-plain.mjs', '// Flags: --no-warnings\n')
    self.assertEqual(case.GetVariants(), [])
    subcases = case.ExpandVariants()
    self.assertEqual(subcases, [case])
    self.assertIsNone(case.variant)
    self.assertEqual(case.weight, 1)
    self.assertEqual(case.path, ['parallel', 'test-plain'])
    self.assertEqual(case.GetName(), 'test-plain')
    self.assertEqual(case.GetLabel(), 'release test-plain')

  def test_format_count(self):
    self.assertEqual(runner._FormatCount(0), '   0')
    self.assertEqual(runner._FormatCount(1.0), '   1')
    self.assertEqual(runner._FormatCount(1.0 / 3 + 1.0 / 3 + 1.0 / 3), '   1')
    self.assertEqual(runner._FormatCount(0.75), '0.75')
    self.assertEqual(runner._FormatCount(0.25), '0.25')

  def test_fractional_and_subtest_counters_partial_failure(self):
    case = self._make_case(
      'test-partial.mjs',
      '// Variant: MODE=a\n'
      '// Variant: MODE=b\n'
      '// Variant: MODE=c\n'
      '// Variant: MODE=fail\n',
    )
    plain = self._make_case('test-plain.mjs', '')
    empty_status = runner.Configuration([], {})

    def fake_execute(command, context, timeout=None, env=None, **kwargs):
      if env and env.get('NODE_TEST_VARIANT_MODE') == 'fail':
        return runner.CommandOutput(1, False, '', 'failed')
      return runner.CommandOutput(0, False, '', '')

    with mock.patch.object(runner, 'Execute', side_effect=fake_execute):
      progress = runner.MonochromeProgressIndicator(
        [case, plain], runner.KEEP_RETRYING, False)
      progress.status_config = empty_status
      progress.skip_tests = []
      buf = io.StringIO()
      with contextlib.redirect_stdout(buf):
        result = progress.Run(2)

    self.assertFalse(result['allPassed'])
    self.assertEqual(result['subtestsTotal'], 5)
    self.assertEqual(result['subtestsRun'], 5)
    self.assertEqual(result['subtestsFailed'], 1)
    self.assertAlmostEqual(progress.succeeded, 1.75)
    self.assertEqual(progress.remaining, 0)
    self.assertEqual(len(result['failed']), 1)
    self.assertEqual(result['failed'][0].variant, 'MODE=fail')
    self.assertIn('Variant: MODE=fail', buf.getvalue())
    self.assertIn('+1.75|-0.25', buf.getvalue())

  def test_all_passing_variants_sum_to_integer(self):
    case = self._make_case(
      'test-three.mjs',
      '// Variant: MODE=a\n'
      '// Variant: MODE=b\n'
      '// Variant: MODE=c\n',
    )
    empty_status = runner.Configuration([], {})

    def fake_execute(command, context, timeout=None, env=None, **kwargs):
      return runner.CommandOutput(0, False, '', '')

    with mock.patch.object(runner, 'Execute', side_effect=fake_execute):
      progress = runner.MonochromeProgressIndicator(
        [case], runner.KEEP_RETRYING, False)
      progress.status_config = empty_status
      progress.skip_tests = []
      buf = io.StringIO()
      with contextlib.redirect_stdout(buf):
        result = progress.Run(1)

    self.assertTrue(result['allPassed'])
    self.assertEqual(result['subtestsTotal'], 3)
    self.assertEqual(result['subtestsRun'], 3)
    self.assertEqual(result['subtestsFailed'], 0)
    self.assertAlmostEqual(progress.succeeded, 1.0)
    self.assertEqual(progress.remaining, 0)
    self.assertIn('+   1|-   0', buf.getvalue())

  def test_parallel_workers_run_single_file_variants_concurrently(self):
    case = self._make_case(
      'test-concurrent.mjs',
      '// Variant: MODE=1\n'
      '// Variant: MODE=2\n'
      '// Variant: MODE=3\n'
      '// Variant: MODE=4\n',
    )
    empty_status = runner.Configuration([], {})
    barrier = threading.Barrier(2, timeout=5)
    seen_threads = set()
    calls = 0
    seen_lock = threading.Lock()

    def fake_execute(command, context, timeout=None, env=None, **kwargs):
      nonlocal calls
      with seen_lock:
        seen_threads.add(env['TEST_THREAD_ID'])
        calls += 1
        need_wait = calls <= 2
      if need_wait:
        try:
          barrier.wait()
        except threading.BrokenBarrierError:
          pass
      return runner.CommandOutput(0, False, '', '')

    with mock.patch.object(runner, 'Execute', side_effect=fake_execute):
      progress = runner.DotsProgressIndicator(
        [case], runner.KEEP_RETRYING, False)
      progress.status_config = empty_status
      progress.skip_tests = []
      with contextlib.redirect_stdout(io.StringIO()):
        result = progress.Run(4)

    self.assertTrue(result['allPassed'])
    self.assertEqual(result['subtestsRun'], 4)
    self.assertGreaterEqual(len(seen_threads), 2)

  def test_status_file_skip_and_flaky_per_variant(self):
    status_config = self._make_status_config(
      'prefix parallel\n'
      '[true]\n'
      'test-status/MODE=skipme: SKIP\n'
      'test-status/MODE=flaky,EXTRA=1: PASS, FLAKY\n'
    )
    source = (
      '// Variant: MODE=pass\n'
      '// Variant: MODE=skipme\n'
      '// Variant: MODE=flaky EXTRA=1\n'
    )

    executed_modes = []

    def fake_execute(command, context, timeout=None, env=None, **kwargs):
      mode = env['NODE_TEST_VARIANT_MODE']
      executed_modes.append(mode)
      if mode == 'pass':
        return runner.CommandOutput(0, False, '', '')
      return runner.CommandOutput(1, False, '', 'failed')

    # Under DONTCARE, skipme is skipped and flaky failure does not fail the run.
    case1 = self._make_case('test-status.mjs', source)
    with mock.patch.object(runner, 'Execute', side_effect=fake_execute):
      progress = runner.VerboseProgressIndicator(
        [case1], runner.DONTCARE, False)
      progress.status_config = status_config
      progress.skip_tests = []
      with contextlib.redirect_stdout(io.StringIO()):
        result1 = progress.Run(2)

    self.assertTrue(result1['allPassed'])
    self.assertEqual(result1['subtestsTotal'], 2)
    self.assertEqual(result1['subtestsRun'], 2)
    self.assertEqual(result1['subtestsFailed'], 0)
    self.assertEqual(sorted(executed_modes), ['flaky', 'pass'])

    # Under SKIP, both skipme and flaky are skipped; remaining pass gets weight 1.
    executed_modes.clear()
    case2 = self._make_case('test-status.mjs', source)
    with mock.patch.object(runner, 'Execute', side_effect=fake_execute):
      progress = runner.VerboseProgressIndicator(
        [case2], runner.SKIP, False)
      progress.status_config = status_config
      progress.skip_tests = []
      with contextlib.redirect_stdout(io.StringIO()):
        result2 = progress.Run(2)

    self.assertTrue(result2['allPassed'])
    self.assertEqual(result2['subtestsTotal'], 1)
    self.assertEqual(result2['subtestsRun'], 1)
    self.assertEqual(result2['subtestsFailed'], 0)
    self.assertAlmostEqual(progress.succeeded, 1.0)
    self.assertEqual(progress.remaining, 0)
    self.assertEqual(executed_modes, ['pass'])

  def test_status_file_all_variants_skipped(self):
    status_config = self._make_status_config(
      'prefix parallel\n'
      '[true]\n'
      'test-allskip/MODE=a: SKIP\n'
      'test-allskip/MODE=b: SKIP\n'
    )
    case = self._make_case(
      'test-allskip.mjs',
      '// Variant: MODE=a\n'
      '// Variant: MODE=b\n',
    )
    with mock.patch.object(runner, 'Execute') as mock_exec:
      progress = runner.VerboseProgressIndicator(
        [case], runner.KEEP_RETRYING, False)
      progress.status_config = status_config
      progress.skip_tests = []
      with contextlib.redirect_stdout(io.StringIO()):
        result = progress.Run(2)

    mock_exec.assert_not_called()
    self.assertTrue(result['allPassed'])
    self.assertEqual(result['subtestsTotal'], 0)
    self.assertEqual(result['subtestsRun'], 0)
    self.assertEqual(progress.remaining, 0)


if __name__ == '__main__':
  unittest.main()
