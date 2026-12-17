#!/usr/bin/env python3
"""Compare bounded Edge index reuse against the renderer's direct decoder."""
from pathlib import Path
import subprocess
import tempfile


def main():
    video = Path(__file__).resolve().parents[1]
    engine = video.parents[1]
    with tempfile.TemporaryDirectory() as work:
        result = Path(work) / "direct"
        subprocess.run(["cc", "-std=gnu11", "-O2", "-fno-strict-aliasing",
                        "-ffunction-sections", "-Wl,--gc-sections",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I" + str(video), "-I" + str(engine / "include"),
                        "-I" + str(engine / "runtime/platform"),
                        str(video / "tests/test_direct_reuse.c"),
                        str(video / "rsx_vertex_compact.c"), "-o", str(result)], check=True)
        subprocess.run([result], check=True)


if __name__ == "__main__":
    main()
