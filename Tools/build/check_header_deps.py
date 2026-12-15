"""Check that every object's rule names the files under Python/ it includes.

The Makefile lists the dependencies on Python/*.h by hand, so an object whose
source includes one of these headers (directly or through another header)
and whose rule does not name it is not rebuilt when the header changes. This
script reads the rules from make's database for a build directory and the
includes from the sources, and prints each missing dependency.

Usage: check_header_deps.py [BUILDDIR]
"""

import dataclasses
import functools
import os
import re
import subprocess
import sys

SRCDIR = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
PYTHON_DIR = os.path.join(SRCDIR, "Python")
CLINIC_DIR = os.path.join(PYTHON_DIR, "clinic")
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)
RULE_RE = re.compile(r"^([^#\s][^:=]*?\.o):(?![:=])\s*(.*)$")


@dataclasses.dataclass(frozen=True)
class Missing:
    target: str
    header: str

    def __str__(self):
        return f"{self.target}: missing {os.path.relpath(self.header, SRCDIR)}"


def make_rules(builddir):
    """The prerequisites of each object target in make's database.

    Naming the Makefile as the goal keeps make from remaking it, and -q
    keeps make from running anything.
    """
    database = subprocess.run(
        ["make", "-pq", "-f", "Makefile", "Makefile"],
        cwd=builddir, capture_output=True, encoding="utf-8", errors="replace",
    ).stdout
    files = database.partition("\n# Files\n")[2]
    rules = {}
    for line in files.splitlines():
        match = RULE_RE.match(line)
        if match is None:
            continue
        target, prerequisites = match.groups()
        # make finds a relative prerequisite in the build directory or,
        # through VPATH, in the source directory.
        rules[target] = {
            os.path.normpath(os.path.join(root, name))
            for name in prerequisites.partition("|")[0].split()
            for root in (builddir, SRCDIR)
        }
    if not rules:
        raise RuntimeError(f"make printed no rules for {builddir}")
    return rules


def include_dirs(builddir):
    jit_dir = os.path.join(PYTHON_DIR, "jit")
    return (
        builddir,
        os.path.join(SRCDIR, "Include"),
        os.path.join(SRCDIR, "Include", "internal"),
        os.path.join(SRCDIR, "Include", "internal", "mimalloc"),
        os.path.join(jit_dir, "core", "api"),
        os.path.join(jit_dir, "ir", "api"),
        os.path.join(jit_dir, "generated"),
        os.path.join(jit_dir, "target", "api"),
        os.path.join(jit_dir, "method", "api"),
        os.path.join(jit_dir, "trace", "api"),
    )


def resolve(name, includer, builddir):
    includer_dir = os.path.dirname(includer)
    dirs = [includer_dir]
    if os.path.basename(includer_dir) in ("passes", "platform"):
        dirs.append(os.path.dirname(includer_dir))
    dirs.extend(include_dirs(builddir))
    for directory in dirs:
        path = os.path.normpath(os.path.join(directory, name))
        if os.path.isfile(path):
            return path
    return None


@functools.cache
def direct_includes(path, builddir):
    with open(path, encoding="utf-8", errors="replace") as file:
        text = file.read()
    headers = (resolve(name, path, builddir)
               for name in INCLUDE_RE.findall(text))
    return tuple(header for header in headers if header is not None)


def included_files(source, builddir):
    """Every file that source includes with quotes, transitively.

    Preprocessor conditions are not evaluated: an include under any
    condition counts.
    """
    included = set()
    pending = [source]
    while pending:
        for header in direct_includes(pending.pop(), builddir):
            if header not in included:
                included.add(header)
                pending.append(header)
    return included


def source_of(target, builddir):
    for root in (SRCDIR, builddir):
        source = os.path.join(root, target.removesuffix(".o") + ".c")
        if os.path.isfile(source):
            return source
    return None


def missing_dependencies(builddir):
    builddir = os.path.abspath(builddir)
    missing = []
    for target, prerequisites in sorted(make_rules(builddir).items()):
        source = source_of(target, builddir)
        if source is None:
            continue
        for header in sorted(included_files(source, builddir)):
            if ((os.path.dirname(header) == PYTHON_DIR
                    or (header.startswith(PYTHON_DIR + os.sep)
                        and not header.startswith(CLINIC_DIR + os.sep)))
                    and header not in prerequisites):
                missing.append(Missing(target, header))
    return missing


def main(argv):
    builddir = argv[1] if len(argv) > 1 else os.curdir
    missing = missing_dependencies(builddir)
    for entry in missing:
        print(entry)
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
