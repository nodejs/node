#!/usr/bin/env python3

"""Script to generate Chromium's Abseil .def files at roll time.

This script generates //third_party/abseil-app/absl/symbols_*.def at Abseil
roll time.

Since Abseil doesn't export symbols, Chromium is forced to consider all
Abseil's symbols as publicly visible. On POSIX it is possible to use
-fvisibility=default but on Windows a .def file with all the symbols
is needed.

Unless you are on a Windows machine, you need to set up your Chromium
checkout for cross-compilation by following the instructions at
https://chromium.googlesource.com/chromium/src.git/+/main/docs/win_cross.md.
If you are on Windows, you may need to tweak this script to run, e.g. by
changing "gn" to "gn.bat", changing "llvm-nm" to the name of your copy of
llvm-nm, etc.
"""

import concurrent.futures
import fnmatch
import logging
import os
import re
import subprocess
import sys
import tempfile


assert sys.platform != 'win32', \
  "This doesn't work on Windows, https://crbug.com/379023022"


# Matches mangled symbols containing 'absl' or starting with 'Absl'. This is
# a good enough heuristic to select Abseil symbols to list in the .def file.
# See https://learn.microsoft.com/en-us/cpp/build/reference/decorated-names,
# which describes decorations under different calling conventions. We mostly
# just attempt to handle any leading underscore for C names (as in __cdecl).
ABSL_SYM_RE = re.compile(r'0* [BT] (?P<symbol>[?]+[^?].*absl.*|_?Absl.*)')


def _DebugOrRelease(is_debug):
    return 'dbg' if is_debug else 'rel'


def _RunCommand(cmd, cwd, env=None):
    result = subprocess.run(cmd,
                            cwd=cwd,
                            env=env,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT,
                            text=True)
    if result.returncode != 0:
        logging.error('Command failed: %s\n%s', ' '.join(cmd), result.stdout)
        result.check_returncode()


def _GetWindowsSdkVersion(chromium_dir):
    stdout = subprocess.check_output(
        [sys.executable, 'build/vs_toolchain.py', 'get_toolchain_dir'],
        cwd=chromium_dir,
        text=True)
    match = re.search(r'^sdk_version\s*=\s*"([^"]+)"', stdout, re.MULTILINE)
    assert match, f'Could not find sdk_version in:\n{stdout}'
    return match.group(1)


def _GenerateDefFileBuild(cpu, is_debug, use_cxx23, extra_gn_args, suffix,
                          out_dir, cwd, windows_sdk_version):
    if extra_gn_args:
        assert suffix != None, 'suffix is needed when extra_gn_args is used'

    flavor = _DebugOrRelease(is_debug)
    parts = [cpu, flavor]
    if extra_gn_args:
        parts.append(suffix)
    if use_cxx23:
        parts.append('cxx23')
    config_name = '_'.join(parts)

    gn_args = [
        'is_component_build = true',
        'is_debug = {}'.format(str(is_debug).lower()),
        'use_cxx23={}'.format(str(use_cxx23).lower()),
        'symbol_level = 0',
        'target_cpu = "{}"'.format(cpu),
        'target_os = "win"',
        'use_remoteexec = true',
    ]
    if extra_gn_args:
        gn_args.extend(extra_gn_args)

    gn = 'gn'
    autoninja = 'autoninja'
    llvm_nm = ['third_party/llvm-build/Release+Asserts/bin/llvm-nm']
    if sys.platform == 'win32':
        gn = 'gn.bat'
        autoninja = 'autoninja.bat'
        llvm_nm += '.exe'

    logging.info('[%s] Creating tmp out dir in %s', config_name, out_dir)
    _RunCommand([
        gn,
        'gen',
        out_dir,
        '--root-target=//third_party/abseil-cpp',
        '--root-pattern=//third_party/abseil-cpp:absl_component_deps',
        '--args=' + ' '.join(gn_args),
    ],
                cwd=cwd)
    # --root-target skips //BUILD.gn, which normally writes gn_logs.txt for
    # Siso. Write the keys Siso needs so remote execution stays enabled.
    with open(os.path.join(out_dir, 'gn_logs.txt'), 'w') as f:
        f.write('use_siso=true\n'
                'use_remoteexec=true\n'
                f'windows_sdk_version={windows_sdk_version}\n')
    logging.info('[%s] gn gen completed', config_name)

    # Disable build telemetry so autoninja doesn't spawn background uploaders
    # that touch out_dir and race with TemporaryDirectory cleanup.
    autoninja_env = os.environ.copy()
    autoninja_env['DEPOT_TOOLS_BUILD_TELEMETRY'] = '0'
    _RunCommand([
        autoninja, '-C', out_dir, 'third_party/abseil-cpp:absl_component_deps'
    ],
                cwd=cwd,
                env=autoninja_env)
    logging.info('[%s] autoninja completed', config_name)

    obj_files = []
    for root, _dirnames, filenames in os.walk(
            os.path.join(out_dir, 'obj', 'third_party', 'abseil-cpp')):
        matched_files = fnmatch.filter(filenames, '*.obj')
        obj_files.extend((os.path.join(root, f) for f in matched_files))

    logging.info('[%s] Found %d object files.', config_name, len(obj_files))

    absl_symbols = set()
    if obj_files:
        stdout = subprocess.check_output(
            llvm_nm + ['--defined-only', '--no-sort'] + obj_files, cwd=cwd)
        for line in stdout.splitlines():
            line = line.decode('utf-8')
            match = ABSL_SYM_RE.match(line)
            if match:
                symbol = match.group('symbol')
                assert symbol.count(' ') == 0, (
                    'Regex matched too much, probably got '
                    'undecorated name as well')
                # Avoid to export deleting dtors since they trigger
                # "lld-link: error: export of deleting dtor" linker errors, see
                # crbug.com/1201277.
                if symbol.startswith('??_G'):
                    continue
                # Strip any leading underscore for C names (as in __cdecl). It's only
                # there on x86, but the x86 toolchain falls over when you include it!
                if cpu == 'x86' and symbol.startswith('_'):
                    symbol = symbol[1:]
                absl_symbols.add(symbol)

    logging.info('[%s] Found %d absl symbols.', config_name, len(absl_symbols))

    def_file = os.path.join(cwd, 'third_party', 'abseil-cpp',
                            f'symbols_{config_name}.def')

    with open(def_file, 'w', newline='') as f:
        f.write('EXPORTS\n')
        for s in sorted(absl_symbols):
            f.write('    {}\n'.format(s))

    logging.info('[%s] .def file successfully generated.', config_name)


def _GenerateDefFile(chromium_dir,
                     cpu,
                     is_debug,
                     use_cxx23,
                     windows_sdk_version,
                     extra_gn_args=None,
                     suffix=None):
    """Generates a .def file for the absl component build on the specified CPU."""
    with tempfile.TemporaryDirectory(
            dir=os.path.join(chromium_dir, 'out')) as out_dir:
        _GenerateDefFileBuild(cpu, is_debug, use_cxx23, extra_gn_args, suffix,
                              out_dir, chromium_dir, windows_sdk_version)


def generate_all(chromium_dir):
    windows_sdk_version = _GetWindowsSdkVersion(chromium_dir)
    configs = []
    for use_cxx23 in (True, False):
        configs.append(('x64', False, use_cxx23, ['is_asan = true'], 'asan'))
        for arch in ('x86', 'x64', 'arm64'):
            for is_debug in (True, False):
                configs.append((arch, is_debug, use_cxx23, None, None))

    with concurrent.futures.ThreadPoolExecutor() as executor:
        futures = [
            executor.submit(_GenerateDefFile, chromium_dir, cpu, is_debug,
                            use_cxx23, windows_sdk_version, extra_gn_args,
                            suffix)
            for cpu, is_debug, use_cxx23, extra_gn_args, suffix in configs
        ]
        try:
            for future in concurrent.futures.as_completed(futures):
                future.result()
        except Exception:
            for future in futures:
                future.cancel()
            raise


if __name__ == '__main__':
    logging.getLogger().setLevel(logging.INFO)
    chromium_dir = os.getcwd()

    if not chromium_dir.endswith('src') or not os.path.exists(
            'chrome/browser'):
        logging.error('Run this script from a chromium/src/ directory.')
        exit(1)

    generate_all(chromium_dir)
