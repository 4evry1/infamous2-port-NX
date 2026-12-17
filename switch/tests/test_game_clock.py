"""Build the ported game_clock.c for the plain host and for -D__SWITCH__, run both against a fake lazy guest window."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

here = Path(__file__).resolve()
root = here.parents[2]
base_file = root / "base" / "infamous2-lle" / "game_clock.c"
patch_dir = root / "patches" / "port"
tools_dir = root / "tools"
sys.path.insert(0, str(tools_dir))
from apply_patch import apply_patch  # noqa: E402

CFLAGS = ["-std=gnu17", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-misleading-indentation", "-Werror",
          "-fno-strict-aliasing", "-fwrapv"]
# name, extra flags, the last three columns of the last log line: a word above the guest window, an aligned word just
# below the harness's uncommitted slab, and an unaligned word that reaches two bytes into that slab
BUILDS = (
    ("host", [], ["--------", "11223344", "33440000"]),
    ("switch", ["-D__SWITCH__", "-idirafter", str(root / "switch/horizon/include")],
     ["--------", "11223344", "--------"]),
)

with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    shutil.copyfile(base_file, tmp / "game_clock.c")
    patches = [p for p in sorted(patch_dir.glob("*.patch")) if "+++ b/game_clock.c" in p.read_text(encoding="utf-8").splitlines()]
    if not patches:
        sys.exit("no patch in patches/port changes game_clock.c")
    for patch in patches:
        apply_patch(patch, tmp, strip=1)

    for name, extra_flags, expected in BUILDS:
        exe, log = tmp / name, tmp / (name + ".log")
        subprocess.run([os.environ.get("CC", "cc"), *CFLAGS, *extra_flags, str(here.parent / "game_clock.c"),
                        str(tmp / "game_clock.c"), "-o", str(exe)], check=True)
        try:
            run = subprocess.run([str(exe), str(log)], check=True, timeout=30, stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, text=True)
        except subprocess.CalledProcessError as failed:
            sys.stdout.write(failed.output)
            raise
        if "SMOKE_PASS" not in run.stdout:
            sys.exit(name + ": the harness did not report SMOKE_PASS:\n" + run.stdout)
        rows = [row for row in log.read_text().splitlines() if row.strip() and not row.startswith("#")]
        if not rows:
            sys.exit(name + ": the log has no frame lines")
        columns = rows[-1].split()[-3:]
        if columns != expected:
            sys.exit(f"{name}: the last log line ends in {columns}, expected {expected}:\n{rows[-1]}")
print("PASS: patched game_clock.c on a fake guest window, plain host and -D__SWITCH__: move step, pickup radius, "
      "checked probe words (above the window, across an uncommitted slab), no move from an unreadable mode word")
