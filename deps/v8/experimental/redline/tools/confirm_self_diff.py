#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Confirms the differences that `redline selfdiff` reports.

A harness of `redline selfdiff` compares the unoptimized run of a function
with its optimized run. `redline selfdiff` saves each difference to
`OUT/selfdiff/diff_*.js` and writes a `selfdiff` event. The first line of a
file has the report and the d8 flags of the target. This script runs each
file again in plain d8 processes, outside the command:

  d8 <flags of the target> FILE                          (--det runs)
  d8 <flags without the tier flags> --jitless FILE       (--det runs)

Each file gets one class:

  FP_IMPURE_JITLESS  a `--jitless` run also reports a difference or an
                     `impure` outcome. No optimized code ran, thus the
                     function is not pure.
  FP_FLAKY_NONDET    the optimized runs do not all give the same reports,
                     the saved report does not occur again, a run crashes
                     or times out, or a `--jitless` run does not reach the
                     comparison (`ok`, `throw` or `unopt`).
  FP_KNOWN_DIFF      the difference is an `exc` report with a V8 stack-limit
                     or allocation-limit `RangeError` message in `ref` or
                     `opt`. A `RangeError` without a message is not known.
  CONFIRMED_DIFF     all optimized runs give the report, each `--jitless`
                     run reaches the comparison, and no `--jitless` run
                     gives a report or an `impure` outcome.

Equal reports of different files count as one report. The script writes one
line for each report to `OUT/selfdiff/confirmed.jsonl`. With `--bisect`, it
also runs each confirmed file with flags that turn off one optimization, and
it records the flags that remove the difference.

With `--watch`, the script continues while `redline selfdiff` runs. It does
not use the targets of the command.
"""

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import subprocess
import sys
import time

V8_ROOT = os.path.abspath(
    os.path.join(os.path.dirname(__file__), '..', '..', '..'))
DEFAULT_D8 = os.environ.get('REDLINE_D8',
                            os.path.join(V8_ROOT, 'out', 'fuzzbuild', 'd8'))
HEADER_PREFIX = '// redline selfdiff: '
SENTINEL = '__SELFDIFF__ '
BAIL_SENTINEL = '__SELFDIFF_BAIL__ '
CONTROL_OUTCOMES = ('ok', 'throw', 'unopt')
OPTIMIZED_TIERS = ('maglev', 'turbofan')
REPORT_FIELDS = ('fn', 'tier', 'kind', 'ref', 'opt')

# Exact V8 stack-limit and allocation-limit `RangeError` messages from
# `src/common/message-template.h` and `src/wasm/wasm-js.cc`. Keep this list
# equal to `kKnownRangeErrorMessages` in `mutators/self_diff.cc`.
KNOWN_RANGE_ERROR_MESSAGES = (
    'Maximum call stack size exceeded',
    'Array buffer allocation failed',
    'could not allocate memory',
    'Unable to grow instance memory',
)

CONFIRMED_DIFF = 'CONFIRMED_DIFF'
FP_IMPURE_JITLESS = 'FP_IMPURE_JITLESS'
FP_FLAKY_NONDET = 'FP_FLAKY_NONDET'
FP_KNOWN_DIFF = 'FP_KNOWN_DIFF'
CLASSES = (CONFIRMED_DIFF, FP_IMPURE_JITLESS, FP_FLAKY_NONDET, FP_KNOWN_DIFF)

# The flags of the tiers and of the optimizing compilers, without `--` and
# without `no-`. A `--jitless` run does not get a flag that starts with one of
# these names.
TIER_FLAG_PREFIXES = (
    'always-osr',
    'always-sparkplug',
    'always-turbofan',
    'assert-types',
    'baseline',
    'concurrent-',
    'deopt-every-n-times',
    'interrupt-budget',
    'invocation-count',
    'jit-fuzzing',
    'jitless',
    'maglev',
    'max-inlined-bytecode-size',
    'max-maglev-',
    'optimize-',
    'osr',
    'sparkplug',
    'stress-concurrent-inlining',
    'stress-maglev',
    'turbo',
    'verify-turboshaft',
)

# Flags that turn off one optimization, for --bisect. d8 ignores a flag that
# it does not know, and the script then drops the flag.
BISECT_FLAGS = (
    '--no-maglev-inlining',
    '--no-maglev-escape-analysis',
    '--no-maglev-cse',
    '--no-maglev-truncation',
    '--no-maglev-range-analysis',
    '--no-maglev-loop-peeling',
    '--no-maglev-untagged-phis',
    '--no-turbo-inlining',
    '--no-turbo-escape',
    '--no-turbo-load-elimination',
    '--no-turbo-loop-peeling',
    '--no-turbo-loop-variable',
    '--no-turbo-store-elimination',
    '--no-turboshaft-load-elimination',
    '--no-turboshaft-loop-unrolling',
)


def flag_name(flag):
  """Returns the name of `flag` without `--`, `no-` and a value."""
  name = flag[2:] if flag.startswith('--') else flag
  name = name.split('=', 1)[0].replace('_', '-')
  if name.startswith('no-'):
    name = name[3:]
  elif name.startswith('no') and name[2:].startswith(TIER_FLAG_PREFIXES):
    name = name[2:]
  return name


def strip_tier_flags(flags):
  """Returns `flags` without the flags of the tiers and of the compilers."""
  return [f for f in flags if not flag_name(f).startswith(TIER_FLAG_PREFIXES)]


def with_required_flags(flags):
  """Returns `flags` with the flags that each harness needs."""
  result = list(flags)
  for flag in ('--allow-natives-syntax', '--fuzzing'):
    if flag not in result:
      result.append(flag)
  return result


def jitless_flags(flags):
  """Returns the flags of the run without optimized code."""
  return with_required_flags(strip_tier_flags(flags) + ['--jitless'])


def parse_diff_file(path):
  """Returns the report and the d8 flags of a diff file, or None."""
  try:
    with open(path, encoding='utf-8', errors='replace') as f:
      first = f.readline()
  except OSError:
    return None
  if not first.startswith(HEADER_PREFIX):
    return None
  try:
    header = json.loads(first[len(HEADER_PREFIX):])
  except ValueError:
    return None
  if not isinstance(header, dict):
    return None
  report = {key: str(header.get(key, '')) for key in REPORT_FIELDS}
  report['d8_args'] = str(header.get('d8_args', '')).split()
  return report


def parse_reports(stdout):
  """Returns the reports of the sentinel lines of `stdout`, as tuples."""
  reports = []
  for line in stdout.split('\n'):
    line = line.rstrip('\r')
    pos = line.find(SENTINEL)
    if pos < 0:
      continue
    try:
      fields = json.loads(line[pos + len(SENTINEL):])
    except ValueError:
      continue
    if isinstance(fields, dict):
      reports.append(tuple(str(fields.get(key, '')) for key in REPORT_FIELDS))
  return reports


def parse_outcomes(stdout):
  """Returns the harness outcome names from `BAIL_SENTINEL` lines."""
  outcomes = []
  for line in stdout.split('\n'):
    line = line.rstrip('\r')
    pos = line.find(BAIL_SENTINEL)
    if pos < 0:
      continue
    name = line[pos + len(BAIL_SENTINEL):].strip()
    if name:
      outcomes.append(name)
  return outcomes


def run_d8(d8, flags, path, timeout_sec):
  """Runs one plain d8 process.

  Returns `(reports, outcomes, stderr)`. `reports` and `outcomes` are None if
  the process crashed, did not end in the time limit, or did not start.
  """
  try:
    result = subprocess.run(
        [d8] + list(flags) + [os.path.abspath(path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        stdin=subprocess.DEVNULL,
        timeout=timeout_sec,
        check=False)
  except (subprocess.TimeoutExpired, OSError) as error:
    return None, None, str(error)
  stdout = result.stdout.decode('utf-8', errors='replace')
  stderr = result.stderr.decode('utf-8', errors='replace')
  if (result.returncode < 0 or result.returncode not in (0, 1) or
      'AddressSanitizer' in stderr or 'Fatal error' in stderr):
    return None, None, stderr
  return parse_reports(stdout), parse_outcomes(stdout), stderr


def optimized_reports(reports):
  """Returns the set of the reports of an optimized tier."""
  return frozenset(r for r in reports if r[1] in OPTIMIZED_TIERS)


def _is_known_range_error(text):
  prefix = 'throw RangeError: '
  if not text.startswith(prefix):
    return False
  message = text[len(prefix):]
  return any(known in message for known in KNOWN_RANGE_ERROR_MESSAGES)


def is_known_diff(report):
  """True for a `RangeError` with a stack-limit or allocation-limit message.

  Keep this rule equal to `IsKnownSelfDiff` in `mutators/self_diff.cc`.
  """
  return report['kind'] == 'exc' and (_is_known_range_error(report['ref']) or
                                      _is_known_range_error(report['opt']))


def report_key(report):
  """Returns the key of equal reports of different files."""
  fn = re.sub(r'\d+', '#', report['fn'])
  text = json.dumps(
      [report['tier'], report['kind'], fn, report['ref'], report['opt']],
      separators=(',', ':'))
  return hashlib.sha1(text.encode('utf-8', errors='replace')).hexdigest()


def saved_report_of(report, stable):
  """Returns the report of `stable` for the function of the saved report.

  `stable` has the reports that all optimized runs gave. A file can have more
  than one harness. Returns None if no report has the function and the kind
  of the saved report.
  """
  wanted = tuple(report[key] for key in REPORT_FIELDS)
  if wanted in stable:
    return wanted
  for candidate in sorted(stable):
    if candidate[0] == report['fn'] and candidate[2] == report['kind']:
      return candidate
  return None


def confirm_file(d8, path, det, timeout_sec, bisect_flags=()):
  """Runs one diff file again and returns its result, or None.

  The result has the class, the report, and the counts of the runs.
  """
  report = parse_diff_file(path)
  if report is None:
    return None
  flags = report.pop('d8_args')
  result = dict(report)
  result['file'] = os.path.basename(path)

  # The runs without optimized code. A report or an `impure` outcome shows a
  # function that is not pure. Each run must reach the comparison (`ok`,
  # `throw` or `unopt`) to count as a control.
  jitless_with_report = 0
  jitless_failed = 0
  for _ in range(det):
    reports, outcomes, _ = run_d8(d8, jitless_flags(flags), path, timeout_sec)
    if reports is None:
      jitless_failed += 1
    elif reports or 'impure' in outcomes:
      jitless_with_report += 1
    elif not any(outcome in CONTROL_OUTCOMES for outcome in outcomes):
      jitless_failed += 1
  result['jitless_reports'] = jitless_with_report
  result['jitless_failed'] = jitless_failed

  # The optimized runs. All of them must give the same reports.
  opt_flags = with_required_flags(flags)
  runs = [run_d8(d8, opt_flags, path, timeout_sec)[0] for _ in range(det)]
  completed = [optimized_reports(r) for r in runs if r is not None]
  stable = None
  if len(completed) == det and len(set(completed)) == 1 and completed[0]:
    stable = completed[0]
  found = saved_report_of(report, stable) if stable else None
  result['opt_runs_with_report'] = sum(1 for r in completed if r)

  if jitless_with_report > 0:
    result['class'] = FP_IMPURE_JITLESS
  elif found is None or jitless_failed > 0:
    result['class'] = FP_FLAKY_NONDET
  else:
    result.update(dict(zip(REPORT_FIELDS, found)))
    result['class'] = (
        FP_KNOWN_DIFF if is_known_diff(result) else CONFIRMED_DIFF)
  result['key'] = report_key(result)

  if result['class'] == CONFIRMED_DIFF and bisect_flags:
    result['bisect'] = bisect(d8, path, opt_flags, found, det, timeout_sec,
                              bisect_flags)
  return result


def bisect(d8, path, flags, report, det, timeout_sec, bisect_flags):
  """Returns the flags of `bisect_flags` that remove `report` in all runs."""
  removing = []
  for flag in bisect_flags:
    removed = True
    for _ in range(det):
      reports, _, stderr = run_d8(d8, flags + [flag], path, timeout_sec)
      if (reports is None or 'unknown flag' in stderr or
          'nrecognized flag' in stderr or report in reports):
        removed = False
        break
    if removed:
      removing.append(flag)
  return removing


def read_events(out_dir):
  """Returns `(files, ended)` from the event log of `redline selfdiff`.

  `files` has the paths of the `selfdiff` events. `ended` is true if the log
  has the `end` event.
  """
  files = []
  ended = False
  try:
    with open(
        os.path.join(out_dir, 'events.jsonl'),
        encoding='utf-8',
        errors='replace') as f:
      for line in f:
        if '"selfdiff"' not in line and '"end"' not in line:
          continue
        try:
          event = json.loads(line)
        except ValueError:
          continue
        if event.get('event') == 'selfdiff' and event.get('file'):
          files.append(os.path.join(out_dir, event['file']))
        elif event.get('event') == 'end':
          ended = True
  except OSError:
    pass
  return files, ended


def list_diff_files(out_dir):
  """Returns `(paths, ended)`: the diff files of `redline selfdiff`, sorted."""
  from_events, ended = read_events(out_dir)
  paths = set(p for p in from_events if os.path.isfile(p))
  diff_dir = os.path.join(out_dir, 'selfdiff')
  try:
    for name in os.listdir(diff_dir):
      if name.startswith('diff_') and name.endswith('.js'):
        paths.add(os.path.join(diff_dir, name))
  except OSError:
    pass
  return sorted(paths), ended


class Confirmed:
  """The reports of `OUT/selfdiff/confirmed.jsonl`, by key."""

  def __init__(self, path):
    self.path = path
    self.by_key = {}
    self.files = set()
    try:
      with open(path, encoding='utf-8') as f:
        for line in f:
          try:
            record = json.loads(line)
          except ValueError:
            continue
          if isinstance(record, dict) and 'key' in record and 'class' in record:
            self.by_key[(record['class'], record['key'])] = record
            self.files.update(record.get('files', []))
    except OSError:
      pass

  def add(self, result):
    """Adds the result of one file. Returns true for a new report."""
    name = result.pop('file')
    self.files.add(name)
    entry_key = (result['class'], result['key'])
    record = self.by_key.get(entry_key)
    if record is not None:
      if name not in record['files']:
        record['files'].append(name)
      return False
    result['files'] = [name]
    self.by_key[entry_key] = result
    return True

  def write(self):
    os.makedirs(os.path.dirname(self.path), exist_ok=True)
    temporary = self.path + '.tmp'
    with open(temporary, 'w', encoding='utf-8') as f:
      for key in sorted(self.by_key):
        f.write(json.dumps(self.by_key[key], sort_keys=True) + '\n')
    os.replace(temporary, self.path)

  def summary(self):
    counts = {name: 0 for name in CLASSES}
    for record in self.by_key.values():
      counts[record['class']] = counts.get(record['class'], 0) + 1
    parts = ', '.join('%s %d' % (name, counts[name]) for name in CLASSES)
    return 'confirm_self_diff: %d files, %d reports: %s' % (len(
        self.files), len(self.by_key), parts)


def confirm_new_files(args, confirmed, out=sys.stdout):
  """Confirms the diff files that `confirmed` does not have.

  Returns `(count, ended)`: the number of new files, and true if
  `redline selfdiff` ended.
  """
  paths, ended = list_diff_files(args.out)
  new_paths = [p for p in paths if os.path.basename(p) not in confirmed.files]
  bisect_flags = BISECT_FLAGS if args.bisect else ()
  with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
    results = pool.map(
        lambda p: confirm_file(args.d8, p, args.det, args.timeout_ms / 1000.0,
                               bisect_flags), new_paths)
    for path, result in zip(new_paths, results):
      if result is None:
        print('SKIP %s: no report in the first line' % path, file=out)
        confirmed.files.add(os.path.basename(path))
        continue
      line = '%s %s fn=%s tier=%s kind=%s' % (result['class'], result['file'],
                                              result['fn'], result['tier'],
                                              result['kind'])
      if result.get('bisect'):
        line += ' bisect=' + ','.join(result['bisect'])
      if not confirmed.add(result):
        line += ' (known report)'
      print(line, file=out)
  if new_paths:
    confirmed.write()
  return len(new_paths), ended


def parse_args(argv):
  parser = argparse.ArgumentParser(
      description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
  parser.add_argument(
      '--out', required=True, help='the --out directory of redline selfdiff')
  parser.add_argument(
      '--d8',
      default=DEFAULT_D8,
      help='the d8 of redline selfdiff (%(default)s)')
  parser.add_argument(
      '--det',
      type=int,
      default=3,
      help='d8 processes for each file and each arm (%(default)s)')
  parser.add_argument(
      '--timeout-ms',
      type=int,
      default=3000,
      help='time limit of one d8 process (%(default)s)')
  parser.add_argument(
      '--watch',
      action='store_true',
      help='continue until redline selfdiff ends and all files have a class')
  parser.add_argument(
      '--poll-sec',
      type=float,
      default=10.0,
      help='with --watch: time between 2 scans (%(default)s)')
  parser.add_argument(
      '--bisect',
      action='store_true',
      help='find the flags that remove a confirmed difference')
  parser.add_argument(
      '--jobs',
      type=int,
      default=1,
      help='files that the script confirms at the same time (%(default)s)')
  args = parser.parse_args(argv)
  if args.det < 1 or args.jobs < 1 or args.timeout_ms < 1:
    parser.error('--det, --jobs and --timeout-ms must be 1 or more')
  return args


def main(argv=None, out=sys.stdout):
  args = parse_args(argv)
  if not os.path.isdir(args.out):
    print('no directory %s' % args.out, file=sys.stderr)
    return 2
  if not os.access(args.d8, os.X_OK):
    print('no d8 at %s (pass --d8=PATH)' % args.d8, file=sys.stderr)
    return 2
  confirmed = Confirmed(os.path.join(args.out, 'selfdiff', 'confirmed.jsonl'))
  try:
    while True:
      count, ended = confirm_new_files(args, confirmed, out)
      if not args.watch or (ended and count == 0):
        break
      if count == 0:
        time.sleep(args.poll_sec)
  except KeyboardInterrupt:
    pass
  print(confirmed.summary(), file=out)
  return 0


if __name__ == '__main__':
  sys.exit(main())
