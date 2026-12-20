# syntax=docker/dockerfile:1
ARG BENCH_BASE_IMAGE=pyjit-bench-base-main:latest
FROM ${BENCH_BASE_IMAGE}

ARG PYJIT_PREFIX=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix
ARG UPSTREAM_PYTHON=/opt/upstream-main/bin/python3.16
ARG UPSTREAM_VENV_PREF=system

USER root

RUN uv venv --python-preference "${UPSTREAM_VENV_PREF}" --python "${UPSTREAM_PYTHON}" /opt/upstream-venv && \
    CC=clang-21 CXX=clang++-21 \
    CFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    CXXFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    PYO3_USE_ABI3_FORWARD_COMPATIBILITY=1 \
    PYO3_USE_STABLE_ABI_FORWARD_COMPATIBILITY=1 \
    uv pip install --python /opt/upstream-venv/bin/python \
      --no-binary msgspec \
      orjson==3.11.9 \
      pydantic==2.14.0 \
      pydantic-core==2.50.0 \
      msgspec==0.20.0 && \
    chmod -R a+rX /opt/upstream-venv

RUN --mount=type=bind,from=wheelhouse,target=/wheelhouse \
    --mount=type=bind,from=pyjit,target=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix \
    uv venv --python-preference system --python "${PYJIT_PREFIX}/bin/python3.16" /opt/pyjit-venv && \
    uv pip install --python /opt/pyjit-venv/bin/python \
      --find-links /wheelhouse --only-binary :all: \
      orjson==3.11.9 \
      pydantic==2.14.0 \
      pydantic-core==2.50.0 \
      msgspec==0.20.0 && \
    chmod -R a+rX /opt/pyjit-venv

COPY --chown=1001:1001 bench.py /bench/bench.py

USER 1001:1001
WORKDIR /bench
ENTRYPOINT ["/opt/upstream-venv/bin/python", "/bench/bench.py"]
