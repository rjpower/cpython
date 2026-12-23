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
    renderSuiteLanes,
  } = window.PyJIT;

  const VALID_SUITES = ["pyperformance", "apps16", "real8", "showcase"];
  const state = {
    suite: "pyperformance",
    q: "",
    category: "all",
    resultFilter: "all", // all | faster | slower | profiled | asm
    sortKey: "speedup",
    sortDir: "desc",
    apps16Baseline: "main_bolt",
    apps16Build: "bolt_on",
    expandedReal8: new Set(),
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
    if (VALID_SUITES.includes(qSuite)) state.suite = qSuite;
    else if (VALID_SUITES.includes(hash)) state.suite = hash;
    if (qs.get("q")) state.q = qs.get("q");
    if (qs.get("cat")) state.category = qs.get("cat");
    const res = (qs.get("result") || "").toLowerCase();
    if (["all", "faster", "slower", "profiled", "asm"].includes(res)) state.resultFilter = res;
    const sortParam = (qs.get("sort") || "").toLowerCase();
    if (sortParam === "speedup-asc") {
      state.sortKey = "speedup";
      state.sortDir = "asc";
    } else if (sortParam === "speedup-desc") {
      state.sortKey = "speedup";
      state.sortDir = "desc";
    }
  }

  function setSuite(suite, updateUrl = true) {
    if (!VALID_SUITES.includes(suite)) suite = "pyperformance";
    state.suite = suite;
    state.category = "all";
    state.resultFilter = "all";
    state.sortKey = "speedup";
    state.sortDir = "desc";
    if (updateUrl) {
      const qs = new URLSearchParams({ suite });
      history.replaceState(null, "", `/benchmarks?${qs}`);
    }
    render();
  }

  function sortIndicator(key) {
    if (state.sortKey !== key) return "";
    return state.sortDir === "asc" ? " ↑" : " ↓";
  }

  function toggleSort(key, defaultDir = "desc") {
    if (state.sortKey === key) state.sortDir = state.sortDir === "asc" ? "desc" : "asc";
    else {
      state.sortKey = key;
      state.sortDir = defaultDir;
    }
    if (state.suite === "pyperformance") renderPyperformanceRows();
    else render();
  }

  function renderAsmCell(r) {
    if (r.has_asm) {
      return `<a class="badge badge-accent" href="${esc(r.asm_url)}">ASM (${r.asm_units})</a>`;
    }
    if (r.asm_status === "no_compiled_units") {
      return `<a class="badge" href="${esc(r.asm_url)}">0 compiles</a>`;
    }
    return `<span class="muted">—</span>`;
  }

  function renderSourceCell(r) {
    if (!r.source_url) return `<span class="muted">—</span>`;
    return `<a class="badge" href="${esc(r.source_url)}" data-bench-source-link title="View benchmark Python source: ${esc(r.source_file || r.name)}">.py</a>`;
  }

  function renderDigestBadge(row, suiteKey) {
    const ok = row.digest_match === true;
    const label = ok ? "3/3 match" : row.digest ? "Mismatch" : "No digest";
    const cls = ok ? "badge badge-win badge-sha" : "badge badge-loss badge-sha";
    return `<button type="button" class="${cls}" data-sha-suite="${esc(suiteKey)}" data-sha-name="${esc(row.name)}">${label}</button>`;
  }

  function showShaModal(row, suiteObj) {
    const dlg = document.getElementById("sha-dialog");
    const digs = row.digests || {};
    const allMatch = row.digest_match === true;
    const baseShort = (suiteObj && (suiteObj.baseline_short || suiteObj.baseline_label)) || "Baseline";
    const baseDigest = digs.baseline || digs.cpython_315 || "—";
    document.getElementById("sha-title").textContent = `${row.name} — SHA-256 Digests`;
    document.getElementById("sha-body").textContent = allMatch
      ? `${baseShort}, PyJIT +Tr, and PyJIT -Tr produced identical output digests.`
      : "Digests missing or mismatched.";
    document.getElementById("sha-digests-table").innerHTML = `
      <table class="data-table" style="font-size:0.8rem;">
        <thead><tr><th>Configuration</th><th>SHA-256</th></tr></thead>
        <tbody>
          <tr><td>${esc(baseShort)}</td><td class="mono break-any">${esc(baseDigest)}</td></tr>
          <tr><td>PyJIT 3.16 BOLT (+Tr)</td><td class="mono break-any">${esc(digs.pyjit_trace_on || "—")}</td></tr>
          <tr><td>PyJIT 3.16 BOLT (-Tr)</td><td class="mono break-any">${esc(digs.pyjit_trace_off || "—")}</td></tr>
        </tbody>
      </table>
    `;
    dlg.showModal();
  }

  function renderTabs() {
    const tabLabels = data && data.suites
      ? {
          pyperformance: `pyperformance 1.14.0 (${data.suites.pyperformance.completed})`,
          apps16: `Apps-16 (${data.suites.apps16.count})`,
          real8: `Real-8 Containers (${data.suites.real8.count})`,
          showcase: `Pure JIT Showcase (${data.suites.showcase.count})`,
        }
      : {};
    document.querySelectorAll(".tab-btn[data-suite]").forEach((btn) => {
      const sk = btn.dataset.suite;
      if (tabLabels[sk]) btn.textContent = tabLabels[sk];
      const active = sk === state.suite;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", active ? "true" : "false");
    });
  }

  function renderShowcase() {
    const sc = data.suites.showcase;
    const banner = document.getElementById("suite-baseline-banner");
    banner.style.display = "block";
    banner.textContent = sc.baseline_note;

    const rssPos = sc.rows.filter((r) => r.rss_delta_mb > 0);
    document.getElementById("suite-summary-line").textContent =
      `Geomean ${fmtX(sc.geomean_trace_on)} (+Tr) · ${fmtX(sc.geomean_trace_off)} (-Tr) · ${sc.sha_verified}/${sc.count} digests match · ${rssPos.length}/${sc.count} higher RSS`;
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

    const baseCol = sc.baseline_col || sc.baseline_short || "Baseline";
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
          <td>${renderSourceCell(r)}</td>
          <td>${renderAsmCell(r)}</td>
        </tr>`,
      )
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Kernel${sortIndicator("name")}</th>
            <th class="num sortable ${state.sortKey === "cpython_s" ? "sort-active" : ""}" data-sort="cpython_s">${esc(baseCol)}${sortIndicator("cpython_s")}</th>
            <th class="num sortable ${state.sortKey === "pyjit_on_s" ? "sort-active" : ""}" data-sort="pyjit_on_s">PyJIT (+Tr)${sortIndicator("pyjit_on_s")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Ratio (+Tr)${sortIndicator("speedup")}</th>
            <th class="num sortable ${state.sortKey === "speedup_off" ? "sort-active" : ""}" data-sort="speedup_off">Ratio (-Tr)${sortIndicator("speedup_off")}</th>
            <th class="num sortable ${state.sortKey === "rss" ? "sort-active" : ""}" data-sort="rss">Peak RSS${sortIndicator("rss")}</th>
            <th>Digest</th>
            <th>Source</th>
            <th>Compiler</th>
          </tr>
        </thead>
        <tbody>
          ${rowsHtml}
          <tr class="summary-row">
            <td colspan="3">Geomean (${sc.count} kernels)</td>
            <td class="num speedup-pos">${fmtX(sc.geomean_trace_on)}</td>
            <td class="num speedup-pos">${fmtX(sc.geomean_trace_off)}</td>
            <td class="num">${rssPos.length}/${sc.count} higher RSS</td>
            <td colspan="3">${sc.sha_verified}/${sc.count} match</td>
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
    banner.textContent = r8.baseline_note;

    const deltas = r8.rows.map((r) => r.rss_delta_mb);
    document.getElementById("suite-summary-line").textContent =
      `Geomean ${fmtX(r8.geomean_trace_on)} (+Tr) · ${fmtX(r8.geomean_trace_off)} (-Tr) · ${fmtX(r8.pure_python_geomean_trace_on)} across ${r8.pure_python_stage_count} Python stages · RSS +${Math.min(...deltas).toFixed(0)} to +${Math.max(...deltas).toFixed(0)} MiB · ${r8.sha_verified}/${r8.count} digests match`;
    document.getElementById("suite-controls").innerHTML = "";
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

    const baseCol = r8.baseline_col || r8.baseline_short || "Baseline";
    const body = rows
      .map((r) => {
        const isOpen = state.expandedReal8.has(r.name);
        let stageRow = "";
        if (isOpen) {
          const stHtml = r.stages
            .map(
              (st) => `<tr>
                <td><code>${esc(st.stage)}</code> ${st.is_pure_python ? '<span class="badge badge-accent">Python</span>' : '<span class="badge">Native</span>'}</td>
                <td class="num">${fmtTime(st.cpython_s)}</td>
                <td class="num">${fmtTime(st.pyjit_on_s)}</td>
                <td class="num ${speedupClass(st.speedup_trace_on)}">${fmtX(st.speedup_trace_on)}</td>
                <td class="num ${speedupClass(st.speedup_trace_off)}">${fmtX(st.speedup_trace_off)}</td>
              </tr>`,
            )
            .join("");
          stageRow = `<tr class="stage-detail-row"><td colspan="10">
            <table class="data-table" style="font-size:0.81rem;">
              <thead><tr><th>Stage</th><th class="num">${esc(baseCol)}</th><th class="num">PyJIT (+Tr)</th><th class="num">Ratio (+Tr)</th><th class="num">Ratio (-Tr)</th></tr></thead>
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
          <td>${renderSourceCell(r)}</td>
          <td>${renderAsmCell(r)}</td>
          <td><button type="button" class="copy-btn" data-expand-r8="${esc(r.name)}" aria-expanded="${isOpen ? "true" : "false"}">${isOpen ? "Hide" : `Stages (${r.stages.length})`}</button></td>
        </tr>${stageRow}`;
      })
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Application${sortIndicator("name")}</th>
            <th class="num sortable ${state.sortKey === "cpython_s" ? "sort-active" : ""}" data-sort="cpython_s">${esc(baseCol)}${sortIndicator("cpython_s")}</th>
            <th class="num sortable ${state.sortKey === "pyjit_on_s" ? "sort-active" : ""}" data-sort="pyjit_on_s">PyJIT (+Tr)${sortIndicator("pyjit_on_s")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Ratio (+Tr)${sortIndicator("speedup")}</th>
            <th class="num sortable ${state.sortKey === "speedup_off" ? "sort-active" : ""}" data-sort="speedup_off">Ratio (-Tr)${sortIndicator("speedup_off")}</th>
            <th class="num sortable ${state.sortKey === "rss" ? "sort-active" : ""}" data-sort="rss">Peak RSS${sortIndicator("rss")}</th>
            <th>Digest</th>
            <th>Source</th>
            <th>Compiler</th>
            <th>Stages</th>
          </tr>
        </thead>
        <tbody>
          ${body}
          <tr class="summary-row">
            <td colspan="3">Geomean (${r8.count} apps)</td>
            <td class="num speedup-pos">${fmtX(r8.geomean_trace_on)}</td>
            <td class="num speedup-pos">${fmtX(r8.geomean_trace_off)}</td>
            <td class="num">${r8.count}/${r8.count} higher RSS</td>
            <td colspan="4">${r8.sha_verified}/${r8.count} match</td>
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
    banner.textContent = a16.baseline_note;

    const getBaseTime = (r) => (useBase ? r.base_gcc_s : r.main_bolt_s);
    const getCandTime = (r) => (build === "bolt_off" ? r.pyjit_bolt_off_s : build === "gcc_on" ? r.pyjit_gcc_on_s : r.pyjit_bolt_on_s);
    const getRatio = (r) => {
      const b = getBaseTime(r);
      const c = getCandTime(r);
      return b !== null && b !== undefined && c > 0 ? b / c : null;
    };

    const eligible = a16.rows.filter((r) => getRatio(r) !== null);
    const activeGm = geomean(eligible.map((r) => getRatio(r)));
    const winsActive = eligible.filter((r) => getRatio(r) >= 1.0).length;

    document.getElementById("suite-summary-line").textContent =
      `Geomean ${fmtX(activeGm)} (${winsActive}/${eligible.length} ≥ 1.00×) · BOLT +Tr ${fmtX(a16.geomean_vs_main_bolt)} · BOLT -Tr ${fmtX(a16.geomean_vs_main_bolt_off)}`;

    document.getElementById("suite-controls").innerHTML = `
      <label style="font-size:0.84rem;">Baseline:
        <select id="apps16-base" class="select-input">
          <option value="main_bolt" ${!useBase ? "selected" : ""}>${esc(a16.baseline_short || "CPython 3.16 main-bolt")} (16 apps)</option>
          <option value="baseline_default" ${useBase ? "selected" : ""}>CPython 3.16 GCC -O3 (14 apps, Iter 20)</option>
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
      return ((getRatio(a) || 0) - (getRatio(b) || 0)) * mul;
    });

    const body = rows
      .map((r) => {
        const ratio = getRatio(r);
        return `<tr>
          <td><a href="${esc(r.url)}"><code>${esc(r.name)}</code></a></td>
          <td class="num">${fmtTime(getBaseTime(r))}</td>
          <td class="num">${fmtTime(getCandTime(r))}</td>
          <td class="num ${speedupClass(ratio)}">${fmtX(ratio)}</td>
          <td class="num ${speedupClass(ratio)}">${fmtElapsedDelta(ratio)}</td>
          <td class="num ${speedupClass(r.speedup_vs_main_bolt_off)}">${fmtX(r.speedup_vs_main_bolt_off)}</td>
          <td>${renderSourceCell(r)}</td>
          <td>${renderAsmCell(r)}</td>
        </tr>`;
      })
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Benchmark${sortIndicator("name")}</th>
            <th class="num sortable ${state.sortKey === "base" ? "sort-active" : ""}" data-sort="base">${esc(useBase ? "GCC -O3" : (a16.baseline_col || "main-bolt"))}${sortIndicator("base")}</th>
            <th class="num sortable ${state.sortKey === "cand" ? "sort-active" : ""}" data-sort="cand">PyJIT${sortIndicator("cand")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Ratio${sortIndicator("speedup")}</th>
            <th class="num">Time Delta</th>
            <th class="num">BOLT -Tr vs main</th>
            <th>Source</th>
            <th>Compiler</th>
          </tr>
        </thead>
        <tbody>
          ${body}
          <tr class="summary-row">
            <td colspan="3">Geomean (${rows.length} apps)</td>
            <td class="num speedup-pos">${fmtX(activeGm)}</td>
            <td class="num">${fmtElapsedDelta(activeGm)}</td>
            <td class="num speedup-pos">${fmtX(a16.geomean_vs_main_bolt_off)}</td>
            <td colspan="2"></td>
          </tr>
        </tbody>
      </table>
    `;
    document.getElementById("suite-notes").innerHTML = useBase
      ? `<p class="muted" style="font-size:0.83rem;">2 of 16 apps (<code>sqlalchemy_declarative</code>, <code>networkx_k_core</code>) are absent from <code>iter20_16_base_gcc.json</code> (missing <code>_sqlite3</code>/<code>_bz2</code>).</p>`
      : "";
  }

  function renderPyperformanceChrome() {
    const pp = data.suites.pyperformance;
    const banner = document.getElementById("suite-baseline-banner");
    banner.style.display = "block";
    banner.innerHTML =
      `vs ${esc(pp.baseline_label)}. ${pp.completed} results (${pp.targets_completed}/${pp.targets_total} targets; ` +
      `<code>${fmtX(pp.geomean_excluding_coverage)}</code> excluding unported <code>coverage</code> C tracer).`;

    const worst = pp.worst_regressions[0];
    const best = pp.rows[0];
    document.getElementById("suite-summary-line").textContent =
      `Geomean ${fmtX(pp.geomean)} · ${pp.faster} faster, ${pp.slower} slower · ${pp.faster_2x} ≥ 2× · range ${fmtX(worst.speedup)} (${worst.name}) – ${fmtX(best.speedup)} (${best.name})`;

    const profiledCount = pp.rows.filter((r) => r.profiled).length;
    const asmCount = pp.rows.filter((r) => r.has_asm).length;

    document.getElementById("suite-controls").innerHTML = `
      <input id="pp-search" class="search-input" type="search" value="${esc(state.q)}" placeholder="Filter benchmarks…" aria-label="Filter pyperformance benchmarks" />
      <select id="pp-result-filter" class="select-input" aria-label="Filter by result">
        <option value="all" ${state.resultFilter === "all" ? "selected" : ""}>All (${pp.completed})</option>
        <option value="faster" ${state.resultFilter === "faster" ? "selected" : ""}>Faster ≥ 1.0× (${pp.faster})</option>
        <option value="slower" ${state.resultFilter === "slower" ? "selected" : ""}>Slower &lt; 1.0× (${pp.slower})</option>
        <option value="profiled" ${state.resultFilter === "profiled" ? "selected" : ""}>Profiled (${profiledCount})</option>
        <option value="asm" ${state.resultFilter === "asm" ? "selected" : ""}>Has ASM (${asmCount})</option>
      </select>
      <select id="pp-sort" class="select-input" aria-label="Sort pyperformance">
        <option value="speedup:desc" ${state.sortKey === "speedup" && state.sortDir === "desc" ? "selected" : ""}>Highest ratio first</option>
        <option value="speedup:asc" ${state.sortKey === "speedup" && state.sortDir === "asc" ? "selected" : ""}>Lowest ratio first</option>
        <option value="name:asc" ${state.sortKey === "name" && state.sortDir === "asc" ? "selected" : ""}>Name A–Z</option>
        <option value="main_bolt_s:desc" ${state.sortKey === "main_bolt_s" ? "selected" : ""}>Slowest baseline first</option>
      </select>
    `;

    const catPills = [
      `<button type="button" class="pill ${state.category === "all" ? "active" : ""}" data-cat="all">All (${pp.completed})</button>`,
      ...pp.categories.map(
        (c) =>
          `<button type="button" class="pill ${state.category === c.category ? "active" : ""}" data-cat="${esc(c.category)}">${esc(c.category)} (${c.count} · ${fmtX(c.geomean)})</button>`,
      ),
    ];
    document.getElementById("category-pills").innerHTML = catPills.join("");
    renderPyperformanceRows();
  }

  function renderPyperformanceRows() {
    const pp = data.suites.pyperformance;
    const ql = state.q.trim().toLowerCase();
    let rows = pp.rows.filter((r) => {
      if (state.category !== "all" && r.category !== state.category) return false;
      if (state.resultFilter === "faster" && r.speedup < 1.0) return false;
      if (state.resultFilter === "slower" && r.speedup >= 1.0) return false;
      if (state.resultFilter === "profiled" && !r.profiled) return false;
      if (state.resultFilter === "asm" && !r.has_asm) return false;
      if (ql) {
        const ex = getExplanation("pyperformance", r.name);
        const hay = `${r.name} ${r.category} ${(ex && ex.short_cause) || ""}`.toLowerCase();
        if (!hay.includes(ql)) return false;
      }
      return true;
    });

    const mul = state.sortDir === "asc" ? 1 : -1;
    rows.sort((a, b) => {
      if (state.sortKey === "name") return a.name.localeCompare(b.name) * mul;
      if (state.sortKey === "category") return a.category.localeCompare(b.category) * mul;
      if (state.sortKey === "main_bolt_s") return (a.main_bolt_s - b.main_bolt_s) * mul;
      if (state.sortKey === "pyjit_bolt_on_s") return (a.pyjit_bolt_on_s - b.pyjit_bolt_on_s) * mul;
      return (a.speedup - b.speedup) * mul;
    });

    const baseCol = pp.baseline_col || "main-bolt";
    const subsetGm = geomean(rows.map((r) => r.speedup));
    const body = rows
      .map((r) => {
        const ex = getExplanation("pyperformance", r.name);
        const diagCell =
          ex && ex.short_cause
            ? `<span class="badge badge-measured">profiled</span> <span style="font-size:0.81rem;">${esc(ex.short_cause)}</span>`
            : `<span class="muted">—</span>`;
        return `<tr>
          <td><a href="${esc(r.url)}"><code>${esc(r.name)}</code></a></td>
          <td><span class="badge">${esc(r.category)}</span></td>
          <td class="num">${fmtTime(r.main_bolt_s)}</td>
          <td class="num">${fmtTime(r.pyjit_bolt_on_s)}</td>
          <td class="num ${speedupClass(r.speedup)}">${fmtX(r.speedup)}</td>
          <td class="num ${speedupClass(r.speedup)}">${fmtElapsedDelta(r.speedup)}</td>
          <td>${diagCell}</td>
          <td>${renderSourceCell(r)}</td>
          <td>${renderAsmCell(r)}</td>
        </tr>`;
      })
      .join("");

    document.getElementById("suite-table-wrap").innerHTML = `
      <table class="data-table">
        <thead>
          <tr>
            <th class="sortable ${state.sortKey === "name" ? "sort-active" : ""}" data-sort="name">Benchmark${sortIndicator("name")}</th>
            <th class="sortable ${state.sortKey === "category" ? "sort-active" : ""}" data-sort="category">Category${sortIndicator("category")}</th>
            <th class="num sortable ${state.sortKey === "main_bolt_s" ? "sort-active" : ""}" data-sort="main_bolt_s">${esc(baseCol)}${sortIndicator("main_bolt_s")}</th>
            <th class="num sortable ${state.sortKey === "pyjit_bolt_on_s" ? "sort-active" : ""}" data-sort="pyjit_bolt_on_s">PyJIT (+Tr)${sortIndicator("pyjit_bolt_on_s")}</th>
            <th class="num sortable ${state.sortKey === "speedup" ? "sort-active" : ""}" data-sort="speedup">Ratio${sortIndicator("speedup")}</th>
            <th class="num">Time Delta</th>
            <th>Diagnosis</th>
            <th>Source</th>
            <th>Compiler</th>
          </tr>
        </thead>
        <tbody>
          ${body || '<tr><td colspan="9" class="muted" style="text-align:center;padding:1rem;">No benchmarks match.</td></tr>'}
          ${
            rows.length
              ? `<tr class="summary-row">
                  <td colspan="4">Geomean (${rows.length} shown)</td>
                  <td class="num ${speedupClass(subsetGm)}">${fmtX(subsetGm)}</td>
                  <td class="num">${fmtElapsedDelta(subsetGm)}</td>
                  <td colspan="3"></td>
                </tr>`
              : ""
          }
        </tbody>
      </table>
    `;

    document.getElementById("suite-notes").innerHTML =
      pp.skipped && pp.skipped.length
        ? `<p class="muted" style="font-size:0.82rem;"><strong>Skipped:</strong> ${pp.skipped.map((k) => `<code>${esc(k)}</code> (${esc((pp.skipped_notes || {})[k] || "")})`).join(" · ")}</p>`
        : "";
  }

  function renderMethodAndRaw() {
    const m = data.methodology || {};
    const mList = document.getElementById("benchmarks-method-list");
    if (mList) {
      const baselineItems = Array.isArray(m.baselines) && m.baselines.length
        ? m.baselines.map((b) => `<strong>${esc(b.label)}:</strong> ${esc(b.detail)}`)
        : [
            m.baseline_main_bolt ? `<strong>CPython 3.16 baseline:</strong> ${esc(m.baseline_main_bolt)}` : "",
            m.baseline_315_bolt ? `<strong>Container suite baseline:</strong> ${esc(m.baseline_315_bolt)}` : "",
          ].filter(Boolean);
      mList.innerHTML = [
        `<strong>Host:</strong> ${esc(m.cpu)} · <code>${esc(m.hashseed)}</code>`,
        ...baselineItems,
        `<strong>PyJIT build:</strong> ${esc(m.pyjit_build)}`,
        `<strong>Digests:</strong> ${esc(m.verification)}`,
      ]
        .map((x) => `<li>${x}</li>`)
        .join("");
    }
    const rawBox = document.getElementById("raw-downloads");
    if (rawBox) {
      rawBox.innerHTML = (data.meta.raw_files || [])
        .map(
          (f) =>
            `<a class="pill" href="${esc(f.url)}" download>${esc(f.file)} <span class="muted">(${fmtBytes(f.size_bytes)})</span></a>`,
        )
        .join("");
    }
  }

  function render() {
    renderTabs();
    renderSuiteLanes(document.getElementById("benchmarks-suite-lanes"), data.suites, {
      showControls: true,
      highlightSuite: state.suite,
    });
    if (state.suite === "showcase") renderShowcase();
    else if (state.suite === "real8") renderReal8();
    else if (state.suite === "apps16") renderApps16();
    else renderPyperformanceChrome();
  }

  document.addEventListener("click", (e) => {
    const tab = e.target.closest(".tab-btn[data-suite]");
    if (tab) {
      setSuite(tab.dataset.suite, true);
      return;
    }
    const th = e.target.closest("th[data-sort]");
    if (th) {
      toggleSort(th.dataset.sort, th.dataset.sort === "name" ? "asc" : "desc");
      return;
    }
    const catBtn = e.target.closest("#category-pills [data-cat]");
    if (catBtn) {
      state.category = catBtn.dataset.cat;
      document.querySelectorAll("#category-pills [data-cat]").forEach((b) => b.classList.toggle("active", b === catBtn));
      renderPyperformanceRows();
      return;
    }
    const expR8 = e.target.closest("[data-expand-r8]");
    if (expR8) {
      const n = expR8.dataset.expandR8;
      if (state.expandedReal8.has(n)) state.expandedReal8.delete(n);
      else state.expandedReal8.add(n);
      renderReal8();
      return;
    }
    const shaBtn = e.target.closest("[data-sha-name]");
    if (shaBtn && data) {
      const sk = shaBtn.dataset.shaSuite;
      const suiteObj = data.suites[sk];
      const row = (suiteObj?.rows || []).find((r) => r.name === shaBtn.dataset.shaName);
      if (row) showShaModal(row, suiteObj);
    }
  });

  document.addEventListener("input", (e) => {
    if (e.target && e.target.id === "pp-search") {
      state.q = e.target.value;
      renderPyperformanceRows();
    }
  });

  document.addEventListener("change", (e) => {
    if (!e.target) return;
    if (e.target.id === "pp-result-filter") {
      state.resultFilter = e.target.value;
      renderPyperformanceRows();
    } else if (e.target.id === "pp-sort") {
      const [k, d] = e.target.value.split(":");
      state.sortKey = k;
      state.sortDir = d;
      renderPyperformanceRows();
    } else if (e.target.id === "apps16-base") {
      state.apps16Baseline = e.target.value;
      renderApps16();
    } else if (e.target.id === "apps16-build") {
      state.apps16Build = e.target.value;
      renderApps16();
    }
  });

  document.getElementById("sha-close").addEventListener("click", () => {
    document.getElementById("sha-dialog").close();
  });

  try {
    [data, expl] = await Promise.all([
      loadLatestData(),
      loadJson("/data/explanations.json").catch(() => ({ by_name: {}, by_suite: {} })),
    ]);
    syncChromeMeta(data.meta);
    readLocationState();
    renderMethodAndRaw();
    render();
  } catch (err) {
    document.getElementById("suite-table-wrap").innerHTML =
      `<div class="box box-warn">Error loading benchmark data: ${esc(err.message)}</div>`;
  }
})();
