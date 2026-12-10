"""Run the real cooperative controller and three native modules to EOF."""

import subprocess
import sys
from tempfile import TemporaryDirectory

_, launcher, module, hardware = sys.argv
with TemporaryDirectory() as settings:
    run = subprocess.run(
        [launcher, hardware, module, "1", settings],
        input="?\nenum\n",
        text=True,
        capture_output=True,
        check=False,
        timeout=50,
    )
if run.returncode or run.stdout.count("3 modules placed") != 2 or "STOP ALL" not in run.stdout:
    print(run.stdout, run.stderr, sep="\n", file=sys.stderr)
    sys.exit(1)
