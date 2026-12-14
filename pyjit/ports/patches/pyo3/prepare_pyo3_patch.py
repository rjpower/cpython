#!/usr/bin/env python3
"""Prepare a PyJIT-patched copy of pyo3 and pyo3-ffi for Cargo [patch.crates-io].

Supports any PyO3 0.22..0.29+ version found in ~/.cargo/registry/src/* (or
explicit source dirs). Outputs patched crate directories under
`<work_dir>/pyo3-patched/<version>/{pyo3,pyo3-ffi}` and prints Cargo `--config`
flags (or JSON) so `build_ports.py` can inject them without modifying upstream
crate sources.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import shutil
import sys
from pathlib import Path

DEFAULT_WORK_DIR = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-work"
)


def find_registry_crate(name: str, version: str) -> Path:
    cargo_home = Path(os.environ.get("CARGO_HOME", Path.home() / ".cargo"))
    pattern = str(cargo_home / "registry" / "src" / "*" / f"{name}-{version}")
    matches = sorted(glob.glob(pattern))
    if not matches:
        raise FileNotFoundError(
            f"Crate {name}-{version} not found in {cargo_home}/registry/src/. "
            f"Run `cargo fetch` in the target project first."
        )
    return Path(matches[0])


def detect_pyo3_version(cargo_lock: Path) -> str:
    text = cargo_lock.read_text(encoding="utf-8")
    m = re.search(
        r'\[\[package\]\]\s+name\s*=\s*"pyo3"\s+version\s*=\s*"([^"]+)"', text
    )
    if not m:
        raise ValueError(f"Could not find pyo3 package in {cargo_lock}")
    return m.group(1)


def patch_pyo3_ffi(crate_dir: Path) -> None:
    """Patch pyo3-ffi to expose & route Ref APIs and _PyBorrow_Keep on PyJIT."""
    # 1. src/listobject.rs: expose PyList_GetItemRef unconditionally
    list_rs = crate_dir / "src" / "listobject.rs"
    text = list_rs.read_text(encoding="utf-8")
    if "PyList_GetItemRef" in text:
        text = re.sub(
            r"#\[cfg\([^\n]*Py_3_13[^\n]*\)\]\n(\s*(?:#\[cfg_attr[^\n]*\]\n)?\s*pub fn PyList_GetItemRef\b)",
            r"\1",
            text,
        )
    else:
        text = text.replace(
            "pub fn PyList_GetItem(arg1: *mut PyObject, arg2: Py_ssize_t) -> *mut PyObject;",
            "pub fn PyList_GetItem(arg1: *mut PyObject, arg2: Py_ssize_t) -> *mut PyObject;\n"
            "    pub fn PyList_GetItemRef(arg1: *mut PyObject, arg2: Py_ssize_t) -> *mut PyObject;",
            1,
        )
    list_rs.write_text(text, encoding="utf-8")

    # 2. src/tupleobject.rs: declare PyTuple_GetItemRef, _PyTuple_BorrowItem*, & _PyBorrow_Keep
    tuple_rs = crate_dir / "src" / "tupleobject.rs"
    text = tuple_rs.read_text(encoding="utf-8")
    if "PyTuple_GetItemRef" not in text:
        target = "pub fn PyTuple_GetItem(arg1: *mut PyObject, arg2: Py_ssize_t) -> *mut PyObject;"
        assert target in text, f"Could not find PyTuple_GetItem in {tuple_rs}"
        text = text.replace(
            target,
            target
            + "\n    pub fn PyTuple_GetItemRef(arg1: *mut PyObject, arg2: Py_ssize_t) -> *mut PyObject;\n"
            "    pub fn _PyTuple_BorrowItem(arg1: *mut PyObject, arg2: Py_ssize_t) -> *mut PyObject;\n"
            "    pub fn _PyTuple_BorrowItemUnchecked(arg1: *mut PyObject, arg2: Py_ssize_t) -> *mut PyObject;\n"
            "    pub fn _PyBorrow_Keep(owned: *mut PyObject) -> *mut PyObject;",
            1,
        )
    tuple_rs.write_text(text, encoding="utf-8")

    # 3. src/dictobject.rs: expose PyDict_GetItemRef/GetItemStringRef/SetDefaultRef & declare PyDict_NextEntryRef/_PyDict_BorrowNext
    dict_rs = crate_dir / "src" / "dictobject.rs"
    text = dict_rs.read_text(encoding="utf-8")
    for sym in ("PyDict_GetItemRef", "PyDict_GetItemStringRef", "PyDict_SetDefaultRef"):
        text = re.sub(
            rf"#\[cfg\([^\n]*Py_3_13[^\n]*\)\]\n(\s*(?:#\[cfg_attr[^\n]*\]\n)?\s*pub fn {sym}\b)",
            r"\1",
            text,
        )
    if "PyDict_GetItemRef" not in text:
        target = "pub fn PyDict_GetItemWithError(mp: *mut PyObject, key: *mut PyObject) -> *mut PyObject;"
        assert target in text, f"Could not find PyDict_GetItemWithError in {dict_rs}"
        text = text.replace(
            target,
            target
            + "\n    pub fn PyDict_GetItemRef(dp: *mut PyObject, key: *mut PyObject, result: *mut *mut PyObject) -> c_int;",
            1,
        )
    if "PyDict_NextEntryRef" not in text:
        pattern = r"(pub fn PyDict_Next\([^;]*\)\s*->\s*c_int;)"
        m = re.search(pattern, text, re.S)
        assert m, f"Could not find PyDict_Next in {dict_rs}"
        decl = (
            "\n    pub fn PyDict_NextEntryRef(\n"
            "        mp: *mut PyObject,\n"
            "        pos: *mut Py_ssize_t,\n"
            "        key: *mut *mut PyObject,\n"
            "        value: *mut *mut PyObject,\n"
            "    ) -> c_int;\n"
            "    pub fn _PyDict_BorrowNext(\n"
            "        mp: *mut PyObject,\n"
            "        pos: *mut Py_ssize_t,\n"
            "        key: *mut *mut PyObject,\n"
            "        value: *mut *mut PyObject,\n"
            "    ) -> c_int;"
        )
        text = text[: m.end()] + decl + text[m.end() :]
    dict_rs.write_text(text, encoding="utf-8")

    # 4. src/compat/py_3_13.rs: route compat::PyDict_GetItemRef and PyList_GetItemRef directly
    compat_file = crate_dir / "src" / "compat" / "py_3_13.rs"
    if compat_file.is_file():
        text = compat_file.read_text(encoding="utf-8")
        # Replace body of compat PyDict_GetItemRef
        text = re.sub(
            r"(pub unsafe fn PyDict_GetItemRef\(\s*dp: \*mut crate::PyObject,\s*key: \*mut crate::PyObject,\s*result: \*mut \*mut crate::PyObject,\s*\)\s*->\s*(?:core::ffi|std::ffi|std::os::raw)::c_int\s*\{)(.*?)(\n\s*\}\n\);)",
            r"\1\n        crate::PyDict_GetItemRef(dp, key, result)\3",
            text,
            count=1,
            flags=re.S,
        )
        # Replace body of compat PyList_GetItemRef
        text = re.sub(
            r"(pub unsafe fn PyList_GetItemRef\(\s*arg1: \*mut crate::PyObject,\s*arg2: crate::Py_ssize_t,\s*\)\s*->\s*\*mut crate::PyObject\s*\{)(.*?)(\n\s*\}\n\);)",
            r"\1\n        crate::PyList_GetItemRef(arg1, arg2)\3",
            text,
            count=1,
            flags=re.S,
        )
        compat_file.write_text(text, encoding="utf-8")

    # 5. src/refcount.rs: inline PyJIT 64-bit Py_INCREF / Py_DECREF / Py_REFCNT / Py_NewRef / Py_XNewRef
    # Matches PyJIT's Include/object.h & Include/refcount.h bit-for-bit:
    #   - 64-bit non-GIL-disabled PyObject has 32-bit uint32_t ob_refcnt at offset 0 (little-endian)
    #     or offset 4 (big-endian); upper 32 bits hold ob_gc_refs/ob_gc_bits/ob_flags and MUST NOT
    #     be clobbered or tested against zero.
    #   - _Py_IMMORTAL_INITIAL_REFCNT = 3u32 << 30 (0xC000_0000): skip incref if cur >= 3u32 << 30.
    #   - _Py_IMMORTAL_MINIMUM_REFCNT = 1u32 << 31 (0x8000_0000): skip decref if (cur as i32) < 0.
    #   - On decref reaching 0, call _Py_Dealloc(op) on the cold path.
    # Works for both abi3 (Py_LIMITED_API) and non-limited PyJIT wheels (all wheels are PyJIT-specific).
    refcount_rs = crate_dir / "src" / "refcount.rs"
    if refcount_rs.is_file():
        _patch_refcount_rs(refcount_rs)


def _replace_fn_body(text: str, signature_re: str, new_body: str, label: str) -> str:
    """Replace the `{ ... }` body of a Rust function matching `signature_re`."""
    m = re.search(signature_re, text)
    assert m, f"Could not locate {label}"
    open_idx = text.index("{", m.end() - 1)
    depth = 0
    idx = open_idx
    while idx < len(text):
        ch = text[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                orig_inner = text[open_idx + 1 : idx]
                replacement = new_body.replace("__ORIG_BODY__", orig_inner)
                return text[: open_idx + 1] + replacement + text[idx:]
        idx += 1
    raise ValueError(f"Unbalanced braces while patching {label}")


def _patch_refcount_rs(refcount_rs: Path) -> None:
    text = refcount_rs.read_text(encoding="utf-8")
    if "_pyjit_dealloc_cold" in text:
        return

    # Silence dead_code / unused_imports warnings for fallback externs (_Py_IncRef/_Py_DecRef/_Py_IsImmortal)
    text = "#![allow(dead_code, unused_imports)]\n" + text

    pyjit_cfg = (
        'all(\n'
        '        target_pointer_width = "64",\n'
        '        not(Py_GIL_DISABLED),\n'
        '        not(py_sys_config = "Py_REF_DEBUG"),\n'
        '        not(PyPy),\n'
        '        not(GraalPy),\n'
        '    )'
    )

    # Inject #[cold] dealloc helper right before Py_INCREF
    cold_helper = (
        "\n#[cold]\n"
        "#[inline]\n"
        "unsafe fn _pyjit_dealloc_cold(op: *mut PyObject) {\n"
        "    _Py_Dealloc(op);\n"
        "}\n\n"
    )
    inc_anchor = "#[inline(always)]\npub unsafe fn Py_INCREF("
    assert inc_anchor in text, f"Could not find Py_INCREF anchor in {refcount_rs}"
    text = text.replace(inc_anchor, cold_helper + inc_anchor, 1)

    # Patch Py_REFCNT to read the 32-bit ob_refcnt field (not 64-bit union with ob_flags!)
    rc_body = (
        f"\n    #[cfg({pyjit_cfg})]\n"
        "    {\n"
        '        #[cfg(target_endian = "little")]\n'
        "        let refcnt_ptr = ob as *const u32;\n"
        '        #[cfg(target_endian = "big")]\n'
        "        let refcnt_ptr = (ob as *const u32).add(1);\n"
        "        (*refcnt_ptr) as Py_ssize_t\n"
        "    }\n"
        f"    #[cfg(not({pyjit_cfg}))]\n"
        "    {\n"
        "__ORIG_BODY__"
        "    }\n"
    )
    text = _replace_fn_body(
        text,
        r"pub unsafe fn Py_REFCNT\(ob: \*mut PyObject\) -> Py_ssize_t \{",
        rc_body,
        f"Py_REFCNT in {refcount_rs}",
    )

    # Patch Py_INCREF: exact match to PyJIT Include/refcount.h (32-bit ob_refcnt, >= 3u32 << 30)
    inc_body = (
        f"\n    #[cfg({pyjit_cfg})]\n"
        "    {\n"
        '        #[cfg(target_endian = "little")]\n'
        "        let refcnt_ptr = op as *mut u32;\n"
        '        #[cfg(target_endian = "big")]\n'
        "        let refcnt_ptr = (op as *mut u32).add(1);\n"
        "        let cur_refcnt = *refcnt_ptr;\n"
        "        if cur_refcnt >= (3u32 << 30) {\n"
        "            return;\n"
        "        }\n"
        "        *refcnt_ptr = cur_refcnt.wrapping_add(1);\n"
        "    }\n"
        f"    #[cfg(not({pyjit_cfg}))]\n"
        "    {\n"
        "__ORIG_BODY__"
        "    }\n"
    )
    text = _replace_fn_body(
        text,
        r"pub unsafe fn Py_INCREF\(op: \*mut PyObject\) \{",
        inc_body,
        f"Py_INCREF in {refcount_rs}",
    )

    # Patch Py_DECREF: exact match to PyJIT Include/refcount.h (32-bit ob_refcnt, (cur as i32) < 0)
    dec_body = (
        f"\n    #[cfg({pyjit_cfg})]\n"
        "    {\n"
        '        #[cfg(target_endian = "little")]\n'
        "        let refcnt_ptr = op as *mut u32;\n"
        '        #[cfg(target_endian = "big")]\n'
        "        let refcnt_ptr = (op as *mut u32).add(1);\n"
        "        let cur_refcnt = *refcnt_ptr;\n"
        "        if (cur_refcnt as i32) < 0 {\n"
        "            return;\n"
        "        }\n"
        "        let new_refcnt = cur_refcnt.wrapping_sub(1);\n"
        "        *refcnt_ptr = new_refcnt;\n"
        "        if new_refcnt == 0 {\n"
        "            _pyjit_dealloc_cold(op);\n"
        "        }\n"
        "    }\n"
        f"    #[cfg(not({pyjit_cfg}))]\n"
        "    {\n"
        "__ORIG_BODY__"
        "    }\n"
    )
    text = _replace_fn_body(
        text,
        r"pub unsafe fn Py_DECREF\(op: \*mut PyObject\) \{",
        dec_body,
        f"Py_DECREF in {refcount_rs}",
    )

    # Inline Py_NewRef / Py_XNewRef on PyJIT even under Py_LIMITED_API
    old_ext_nr = "#[cfg(all(Py_3_10, Py_LIMITED_API, not(PyPy)))]"
    new_ext_nr = (
        f"#[cfg(all(Py_3_10, Py_LIMITED_API, not(PyPy), not({pyjit_cfg})))]"
    )
    old_inl_nr = "#[cfg(all(Py_3_10, any(not(Py_LIMITED_API), PyPy)))]"
    new_inl_nr = (
        f"#[cfg(all(Py_3_10, any(not(Py_LIMITED_API), PyPy, {pyjit_cfg})))]"
    )
    if old_ext_nr in text and old_inl_nr in text:
        text = text.replace(old_ext_nr, new_ext_nr)
        text = text.replace(old_inl_nr, new_inl_nr)

    refcount_rs.write_text(text, encoding="utf-8")


def patch_pyo3(crate_dir: Path) -> None:
    """Patch pyo3 to avoid removed PyTuple_GetItem, PyDict_Next, PyList_GetItem, PyDict_GetItemWithError."""
    # 1. src/types/tuple.rs
    tuple_rs = crate_dir / "src" / "types" / "tuple.rs"
    text = tuple_rs.read_text(encoding="utf-8")

    # Own-ref fast paths for get_item & get_item_unchecked (no borrow stack pressure)
    old_get_item = """    fn get_item(&self, index: usize) -> PyResult<Bound<'py, PyAny>> {
        self.get_borrowed_item(index).map(Borrowed::to_owned)
    }"""
    new_get_item = """    fn get_item(&self, index: usize) -> PyResult<Bound<'py, PyAny>> {
        unsafe {
            ffi::PyTuple_GetItemRef(self.as_ptr(), index as Py_ssize_t)
                .assume_owned_or_err(self.py())
        }
    }"""
    if old_get_item in text:
        text = text.replace(old_get_item, new_get_item, 1)

    old_get_item_unchecked = """    unsafe fn get_item_unchecked(&self, index: usize) -> Bound<'py, PyAny> {
        unsafe { self.get_borrowed_item_unchecked(index).to_owned() }
    }"""
    new_get_item_unchecked = """    unsafe fn get_item_unchecked(&self, index: usize) -> Bound<'py, PyAny> {
        unsafe {
            ffi::PyTuple_GetItemRef(self.as_ptr(), index as Py_ssize_t)
                .assume_owned_unchecked(self.py())
        }
    }"""
    if old_get_item_unchecked in text:
        text = text.replace(old_get_item_unchecked, new_get_item_unchecked, 1)

    # Borrowed tuple getters: use zero-cost _PyTuple_BorrowItem / _PyTuple_BorrowItemUnchecked
    # (0 INCREF / 0 _PyBorrow_Keep / 0 DECREF for objects & small ints; scoped borrow for inline floats/big ints)
    old_borrowed = """    fn get_borrowed_item(self, index: usize) -> PyResult<Borrowed<'a, 'py, PyAny>> {
        unsafe {
            ffi::PyTuple_GetItem(self.as_ptr(), index as Py_ssize_t)
                .assume_borrowed_or_err(self.py())
        }
    }"""
    new_borrowed = """    fn get_borrowed_item(self, index: usize) -> PyResult<Borrowed<'a, 'py, PyAny>> {
        unsafe {
            ffi::_PyTuple_BorrowItem(self.as_ptr(), index as Py_ssize_t)
                .assume_borrowed_or_err(self.py())
        }
    }"""
    assert old_borrowed in text, f"Could not patch get_borrowed_item in {tuple_rs}"
    text = text.replace(old_borrowed, new_borrowed, 1)

    # Replace remaining ffi::PyTuple_GetItem / ffi::PyTuple_GET_ITEM in get_borrowed_item_unchecked
    text = re.sub(
        r"ffi::PyTuple_GetItem\(([^,]+),\s*([^)]+)\)\s*\.assume_borrowed_unchecked\(([^)]+)\)",
        r"ffi::_PyTuple_BorrowItemUnchecked(\1, \2).assume_borrowed_unchecked(\3)",
        text,
    )
    text = re.sub(
        r"ffi::PyTuple_GET_ITEM\(([^,]+),\s*([^)]+)\)\s*\.assume_borrowed_unchecked\(([^)]+)\)",
        r"ffi::_PyTuple_BorrowItemUnchecked(\1, \2).assume_borrowed_unchecked(\3)",
        text,
    )
    tuple_rs.write_text(text, encoding="utf-8")

    # 2. src/types/dict.rs
    dict_rs = crate_dir / "src" / "types" / "dict.rs"
    text = dict_rs.read_text(encoding="utf-8")

    # BoundDictIterator: use PyDict_NextEntryRef directly (zero _PyBorrow_Keep!)
    old_bound_next = """                if unsafe { ffi::PyDict_Next(dict.as_ptr(), ppos, &mut key, &mut value) != 0 } {
                    *remaining -= 1;
                    let py = dict.py();
                    // Safety:
                    // - PyDict_Next returns borrowed values
                    // - we have already checked that `PyDict_Next` succeeded, so we can assume these to be non-null
                    Some((
                        unsafe { key.assume_borrowed_unchecked(py).to_owned() },
                        unsafe { value.assume_borrowed_unchecked(py).to_owned() },
                    ))
                } else {"""
    new_bound_next = """                if unsafe { ffi::PyDict_NextEntryRef(dict.as_ptr(), ppos, &mut key, &mut value) > 0 } {
                    *remaining -= 1;
                    let py = dict.py();
                    // Safety: PyDict_NextEntryRef returns new owning references when > 0
                    Some((
                        unsafe { key.assume_owned_unchecked(py) },
                        unsafe { value.assume_owned_unchecked(py) },
                    ))
                } else {"""
    assert old_bound_next in text, f"Could not patch BoundDictIterator in {dict_rs}"
    text = text.replace(old_bound_next, new_bound_next, 1)

    # BorrowedDictIter: use zero-cost _PyDict_BorrowNext (0 INCREF / 0 _PyBorrow_Keep for objects & small ints)
    old_borrowed_next = """            if unsafe { ffi::PyDict_Next(self.dict.as_ptr(), &mut self.ppos, &mut key, &mut value) }
                != 0
            {
                let py = self.dict.py();
                self.len -= 1;
                // Safety:
                // - PyDict_Next returns borrowed values
                // - we have already checked that `PyDict_Next` succeeded, so we can assume these to be non-null
                Some(unsafe {
                    (
                        key.assume_borrowed_unchecked(py),
                        value.assume_borrowed_unchecked(py),
                    )
                })
            } else {"""
    new_borrowed_next = """            if unsafe { ffi::_PyDict_BorrowNext(self.dict.as_ptr(), &mut self.ppos, &mut key, &mut value) }
                != 0
            {
                let py = self.dict.py();
                self.len -= 1;
                // Safety: _PyDict_BorrowNext returns borrowed refs (zero-copy for objects & small ints, scoped for inline scalars)
                Some(unsafe {
                    (
                        key.assume_borrowed_unchecked(py),
                        value.assume_borrowed_unchecked(py),
                    )
                })
            } else {"""
    if old_borrowed_next in text:
        text = text.replace(old_borrowed_next, new_borrowed_next, 1)
    else:
        # Fallback regex for minor whitespace differences in older pyo3 0.2x
        text = re.sub(
            r"ffi::PyDict_Next\(([^,]+),\s*([^,]+),\s*&mut key,\s*&mut value\)",
            r"ffi::_PyDict_BorrowNext(\1, \2, &mut key, &mut value)",
            text,
        )
    dict_rs.write_text(text, encoding="utf-8")

    # 3. Older pyo3 (<0.24) direct PyDict_GetItemWithError / PyList_GetItem calls if any
    list_rs = crate_dir / "src" / "types" / "list.rs"
    ltext = list_rs.read_text(encoding="utf-8")
    if "ffi::PyList_GetItem(" in ltext and "compat::PyList_GetItemRef" not in ltext:
        ltext = ltext.replace(
            "ffi::PyList_GetItem(",
            "ffi::PyList_GetItemRef(",
        )
        list_rs.write_text(ltext, encoding="utf-8")


def prepare(version: str, work_dir: Path, force: bool = False) -> dict[str, str]:
    out_root = work_dir / "pyo3-patched" / version
    pyo3_dst = out_root / "pyo3"
    ffi_dst = out_root / "pyo3-ffi"
    stamp = out_root / ".pyjit-patched-v4"

    if stamp.is_file() and not force:
        return {"version": version, "pyo3": str(pyo3_dst), "pyo3-ffi": str(ffi_dst)}

    pyo3_src = find_registry_crate("pyo3", version)
    ffi_src = find_registry_crate("pyo3-ffi", version)

    if out_root.exists():
        shutil.rmtree(out_root)
    out_root.mkdir(parents=True, exist_ok=True)
    shutil.copytree(pyo3_src, pyo3_dst)
    shutil.copytree(ffi_src, ffi_dst)

    patch_pyo3_ffi(ffi_dst)
    patch_pyo3(pyo3_dst)
    stamp.write_text(f"patched pyo3 {version}\n", encoding="utf-8")
    return {"version": version, "pyo3": str(pyo3_dst), "pyo3-ffi": str(ffi_dst)}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", help="Explicit pyo3 version (e.g. 0.29.0)")
    parser.add_argument(
        "--cargo-lock", type=Path, help="Auto-detect pyo3 version from Cargo.lock"
    )
    parser.add_argument("--work-dir", type=Path, default=DEFAULT_WORK_DIR)
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()

    version = args.version
    if not version:
        if not args.cargo_lock:
            parser.error("Provide --version or --cargo-lock")
        version = detect_pyo3_version(args.cargo_lock)

    res = prepare(version, args.work_dir, force=args.force)
    if args.json:
        print(json.dumps(res))
    else:
        print(
            f'--config \'patch.crates-io.pyo3.path="{res["pyo3"]}"\' '
            f'--config \'patch.crates-io.pyo3-ffi.path="{res["pyo3-ffi"]}"\''
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
