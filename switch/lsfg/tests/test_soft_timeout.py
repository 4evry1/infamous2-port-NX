from pathlib import Path
import subprocess
import tempfile
import unittest


class SoftTimeout(unittest.TestCase):
    def test_exhaustive_sequences(self):
        source = Path(__file__).with_name("soft_timeout.cpp")
        with tempfile.TemporaryDirectory() as temp:
            executable = Path(temp) / "soft_timeout"
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(source), "-o", str(executable)], check=True)
            subprocess.run([executable], check=True)


if __name__ == "__main__":
    unittest.main()
