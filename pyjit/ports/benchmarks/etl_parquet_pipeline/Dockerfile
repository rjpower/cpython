# syntax=docker/dockerfile:1
FROM pyjit-bench-base:latest

ARG PYJIT_PREFIX=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix

USER root

RUN --mount=type=bind,from=arrow_cpp,target=/opt/arrow-cpp \
    uv venv --python 3.15.1 /opt/upstream-venv && \
    CMAKE_PREFIX_PATH=/opt/arrow-cpp \
    PYARROW_BUNDLE_ARROW_CPP=1 \
    PYARROW_CMAKE_GENERATOR=Ninja \
    PYARROW_PARALLEL=4 \
    PYARROW_WITH_PARQUET=1 \
    PYARROW_WITH_DATASET=1 \
    PYARROW_WITH_ACERO=1 \
    PYARROW_WITH_JSON=1 \
    PYARROW_WITH_CSV=1 \
    PYARROW_WITH_IPC=1 \
    uv pip install --python /opt/upstream-venv/bin/python \
      pyarrow==23.0.1 && \
    CC=clang-21 CXX=clang++-21 \
    CFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    CXXFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    uv pip install --python /opt/upstream-venv/bin/python \
      --no-binary zstandard,msgspec,xxhash \
      zstandard==0.25.0 \
      msgspec==0.20.0 \
      xxhash==3.6.0 && \
    chmod -R a+rX /opt/upstream-venv

RUN --mount=type=bind,from=wheelhouse,target=/wheelhouse \
    --mount=type=bind,from=pyjit,target=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix \
    uv venv --python-preference system --python "${PYJIT_PREFIX}/bin/python3.16" /opt/pyjit-venv && \
    uv pip install --python /opt/pyjit-venv/bin/python \
      --find-links /wheelhouse --only-binary :all: \
      pyarrow==23.0.1 \
      zstandard==0.25.0 \
      msgspec==0.20.0 \
      xxhash==3.6.0 && \
    chmod -R a+rX /opt/pyjit-venv

COPY --chown=1001:1001 bench.py /bench/bench.py

USER 1001:1001
WORKDIR /bench
ENTRYPOINT ["/opt/upstream-venv/bin/python", "/bench/bench.py"]
