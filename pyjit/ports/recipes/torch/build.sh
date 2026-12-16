#!/usr/bin/env bash
set -euo pipefail

# Build CPU-only PyTorch wheel against PyJIT inside pyjit-ports-fortran:latest.
# Called by pyjit/ports/build_ports.py with:
#   SRC_TREE, DIST_DIR, PYTHON_EXE, BUILD_PY, BUILDTOOLS_DIR, WHEELHOUSE,
#   WORK_DIR, PORTS_DIR, COMPAT_DIR, RECIPE_DIR, PORT_NAME, PORT_VERSION

export PATH="$(dirname "${BUILD_PY}"):${BUILDTOOLS_DIR}/bin:$(dirname "${PYTHON_EXE}"):${PATH}"

# Enable ccache when available and CCACHE_DIR is configured (accelerates fresh workdirs & rebuilds).
if [ -n "${CCACHE_DIR:-}" ] && command -v ccache >/dev/null 2>&1; then
  export USE_CCACHE=1
  export CMAKE_C_COMPILER_LAUNCHER=ccache
  export CMAKE_CXX_COMPILER_LAUNCHER=ccache
fi

# Persist CMake/Ninja build cache in WORK_DIR (empty on fresh builds).
CMAKE_CACHE_DIR="${WORK_DIR}/cmake-build-${PORT_NAME}-${PORT_VERSION}"
mkdir -p "${CMAKE_CACHE_DIR}"
ln -sfn "${CMAKE_CACHE_DIR}" "${SRC_TREE}/build"

cd "${SRC_TREE}"

# Fast-path packaging when the CMake/Ninja build in WORK_DIR already produced
# libtorch_cpu.so and libtorch_python.so (avoids rebuilding ~2,600 C++ TUs when
# re-packaging or re-verifying against the same patched tree).
if [ -f "${CMAKE_CACHE_DIR}/lib/libtorch_python.so" ] && [ -f "${CMAKE_CACHE_DIR}/lib/libtorch_cpu.so" ]; then
  if [ ! -f "${SRC_TREE}/aten/src/ATen/Config.h" ]; then
    cmake -S "${SRC_TREE}" -B "${CMAKE_CACHE_DIR}"
  fi
  cmake --install "${CMAKE_CACHE_DIR}" --prefix "${SRC_TREE}/torch"
  "${BUILD_PY}" tools/generate_torch_version.py --is-debug=0
  "${BUILD_PY}" -m tools.pyi.gen_pyi \
    --native-functions-path aten/src/ATen/native/native_functions.yaml \
    --tags-path aten/src/ATen/native/tags.yaml \
    --deprecated-functions-path tools/autograd/deprecated.yaml
  "${BUILD_PY}" torch/utils/data/datapipes/gen_pyi.py
  exec "${BUILD_PY}" -c "
import runpy, sys, tools.build_pytorch_libs
tools.build_pytorch_libs.build_pytorch = lambda *a, **kw: None
sys.argv = ['setup.py', 'bdist_wheel', '--dist-dir', sys.argv[1]]
runpy.run_path('setup.py', run_name='__main__')
" "${DIST_DIR}"
fi

exec "${BUILD_PY}" -m build \
  --wheel \
  --no-isolation \
  --skip-dependency-check \
  --outdir "${DIST_DIR}" \
  "${SRC_TREE}"
