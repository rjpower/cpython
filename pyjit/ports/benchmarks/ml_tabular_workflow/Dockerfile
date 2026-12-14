# syntax=docker/dockerfile:1
FROM pyjit-bench-fortran:latest

ARG PYJIT_PREFIX=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix

USER root

ENV OPENBLAS_NUM_THREADS=1 \
    OMP_NUM_THREADS=1 \
    MKL_NUM_THREADS=1 \
    NUMEXPR_NUM_THREADS=1

RUN uv venv --python 3.15.1 /opt/upstream-venv && \
    uv pip install --python /opt/upstream-venv/bin/python \
      meson-python meson ninja cython pybind11 pythran gast packaging setuptools wheel && \
    CC=gcc CXX=g++ \
    CFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    CXXFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    uv pip install --python /opt/upstream-venv/bin/python --no-build-isolation --no-binary numpy \
      numpy==2.3.5 && \
    CC=gcc CXX=g++ \
    CFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    CXXFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    uv pip install --python /opt/upstream-venv/bin/python --no-build-isolation --no-binary scipy \
      scipy==1.17.0 && \
    CC=gcc CXX=g++ \
    CFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    CXXFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    uv pip install --python /opt/upstream-venv/bin/python --no-build-isolation --no-binary scikit-learn \
      scikit-learn==1.8.0 && \
    chmod -R a+rX /opt/upstream-venv

RUN --mount=type=bind,from=wheelhouse,target=/wheelhouse \
    --mount=type=bind,from=pyjit,target=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix \
    uv venv --python-preference system --python "${PYJIT_PREFIX}/bin/python3.16" /opt/pyjit-venv && \
    uv pip install --python /opt/pyjit-venv/bin/python \
      --find-links /wheelhouse --only-binary :all: \
      numpy==2.3.5 \
      scipy==1.17.0 \
      scikit-learn==1.8.0 && \
    chmod -R a+rX /opt/pyjit-venv

COPY --chown=1001:1001 bench.py /bench/bench.py

USER 1001:1001
WORKDIR /bench
ENTRYPOINT ["/opt/upstream-venv/bin/python", "/bench/bench.py"]
