const SIMPLE_JSON_CT = "application/vnd.pypi.simple.v1+json";
const HTML_CT = "text/html; charset=utf-8";

let cachedTier0 = { expires: 0, set: new Set() };

const normalizeName = (name) =>
  decodeURIComponent(name).toLowerCase().replace(/[-_.]+/g, "-").replace(/^-+|-+$/g, "");

const wantsSimpleJson = (request) => {
  const accept = (request.headers.get("Accept") || "").toLowerCase();
  return accept.includes(SIMPLE_JSON_CT);
};

const escapeHtml = (s) =>
  String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;");

function isTier0LinuxWheel(filename) {
  if (!filename.endsWith(".whl")) return false;
  const parts = filename.slice(0, -4).split("-");
  if (parts.length < 5) return false;
  const [pyTag, abiTag, platTag] = parts.slice(-3);
  if (abiTag !== "none") return false;
  const pyParts = pyTag.split(".");
  if (!pyParts.includes("py3") || pyParts.some((p) => p.startsWith("cp"))) return false;
  return platTag
    .split(".")
    .some((p) => p === "linux_x86_64" || (p.includes("manylinux") && p.includes("x86_64")));
}

async function fetchStaticObject(env, key, ttl) {
  if (env.PYJIT_BUCKET) {
    const obj = await env.PYJIT_BUCKET.get(key);
    if (obj) return await obj.arrayBuffer();
  }
  if (env.STATIC_INDEX_BASE) {
    const base = env.STATIC_INDEX_BASE.replace(/\/+$/, "");
    const resp = await fetch(`${base}/${key}`, {
      headers: { "User-Agent": "python-jit-pypi-mirror/1.0" },
      cf: { cacheTtl: ttl, cacheEverything: true },
    });
    if (resp.ok) return await resp.arrayBuffer();
  }
  return null;
}

async function getTier0Allowlist(env, ttl) {
  const now = Date.now();
  if (now < cachedTier0.expires) return cachedTier0.set;
  const set = new Set();
  const raw = await fetchStaticObject(env, "manifest.json", ttl);
  if (raw) {
    const manifest = JSON.parse(new TextDecoder().decode(raw));
    for (const pkg of manifest.tier0_allowlist || []) set.add(normalizeName(pkg));
  }
  cachedTier0 = { expires: now + 60_000, set };
  return set;
}

function respond(method, body, contentType, cacheControl, extraHeaders = {}) {
  const headers = {
    "Content-Type": contentType,
    "Cache-Control": cacheControl,
    ...extraHeaders,
  };
  return new Response(method === "HEAD" ? null : body, { status: 200, headers });
}

function renderFilteredHtml(normPkg, files) {
  const links = files.map((f) => {
    const sha = f.hashes?.sha256 ? `#sha256=${f.hashes.sha256}` : "";
    let attrs = `href="${escapeHtml(f.url + sha)}"`;
    if (f["requires-python"]) attrs += ` data-requires-python="${escapeHtml(f["requires-python"])}"`;
    if (f.yanked) attrs += ` data-yanked="${escapeHtml(typeof f.yanked === "string" ? f.yanked : "true")}"`;
    return `<a ${attrs}>${escapeHtml(f.filename)}</a><br/>`;
  });
  return `<!DOCTYPE html><html><head><meta name="pypi:repository-version" content="1.1"/><title>Links for ${escapeHtml(normPkg)}</title></head><body>\n${links.join("\n")}\n</body></html>\n`;
}

function landingPage(origin) {
  return `<!DOCTYPE html><html><head><title>python-jit Package Index (manylinux_2_34)</title></head><body>
<h1>python-jit Filtered PEP 503 / PEP 691 Package Index</h1>
<p>Serves <code>python-jit</code> <code>manylinux_2_34</code> wheels (hosted on GitHub Releases / R2) and proxies strictly <code>*-none-any.whl</code> + verified Tier-0 wheels from PyPI (filtering out incompatible <code>cp3*</code>, <code>abi3</code>, and sdists).</p>
<pre><code>uvx python-jit doctor
uvx python-jit run --with numpy --with scipy script.py
uv run --python python-jit --default-index ${escapeHtml(origin)}/simple/ --only-binary :all: script.py</code></pre>
<p><a href="/simple/">Browse /simple/ index</a></p>
</body></html>\n`;
}

async function handleSimpleIndex(request, env, path, ttl) {
  const useJson = wantsSimpleJson(request);
  const cacheCtl = `public, max-age=${ttl}`;
  const vary = { Vary: "Accept" };

  if (path === "/simple" || path === "/simple/") {
    const key = useJson ? "simple/index.json" : "simple/index.html";
    const data = await fetchStaticObject(env, key, ttl);
    if (!data) return new Response("Index not found", { status: 404 });
    return respond(request.method, data, useJson ? `${SIMPLE_JSON_CT}; charset=utf-8` : HTML_CT, cacheCtl, vary);
  }

  const pkgRaw = path.slice("/simple/".length).replace(/\/+$/, "");
  if (!pkgRaw || pkgRaw.includes("/")) return new Response("Not Found", { status: 404 });
  const normPkg = normalizeName(pkgRaw);

  const staticKey = useJson ? `simple/${normPkg}/index.json` : `simple/${normPkg}/index.html`;
  const staticData = await fetchStaticObject(env, staticKey, ttl);
  if (staticData) {
    return respond(request.method, staticData, useJson ? `${SIMPLE_JSON_CT}; charset=utf-8` : HTML_CT, cacheCtl, vary);
  }

  const upstreamBase = (env.UPSTREAM_SIMPLE || "https://pypi.org/simple").replace(/\/+$/, "");
  const upResp = await fetch(`${upstreamBase}/${normPkg}/`, {
    headers: { Accept: SIMPLE_JSON_CT, "User-Agent": "python-jit-pypi-mirror/1.0" },
    cf: { cacheTtl: ttl, cacheEverything: true },
  });
  if (upResp.status === 404) return new Response("Package not found", { status: 404 });
  if (!upResp.ok) return new Response("Upstream PyPI error", { status: 502 });

  const upstream = await upResp.json();
  const tier0 = await getTier0Allowlist(env, ttl);
  const filteredFiles = (upstream.files || []).filter((f) => {
    const fn = f.filename || "";
    return fn.endsWith("-none-any.whl") || (tier0.has(normPkg) && isTier0LinuxWheel(fn));
  });

  if (useJson) {
    const payload = JSON.stringify({
      meta: { "api-version": "1.1" },
      name: normPkg,
      files: filteredFiles,
    });
    return respond(request.method, payload, `${SIMPLE_JSON_CT}; charset=utf-8`, cacheCtl, vary);
  }
  return respond(request.method, renderFilteredHtml(normPkg, filteredFiles), HTML_CT, cacheCtl, vary);
}

async function handlePackageDownload(request, env, path) {
  const filename = decodeURIComponent(path.slice("/packages/".length));
  if (!filename || filename.includes("/") || filename.includes("\\") || !filename.endsWith(".whl")) {
    return new Response("Not Found", { status: 404 });
  }
  if (env.PYJIT_BUCKET) {
    const key = `packages/${filename}`;
    const isHead = request.method === "HEAD";
    const rangeHdr = !isHead ? request.headers.get("Range") : null;
    const obj = isHead
      ? await env.PYJIT_BUCKET.head(key)
      : await env.PYJIT_BUCKET.get(key, rangeHdr ? { range: request.headers } : undefined);
    if (obj) {
      const headers = new Headers({
        "Content-Type": "application/octet-stream",
        "Accept-Ranges": "bytes",
        ETag: obj.httpEtag,
        "Cache-Control": "public, max-age=31536000, immutable",
      });
      if (!isHead && obj.range) {
        const { offset, length } = obj.range;
        headers.set("Content-Range", `bytes ${offset}-${offset + length - 1}/${obj.size}`);
        headers.set("Content-Length", String(length));
        return new Response(obj.body, { status: 206, headers });
      }
      headers.set("Content-Length", String(obj.size));
      return new Response(isHead ? null : obj.body, { status: 200, headers });
    }
  }
  if (env.GITHUB_RELEASE_BASE) {
    const base = env.GITHUB_RELEASE_BASE.replace(/\/+$/, "");
    return Response.redirect(`${base}/${encodeURIComponent(filename)}`, 302);
  }
  return new Response("Not Found", { status: 404 });
}

export default {
  async fetch(request, env) {
    if (request.method !== "GET" && request.method !== "HEAD") {
      return new Response("Method Not Allowed", { status: 405 });
    }
    const url = new URL(request.url);
    const ttl = Number(env.INDEX_CACHE_TTL || 300);

    if (url.pathname === "/") {
      return respond(request.method, landingPage(url.origin), HTML_CT, `public, max-age=${ttl}`);
    }
    if (url.pathname === "/simple" || url.pathname.startsWith("/simple/")) {
      return handleSimpleIndex(request, env, url.pathname, ttl);
    }
    if (url.pathname.startsWith("/packages/")) {
      return handlePackageDownload(request, env, url.pathname);
    }
    return new Response("Not Found", { status: 404 });
  },
};
