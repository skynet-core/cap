"""Exercise the planner-produced database with GCC and clangd.

Tool paths default to the pinned development host. Override them with
CAP_TEST_CXX / CAP_TEST_CLANGD on other hosts; the local verification
runner (make test-compdb) does so. The expected commands embed the same
compiler path the generator receives, so the comparison stays exact.
"""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / "fixtures/workspace"
GXX = os.environ.get("CAP_TEST_CXX", "/home/linuxbrew/.linuxbrew/bin/g++-16")
CLANGD = os.environ.get(
    "CAP_TEST_CLANGD", "/home/linuxbrew/.linuxbrew/bin/clangd"
)


def main():
    generator = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="cap compdb ") as tmp:
        build = Path(tmp)
        command = [generator, str(ROOT), str(build), GXX]
        data = subprocess.check_output(command)
        assert data == subprocess.check_output(command)
        rows = json.loads(data)
        expected = []
        for source, output in [
            ("lib/src/fixture.cpp", "fixture.o"),
            ("app/src space/second.cpp", "second.o"),
        ]:
            file = str(ROOT / source)
            obj = str(build / output)
            expected.append(
                {
                    "directory": str(build),
                    "file": file,
                    "arguments": [
                        GXX,
                        "-std=c++26",
                        "-fmodules",
                        "-MD",
                        "-MF",
                        obj + ".gcc.d",
                        "-c",
                        file,
                        "-o",
                        obj,
                    ],
                    "output": obj,
                }
            )
        assert rows == expected
        (build / "compile_commands.json").write_bytes(data)
        for row in rows:
            subprocess.run(row["arguments"], cwd=row["directory"], check=True)
        subprocess.run(
            [
                CLANGD,
                "--experimental-modules-support",
                f"--query-driver={GXX}",
                f"--compile-commands-dir={build}",
                f"--check={rows[1]['file']}",
            ],
            check=True,
        )


if __name__ == "__main__":
    main()
