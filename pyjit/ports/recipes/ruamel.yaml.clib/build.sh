#!/usr/bin/env bash
set -euo pipefail

# Temporarily hide package-metadata __init__.py so Cython treats _ruamel_yaml.pyx
# as top-level extension module matching _ruamel_yaml.pxd.
mv __init__.py __init__.py.bak
trap 'mv -f __init__.py.bak __init__.py' EXIT
"$BUILDTOOLS_DIR/bin/cython" -3 -o _ruamel_yaml.c _ruamel_yaml.pyx
mv -f __init__.py.bak __init__.py
trap - EXIT

"$BUILD_PY" -m build --wheel --no-isolation --skip-dependency-check --outdir "$DIST_DIR" .
