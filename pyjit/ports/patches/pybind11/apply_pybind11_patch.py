#!/usr/bin/env python3
"""Apply PyJIT compatibility patch to an installed pybind11 package (2.x/3.x).

On PyJIT (`Py_VALUE_COMPAT`), `PyCFunctionObject` is opaque, so pybind11's direct
`func->m_ml->ml_doc` access in `cpp_function::initialize_generic` does not compile.
Instead, install the docstring directly on the `function_record`'s `PyMethodDef`.
"""

from __future__ import annotations

import argparse
import subprocess
from pathlib import Path

OLD_SNIPPET = """        auto *func = reinterpret_cast<PyCFunctionObject *>(m_ptr);
        // Install docstring if it's non-empty (when at least one option is enabled)
        auto *doc = signatures.empty() ? nullptr : PYBIND11_COMPAT_STRDUP(signatures.c_str());
        std::free(const_cast<char *>(PYBIND11_PYCFUNCTION_GET_DOC(func)));
        PYBIND11_PYCFUNCTION_SET_DOC(func, doc);

        if (rec->is_method) {
            m_ptr = PYBIND11_INSTANCE_METHOD_NEW(m_ptr, rec->scope.ptr());
            if (!m_ptr) {
                pybind11_fail(
                    "cpp_function::cpp_function(): Could not allocate instance method object");
            }
            Py_DECREF(func);
        }"""

NEW_SNIPPET = """        // Install docstring if it's non-empty (when at least one option is enabled)
        auto *doc = signatures.empty() ? nullptr : PYBIND11_COMPAT_STRDUP(signatures.c_str());
#ifdef Py_VALUE_COMPAT
        PyObject *orig_func = m_ptr;
        PyMethodDef *method_def = nullptr;
        for (auto *it = chain_start; it != nullptr; it = it->next) {
            if (it->def != nullptr) {
                method_def = it->def;
                break;
            }
        }
        if (method_def != nullptr) {
            std::free(const_cast<char *>(method_def->ml_doc));
            method_def->ml_doc = doc;
        } else {
            std::free(doc);
        }
#else
        auto *func = reinterpret_cast<PyCFunctionObject *>(m_ptr);
        PyObject *orig_func = reinterpret_cast<PyObject *>(func);
        std::free(const_cast<char *>(PYBIND11_PYCFUNCTION_GET_DOC(func)));
        PYBIND11_PYCFUNCTION_SET_DOC(func, doc);
#endif

        if (rec->is_method) {
            m_ptr = PYBIND11_INSTANCE_METHOD_NEW(m_ptr, rec->scope.ptr());
            if (!m_ptr) {
                pybind11_fail(
                    "cpp_function::cpp_function(): Could not allocate instance method object");
            }
            Py_DECREF(orig_func);
        }"""


OLD_SEQ_FAST = """class sequence_fast_readonly {
protected:
    using iterator_category = std::random_access_iterator_tag;
    using value_type = handle;
    using reference = const handle; // PR #3263
    using pointer = arrow_proxy<const handle>;

    sequence_fast_readonly(handle obj, ssize_t n) : ptr(PySequence_Fast_ITEMS(obj.ptr()) + n) {}
    sequence_fast_readonly() = default;

    // NOLINTNEXTLINE(readability-const-return-type) // PR #3263
    reference dereference() const { return *ptr; }
    void increment() { ++ptr; }
    void decrement() { --ptr; }
    void advance(ssize_t n) { ptr += n; }
    bool equal(const sequence_fast_readonly &b) const { return ptr == b.ptr; }
    ssize_t distance_to(const sequence_fast_readonly &b) const { return ptr - b.ptr; }

private:
    PyObject **ptr;
};"""

NEW_SEQ_FAST = """class sequence_fast_readonly {
protected:
    using iterator_category = std::random_access_iterator_tag;
    using value_type = handle;
    using reference = const handle; // PR #3263
    using pointer = arrow_proxy<const handle>;

#ifdef Py_VALUE_COMPAT
    sequence_fast_readonly(handle obj, ssize_t n) : obj(obj), index(n) {}
    sequence_fast_readonly() = default;

    // NOLINTNEXTLINE(readability-const-return-type) // PR #3263
    reference dereference() const {
        PyObject *item = PyList_Check(obj.ptr())
            ? PyList_GetItemRef(obj.ptr(), index)
            : PyTuple_GetItemRef(obj.ptr(), index);
        if (!item) {
            throw error_already_set();
        }
        cur_item = reinterpret_steal<object>(item);
        return cur_item;
    }
    void increment() { ++index; }
    void decrement() { --index; }
    void advance(ssize_t n) { index += n; }
    bool equal(const sequence_fast_readonly &b) const { return index == b.index; }
    ssize_t distance_to(const sequence_fast_readonly &b) const { return index - b.index; }

private:
    handle obj;
    ssize_t index = 0;
    mutable object cur_item;
#else
    sequence_fast_readonly(handle obj, ssize_t n) : ptr(PySequence_Fast_ITEMS(obj.ptr()) + n) {}
    sequence_fast_readonly() = default;

    // NOLINTNEXTLINE(readability-const-return-type) // PR #3263
    reference dereference() const { return *ptr; }
    void increment() { ++ptr; }
    void decrement() { --ptr; }
    void advance(ssize_t n) { ptr += n; }
    bool equal(const sequence_fast_readonly &b) const { return ptr == b.ptr; }
    ssize_t distance_to(const sequence_fast_readonly &b) const { return ptr - b.ptr; }

private:
    PyObject **ptr;
#endif
};"""


def patch_pybind11_h(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    if "Py_VALUE_COMPAT" in text:
        return False
    if OLD_SNIPPET not in text:
        raise RuntimeError(f"Expected pybind11 docstring snippet not found in {path}")
    path.write_text(text.replace(OLD_SNIPPET, NEW_SNIPPET, 1), encoding="utf-8")
    return True


def patch_pytypes_h(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    if "Py_VALUE_COMPAT" in text:
        return False
    if OLD_SEQ_FAST not in text:
        raise RuntimeError(f"Expected sequence_fast_readonly snippet not found in {path}")
    path.write_text(text.replace(OLD_SEQ_FAST, NEW_SEQ_FAST, 1), encoding="utf-8")
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--python", required=True, type=Path)
    args = parser.parse_args()

    pb_dir = Path(
        subprocess.check_output(
            [str(args.python), "-c", "import pybind11, pathlib; print(pathlib.Path(pybind11.__file__).resolve().parent)"],
            text=True,
        ).strip()
    )
    changed = False
    changed |= patch_pybind11_h(pb_dir / "include" / "pybind11" / "pybind11.h")
    changed |= patch_pytypes_h(pb_dir / "include" / "pybind11" / "pytypes.h")
    print(f"[pybind11-patch] {'applied' if changed else 'already applied'} in {pb_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
