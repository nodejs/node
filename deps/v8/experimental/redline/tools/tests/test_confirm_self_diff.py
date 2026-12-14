#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Tests for confirm_self_diff.py."""

import io
import json
import os
import stat
import sys
import tempfile
import unittest

TESTS_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(TESTS_DIR, '..'))
import confirm_self_diff  # pylint: disable=wrong-import-position

# A d8 for the tests. The line `// fake: MODE` of the script selects what it
# prints:
#   stable      the report in each optimized run, `unopt` outcome with --jitless
#   impure      the report in each run, also with --jitless
#   impure_bail the report in optimized runs, `impure` outcome with --jitless
#   no_bail     the report in optimized runs, no outcome line with --jitless
#   clone_bail  the report in optimized runs, `clone` outcome with --jitless
#   flaky       the report in each second optimized run only
#   other       a report for another function
#   silent      no report
#   escape      as `stable`, but nothing with --no-maglev-escape-analysis
#   crash_jitless  crashes with exit code 139 under --jitless, stable otherwise
#   crash_bisect   crashes under --no-maglev-escape-analysis, stable otherwise
# It warns about the flag --no-turbo-escape, as d8 does for a flag that it
# does not know. It appends its flags to FILE.log.
FAKE_D8 = r'''#!/usr/bin/env python3
import json
import os
import sys

flags, path = sys.argv[1:-1], sys.argv[-1]
with open(path) as f:
  first = f.readline()
  mode = f.readline().strip().split(' ')[-1]
report = json.loads(first[len('// redline selfdiff: '):])
report.pop('d8_args')
with open(path + '.log', 'a') as log:
  log.write(' '.join(flags) + '\n')
  runs = log.tell()
if '--no-turbo-escape' in flags:
  sys.stderr.write('Warning: unknown flag --no-turbo-escape.\n')
jitless = '--jitless' in flags
line = '__SELFDIFF__ ' + json.dumps(report)
print('other output')
if mode == 'stable':
  print('__SELFDIFF_BAIL__ unopt' if jitless else line)
elif mode == 'impure':
  if jitless:
    report['tier'] = 'unopt'
  print('__SELFDIFF__ ' + json.dumps(report))
elif mode == 'impure_bail':
  print('__SELFDIFF_BAIL__ impure' if jitless else line)
elif mode == 'no_bail':
  if not jitless:
    print(line)
elif mode == 'clone_bail':
  print('__SELFDIFF_BAIL__ clone' if jitless else line)
elif mode == 'flaky':
  if jitless:
    print('__SELFDIFF_BAIL__ unopt')
  else:
    counter = path + '.count'
    count = int(open(counter).read()) if os.path.exists(counter) else 0
    open(counter, 'w').write(str(count + 1))
    if count % 2 == 0:
      print(line)
elif mode == 'other':
  if jitless:
    print('__SELFDIFF_BAIL__ unopt')
  else:
    report['fn'] = 'another'
    print('__SELFDIFF__ ' + json.dumps(report))
elif mode == 'silent':
  if jitless:
    print('__SELFDIFF_BAIL__ unopt')
elif mode == 'escape':
  if jitless:
    print('__SELFDIFF_BAIL__ unopt')
  elif '--no-maglev-escape-analysis' not in flags:
    print(line)
elif mode == 'crash_jitless':
  if jitless:
    sys.stderr.write('Fatal error in test\n')
    sys.exit(139)
  print(line)
elif mode == 'crash_bisect':
  if jitless:
    print('__SELFDIFF_BAIL__ unopt')
  elif '--no-maglev-escape-analysis' in flags:
    sys.stderr.write('AddressSanitizer: heap-buffer-overflow\n')
    sys.exit(1)
  else:
    print(line)
'''

D8_ARGS = ('--expose-gc --allow-natives-syntax --fuzzing --maglev '
           '--no-turbofan --jit-fuzzing')


def make_report(fn='f', tier='maglev', kind='ret', ref='1', opt='2'):
  return {'fn': fn, 'tier': tier, 'kind': kind, 'ref': ref, 'opt': opt}


class ConfirmSelfDiffTest(unittest.TestCase):

  def setUp(self):
    self.tmp = tempfile.TemporaryDirectory()
    self.out = os.path.join(self.tmp.name, 'out')
    os.makedirs(os.path.join(self.out, 'selfdiff'))
    self.d8 = os.path.join(self.tmp.name, 'd8')
    with open(self.d8, 'w') as f:
      f.write(FAKE_D8)
    os.chmod(self.d8, os.stat(self.d8).st_mode | stat.S_IXUSR)

  def tearDown(self):
    self.tmp.cleanup()

  def write_diff(self, name, mode, report=None, d8_args=D8_ARGS):
    header = dict(report or make_report())
    header['d8_args'] = d8_args
    path = os.path.join(self.out, 'selfdiff', name)
    with open(path, 'w') as f:
      f.write(confirm_self_diff.HEADER_PREFIX + json.dumps(header) + '\n')
      f.write('// fake: %s\n' % mode)
    return path

  def confirm(self, path, bisect_flags=()):
    return confirm_self_diff.confirm_file(
        self.d8, path, det=3, timeout_sec=30, bisect_flags=bisect_flags)

  def run_main(self, *extra):
    output = io.StringIO()
    code = confirm_self_diff.main(
        ['--out=' + self.out, '--d8=' + self.d8] + list(extra), out=output)
    return code, output.getvalue()

  def read_confirmed(self):
    path = os.path.join(self.out, 'selfdiff', 'confirmed.jsonl')
    with open(path) as f:
      return [json.loads(line) for line in f]

  def test_strip_tier_flags(self):
    flags = [
        '--expose-gc', '--maglev', '--no-turbofan', '--jit-fuzzing',
        '--turbolev-future', '--noturbo_inlining', '--always-osr-from-maglev',
        '--optimize-on-next-call-optimizes-to-maglev', '--no-sparkplug',
        '--stress-concurrent-inlining', '--interrupt-budget=100',
        '--invocation_count_for_maglev=10', '--verify-turboshaft', '--jitless',
        '--assert-types', '--deopt-every-n-times=100',
        '--max-inlined-bytecode-size=0',
        '--max-inlined-bytecode-size-cumulative=100',
        '--max-inlined-bytecode-size-small=0',
        '--max-maglev-eager-inlined-bytecode-size=0',
        '--max-maglev-inlined-bytecode-size-small=0',
        '--max-old-space-size=128', '--random-seed=7',
        '--no-lazy-feedback-allocation', '--future'
    ]
    self.assertEqual(
        confirm_self_diff.strip_tier_flags(flags), [
            '--expose-gc', '--max-old-space-size=128', '--random-seed=7',
            '--no-lazy-feedback-allocation', '--future'
        ])

  def test_jitless_flags_add_required_flags_once(self):
    self.assertEqual(
        confirm_self_diff.jitless_flags(['--fuzzing', '--maglev']),
        ['--fuzzing', '--jitless', '--allow-natives-syntax'])
    self.assertEqual(
        confirm_self_diff.with_required_flags(['--maglev']),
        ['--maglev', '--allow-natives-syntax', '--fuzzing'])

  def test_parse_diff_file(self):
    path = self.write_diff('diff_1.js', 'stable')
    report = confirm_self_diff.parse_diff_file(path)
    self.assertEqual(report['fn'], 'f')
    self.assertEqual(report['d8_args'], D8_ARGS.split())
    plain = os.path.join(self.out, 'selfdiff', 'plain.js')
    with open(plain, 'w') as f:
      f.write('let x = 1;\n')
    self.assertIsNone(confirm_self_diff.parse_diff_file(plain))
    self.assertIsNone(confirm_self_diff.parse_diff_file(plain + '.missing'))

  def test_parse_reports_ignores_other_lines_and_finds_inline_sentinel(self):
    stdout = ('x\n__SELFDIFF__ not json\n__SELFDIFF__ [1]\n' +
              '__SELFDIFF__ {"fn":"f","tier":"maglev","kind":"ret",' +
              '"ref":"1","opt":"2"}\n' +
              'prefix __SELFDIFF__ {"fn":"g","tier":"turbofan","kind":"arg",' +
              '"ref":"a","opt":"b"}\n')
    self.assertEqual(
        confirm_self_diff.parse_reports(stdout),
        [('f', 'maglev', 'ret', '1', '2'), ('g', 'turbofan', 'arg', 'a', 'b')])
    self.assertEqual(
        confirm_self_diff.parse_outcomes(
            'x\n__SELFDIFF_BAIL__ unopt\nprefix __SELFDIFF_BAIL__ impure\n'),
        ['unopt', 'impure'])

  def test_confirmed_diff(self):
    path = self.write_diff('diff_1.js', 'stable')
    result = self.confirm(path)
    self.assertEqual(result['class'], confirm_self_diff.CONFIRMED_DIFF)
    self.assertEqual(result['jitless_reports'], 0)
    self.assertEqual(result['opt_runs_with_report'], 3)
    with open(path + '.log') as f:
      runs = f.read().splitlines()
    # 3 runs without optimized code, then 3 optimized runs.
    self.assertEqual(len(runs), 6)
    for line in runs[:3]:
      self.assertIn('--jitless', line)
      self.assertNotIn('--maglev', line)
      self.assertNotIn('--jit-fuzzing', line)
      self.assertIn('--expose-gc', line)
    for line in runs[3:]:
      self.assertEqual(line, D8_ARGS)

  def test_impure_function(self):
    result = self.confirm(self.write_diff('diff_1.js', 'impure'))
    self.assertEqual(result['class'], confirm_self_diff.FP_IMPURE_JITLESS)
    self.assertEqual(result['jitless_reports'], 3)

  def test_flaky_report(self):
    result = self.confirm(self.write_diff('diff_1.js', 'flaky'))
    self.assertEqual(result['class'], confirm_self_diff.FP_FLAKY_NONDET)

  def test_report_that_does_not_occur_again(self):
    for mode in ('silent', 'other'):
      result = self.confirm(self.write_diff('diff_%s.js' % mode, mode))
      self.assertEqual(result['class'], confirm_self_diff.FP_FLAKY_NONDET)

  def test_jitless_impure_outcome_and_missing_control(self):
    result = self.confirm(self.write_diff('diff_impure.js', 'impure_bail'))
    self.assertEqual(result['class'], confirm_self_diff.FP_IMPURE_JITLESS)
    self.assertEqual(result['jitless_reports'], 3)
    for mode in ('no_bail', 'clone_bail'):
      result = self.confirm(self.write_diff('diff_%s.js' % mode, mode))
      self.assertEqual(result['class'], confirm_self_diff.FP_FLAKY_NONDET)
      self.assertEqual(result['jitless_failed'], 3)

  def test_known_diff_rule(self):
    # Keep these cases equal to `CheckKnownSelfDiff` in
    # `commands/selftest_self_diff.cc`.
    cases = [
        (make_report(
            kind='exc',
            ref='return',
            opt='throw RangeError: Maximum call stack size exceeded'), True),
        (make_report(
            kind='exc',
            ref='throw RangeError: Maximum call stack size exceeded',
            opt='return'), True),
        (make_report(
            kind='exc',
            ref='return',
            opt='throw RangeError: Array buffer allocation failed'), True),
        (make_report(
            kind='exc',
            ref='return',
            opt='throw RangeError: WebAssembly.Memory(): '
            'could not allocate memory'), True),
        (make_report(
            kind='exc',
            ref='return',
            opt='throw RangeError: WebAssembly.Memory.grow(): '
            'Unable to grow instance memory'), True),
        (make_report(kind='exc', ref='return', opt='throw RangeError'), False),
        (make_report(
            kind='exc',
            ref='return',
            opt='throw RangeError: toFixed() digits argument must be '
            'between 0 and 100'), False),
        (make_report(
            kind='exc',
            ref='return',
            opt='throw RangeError: Invalid array length'), False),
        (make_report(
            kind='exc',
            ref='return',
            opt='throw TypeError: Maximum call stack size exceeded'), False),
        (make_report(
            kind='ret',
            ref='"throw RangeError: Maximum call stack size exceeded"',
            opt='1'), False),
        (make_report(
            kind='arg',
            ref='throw RangeError: Maximum call stack size exceeded',
            opt='1'), False),
    ]
    for index, (report, known) in enumerate(cases):
      self.assertEqual(confirm_self_diff.is_known_diff(report), known)
      result = self.confirm(
          self.write_diff('diff_k%d.js' % index, 'stable', report))
      expected = (
          confirm_self_diff.FP_KNOWN_DIFF
          if known else confirm_self_diff.CONFIRMED_DIFF)
      self.assertEqual(result['class'], expected)

  def test_process_that_does_not_start(self):
    path = self.write_diff('diff_1.js', 'stable')
    result = confirm_self_diff.confirm_file(
        os.path.join(self.tmp.name, 'no-d8'), path, det=2, timeout_sec=30)
    self.assertEqual(result['class'], confirm_self_diff.FP_FLAKY_NONDET)
    self.assertEqual(result['jitless_failed'], 2)

  def test_bisect(self):
    path = self.write_diff('diff_1.js', 'escape')
    flags = ('--no-maglev-inlining', '--no-maglev-escape-analysis',
             '--no-turbo-escape')
    result = self.confirm(path, bisect_flags=flags)
    self.assertEqual(result['class'], confirm_self_diff.CONFIRMED_DIFF)
    # d8 does not know --no-turbo-escape here, thus it is not a result.
    self.assertEqual(result['bisect'], ['--no-maglev-escape-analysis'])

  def test_report_key_ignores_the_digits_of_the_name(self):
    key = confirm_self_diff.report_key
    self.assertEqual(key(make_report(fn='v12')), key(make_report(fn='v7')))
    self.assertNotEqual(key(make_report(fn='v12')), key(make_report(fn='w12')))
    self.assertNotEqual(key(make_report()), key(make_report(opt='3')))
    self.assertNotEqual(key(make_report()), key(make_report(tier='turbofan')))

  def test_main_writes_one_line_for_each_report(self):
    self.write_diff('diff_1.js', 'stable', make_report(fn='v1'))
    self.write_diff('diff_2.js', 'stable', make_report(fn='v2'))
    self.write_diff('diff_3.js', 'impure', make_report(fn='g'))
    self.write_diff('diff_4.js', 'flaky', make_report(fn='h'))
    self.write_diff('other.js', 'stable')
    code, output = self.run_main()
    self.assertEqual(code, 0)
    self.assertIn('CONFIRMED_DIFF diff_1.js fn=v1 tier=maglev kind=ret', output)
    self.assertIn(
        'CONFIRMED_DIFF diff_2.js fn=v2 tier=maglev kind=ret '
        '(known report)', output)
    self.assertIn(
        'confirm_self_diff: 4 files, 3 reports: CONFIRMED_DIFF 1, '
        'FP_IMPURE_JITLESS 1, FP_FLAKY_NONDET 1, FP_KNOWN_DIFF 0', output)
    records = self.read_confirmed()
    self.assertEqual(len(records), 3)
    by_class = {record['class']: record for record in records}
    self.assertEqual(by_class[confirm_self_diff.CONFIRMED_DIFF]['files'],
                     ['diff_1.js', 'diff_2.js'])
    self.assertEqual(by_class[confirm_self_diff.FP_IMPURE_JITLESS]['fn'], 'g')

    # A second run does not run the known files again.
    log = os.path.join(self.out, 'selfdiff', 'diff_1.js.log')
    size = os.path.getsize(log)
    self.write_diff('diff_5.js', 'stable', make_report(fn='k', opt='9'))
    code, output = self.run_main()
    self.assertEqual(code, 0)
    self.assertEqual(os.path.getsize(log), size)
    self.assertIn('CONFIRMED_DIFF diff_5.js', output)
    self.assertNotIn('diff_1.js', output)
    self.assertIn('5 files, 4 reports: CONFIRMED_DIFF 2', output)
    self.assertEqual(len(self.read_confirmed()), 4)

  def test_main_skips_a_file_without_a_report(self):
    path = os.path.join(self.out, 'selfdiff', 'diff_1.js')
    with open(path, 'w') as f:
      f.write('let x = 1;\n')
    code, output = self.run_main()
    self.assertEqual(code, 0)
    self.assertIn('SKIP', output)
    self.assertIn('1 files, 0 reports', output)

  def test_events_give_the_files_and_the_end_of_redline_selfdiff(self):
    path = self.write_diff('diff_1.js', 'stable')
    events = os.path.join(self.out, 'events.jsonl')
    with open(events, 'w') as f:
      f.write('{"event":"start"}\nnot json "selfdiff"\n')
      f.write(
          json.dumps({
              'event': 'selfdiff',
              'file': 'selfdiff/diff_1.js'
          }) + '\n')
      f.write(
          json.dumps({
              'event': 'selfdiff',
              'file': 'selfdiff/gone.js'
          }) + '\n')
    paths, ended = confirm_self_diff.list_diff_files(self.out)
    self.assertEqual(paths, [path])
    self.assertFalse(ended)
    with open(events, 'a') as f:
      f.write(json.dumps({'event': 'end', 'reason': 'stop'}) + '\n')
    self.assertTrue(confirm_self_diff.list_diff_files(self.out)[1])
    # With --watch, the script stops after `redline selfdiff` ends.
    code, output = self.run_main('--watch', '--poll-sec=0.01')
    self.assertEqual(code, 0)
    self.assertIn('1 files, 1 reports: CONFIRMED_DIFF 1', output)

  def test_main_reports_a_missing_d8_or_directory(self):
    self.assertEqual(
        confirm_self_diff.main(['--out=' + self.out, '--d8=/no/such/d8']), 2)
    self.assertEqual(
        confirm_self_diff.main(
            ['--out=' + self.out + '/missing', '--d8=' + self.d8]), 2)

  def test_crashed_jitless_does_not_confirm(self):
    path = self.write_diff('diff_1.js', 'crash_jitless')
    result = self.confirm(path)
    self.assertEqual(result['class'], confirm_self_diff.FP_FLAKY_NONDET)
    self.assertEqual(result['jitless_failed'], 3)

  def test_crashed_bisect_flag_does_not_count(self):
    path = self.write_diff('diff_1.js', 'crash_bisect')
    result = self.confirm(path, bisect_flags=('--no-maglev-escape-analysis',))
    self.assertEqual(result['class'], confirm_self_diff.CONFIRMED_DIFF)
    self.assertEqual(result['bisect'], [])

  def test_confirmed_keeps_distinct_classes_for_same_key(self):
    report = make_report(fn='f', opt='2')
    self.write_diff('diff_1.js', 'impure', report)
    self.write_diff('diff_2.js', 'stable', report)
    code, output = self.run_main()
    self.assertEqual(code, 0)
    self.assertIn('CONFIRMED_DIFF 1, FP_IMPURE_JITLESS 1', output)
    records = self.read_confirmed()
    self.assertEqual(len(records), 2)
    classes = {record['class'] for record in records}
    self.assertEqual(
        classes,
        {confirm_self_diff.CONFIRMED_DIFF, confirm_self_diff.FP_IMPURE_JITLESS})
    # A reload keeps both classes under their separate keys.
    reloaded = confirm_self_diff.Confirmed(
        os.path.join(self.out, 'selfdiff', 'confirmed.jsonl'))
    self.assertEqual(len(reloaded.by_key), 2)

  def test_parse_reports_keeps_unicode_line_separators(self):
    report = make_report(ref='a\u2028b', opt='c\u2029d')
    stdout = '__SELFDIFF__ ' + json.dumps(report, ensure_ascii=False) + '\r\n'
    parsed = confirm_self_diff.parse_reports(stdout)
    self.assertEqual(parsed, [('f', 'maglev', 'ret', 'a\u2028b', 'c\u2029d')])


if __name__ == '__main__':
  unittest.main()
