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
"""Checks Linux ELF binaries for GLIBC/GLIBCXX version floors and DT_NEEDED.

Unlike macOS (-mmacosx-version-min), Linux has no compiler flag to pin glibc.
Bumping the CI runner (for example, from ubuntu-22.04 to ubuntu-24.04) silently
raises the required GLIBC_* and GLIBCXX_* symbol versions recorded in linked
binaries. This script fails CI when any linked ELF exceeds the declared floor
or gains an unexpected DT_NEEDED shared library dependency.

Note: ELF symbol version requirements (.gnu.version_r) are recorded at link
time, so this inspects linked shared objects (.so) and executables, not static
archives (.a). Pass --check-host-glibc to also assert the build host's glibc
version directly (useful in jobs that only emit static archives).

Usage:
  python3 scripts/gha/check_linux_abi.py --max-glibc=2.35 --max-glibcxx=3.4.30 build/
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile
import zipfile

IGNORED_DIRS = frozenset(('CMakeFiles', 'vcpkg', 'googletest-build',
                          'googletest-src', '_deps', 'external'))

ELF_MAGIC = b'\x7fELF'
NEEDED_RE = re.compile(r'Shared library:\s*\[([^\]]+)\]')
VERSION_RE = re.compile(r'^\d+(?:\.\d+)*$')
LDD_VERSION_RE = re.compile(r'(\d+\.\d+(?:\.\d+)?)\s*$')


def parse_version(text):
  """Parses a dotted version string into a tuple of ints."""
  if not VERSION_RE.match(text):
    raise ValueError('Invalid version string: %r' % (text,))
  return tuple(int(part) for part in text.split('.'))


def format_version(version):
  return '.'.join(str(x) for x in version)


def version_exceeds(actual, limit):
  """Returns True when actual > limit, padding shorter tuples with zeros."""
  length = max(len(actual), len(limit))
  padded_actual = actual + (0,) * (length - len(actual))
  padded_limit = limit + (0,) * (length - len(limit))
  return padded_actual > padded_limit


def is_linked_elf(path):
  """Returns True for ELF files that are shared objects or executables."""
  if os.path.islink(path) or not os.path.isfile(path):
    return False
  try:
    with open(path, 'rb') as f:
      header = f.read(18)
  except OSError:
    return False
  if len(header) < 18 or header[:4] != ELF_MAGIC:
    return False
  # e_ident[5]: 1 = little-endian, 2 = big-endian.
  endian = 'little' if header[5] == 1 else 'big'
  e_type = int.from_bytes(header[16:18], endian)
  # ET_EXEC = 2, ET_DYN = 3 (excludes ET_REL = 1 .o files).
  return e_type in (2, 3)


def parse_needed(readelf_d_output):
  """Extracts DT_NEEDED library names from `readelf -d -W` output."""
  return NEEDED_RE.findall(readelf_d_output)


def parse_symbol_versions(readelf_v_output, prefix):
  """Returns sorted unique version tuples for `prefix` (e.g. 'GLIBC_')."""
  pattern = re.compile(r'\b' + re.escape(prefix) + r'(\d+(?:\.\d+)*)\b')
  versions = set(parse_version(m.group(1))
                 for m in pattern.finditer(readelf_v_output))
  return sorted(versions)


def check_host_glibc(max_glibc, ldd):
  """Checks the build host's glibc version from `ldd --version`."""
  output = subprocess.run(
      [ldd, '--version'],
      check=True,
      stdout=subprocess.PIPE,
      stderr=subprocess.PIPE,
      universal_newlines=True).stdout
  first_line = output.splitlines()[0] if output.splitlines() else ''
  match = LDD_VERSION_RE.search(first_line)
  if not match:
    return ['Could not parse host glibc version from: %r' % (first_line,)]
  actual = parse_version(match.group(1))
  if version_exceeds(actual, max_glibc):
    return ['Host glibc %s > %s (%s)' % (
        format_version(actual), format_version(max_glibc), first_line)]
  print('OK: host glibc %s' % format_version(actual))
  return []


def collect_elf_targets(paths, temp_dir, shared_only=False):
  """Collects linked ELF binaries from files, directories, or zip archives."""
  targets = []
  for raw_path in paths:
    if os.path.isfile(raw_path):
      if raw_path.endswith('.zip'):
        extract_dir = tempfile.mkdtemp(dir=temp_dir)
        with zipfile.ZipFile(raw_path) as zf:
          for name in zf.namelist():
            if name.endswith('.so'):
              zf.extract(name, extract_dir)
        targets.extend(collect_elf_targets([extract_dir], temp_dir,
                                           shared_only=shared_only))
      elif (not shared_only or raw_path.endswith('.so')) and is_linked_elf(raw_path):
        targets.append(raw_path)
    elif os.path.isdir(raw_path):
      for dirpath, dirnames, filenames in os.walk(raw_path):
        dirnames[:] = sorted(d for d in dirnames if d not in IGNORED_DIRS)
        for filename in sorted(filenames):
          if shared_only and not filename.endswith('.so'):
            continue
          full = os.path.join(dirpath, filename)
          if is_linked_elf(full):
            targets.append(full)
  return sorted(set(targets))


def check_elf(path, max_glibc, max_glibcxx, allowed_needed_patterns, readelf):
  """Checks a single ELF binary and returns (summary_str, violations)."""
  violations = []
  ver_out = subprocess.run(
      [readelf, '--version-info', '-W', path],
      check=True,
      stdout=subprocess.PIPE,
      stderr=subprocess.PIPE,
      universal_newlines=True).stdout
  glibc_vers = parse_symbol_versions(ver_out, 'GLIBC_')
  glibcxx_vers = parse_symbol_versions(ver_out, 'GLIBCXX_')

  if max_glibc and glibc_vers and version_exceeds(glibc_vers[-1], max_glibc):
    violations.append('GLIBC max %s > %s' % (
        format_version(glibc_vers[-1]), format_version(max_glibc)))
  if max_glibcxx and glibcxx_vers and version_exceeds(glibcxx_vers[-1], max_glibcxx):
    violations.append('GLIBCXX max %s > %s' % (
        format_version(glibcxx_vers[-1]), format_version(max_glibcxx)))

  if allowed_needed_patterns is not None:
    dyn_out = subprocess.run(
        [readelf, '-d', '-W', path],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        universal_newlines=True).stdout
    for lib in parse_needed(dyn_out):
      if not any(p.fullmatch(lib) for p in allowed_needed_patterns):
        violations.append('unexpected DT_NEEDED: %s' % lib)

  max_g = format_version(glibc_vers[-1]) if glibc_vers else 'none'
  max_gx = format_version(glibcxx_vers[-1]) if glibcxx_vers else 'none'
  return 'GLIBC<=%s GLIBCXX<=%s' % (max_g, max_gx), violations


def parse_cmdline_args():
  parser = argparse.ArgumentParser(
      description='Verify Linux ELF GLIBC/GLIBCXX versions and DT_NEEDED.')
  parser.add_argument(
      'paths', nargs='*',
      help='ELF files, build directories, or .zip archives to inspect.')
  parser.add_argument(
      '--max-glibc', default='2.35',
      help='Maximum allowed GLIBC version (default: 2.35, Ubuntu 22.04 LTS).')
  parser.add_argument(
      '--max-glibcxx', default='3.4.30',
      help='Maximum allowed GLIBCXX version (default: 3.4.30, Ubuntu 22.04 LTS).')
  parser.add_argument(
      '--allowed-needed-regex', action='append', default=None,
      help='Regex (fullmatch) for allowed DT_NEEDED libraries. Repeatable.')
  parser.add_argument(
      '--shared-only', action='store_true',
      help='Only inspect *.so shared libraries.')
  parser.add_argument(
      '--check-host-glibc', action='store_true',
      help='Also verify the build host glibc via `ldd --version`.')
  parser.add_argument(
      '--readelf', default='readelf', help='Path to the readelf binary.')
  parser.add_argument(
      '--ldd', default='ldd', help='Path to the ldd binary.')
  return parser.parse_args()


def main():
  args = parse_cmdline_args()
  max_glibc = parse_version(args.max_glibc) if args.max_glibc else None
  max_glibcxx = parse_version(args.max_glibcxx) if args.max_glibcxx else None
  allowed_patterns = None
  if args.allowed_needed_regex is not None:
    allowed_patterns = [re.compile(r) for r in args.allowed_needed_regex]

  failed = False
  if args.check_host_glibc and max_glibc:
    host_violations = check_host_glibc(max_glibc, args.ldd)
    if host_violations:
      failed = True
      for item in host_violations:
        print('FAILED: %s' % item)

  if not args.paths:
    if not args.check_host_glibc:
      print('FAILED: Provide at least one path or --check-host-glibc.')
      return 1
    return 1 if failed else 0

  with tempfile.TemporaryDirectory() as temp_dir:
    targets = collect_elf_targets(args.paths, temp_dir,
                                  shared_only=args.shared_only)
    if not targets:
      print('FAILED: No linked ELF binaries found in: %s' % (
          ', '.join(args.paths)))
      return 1

    for target in targets:
      summary, violations = check_elf(
          target, max_glibc, max_glibcxx, allowed_patterns, args.readelf)
      if not violations:
        print('OK: %s (%s)' % (target, summary))
        continue
      failed = True
      print('FAILED: %s (%s):' % (target, summary))
      for item in violations:
        print('  %s' % item)

  return 1 if failed else 0


if __name__ == '__main__':
  sys.exit(main())
