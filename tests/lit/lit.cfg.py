# lit configuration for Alder golden tests.
#
# Each .adr test starts with `# RUN:` lines, for example:
#   # RUN: %alderc --dump-ast %s | %FileCheck %s
#   # RUN: not %alderc %s 2>&1 | %FileCheck %s
#   # RUN: %alderc %s -o %t && %t | %FileCheck %s
#
# CMake passes the tool paths with --param; run by hand with:
#   lit -sv tests/lit --param alderc=build/alderc --param filecheck=FileCheck --param split-file=split-file
# and add --param sanitize=address to run them all under AddressSanitizer, or --param opt=2 to
# build them all at -O2.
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

# --param opt=2 builds every test program at -O2: the run tests must print the same either way.
# A test that checks what only -O0 does (overflow and pointer checks) asks for -O0 itself,
# which wins, coming later on the command line.
if lit_config.params.get("opt"):
    alderc += " -O" + lit_config.params.get("opt")
    config.available_features.add("optimized")
config.substitutions.append(("%alderc", alderc))
config.substitutions.append(("%FileCheck", filecheck))
config.substitutions.append(("split-file", split_file))
# llvm-dwarfdump, from the same LLVM as FileCheck, for the -g tests.
dwarfdump = os.path.join(os.path.dirname(filecheck), "llvm-dwarfdump") if os.path.dirname(filecheck) else "llvm-dwarfdump"
config.substitutions.append(("%dwarfdump", dwarfdump))
config.substitutions.append(("%exitcode", f'"{sys.executable}" "{os.path.join(config.test_source_root, "exit-code.py")}"'))
