#!/usr/bin/env bash
set -euo pipefail

# Build CPU-only jaxlib==0.12.0 wheel against PyJIT using Bazel inside
# pyjit-ports-bazel:latest. Called by pyjit/ports/build_ports.py with:
#   SRC_TREE, DIST_DIR, PYTHON_EXE, WHEELHOUSE, WORK_DIR, RECIPE_DIR

PY_BIN_DIR="$(dirname "${PYTHON_EXE}")"
BAZEL_ROOT="${BAZEL_OUTPUT_USER_ROOT:-${WORK_DIR}/bazel}"
BAZEL_JOBS="${JAXLIB_BAZEL_JOBS:-4}"
CLANG_PATH="${JAXLIB_CLANG_PATH:-/usr/bin/clang}"

# Stage Bazel external-repo PyJIT patches into the jax source tree.
cp "${RECIPE_DIR}/patches/xla-pyjit-nanobind.patch" "${SRC_TREE}/third_party/xla/pyjit_nanobind.patch"
cp "${RECIPE_DIR}/patches/pybind11-bazel-pyjit.patch" "${SRC_TREE}/third_party/py/pybind11_bazel_pyjit.patch"

# Stage PyJIT-built local wheels so rules_python's local_wheels override
# supplies our PyJIT numpy (headers!), ml_dtypes, and scipy wheels.
mkdir -p "${SRC_TREE}/dist"
for pat in "numpy-*.whl" "ml_dtypes-*.whl" "scipy-*.whl"; do
  shopt -s nullglob
  matches=("${WHEELHOUSE}"/${pat})
  shopt -u nullglob
  if [ "${#matches[@]}" -eq 0 ]; then
    echo "ERROR: missing required PyJIT wheel matching ${pat} in ${WHEELHOUSE}" >&2
    exit 1
  fi
  cp "${matches[0]}" "${SRC_TREE}/dist/"
done

cd "${SRC_TREE}"
REPO_PATH="${PY_BIN_DIR}:/usr/local/bin:/usr/bin:/bin"
export PATH="${REPO_PATH}"

"${PYTHON_EXE}" build/build.py build \
  --wheels=jaxlib \
  --output_path="${DIST_DIR}" \
  --python_version=3.15 \
  --clang_path="${CLANG_PATH}" \
  --bazel_startup_options="--output_user_root=${BAZEL_ROOT}" \
  --bazel_options="--jobs=${BAZEL_JOBS}" \
  --bazel_options="--@rules_python//python/config_settings:python_version=3.15" \
  --bazel_options="--repo_env=PATH=${REPO_PATH}" \
  --bazel_options="--repo_env=ML_WHEEL_TYPE=release" \
  --bazel_options="--action_env=JAXLIB_RELEASE=1" \
  --bazel_options="--copt=-DPy_VALUE_BORROW_COMPAT" \
  --bazel_options="--host_copt=-DPy_VALUE_BORROW_COMPAT" \
  --bazel_options="--conlyopt=-Wno-discarded-qualifiers" \
  --bazel_options="--host_conlyopt=-Wno-discarded-qualifiers" \
  --bazel_options="--linkopt=-fuse-ld=lld" \
  --bazel_options="--host_linkopt=-fuse-ld=lld"
