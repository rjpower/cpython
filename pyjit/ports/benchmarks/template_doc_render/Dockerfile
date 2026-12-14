# syntax=docker/dockerfile:1
FROM pyjit-bench-base:latest

ARG PYJIT_PREFIX=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix

USER root

RUN uv venv --python 3.15.1 /opt/upstream-venv && \
    CC=clang-21 CXX=clang++-21 \
    CFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    CXXFLAGS="-O3 -DNDEBUG -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" \
    PYYAML_FORCE_LIBYAML=1 \
    uv pip install --python /opt/upstream-venv/bin/python \
      --no-binary lxml,pyyaml,markupsafe \
      markupsafe==3.0.3 \
      jinja2==3.1.6 \
      pyyaml==6.0.3 \
      lxml==6.1.3 && \
    chmod -R a+rX /opt/upstream-venv

RUN --mount=type=bind,from=wheelhouse,target=/wheelhouse \
    --mount=type=bind,from=pyjit,target=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix \
    uv venv --python-preference system --python "${PYJIT_PREFIX}/bin/python3.16" /opt/pyjit-venv && \
    uv pip install --python /opt/pyjit-venv/bin/python \
      --find-links /wheelhouse --only-binary :all: \
      markupsafe==3.0.3 \
      jinja2==3.1.6 \
      pyyaml==6.0.3 \
      lxml==6.1.3 && \
    chmod -R a+rX /opt/pyjit-venv

COPY --chown=1001:1001 bench.py /bench/bench.py

USER 1001:1001
WORKDIR /bench
ENTRYPOINT ["/opt/upstream-venv/bin/python", "/bench/bench.py"]
