"""Runs a command, passes its output through, then prints `exit code: N`.

lit's built-in shell can only check that a command failed (`not`), not how; tests use this
(as %exitcode) to check, for example, that a panic exits with 101.
"""
import subprocess
import sys

result = subprocess.run(sys.argv[1:], stdout=sys.stdout, stderr=sys.stderr)
sys.stdout.flush()
print(f"exit code: {result.returncode}")
