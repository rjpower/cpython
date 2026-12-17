(async function () {
  const {
    loadJson,
    loadLatestData,
    syncChromeMeta,
    esc,
    fmtX,
    fmtTime,
    fmtElapsedDelta,
    fmtBytes,
    speedupClass,
    renderBarChart,
    renderDistributionPlot,
  } = window.PyJIT;

  const VALID_SUITES = ["pyperformance", "apps16", "real8", "showcase"];
  const state = {
    suite: "pyperformance",
    q: "",
    category: "all",
    winFilter: "all",
    sortKey: "speedup",
    sortDir: "desc",
    apps16Baseline: "main_bolt",
    apps16Build: "bolt_on",
    expandedReal8: new Set(),
    expandedCause: new Set(),
  };

  let data = null;
  let expl = { by_name: {}, by_suite: {} };

  function geomean(vals) {
    const pos = vals.filter((v) => typeof v === "number" && v > 0 && Number.isFinite(v));
    if (!pos.length) return null;
    return Math.exp(pos.reduce((acc, v) => acc + Math.log(v), 0) / pos.length);
  }

  function getExplanation(suiteKey, name) {
    return (expl.by_suite && expl.by_suite[suiteKey] && expl.by_suite[suiteKey][name]) ||
      (expl.by_name && expl.by_name[name]) ||
      null;
  }

  function readLocationState() {
    const hash = (window.location.hash || "").replace(/^#/, "").toLowerCase();
    const qs = new URLSearchParams(window.location.search);
    const qSuite = (qs.get("suite") || "").toLowerCase();
    if (VALID_SUITES.includes(hash)) state.suite = hash;
    else if (VALID_SUITES.includes(qSuite)) state.suite = qSuite;
    if (qs.get("q")) state.q = qs.get("q");
    if (qs.get("cat")) state.category = qs.get("cat");
  }

  function setSuite(suite, pushHash = true) {
    if (!VALID_SUITES.includes(suite)) suite = "pyperformance";
    state.suite = suite;
    state.category = "all";
    state.winFilter = "all";
    state.sortKey = "speedup";
    state.sortDir = "desc";
    if (pushHash && window.location.hash !== `#${suite}`) {
      history.replaceState(null, "", `#${suite}`);
    }
    render();
  }

  function sortIndicator(key) {
    if (state.sortKey !== key) return "";
    return state.sortDir === "asc" ? " ↑" : " ↓";
  }

  function toggleSort(key, defaultDir = "desc") {
    if (state.sortKey === key) {
      state.sortDir = state.sortDir === "asc" ? "desc" : "asc";
    } else {
      state.sortKey = key;
      state.sortDir = defaultDir;
    }
    if (state.suite === "pyperformance") renderPyperformanceResults();
    else render();
  }

  function showShaModal(row) {
    const dlg = document.getElementById("sha-dialog");
    const digs = row.digests || {};
    const dCpy = digs.cpython_315 || null;
    const dOn = digs.pyjit_trace_on || null;
    const dOff = digs.pyjit_trace_off || null;
    const allMatch = Boolean(row.digest_match === true && dCpy && dOn && dOff && dCpy === dOn && dOn === dOff);

    document.getElementById("sha-title").textContent = `${row.name} — 3-Way Output Digest Check`;
    document.getElementById("sha-body").textContent = allMatch
      ? "All three compared runtime configurations produced identical harness SHA-256 output digests."
      : "Digests do not confirm a 3-way match (missing or mismatched digest).";
    document.getElementById("sha-digests-table").innerHTML = `
      <table class="data-table" style="font-size:0.8rem;">
        <thead><tr><th>Runtime Configuration</th><th>SHA-256 Output Digest</th></tr></thead>
        <tbody>
          <tr><td>CPython 3.15.1 BOLT</td><td class="mono break-any">${esc(dCpy || "Not recorded")}</td></tr>
          <tr><td>PyJIT 3.16 BOLT (+Tr)</td><td class="mono break-any">${esc(dOn || "Not recorded")}</td></tr>
          <tr><td>PyJIT 3.16 BOLT (-Tr)</td><td class="mono break-any">${esc(dOff || "Not recorded")}</td></tr>
        </tbody>
      </table>
      <p class="muted" style="font-size:0.78rem;margin:0.5rem 0 0;">
        Status derived from data: <strong>${allMatch ? "3/3 exact match" : "Mismatch / incomplete"}</strong>.
      </p>
    `;
    dlg.showModal();
  }

  function renderTabs() {
    document.querySelectorAll(".tab-btn[data-suite]").forEach((btn) => {
      const active = btn.dataset.suite === state.suite;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", active ? "true" : "false");
    });
  }

  function renderDigestBadge(row, suiteKey) {
    const ok = row.digest_match === true;
    const label = ok ? "3/3 match" : row.digest ? "Mismatch" : "No digest";
    const cls = ok ? "badge badge-win badge-sha" : "badge badge-loss badge-sha";
    return `<button type="button" class="${cls}" data-sha-suite="${esc(suiteKey)}" data-sha-name="${esc(row.name)}">${label}</button>`;
  }

  function renderShowcase() {
    const sc = data.suites.showcase;
    const banner = document.getElementById("suite-baseline-banner");
    banner.style.display = "block";
    banner.innerHTML =
      `<strong>Selected Compute Kernels (5):</strong> ${esc(sc.baseline_note)} ` +
      `All 5 kernels run in Tier-2 Method-JIT (<code>0</code> linked traces).`;

    const rssHigher = sc.rows.filter((r) => r.rss_delta_mb > 0);
    document.getElementById("suite-summary-strip").innerHTML = `
      <div class="kpi-card"><div class="kpi-label">Geomean (+Tr)</div><div class="kpi-value">${fmtX(sc.geomean_trace_on)}</div><div class="kpi-sub">vs CPython 3.15.1 BOLT</div></div>
      <div class="kpi-card"><div class="kpi-label">Geomean (-Tr)</div><div class="kpi-value">${fmtX(sc.geomean_trace_off)}</div><div class="kpi-sub">Method-JIT only (Trace OFF)</div></div>
      <div class="kpi-card"><div class="kpi-label">3-Way Output Digests</div><div class="kpi-value">${sc.sha_verified}/${sc.count}</div><div class="kpi-sub">CPy 3.15.1 == PyJIT +Tr == PyJIT -Tr</div></div>
      <div class="kpi-card kpi-card-muted"><div class="kpi-label">Peak RSS Tradeoff</div><div class="kpi-value" style="font-size:1.35rem;color:var(--text);">${rssHigher.length}/${sc.count} higher</div><div class="kpi-sub">+29 to +39 MiB on 4 kernels; −95.2 MiB on fixed_key_dict_marshal</div></div>
    `;
    document.getElementById("suite-regressions").innerHTML = "";
    document.getElementById("suite-controls").innerHTML = "";
    document.getElementById("category-pills").innerHTML = "";

    const rows = [...sc.rows];
    const mul = state.sortDir === "asc" ? 1 : -1;
    rows.sort((a, b) => {
      if (state.sortKey === "name") return a.name.localeCompare(b.name) * mul;
      if (state.sortKey === "cpython_s") return (a.cpython_s - b.cpython_s) * mul;
      if (state.sortKey === "pyjit_on_s") return (a.pyjit_on_s - b.pyjit_on_s) * mul;
      if (state.sortKey === "speedup_off") return (a.speedup_trace_off - b.speedup_trace_off) * mul;
      if (state.sortKey === "rss") return (a.rss_delta_mb - b.rss_delta_mb) * mul;
      return (a.speedup_trace_on - b.speedup_trace_on) * mul;
    });

    document.getElementById("suite-chart").innerHTML = `
      <div class="chart-title">Selected Compute Kernels — Speedup vs CPython 3.15.1 BOLT (Log scale) <span class="chart-sub">Select a kernel name to open IR &amp; x86-64 disassembly</span></div>
      ${renderBarChart(rows.map((r) => ({ label: r.label, value: r.speedup_trace_on, href: r.asm_url })), { width: 860, labelW: 245 })}
    `;

    const rowsHtml = rows
      .map(
        (r) => `<tr>
          <td><a href="${esc(r.url)}"><strong>${esc(r.label)}</strong></a><br><span class="muted mono" style="font-size:0.74rem;">${esc(r.name)}</span></td>
          <td class="num">${fmtTime(r.cpython_s)}</td>
          <td class="num">${fmtTime(r.pyjit_on_s)}</td>
          <td class="num ${speedupClass(r.speedup_trace_on)}">${fmtX(r.speedup_trace_on)}</td>
          <td class="num ${speedupClass(r.speedup_trace_off)}">${fmtX(r.speedup_trace_off)}</td>
          <td class="num">${r.cpython_rss_mb.toFixed(1)} → ${r.pyjit_rss_mb.toFixed(1)} MiB <span class="${r.rss_delta_mb < 0 ? "speedup-pos" : "muted"}">(${r.rss_delta_mb >= 0 ? "+" : ""}${r.rss_delta_mb.toFixed(1)})</span></td>
          <td>${renderDigestBadge(r, "showcase")}</td>
          <td><a class="badge badge-accent" href="${esc(r.asm_url)}">IR &amp; Asm</a></td>
        </tr>`,
      )
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Kernel${sortIndicator("name")}</th>
            <th class="num sortable ${state.sortKey === "cpython_s" ? "sort-active" : ""}" data-sort="cpython_s">CPy 3.15.1${sortIndicator("cpython_s")}</th>
            <th class="num sortable ${state.sortKey === "pyjit_on_s" ? "sort-active" : ""}" data-sort="pyjit_on_s">PyJIT (+Tr)${sortIndicator("pyjit_on_s")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Ratio (+Tr)${sortIndicator("speedup")}</th>
            <th class="num sortable ${state.sortKey === "speedup_off" ? "sort-active" : ""}" data-sort="speedup_off">Ratio (-Tr)${sortIndicator("speedup_off")}</th>
            <th class="num sortable ${state.sortKey === "rss" ? "sort-active" : ""}" data-sort="rss">Peak RSS${sortIndicator("rss")}</th>
            <th>Digest</th>
            <th>Compiler</th>
          </tr>
        </thead>
        <tbody>
          ${rowsHtml}
          <tr class="summary-row">
            <td colspan="3">Geomean (5 kernels)</td>
            <td class="num speedup-pos">${fmtX(sc.geomean_trace_on)}</td>
            <td class="num speedup-pos">${fmtX(sc.geomean_trace_off)}</td>
            <td class="num">${rssHigher.length}/5 higher RSS</td>
            <td colspan="2">${sc.sha_verified}/${sc.count} match</td>
          </tr>
        </tbody>
      </table>
    `;
    document.getElementById("suite-notes").innerHTML = "";
  }

  function renderReal8() {
    const r8 = data.suites.real8;
    const banner = document.getElementById("suite-baseline-banner");
    banner.style.display = "block";
    banner.innerHTML =
      `<strong>Real-8 Containerized Applications:</strong> ${esc(r8.baseline_note)} ` +
      `Peak RSS increases on 8/8 apps (+20 to +113 MiB).`;

    document.getElementById("suite-summary-strip").innerHTML = `
      <div class="kpi-card"><div class="kpi-label">End-to-End Geomean (+Tr)</div><div class="kpi-value">${fmtX(r8.geomean_trace_on)}</div><div class="kpi-sub">${fmtElapsedDelta(r8.geomean_trace_on)} vs CPython 3.15.1 BOLT</div></div>
      <div class="kpi-card"><div class="kpi-label">11 Pure-Python Stages</div><div class="kpi-value">${fmtX(r8.pure_python_geomean_trace_on)}</div><div class="kpi-sub">Selected by stage-name prefix (C/Rust stages vary 0.83×–1.28×)</div></div>
      <div class="kpi-card"><div class="kpi-label">Geomean (-Tr)</div><div class="kpi-value">${fmtX(r8.geomean_trace_off)}</div><div class="kpi-sub">Method-JIT only (+0.09% trace delta)</div></div>
      <div class="kpi-card"><div class="kpi-label">3-Way Output Digests</div><div class="kpi-value">${r8.sha_verified}/${r8.count}</div><div class="kpi-sub">CPy 3.15.1 == PyJIT +Tr == PyJIT -Tr</div></div>
    `;
    document.getElementById("suite-regressions").innerHTML = "";
    document.getElementById("suite-controls").innerHTML = `
      <span class="muted" style="font-size:0.85rem;">Select <strong>Stages</strong> on any row to expand per-stage timings, or click an app name for its detail page and source code.</span>
    `;
    document.getElementById("category-pills").innerHTML = "";

    const rows = [...r8.rows];
    const mul = state.sortDir === "asc" ? 1 : -1;
    rows.sort((a, b) => {
      if (state.sortKey === "name") return a.name.localeCompare(b.name) * mul;
      if (state.sortKey === "cpython_s") return (a.cpython_s - b.cpython_s) * mul;
      if (state.sortKey === "pyjit_on_s") return (a.pyjit_on_s - b.pyjit_on_s) * mul;
      if (state.sortKey === "speedup_off") return (a.speedup_trace_off - b.speedup_trace_off) * mul;
      if (state.sortKey === "rss") return (a.rss_delta_mb - b.rss_delta_mb) * mul;
      return (a.speedup_trace_on - b.speedup_trace_on) * mul;
    });

    document.getElementById("suite-chart").innerHTML = `
      <div class="chart-title">Real-8 Containerized Apps — End-to-End Speedup vs CPython 3.15.1 BOLT (Log scale)</div>
      ${renderBarChart(rows.map((r) => ({ label: r.label, value: r.speedup_trace_on, href: r.url })), { width: 860, labelW: 235 })}
    `;

    const body = rows
      .map((r) => {
        const isOpen = state.expandedReal8.has(r.name);
        let stageRow = "";
        if (isOpen) {
          const stHtml = r.stages
            .map(
              (st) => `<tr>
                <td><code>${esc(st.stage)}</code> ${st.is_pure_python ? '<span class="badge badge-accent">Pure Python</span>' : '<span class="badge">Other / Native</span>'}</td>
                <td class="num">${fmtTime(st.cpython_s)}</td>
                <td class="num">${fmtTime(st.pyjit_on_s)}</td>
                <td class="num ${speedupClass(st.speedup_trace_on)}">${fmtX(st.speedup_trace_on)}</td>
                <td class="num ${speedupClass(st.speedup_trace_off)}">${fmtX(st.speedup_trace_off)}</td>
              </tr>`,
            )
            .join("");
          stageRow = `<tr class="stage-detail-row"><td colspan="8">
            <table class="data-table" style="font-size:0.82rem;">
              <thead><tr><th>Stage</th><th class="num">CPy 3.15.1</th><th class="num">PyJIT (+Tr)</th><th class="num">Ratio (+Tr)</th><th class="num">Ratio (-Tr)</th></tr></thead>
              <tbody>${stHtml}</tbody>
            </table>
          </td></tr>`;
        }
        return `<tr>
          <td><a href="${esc(r.url)}"><strong>${esc(r.label)}</strong></a><br><span class="muted mono" style="font-size:0.74rem;">${esc(r.name)}</span></td>
          <td class="num">${fmtTime(r.cpython_s)}</td>
          <td class="num">${fmtTime(r.pyjit_on_s)}</td>
          <td class="num ${speedupClass(r.speedup_trace_on)}">${fmtX(r.speedup_trace_on)}</td>
          <td class="num ${speedupClass(r.speedup_trace_off)}">${fmtX(r.speedup_trace_off)}</td>
          <td class="num">${r.cpython_rss_mb.toFixed(0)} → ${r.pyjit_rss_mb.toFixed(0)} MiB <span class="muted">(+${r.rss_delta_mb.toFixed(0)})</span></td>
          <td>${renderDigestBadge(r, "real8")}</td>
          <td><button type="button" class="copy-btn" data-expand-r8="${esc(r.name)}" aria-expanded="${isOpen ? "true" : "false"}">${isOpen ? "Hide" : `Stages (${r.stages.length})`}</button></td>
        </tr>${stageRow}`;
      })
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Application${sortIndicator("name")}</th>
            <th class="num sortable ${state.sortKey === "cpython_s" ? "sort-active" : ""}" data-sort="cpython_s">CPy 3.15.1${sortIndicator("cpython_s")}</th>
            <th class="num sortable ${state.sortKey === "pyjit_on_s" ? "sort-active" : ""}" data-sort="pyjit_on_s">PyJIT (+Tr)${sortIndicator("pyjit_on_s")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Ratio (+Tr)${sortIndicator("speedup")}</th>
            <th class="num sortable ${state.sortKey === "speedup_off" ? "sort-active" : ""}" data-sort="speedup_off">Ratio (-Tr)${sortIndicator("speedup_off")}</th>
            <th class="num sortable ${state.sortKey === "rss" ? "sort-active" : ""}" data-sort="rss">Peak RSS${sortIndicator("rss")}</th>
            <th>Digest</th>
            <th>Stages</th>
          </tr>
        </thead>
        <tbody>
          ${body}
          <tr class="summary-row">
            <td colspan="3">Geomean (8 apps)</td>
            <td class="num speedup-pos">${fmtX(r8.geomean_trace_on)}</td>
            <td class="num speedup-pos">${fmtX(r8.geomean_trace_off)}</td>
            <td class="num">8/8 higher RSS</td>
            <td colspan="2">${r8.sha_verified}/${r8.count} match</td>
          </tr>
        </tbody>
      </table>
    `;
    document.getElementById("suite-notes").innerHTML = "";
  }

  function renderApps16() {
    const a16 = data.suites.apps16;
    const useBase = state.apps16Baseline === "baseline_default";
    const build = state.apps16Build;

    const banner = document.getElementById("suite-baseline-banner");
    banner.style.display = "block";
    banner.innerHTML = `<strong>Baseline Disclosure:</strong> ${esc(a16.baseline_note)}`;

    function getBaseTime(r) {
      return useBase ? r.base_gcc_s : r.main_bolt_s;
    }
    function getCandTime(r) {
      if (build === "bolt_off") return r.pyjit_bolt_off_s;
      if (build === "gcc_on") return r.pyjit_gcc_on_s;
      return r.pyjit_bolt_on_s;
    }
    // Recompute exact ratio directly from selected baseline / selected candidate medians!
    function getExactRatio(r) {
      const b = getBaseTime(r);
      const c = getCandTime(r);
      if (b === null || b === undefined || !c || c <= 0) return null;
      return b / c;
    }

    const eligible = a16.rows.filter((r) => getExactRatio(r) !== null);
    const activeGeomean = geomean(eligible.map((r) => getExactRatio(r)));
    const refMainOnGm = geomean(eligible.map((r) => r.main_bolt_s / r.pyjit_bolt_on_s));
    const refMainOffGm = geomean(eligible.map((r) => r.main_bolt_s / r.pyjit_bolt_off_s));
    const winsActive = eligible.filter((r) => getExactRatio(r) >= 1.0).length;

    const buildLabel =
      build === "bolt_off" ? "PyJIT BOLT (-Tr)" : build === "gcc_on" ? "PyJIT GCC -O3 (+Tr)" : "PyJIT BOLT (+Tr)";
    const baseLabel = useBase ? "CPython 3.16 baseline-default GCC (14 apps)" : "CPython 3.16 main-bolt (16 apps)";

    document.getElementById("suite-summary-strip").innerHTML = `
      <div class="kpi-card"><div class="kpi-label">Active Selection (${eligible.length} apps)</div><div class="kpi-value">${fmtX(activeGeomean)}</div><div class="kpi-sub">${esc(buildLabel)} vs ${esc(baseLabel)} · ${winsActive}/${eligible.length} &ge; 1.00×</div></div>
      <div class="kpi-card"><div class="kpi-label">BOLT +Tr vs main-bolt (${eligible.length})</div><div class="kpi-value">${fmtX(refMainOnGm)}</div><div class="kpi-sub">Iter 20 main-bolt baseline</div></div>
      <div class="kpi-card"><div class="kpi-label">BOLT -Tr vs main-bolt (${eligible.length})</div><div class="kpi-value">${fmtX(refMainOffGm)}</div><div class="kpi-sub">Method-JIT only (Trace OFF)</div></div>
      <div class="kpi-card kpi-card-muted"><div class="kpi-label">Trace-JIT Delta (+Tr / -Tr)</div><div class="kpi-value" style="font-size:1.45rem;color:var(--text);">${(((refMainOnGm / refMainOffGm) - 1) * 100 >= 0 ? "+" : "")}${(((refMainOnGm / refMainOffGm) - 1) * 100).toFixed(2)}%</div><div class="kpi-sub">mako +12.2%, tomli_loads +4.4%; 7/16 slightly lower</div></div>
    `;
    document.getElementById("suite-regressions").innerHTML = "";
    document.getElementById("suite-controls").innerHTML = `
      <label style="font-size:0.84rem;">Baseline:
        <select id="apps16-base" class="select-input">
          <option value="main_bolt" ${!useBase ? "selected" : ""}>CPython 3.16 main-bolt (16 apps, Iter 20)</option>
          <option value="baseline_default" ${useBase ? "selected" : ""}>CPython 3.16 baseline-default GCC (14 apps, Iter 20)</option>
        </select>
      </label>
      <label style="font-size:0.84rem;">PyJIT Build:
        <select id="apps16-build" class="select-input">
          <option value="bolt_on" ${build === "bolt_on" ? "selected" : ""}>BOLT + Trace ON (+Tr)</option>
          <option value="bolt_off" ${build === "bolt_off" ? "selected" : ""}>BOLT + Trace OFF (-Tr)</option>
          <option value="gcc_on" ${build === "gcc_on" ? "selected" : ""}>GCC -O3 + Trace ON</option>
        </select>
      </label>
    `;
    document.getElementById("category-pills").innerHTML = "";

    const rows = [...eligible];
    const mul = state.sortDir === "asc" ? 1 : -1;
    rows.sort((a, b) => {
      if (state.sortKey === "name") return a.name.localeCompare(b.name) * mul;
      if (state.sortKey === "base") return (getBaseTime(a) - getBaseTime(b)) * mul;
      if (state.sortKey === "cand") return (getCandTime(a) - getCandTime(b)) * mul;
      if (state.sortKey === "main_on") return (a.speedup_vs_main_bolt - b.speedup_vs_main_bolt) * mul;
      if (state.sortKey === "main_off") return (a.speedup_vs_main_bolt_off - b.speedup_vs_main_bolt_off) * mul;
      return ((getExactRatio(a) || 0) - (getExactRatio(b) || 0)) * mul;
    });

    document.getElementById("suite-chart").innerHTML = `
      <div class="chart-title">16-App Pure-Python — ${esc(buildLabel)} vs ${esc(baseLabel)} (Geomean ${fmtX(activeGeomean)}, log scale)</div>
      ${renderBarChart(rows.map((r) => ({ label: r.name, value: getExactRatio(r), href: r.url })), { width: 860, labelW: 230 })}
    `;

    const body = rows
      .map((r) => {
        const ratio = getExactRatio(r);
        const baseT = getBaseTime(r);
        const candT = getCandTime(r);
        return `<tr>
          <td><a href="${esc(r.url)}"><code>${esc(r.name)}</code></a>${r.asm_url ? ` <a class="badge badge-accent" href="${esc(r.asm_url)}">Asm</a>` : ""}</td>
          <td class="num">${fmtTime(baseT)}</td>
          <td class="num">${fmtTime(candT)}</td>
          <td class="num ${speedupClass(ratio)}">${fmtX(ratio)}</td>
          <td class="num ${speedupClass(ratio)}">${fmtElapsedDelta(ratio)}</td>
          <td class="num ${speedupClass(r.speedup_vs_main_bolt)}">${fmtX(r.speedup_vs_main_bolt)}</td>
          <td class="num ${speedupClass(r.speedup_vs_main_bolt_off)}">${fmtX(r.speedup_vs_main_bolt_off)}</td>
        </tr>`;
      })
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Benchmark${sortIndicator("name")}</th>
            <th class="num sortable ${state.sortKey === "base" ? "sort-active" : ""}" data-sort="base">Selected Baseline${sortIndicator("base")}</th>
            <th class="num sortable ${state.sortKey === "cand" ? "sort-active" : ""}" data-sort="cand">Selected PyJIT${sortIndicator("cand")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Selected Ratio${sortIndicator("speedup")}</th>
            <th class="num">Time Delta</th>
            <th class="num sortable ${state.sortKey === "main_on" ? "sort-active" : ""}" data-sort="main_on">BOLT +Tr vs main${sortIndicator("main_on")}</th>
            <th class="num sortable ${state.sortKey === "main_off" ? "sort-active" : ""}" data-sort="main_off">BOLT -Tr vs main${sortIndicator("main_off")}</th>
          </tr>
        </thead>
        <tbody>
          ${body}
          <tr class="summary-row">
            <td colspan="3">Geomean (${rows.length} eligible apps)</td>
            <td class="num speedup-pos">${fmtX(activeGeomean)}</td>
            <td class="num">${fmtElapsedDelta(activeGeomean)}</td>
            <td class="num speedup-pos">${fmtX(refMainOnGm)}</td>
            <td class="num speedup-pos">${fmtX(refMainOffGm)}</td>
          </tr>
        </tbody>
      </table>
    `;
    document.getElementById("suite-notes").innerHTML = useBase
      ? `<div class="box" style="font-size:0.84rem;"><strong>Note:</strong> 2 of 16 apps (<code>sqlalchemy_declarative</code>, <code>networkx_k_core</code>) are absent from <code>iter20_16_base_gcc.json</code> (missing <code>_sqlite3</code>/<code>_bz2</code>). All geomeans above aggregate the same 14 eligible apps.</div>`
      : "";
  }

  function renderPyperformanceChrome() {
    const pp = data.suites.pyperformance;
    const banner = document.getElementById("suite-baseline-banner");
    banner.style.display = "block";
    banner.innerHTML =
      `<strong>pyperformance 1.14.0:</strong> Same-session, same-toolchain comparison against CPython 3.16 <code>main-bolt</code> ` +
      `(<code>${pp.completed}</code> common results from <code>${pp.targets_completed}/${pp.targets_total}</code> targets). ` +
      `Excluding unported <code>coverage</code> PyTracer fallback: <strong>${fmtX(pp.geomean_excluding_coverage)}</strong>.`;

    document.getElementById("suite-summary-strip").innerHTML = `
      <div class="kpi-card"><div class="kpi-label">Geomean (${pp.completed} results)</div><div class="kpi-value">${fmtX(pp.geomean)}</div><div class="kpi-sub">vs CPython 3.16 main-bolt (LTO+PGO+BOLT)</div></div>
      <div class="kpi-card"><div class="kpi-label">Statistical Breakdown</div><div class="kpi-value" style="font-size:1.35rem;color:var(--text);">${pp.significant_faster} faster · ${pp.ties} tie · ${pp.significant_slower} slower</div><div class="kpi-sub">${pp.faster_1_5x} &ge; 1.5× · ${pp.faster_2x} &ge; 2.0×</div></div>
      <div class="kpi-card kpi-card-muted"><div class="kpi-label">Regressions (&lt; 0.95×)</div><div class="kpi-value" style="color:var(--loss);">${pp.slower_5pct}</div><div class="kpi-sub">${pp.worst_regressions.slice(0, 3).map((w) => `${w.name} ${fmtX(w.speedup)}`).join(" · ")}</div></div>
      <div class="kpi-card kpi-card-muted"><div class="kpi-label">Range (Worst → Best)</div><div class="kpi-value" style="font-size:1.35rem;color:var(--text);">${fmtX(pp.worst_regressions[0].speedup)} → ${fmtX(pp.rows[0].speedup)}</div><div class="kpi-sub"><code>${esc(pp.worst_regressions[0].name)}</code> to <code>${esc(pp.rows[0].name)}</code></div></div>
    `;

    const slowerAll = pp.rows.filter((r) => r.speedup < 1.0).sort((a, b) => a.speedup - b.speedup);
    document.getElementById("suite-regressions").innerHTML = `
      <details class="disclosure">
        <summary>
          <span>Notable Slowdowns (${pp.significant_slower} regressions, worst-first)</span>
          <span class="muted mono" style="font-size:0.78rem;font-weight:400;">
            ${slowerAll.slice(0, 5).map((r) => `${r.name} ${fmtX(r.speedup)}`).join(" · ")}
          </span>
        </summary>
        <div style="margin-top:0.6rem;display:grid;grid-template-columns:repeat(auto-fill,minmax(min(270px,100%),1fr));gap:0.4rem;font-size:0.82rem;">
          ${slowerAll
            .map((r) => {
              const ex = getExplanation("pyperformance", r.name);
              const badge = ex
                ? `<span class="badge ${ex.evidence_level === "measured" ? "badge-measured" : "badge-inferred"}">${esc(ex.short_cause)}</span>`
                : "";
              return `<div style="display:flex;justify-content:space-between;align-items:center;gap:0.4rem;padding:0.25rem 0.4rem;background:var(--bg);border:1px solid var(--border);border-radius:4px;">
                <a href="${esc(r.url)}" class="mono">${esc(r.name)}</a>
                <span style="display:inline-flex;align-items:center;gap:0.35rem;">${badge}<strong class="speedup-neg mono">${fmtX(r.speedup)}</strong></span>
              </div>`;
            })
            .join("")}
        </div>
      </details>
    `;

    document.getElementById("suite-controls").innerHTML = `
      <input id="pp-search" class="search-input" type="search" placeholder="Search 121 benchmarks by name, category, or cause…" value="${esc(state.q)}" aria-label="Search pyperformance benchmarks" />
      <select id="pp-winfilter" class="select-input" aria-label="Filter direction">
        <option value="all" ${state.winFilter === "all" ? "selected" : ""}>All (${pp.completed})</option>
        <option value="losses" ${state.winFilter === "losses" ? "selected" : ""}>Slower &lt; 1.00× (${pp.losses})</option>
        <option value="wins" ${state.winFilter === "wins" ? "selected" : ""}>Faster &ge; 1.00× (${pp.wins})</option>
        <option value="fast" ${state.winFilter === "fast" ? "selected" : ""}>&ge; 1.50× (${pp.faster_1_5x})</option>
      </select>
      <select id="pp-sort" class="select-input" aria-label="Sort order">
        <option value="speedup:desc" ${state.sortKey === "speedup" && state.sortDir === "desc" ? "selected" : ""}>Sort: Highest ratio first</option>
        <option value="speedup:asc" ${state.sortKey === "speedup" && state.sortDir === "asc" ? "selected" : ""}>Sort: Lowest ratio first (regressions)</option>
        <option value="name:asc" ${state.sortKey === "name" ? "selected" : ""}>Sort: Name A–Z</option>
        <option value="main_bolt_s:desc" ${state.sortKey === "main_bolt_s" ? "selected" : ""}>Sort: Baseline time</option>
      </select>
    `;

    const searchEl = document.getElementById("pp-search");
    searchEl.addEventListener("input", () => {
      state.q = searchEl.value;
      renderPyperformanceResults();
    });
    document.getElementById("pp-winfilter").addEventListener("change", (e) => {
      state.winFilter = e.target.value;
      renderPyperformanceResults();
    });
    document.getElementById("pp-sort").addEventListener("change", (e) => {
      const [k, d] = e.target.value.split(":");
      state.sortKey = k;
      state.sortDir = d;
      renderPyperformanceResults();
    });

    renderPyperformanceResults();
  }

  function renderPyperformanceResults() {
    const pp = data.suites.pyperformance;
    const catPills = [
      `<button type="button" class="pill ${state.category === "all" ? "active" : ""}" data-cat="all">all (${pp.completed}) · ${fmtX(pp.geomean)}</button>`,
      ...pp.categories.map(
        (c) =>
          `<button type="button" class="pill ${state.category === c.category ? "active" : ""}" data-cat="${esc(c.category)}">${esc(c.category)} (${c.count}) · ${fmtX(c.geomean)}</button>`,
      ),
    ];
    document.getElementById("category-pills").innerHTML = catPills.join("");
    document.querySelectorAll("#category-pills [data-cat]").forEach((pill) => {
      pill.addEventListener("click", () => {
        state.category = pill.dataset.cat;
        renderPyperformanceResults();
      });
    });

    const ql = state.q.trim().toLowerCase();
    const rows = pp.rows.filter((r) => {
      if (state.category !== "all" && r.category !== state.category) return false;
      if (state.winFilter === "wins" && r.speedup < 1.0) return false;
      if (state.winFilter === "fast" && r.speedup < 1.5) return false;
      if (state.winFilter === "losses" && r.speedup >= 1.0) return false;
      if (ql) {
        const ex = getExplanation("pyperformance", r.name);
        const exBlob = ex ? `${ex.short_cause} ${ex.summary} ${ex.cause_category}`.toLowerCase() : "";
        if (
          !r.name.toLowerCase().includes(ql) &&
          !r.category.toLowerCase().includes(ql) &&
          !r.tags.some((t) => t.toLowerCase().includes(ql)) &&
          !exBlob.includes(ql)
        ) {
          return false;
        }
      }
      return true;
    });

    const mul = state.sortDir === "asc" ? 1 : -1;
    rows.sort((a, b) => {
      if (state.sortKey === "name") return a.name.localeCompare(b.name) * mul;
      if (state.sortKey === "category") return a.category.localeCompare(b.category) * mul;
      return ((a[state.sortKey] || 0) - (b[state.sortKey] || 0)) * mul;
    });

    const filteredGm = geomean(rows.map((r) => r.speedup));
    const chartTitle = rows.length
      ? `Unclamped Log-Scale Distribution (${rows.length} shown · geomean ${fmtX(filteredGm)})`
      : `Distribution (0 matches)`;
    document.getElementById("suite-chart").innerHTML = `
      <div class="chart-title">${chartTitle} <span class="chart-sub">True log positions from ${fmtX(Math.min(...pp.rows.map((x) => x.speedup)))} to ${fmtX(Math.max(...pp.rows.map((x) => x.speedup)))}</span></div>
      ${rows.length ? renderDistributionPlot(rows) : '<p class="muted" style="margin:0;">No matches for current filter.</p>'}
    `;

    const body = rows
      .map((r) => {
        const ex = getExplanation("pyperformance", r.name);
        const isOpen = state.expandedCause.has(r.name);
        const causeCell = ex
          ? `<button type="button" class="cause-btn" data-expand-cause="${esc(r.name)}" aria-expanded="${isOpen ? "true" : "false"}">
               <span class="badge ${ex.evidence_level === "measured" ? "badge-measured" : "badge-inferred"}">${esc(ex.evidence_level)}</span>
               <span>${esc(ex.short_cause)}</span>
             </button>`
          : `<span class="muted">Unresolved</span>`;
        let detailRow = "";
        if (isOpen && ex) {
          detailRow = `<tr class="cause-detail-row"><td colspan="6">
            <div style="font-size:0.84rem;line-height:1.55;">
              <strong>${esc(r.name)}</strong> (${esc(ex.evidence_level)}): ${esc(ex.detail || ex.summary)}
              <div style="margin-top:0.35rem;"><a href="${esc(r.url)}">Open full telemetry &amp; 4-mode breakdown →</a>${r.asm_url ? ` · <a href="${esc(r.asm_url)}">Open Trace-JIT IR &amp; Asm →</a>` : ""}</div>
            </div>
          </td></tr>`;
        }
        return `<tr>
          <td><a href="${esc(r.url)}"><code>${esc(r.name)}</code></a>${r.asm_url ? ` <a class="badge badge-accent" href="${esc(r.asm_url)}">Asm</a>` : ""}</td>
          <td><span class="badge">${esc(r.category)}</span></td>
          <td class="num">${fmtTime(r.main_bolt_s)}</td>
          <td class="num">${fmtTime(r.pyjit_bolt_on_s)}</td>
          <td class="num ${speedupClass(r.speedup)}">${fmtX(r.speedup)}</td>
          <td>${causeCell}</td>
        </tr>${detailRow}`;
      })
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Benchmark${sortIndicator("name")}</th>
            <th class="sortable ${state.sortKey === "category" ? "sort-active" : ""}" data-sort="category">Category${sortIndicator("category")}</th>
            <th class="num sortable ${state.sortKey === "main_bolt_s" ? "sort-active" : ""}" data-sort="main_bolt_s">main-bolt${sortIndicator("main_bolt_s")}</th>
            <th class="num sortable ${state.sortKey === "pyjit_bolt_on_s" ? "sort-active" : ""}" data-sort="pyjit_bolt_on_s">PyJIT (+Tr)${sortIndicator("pyjit_bolt_on_s")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Ratio${sortIndicator("speedup")}</th>
            <th>Cause (click to expand)</th>
          </tr>
        </thead>
        <tbody>
          ${body || '<tr><td colspan="6" class="muted" style="text-align:center;padding:1.1rem;">No matching benchmarks.</td></tr>'}
        </tbody>
      </table>
    `;

    bindTableEvents();

    const skippedHtml = (pp.skipped || []).length
      ? `<div class="box box-warn" style="font-size:0.86rem;">
           <strong>Excluded targets (2 of 97):</strong>
           ${pp.skipped.map((n) => `<code>${esc(n)}</code> — ${esc((pp.skipped_notes || {})[n] || "not present in Iter 30 run")}`).join("; ")}
         </div>`
      : "";
    document.getElementById("suite-notes").innerHTML = skippedHtml;
  }

  function bindTableEvents() {
    document.querySelectorAll("#suite-table-wrap th[data-sort]").forEach((th) => {
      th.addEventListener("click", () => {
        const col = th.dataset.sort;
        toggleSort(col, col === "name" || col === "category" ? "asc" : "desc");
      });
    });
    document.querySelectorAll("[data-sha-name]").forEach((btn) => {
      btn.addEventListener("click", () => {
        const sk = btn.dataset.shaSuite;
        const name = btn.dataset.shaName;
        const row = data.suites[sk].rows.find((r) => r.name === name);
        if (row) showShaModal(row);
      });
    });
    document.querySelectorAll("[data-expand-r8]").forEach((btn) => {
      btn.addEventListener("click", () => {
        const name = btn.dataset.expandR8;
        if (state.expandedReal8.has(name)) state.expandedReal8.delete(name);
        else state.expandedReal8.add(name);
        renderReal8();
        bindTableEvents();
      });
    });
    document.querySelectorAll("[data-expand-cause]").forEach((btn) => {
      btn.addEventListener("click", () => {
        const name = btn.dataset.expandCause;
        if (state.expandedCause.has(name)) state.expandedCause.delete(name);
        else state.expandedCause.add(name);
        renderPyperformanceResults();
      });
    });
    const baseSel = document.getElementById("apps16-base");
    if (baseSel) {
      baseSel.addEventListener("change", () => {
        state.apps16Baseline = baseSel.value;
        renderApps16();
        bindTableEvents();
      });
    }
    const buildSel = document.getElementById("apps16-build");
    if (buildSel) {
      buildSel.addEventListener("change", () => {
        state.apps16Build = buildSel.value;
        renderApps16();
        bindTableEvents();
      });
    }
  }

  function render() {
    renderTabs();
    if (state.suite === "showcase") {
      renderShowcase();
      bindTableEvents();
    } else if (state.suite === "real8") {
      renderReal8();
      bindTableEvents();
    } else if (state.suite === "apps16") {
      renderApps16();
      bindTableEvents();
    } else {
      renderPyperformanceChrome();
    }
  }

  document.querySelectorAll(".tab-btn[data-suite]").forEach((btn) => {
    btn.addEventListener("click", () => setSuite(btn.dataset.suite, true));
  });
  window.addEventListener("hashchange", () => {
    readLocationState();
    render();
  });
  document.getElementById("sha-close").addEventListener("click", () => {
    document.getElementById("sha-dialog").close();
  });

  try {
    readLocationState();
    const [iterData, explData] = await Promise.all([
      loadLatestData(),
      loadJson("/data/explanations.json").catch(() => ({ by_name: {}, by_suite: {} })),
    ]);
    data = iterData;
    expl = explData;

    syncChromeMeta(data.meta);

    document.getElementById("raw-downloads").innerHTML = (data.meta.raw_files || [])
      .map(
        (f) =>
          `<a class="pill mono" href="${esc(f.url)}" download>${esc(f.file)} (${fmtBytes(f.size_bytes)})</a>`,
      )
      .join("");

    render();
  } catch (err) {
    document.getElementById("suite-table-wrap").innerHTML =
      `<div class="box box-warn">Error loading benchmark dataset: ${esc(err.message)}</div>`;
  }
})();
