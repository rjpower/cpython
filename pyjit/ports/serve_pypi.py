#!/usr/bin/env python3
"""Lightweight filtering PEP 503 Simple Repository HTTP server for PyJIT ports.

Serves on 127.0.0.1:<port>:
  1. All locally built/repacked wheels from --wheelhouse (native PyJIT-ABI wheels,
     repacked marin-* wheels, prefetched Tier 0 wheels, and pure-Python fallbacks).
  2. For packages NOT in --wheelhouse, proxies & caches:
     - STRICTLY `*-none-any.whl` pure-Python wheels from upstream PyPI, plus
     - Verified Tier 0 `py3-none-manylinux*x86_64*` / `py3-none-linux_x86_64`
       wheels for packages explicitly allowlisted in `tier0.toml`, verified via
       `nm -D -u` to import ZERO `Py*`/`_Py*` symbols before caching/serving.
     ALL other platform wheels, ALL `abi3` wheels, and ALL sdists are stripped so
     `uv pip install --only-binary :all:` can NEVER install an ABI-incompatible wheel.
"""

from __future__ import annotations

import argparse
import hashlib
import html
import html.parser
import os
import re
import socketserver
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler
from pathlib import Path

PORTS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(PORTS_DIR))
import wheel_retag  # noqa: E402

DEFAULT_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_WHEELHOUSE = DEFAULT_BASE / "ports-wheelhouse"
DEFAULT_CACHE = DEFAULT_BASE / "ports-cache"
DEFAULT_TIER0_CONFIG = PORTS_DIR / "tier0.toml"
UPSTREAM_SIMPLE = "https://pypi.org/simple"


def normalize_name(name: str) -> str:
    return re.sub(r"[-_.]+", "-", name).lower().strip("-")


def wheel_dist_name(filename: str) -> str:
    return normalize_name(filename.split("-")[0])


def read_wheel_requires_python(wheel_path: Path) -> str | None:
    try:
        with zipfile.ZipFile(wheel_path, "r") as zf:
            for name in zf.namelist():
                if name.endswith(".dist-info/METADATA"):
                    data = zf.read(name).decode("utf-8", errors="replace")
                    for line in data.splitlines():
                        if not line.strip():
                            break
                        if line.lower().startswith("requires-python:"):
                            return line.split(":", 1)[1].strip()
    except Exception:
        return None
    return None


class _SimpleLinkParser(html.parser.HTMLParser):
    def __init__(self) -> None:
        super().__init__()
        self.links: list[dict[str, str | None]] = []
        self._cur: dict[str, str | None] | None = None

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        if tag.lower() == "a":
            attr_map = dict(attrs)
            self._cur = {
                "href": attr_map.get("href"),
                "requires_python": attr_map.get("data-requires-python"),
                "yanked": attr_map.get("data-yanked"),
                "text": "",
            }

    def handle_data(self, data: str) -> None:
        if self._cur is not None:
            self._cur["text"] = (self._cur["text"] or "") + data

    def handle_endtag(self, tag: str) -> None:
        if tag.lower() == "a" and self._cur is not None:
            self.links.append(self._cur)
            self._cur = None


class WheelIndexState:
    def __init__(
        self,
        wheelhouse: Path,
        cache_dir: Path,
        *,
        upstream: str = UPSTREAM_SIMPLE,
        offline: bool = False,
        tier0_config: Path = DEFAULT_TIER0_CONFIG,
    ) -> None:
        self.wheelhouse = wheelhouse
        self.cache_dir = cache_dir
        self.wheel_cache = cache_dir / "wheels"
        self.wheel_cache.mkdir(parents=True, exist_ok=True)
        self.upstream = upstream.rstrip("/")
        self.offline = offline
        self.tier0_allowlist: set[str] = set(wheel_retag.load_tier0_config(tier0_config).keys())
        self._lock = threading.Lock()
        self._local_meta_cache: dict[tuple[str, int, int], tuple[str, str | None]] = {}
        self._upstream_index_cache: dict[str, list[dict[str, str | None]]] = {}
        self._proxy_urls: dict[str, tuple[str, str | None]] = {}

    def _is_allowed_upstream_wheel(self, norm_pkg: str, filename: str) -> bool:
        if filename.endswith("-none-any.whl"):
            return True
        if norm_pkg in self.tier0_allowlist and wheel_retag.is_tier0_linux_wheel_filename(filename):
            return True
        return False

    def _local_wheel_info(self, path: Path) -> tuple[str, str | None]:
        st = path.stat()
        key = (str(path), st.st_mtime_ns, st.st_size)
        with self._lock:
            cached = self._local_meta_cache.get(key)
        if cached is not None:
            return cached
        sha = hashlib.sha256(path.read_bytes()).hexdigest()
        req_py = read_wheel_requires_python(path)
        with self._lock:
            self._local_meta_cache[key] = (sha, req_py)
        return sha, req_py

    def scan_local(self) -> dict[str, list[Path]]:
        pkgs: dict[str, list[Path]] = {}
        if not self.wheelhouse.is_dir():
            return pkgs
        for p in sorted(self.wheelhouse.glob("*.whl")):
            norm = wheel_dist_name(p.name)
            pkgs.setdefault(norm, []).append(p)
        return pkgs

    def get_upstream_pure_wheels(self, norm_pkg: str) -> list[dict[str, str | None]] | None:
        with self._lock:
            if norm_pkg in self._upstream_index_cache:
                return self._upstream_index_cache[norm_pkg]

        if self.offline:
            # Serve already-cached pure-Python or verified Tier 0 wheels if present
            cached_files = sorted(self.wheel_cache.glob("*.whl"))
            entries = []
            for p in cached_files:
                if wheel_dist_name(p.name) == norm_pkg and self._is_allowed_upstream_wheel(norm_pkg, p.name):
                    sha, req_py = self._local_wheel_info(p)
                    entries.append(
                        {
                            "filename": p.name,
                            "sha256": sha,
                            "requires_python": req_py,
                            "yanked": None,
                        }
                    )
            return entries if entries else None

        url = f"{self.upstream}/{norm_pkg}/"
        req = urllib.request.Request(
            url,
            headers={
                "User-Agent": "pyjit-ports-pypi/1.0",
                "Accept": "text/html",
            },
        )
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                body = resp.read().decode("utf-8", errors="replace")
        except urllib.error.HTTPError as e:
            if e.code == 404:
                return None
            raise

        parser = _SimpleLinkParser()
        parser.feed(body)

        filtered: list[dict[str, str | None]] = []
        for link in parser.links:
            href = link.get("href") or ""
            text = (link.get("text") or "").strip()
            parsed = urllib.parse.urlsplit(href)
            fname = text or Path(urllib.parse.unquote(parsed.path)).name

            # STRICT FILTER: ONLY `*-none-any.whl` pure-Python wheels, PLUS allowlisted
            # Tier 0 `py3-none-manylinux*x86_64*` / `linux_x86_64` wheels (verified by
            # `nm -D -u` on download before caching/serving).
            # Strips ALL cp3*/abi3 wheels, non-allowlisted platform wheels, and ALL sdists.
            if not self._is_allowed_upstream_wheel(norm_pkg, fname):
                continue

            sha256 = None
            if parsed.fragment.startswith("sha256="):
                sha256 = parsed.fragment.split("=", 1)[1]
            clean_url = urllib.parse.urlunsplit(
                (parsed.scheme, parsed.netloc, parsed.path, parsed.query, "")
            )
            if not parsed.scheme:
                clean_url = urllib.parse.urljoin(url, clean_url)

            filtered.append(
                {
                    "filename": fname,
                    "sha256": sha256,
                    "requires_python": link.get("requires_python"),
                    "yanked": link.get("yanked"),
                }
            )
            with self._lock:
                self._proxy_urls[fname] = (clean_url, sha256)

        with self._lock:
            self._upstream_index_cache[norm_pkg] = filtered
        return filtered

    def resolve_cached_proxy_wheel(self, filename: str) -> Path | None:
        if "/" in filename or "\\" in filename or not filename.endswith(".whl"):
            return None
        norm_pkg = wheel_dist_name(filename)
        if not self._is_allowed_upstream_wheel(norm_pkg, filename):
            return None
        target = self.wheel_cache / filename
        if target.is_file():
            return target
        if self.offline:
            return None

        with self._lock:
            entry = self._proxy_urls.get(filename)
        if not entry:
            # Refresh index for this package in case server restarted
            self.get_upstream_pure_wheels(norm_pkg)
            with self._lock:
                entry = self._proxy_urls.get(filename)
        if not entry:
            return None

        url, expected_sha = entry
        req = urllib.request.Request(url, headers={"User-Agent": "pyjit-ports-pypi/1.0"})
        with urllib.request.urlopen(req, timeout=120) as resp:
            data = resp.read()
        if expected_sha:
            actual = hashlib.sha256(data).hexdigest()
            if actual != expected_sha:
                raise RuntimeError(f"SHA256 mismatch downloading {filename}")
        tmp = target.with_suffix(".whl.tmp")
        tmp.write_bytes(data)
        if not filename.endswith("-none-any.whl"):
            # Mandatory Tier 0 verification before exposing/caching any platform wheel!
            try:
                # Rename to real wheel filename in a staging path so tag check sees true name
                stage = target.parent / f".verify-{os.getpid()}-{threading.get_ident()}"
                stage.mkdir(exist_ok=True)
                staged_whl = stage / filename
                tmp.replace(staged_whl)
                try:
                    wheel_retag.verify_tier0_wheel(staged_whl)
                except Exception:
                    staged_whl.unlink(missing_ok=True)
                    raise
                staged_whl.replace(target)
            finally:
                tmp.unlink(missing_ok=True)
                if "stage" in locals():
                    try:
                        stage.rmdir()
                    except OSError:
                        pass
        else:
            tmp.replace(target)
        return target


class ThreadingHTTPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


def make_handler(state: WheelIndexState, quiet: bool = False):
    class SimpleIndexHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args: object) -> None:
            if not quiet:
                super().log_message(format, *args)

        def _send_html(self, body: str, status: int = HTTPStatus.OK) -> None:
            raw = body.encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(raw)

        def _send_file(self, path: Path) -> None:
            size = path.stat().st_size
            range_hdr = self.headers.get("Range")
            if range_hdr and range_hdr.startswith("bytes="):
                spec = range_hdr[6:].split(",")[0].strip()
                start_s, _, end_s = spec.partition("-")
                if start_s == "":
                    # Suffix range: bytes=-N
                    length = int(end_s)
                    start = max(0, size - length)
                    end = size - 1
                else:
                    start = int(start_s)
                    end = int(end_s) if end_s else size - 1
                if start >= size or end < start:
                    self.send_response(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE)
                    self.send_header("Content-Range", f"bytes */{size}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                end = min(end, size - 1)
                length = end - start + 1
                self.send_response(HTTPStatus.PARTIAL_CONTENT)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                self.send_header("Content-Length", str(length))
                self.end_headers()
                if self.command != "HEAD":
                    with path.open("rb") as f:
                        f.seek(start)
                        self.wfile.write(f.read(length))
                return

            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(size))
            self.end_headers()
            if self.command != "HEAD":
                with path.open("rb") as f:
                    while True:
                        chunk = f.read(65536)
                        if not chunk:
                            break
                        self.wfile.write(chunk)

        def do_HEAD(self) -> None:
            self._handle_request()

        def do_GET(self) -> None:
            self._handle_request()

        def _handle_request(self) -> None:
            parsed = urllib.parse.urlsplit(self.path)
            path = urllib.parse.unquote(parsed.path)

            if path in ("/", "/simple", "/simple/"):
                local = state.scan_local()
                lines = [
                    "<!DOCTYPE html><html><head><title>PyJIT Simple Index</title></head><body>",
                    *[
                        f'<a href="/simple/{html.escape(pkg)}/">{html.escape(pkg)}</a><br/>'
                        for pkg in sorted(local.keys())
                    ],
                    "</body></html>",
                ]
                self._send_html("\n".join(lines))
                return

            if path.startswith("/simple/"):
                rest = path[len("/simple/") :].strip("/")
                if "/" in rest or not rest:
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return
                norm = normalize_name(rest)
                local = state.scan_local()
                if norm in local:
                    anchors = []
                    for whl in local[norm]:
                        sha, req_py = state._local_wheel_info(whl)
                        href = f"/local/{urllib.parse.quote(whl.name)}#sha256={sha}"
                        attrs = f'href="{html.escape(href)}"'
                        if req_py:
                            attrs += f' data-requires-python="{html.escape(req_py)}"'
                        anchors.append(f"<a {attrs}>{html.escape(whl.name)}</a><br/>")
                    body = (
                        f"<!DOCTYPE html><html><head><title>Links for {html.escape(norm)}</title>"
                        f"</head><body>\n" + "\n".join(anchors) + "\n</body></html>"
                    )
                    self._send_html(body)
                    return

                # Tier 2: strictly *-none-any.whl pure-Python upstream wheels
                try:
                    upstream_wheels = state.get_upstream_pure_wheels(norm)
                except Exception as exc:
                    self.send_error(HTTPStatus.BAD_GATEWAY, f"Upstream error: {exc}")
                    return

                if upstream_wheels is None:
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return

                anchors = []
                for item in upstream_wheels:
                    fn = str(item["filename"])
                    href = f"/proxy/{urllib.parse.quote(fn)}"
                    if item.get("sha256"):
                        href += f"#sha256={item['sha256']}"
                    attrs = f'href="{html.escape(href)}"'
                    if item.get("requires_python"):
                        attrs += f' data-requires-python="{html.escape(str(item["requires_python"]))}"'
                    if item.get("yanked") is not None:
                        attrs += f' data-yanked="{html.escape(str(item["yanked"]))}"'
                    anchors.append(f"<a {attrs}>{html.escape(fn)}</a><br/>")
                body = (
                    f"<!DOCTYPE html><html><head><title>Links for {html.escape(norm)}</title>"
                    f"</head><body>\n" + "\n".join(anchors) + "\n</body></html>"
                )
                self._send_html(body)
                return

            if path.startswith("/local/"):
                fname = path[len("/local/") :]
                if "/" in fname or "\\" in fname or not fname.endswith(".whl"):
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return
                target = state.wheelhouse / fname
                if not target.is_file():
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return
                self._send_file(target)
                return

            if path.startswith("/proxy/"):
                fname = path[len("/proxy/") :]
                try:
                    target = state.resolve_cached_proxy_wheel(fname)
                except Exception as exc:
                    self.send_error(HTTPStatus.BAD_GATEWAY, f"Proxy download failed: {exc}")
                    return
                if not target or not target.is_file():
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return
                self._send_file(target)
                return

            self.send_error(HTTPStatus.NOT_FOUND)

    return SimpleIndexHandler


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--cache-dir", type=Path, default=DEFAULT_CACHE)
    parser.add_argument("--tier0-config", type=Path, default=DEFAULT_TIER0_CONFIG)
    parser.add_argument("--upstream", default=UPSTREAM_SIMPLE)
    parser.add_argument("--offline", action="store_true")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args()

    state = WheelIndexState(
        args.wheelhouse,
        args.cache_dir,
        upstream=args.upstream,
        offline=args.offline,
        tier0_config=args.tier0_config,
    )
    server = ThreadingHTTPServer((args.host, args.port), make_handler(state, quiet=args.quiet))
    print(
        f"PyJIT PEP 503 Simple Index listening on http://{args.host}:{args.port}/simple "
        f"(wheelhouse={args.wheelhouse}, tier0={len(state.tier0_allowlist)} pkgs, offline={args.offline})",
        flush=True,
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
