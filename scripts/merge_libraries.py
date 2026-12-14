# Copyright 2018 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Merge multiple static libraries into a single output library.

Optionally allows you to rename C and C++ symbols from certain libraries.
"""

import concurrent.futures
import contextlib
import hashlib
import os
import fcntl
import pickle
import re
import shutil
import struct
import subprocess
import tempfile
import time
from absl import app
from absl import flags
from absl import logging

FLAGS = flags.FLAGS

flags.DEFINE_string("output", None, "Library file to output merged library to")

flags.DEFINE_enum("platform", None,
                  ["linux", "darwin", "windows", "ios", "android"],
                  "Platform tools to use.")

flags.DEFINE_list(
    "hide_c_symbols", [], "Comma-separated list of strings, each of which is "
    "of the format 'libfilename.a:symbol_regex'. Any symbols defined in the "
    "given .a file that match the associated regex will be renamed. If the "
    "colon and regex are omitted, :. is assumed")
flags.DEFINE_list(
    "hide_cpp_namespaces", [],
    "C++ namespaces (top-level only) to rename, in a comma-separated list.")
flags.DEFINE_bool(
    "auto_hide_cpp_namespaces", False,
    "With this flag, all input libraries and --scan_libs will be scanned for "
    "top-level C++ namespaces to rename. You can ignore specific namespaces by "
    "using --ignore_cpp_namespaces, and 'std::' will never be renamed.")
flags.DEFINE_list(
    "ignore_cpp_namespaces", [],
    "C++ namespaces (top-level only) NOT to rename, in a comma-separated list. "
    "These will be ignored by --auto_hide_cpp_namespaces.")
flags.DEFINE_list(
    "scan_libs", [],
    "Additional libraries to scan for symbols (besides the input libraries)")
flags.DEFINE_string(
    "rename_string", "f_b_",
    "Name to prepend for C symbols or top-level C++ namespaces.")
# C++ name demangling is terrible. Some demanglers will simply give up on some
# symbols, so we may need to try more than one until a string gets properly
# demangled.
flags.DEFINE_list(
    "demangle_cmds", "c++filt",
    "C++ name demangling commands, which should accept symbols two ways: "
    "First, if --streaming_demanglers, they should accept one symbol as an "
    "argument, and output the demangled symbol to stdout. Or, if "
    "--nostreaming_demanglers, they should accept one symbol per line from "
    "stdin, and output each symbols to stdout, one per line. "
    "(In all cases the original symbol will be printed unchanged if it "
    "couldn't be demangled). "
    "C++ symbols will each be passed to these commands one at a time "
    "in sequence until a command is able to demangle the symbol.")
flags.DEFINE_string("binutils_ar_cmd", "ar", "Binutils 'ar' command.")
flags.DEFINE_string("binutils_objcopy_cmd", "objcopy",
                    "Binutils 'objcopy' command.")
flags.DEFINE_string("binutils_nm_cmd", "nm", "Binutils 'nm' command.")
flags.DEFINE_bool("strict_cpp", True,
                  "Be strict when renaming C++ namespaces - only rename "
                  "symbols that contain 'namespace::' when demangled.")
flags.DEFINE_bool("streaming_demanglers", True,
                  "Stream symbols to/from the C++ name demanglers, "
                  "rather than running them one-by-one on each symbol.")
flags.DEFINE_bool("strip_debug", False,
                  "Strip debugging information from output library.")
flags.DEFINE_string("cache", None, "Cache file. If set, symbols and other data "
                    "will be serialized to this file so they can be reused by "
                    "multiple runs of the script on the same sets of files.")
flags.DEFINE_bool(
    "rename_external_cpp_symbols", True,
    "If this is enabled, allows renaming of C++ symbols that are used across "
    "two libraries. C++ symbols in the appropriate namespaces will be renamed "
    "even if they are external. Otherwise, only symbols defined in the library "
    "are renamed.")
flags.DEFINE_bool(
    "skip_creating_archives", False,
    "Skip creating archive files (.a or .lib) and instead just leave the object "
    "files (.o or .obj) in the output directory.")
flags.DEFINE_string("force_binutils_target", None, "Force all binutils calls to "
                    "use the given target, via the --target flag. If not set, "
                    "will autodetect target format. If you want to specify "
                    "different input and output formats, separate them with a comma.")
flags.DEFINE_integer(
    "jobs", 0,
    "Number of object files to process (via objcopy) in parallel. "
    "If 0, use the number of CPUs on this machine.")
flags.DEFINE_bool(
    "binutils_objcopy_is_llvm", None,
    "Whether --binutils_objcopy_cmd is llvm-objcopy rather than GNU objcopy. "
    "llvm-objcopy autodetects input formats and does not accept BFD target "
    "names, so --force_binutils_target will not be applied to it. If not set, "
    "this is autodetected from the objcopy command's filename.")
flags.DEFINE_bool(
    "filter_renames_per_archive", True,
    "When renaming symbols in each input archive, only pass objcopy the "
    "renames for symbols that actually appear in that archive (according to "
    "nm). This greatly reduces the size of the symbol redefinition list, which "
    "speeds up objcopy considerably.")
flags.DEFINE_bool(
    "log_timing", True,
    "Log how long each phase of merging takes (at INFO level), to help find "
    "bottlenecks.")
flags.DEFINE_float(
    "log_timing_archive_threshold", 10.0,
    "With --log_timing, also log a line for each input archive that takes at "
    "least this many seconds to extract and process.")

# Never rename system namespaces by default when --auto_hide_cpp_namespaces is enabled.
IMPLICIT_CPP_NAMESPACES_TO_IGNORE = {"std", "type_info",
                                     "__gnu_cxx", "stdext",
                                     "cxxabiv1", "__cxxabiv1"}

DEFAULT_ENCODING = "ascii"

# Once a binutils command fails due to an ambiguous target, use this explicit target
# when running all subsequent binutils commands.
binutils_force_target_format = None


class Demangler(object):
  """Spins up a C++ demangler and pipes symboles to/from it to demangle them.

  Attributes:
    cmdline: Command-line for the demangler, in a list. e.g. ["c++filt"]
    timeout: Timeout for demangler output, in milliseconds.
    pipe: Subprocess pipe for the demangler command.
  """

  def __init__(self, cmdline, timeout=100):
    """Initialize a demangler.

    Args:
      cmdline: List containing the command line to run.
      timeout: Timeout in milliseconds.
    """
    # Spin up the subprocess
    self.cmdline = cmdline
    if not FLAGS.streaming_demanglers:
      return None
    self.timeout = timeout
    logging.debug("Start demangler process %s", self.cmdline)
    self.start()

  def readbyte(self):
    """Read a byte from the pipe.

    If a byte is not available within the specified timeout, increase the
    timeout and restart the pipe process.

    Returns:
      A single byte, or None if the read timed out.
    """
    if not FLAGS.streaming_demanglers:
      return None
    try:
      return self.pipe.stdout.read(1).decode(DEFAULT_ENCODING)
    except Exception as e:  # pylint: disable=broad-except
      logging.error("Demangler returned error on read: %s", e)
      return None

  def start(self):
    """Start the demangler subprocess we are piping data to/from."""
    if not FLAGS.streaming_demanglers:
      return None
    self.pipe = subprocess.Popen(
        self.cmdline, stdout=subprocess.PIPE, stdin=subprocess.PIPE)

  def demangle(self, symbol):
    """Pass a symbol into the demangler subprocess and return the results.

    Args:
      symbol: C++ symbol to run through name mangling.
    Returns:
      Demangled symbol, or the original symbol if it couldn't be demangled.
    """
    if not FLAGS.streaming_demanglers:
      errors = []
      output = run_command(self.cmdline + [symbol], errors, True)
      demangled_bin = output[0] if len(output) else symbol
      return demangled_bin if demangled_bin else symbol

    if self.pipe.poll() is not None:
      # Process crashed, restart it now.
      self.start()

    to_write = symbol + "\n"
    self.pipe.stdin.write(to_write.encode())
    self.pipe.stdin.flush()
    # Read a line of output from the pipe.
    demangled_str = ""
    self.pipe.stdout.flush()
    if self.pipe.poll() is not None:
      # Process crashed, return the original symbol.
      self.start()
    c = self.readbyte()
    while c != "\n":
      if c is None:
        # The process crashed, return the undemangled symbol.
        return symbol
      demangled_str += str(c)
      c = self.readbyte()
    return demangled_str if demangled_str else symbol

  def restart(self):
    """Close the subprocess, then start it again."""
    self.close()
    self.start()

  def close(self):
    """Terminate the subprocess, if it is open."""
    if not FLAGS.streaming_demanglers:
      return
    if self.pipe:
      logging.debug("Stop demangler process %s", self.cmdline)
      if self.pipe.poll() is not None:
        self.pipe.terminate()
        self.pipe.wait()
      self.pipe = None


def extract_archive(archive_file):
  """Extract all object files from a library archive into the current directory.

  Args:
    archive_file: Library archive file to extract.
  Returns:
    Tuple of extracted file list and error list.
  """
  (file_list, errors) = list_objects_in_archive(archive_file)
  if len(file_list) == len(set(file_list)):
    # No duplicate files, extract all at once.
    run_command([FLAGS.binutils_ar_cmd, "x", archive_file], errors)
    return (file_list, errors)
  else:
    # Duplicate filenames, so we can't extract everything at once (later
    # copies would overwrite earlier ones). Instead, extract in rounds: in
    # round N, extract the Nth copy of every filename that has at least N
    # copies, then rename them to "N_filename" before the next round.
    #
    # Each "ar" invocation reads through the entire archive, so it's important
    # to extract many files per invocation rather than one at a time; for
    # large archives (e.g. a Windows Debug grpc.lib), extracting files
    # individually took the better part of an hour.
    file_counts = {}  # Preserves order of first appearance.
    instance_numbers = []  # For each entry in file_list, which copy it is.
    for f in file_list:
      file_counts[f] = file_counts.get(f, 0) + 1
      instance_numbers.append(file_counts[f])

    def renamed(f, n):
      return os.path.join(os.path.dirname(f), "%d_%s" % (n, os.path.basename(f)))

    for n in range(1, max(file_counts.values()) + 1):
      names = [f for (f, count) in file_counts.items() if count >= n]
      for chunk in _chunk_command_args(names):
        run_command([FLAGS.binutils_ar_cmd, "xN", str(n), archive_file] + chunk,
                    errors)
      for f in names:
        os.rename(f, renamed(f, n))
    output_file_list = [renamed(f, n)
                        for (f, n) in zip(file_list, instance_numbers)]
    return (output_file_list, errors)


def _chunk_command_args(args, max_chars=32000):
  """Split a list of command-line arguments into chunks of limited length.

  Args:
    args: List of arguments to split.
    max_chars: Maximum total length of the arguments in each chunk.
  Yields:
    Lists of arguments, each with a total length of at most max_chars (or a
    single argument, if that argument alone exceeds max_chars).
  """
  chunk = []
  chunk_chars = 0
  for arg in args:
    if chunk and chunk_chars + len(arg) + 1 > max_chars:
      yield chunk
      chunk = []
      chunk_chars = 0
    chunk.append(arg)
    chunk_chars += len(arg) + 1
  if chunk:
    yield chunk


def list_objects_in_archive(archive_file):
  """List all the object files contained in a library archive.

  Args:
    archive_file: Library archive file to list.
  Returns:
    Tuple of list of object files inside the library archive, and error.
  """
  errors = []
  output = run_command([FLAGS.binutils_ar_cmd, "t", archive_file], errors)
  return (list(filter(RE_OBJECT_FILE_PLATFORM[FLAGS.platform].match,
                      output)), errors)


def create_archive(output_archive_file, object_files, old_archive=None):
  """Create a library file from a collection of object files.

  Args:
    output_archive_file: Output library archive to write.
    object_files: List of object files to include in the library.
    old_archive: Old archive file to modify, so we preserve archive format.
  Returns:
    Empty list if there are no errors, or error text if there was an error.
  """
  errors = []
  if old_archive and FLAGS.platform != "windows" and FLAGS.platform != "darwin":
    # Copy the old archive to the new archive, then clear the files from it.
    # This preserves the file format of the old archive file.
    # On Windows, we'll always create a new archive.
    shutil.copy(old_archive, output_archive_file)
    (old_contents, errors) = list_objects_in_archive(output_archive_file)
    run_binutils_command(
        [FLAGS.binutils_ar_cmd, "d", output_archive_file] + old_contents,
        errors)
    run_binutils_command(
        [FLAGS.binutils_ar_cmd, "rs", output_archive_file] + object_files,
        errors)
  else:
    run_binutils_command(
        [FLAGS.binutils_ar_cmd, "rcs", output_archive_file] + object_files,
        errors)


# Characters that replace_strings_in_archive patterns treat as wildcards.
_NON_NAME_CHARS = re.compile(b"[^0-9a-zA-Z_]")


def _build_trie_regex(patterns):
  """Combine many patterns into one regex, factoring out common prefixes.

  A plain alternation ("a|b|c|...") of hundreds of patterns makes the regex
  engine try every alternative at every position. Sharing common prefixes in
  a trie makes the combined regex fast enough to run over a large file.

  Args:
    patterns: List of bytes regexes, each consisting of literal [0-9a-zA-Z_]
      characters and "." wildcards (as created for replace_strings_in_archive).
  Returns:
    Compiled regex that matches any of the patterns, preferring longer matches
    when one pattern is a prefix of another.
  """
  trie = {}
  for pattern in patterns:
    node = trie
    for i in range(len(pattern)):
      node = node.setdefault(pattern[i:i + 1], {})
    node[b""] = {}  # End of a pattern.

  def build(node):
    alternatives = [char + build(child)
                    for (char, child) in sorted(node.items()) if char]
    if not alternatives:
      return b""
    if len(alternatives) == 1:
      joined = alternatives[0]
    else:
      joined = b"(?:" + b"|".join(alternatives) + b")"
    if b"" in node:
      # A pattern can also end here; make the rest optional (greedy, so the
      # longer match is preferred).
      if len(alternatives) == 1 and len(joined) > 1:
        joined = b"(?:" + joined + b")"
      return joined + b"?"
    return joined

  return re.compile(build(trie), re.DOTALL)


def replace_strings_in_archive(archive_path, replacements):
  """Rename object files within a library archive.

  We do this in an extremely simple way: by binary replacing the
  strings specified in "renames". Make sure all your replacements are
  the same length as the originals!

  Args:
    archive_path: Library archive path.
    replacements: Dictionary of replacements, key = regex, value = replacement
      string.
  Returns:
    New library archive filename, or None if there was an error.
  """
  new_filename = None
  with open(archive_path, "rb") as binary_read:
    file_bytes = binary_read.read()
  for match, replace in replacements.items():
    if len(match) != len(replace):
      logging.error("Can't binary replace '%s' with '%s' (unequal length).",
                    match, replace)
      return None
  # Do all of the replacements in a single pass over the archive. (Running a
  # separate re.sub() per replacement means re-scanning the whole archive once
  # per object file, which took ~45 minutes for a Windows Debug grpc.lib.)
  compiled = {match: re.compile(match, re.DOTALL) for match in replacements}

  def replacement_for(m):
    text = m.group(0)
    # Each pattern is the original filename with its punctuation replaced by
    # "." (match any character), so normally we can find which pattern
    # matched by doing the same to the matched text.
    key = _NON_NAME_CHARS.sub(b".", text)
    if key in replacements:
      return replacements[key]
    for (match, regex) in compiled.items():
      if regex.fullmatch(text):
        return replacements[match]
    return text

  file_bytes = _build_trie_regex(list(replacements)).sub(replacement_for,
                                                         file_bytes)
  named_tempfile = tempfile.NamedTemporaryFile(suffix=".a")
  _tempfiles.append(named_tempfile)  # Will be cleaned up on program exit.
  new_filename = os.path.abspath(named_tempfile.name)
  with open(new_filename, "wb") as binary_write:
    binary_write.write(file_bytes)
  return new_filename


# Running C++ name demangler processes, in the order we will query them.
_demanglers = []

# Number of symbols that weren't already in the demangle cache, which means
# they had to be sent through the demangler processes.
_demangle_cache_misses = 0


def init_demanglers():
  """Initialize the demanglers.

  Returns:
    List of Demangle objects. Also sets the _demanglers global.
  """
  for c in FLAGS.demangle_cmds:
    cmdline = [c]
    if "demumble" in c:
      # Special rule, demumble needs -u to use unbuffered.
      cmdline.append("-u")
    _demanglers.append(Demangler(cmdline))
  return _demanglers


def shutdown_demanglers():
  """Shutdown the demanglers."""
  for demangler in _demanglers:
    demangler.close()
  del _demanglers[:]


def demangle_symbol(symbol):
  """Run the C++ demangler on this symbol.

  Args:
    symbol: Symbol to demangle, if possible.
  Returns:
    Demangled symbol.
  """
  if "demangle" not in _cache: return symbol  # No demanglers active.
  if FLAGS.platform == "windows":
    symbol = re.sub(r"^\$[^$]*\$", "", symbol)  # Filter out "$pdata$" etc.
  if symbol not in _cache["demangle"][FLAGS.platform]:
    global _demangle_cache_misses
    _demangle_cache_misses += 1
    _cache["demangle"][FLAGS.platform][symbol] = symbol  # Default: no change
    for demangler in _demanglers:
      demangled_symbol = demangler.demangle(symbol)
      if demangled_symbol and (symbol != demangled_symbol):
        _cache["demangle"][FLAGS.platform][symbol] = demangled_symbol
        break
      if FLAGS.platform == "darwin" or FLAGS.platform == "ios":
        # On Darwin, try demangling again without the leading _ or l_.
        for stripped in ([symbol[1:], symbol[2:]]
                         if symbol.startswith("l__Z") else [symbol[1:]]):
          demangled_symbol = demangler.demangle(stripped)
          if demangled_symbol and (stripped != demangled_symbol):
            _cache["demangle"][FLAGS.platform][symbol] = demangled_symbol
            break
        if _cache["demangle"][FLAGS.platform][symbol] != symbol:
          break
  return _cache["demangle"][FLAGS.platform][symbol]


def is_cpp_symbol(symbol):
  """Returns True if the given symbol is a C++ symbol, False otherwise.

  Args:
    symbol: Symbol to check.
  Returns:
    True if the symbol is a C++ symbol, False otherwise.
  """
  # Linux uses the IA64 ABI for its name mangling scheme:
  #   https://itanium-cxx-abi.github.io/cxx-abi/abi.html#mangling
  # MachO binaries, used on Darwin, follow this but prepend an extra underscore:
  #   https://developer.apple.com/library/content/documentation/DeveloperTools\
  #   /Conceptual/MachOTopics/1-Articles/executing_files.html#//apple_ref/doc\
  #   /uid/TP40001829-97182
  # Windows uses a completely different name mangling scheme:
  #  https://msdn.microsoft.com/en-us/library/56h2zst2.aspx
  if FLAGS.platform == "linux" or FLAGS.platform == "android":
    return symbol.startswith("_Z")
  if FLAGS.platform == "darwin" or FLAGS.platform == "ios":
    return symbol.startswith("__Z") or symbol.startswith("l__Z")
  if FLAGS.platform == "windows":
    return "@" in symbol or "?" in symbol


def is_ignored_symbol(symbol):
  """Returns True if the given symbol should be ignored and never renamed.

  Args:
    symbol: Symbol to check.
  Returns:
    True if the symbol should be ignored, False otherwise.
  """
  if FLAGS.platform in ("darwin", "ios"):
    # Ignore any Objective-C or Objective-C++ methods and runtime metadata.
    if ('[' in symbol or ']' in symbol or
        symbol.startswith(("_OBJC_", "_objc_"))):
      return True
    # Ignore Mach-O assembler temporary labels and compiler metadata labels.
    # Every real C or C++ symbol on Mach-O is emitted with a leading underscore
    # (or "l__Z" for linker-private C++ symbols), so any non-C++ symbol lacking
    # a leading underscore (ltmp*, lCPI*, lJTI*, l_.str, GCC_except_table*, etc.)
    # is a compiler- or assembler-generated label that the linker discards or
    # handles specially. Renaming an 'l'/'L' label turns it into a real symbol
    # ("f_b_l...") at the address of the atom it labelled; when that atom is an
    # Objective-C class reference, ld aborts in changeClassRefUseToGotUse with
    # "unsupported reference (alias of) to class-ref".
    if not symbol.startswith("_") and not is_cpp_symbol(symbol):
      return True
  elif FLAGS.platform == "windows":
    # Don't rename $LN*, those are local symbols.
    if symbol.startswith("$LN"):
      return True
    # Don't rename MSVC/UCRT weak-fallback symbols referenced by
    # /alternatename: directives in .drectve (e.g., Windows SDK 10.0.26100+
    # <wchar.h> emits /alternatename:_Avx2WmemEnabled=_Avx2WmemEnabledWeakValue
    # and MSVC CRT emits /alternatename:__isa_available=__isa_available_default;
    # x86 cdecl prepends an extra underscore).
    if symbol in (
        "_Avx2WmemEnabled",
        "__Avx2WmemEnabled",
        "_Avx2WmemEnabledWeakValue",
        "__Avx2WmemEnabledWeakValue",
        "__isa_available",
        "___isa_available",
        "__isa_available_default",
        "___isa_available_default",
    ):
      return True
  return False


def get_top_level_namespaces(demangled_symbols):
  """Gets all top-level C++ namespaces from a set of demangled symbols.

  Args:
    demangled_symbols: Set of demangled_symbols to scan for namespaces.
  Returns:
    A set of all top-level namespaces found.
  """
  # Alphanumeric followed by ::, but only if not prefixed with :: or another
  # alphanumeric. Also the :: must be followed by another alphanumeric.
  #
  # This should match the top-level namespaces in the following demangled names:
  #   namespace::Class::Method()
  #   Function(namespace::Type param)
  #   TemplatedFunction<namespace::Type>::Method()
  # etc., and we use findall() to match all of them in one symbol, e.g.
  #   namespace1::Function<namespace2::Type>::Method(namespace3::Type param)
  # It will specifically not match second-level or deeper namespaces:
  #   matched_namespace::unmatched_namespace::Class::Method()
  regex_top_level_namespaces = re.compile(
      r"(?<![a-zA-Z0-9_])(?<!::)([a-zA-Z_~\{\$][a-zA-Z0-9_\{\}\#]*)::(?=[a-zA-Z_~` \{\$])")
  found_namespaces = set()
  for cppsymbol in demangled_symbols:
    m = regex_top_level_namespaces.findall(cppsymbol)
    for ns in m:
      if ns not in found_namespaces:
        found_namespaces.add(ns)
  return found_namespaces


def add_automatic_namespaces(symbols):
  """Scan symbols for top-level namespaces and add them to the namespace list.

  Adds any newly found namespaces to FLAGS.hide_cpp_namespaces, but will
  ignore any mentioned in FLAGS.ignore_cpp_namespaces and in
  IMPLICIT_CPP_NAMESPACES_TO_IGNORE above.

  Note that the order of FLAGS.hide_cpp_namespaces will not be preserved.

  Args:
    symbols: Set of symbols to scan for namespaces.
  """
  logging.debug("Scanning for top-level namespaces.")
  demangled_symbols = [demangle_symbol(symbol) for symbol in symbols]
  hide_namespaces = get_top_level_namespaces(demangled_symbols)
  # strip out top-level namespaces beginning with an underscore
  hide_namespaces = set([n for n in hide_namespaces if n[0] != "_"])
  ignore_namespaces = set(FLAGS.ignore_cpp_namespaces)
  ignore_namespaces.update(IMPLICIT_CPP_NAMESPACES_TO_IGNORE)
  logging.debug("Ignoring namespaces: %s", " ".join(
      hide_namespaces.intersection(ignore_namespaces)))
  hide_namespaces = hide_namespaces.difference(ignore_namespaces)
  logging.debug("Found namespaces to hide: %s", " ".join(hide_namespaces))
  FLAGS.hide_cpp_namespaces = list(
      set(FLAGS.hide_cpp_namespaces).union(hide_namespaces))

# Regex to filter the output of "nm" to get symbols.
# The first field is the memory address, the second is a single letter
# showing the symbol definition mode, and the last field is the symbol name.
RE_NM_SYMBOLS_PLATFORM = {
    "windows":
        re.compile(
            r"^(?P<addr>[0-9a-fA-F ]{8,16}) (?P<def>.) (?P<symbol>[^.].*)$"),
    "linux":
        re.compile(
            r"^(?P<addr>[0-9a-fA-F ]{8,16}) (?P<def>.) (?P<symbol>[^.].*)$"),
    "android":
        re.compile(
            r"^(?P<addr>[0-9a-fA-F ]{8,16}) (?P<def>.) (?P<symbol>[^.].*)$"),
    "darwin":
        re.compile(
            r"^(?P<addr>[0-9a-fA-F ]{8,16}) (?P<def>.) (?P<symbol>[^.].*)$"),
    "ios":
        re.compile(
            r"^(?P<addr>[0-9a-fA-F ]{8,16}) (?P<def>.) (?P<symbol>[^.].*)$"),
}

# Regex that matches the name of an object file in an archive, when
# output via "ar t" on the file.
RE_OBJECT_FILE_PLATFORM = {
    "windows": re.compile(r"^.*\.(o(bj)?|res)$"),
    "linux": re.compile(r"^.*\.o$"),
    "android": re.compile(r"^.*\.o$"),
    "darwin": re.compile(r"^.*\.o$"),
    "ios": re.compile(r"^.*\.o$"),
}

# On Windows, when renaming symbols, rename an additional copy of the symbol
# with this prefix added. For example, if you rename hello_world to
# new_hello_world, also add a rule to rename __imp_hello_world to
# __imp_new_hello_world.
_additional_symbol_prefixes = {
    # "windows": ["__imp_"]
}

# If a binutils tool returns a "file format is ambiguous" error,
# prefer matching formats that begin with the given prefix (depending
# on the platform). It will select the first format that starts with the
# given prefix. (A blank prefix just means use the first format no
# matter what.)
BINUTILS_PREFERRED_FORMAT_PREFIX_IF_AMBIGUOUS = {
    "windows": "pe-",
    "linux": "",
    "android": "",
    "darwin": "",
    "ios": "",
}

def read_symbols_from_archive(archive_file):
  """Read the symbols defined in a library archive.

  Args:
    archive_file: Library archive file to read symbols from.
  Returns:
    Tuple containing two entries: a set of symbols defined in the archive, and a
    set of ALL symbols (including external symbols) in the archive. C++ symbols
    are not demangled in either..
  """
  errors = []
  raw_output = run_binutils_command([FLAGS.binutils_nm_cmd, archive_file],
                                    errors, True)
  all_symbols = set()
  defined_symbols = set()
  for line in raw_output:
    m = RE_NM_SYMBOLS_PLATFORM[FLAGS.platform].match(line)
    if m:
      symbol = m.group("symbol")
      if is_ignored_symbol(symbol):
        continue

      all_symbols.add(symbol)

      addr = m.group("addr")
      if addr.isalnum():
        defined_symbols.add(symbol)
  return (defined_symbols, all_symbols)


def symbol_includes_top_level_cpp_namespace(cpp_symbol, namespace):
  """Returns true if the C++ symbol contains the namespace in it.

  This means the symbol is within the namespace, or the namespace as
  an argument type, return type, template type, etc.

  If FLAGS.strict_cpp == True, this will only return true if the namespace
  is at the top level of the symbol.

  Args:
    cpp_symbol: C++ symbol to check.
    namespace: Namespace to look for in the C++ symbol.
  Returns:
    True if the symbol includes the C++ namespace at the top level (or anywhere,
    if FLAGS.strict_cpp == False), False otherwise.
  """
  # Early out if the namespace isn't in the mangled symbol.
  if namespace not in cpp_symbol:
    return False
  if not FLAGS.strict_cpp:
    # If we aren't being fully strict about C++ symbol renaming,
    # we can use this placeholder method.
    if FLAGS.platform == "windows" and re.search(r"[^a-z_]%s@@" % namespace, cpp_symbol):
      return True
    elif (FLAGS.platform != "windows" and
          ("%d%s" % (len(namespace), namespace)) in cpp_symbol):
      return True
    else:
      return False
  # Since we are being strict about C++ symbols, we need to ensure that
  # the symbol is really within the namespace, so demangle it first.
  demangled = demangle_symbol(cpp_symbol)
  # Check if the demangled symbol starts with "namespace::".
  if demangled.startswith(namespace + "::"):
    return True
  # Or, check if the demangled symbol has "namespace::" preceded by a non-
  # alphanumeric character. This avoids a false positive on "notmynamespace::".
  # Also don't allow a namespace :: right before the name.
  regex = re.compile("[^0-9a-zA-Z_:]%s::" % namespace)
  if re.search(regex, demangled):
    return True

  return False

# Regex for stripping the prefix from Windows symbols.
# Strip $pdata$, $pdata$0$, $pdata$1$, etc, and same with $unwind$ and $chain$.
RE_WINDOWS_PREFIX = re.compile(
    r"^(?P<prefix>\$(unwind|pdata|chain)\$([0-9]+\$)?)(?P<remainder>.*)$")


def split_symbol(symbol):
  """Split a symbol into a prefix (per platform) and remainder of the symbol.

  Args:
    symbol: Symbol to split.
  Returns:
    Tuple of (prefix, remainder). If no prefix was found, this will
  be ("", symbol).
  """
  # On Windows, when renaming C symbols, strip this prefixes from symbols,
  # add the prefix, then add the prefix back. For example, if you are
  # renaming $pdata$hello_world, the new name would be $pdata$new_hello_world.
  if FLAGS.platform == "windows":
    m = RE_WINDOWS_PREFIX.match(symbol)
    if m and m.group("prefix") and m.group("remainder"):
      return (m.group("prefix"), m.group("remainder"))
    else:
      return ("", symbol)
  elif FLAGS.platform == "darwin" or FLAGS.platform == "ios":
    # On Mach-O platforms, remove leading underscore.
    if symbol.startswith("_"):
      return ("_", symbol[1:])
    else:
      return ("", symbol)
  else:
    return ("", symbol)


def rename_symbol(symbol):
  """Rename the given symbol.

    If it is a C symbol, prepend FLAGS.rename_string to the symbol, but
    account for the symbol possibly having a prefix via split_symbol().

    If it is a C++ symbol, prepend FLAGS.rename_string to all instances of the
    given namespace.

  Args:
    symbol: C or C++ symbol to rename.
  Returns:
    Dictionary, keys = old symbols, values = renamed symbols.
  """
  new_renames = {}
  if is_cpp_symbol(symbol):
    # Scan through the symbol looking for the namespace name, then modify it.
    new_symbol = symbol
    if FLAGS.platform in ["linux", "android", "darwin", "ios"]:
      for ns in FLAGS.hide_cpp_namespaces:
        if symbol_includes_top_level_cpp_namespace(symbol, ns):
          # Linux and Darwin: To rename "namespace" to "prefixnamespace",
          # change all instances of "9namespace" to "15prefixnamespace".
          # (the number is the length of the namespace name)
          # See https://itanium-cxx-abi.github.io/cxx-abi/abi.html#mangling
          new_ns = FLAGS.rename_string + ns
          new_symbol = re.sub("(?<=[^0-9])%d%s" % (len(ns), ns),
                              "%d%s" % (len(new_ns), new_ns), new_symbol)
      new_renames[symbol] = new_symbol
    elif FLAGS.platform == "windows":
      for ns in FLAGS.hide_cpp_namespaces:
        if symbol_includes_top_level_cpp_namespace(symbol, ns):
          # Windows: To rename "namespace" to "prefixnamespace",
          # change all instances of "[^a-z_]namespace@@" to "[^a-z]prefixnamespace@@",
          # See https://msdn.microsoft.com/en-us/library/56h2zst2.aspx
          new_ns = FLAGS.rename_string + ns
          new_symbol = re.sub(r"(?<=[^a-z_])%s@@" % ns, r"%s@@" % new_ns, new_symbol)
      new_renames[symbol] = new_symbol
  else:
    if is_ignored_symbol(symbol):
      return new_renames
    # C symbol. Just split, rename, and re-join.
    (prefix, remainder) = split_symbol(symbol)
    new_symbol = prefix + FLAGS.rename_string + remainder
    new_renames[symbol] = new_symbol
    for added_prefix in _additional_symbol_prefixes.get(FLAGS.platform, []):
      new_renames[added_prefix + symbol] = new_renames[symbol]

  return new_renames


def create_symbol_redefinition_file(rename_symbols):
  """Create a helper file that will be used to redefine symbols.

  Args:
    rename_symbols: Dictionary of symbols to rename.
  Returns:
    NamedTemporaryFile object containing the helper data for redefining symbols,
    or None if there are no symbols to rename.
  """
  if not rename_symbols:
    return None
  # Write the symbol redefinition file. It will be cleaned up when the program
  # exits.
  redefinition_file = tempfile.NamedTemporaryFile()
  redefinition_data = open(redefinition_file.name, "w")
  any_written = False
  for key, val in rename_symbols.items():
    if key != val:
      any_written = True
      redefinition_data.write("%s %s\n" % (key, val))
  redefinition_data.close()
  return redefinition_file if any_written else None


# COFF header constants used by _sanitize_coff_drectve().
_COFF_BIGOBJ_CLSID = bytes.fromhex("c7a1bad1eebaa94baf20faf66aa4dcb8")
_COFF_KNOWN_MACHINES = frozenset((
    0x014C,  # IMAGE_FILE_MACHINE_I386
    0x01C4,  # IMAGE_FILE_MACHINE_ARMNT
    0x8664,  # IMAGE_FILE_MACHINE_AMD64
    0xA641,  # IMAGE_FILE_MACHINE_ARM64EC
    0xAA64,  # IMAGE_FILE_MACHINE_ARM64
))
_IMAGE_SCN_LNK_INFO = 0x00000200
_IMAGE_SCN_LNK_REMOVE = 0x00000800
_IMAGE_SCN_ALIGN_MASK = 0x00F00000


def _tokenize_drectve(text):
  """Split a Windows COFF .drectve section string into linker flag tokens."""
  tokens = []
  current = []
  in_quotes = False
  for ch in text:
    if ch == '"':
      in_quotes = not in_quotes
      current.append(ch)
    elif ch.isspace() and not in_quotes:
      if current:
        tokens.append("".join(current))
        current = []
    else:
      current.append(ch)
  if current:
    tokens.append("".join(current))
  return tokens


def _extract_safe_alternatenames(raw_bytes, renamed_symbols):
  """Extract /alternatename:LHS=RHS directives whose symbols were not renamed."""
  text = raw_bytes.decode("utf-8-sig", errors="replace").replace("\x00", " ")
  kept = []
  seen = set()
  for token in _tokenize_drectve(text):
    if len(token) >= 2 and token[0] == '"' and token[-1] == '"':
      token = token[1:-1]
    if token[:15].lower() not in ("/alternatename:", "-alternatename:"):
      continue
    arg = token[15:]
    if len(arg) >= 2 and arg[0] == '"' and arg[-1] == '"':
      arg = arg[1:-1]
    lhs, sep, rhs = arg.partition("=")
    if not sep or not lhs or not rhs:
      continue
    if any(ch.isspace() or ch == '"' for ch in lhs + rhs):
      continue
    if lhs in renamed_symbols or rhs in renamed_symbols:
      continue
    directive = "/alternatename:%s=%s" % (lhs, rhs)
    try:
      directive.encode("ascii")
    except UnicodeEncodeError:
      continue
    if directive not in seen:
      seen.add(directive)
      kept.append(directive)
  return kept


def _sanitize_coff_drectve(obj_path, renamed_symbols):
  """Preserve safe /alternatename: directives in a Windows COFF .drectve section.

  After objcopy disables .drectve (clearing IMAGE_SCN_LNK_INFO so link.exe
  ignores pre-rename /INCLUDE:, /EXPORT:, /DEFAULTLIB:, and /FAILIFMISMATCH:
  directives), CRT headers such as Windows SDK 10.0.26100+ <wchar.h> lose their
  /alternatename:_Avx2WmemEnabled=_Avx2WmemEnabledWeakValue fallback, causing
  LNK2001 when linking against older Windows SDKs.

  If .drectve contains any /alternatename: directives whose symbols were not
  renamed, overwrite .drectve in-place (preserving exact section size, file
  offsets, and COFF symbol table indices for x86 SafeSEH .sxdata) with only
  those directives padded with spaces, and restore IMAGE_SCN_LNK_INFO |
  IMAGE_SCN_LNK_REMOVE on the section header.

  Args:
    obj_path: Path to the COFF object file to update in-place.
    renamed_symbols: Set of original symbol names that were renamed.
  Returns:
    True if any .drectve section was updated, False otherwise.
  """
  file_size = os.path.getsize(obj_path)
  if file_size < 20:
    return False
  with open(obj_path, "r+b") as f:
    header = f.read(56)
    sig1, sig2, version = struct.unpack_from("<HHH", header, 0)
    if (len(header) >= 56 and sig1 == 0 and sig2 == 0xFFFF and version >= 2
        and header[12:28] == _COFF_BIGOBJ_CLSID):
      num_sections = struct.unpack_from("<I", header, 44)[0]
      sec_table_offset = 56
    elif sig1 in _COFF_KNOWN_MACHINES:
      _, num_sections, _, _, _, opt_hdr_size, _ = struct.unpack_from(
          "<HHIIIHH", header, 0)
      sec_table_offset = 20 + opt_hdr_size
    else:
      return False

    sec_table_size = num_sections * 40
    if sec_table_offset + sec_table_size > file_size:
      return False

    f.seek(sec_table_offset)
    sec_table = f.read(sec_table_size)
    modified = False
    for i in range(num_sections):
      hdr_off = i * 40
      if sec_table[hdr_off:hdr_off + 8] != b".drectve":
        continue
      raw_size, raw_ptr = struct.unpack_from("<II", sec_table, hdr_off + 16)
      old_chars = struct.unpack_from("<I", sec_table, hdr_off + 36)[0]
      if raw_size == 0 or raw_ptr == 0 or raw_ptr + raw_size > file_size:
        continue
      f.seek(raw_ptr)
      raw_bytes = f.read(raw_size)
      kept = _extract_safe_alternatenames(raw_bytes, renamed_symbols)
      if not kept:
        continue
      new_bytes = " ".join(kept).encode("ascii")
      if len(new_bytes) > raw_size:
        continue
      padded = new_bytes + b" " * (raw_size - len(new_bytes))
      f.seek(raw_ptr)
      f.write(padded)
      new_chars = ((old_chars & _IMAGE_SCN_ALIGN_MASK)
                   | _IMAGE_SCN_LNK_INFO
                   | _IMAGE_SCN_LNK_REMOVE)
      f.seek(sec_table_offset + hdr_off + 36)
      f.write(struct.pack("<I", new_chars))
      modified = True
  return modified


def _read_renamed_symbols_from_file(redefinition_file):
  """Read the set of original symbol names from an objcopy redefinition file."""
  if not redefinition_file or not os.path.isfile(redefinition_file):
    return frozenset()
  renamed = set()
  with open(redefinition_file, "r") as f:
    for line in f:
      parts = line.split()
      if len(parts) >= 2 and parts[0] != parts[1]:
        renamed.add(parts[0])
  return frozenset(renamed)


def move_object_file(src_obj_file, dest_obj_file, redefinition_file=None,
                     renamed_symbols=None):
  """Move an object file from src to dest, renaming symbols as requested.

  Args:
    src_obj_file: Object file to move from.
    dest_obj_file: Object file to move to.
    redefinition_file: Filename to use for redefining symbols.
    renamed_symbols: Optional set of original symbol names being renamed.
  Returns:
    Blank list on success, error text list on failure.
  """
  if not redefinition_file and not FLAGS.strip_debug:
    # If nothing to rename and no debug symbols to strip, just rename the file.
    os.rename(src_obj_file, dest_obj_file)
    return []

  # Remove the output file if it already exists.
  if os.path.isfile(dest_obj_file):
    os.unlink(dest_obj_file)
  errors = []
  output = run_binutils_command(
      [FLAGS.binutils_objcopy_cmd] +
      (["--strip-debug"] if FLAGS.strip_debug else []) +
      # On Windows, remove .pdata (unwind info referencing renamed symbols;
      # x64/ARM64 only) and clear IMAGE_SCN_LNK_INFO on .drectve (linker
      # directives such as /INCLUDE: and /EXPORT: that embed pre-rename symbol
      # names in plain text) via --set-section-flags instead of removing the
      # section. Removing .drectve with llvm-objcopy deletes its COFF symbol
      # table entries and renumbers subsequent symbols without updating the raw
      # symbol table indices inside x86 .sxdata (SafeSEH) sections, causing MSVC
      # link.exe to fail with LNK1279. Setting .drectve to
      # contents,readonly,noload sets IMAGE_SCN_LNK_REMOVE and clears
      # IMAGE_SCN_LNK_INFO (matching GNU objcopy's behavior) while leaving COFF
      # symbol table indices intact. Safe /alternatename: directives (such as
      # UCRT's _Avx2WmemEnabled fallback) are then restored in-place below.
      (["--remove-section", ".pdata",
        "--set-section-flags=.drectve=contents,readonly,noload"]
       if FLAGS.platform == "windows" else []) +
      (["--redefine-syms=%s" % redefinition_file]
       if redefinition_file else []) +
      [src_obj_file, dest_obj_file], errors, True)

  # If we created the output file, remove the input file.
  if os.path.isfile(dest_obj_file):
    if FLAGS.platform == "windows":
      if renamed_symbols is None:
        renamed_symbols = _read_renamed_symbols_from_file(redefinition_file)
      _sanitize_coff_drectve(dest_obj_file, renamed_symbols)
    os.unlink(src_obj_file)
  else:
    logging.error("Failed to create '%s':", dest_obj_file)
    logging.error("\n".join(errors))
  return output


class Error(Exception):
  """Exception raised by methods in this module."""
  pass


def run_binutils_command(cmdline, error_output=None, ignore_errors=False):
  """Run the given binutils command and return its output as a list of lines.

  This is a wrapper for run_command(), which will capture an expected class of
  error message ("ambiguous file format") and re-run the command with a
  specified target file format. It otherwise acts the same as run_command.

  Args:
    cmdline: List of command line arguments; cmdline[0] is the command.
    error_output: Optional list to add the command's stderr text lines to.
    ignore_errors: If true, does not fatally log errors if the process returns
    non-zero.
  Returns:
    A list of lines of text of the command's stdout.
  """
  global binutils_force_target_format
  if cmdline[0] == FLAGS.binutils_objcopy_cmd and FLAGS.binutils_objcopy_is_llvm:
    # llvm-objcopy autodetects the input format (including COFF bigobj) and
    # writes the output in the same format. It doesn't understand GNU BFD
    # target names such as "pe-x86-64", so never pass --target to it, and don't
    # attempt the GNU-specific "ambiguous format" retry logic below.
    return run_command(cmdline, error_output, ignore_errors)
  if binutils_force_target_format:
    # Once we've had to force the format once, assume all subsequent
    # files use the same format. Also we will need to explicitly specify this
    # format when creating an archive with "ar".
    # If we've never had to force a format, let binutils autodetect.
    # Also, we can force a separate input and output target for objcopy, splitting on comma.
    target_list = binutils_force_target_format.split(",")
    if cmdline[0] == FLAGS.binutils_objcopy_cmd and len(target_list) > 1:
      target_params = ["--input-target=%s" % target_list[0], "--output-target=%s" % target_list[1]]
    else:
      target_params = ["--target=%s" % target_list[0]]
    output = run_command([cmdline[0]] + target_params + cmdline[1:],
                         error_output, ignore_errors)
  else:
    # Otherwise, if we've never had to force a format, use the default.
    output = run_command(cmdline, error_output, True)
  if error_output and not output:
    # There are some expected errors: "Bad value" or "File format is ambiguous".
    #
    # For some reason, when working with a MIPS file, the autodetected target
    # causes an output of "Bad value". When this happens, we need to re-run
    # the command and force a binary format of "elf32-little" or "elf64-little",
    # depending on whether the file is 32-bit or 64-bit.
    #
    # Line 0: filename.o: Bad value
    if not binutils_force_target_format and error_output and "Bad value" in error_output[0]:
      # Workaround for MIPS, force elf32-little and/or elf64-little.
      error_output = []
      logging.debug("Bad value when running %s %s",
                    os.path.basename(cmdline[0]), " ".join(cmdline[1:]))
      logging.debug("Retrying with --target=elf32-little")
      output = run_command([cmdline[0]] + ["--target=elf32-little"] +
                           cmdline[1:], error_output, True)
      binutils_force_target_format='elf32-little'
      if error_output:
        # Oops, it wasn't 32-bit, try 64-bit instead.
        error_output = []
        logging.debug("Retrying with --target=elf64-little")
        output = run_command([cmdline[0]] + ["--target=elf64-little"] +
                             cmdline[1:], error_output, ignore_errors)
        binutils_force_target_format='elf64-little'
    # In other cases, we sometimes get an expected error about ambiguous file
    # format, which also includes a list of matching formats:
    #
    # Line 0: filename.o: File format is ambiguous
    # Line 1: Matching formats: format1 format2 [...]
    #
    # If this occurs, we will run the command again, passing in the
    # target format that we believe we should use instead.
    elif not binutils_force_target_format and (len(error_output) >= 2 and
          "ile format is ambiguous" in error_output[0]):
      m = re.search("Matching formats: (.+)", error_output[1])
      if m:
        all_formats = m.group(1).split(" ")
        preferred_formats = [
          fmt
          for fmt
          in all_formats
          if fmt.startswith(
              BINUTILS_PREFERRED_FORMAT_PREFIX_IF_AMBIGUOUS[FLAGS.platform])
        ]
        # Or if for some reason none was found, just take the default (first).
        binutils_force_target_format=(preferred_formats[0]
                                      if len(preferred_formats) > 0
                                      else all_formats[0])
        error_output = []
        logging.debug("Ambiguous file format when running %s %s (%s)",
                      os.path.basename(cmdline[0]), " ".join(cmdline[1:]), ", ".join(all_formats))
        logging.debug("Retrying with --target=%s", binutils_force_target_format)
        output = run_command([cmdline[0]] + ["--target=%s" % binutils_force_target_format] + cmdline[1:],
                             error_output, ignore_errors)
    if error_output and not ignore_errors:
      # If we failed any other way, or if the second run failed, bail.
      logging.fatal("Error running binutils command: %s %s\n%s",
                    os.path.basename(cmdline[0]), " ".join(cmdline[1:]),
                    "\n".join(error_output))
  return output


def run_command(cmdline, error_output=None, ignore_errors=False):
  """Run the given command line and return its output as a list of lines.

  Args:
    cmdline: List of command line arguments; cmdline[0] is the command.
    error_output: Optional list to add the command's stderr text lines to.
    ignore_errors: If true, does not log errors if the process returns non-zero.
  Returns:
    A list of lines of text of the command's stdout.
  """
  child = subprocess.Popen(
      cmdline, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
  (output, error) = child.communicate()
  if child.returncode != 0 and not ignore_errors:
    logging.warning("Subprocess returned non-zero value (%d)", child.returncode)
    logging.warning("Command-line: %s", " ".join(cmdline))
    if output:
      logging.warning("Standard output: %s", output)
    if error:
      logging.warning("Standard error: %s", error)
  if error_output is not None:
    error_output.extend(error.decode(DEFAULT_ENCODING).splitlines())
  return output.decode(DEFAULT_ENCODING).splitlines()


def add_abspath(command):
  """Returns the absolute path to the command, if a path is specified at all.

  Args:
    command: Command to get the full path of. If it does not contain a "/", it's
    considered to be in the PATH.
  Returns:
    The original string (if it doesn't contain a "/"), or the absolute path to
    the command.
  """
  return command if "/" not in command else os.path.abspath(command)

# Cache that will be saved between runs if --cache is specified.
_cache = {}

# List of NamedTemporaryFile objects to keep open until we finish running.
# These will be deleted on program exit.
_tempfiles = []


def init_cache():
  """Initialize the cache, loading from FLAGS.cache or creating a new one."""
  if FLAGS.cache and os.path.isfile(
      FLAGS.cache) and os.path.getsize(FLAGS.cache) > 0:
    # If a data cache was specified, load it now.
    with open(FLAGS.cache, "rb") as handle:
      fcntl.lockf(handle, fcntl.LOCK_SH)  # For reading, shared lock is OK.
      _cache.update(pickle.load(handle))
      fcntl.lockf(handle, fcntl.LOCK_UN)
  else:
    # Set up a default cache dictionary.
    # _cache["symbols"] is indexed by abspath of library file
    # _cache["demangle"] is indexed by platform, then by symbol
    _cache.update({"symbols": {}, "demangle": {}})
  if FLAGS.platform not in _cache["demangle"]:
    _cache["demangle"][FLAGS.platform] = {}
  # _cache["namespaces"] is indexed by a key describing the libraries scanned
  # (see namespaces_cache_key), and holds the namespaces found to hide.
  _cache.setdefault("namespaces", {})
  # _cache["cpp_renames"] is indexed by a key describing the namespaces being
  # hidden (see cpp_renames_cache_key), then by C++ symbol, and holds the
  # renamed symbol.
  _cache.setdefault("cpp_renames", {})


def namespaces_cache_key(library_paths):
  """Key for caching the results of add_automatic_namespaces.

  Within a single run of package.sh, the symbols in each library file are
  cached by path, so the same set of libraries always produces the same set of
  namespaces.

  Args:
    library_paths: Paths of all of the libraries being scanned.
  Returns:
    Hashable key.
  """
  return (FLAGS.platform,
          tuple(sorted(set(os.path.abspath(p) for p in library_paths))),
          tuple(sorted(FLAGS.ignore_cpp_namespaces)),
          tuple(sorted(FLAGS.hide_cpp_namespaces)))


def cpp_renames_cache_key():
  """Key for caching the results of rename_symbol for C++ symbols.

  rename_symbol's result for a C++ symbol depends only on the symbol itself
  and the settings below, so it can be shared between runs of this script.

  Returns:
    Hashable key.
  """
  return (FLAGS.platform, FLAGS.rename_string, FLAGS.strict_cpp,
          tuple(sorted(FLAGS.hide_cpp_namespaces)))


def shutdown_cache():
  """If FLAGS.cache is set, write the cache data to disk."""
  if FLAGS.cache:
    if os.path.isfile(FLAGS.cache):
      os.unlink(FLAGS.cache)
    with open(FLAGS.cache, "wb") as handle:
      fcntl.lockf(handle, fcntl.LOCK_EX)  # For writing, need exclusive lock.
      pickle.dump(_cache, handle, protocol=pickle.HIGHEST_PROTOCOL)
      fcntl.lockf(handle, fcntl.LOCK_UN)


def get_archive_symbols(archive_file):
  """Get the symbols in an archive, using the cache if possible.

  Args:
    archive_file: Library archive file to read symbols from.
  Returns:
    Tuple of (defined_symbols, all_symbols), as per read_symbols_from_archive.
  """
  global _symbol_cache_misses
  key = os.path.abspath(archive_file)
  if key not in _cache["symbols"]:
    _symbol_cache_misses += 1
    _cache["symbols"][key] = read_symbols_from_archive(archive_file)
  return _cache["symbols"][key]


# Number of archives whose symbols weren't already in the cache.
_symbol_cache_misses = 0


class PhaseTimer(object):
  """Measures and logs how long each phase of merging takes.

  Every log line is tagged with the output library name, since package.sh runs
  several instances of this script in parallel and their output interleaves.
  """

  def __init__(self, label, enabled):
    self.label = label
    self.enabled = enabled
    self.start_time = time.monotonic()
    self.totals = {}  # Phase name -> total seconds. Preserves insertion order.

  def log(self, message, *args):
    if self.enabled:
      logging.info("[timing %s] " + message, self.label, *args)

  @contextlib.contextmanager
  def phase(self, name, log=True):
    """Context manager that times a phase, adding it to the totals.

    Args:
      name: Name of the phase.
      log: If True, log the time for this phase when it finishes. Set this to
        False for phases that run many times; they are still included in the
        summary.
    """
    start = time.monotonic()
    try:
      yield
    finally:
      elapsed = time.monotonic() - start
      self.totals[name] = self.totals.get(name, 0.0) + elapsed
      if log:
        self.log("%s: %.1fs", name, elapsed)

  def log_summary(self):
    total = time.monotonic() - self.start_time
    self.log("TOTAL %.1fs | %s", total, ", ".join(
        "%s %.1fs" % (name, secs) for (name, secs) in self.totals.items()))


def get_unique_object_filename(lib_name_hash, obj_file):
  """Get a unique (and not too long) name for an object file in an archive.

  Args:
    lib_name_hash: Hash of the name of the archive containing the object file.
    obj_file: Name of the object file within the archive.
  Returns:
    New object filename, of 255 characters or less.
  """
  new_obj_file = "%s_%s" % (lib_name_hash, obj_file)
  if len(new_obj_file) > 255:
    # Filename is above the limit, hash the first N characters to bring
    # the length down to 255 or less.
    # Hashes are 32 characters plus an underscore.
    # If len = 256 hash the first 34 chars.
    # If len = 257 hash the first 35 chars.
    split = len(new_obj_file) - (255 - 32 - 1)
    new_obj_file = "%s_%s" % (hashlib.md5(
        new_obj_file[:split].encode(DEFAULT_ENCODING)).hexdigest(),
                              new_obj_file[split:])
  return new_obj_file


def move_object_files(obj_file_moves, redefinition_file, jobs,
                      renamed_symbols=None):
  """Move (and rename symbols in) a list of object files, in parallel.

  Each object file is processed by a separate objcopy process, so we use a
  thread pool to keep several objcopy processes running at once.

  Args:
    obj_file_moves: List of (src_obj_file, dest_obj_file) tuples.
    redefinition_file: Filename to use for redefining symbols, or None.
    jobs: Maximum number of objcopy processes to run at once.
    renamed_symbols: Optional set of original symbol names being renamed.
  """
  if not obj_file_moves:
    return
  # Process the first object file on its own. If binutils needs to autodetect
  # the target format, run_binutils_command() will set the global
  # binutils_force_target_format during this call, which all subsequent
  # (parallel) calls will then use.
  move_object_file(obj_file_moves[0][0], obj_file_moves[0][1],
                   redefinition_file, renamed_symbols=renamed_symbols)
  remaining = obj_file_moves[1:]
  if jobs <= 1 or len(remaining) <= 1:
    for (src, dest) in remaining:
      move_object_file(src, dest, redefinition_file,
                       renamed_symbols=renamed_symbols)
    return
  with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as executor:
    futures = [
        executor.submit(move_object_file, src, dest, redefinition_file,
                        renamed_symbols)
        for (src, dest) in remaining
    ]
    for future in concurrent.futures.as_completed(futures):
      future.result()  # Re-raise any exception from the worker thread.


def main(argv):
  global binutils_force_target_format
  binutils_force_target_format = FLAGS.force_binutils_target
  try:
    working_root = None
    input_paths = []
    for filename in argv[1:]:
      input_paths.append([filename, os.path.abspath(filename)])
    if not input_paths:
      logging.fatal("No input files specified")
    output_path = os.path.abspath(FLAGS.output)
    additional_input_paths = []
    for filename in FLAGS.scan_libs:
      additional_input_paths.append([filename, os.path.abspath(filename)])

    # Create the working directory.
    working_root = tempfile.mkdtemp(suffix="merge")
    if not working_root:
      raise Error("Couldn't create temp directory")

    # Add absolute paths to these commands if they specify any directory.
    FLAGS.binutils_ar_cmd = add_abspath(FLAGS.binutils_ar_cmd)
    FLAGS.binutils_nm_cmd = add_abspath(FLAGS.binutils_nm_cmd)
    FLAGS.binutils_objcopy_cmd = add_abspath(FLAGS.binutils_objcopy_cmd)
    FLAGS.demangle_cmds = [add_abspath(c) for c in FLAGS.demangle_cmds]
    FLAGS.cache = (os.path.abspath(FLAGS.cache) if FLAGS.cache else None)
    if FLAGS.binutils_objcopy_is_llvm is None:
      FLAGS.binutils_objcopy_is_llvm = (
          "llvm-objcopy" in os.path.basename(FLAGS.binutils_objcopy_cmd))
    jobs = FLAGS.jobs if FLAGS.jobs > 0 else (os.cpu_count() or 1)
    timer = PhaseTimer(os.path.basename(output_path), FLAGS.log_timing)
    timer.log("Merging %d input libraries (%d scan libraries) with %d jobs",
              len(input_paths), len(additional_input_paths), jobs)

    with timer.phase("load cache"):
      init_cache()
    timer.log("Cache contains symbols for %d libraries and %d demangled "
              "symbols", len(_cache["symbols"]),
              len(_cache["demangle"][FLAGS.platform]))

    # Scan through subset of libs in FLAGS.hide_c_symbols to find C symbols to
    # rename.
    rename_symbols = {}
    with timer.phase("scan C symbols"):
      for libfile_and_regex in FLAGS.hide_c_symbols:
        if ':' not in libfile_and_regex:
          libfile_and_regex += ':.'
        [libfile, regex] = libfile_and_regex.split(":", 1)
        logging.debug("Scanning for C symbols in %s", libfile)
        regex_compiled = re.compile(regex)
        (defined_symbols, all_symbols) = get_archive_symbols(libfile)
        for symbol in defined_symbols:
          # For C symbols, only use them if they are defined.
          if (not is_cpp_symbol(symbol)) and regex_compiled.match(symbol):
            rename_symbols.update(rename_symbol(symbol))
    timer.log("Found %d C symbols to rename in %d libraries",
              len(rename_symbols), len(FLAGS.hide_c_symbols))

    os.chdir(working_root)

    if FLAGS.hide_cpp_namespaces or FLAGS.auto_hide_cpp_namespaces:
      init_demanglers()
      # Scan through all input libraries for C++ symbols matching any of the
      # hide_cpp_namespaces.
      cpp_symbols = set()
      all_defined_symbols = set()
      with timer.phase("scan C++ symbols"):
        for input_path in input_paths + additional_input_paths:
          logging.debug("Scanning for C++ symbols in %s", input_path[1])
          (defined_symbols, all_symbols) = get_archive_symbols(input_path[1])
          cpp_symbols.update(all_symbols
                             if FLAGS.rename_external_cpp_symbols
                             else defined_symbols)
          all_defined_symbols.update(defined_symbols)
      timer.log("Scanned %d libraries (%d not cached): %d symbols, %d defined",
                len(input_paths) + len(additional_input_paths),
                _symbol_cache_misses, len(cpp_symbols),
                len(all_defined_symbols))

      # If we are set to scan for namespaces, do that now.
      if FLAGS.auto_hide_cpp_namespaces:
        # Every product's merge (run by package.sh) scans the same set of
        # libraries, so the namespaces found are the same each time. Compute
        # them once and share them via the cache.
        ns_key = namespaces_cache_key(
            [p[1] for p in input_paths + additional_input_paths])
        cached_namespaces = _cache["namespaces"].get(ns_key)
        demangle_misses_before = _demangle_cache_misses
        with timer.phase("find namespaces"):
          if cached_namespaces is not None:
            FLAGS.hide_cpp_namespaces = list(cached_namespaces)
          else:
            add_automatic_namespaces(all_defined_symbols)
            _cache["namespaces"][ns_key] = list(FLAGS.hide_cpp_namespaces)
        timer.log("Found %d namespaces to hide (%s, %d symbols demangled)",
                  len(FLAGS.hide_cpp_namespaces),
                  "cached" if cached_namespaces is not None else "not cached",
                  _demangle_cache_misses - demangle_misses_before)

      # Likewise, renaming the C++ symbols is the same for every product,
      # so cache the renamed symbols. Checking each symbol against every
      # namespace is slow (minutes for a Windows Debug build).
      cached_renames = _cache["cpp_renames"].setdefault(
          cpp_renames_cache_key(), {})
      demangle_misses_before = _demangle_cache_misses
      num_cpp_symbols = 0
      num_renames_cached = 0
      with timer.phase("compute C++ renames"):
        for symbol in cpp_symbols:
          if is_cpp_symbol(symbol):
            num_cpp_symbols += 1
            new_symbol = cached_renames.get(symbol)
            if new_symbol is not None:
              num_renames_cached += 1
              rename_symbols[symbol] = new_symbol
            else:
              new_renames = rename_symbol(symbol)
              rename_symbols.update(new_renames)
              if symbol in new_renames:
                cached_renames[symbol] = new_renames[symbol]
      timer.log("Checked %d C++ symbols against %d namespaces "
                "(%d cached, %d symbols demangled); %d total symbols to "
                "rename", num_cpp_symbols, len(FLAGS.hide_cpp_namespaces),
                num_renames_cached,
                _demangle_cache_misses - demangle_misses_before,
                len(rename_symbols))
      shutdown_demanglers()

    logging.debug("Found %d symbols to rename", len(rename_symbols))
    # Use the full set of renamed symbols across all archives when sanitizing
    # COFF .drectve /alternatename: directives so cross-archive renamed symbols
    # referenced only as plain text in .drectve are still rejected.
    all_renamed_symbols = frozenset(
        old for old, new in rename_symbols.items() if old != new)
    if not FLAGS.filter_renames_per_archive:
      # Use a single redefinition file for all input archives.
      logging.debug("Creating symbol redefinition file for %d symbols",
                    len(rename_symbols))
      symbol_redefinition_file = create_symbol_redefinition_file(rename_symbols)

    # List of all object files, which will be renamed to have unique names.
    all_obj_files = []
    total_renames_passed = 0
    for input_path in input_paths:
      logging.debug("Checking input archive %s", input_path[1])
      archive_start = time.monotonic()
      archive_name = os.path.basename(input_path[0])
      if FLAGS.filter_renames_per_archive:
        # objcopy's cost scales with the number of symbol redefinitions it is
        # given, and the full list of renames (from all input libraries, scan
        # libraries, and hidden libraries) is often far larger than what any
        # single archive uses. Only pass along the renames for symbols that
        # actually appear in this archive.
        with timer.phase("filter renames", log=False):
          (_, archive_symbols) = get_archive_symbols(input_path[1])
          archive_renames = {old: rename_symbols[old] for old in archive_symbols
                             if old in rename_symbols}
          logging.debug(
              "Creating symbol redefinition file for %d of %d symbols",
              len(archive_renames), len(rename_symbols))
          symbol_redefinition_file = create_symbol_redefinition_file(
              archive_renames)
        num_renames = len(archive_renames)
      else:
        num_renames = len(rename_symbols)
      total_renames_passed += num_renames
      # Create a unique directory name from a hash of the input filename.
      lib_name_hash = hashlib.md5(
          input_path[0].encode(DEFAULT_ENCODING)).hexdigest()
      with timer.phase("rename members", log=False):
        (obj_file_list, errors) = list_objects_in_archive(input_path[1])
        if errors:
          logging.fatal("Error listing archive %s: %s", input_path[1], errors)

        # If any of the filenames in this archive contain a "/" or "\", we
        # need to replace them with "_".
        obj_file_renames = {}
        for obj_file in obj_file_list:
          if "/" in obj_file or "\\" in obj_file:
            # Extracting this will fail because it contains subdirectories.
            obj_file_bin = obj_file.encode(DEFAULT_ENCODING)
            new_obj_file_bin = re.sub(b"[^0-9a-zA-Z_.]", b"_", obj_file_bin)
            old_obj_regex_bin = re.sub(b"[^0-9a-zA-Z_.]", b".", obj_file_bin)
            obj_file_renames[old_obj_regex_bin] = new_obj_file_bin
        if obj_file_renames:
          # We renamed some object files within the .a file.
          input_path[1] = replace_strings_in_archive(input_path[1],
                                                     obj_file_renames)

      with timer.phase("extract archives", log=False):
        logging.debug("Extracting input archive %s", input_path[1])
        (obj_file_list, errors) = extract_archive(input_path[1])
        if errors:
          logging.fatal("Error extracting archive %s: %s", input_path[1],
                        errors)

      if symbol_redefinition_file:
        logging.debug("Redefining symbols in %d files", len(obj_file_list))

      # Move each .o file to its new name, renaming symbols if needed.
      obj_file_moves = [
          (obj_file, get_unique_object_filename(lib_name_hash, obj_file))
          for obj_file in obj_file_list
      ]
      with timer.phase("objcopy", log=False):
        move_object_files(obj_file_moves, symbol_redefinition_file.name
                          if symbol_redefinition_file else None, jobs,
                          renamed_symbols=all_renamed_symbols)
      all_obj_files.extend([dest for (_, dest) in obj_file_moves])
      archive_elapsed = time.monotonic() - archive_start
      if archive_elapsed >= FLAGS.log_timing_archive_threshold:
        timer.log("  %s: %.1fs (%d objects, %d renames%s)", archive_name,
                  archive_elapsed, len(obj_file_list), num_renames,
                  ", %d member names fixed" % len(obj_file_renames)
                  if obj_file_renames else "")

    timer.log("Processed %d objects from %d input libraries (%d renames "
              "passed to objcopy in total)", len(all_obj_files),
              len(input_paths), total_renames_passed)
    symbol_redefinition_file = None

    # Remove any existing output lib so we can create a new one from scratch.
    if os.path.isfile(output_path):
      os.remove(output_path)

    with timer.phase("create archive"):
      if (FLAGS.skip_creating_archives):
        output_path_dir = output_path + ".dir"
        logging.debug("Copying object files to %s", output_path_dir)
        if not os.path.exists(output_path_dir):
          os.makedirs(output_path_dir)
        for obj_file in all_obj_files:
          logging.debug("Copy %s to %s" % (obj_file, os.path.join(output_path_dir, os.path.basename(obj_file))))
          shutil.copyfile(obj_file, os.path.join(output_path_dir, os.path.basename(obj_file)))
      else:
        logging.debug("Creating output archive %s", output_path)
        create_archive(output_path, all_obj_files, input_path[1])

    with timer.phase("save cache"):
      shutdown_cache()
    timer.log_summary()

  except Exception as e:
    logging.error("Got error: %s", e)
    raise
  finally:
    if working_root:
      shutil.rmtree(working_root)

  return 0


if __name__ == "__main__":
  flags.mark_flag_as_required("output")
  flags.mark_flag_as_required("platform")
  app.run(main)
