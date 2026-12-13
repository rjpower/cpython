#!/usr/bin/env python3
"""Apply PyJIT compatibility patches to an installed nanobind package (2.x or 3.x).

Nanobind's `common.cpp` (`seq_alloc`/`seq_commit`/`seq_get`/`seq_get_with_size`/
`mapping_snapshot`) and `nb_func.cpp` directly access `((PyTupleObject*)x)->ob_item`
and `((PyListObject*)x)->ob_item` when `!defined(Py_LIMITED_API) && !defined(PYPY_VERSION)`.
On PyJIT (`Py_VALUE_COMPAT`), `ob_item` is `PyValue[]` rather than `PyObject*[]`, so we
route those exact guards to nanobind's existing portable `Py_LIMITED_API`/`PYPY_VERSION`
fallback paths.
"""

from __future__ import annotations

import argparse
import re
import subprocess
from pathlib import Path


def patch_common_cpp(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    # Limit patching to the region before integer conversion helpers (`load_int` / `mapping_get`),
    # where all `ob_item` fast paths live in both nanobind 2.x and 3.x.
    stop = len(text)
    for marker in ("PyObject **mapping_get(", "NB_INLINE bool load_int_exact(", "bool load_i"):
        idx = text.find(marker)
        if idx > 0:
            stop = min(stop, idx)
    head, tail = text[:stop], text[stop:]
    tail_fixed = tail.replace(
        "#if defined(Py_LIMITED_API) || defined(PYPY_VERSION) || defined(Py_VALUE_COMPAT)",
        "#if defined(Py_LIMITED_API) || defined(PYPY_VERSION)",
    ).replace(
        "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION) && !defined(Py_VALUE_COMPAT)",
        "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION)",
    )
    if "Py_VALUE_COMPAT" not in head:
        head_fixed = head.replace(
            "#if defined(Py_LIMITED_API) || defined(PYPY_VERSION)\n",
            "#if defined(Py_LIMITED_API) || defined(PYPY_VERSION) || defined(Py_VALUE_COMPAT)\n",
        ).replace(
            "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION)\n",
            "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION) && !defined(Py_VALUE_COMPAT)\n",
        )
    else:
        head_fixed = head
    new_text = head_fixed + tail_fixed
    if new_text != text:
        path.write_text(new_text, encoding="utf-8")
        return True
    return False


def patch_nb_func_cpp(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    if "Py_VALUE_COMPAT" in text:
        return False
    old = "#if !defined(PYPY_VERSION) && !defined(Py_LIMITED_API)\n"
    new = "#if !defined(PYPY_VERSION) && !defined(Py_LIMITED_API) && !defined(Py_VALUE_COMPAT)\n"
    if old not in text:
        raise RuntimeError(f"Expected snippet not found in {path}: {old!r}")
    path.write_text(text.replace(old, new), encoding="utf-8")
    return True


def patch_nb_types_h(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    if "Py_VALUE_COMPAT" in text:
        return False
    orig = text
    text = text.replace(
        "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION)\n",
        "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION) && !defined(Py_VALUE_COMPAT)\n",
    ).replace(
        "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION) && !defined(NB_FREE_THREADED)\n",
        "#if !defined(Py_LIMITED_API) && !defined(PYPY_VERSION) && !defined(NB_FREE_THREADED) && !defined(Py_VALUE_COMPAT)\n",
    )
    if text != orig:
        path.write_text(text, encoding="utf-8")
        return True
    return False


def patch_nb_static_property_cpp(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    old = "{ Py_tp_members, members },"
    new = "{ members ? Py_tp_members : 0, members },"
    if new in text:
        return False
    if old not in text:
        raise RuntimeError(f"Expected snippet not found in {path}: {old!r}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--python", required=True, type=Path, help="Python executable where nanobind is installed")
    args = parser.parse_args()

    nb_dir = Path(
        subprocess.check_output(
            [str(args.python), "-c", "import nanobind, pathlib; print(pathlib.Path(nanobind.__file__).resolve().parent)"],
            text=True,
        ).strip()
    )

    changed = False
    changed |= patch_common_cpp(nb_dir / "src" / "common.cpp")
    changed |= patch_nb_func_cpp(nb_dir / "src" / "nb_func.cpp")
    changed |= patch_nb_types_h(nb_dir / "include" / "nanobind" / "nb_types.h")
    changed |= patch_nb_static_property_cpp(nb_dir / "src" / "nb_static_property.cpp")

    print(f"[nanobind-patch] {'applied' if changed else 'already applied'} in {nb_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
