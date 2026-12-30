# lit configuration for Alder golden tests.
#
# Each .adr test starts with `# RUN:` lines, for example:
#   # RUN: %alderc --dump-ast %s | %FileCheck %s
#   # RUN: not %alderc %s 2>&1 | %FileCheck %s
#   # RUN: %alderc %s -o %t && %t | %FileCheck %s
#
# CMake passes the tool paths with --param; run by hand with:
#   lit -sv tests/lit --param alderc=build/alderc --param filecheck=FileCheck

import os
import lit.formats

config.name = "alder"
config.test_format = lit.formats.ShTest(execute_external=False)
config.suffixes = [".adr"]
config.test_source_root = os.path.dirname(__file__)

alderc = lit_config.params.get("alderc")
if not alderc:
    lit_config.fatal("missing --param alderc=<path to alderc>")
alderc = os.path.abspath(alderc)  # tests run from their own directory
filecheck = lit_config.params.get("filecheck", "FileCheck")

config.substitutions.append(("%alderc", alderc))
config.substitutions.append(("%FileCheck", filecheck))
