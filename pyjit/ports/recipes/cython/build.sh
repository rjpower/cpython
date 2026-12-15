#!/usr/bin/env bash
set -euo pipefail

# Apply the shared PyJIT Cython compatibility patch to Cython's own source tree
# so setup.py compiles Cython's native speedup extensions with PyJIT support.
patch -p1 -d "${SRC_TREE}" -i "${PORTS_DIR}/patches/cython/0001-cython-pyjit-compat.patch"

"${BUILD_PY}" -m build --wheel --no-isolation --skip-dependency-check --outdir "${DIST_DIR}" "${SRC_TREE}"
