#!/usr/bin/env python3
"""Apply the shared PyJIT compatibility patch to an installed Cython package."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

PATCH_FILE = Path(__file__).resolve().parent / "0001-cython-pyjit-compat.patch"
MARKER = "PyJIT (boilvalrc3): removed borrowed container getters"


def find_site_packages(python_exe: Path) -> Path:
    out = subprocess.check_output(
        [
            str(python_exe),
            "-c",
            "import Cython, pathlib; print(pathlib.Path(Cython.__file__).resolve().parent.parent)",
        ],
        text=True,
    ).strip()
    return Path(out)


def apply_patch(site_packages: Path) -> None:
    module_setup = site_packages / "Cython" / "Utility" / "ModuleSetupCode.c"
    if not module_setup.is_file():
        raise FileNotFoundError(f"Cython ModuleSetupCode.c not found at {module_setup}")
    if MARKER in module_setup.read_text(encoding="utf-8"):
        print(f"Cython at {site_packages} is already patched for PyJIT.")
        return

    cmd = ["patch", "-p1", "-d", str(site_packages), "-i", str(PATCH_FILE)]
    subprocess.run(cmd, check=True)
    print(f"Successfully patched Cython at {site_packages}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--python",
        type=Path,
        default=Path(
            "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-buildtools/bin/python"
        ),
        help="Python executable whose site-packages contains Cython.",
    )
    args = parser.parse_args()
    site_packages = find_site_packages(args.python)
    apply_patch(site_packages)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
