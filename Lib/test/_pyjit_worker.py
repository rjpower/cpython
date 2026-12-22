"""Reusable persistent Python child worker for PyJIT trace tests.

Eliminates redundant PYTHON_JIT=always / PYTHONMALLOC=debug interpreter startup
overhead across multi-case trace tests while executing every snippet inside a
freshly compiled module namespace with isolated code objects and trace entries.

The driver loop itself runs entirely in C (deque(map(handle, iter(readline, ""))))
with zero Python backedge bytecodes so PYTHON_TRACE=always can never arm or
record the worker harness itself.
"""

import atexit
import json
import os
import subprocess
import sys
import tempfile


_DRIVER = r"""
import collections
import contextlib
import gc
import io
import json
import linecache
import os
import sys
import traceback

try:
    import _testinternalcapi as _capi
except ImportError:
    _capi = None

proto_in = sys.stdin
proto_out = sys.stdout
log_dir = os.environ.get("_PYJIT_WORKER_LOG_DIR", "")
default_reclimit = sys.getrecursionlimit()
default_trace_cfg = None
if _capi is not None and hasattr(_capi, "trace_info") and hasattr(_capi, "trace_configure"):
    _ti = _capi.trace_info()
    # trace_info() -> (mode, t_loop, dead, freed); mode==2 is PYTHON_TRACE=always
    default_trace_cfg = (_ti[1], 1 if _ti[0] == 2 else -1)


def _read_log_pair(name):
    path = os.path.join(log_dir, name)
    with open(path, encoding="utf-8", errors="replace") as f:
        return name, f.read()


def _handle(raw):
    req = json.loads(raw)
    script = req["script"]
    before = set(os.listdir(log_dir)) if log_dir else None
    buf = io.StringIO()
    ns = {"__name__": "__main__"}
    ok = True
    tb = ""
    linecache.cache["<string>"] = (len(script), None, script.splitlines(True), "<string>")
    try:
        code = compile(script, "<string>", "exec")
        with contextlib.redirect_stdout(buf):
            exec(code, ns)
    except SystemExit as exc:
        if exc.code not in (None, 0):
            ok = False
            tb = traceback.format_exc()
    except BaseException:
        ok = False
        tb = traceback.format_exc()
    finally:
        ns.clear()
        linecache.cache.pop("<string>", None)
        sys.setrecursionlimit(default_reclimit)
        if default_trace_cfg is not None:
            _capi.trace_configure(*default_trace_cfg)
        gc.collect()
    resp = {"ok": ok, "lines": buf.getvalue().splitlines(), "tb": tb}
    if log_dir:
        new_names = sorted(set(os.listdir(log_dir)) - before)
        resp["logs"] = dict(map(_read_log_pair, new_names))
    proto_out.write(json.dumps(resp) + "\n")
    proto_out.flush()


collections.deque(map(_handle, iter(proto_in.readline, "")), maxlen=0)
"""


class TraceWorker:
    """Persistent child process that runs snippets in fresh exec namespaces."""

    def __init__(self, env_overrides, extra_args=(), capture_trace_logs=False):
        self.env_overrides = dict(env_overrides)
        self.extra_args = tuple(extra_args)
        self.capture_trace_logs = capture_trace_logs
        self._tmpdir = None
        self._proc = None

    def _ensure_started(self):
        if self._proc is not None and self._proc.poll() is None:
            return
        self.close()
        env = os.environ.copy()
        env.update(self.env_overrides)
        args = [sys.executable, *self.extra_args]
        if self.capture_trace_logs:
            self._tmpdir = tempfile.TemporaryDirectory(prefix="pyjit_trace_worker_")
            env["_PYJIT_WORKER_LOG_DIR"] = self._tmpdir.name
            args.extend(["-X", f"trace_log={self._tmpdir.name}"])
        args.extend(["-c", _DRIVER])
        self._proc = subprocess.Popen(
            args,
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

    def run(self, script):
        """Execute *script* and return (stdout_lines, new_trace_logs_dict)."""
        self._ensure_started()
        proc = self._proc
        try:
            proc.stdin.write(json.dumps({"script": script}) + "\n")
            proc.stdin.flush()
            resp_line = proc.stdout.readline()
        except BrokenPipeError:
            resp_line = ""

        if not resp_line:
            err = ""
            rc = proc.poll()
            try:
                _, err = proc.communicate(timeout=5)
                rc = proc.returncode
            except Exception:
                pass
            self.close()
            raise AssertionError(
                f"Persistent trace worker exited unexpectedly (rc={rc}):\n{err}"
            )

        resp = json.loads(resp_line)
        if not resp["ok"]:
            raise AssertionError(
                f"Snippet failed in persistent trace worker:\n{resp['tb']}"
            )
        return resp["lines"], resp.get("logs", {})

    def close(self):
        proc = self._proc
        self._proc = None
        if proc is not None:
            try:
                if proc.stdin is not None:
                    proc.stdin.close()
            except OSError:
                pass
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
            for stream in (proc.stdout, proc.stderr):
                if stream is not None:
                    try:
                        stream.close()
                    except OSError:
                        pass
        tmpdir = self._tmpdir
        self._tmpdir = None
        if tmpdir is not None:
            tmpdir.cleanup()


class WorkerPool:
    """Lazy cache of TraceWorker instances keyed by (env_items, extra_args, logs)."""

    def __init__(self):
        self._workers = {}
        atexit.register(self.close_all)

    def get(self, env_overrides, extra_args=(), capture_trace_logs=False):
        key = (
            tuple(sorted(env_overrides.items())),
            tuple(extra_args),
            bool(capture_trace_logs),
        )
        worker = self._workers.get(key)
        if worker is None:
            worker = TraceWorker(
                env_overrides,
                extra_args=extra_args,
                capture_trace_logs=capture_trace_logs,
            )
            self._workers[key] = worker
        return worker

    def close_all(self):
        workers = list(self._workers.values())
        self._workers.clear()
        for w in workers:
            w.close()
