const SIMPLE_JSON_CT = "application/vnd.pypi.simple.v1+json";
const HTML_CT = "text/html; charset=utf-8";
const JSON_CT = "application/json; charset=utf-8";
const MAX_CACHE_BYTES = 512 * 1024 * 1024; // Cloudflare Cache API 512 MiB per-object ceiling

const tier0CacheByEnv = new WeakMap();

const SITE_CONTENT_TYPES = {
  ".html": HTML_CT,
  ".htm": HTML_CT,
  ".css": "text/css; charset=utf-8",
  ".js": "application/javascript; charset=utf-8",
  ".mjs": "application/javascript; charset=utf-8",
  ".json": JSON_CT,
  ".svg": "image/svg+xml",
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".jpeg": "image/jpeg",
  ".webp": "image/webp",
  ".ico": "image/x-icon",
  ".woff2": "font/woff2",
  ".woff": "font/woff",
  ".txt": "text/plain; charset=utf-8",
  ".py": "text/x-python; charset=utf-8",
  ".asm": "text/plain; charset=utf-8",
  ".s": "text/plain; charset=utf-8",
  ".xml": "application/xml; charset=utf-8",
  ".gz": "application/gzip",
  ".webmanifest": "application/manifest+json; charset=utf-8",
};

const normalizeName = (name) =>
  decodeURIComponent(name).toLowerCase().replace(/[-_.]+/g, "-").replace(/^-+|-+$/g, "");

const wantsSimpleJson = (request) => {
  const accept = (request.headers.get("Accept") || "").toLowerCase();
  return accept.includes(SIMPLE_JSON_CT);
};

const escapeHtml = (s) =>
  String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;");

function isSafeFilename(name) {
  return Boolean(name) && !name.includes("/") && !name.includes("\\") && !name.includes("..");
}

function sanitizeSitePath(pathname) {
  let decoded;
  try {
    decoded = decodeURIComponent(pathname);
  } catch {
    return null;
  }
  if (decoded.includes("\\") || decoded.includes("\0")) return null;
  const parts = decoded.split("/").filter((seg) => seg.length > 0);
  for (const seg of parts) {
    if (seg === "." || seg === "..") return null;
  }
  return parts;
}

function contentTypeForSiteKey(key) {
  const lower = key.toLowerCase();
  const dot = lower.lastIndexOf(".");
  if (dot >= 0) {
    const ext = lower.slice(dot);
    if (SITE_CONTENT_TYPES[ext]) return SITE_CONTENT_TYPES[ext];
  }
  return "application/octet-stream";
}

function cacheControlForSiteKey(key, ttl) {
  const lower = key.toLowerCase();
  if (lower.startsWith("site/assets/fonts/")) {
    return "public, max-age=31536000, immutable";
  }
  if (lower.startsWith("site/assets/") || lower.startsWith("site/data/raw/")) {
    return "public, max-age=3600";
  }
  return `public, max-age=${ttl}`;
}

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

function contentTypeForRelease(filename) {
  const lower = filename.toLowerCase();
  if (lower.endsWith(".json")) return JSON_CT;
  if (lower.endsWith(".sha256") || lower.endsWith(".txt")) return "text/plain; charset=utf-8";
  if (lower.endsWith(".tar.zst") || lower.endsWith(".tzst")) return "application/zstd";
  if (lower.endsWith(".tar.gz") || lower.endsWith(".tgz")) return "application/gzip";
  return "application/octet-stream";
}

async function fetchStaticObject(env, key, ttl) {
  if (env.PYJIT_BUCKET) {
    const obj = await env.PYJIT_BUCKET.get(key);
    if (obj) {
      return {
        body: await obj.arrayBuffer(),
        etag: obj.httpEtag || null,
      };
    }
  }
  if (env.STATIC_INDEX_BASE) {
    const base = env.STATIC_INDEX_BASE.replace(/\/+$/, "");
    const resp = await fetch(`${base}/${key}`, {
      headers: { "User-Agent": "python-jit-pypi-mirror/1.0" },
      cf: { cacheTtl: ttl, cacheEverything: true },
    });
    if (resp.ok) {
      return {
        body: await resp.arrayBuffer(),
        etag: resp.headers.get("ETag"),
      };
    }
  }
  return null;
}

async function getTier0Allowlist(env, ttl) {
  const cacheKey = env.PYJIT_BUCKET || env;
  const cached = tier0CacheByEnv.get(cacheKey);
  const now = Date.now();
  if (cached && now < cached.expires) return cached.set;
  const set = new Set();
  const obj = await fetchStaticObject(env, "manifest.json", ttl);
  if (obj) {
    const manifest = JSON.parse(new TextDecoder().decode(obj.body));
    for (const pkg of manifest.tier0_allowlist || []) set.add(normalizeName(pkg));
  }
  tier0CacheByEnv.set(cacheKey, { expires: now + 60_000, set });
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
  const cleanOrigin = origin.replace(/\/+$/, "");
  return `<!DOCTYPE html><html><head><meta charset="utf-8"/><title>python-jit Package Index &amp; Releases (manylinux_2_34)</title></head><body>
<h1>python-jit Package Index &amp; Runtime Releases (Cloudflare R2 + Workers)</h1>
<p>Single-origin distribution serving portable <code>manylinux_2_34</code> wheels, standalone <code>python-jit</code> 3.16 runtimes, and a strictly filtered PyPI fallback (<code>*-none-any.whl</code> + verified Tier-0 wheels only; incompatible <code>cp3*</code>, <code>abi3</code>, and sdists are stripped).</p>
<pre><code>uvx python-jit doctor
uvx python-jit run --with numpy --with scipy --with torch script.py
uv run --python python-jit --default-index ${escapeHtml(cleanOrigin)}/simple/ --only-binary :all: script.py</code></pre>
<ul>
  <li><a href="/simple/">/simple/</a> &mdash; PEP 503 HTML &amp; PEP 691 JSON Simple Index</li>
  <li><a href="/python-downloads.json">/python-downloads.json</a> &mdash; <code>uv python install</code> standalone runtime manifest</li>
  <li><a href="/manifest.json">/manifest.json</a> &mdash; Wheelhouse inventory &amp; Tier-0 allowlist</li>
</ul>
</body></html>\n`;
}

async function streamR2Binary(request, env, key, contentType, cacheControl) {
  if (!env.PYJIT_BUCKET) return null;
  const isHead = request.method === "HEAD";
  const rangeHdr = !isHead ? request.headers.get("Range") : null;
  const obj = isHead
    ? await env.PYJIT_BUCKET.head(key)
    : await env.PYJIT_BUCKET.get(key, rangeHdr ? { range: request.headers } : undefined);
  if (!obj) return null;

  const headers = new Headers({
    "Content-Type": contentType,
    "Accept-Ranges": "bytes",
    "Cache-Control": cacheControl,
  });
  if (obj.httpEtag) headers.set("ETag", obj.httpEtag);

  if (!isHead && rangeHdr && obj.range) {
    const offset = obj.range.offset ?? 0;
    const length = obj.range.length ?? obj.size - offset;
    if (length <= 0 || offset < 0 || offset >= obj.size) {
      return new Response("Range Not Satisfiable", {
        status: 416,
        headers: { "Content-Range": `bytes */${obj.size}` },
      });
    }
    headers.set("Content-Range", `bytes ${offset}-${offset + length - 1}/${obj.size}`);
    headers.set("Content-Length", String(length));
    return new Response(obj.body, { status: 206, headers });
  }

  headers.set("Content-Length", String(obj.size));
  return new Response(isHead ? null : obj.body, { status: 200, headers });
}

async function handleSimpleIndex(request, env, url, ttl) {
  const path = url.pathname;
  const useJson = wantsSimpleJson(request);
  const cacheCtl = `public, max-age=${ttl}`;
  const vary = { Vary: "Accept" };

  if (path === "/simple") {
    return Response.redirect(`${url.origin}/simple/`, 301);
  }

  if (path === "/simple/") {
    const key = useJson ? "simple/index.json" : "simple/index.html";
    const obj = await fetchStaticObject(env, key, ttl);
    if (!obj) return new Response("Index not found", { status: 404 });
    const extra = obj.etag ? { ...vary, ETag: obj.etag } : vary;
    return respond(request.method, obj.body, useJson ? `${SIMPLE_JSON_CT}; charset=utf-8` : HTML_CT, cacheCtl, extra);
  }

  const rawTail = path.slice("/simple/".length);
  const hadTrailingSlash = rawTail.endsWith("/");
  const pkgRaw = rawTail.replace(/\/+$/, "");
  if (!pkgRaw || pkgRaw.includes("/")) return new Response("Not Found", { status: 404 });

  // Redirect /simple/<pkg> -> /simple/<normalized>/ so relative ../../packages/ links always resolve.
  const normPkg = normalizeName(pkgRaw);
  if (!hadTrailingSlash || pkgRaw !== normPkg) {
    return Response.redirect(`${url.origin}/simple/${encodeURIComponent(normPkg)}/`, 301);
  }

  // 1. Primary origin: R2 bucket (or optional STATIC_INDEX_BASE) hosted python-jit packages.
  const staticKey = useJson ? `simple/${normPkg}/index.json` : `simple/${normPkg}/index.html`;
  const staticObj = await fetchStaticObject(env, staticKey, ttl);
  if (staticObj) {
    const extra = staticObj.etag ? { ...vary, ETag: staticObj.etag } : vary;
    return respond(request.method, staticObj.body, useJson ? `${SIMPLE_JSON_CT}; charset=utf-8` : HTML_CT, cacheCtl, extra);
  }

  // 2. Fallback for non-hosted packages: strictly filter upstream PyPI to *-none-any.whl + tier0.toml.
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
  if (!isSafeFilename(filename) || !filename.endsWith(".whl")) {
    return new Response("Not Found", { status: 404 });
  }
  const r2Resp = await streamR2Binary(
    request,
    env,
    `packages/${filename}`,
    "application/octet-stream",
    "public, max-age=31536000, immutable",
  );
  if (r2Resp) return r2Resp;

  if (env.GITHUB_RELEASE_BASE) {
    const base = env.GITHUB_RELEASE_BASE.replace(/\/+$/, "");
    return Response.redirect(`${base}/${encodeURIComponent(filename)}`, 302);
  }
  return new Response("Not Found", { status: 404 });
}

async function handleReleaseDownload(request, env, path, ttl) {
  const filename = decodeURIComponent(path.slice("/releases/".length));
  if (!isSafeFilename(filename)) {
    return new Response("Not Found", { status: 404 });
  }
  const isImmutable = /\.(tar\.zst|tzst|tar\.gz|tgz|whl|sha256)$/i.test(filename);
  const cacheControl = isImmutable ? "public, max-age=31536000, immutable" : `public, max-age=${ttl}`;
  const r2Resp = await streamR2Binary(
    request,
    env,
    `releases/${filename}`,
    contentTypeForRelease(filename),
    cacheControl,
  );
  if (r2Resp) return r2Resp;

  if (env.GITHUB_RELEASE_BASE) {
    const base = env.GITHUB_RELEASE_BASE.replace(/\/+$/, "");
    return Response.redirect(`${base}/${encodeURIComponent(filename)}`, 302);
  }
  return new Response("Not Found", { status: 404 });
}

async function handleRootJson(request, env, key, ttl) {
  const obj = await fetchStaticObject(env, key, ttl);
  if (!obj) return new Response("Not Found", { status: 404 });
  const extra = obj.etag ? { ETag: obj.etag } : {};
  return respond(request.method, obj.body, JSON_CT, `public, max-age=${ttl}`, extra);
}

async function serveSiteKey(request, env, key, ttl) {
  const obj = await fetchStaticObject(env, key, ttl);
  if (!obj) return null;
  const extra = obj.etag ? { ETag: obj.etag } : {};
  return respond(
    request.method,
    obj.body,
    contentTypeForSiteKey(key),
    cacheControlForSiteKey(key, ttl),
    extra,
  );
}

async function handleSiteRequest(request, env, url, ttl) {
  const parts = sanitizeSitePath(url.pathname);
  if (parts === null) return new Response("Bad Request", { status: 400 });

  // Root landing page: prefer site/index.html, then legacy index.html, then built-in fallback.
  if (parts.length === 0 || (parts.length === 1 && parts[0] === "index.html")) {
    const siteHome = await serveSiteKey(request, env, "site/index.html", ttl);
    if (siteHome) return siteHome;
    const legacyHome = await fetchStaticObject(env, "index.html", ttl);
    if (legacyHome) {
      const extra = legacyHome.etag ? { ETag: legacyHome.etag } : {};
      return respond(request.method, legacyHome.body, HTML_CT, `public, max-age=${ttl}`, extra);
    }
    return respond(request.method, landingPage(url.origin), HTML_CT, `public, max-age=${ttl}`);
  }

  const joined = parts.join("/");
  const lastSeg = parts[parts.length - 1];
  const hasExt = lastSeg.includes(".") && !lastSeg.startsWith(".");

  if (hasExt) {
    const direct = await serveSiteKey(request, env, `site/${joined}`, ttl);
    if (direct) return direct;
  } else {
    const dirIndex = await serveSiteKey(request, env, `site/${joined}/index.html`, ttl);
    if (dirIndex) return dirIndex;
    const exactFile = await serveSiteKey(request, env, `site/${joined}`, ttl);
    if (exactFile) return exactFile;
  }

  // SPA fallback for dynamic benchmark detail sub-routes (/benchmarks/<name>).
  if (parts[0] === "benchmarks" && parts.length >= 2) {
    const detailFallback = await serveSiteKey(request, env, "site/benchmarks/detail/index.html", ttl);
    if (detailFallback) return detailFallback;
    const benchFallback = await serveSiteKey(request, env, "site/benchmarks/index.html", ttl);
    if (benchFallback) return benchFallback;
  }

  return new Response("Not Found", { status: 404 });
}

function isSimpleRoute(path) {
  return path === "/simple" || path.startsWith("/simple/");
}

function buildCacheKeyUrl(url, request) {
  const path = url.pathname;
  if (isSimpleRoute(path)) {
    const fmt = wantsSimpleJson(request) ? "json" : "html";
    return `${url.origin}${path}?__fmt=${fmt}`;
  }
  return `${url.origin}${path}`;
}

function isCacheableResponse(resp) {
  if (resp.status !== 200) return false;
  const cc = (resp.headers.get("Cache-Control") || "").toLowerCase();
  if (cc.includes("no-store") || cc.includes("private")) return false;
  const lenHdr = resp.headers.get("Content-Length");
  if (lenHdr !== null) {
    const len = Number(lenHdr);
    if (!Number.isFinite(len) || len > MAX_CACHE_BYTES) return false;
  }
  return true;
}

async function routeRequest(request, env, url, ttl) {
  const path = url.pathname;
  // 1. PEP 503/691 Simple PyPI Index + ABI-safe upstream fallback
  if (path === "/simple" || path.startsWith("/simple/")) {
    return handleSimpleIndex(request, env, url, ttl);
  }
  // 2. Ported manylinux_2_34 wheels (Range + HEAD streaming)
  if (path.startsWith("/packages/")) {
    return handlePackageDownload(request, env, path);
  }
  // 3. Standalone release tarballs & checksums (/releases/<filename>),
  //    while /releases and /releases/ serve the site releases explorer page!
  if (path.startsWith("/releases/") && path !== "/releases/" && path !== "/releases/index.html") {
    return handleReleaseDownload(request, env, path, ttl);
  }
  // 4. Root machine-readable release & wheelhouse manifests
  if (path === "/python-downloads.json") {
    return handleRootJson(request, env, "python-downloads.json", ttl);
  }
  if (path === "/manifest.json") {
    return handleRootJson(request, env, "manifest.json", ttl);
  }
  if (path === "/runtime-manifest.json") {
    return handleRootJson(request, env, "runtime-manifest.json", ttl);
  }
  // 5. Unified pyjit.rjp.io technical deep-dive static site fallback (site/ prefix in R2)
  return handleSiteRequest(request, env, url, ttl);
}

export default {
  async fetch(request, env, ctx) {
    if (request.method !== "GET" && request.method !== "HEAD") {
      return new Response("Method Not Allowed", { status: 405 });
    }
    const url = new URL(request.url);
    const path = url.pathname;
    const ttl = Number(env.INDEX_CACHE_TTL || 300);
    const isHead = request.method === "HEAD";
    const rangeHdr = !isHead ? request.headers.get("Range") : null;
    const simple = isSimpleRoute(path);

    const cache = typeof caches !== "undefined" ? caches?.default ?? null : null;
    const cacheUrl = buildCacheKeyUrl(url, request);
    const cacheKey = new Request(cacheUrl, { method: "GET" });
    const matchKey = rangeHdr
      ? new Request(cacheUrl, { method: "GET", headers: { Range: rangeHdr } })
      : cacheKey;

    if (cache) {
      const cached = await cache.match(matchKey);
      if (cached) {
        const headers = new Headers(cached.headers);
        headers.set("X-PyJIT-Cache", "HIT");
        if (simple) headers.set("Vary", "Accept");
        if (isHead) {
          cached.body?.cancel?.();
          return new Response(null, {
            status: cached.status,
            statusText: cached.statusText,
            headers,
          });
        }
        return new Response(cached.body, {
          status: cached.status,
          statusText: cached.statusText,
          headers,
        });
      }
    }

    const resp = await routeRequest(request, env, url, ttl);
    const clientHeaders = new Headers(resp.headers);
    clientHeaders.set("X-PyJIT-Cache", "MISS");

    // Populate Cloudflare edge cache only on non-Range 200 GET responses.
    // Cloudflare Cache API rejects HEAD and 206 Partial Content in cache.put(),
    // and automatically serves 206 range slices from a cached 200 entry on match().
    if (cache && !isHead && !rangeHdr && isCacheableResponse(resp)) {
      const respForCache = resp.clone();
      const cacheHeaders = new Headers(respForCache.headers);
      // Cache key already partitions /simple/* by ?__fmt=json|html; strip Vary so
      // Cloudflare's Cache API never bypasses caching due to Vary: Accept.
      cacheHeaders.delete("Vary");
      cacheHeaders.delete("X-PyJIT-Cache");
      const cacheResp = new Response(respForCache.body, {
        status: respForCache.status,
        statusText: respForCache.statusText,
        headers: cacheHeaders,
      });
      const putPromise = cache.put(cacheKey, cacheResp).catch(() => {});
      if (ctx && typeof ctx.waitUntil === "function") {
        ctx.waitUntil(putPromise);
      } else {
        await putPromise;
      }
    }

    return new Response(resp.body, {
      status: resp.status,
      statusText: resp.statusText,
      headers: clientHeaders,
    });
  },
};
