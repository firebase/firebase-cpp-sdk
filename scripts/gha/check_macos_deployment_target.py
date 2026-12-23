#!/usr/bin/env python

# Copyright 2026 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Checks macOS Mach-O binaries/archives for deployment target and libc++ imports.

Without an explicit CMAKE_OSX_DEPLOYMENT_TARGET, Clang defaults to the build
runner's macOS version, stamping a higher LC_BUILD_VERSION minos and letting
libc++ headers inline non-weak references to newer runtime symbols (such as
___cxa_init_primary_exception on macOS 15.0 and __libcpp_verbose_abort on
macOS 13.3).

Usage:
  python3 scripts/gha/check_macos_deployment_target.py --max-macos=11.0 build/
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile
import zipfile

# Non-weak libc++ runtime symbols introduced after macOS 11.0 that must not be
# imported directly when targeting macOS 11.0 (causes dyld load failure on older
# macOS versions).
FORBIDDEN_SYMBOLS = {
    '___cxa_init_primary_exception': '15.0',
    '__ZNSt13exception_ptr31__from_native_exception_pointerEPv': '15.0',
    '__ZNSt3__122__libcpp_verbose_abortEPKcz': '13.3',
}

IGNORED_DIRS = frozenset(('CMakeFiles', 'vcpkg', 'googletest-build',
                          'googletest-src', '_deps'))

VERSION_RE = re.compile(r'^\d+(?:\.\d+)*$')
HEADER_RE = re.compile(r'^([^\s].*):$')
FIELD_RE = re.compile(r'^\s*([A-Za-z_]+)\s+(.+?)\s*$')


def parse_version(text):
  """Parses a dotted version string into a tuple of ints."""
  if not VERSION_RE.match(text):
    raise ValueError('Invalid version string: %r' % (text,))
  return tuple(int(part) for part in text.split('.'))


def version_exceeds(actual, limit):
  """Returns True when actual > limit, padding shorter tuples with zeros."""
  length = max(len(actual), len(limit))
  padded_actual = actual + (0,) * (length - len(actual))
  padded_limit = limit + (0,) * (length - len(limit))
  return padded_actual > padded_limit


def parse_otool_load_commands(output, max_version):
  """Parses `otool -l -arch all` output for macOS minos violations.

  Returns:
    tuple(int, list(str)): (count of macOS version commands seen, violations).
  """
  seen = 0
  violations = []
  current_section = '<unknown>'
  current_cmd = None
  current_platform = None
  current_minos = None

  def flush_cmd():
    nonlocal seen
    if current_cmd == 'LC_BUILD_VERSION':
      if current_platform in ('1', 'MACOS', 'PLATFORM_MACOS'):
        seen += 1
        if current_minos is not None:
          parsed = parse_version(current_minos)
          if version_exceeds(parsed, max_version):
            violations.append('%s: minos %s > %s' % (
                current_section, current_minos,
                '.'.join(str(x) for x in max_version)))
    elif current_cmd == 'LC_VERSION_MIN_MACOSX':
      seen += 1
      if current_minos is not None:
        parsed = parse_version(current_minos)
        if version_exceeds(parsed, max_version):
          violations.append('%s: LC_VERSION_MIN_MACOSX %s > %s' % (
              current_section, current_minos,
              '.'.join(str(x) for x in max_version)))

  for line in output.splitlines():
    stripped = line.strip()
    if not stripped:
      continue
    if stripped.startswith('Load command '):
      flush_cmd()
      current_cmd = None
      current_platform = None
      current_minos = None
      continue
    if not line[0].isspace():
      header_match = HEADER_RE.match(line)
      if header_match:
        flush_cmd()
        current_cmd = None
        current_platform = None
        current_minos = None
        current_section = header_match.group(1)
        continue
    field_match = FIELD_RE.match(line)
    if not field_match:
      continue
    key, value = field_match.group(1), field_match.group(2)
    if key == 'cmd':
      current_cmd = value
    elif key == 'platform':
      current_platform = value.split()[0]
    elif key in ('minos', 'version') and current_cmd in (
        'LC_BUILD_VERSION', 'LC_VERSION_MIN_MACOSX'):
      current_minos = value.split()[0]

  flush_cmd()
  return seen, violations


def parse_nm_undefined(output, max_version):
  """Parses `nm -arch all -m -u` output for forbidden non-weak symbols."""
  violations = []
  current_section = '<unknown>'
  for line in output.splitlines():
    if not line.strip():
      continue
    if not line[0].isspace() and line.endswith(':'):
      current_section = line[:-1]
      continue
    lower = line.lower()
    if 'weak' in lower:
      continue
    for symbol, introduced in FORBIDDEN_SYMBOLS.items():
      if symbol in line:
        if version_exceeds(parse_version(introduced), max_version):
          violations.append(
              '%s: non-weak import of %s (requires macOS %s+)' % (
                  current_section, symbol, introduced))
  return violations


def collect_targets(paths, temp_dir):
  """Collects Mach-O binaries/archives from paths (files, dirs, or zips)."""
  targets = []
  for raw_path in paths:
    if os.path.isfile(raw_path):
      if raw_path.endswith('.zip'):
        extract_dir = tempfile.mkdtemp(dir=temp_dir)
        with zipfile.ZipFile(raw_path) as zf:
          zf.extractall(extract_dir)
        targets.extend(collect_targets([extract_dir], temp_dir))
      else:
        targets.append(raw_path)
    elif os.path.isdir(raw_path):
      if raw_path.endswith('.bundle'):
        macos_dir = os.path.join(raw_path, 'Contents', 'MacOS')
        if os.path.isdir(macos_dir):
          for entry in sorted(os.listdir(macos_dir)):
            full = os.path.join(macos_dir, entry)
            if os.path.isfile(full):
              targets.append(full)
        continue
      for dirpath, dirnames, filenames in os.walk(raw_path):
        dirnames[:] = sorted(
            d for d in dirnames
            if d not in IGNORED_DIRS and not d.endswith('.bundle'))
        for entry in sorted(os.listdir(dirpath)):
          full = os.path.join(dirpath, entry)
          if os.path.isdir(full) and entry.endswith('.bundle'):
            targets.extend(collect_targets([full], temp_dir))
        for filename in sorted(filenames):
          if filename.endswith(('.a', '.dylib', '.bundle')):
            targets.append(os.path.join(dirpath, filename))
  return sorted(set(targets))


def check_target(path, max_version, otool, nm):
  """Checks a single Mach-O file or static archive."""
  otool_out = subprocess.run(
      [otool, '-l', '-arch', 'all', path],
      check=True,
      stdout=subprocess.PIPE,
      stderr=subprocess.PIPE,
      universal_newlines=True).stdout
  seen, violations = parse_otool_load_commands(otool_out, max_version)

  nm_out = subprocess.run(
      [nm, '-arch', 'all', '-m', '-u', path],
      check=True,
      stdout=subprocess.PIPE,
      stderr=subprocess.PIPE,
      universal_newlines=True).stdout
  violations.extend(parse_nm_undefined(nm_out, max_version))
  return seen, violations


def parse_cmdline_args():
  parser = argparse.ArgumentParser(
      description='Verify macOS deployment target and libc++ imports.')
  parser.add_argument(
      'paths', nargs='+',
      help='Files, build directories, .bundle folders, or .zip archives.')
  parser.add_argument(
      '--max-macos', default='11.0',
      help='Maximum allowed macOS deployment target (default: 11.0).')
  parser.add_argument(
      '--otool', default='otool', help='Path to the otool binary.')
  parser.add_argument(
      '--nm', default='nm', help='Path to the nm binary.')
  parser.add_argument(
      '--max-violations-per-file', type=int, default=20,
      help='Cap printed violations per file (default: 20).')
  return parser.parse_args()


def main():
  args = parse_cmdline_args()
  max_version = parse_version(args.max_macos)
  total_seen = 0
  failed = False

  with tempfile.TemporaryDirectory() as temp_dir:
    targets = collect_targets(args.paths, temp_dir)
    if not targets:
      print('FAILED: No macOS Mach-O binaries or archives found in: %s' % (
          ', '.join(args.paths)))
      return 1

    for target in targets:
      seen, violations = check_target(target, max_version, args.otool, args.nm)
      total_seen += seen
      if not violations:
        print('OK: %s (%d macOS load commands)' % (target, seen))
        continue
      failed = True
      print('FAILED: %s (%d violations):' % (target, len(violations)))
      for item in violations[:args.max_violations_per_file]:
        print('  %s' % item)
      remaining = len(violations) - args.max_violations_per_file
      if remaining > 0:
        print('  ... and %d more' % remaining)

  if total_seen == 0:
    print('FAILED: No macOS LC_BUILD_VERSION / LC_VERSION_MIN_MACOSX '
          'commands found.')
    return 1
  return 1 if failed else 0


if __name__ == '__main__':
  sys.exit(main())
