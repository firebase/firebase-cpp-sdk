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

import os
import shutil
import subprocess
import sys
import tempfile
from unittest import mock
import merge_libraries
import warnings
from absl import flags
from absl import logging
from absl.testing import absltest

_TEST_FILE = os.path.abspath('merge_libraries_test_file.a')

FLAGS = flags.FLAGS

class MergeLibrariesTest(absltest.TestCase):
  """Verifies a subset of functionality of Blastdoor merge_libraries script."""
  def setUp(self):
    if not os.path.exists(_TEST_FILE):
      logging.info("Compiling merge_libraries_test_file.cc")
      subprocess.run(['g++', '-O2', '-std=c++11', '-c', 'scripts/merge_libraries_test_file.cc', '-o', 'test_file.o'])
      subprocess.run([FLAGS.binutils_ar_cmd, 'rcs', _TEST_FILE, 'test_file.o'])
      warnings.filterwarnings("ignore", category=ResourceWarning)

  def test_get_top_level_namespaces(self):
    """Verify that get_top_level_namespaces works."""
    test_symbols = {
        "namespace::function()": {"namespace"},
        "outer::inner::function()": {"outer"},
        "function(fparam::type)": {"fparam"},
        "templatefn<tparam::type>()": {"tparam"},
        "outer_ns::inner::templatefn<t2Param::type>(Fparam::type)": {
            "outer_ns", "t2Param", "Fparam"
        },
        "nswithclass::ClassName::ClassName()": {"nswithclass"},
        "onlydestructor::DestructorClass::~DestructorClass()": {"onlydestructor"},
        "topleveldestructor::~topleveldestructor()": {"topleveldestructor"},
        "rtti::RttiClass::`RTTI Class Hierarchy Descriptor'": {"rtti"},
        "toplevelrtti::`RTTI Class Hierarchy Descriptor'": {"toplevelrtti"},
        # Test some complicated grpc cases that required special handling.
        "public: virtual enum grpc_security_level __cdecl grpc_call_credentials::min_security_level(void) const": {
          "grpc_call_credentials"
        },
        "grpc_slice_malloc_large::{lambda(grpc_slice_refcount*)#1}::_FUN(grpc_slice_refcount*)": {
          "grpc_slice_malloc_large"
        },
        # Anonymous namespaces and Clang lambdas emitted after "::".
        "mldsa::(anonymous namespace)::scalar_add()": {"mldsa"},
        "mlkem::(anonymous namespace)::fips::kTestEntropy": {"mlkem"},
        "void mlkem::(anonymous namespace)::vector_add<3>(mlkem::(anonymous namespace)::vector<3>*)": {
          "mlkem"
        },
        "clang_ns::(lambda at file.cc:1:2)::operator()() const": {"clang_ns"},
        "int (PointerToMember::*)(int)": set(),
        # std and libstdc++ namespaces are used by get_top_level_namespaces but not by add_automatic_namespaces
        "std::dont_use_this<std::other_thing>()": {"std"},
        "std::vector<inside_std_template_param::class>()": { "std", "inside_std_template_param" },
        "__pstl::execution::v1::seq": {"__pstl"},
    }
    all_namespaces = set()
    for (symbol, namespaces) in test_symbols.items():
      self.assertEqual(
          merge_libraries.get_top_level_namespaces(set({symbol})),
          set(namespaces))
      # Gather all the namespaces for later.
      all_namespaces.update(namespaces)
    # Check that if we pass in all the symbols, we get all the namespaces.
    self.assertEqual(
        merge_libraries.get_top_level_namespaces(set(test_symbols.keys())),
        all_namespaces)

    # std:: and __pstl:: should not be added as automatic namespaces
    all_namespaces.remove("std")
    all_namespaces.remove("__pstl")
    self.assertIn("__pstl", merge_libraries.IMPLICIT_CPP_NAMESPACES_TO_IGNORE)
    prev_flag = FLAGS.hide_cpp_namespaces
    merge_libraries.add_automatic_namespaces(set(test_symbols.keys()))
    self.assertEqual(set(FLAGS.hide_cpp_namespaces), set(all_namespaces))
    FLAGS.hide_cpp_namespaces = prev_flag

  def test_demanglers(self):
    """Verify that Demangler works in both streaming and non-streaming mode."""

    merge_libraries.FLAGS.streaming_demanglers = False
    demangler_list = merge_libraries.init_demanglers()
    for demangler in demangler_list:
      logging.info("Testing %s", os.path.basename(demangler.cmdline[0]))
      self.assertEqual(
          demangler.demangle("regular_c_symbol_nonstreaming"),
          "regular_c_symbol_nonstreaming")
      self.assertEqual(
          demangler.demangle("_ZN12my_namespace19MyClassNonStreamingC2Ev"),
          "my_namespace::MyClassNonStreaming::MyClassNonStreaming()")
    merge_libraries.shutdown_demanglers()

    merge_libraries.FLAGS.streaming_demanglers = True
    demangler_list = merge_libraries.init_demanglers()
    for demangler in demangler_list:
      logging.info("Testing %s streaming", os.path.basename(demangler.cmdline[0]))
      self.assertEqual(
          demangler.demangle("regular_c_symbol_streaming"),
          "regular_c_symbol_streaming")
      self.assertEqual(
          demangler.demangle("_ZN12my_namespace16MyClassStreamingC2Ev"),
          "my_namespace::MyClassStreaming::MyClassStreaming()")
    merge_libraries.shutdown_demanglers()

  def test_extracting_archive(self):
    tempdir = tempfile.mkdtemp()
    cwd = os.getcwd()
    os.chdir(tempfile.mkdtemp())
    try:
      archive = _TEST_FILE
      (obj_file_list, errors) = merge_libraries.extract_archive(archive)
      self.assertEmpty(errors)
      self.assertLen(obj_file_list, 1)
      self.assertTrue(os.path.isfile(obj_file_list[0]))
    finally:
      os.chdir(cwd)
      if os.path.exists(tempdir):
        shutil.rmtree(tempdir)

  def test_error_extracting_archive(self):
    v = logging.get_verbosity()
    # Temporarily turn off warnings so loading a bad filename doesn't log a bunch
    logging.set_verbosity(logging.ERROR)
    (obj_file_list, errors) = merge_libraries.extract_archive("bad_filename.a")
    logging.set_verbosity(v)
    self.assertEmpty(obj_file_list)
    self.assertNotEmpty(errors)

  def test_renaming_c_symbols(self):
    """Verify that C symbols can be renamed."""
    tempdir = tempfile.mkdtemp()
    cwd = os.getcwd()
    os.chdir(tempdir)
    prefix = '_' if merge_libraries.FLAGS.platform == 'darwin' else ''
    try:
      archive = _TEST_FILE

      all_expected_c_symbols = {
          prefix+"global_c_symbol",
          prefix+"test_another_symbol",
          prefix+"test_symbol",
          prefix+"test_yet_one_more_symbol",
      }
      rename_symbols = {prefix+"test_symbol": prefix+"renamed_test_symbol"}
      redefinition_file = merge_libraries.create_symbol_redefinition_file(
          rename_symbols)

      # Extract the .o file from the library.
      (obj_file_list, errors) = merge_libraries.extract_archive(archive)
      self.assertEmpty(errors)
      self.assertLen(obj_file_list, 1)
      self.assertTrue(os.path.isfile(obj_file_list[0]))
      library_file = obj_file_list[0]
      before_symbols = merge_libraries.read_symbols_from_archive(
          library_file)[0]
      before_c_symbols = {s for s in before_symbols
                          if not merge_libraries.is_cpp_symbol(s)}

      self.assertTrue(all_expected_c_symbols.issubset(before_c_symbols))

      expect_c_symbols_after_rename = all_expected_c_symbols
      expect_c_symbols_after_rename.remove(prefix+"test_symbol")
      expect_c_symbols_after_rename.add(prefix+"renamed_test_symbol")

      # Rename the symbols.
      merge_libraries.move_object_file(library_file,
                                       "%s_renamed.o" % library_file,
                                       redefinition_file.name)
      after_symbols = merge_libraries.read_symbols_from_archive("%s_renamed.o" %
                                                                library_file)[0]
      after_c_symbols = {s for s in after_symbols
                         if not merge_libraries.is_cpp_symbol(s)}
      self.assertTrue(expect_c_symbols_after_rename.issubset(after_c_symbols))
    finally:
      os.chdir(cwd)
      if os.path.exists(tempdir):
        shutil.rmtree(tempdir)
  
  def test_renaming_cpp_symbols(self):
    """Verify that C++ symbols can be renamed."""

    merge_libraries.init_cache()  # cache is required for demangling
    merge_libraries.init_demanglers()
    # Make sure the demangler is operating correctly.
    self.assertEqual(
        merge_libraries.demangle_symbol("_Znwm"), "operator new(unsigned long)")
    tempdir = tempfile.mkdtemp()
    cwd = os.getcwd()
    os.chdir(tempdir)
    try:
      archive = _TEST_FILE
      merge_libraries.FLAGS.hide_cpp_namespaces = ["test_namespace"]
      merge_libraries.FLAGS.rename_string = "renamed_"

      # Unlike the c test above, we can't make an exhaustive list of all
      # symbols, so instead, grab all the symbols and make sure that
      # test_namespace is changed to renamed_test_namespace.

      # Extract the .o file from the library.
      (obj_file_list, errors) = merge_libraries.extract_archive(archive)
      self.assertEmpty(errors)
      self.assertLen(obj_file_list, 1)
      self.assertTrue(os.path.isfile(obj_file_list[0]))
      library_file = obj_file_list[0]
      before_symbols = merge_libraries.read_symbols_from_archive(
          library_file)[1]  # read all symbols, not just defined ones
      before_cpp_symbols_raw = {
          s for s in before_symbols if merge_libraries.is_cpp_symbol(s)
      }
      # demangle the symbols for human consumption (and so we can check if the
      # namespace was modified)
      before_cpp_symbols = {
          merge_libraries.demangle_symbol(s) for s in before_cpp_symbols_raw
      }

      # Ensure a few known symbols are present.
      self.assertIn("test_namespace::TestClass::TestClass()",
                    before_cpp_symbols)
      self.assertIn("test_namespace::TestClass::~TestClass()",
                    before_cpp_symbols)
      self.assertIn(
          "test_namespace::TestClass::TestClass(test_namespace::TestClass const&)",
          before_cpp_symbols)
      self.assertIn("test_namespace::TestClass::TestStaticMethod()",
                    before_cpp_symbols)
      self.assertIn(
          "test_namespace::TestClass::TestStaticMethodNotInThisFile()",
          before_cpp_symbols)

      rename_symbols = {}
      for sym in before_cpp_symbols_raw:
        rename_symbols.update(merge_libraries.rename_symbol(sym))

      redefinition_file = merge_libraries.create_symbol_redefinition_file(
          rename_symbols)

      # If no file is written, no symbols were set to be renamed.
      self.assertIsNotNone(redefinition_file)

      # To get the expected list of symbols, simply change test_namespace:: to
      # renamed_test_namespace::
      expect_cpp_symbols_after_rename = set()
      
      for s in before_cpp_symbols:
        if not s.startswith("another_namespace"):
          s = s.replace("test_namespace::", "renamed_test_namespace::")
        expect_cpp_symbols_after_rename.add(s)

      # Rename the symbols.
      merge_libraries.move_object_file(library_file,
                                       "%s_renamed.o" % library_file,
                                       redefinition_file.name)
      after_symbols = merge_libraries.read_symbols_from_archive("%s_renamed.o" %
                                                                library_file)[1]
      after_cpp_symbols_raw = {
          s for s in after_symbols if merge_libraries.is_cpp_symbol(s)
      }
      after_cpp_symbols = {
          merge_libraries.demangle_symbol(s) for s in after_cpp_symbols_raw
      }
      self.assertEqual(after_cpp_symbols, expect_cpp_symbols_after_rename)

      # Ensure the DontRenameThis class isn't renamed, as it's inside an inner namespace.
      self.assertTrue("another_namespace::test_namespace::DontRenameThis::DontRenameThisMethod()" in before_cpp_symbols)
      self.assertTrue("another_namespace::test_namespace::DontRenameThis::DontRenameThisMethod()" in after_cpp_symbols)
    finally:
      merge_libraries.shutdown_demanglers()
      merge_libraries.shutdown_cache()
      os.chdir(cwd)
      if os.path.exists(tempdir):
        shutil.rmtree(tempdir)

  def test_macho_ignored_symbols(self):
    """Verify Mach-O temporary labels and Objective-C metadata are ignored."""
    prev_platform = merge_libraries.FLAGS.platform
    prev_namespaces = merge_libraries.FLAGS.hide_cpp_namespaces
    prev_rename = merge_libraries.FLAGS.rename_string
    try:
      for platform in ("darwin", "ios"):
        merge_libraries.FLAGS.platform = platform
        merge_libraries.FLAGS.hide_cpp_namespaces = ["test_namespace"]
        merge_libraries.FLAGS.rename_string = "f_b_"
        merge_libraries.init_cache()
        merge_libraries.init_demanglers()

        ignored_symbols = [
            # Assembler temporary labels
            "ltmp0",
            "ltmp1",
            "lCPI0_0",
            "lJTI0_0",
            "l_.str",
            "l_.str.1",
            "l___PRETTY_FUNCTION__.foo",
            "l__unnamed_cfstring_",
            "L_OBJC_METH_VAR_NAME_0",
            # Compiler metadata/exception labels without leading underscore
            "GCC_except_table0",
            "GCC_except_table14",
            "EH_Frame1",
            "func.eh",
            # Objective-C methods and runtime metadata
            "-[FIRApp configure]",
            "+[FIRApp configure]",
            "_OBJC_CLASSLIST_REFERENCES_$_",
            "_OBJC_CLASSLIST_REFERENCES_$_.1",
            "_OBJC_CLASS_$_NSError",
            "_OBJC_METACLASS_$_FIRApp",
            "_OBJC_IVAR_$_SomeClass._ivar",
            "_OBJC_SELECTOR_REFERENCES_",
            "_objc_msgSend$currentLocale",
        ]
        for sym in ignored_symbols:
          self.assertTrue(
              merge_libraries.is_ignored_symbol(sym),
              f"Expected {sym} to be ignored on {platform}")
          self.assertEqual(
              merge_libraries.rename_symbol(sym), {},
              f"Expected {sym} not to be renamed on {platform}")

        # Real C symbols should not be ignored and should be renamed.
        self.assertFalse(merge_libraries.is_ignored_symbol("_global_c_symbol"))
        self.assertEqual(
            merge_libraries.rename_symbol("_global_c_symbol"),
            {"_global_c_symbol": "_f_b_global_c_symbol"})

        # Linker-private C++ symbols (l__Z*) should be recognized as C++ symbols,
        # not ignored, and renamed while preserving the leading 'l__Z' prefix.
        private_cpp_sym = "l__ZN14test_namespace9TestClass10TestMethodEv"
        self.assertTrue(merge_libraries.is_cpp_symbol(private_cpp_sym))
        self.assertFalse(merge_libraries.is_ignored_symbol(private_cpp_sym))
        self.assertEqual(
            merge_libraries.rename_symbol(private_cpp_sym),
            {
                private_cpp_sym:
                    "l__ZN18f_b_test_namespace9TestClass10TestMethodEv"
            })

        merge_libraries.shutdown_demanglers()
        merge_libraries.shutdown_cache()
    finally:
      merge_libraries.FLAGS.platform = prev_platform
      merge_libraries.FLAGS.hide_cpp_namespaces = prev_namespaces
      merge_libraries.FLAGS.rename_string = prev_rename

  def test_macho_objc_classref_linking(self):
    """Verify Objective-C++ object files filter temporary/ObjC symbols cleanly."""
    if merge_libraries.FLAGS.platform != "darwin":
      return

    tempdir = tempfile.mkdtemp()
    cwd = os.getcwd()
    os.chdir(tempdir)
    prev_rename = merge_libraries.FLAGS.rename_string
    try:
      merge_libraries.FLAGS.rename_string = "f_b_"
      objc_src = os.path.join(tempdir, "test_objc.mm")
      objc_obj = os.path.join(tempdir, "test_objc.o")
      objc_archive = os.path.join(tempdir, "libtest_objc.a")
      main_src = os.path.join(tempdir, "main.cc")
      exe_out = os.path.join(tempdir, "test_exe")

      with open(objc_src, "w") as f:
        f.write("""
#import <Foundation/Foundation.h>
extern "C" void test_objc_c_func() {
  NSLocale* loc = [NSLocale currentLocale];
  NSError* err = [NSError errorWithDomain:[loc localeIdentifier] code:1 userInfo:nil];
  (void)err;
}
""")
      with open(main_src, "w") as f:
        f.write("""
extern "C" void f_b_test_objc_c_func();
int main() {
  f_b_test_objc_c_func();
  return 0;
}
""")

      subprocess.run(["clang++", "-c", objc_src, "-o", objc_obj], check=True)
      subprocess.run(
          [merge_libraries.FLAGS.binutils_ar_cmd, "rcs", objc_archive, objc_obj],
          check=True)

      (defined_symbols, all_symbols) = merge_libraries.read_symbols_from_archive(
          objc_archive)

      # Verify no ltmp*, l_.str*, or _OBJC_* symbols were read.
      for sym in all_symbols:
        self.assertFalse(
            sym.startswith(("ltmp", "l_.str", "lCPI", "lJTI", "GCC_except_table")),
            f"Unexpected compiler/assembler temporary symbol: {sym}")
        self.assertFalse(
            sym.startswith(("_OBJC_", "_objc_")),
            f"Unexpected Objective-C runtime symbol: {sym}")

      rename_symbols = {}
      for sym in defined_symbols:
        if not merge_libraries.is_cpp_symbol(sym):
          rename_symbols.update(merge_libraries.rename_symbol(sym))

      self.assertEqual(rename_symbols,
                       {"_test_objc_c_func": "_f_b_test_objc_c_func"})

      redefinition_file = merge_libraries.create_symbol_redefinition_file(
          rename_symbols)
      self.assertIsNotNone(redefinition_file)

      renamed_obj = os.path.join(tempdir, "test_objc_renamed.o")
      merge_libraries.move_object_file(objc_obj, renamed_obj,
                                       redefinition_file.name)

      after_defined = merge_libraries.read_symbols_from_archive(renamed_obj)[0]
      self.assertIn("_f_b_test_objc_c_func", after_defined)
      self.assertNotIn("_test_objc_c_func", after_defined)

      # When using llvm-objcopy (which preserves arm64 Mach-O compact unwind
      # sections), also verify end-to-end linking with Apple's linker.
      if "llvm-objcopy" in merge_libraries.FLAGS.binutils_objcopy_cmd:
        subprocess.run(
            [
                "clang++", main_src, renamed_obj, "-framework", "Foundation",
                "-o", exe_out
            ],
            check=True)
        self.assertTrue(os.path.isfile(exe_out))
    finally:
      merge_libraries.FLAGS.rename_string = prev_rename
      os.chdir(cwd)
      if os.path.exists(tempdir):
        shutil.rmtree(tempdir)

  def test_windows_objcopy_preserves_drectve_section(self):
    """Verify Windows objcopy clears .drectve flags without removing it."""
    tempdir = tempfile.mkdtemp()
    prev_platform = merge_libraries.FLAGS.platform
    try:
      merge_libraries.FLAGS.platform = "windows"
      src_obj = os.path.join(tempdir, "input.obj")
      dest_obj = os.path.join(tempdir, "output.obj")
      redef_file = os.path.join(tempdir, "redef.txt")
      with open(src_obj, "wb") as f:
        f.write(b"fake-coff")
      with open(redef_file, "w") as f:
        f.write("old_sym new_sym\n")

      captured_cmdlines = []

      def fake_run_binutils(cmdline, error_output=None, ignore_errors=False):
        captured_cmdlines.append(list(cmdline))
        with open(dest_obj, "wb") as f:
          f.write(b"fake-coff-out")
        return []

      with mock.patch.object(merge_libraries, "run_binutils_command",
                             side_effect=fake_run_binutils):
        merge_libraries.move_object_file(src_obj, dest_obj, redef_file)

      self.assertLen(captured_cmdlines, 1)
      cmdline = captured_cmdlines[0]
      self.assertIn("--remove-section", cmdline)
      pdata_idx = cmdline.index("--remove-section")
      self.assertEqual(cmdline[pdata_idx + 1], ".pdata")
      self.assertNotIn(".drectve", cmdline)
      self.assertIn("--set-section-flags=.drectve=contents,readonly,noload",
                    cmdline)
      self.assertFalse(os.path.exists(src_obj))
      self.assertTrue(os.path.exists(dest_obj))
    finally:
      merge_libraries.FLAGS.platform = prev_platform
      if os.path.exists(tempdir):
        shutil.rmtree(tempdir)

  def test_renaming_anonymous_namespace_symbols(self):
    """Verify namespaces wrapping only anonymous namespaces are discovered and renamed."""
    prev_platform = merge_libraries.FLAGS.platform
    prev_namespaces = merge_libraries.FLAGS.hide_cpp_namespaces
    prev_rename = merge_libraries.FLAGS.rename_string
    try:
      for platform, prefix in (("linux", ""), ("darwin", "_")):
        merge_libraries.FLAGS.platform = platform
        merge_libraries.FLAGS.hide_cpp_namespaces = []
        merge_libraries.FLAGS.rename_string = "f_b_"
        merge_libraries.init_cache()
        merge_libraries.init_demanglers()
        try:
          mangled_mldsa = prefix + "_ZN5mldsa12_GLOBAL__N_110abs_signedEj"
          mangled_pstl = prefix + "_ZN6__pstl9execution2v1L3seqE"
          merge_libraries.add_automatic_namespaces(
              {mangled_mldsa, mangled_pstl}
          )
          self.assertEqual(merge_libraries.FLAGS.hide_cpp_namespaces, ["mldsa"])
          self.assertEqual(
              merge_libraries.rename_symbol(mangled_mldsa),
              {
                  mangled_mldsa: (
                      prefix + "_ZN9f_b_mldsa12_GLOBAL__N_110abs_signedEj"
                  )
              },
          )
          self.assertEqual(
              merge_libraries.rename_symbol(mangled_pstl),
              {mangled_pstl: mangled_pstl},
          )
        finally:
          merge_libraries.shutdown_demanglers()
          merge_libraries.shutdown_cache()
    finally:
      merge_libraries.FLAGS.platform = prev_platform
      merge_libraries.FLAGS.hide_cpp_namespaces = prev_namespaces
      merge_libraries.FLAGS.rename_string = prev_rename


if __name__ == "__main__":
  absltest.main()
