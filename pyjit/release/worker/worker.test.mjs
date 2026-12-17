import test from "node:test";
import assert from "node:assert/strict";
import worker from "./worker.js";

function toBytes(val) {
  if (val instanceof Uint8Array) return val;
  if (typeof val === "string") return new TextEncoder().encode(val);
  return new TextEncoder().encode(JSON.stringify(val));
}

function parseRangeHeader(hdr, size) {
  if (!hdr) return null;
  const m = /^bytes=(\d*)-(\d*)$/.exec(hdr.trim());
  if (!m) return null;
  let start = m[1] === "" ? null : Number(m[1]);
  let end = m[2] === "" ? null : Number(m[2]);
  if (start === null && end !== null) {
    // suffix range
    const len = Math.min(end, size);
    return { offset: size - len, length: len };
  }
  if (start === null) return null;
  if (end === null || end >= size) end = size - 1;
  return { offset: start, length: end - start + 1 };
}

function makeMockBucket(entries) {
  const store = new Map();
  const getCalls = new Map();
  const headCalls = new Map();
  for (const [k, v] of Object.entries(entries)) {
    store.set(k, toBytes(v));
  }
  return {
    getCalls,
    headCalls,
    async head(key) {
      headCalls.set(key, (headCalls.get(key) || 0) + 1);
      const data = store.get(key);
      if (!data) return null;
      return { size: data.byteLength, httpEtag: `"etag-${key}"` };
    },
    async get(key, opts) {
      getCalls.set(key, (getCalls.get(key) || 0) + 1);
      const data = store.get(key);
      if (!data) return null;
      const rangeHdr = opts?.range instanceof Headers ? opts.range.get("Range") : null;
      if (rangeHdr) {
        const parsed = parseRangeHeader(rangeHdr, data.byteLength);
        if (parsed) {
          const slice =
            parsed.offset >= 0 && parsed.offset < data.byteLength && parsed.length > 0
              ? data.slice(parsed.offset, parsed.offset + parsed.length)
              : new Uint8Array(0);
          return {
            size: data.byteLength,
            httpEtag: `"etag-${key}"`,
            range: parsed,
            body: slice,
            async arrayBuffer() {
              return slice.buffer.slice(slice.byteOffset, slice.byteOffset + slice.byteLength);
            },
          };
        }
      }
      return {
        size: data.byteLength,
        httpEtag: `"etag-${key}"`,
        // Mirror real Cloudflare R2 runtime, which sets obj.range even on non-Range get().
        range: { offset: 0, length: data.byteLength },
        body: data,
        async arrayBuffer() {
          return data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
        },
      };
    },
  };
}

function makeMockCache() {
  const entries = new Map();
  const putCalls = [];
  const matchCalls = [];
  return {
    entries,
    putCalls,
    matchCalls,
    async put(req, resp) {
      const request = req instanceof Request ? req : new Request(req);
      if (request.method !== "GET") {
        throw new TypeError(`Cache API rejects non-GET put: ${request.method}`);
      }
      if (resp.status === 206) {
        throw new TypeError("Cache API rejects 206 Partial Content in put");
      }
      if ((resp.headers.get("Vary") || "").toLowerCase().includes("accept")) {
        throw new TypeError("Cache entry should not carry Vary: Accept (Cloudflare bypasses it)");
      }
      putCalls.push(request.url);
      const bytes = new Uint8Array(await resp.arrayBuffer());
      entries.set(request.url, {
        status: resp.status,
        statusText: resp.statusText,
        headers: new Headers(resp.headers),
        bytes,
      });
    },
    async match(req) {
      const request = req instanceof Request ? req : new Request(req);
      matchCalls.push({ url: request.url, range: request.headers.get("Range") });
      if (request.method !== "GET") return undefined;
      const entry = entries.get(request.url);
      if (!entry) return undefined;
      const rangeHdr = request.headers.get("Range");
      if (rangeHdr && entry.status === 200) {
        const parsed = parseRangeHeader(rangeHdr, entry.bytes.byteLength);
        if (parsed && parsed.offset >= 0 && parsed.offset < entry.bytes.byteLength && parsed.length > 0) {
          const slice = entry.bytes.slice(parsed.offset, parsed.offset + parsed.length);
          const headers = new Headers(entry.headers);
          headers.set("Content-Range", `bytes ${parsed.offset}-${parsed.offset + parsed.length - 1}/${entry.bytes.byteLength}`);
          headers.set("Content-Length", String(parsed.length));
          return new Response(slice, { status: 206, headers });
        }
      }
      return new Response(entry.bytes.slice(), {
        status: entry.status,
        statusText: entry.statusText,
        headers: new Headers(entry.headers),
      });
    },
  };
}

function makeCtx() {
  const pending = [];
  return {
    pending,
    waitUntil(p) {
      pending.push(p);
    },
    async flush() {
      await Promise.all(pending.splice(0));
    },
  };
}

function makeEnv(extraBucket = {}) {
  const wheelBytes = new Uint8Array([0x50, 0x4b, 0x03, 0x04, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]);
  const tarballBytes = new Uint8Array([0x28, 0xb5, 0x2f, 0xfd, 0xaa, 0xbb, 0xcc, 0xdd]);
  const bucket = makeMockBucket({
    "simple/index.html": "<!doctype html><a href=\"numpy/\">numpy</a>",
    "simple/index.json": { meta: { "api-version": "1.1" }, projects: [{ name: "numpy" }] },
    "simple/numpy/index.html": "<!doctype html><a href=\"../../packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl\">numpy</a>",
    "simple/numpy/index.json": {
      meta: { "api-version": "1.1" },
      name: "numpy",
      files: [{ filename: "numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl", url: "../../packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl" }],
    },
    "packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl": wheelBytes,
    "releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst": tarballBytes,
    "releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst.sha256": "deadbeef  python-jit-3.16-x86_64-manylinux_2_34.tar.zst\n",
    "manifest.json": { schema_version: 1, package_count: 70, tier0_allowlist: ["ruff"] },
    "python-downloads.json": { "cpython-3.16.0a1-linux-x86_64-gnu": { url: "https://pyjit.rjp.io/releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst" } },
    "runtime-manifest.json": { version: "3.16.0a1", commit: "bbf9a744fa5" },
    "site/index.html": "<!doctype html><title>PyJIT Home</title>",
    "site/benchmarks/index.html": "<!doctype html><title>PyJIT Benchmarks</title>",
    "site/benchmarks/detail/index.html": "<!doctype html><title>PyJIT Benchmark Detail</title>",
    "site/asm/index.html": "<!doctype html><title>PyJIT ASM</title>",
    "site/architecture/index.html": "<!doctype html><title>PyJIT Architecture</title>",
    "site/releases/index.html": "<!doctype html><title>PyJIT Releases Explorer</title>",
    "site/data/iter30.json": { iteration: 30, commit: "bbf9a744fa5" },
    "site/assets/style.css": "body { color: #111; }",
    "site/assets/app.js": "console.log('pyjit');",
    "site/assets/fonts/ibm-plex-mono-400-latin.woff2": new Uint8Array([0x77, 0x4f, 0x46, 0x32]),
    "site/favicon.svg": "<svg xmlns='http://www.w3.org/2000/svg'></svg>",
    ...extraBucket,
  });
  return {
    PYJIT_BUCKET: bucket,
    UPSTREAM_SIMPLE: "https://pypi.org/simple",
    INDEX_CACHE_TTL: "300",
  };
}

test("PEP 503/691 /simple/ and /simple/numpy/ serve from R2", async () => {
  const env = makeEnv();

  // Redirect /simple -> /simple/
  const rRedir = await worker.fetch(new Request("https://pyjit.rjp.io/simple"), env);
  assert.equal(rRedir.status, 301);
  assert.equal(rRedir.headers.get("Location"), "https://pyjit.rjp.io/simple/");

  // HTML index
  const rHtml = await worker.fetch(new Request("https://pyjit.rjp.io/simple/"), env);
  assert.equal(rHtml.status, 200);
  assert.match(rHtml.headers.get("Content-Type"), /text\/html/);
  assert.match(await rHtml.text(), /numpy/);

  // JSON PEP 691 index
  const rJson = await worker.fetch(
    new Request("https://pyjit.rjp.io/simple/numpy/", {
      headers: { Accept: "application/vnd.pypi.simple.v1+json" },
    }),
    env,
  );
  assert.equal(rJson.status, 200);
  assert.match(rJson.headers.get("Content-Type"), /application\/vnd\.pypi\.simple\.v1\+json/);
  const data = await rJson.json();
  assert.equal(data.name, "numpy");
  assert.equal(data.files.length, 1);
});

test("/simple/requests/ falls back to upstream PyPI and filters out cp3*/sdist", async () => {
  const env = makeEnv();
  const origFetch = globalThis.fetch;
  globalThis.fetch = async (url) => {
    assert.equal(url, "https://pypi.org/simple/requests/");
    return new Response(
      JSON.stringify({
        name: "requests",
        files: [
          { filename: "requests-2.32.3-py3-none-any.whl", url: "https://files.pythonhosted.org/requests.whl" },
          { filename: "requests-2.32.3.tar.gz", url: "https://files.pythonhosted.org/requests.tar.gz" },
          { filename: "requests-2.32.3-cp313-cp313-manylinux_2_17_x86_64.whl", url: "https://files.pythonhosted.org/bad.whl" },
        ],
      }),
      { status: 200, headers: { "Content-Type": "application/vnd.pypi.simple.v1+json" } },
    );
  };
  try {
    const resp = await worker.fetch(
      new Request("https://pyjit.rjp.io/simple/requests/", {
        headers: { Accept: "application/vnd.pypi.simple.v1+json" },
      }),
      env,
    );
    assert.equal(resp.status, 200);
    const data = await resp.json();
    assert.equal(data.files.length, 1);
    assert.equal(data.files[0].filename, "requests-2.32.3-py3-none-any.whl");
  } finally {
    globalThis.fetch = origFetch;
  }
});

test("/packages/*.whl supports GET, Range (206), and HEAD", async () => {
  const env = makeEnv();
  const url = "https://pyjit.rjp.io/packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl";

  const rHead = await worker.fetch(new Request(url, { method: "HEAD" }), env);
  assert.equal(rHead.status, 200);
  assert.equal(rHead.headers.get("Content-Length"), "16");
  assert.equal(rHead.headers.get("Accept-Ranges"), "bytes");
  assert.equal((await rHead.arrayBuffer()).byteLength, 0);

  const rRange = await worker.fetch(new Request(url, { headers: { Range: "bytes=0-3" } }), env);
  assert.equal(rRange.status, 206);
  assert.equal(rRange.headers.get("Content-Range"), "bytes 0-3/16");
  assert.equal(rRange.headers.get("Content-Length"), "4");
  const bytes = new Uint8Array(await rRange.arrayBuffer());
  assert.deepEqual([...bytes], [0x50, 0x4b, 0x03, 0x04]);
});

test("/releases/<tarball> serves R2 binary while /releases and /releases/ serve site HTML", async () => {
  const env = makeEnv();

  // Tarball from R2 releases/ prefix
  const rTar = await worker.fetch(
    new Request("https://pyjit.rjp.io/releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst"),
    env,
  );
  assert.equal(rTar.status, 200);
  assert.equal(rTar.headers.get("Content-Type"), "application/zstd");
  assert.equal(rTar.headers.get("Content-Length"), "8");

  // Checksum from R2 releases/ prefix
  const rSha = await worker.fetch(
    new Request("https://pyjit.rjp.io/releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst.sha256"),
    env,
  );
  assert.equal(rSha.status, 200);
  assert.match(rSha.headers.get("Content-Type"), /text\/plain/);
  assert.match(await rSha.text(), /deadbeef/);

  // /releases -> site/releases/index.html
  const rPage1 = await worker.fetch(new Request("https://pyjit.rjp.io/releases"), env);
  assert.equal(rPage1.status, 200);
  assert.match(rPage1.headers.get("Content-Type"), /text\/html/);
  assert.match(await rPage1.text(), /PyJIT Releases Explorer/);

  // /releases/ -> site/releases/index.html
  const rPage2 = await worker.fetch(new Request("https://pyjit.rjp.io/releases/"), env);
  assert.equal(rPage2.status, 200);
  assert.match(await rPage2.text(), /PyJIT Releases Explorer/);
});

test("Root manifests (/manifest.json, /python-downloads.json, /runtime-manifest.json)", async () => {
  const env = makeEnv();
  for (const path of ["/manifest.json", "/python-downloads.json", "/runtime-manifest.json"]) {
    const r = await worker.fetch(new Request(`https://pyjit.rjp.io${path}`), env);
    assert.equal(r.status, 200, path);
    assert.match(r.headers.get("Content-Type"), /application\/json/);
    assert.ok(await r.json());
  }
});

test("Unified site routes serve from site/ prefix with proper Content-Type and SPA fallback", async () => {
  const env = makeEnv();

  const cases = [
    ["/", /text\/html/, /PyJIT Home/],
    ["/benchmarks", /text\/html/, /PyJIT Benchmarks/],
    ["/benchmarks/", /text\/html/, /PyJIT Benchmarks/],
    ["/benchmarks/numpy_seam_carving", /text\/html/, /PyJIT Benchmark Detail/],
    ["/asm", /text\/html/, /PyJIT ASM/],
    ["/architecture", /text\/html/, /PyJIT Architecture/],
    ["/data/iter30.json", /application\/json/, /bbf9a744fa5/],
    ["/assets/style.css", /text\/css/, /color: #111/],
    ["/assets/app.js", /application\/javascript/, /pyjit/],
    ["/favicon.svg", /image\/svg\+xml/, /<svg/],
  ];

  for (const [path, ctRe, bodyRe] of cases) {
    const r = await worker.fetch(new Request(`https://pyjit.rjp.io${path}`), env);
    assert.equal(r.status, 200, `expected 200 for ${path}`);
    assert.match(r.headers.get("Content-Type"), ctRe, `content-type for ${path}`);
    assert.match(await r.text(), bodyRe, `body for ${path}`);
  }

  // Immutable cache on fonts
  const rFont = await worker.fetch(
    new Request("https://pyjit.rjp.io/assets/fonts/ibm-plex-mono-400-latin.woff2"),
    env,
  );
  assert.equal(rFont.status, 200);
  assert.equal(rFont.headers.get("Content-Type"), "font/woff2");
  assert.match(rFont.headers.get("Cache-Control"), /immutable/);

  // Path traversal rejected
  const rBad = await worker.fetch(new Request("https://pyjit.rjp.io/..%2Fmanifest.json"), env);
  assert.equal(rBad.status, 400);

  // Unknown route 404
  const r404 = await worker.fetch(new Request("https://pyjit.rjp.io/does-not-exist"), env);
  assert.equal(r404.status, 404);
});

test("Cache API: /simple/numpy/ hits caches.default (R2 read once) and isolates JSON vs HTML", async () => {
  const env = makeEnv();
  const mockCache = makeMockCache();
  const ctx = makeCtx();
  const origCaches = globalThis.caches;
  globalThis.caches = { default: mockCache };
  try {
    // 1st HTML request -> MISS, populates cache
    const html1 = await worker.fetch(
      new Request("https://pyjit.rjp.io/simple/numpy/", { headers: { Accept: "text/html" } }),
      env,
      ctx,
    );
    await ctx.flush();
    assert.equal(html1.status, 200);
    assert.equal(html1.headers.get("X-PyJIT-Cache"), "MISS");
    assert.equal(html1.headers.get("Vary"), "Accept");
    assert.match(html1.headers.get("Content-Type"), /text\/html/);
    assert.match(await html1.text(), /numpy-2\.3\.5/);
    assert.equal(env.PYJIT_BUCKET.getCalls.get("simple/numpy/index.html"), 1);

    // 2nd HTML request -> HIT, zero additional R2 reads
    const html2 = await worker.fetch(
      new Request("https://pyjit.rjp.io/simple/numpy/", { headers: { Accept: "text/html" } }),
      env,
      ctx,
    );
    assert.equal(html2.status, 200);
    assert.equal(html2.headers.get("X-PyJIT-Cache"), "HIT");
    assert.equal(html2.headers.get("Vary"), "Accept");
    assert.match(html2.headers.get("Content-Type"), /text\/html/);
    assert.match(await html2.text(), /numpy-2\.3\.5/);
    assert.equal(env.PYJIT_BUCKET.getCalls.get("simple/numpy/index.html"), 1);

    // 1st PEP 691 JSON request -> MUST NOT collide with cached HTML!
    const json1 = await worker.fetch(
      new Request("https://pyjit.rjp.io/simple/numpy/", {
        headers: { Accept: "application/vnd.pypi.simple.v1+json" },
      }),
      env,
      ctx,
    );
    await ctx.flush();
    assert.equal(json1.status, 200);
    assert.equal(json1.headers.get("X-PyJIT-Cache"), "MISS");
    assert.equal(json1.headers.get("Vary"), "Accept");
    assert.match(json1.headers.get("Content-Type"), /application\/vnd\.pypi\.simple\.v1\+json/);
    const j1 = await json1.json();
    assert.equal(j1.name, "numpy");
    assert.equal(env.PYJIT_BUCKET.getCalls.get("simple/numpy/index.json"), 1);

    // 2nd PEP 691 JSON request -> HIT, zero additional R2 reads
    const json2 = await worker.fetch(
      new Request("https://pyjit.rjp.io/simple/numpy/", {
        headers: { Accept: "application/vnd.pypi.simple.v1+json" },
      }),
      env,
      ctx,
    );
    assert.equal(json2.status, 200);
    assert.equal(json2.headers.get("X-PyJIT-Cache"), "HIT");
    assert.equal(json2.headers.get("Vary"), "Accept");
    assert.match(json2.headers.get("Content-Type"), /application\/vnd\.pypi\.simple\.v1\+json/);
    const j2 = await json2.json();
    assert.equal(j2.name, "numpy");
    assert.equal(env.PYJIT_BUCKET.getCalls.get("simple/numpy/index.json"), 1);
  } finally {
    globalThis.caches = origCaches;
  }
});

test("Cache API: /manifest.json and /packages/*.whl hit cache (R2 read once each)", async () => {
  const env = makeEnv();
  const mockCache = makeMockCache();
  const ctx = makeCtx();
  const origCaches = globalThis.caches;
  globalThis.caches = { default: mockCache };
  try {
    // /manifest.json MISS -> HIT
    const m1 = await worker.fetch(new Request("https://pyjit.rjp.io/manifest.json"), env, ctx);
    await ctx.flush();
    assert.equal(m1.status, 200);
    assert.equal(m1.headers.get("X-PyJIT-Cache"), "MISS");
    assert.equal((await m1.json()).package_count, 70);

    const m2 = await worker.fetch(new Request("https://pyjit.rjp.io/manifest.json"), env, ctx);
    assert.equal(m2.status, 200);
    assert.equal(m2.headers.get("X-PyJIT-Cache"), "HIT");
    assert.equal((await m2.json()).package_count, 70);
    assert.equal(env.PYJIT_BUCKET.getCalls.get("manifest.json"), 1);

    // /packages/*.whl MISS -> HIT
    const whlUrl = "https://pyjit.rjp.io/packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl";
    const w1 = await worker.fetch(new Request(whlUrl), env, ctx);
    await ctx.flush();
    assert.equal(w1.status, 200);
    assert.equal(w1.headers.get("X-PyJIT-Cache"), "MISS");
    assert.equal((await w1.arrayBuffer()).byteLength, 16);

    const w2 = await worker.fetch(new Request(whlUrl), env, ctx);
    assert.equal(w2.status, 200);
    assert.equal(w2.headers.get("X-PyJIT-Cache"), "HIT");
    assert.equal((await w2.arrayBuffer()).byteLength, 16);
    assert.equal(env.PYJIT_BUCKET.getCalls.get("packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl"), 1);
  } finally {
    globalThis.caches = origCaches;
  }
});

test("Cache API: Range (206) and HEAD work cleanly without failing cache.put and hit cache when warm", async () => {
  const env = makeEnv();
  const mockCache = makeMockCache();
  const ctx = makeCtx();
  const origCaches = globalThis.caches;
  globalThis.caches = { default: mockCache };
  try {
    const whlUrl = "https://pyjit.rjp.io/packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl";
    const key = "packages/numpy-2.3.5-cp316-cp316-manylinux_2_34_x86_64.whl";

    // Cold HEAD -> MISS, must NOT call cache.put
    const hCold = await worker.fetch(new Request(whlUrl, { method: "HEAD" }), env, ctx);
    await ctx.flush();
    assert.equal(hCold.status, 200);
    assert.equal(hCold.headers.get("X-PyJIT-Cache"), "MISS");
    assert.equal(hCold.headers.get("Content-Length"), "16");
    assert.equal((await hCold.arrayBuffer()).byteLength, 0);
    assert.equal(mockCache.putCalls.length, 0);
    assert.equal(env.PYJIT_BUCKET.headCalls.get(key), 1);

    // Cold Range (206) -> MISS, streams from R2, must NOT call cache.put
    const rCold = await worker.fetch(
      new Request(whlUrl, { headers: { Range: "bytes=0-3" } }),
      env,
      ctx,
    );
    await ctx.flush();
    assert.equal(rCold.status, 206);
    assert.equal(rCold.headers.get("X-PyJIT-Cache"), "MISS");
    assert.equal(rCold.headers.get("Content-Range"), "bytes 0-3/16");
    assert.deepEqual([...new Uint8Array(await rCold.arrayBuffer())], [0x50, 0x4b, 0x03, 0x04]);
    assert.equal(mockCache.putCalls.length, 0);
    assert.equal(env.PYJIT_BUCKET.getCalls.get(key), 1);

    // Warm cache with full GET (200) -> populates cache
    const full = await worker.fetch(new Request(whlUrl), env, ctx);
    await ctx.flush();
    assert.equal(full.status, 200);
    assert.equal(full.headers.get("X-PyJIT-Cache"), "MISS");
    assert.equal((await full.arrayBuffer()).byteLength, 16);
    assert.equal(mockCache.putCalls.length, 1);
    assert.equal(env.PYJIT_BUCKET.getCalls.get(key), 2);

    // Warm HEAD -> HIT from cached 200 GET, zero additional R2 head/get calls
    const hWarm = await worker.fetch(new Request(whlUrl, { method: "HEAD" }), env, ctx);
    assert.equal(hWarm.status, 200);
    assert.equal(hWarm.headers.get("X-PyJIT-Cache"), "HIT");
    assert.equal(hWarm.headers.get("Content-Length"), "16");
    assert.equal((await hWarm.arrayBuffer()).byteLength, 0);
    assert.equal(env.PYJIT_BUCKET.headCalls.get(key), 1);
    assert.equal(env.PYJIT_BUCKET.getCalls.get(key), 2);

    // Warm Range (206) -> HIT sliced from cached 200 GET, zero additional R2 get calls
    const rWarm = await worker.fetch(
      new Request(whlUrl, { headers: { Range: "bytes=4-7" } }),
      env,
      ctx,
    );
    assert.equal(rWarm.status, 206);
    assert.equal(rWarm.headers.get("X-PyJIT-Cache"), "HIT");
    assert.equal(rWarm.headers.get("Content-Range"), "bytes 4-7/16");
    assert.deepEqual([...new Uint8Array(await rWarm.arrayBuffer())], [1, 2, 3, 4]);
    assert.equal(env.PYJIT_BUCKET.getCalls.get(key), 2);
  } finally {
    globalThis.caches = origCaches;
  }
});

test("Cache API: R2 site/ fallback routes also cache in caches.default", async () => {
  const env = makeEnv();
  const mockCache = makeMockCache();
  const ctx = makeCtx();
  const origCaches = globalThis.caches;
  globalThis.caches = { default: mockCache };
  try {
    const u = "https://pyjit.rjp.io/benchmarks/unknown_dynamic_slug";
    const r1 = await worker.fetch(new Request(u), env, ctx);
    await ctx.flush();
    assert.equal(r1.status, 200);
    assert.equal(r1.headers.get("X-PyJIT-Cache"), "MISS");
    assert.match(await r1.text(), /PyJIT Benchmark Detail/);
    assert.equal(env.PYJIT_BUCKET.getCalls.get("site/benchmarks/detail/index.html"), 1);

    const r2 = await worker.fetch(new Request(u), env, ctx);
    assert.equal(r2.status, 200);
    assert.equal(r2.headers.get("X-PyJIT-Cache"), "HIT");
    assert.match(await r2.text(), /PyJIT Benchmark Detail/);
    assert.equal(env.PYJIT_BUCKET.getCalls.get("site/benchmarks/detail/index.html"), 1);
  } finally {
    globalThis.caches = origCaches;
  }
});
