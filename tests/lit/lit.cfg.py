# lit configuration for Alder golden tests.
#
# Each .adr test starts with `# RUN:` lines, for example:
#   # RUN: %alderc --dump-ast %s | %FileCheck %s
#   # RUN: not %alderc %s 2>&1 | %FileCheck %s
#   # RUN: %alderc %s -o %t && %t | %FileCheck %s
#
# CMake passes the tool paths with --param; run by hand with:
#   lit -sv tests/lit --param alderc=build/alderc --param filecheck=FileCheck --param split-file=split-file
# and add --param sanitize=address to run them all under AddressSanitizer.
# (FileCheck and split-file come with LLVM; with Homebrew they're in $(brew --prefix llvm)/bin.)

import os
import sys
import lit.formats

config.name = "alder"
config.test_format = lit.formats.ShTest(execute_external=False)
config.suffixes = [".adr"]
config.excludes = ["Output"]
config.test_source_root = os.path.dirname(__file__)

alderc = lit_config.params.get("alderc")
if not alderc:
    lit_config.fatal("missing --param alderc=<path to alderc>")
alderc = os.path.abspath(alderc)  # tests run from their own directory
filecheck = lit_config.params.get("filecheck", "FileCheck")
split_file = lit_config.params.get("split-file", "split-file")

# --param sanitize=address builds every test program with AddressSanitizer. Tests that check
# the generated IR or assembly text say `UNSUPPORTED: asan`, since instrumentation changes it.
if lit_config.params.get("sanitize") == "address":
    alderc += " --sanitize=address"
    config.available_features.add("asan")
# --param sanitize=thread builds them with ThreadSanitizer (the thread tests run this way).
if lit_config.params.get("sanitize") == "thread":
    alderc += " --sanitize=thread"
    config.available_features.add("tsan")

config.substitutions.append(("%alderc", alderc))
config.substitutions.append(("%FileCheck", filecheck))
config.substitutions.append(("split-file", split_file))
config.substitutions.append(("%exitcode", f'"{sys.executable}" "{os.path.join(config.test_source_root, "exit-code.py")}"'))
