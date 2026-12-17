(async function () {
  const { loadLatestData, syncChromeMeta, esc, fmtBytes, bindCopyButtons } = window.PyJIT;

  let manifest = null;
  let downloads = null;
  let livePublished = false;
  let sourceLabel = "checking…";
  let snapshotMeta = {};
  let siteCommit = "";
  let searchQ = "";
  let sortKey = "pkg";
  let sortDir = "asc";

  async function tryFetchJson(url) {
    try {
      const r = await fetch(url);
      if (!r.ok) return null;
      return await r.json();
    } catch {
      return null;
    }
  }

  async function loadReleaseData() {
    const isLocalPreview =
      (window.location.hostname === "127.0.0.1" || window.location.hostname === "localhost") &&
      !new URLSearchParams(window.location.search).has("live");

    let liveM = null;
    let liveD = null;
    if (!isLocalPreview) {
      [liveM, liveD] = await Promise.all([
        tryFetchJson("/manifest.json"),
        tryFetchJson("/python-downloads.json"),
      ]);
    }

    let snap = null;
    try {
      const iterData = await loadLatestData();
      syncChromeMeta(iterData.meta);
      siteCommit = (iterData.meta && iterData.meta.commit) || "";
      snap = iterData.releases_snapshot || null;
    } catch {}

    if (liveM && liveD) {
      manifest = liveM;
      downloads = liveD;
      livePublished = true;
      sourceLabel = `live manifest (${liveM.generated_at || "published"})`;
    } else if (snap && snap.manifest) {
      manifest = snap.manifest;
      downloads = snap.python_downloads || {};
      livePublished = false;
      sourceLabel = `build snapshot (${manifest.generated_at || "unpublished"})`;
      snapshotMeta = snap;
    } else {
      manifest = { packages: {}, releases: [] };
      downloads = {};
      livePublished = false;
      sourceLabel = "unavailable";
    }
  }

  function renderStatusBanner() {
    const banner = document.getElementById("rel-status-banner");
    const setupNote = document.getElementById("rel-setup-note");

    if (!livePublished) {
      banner.style.display = "block";
      banner.innerHTML =
        `<strong>Local preview / snapshot mode:</strong> <code>/manifest.json</code> is not served on this origin, so direct download links are shown as disabled until synced to <code>https://pyjit.rjp.io</code>.` +
        (snapshotMeta.tarball_consistency === "pending_manifest_rebuild"
          ? ` <span class="muted">(Displaying consistent manifest record.)</span>`
          : "");
      setupNote.textContent =
        "Point uvx / uv / pip at https://pyjit.rjp.io/simple/ on Linux x86_64 (GLIBC >= 2.34).";
    } else {
      banner.style.display = "none";
      setupNote.textContent =
        "Live package index active on this origin. Requires Linux x86_64 (manylinux_2_34 / GLIBC >= 2.34).";
    }
  }

  function renderTarballs() {
    const manifestReleases = manifest.releases || [];
    const dlEntries = Object.entries(downloads || {});
    if (!manifestReleases.length && !dlEntries.length) {
      document.getElementById("tarball-table").innerHTML =
        `<p class="muted" style="padding:0.9rem;">No runtime tarball metadata available.</p>`;
      return;
    }

    const relBySha = new Map();
    for (const r of manifestReleases) {
      if (r && r.sha256) relBySha.set(r.sha256, r);
    }

    const rows = dlEntries
      .map(([key, info]) => {
        const url = String(info.url || "").replace("https://pypi.python-jit.dev", "https://pyjit.rjp.io");
        const fname = url.split("/").pop() || key;
        const sha = info.sha256 || "";
        const matchedRel = relBySha.get(sha);
        const exactSize = matchedRel && matchedRel.size ? fmtBytes(matchedRel.size) : "—";
        const commitStr = (matchedRel && matchedRel.commit) || siteCommit || "—";
        const actionCell = livePublished
          ? `<a class="badge badge-accent" href="${esc(url)}">Download .tar.zst</a>`
          : `<span class="badge badge-disabled" aria-disabled="true">Sync pending</span>`;
        const shaCell = sha
          ? `<code>${esc(sha.slice(0, 16))}…</code> <button type="button" class="copy-btn" style="margin-left:0.25rem;" data-copy="${esc(sha)}">Copy SHA</button>`
          : "—";
        return `<tr>
          <td class="break-any"><strong><code>${esc(key)}</code></strong><br><span class="muted mono" style="font-size:0.75rem;">${esc(fname)}</span></td>
          <td class="mono"><code>${esc(commitStr.slice(0, 11))}</code></td>
          <td><span class="badge">manylinux_2_34</span></td>
          <td class="num">${exactSize}</td>
          <td class="mono break-any" style="font-size:0.76rem;">${shaCell}</td>
          <td>${actionCell}</td>
        </tr>`;
      })
      .join("");

    document.getElementById("tarball-table").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th>Runtime Archive</th>
            <th>Commit</th>
            <th>Target</th>
            <th class="num">Size</th>
            <th>SHA-256</th>
            <th>Download</th>
          </tr>
        </thead>
        <tbody>${rows}</tbody>
      </table>
    `;
    bindCopyButtons(document.getElementById("tarball-table"));
  }

  function flattenWheels() {
    const out = [];
    for (const [pkg, info] of Object.entries(manifest.packages || {})) {
      for (const f of info.files || []) {
        out.push({
          pkg,
          version: f.version || (info.versions || [])[0] || "",
          filename: f.filename || "",
          size: Number(f.size || 0),
          sha256: f.sha256 || "",
          url: `/packages/${encodeURIComponent(f.filename || "")}`,
        });
      }
    }
    return out;
  }

  function sortIndicator(col) {
    if (sortKey !== col) return "";
    return sortDir === "asc" ? " ↑" : " ↓";
  }

  function renderWheels() {
    const all = flattenWheels();
    const ql = searchQ.trim().toLowerCase();
    const list = all.filter(
      (w) =>
        !ql ||
        w.pkg.toLowerCase().includes(ql) ||
        w.filename.toLowerCase().includes(ql) ||
        w.version.toLowerCase().includes(ql),
    );
    const totalBytes = list.reduce((a, w) => a + w.size, 0);
    document.getElementById("wheel-count").textContent = ql
      ? `${list.length} of ${all.length} wheels · ${fmtBytes(totalBytes)}`
      : `${all.length} wheels · ${fmtBytes(totalBytes)}`;

    const mul = sortDir === "asc" ? 1 : -1;
    list.sort((a, b) => {
      if (sortKey === "size") return (a.size - b.size) * mul;
      if (sortKey === "version") return a.version.localeCompare(b.version) * mul;
      return a.pkg.localeCompare(b.pkg) * mul;
    });

    const rows = list
      .map((w) => {
        const pkgLink = livePublished
          ? `<a href="/simple/${encodeURIComponent(w.pkg)}/"><strong><code>${esc(w.pkg)}</code></strong></a>`
          : `<strong><code>${esc(w.pkg)}</code></strong>`;
        const dlCell = livePublished
          ? `<a class="badge badge-accent" href="${esc(w.url)}">.whl</a>`
          : `<span class="badge badge-disabled" aria-disabled="true">.whl</span>`;
        const shaCell = w.sha256
          ? `<code>${esc(w.sha256.slice(0, 12))}…</code> <button type="button" class="copy-btn" data-copy="${esc(w.sha256)}">Copy SHA</button>`
          : "—";
        return `<tr>
          <td>${pkgLink}</td>
          <td class="mono">${esc(w.version)}</td>
          <td class="num">${fmtBytes(w.size)}</td>
          <td class="mono" style="font-size:0.75rem;">${shaCell}</td>
          <td>${dlCell}</td>
        </tr>`;
      })
      .join("");

    document.getElementById("wheel-table").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${sortKey === "pkg" ? "sort-active" : ""}" data-wsort="pkg">Package${sortIndicator("pkg")}</th>
            <th class="sortable ${sortKey === "version" ? "sort-active" : ""}" data-wsort="version">Version${sortIndicator("version")}</th>
            <th class="num sortable ${sortKey === "size" ? "sort-active" : ""}" data-wsort="size">Size${sortIndicator("size")}</th>
            <th>SHA-256</th>
            <th>Wheel</th>
          </tr>
        </thead>
        <tbody>${rows || '<tr><td colspan="5" class="muted" style="text-align:center;padding:1rem;">No matching wheels.</td></tr>'}</tbody>
      </table>
    `;

    document.querySelectorAll("#wheel-table th[data-wsort]").forEach((th) => {
      th.addEventListener("click", () => {
        const col = th.dataset.wsort;
        if (sortKey === col) sortDir = sortDir === "asc" ? "desc" : "asc";
        else {
          sortKey = col;
          sortDir = col === "size" ? "desc" : "asc";
        }
        renderWheels();
      });
    });
    bindCopyButtons(document.getElementById("wheel-table"));
  }

  await loadReleaseData();
  renderStatusBanner();

  const srcBadge = document.getElementById("rel-source-badge");
  srcBadge.textContent = sourceLabel;
  srcBadge.className = livePublished ? "badge badge-win" : "badge badge-warn";

  renderTarballs();
  renderWheels();
  bindCopyButtons(document.getElementById("rel-setup-section"));

  document.getElementById("wheel-search").addEventListener("input", (e) => {
    searchQ = e.target.value;
    renderWheels();
  });
  document.getElementById("wheel-sort").addEventListener("change", (e) => {
    const [k, d] = e.target.value.split(":");
    sortKey = k;
    sortDir = d;
    renderWheels();
  });
})();
