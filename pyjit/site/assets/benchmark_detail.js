(async function () {
  const {
    loadJson,
    loadLatestData,
    benchmarkKey,
    benchmarkUrl,
    syncChromeMeta,
    esc,
    fmtX,
    fmtTime,
    fmtTimeWithSd,
    fmtElapsedDelta,
    speedupClass,
    renderCodeBlock,
    bindCopyButtons,
  } = window.PyJIT;

  function detectBenchName() {
    const attr = document.body.getAttribute("data-benchmark");
    if (attr) return attr;
    const segs = window.location.pathname.replace(/\/+$/, "").split("/").filter(Boolean);
    if (segs.length >= 2 && segs[0] === "benchmarks" && segs[1] !== "detail") {
      return decodeURIComponent(segs[1]);
    }
    return new URLSearchParams(window.location.search).get("name") || "";
  }

  function renderRunOrderSummary(ro) {
    if (!ro || !ro.position_means_ms || ro.position_means_ms.length < 3) return "";
    const vals = ro.position_means_ms;
    const maxV = Math.max(...vals);
    const minV = Math.min(...vals);
    if (maxV <= 0) return "";
    const peakIdx = vals.indexOf(maxV);
    const spreadPct = minV > 0 ? ((maxV - minV) / minV) * 100 : 0;
    const tailStr = ro.tail_speedup ? ` · tail ratio (skipping first 2): <strong>${fmtX(ro.tail_speedup)}</strong>` : "";
    return `
      <p class="mono muted" style="font-size:0.78rem;margin:0.4rem 0 0;">
        Within-run sample means (${ro.n_runs} runs, loops=${ro.loops ?? "?"}):
        ${minV.toFixed(2)}–${maxV.toFixed(2)} ms (peak #${peakIdx + 1}, +${spreadPct.toFixed(1)}% spread)${tailStr}
      </p>
    `;
  }

  function renderSourceMetaLinks(r) {
    if (!r.source_url) return "";
    const up = r.upstream_source_url
      ? ` (<a href="${esc(r.upstream_source_url)}" target="_blank" rel="noopener">upstream ↗</a>)`
      : "";
    return `Source: <a href="${esc(r.source_url)}" data-bench-source-link><code>${esc(r.source_file || r.source_url)}</code></a>${up}`;
  }

  function renderFourModeTable(modesMs) {
    if (!modesMs) return "";
    const mb = modesMs.main_bolt;
    const fmt = (ms) => (ms === null || ms === undefined ? "—" : ms < 1 ? `${(ms * 1000).toFixed(1)} µs` : `${ms.toFixed(2)} ms`);
    const fmtRel = (ms) => (mb && ms > 0 ? fmtX(mb / ms) : "—");
    const rows = [
      ["CPython 3.16 main-bolt", modesMs.main_bolt, "1.00×"],
      ["PyJIT JIT=off (register interpreter)", modesMs.jit_off, fmtRel(modesMs.jit_off)],
      ["PyJIT Method-JIT only (-Tr)", modesMs.trace_off, fmtRel(modesMs.trace_off)],
      ["PyJIT Method + Trace (+Tr)", modesMs.trace_on, fmtRel(modesMs.trace_on)],
      ["PyJIT +Tr steady min (0-compile iter)", modesMs.steady_min, fmtRel(modesMs.steady_min)],
    ]
      .filter(([, v]) => v !== undefined && v !== null)
      .map(
        ([label, val, rel]) =>
          `<tr><td>${esc(label)}</td><td class="num">${fmt(val)}</td><td class="num">${esc(rel)}</td></tr>`,
      )
      .join("");

    return `
      <div class="table-wrap" style="margin-top:0.55rem;">
        <table class="data-table" style="font-size:0.81rem;">
          <thead><tr><th>Mode (separate CPU 15 ablation probe; absolute times differ from pyperf)</th><th class="num">Mean / Min</th><th class="num">vs main-bolt</th></tr></thead>
          <tbody>${rows}</tbody>
        </table>
      </div>
    `;
  }

  function renderPmuTable(pmu) {
    if (!pmu) return "";
    const metrics = [
      ["Instructions (B)", pmu.instructions_b, 2],
      ["Cycles (B)", pmu.cycles_b, 2],
      ["IPC (insns / cycle)", pmu.ipc, 3],
      ["L1i load misses (M)", pmu.l1i_misses_m, 1],
      ["iTLB load misses (M)", pmu.itlb_misses_m, 2],
      ["Branch misses (M)", pmu.branch_misses_m, 1],
      ["Kernel sys time (s)", pmu.sys_time_s, 3],
    ];
    const rows = metrics
      .filter(([, obj]) => obj)
      .map(([lbl, obj, d]) => {
        const mb = obj.main_bolt;
        const on = obj.trace_on;
        const deltaPct = mb ? (((on - mb) / mb) * 100) : 0;
        const deltaStr = `${deltaPct >= 0 ? "+" : ""}${deltaPct.toFixed(1)}%`;
        return `<tr>
          <td>${esc(lbl)}</td>
          <td class="num">${Number(mb).toFixed(d)}</td>
          <td class="num">${Number(obj.jit_off).toFixed(d)}</td>
          <td class="num">${Number(on).toFixed(d)}</td>
          <td class="num">${esc(deltaStr)}</td>
        </tr>`;
      })
      .join("");

    return `
      <div class="table-wrap" style="margin-top:0.55rem;">
        <table class="data-table" style="font-size:0.8rem;">
          <thead><tr><th>Hardware PMU Counter (perf stat)</th><th class="num">main-bolt</th><th class="num">JIT=off</th><th class="num">JIT=on +Tr</th><th class="num">+Tr vs main</th></tr></thead>
          <tbody>${rows}</tbody>
        </table>
      </div>
      ${pmu.note ? `<p class="muted" style="font-size:0.78rem;margin:0.35rem 0 0;">${esc(pmu.note)}</p>` : ""}
    `;
  }

  function renderSuiteCard(m, meta, suiteObj) {
    const k = m.suiteKey;
    const r = m.row;
    const srcLinks = renderSourceMetaLinks(r);
    const baseShort = suiteObj.baseline_short || suiteObj.baseline_label || "Baseline";

    if (k === "pyperformance") {
      return `
        <div class="box">
          <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;">
            <h3 style="margin:0;">pyperformance 1.14.0</h3>
            <span class="mono ${speedupClass(r.speedup)}" style="font-size:1.05rem;font-weight:600;">${fmtX(r.speedup)}</span>
          </div>
          <div class="muted" style="font-size:0.8rem;margin:0.15rem 0 0.5rem;">
            vs ${esc(suiteObj.baseline_label || baseShort)} · ${fmtElapsedDelta(r.speedup)}
          </div>
          <div class="table-wrap">
            <table class="data-table" style="font-size:0.82rem;">
              <thead><tr><th>Build</th><th class="num">Mean ± SD</th><th class="num">Samples</th></tr></thead>
              <tbody>
                <tr><td>${esc(baseShort)}</td><td class="num">${fmtTimeWithSd(r.main_bolt_s, r.main_bolt_stdev_s)}</td><td class="num">${r.main_samples ?? "—"}</td></tr>
                <tr><td>PyJIT 3.16 BOLT (+Tr, ${esc(meta.iter_tag)})</td><td class="num">${fmtTimeWithSd(r.pyjit_bolt_on_s, r.pyjit_bolt_on_stdev_s)}</td><td class="num">${r.pyjit_samples ?? "—"}</td></tr>
              </tbody>
            </table>
          </div>
          <div style="margin-top:0.45rem;font-size:0.79rem;display:flex;flex-wrap:wrap;gap:0.35rem 0.7rem;align-items:center;">
            <span>Category: <span class="badge">${esc(r.category)}</span></span>
            ${srcLinks ? `<span>${srcLinks}</span>` : ""}
            <span>Raw: <a href="/data/raw/${esc(suiteObj.baseline_file)}">${esc(suiteObj.baseline_file)}</a> · <a href="/data/raw/${esc(suiteObj.candidate_file)}">${esc(suiteObj.candidate_file)}</a></span>
          </div>
        </div>
      `;
    }

    if (k === "apps16") {
      const baseFile = (suiteObj.baseline_files && suiteObj.baseline_files.main_bolt) || "iter20_16_main_bolt.json";
      return `
        <div class="box">
          <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;">
            <h3 style="margin:0;">Apps-16</h3>
            <span class="mono ${speedupClass(r.speedup_vs_main_bolt)}" style="font-size:1.05rem;font-weight:600;">${fmtX(r.speedup_vs_main_bolt)}</span>
          </div>
          <div class="muted" style="font-size:0.8rem;margin:0.15rem 0 0.5rem;">
            vs ${esc(suiteObj.baseline_label || baseShort)} · ${fmtElapsedDelta(r.speedup_vs_main_bolt)}
          </div>
          <div class="table-wrap">
            <table class="data-table" style="font-size:0.82rem;">
              <thead><tr><th>Build</th><th class="num">Median</th><th class="num">vs ${esc(suiteObj.baseline_col || "main-bolt")}</th></tr></thead>
              <tbody>
                <tr><td>${esc(baseShort)}</td><td class="num">${fmtTime(r.main_bolt_s)}</td><td class="num">1.00×</td></tr>
                <tr><td>PyJIT BOLT (+Tr, ${esc(meta.iter_tag)})</td><td class="num">${fmtTime(r.pyjit_bolt_on_s)}</td><td class="num ${speedupClass(r.speedup_vs_main_bolt)}">${fmtX(r.speedup_vs_main_bolt)}</td></tr>
                <tr><td>PyJIT BOLT (-Tr, ${esc(meta.iter_tag)})</td><td class="num">${fmtTime(r.pyjit_bolt_off_s)}</td><td class="num ${speedupClass(r.speedup_vs_main_bolt_off)}">${fmtX(r.speedup_vs_main_bolt_off)}</td></tr>
                ${r.base_gcc_s !== null ? `<tr><td>CPython 3.16 GCC -O3 (iter20)</td><td class="num">${fmtTime(r.base_gcc_s)}</td><td class="num">+Tr ${fmtX(r.speedup_vs_baseline)} / -Tr ${fmtX(r.speedup_bolt_off_vs_baseline)}</td></tr>` : ""}
              </tbody>
            </table>
          </div>
          <div style="margin-top:0.45rem;font-size:0.79rem;display:flex;flex-wrap:wrap;gap:0.35rem 0.7rem;align-items:center;">
            ${srcLinks ? `<span>${srcLinks}</span>` : ""}
            <span>Raw: <a href="/data/raw/${esc(baseFile)}">${esc(baseFile)}</a> · <a href="/data/raw/${esc(suiteObj.candidate_files.bolt_on)}">${esc(suiteObj.candidate_files.bolt_on)}</a></span>
          </div>
        </div>
      `;
    }

    const label = k === "showcase" ? "Pure JIT Showcase" : "Real-8 Containers";
    const digs = r.digests || {};
    return `
      <div class="box">
        <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;">
          <h3 style="margin:0;">${label}</h3>
          <span class="mono ${speedupClass(r.speedup_trace_on)}" style="font-size:1.05rem;font-weight:600;">${fmtX(r.speedup_trace_on)}</span>
        </div>
        <div class="muted" style="font-size:0.8rem;margin:0.15rem 0 0.5rem;">
          vs ${esc(suiteObj.baseline_label || baseShort)} · ${fmtElapsedDelta(r.speedup_trace_on)}
        </div>
        <div class="table-wrap">
          <table class="data-table" style="font-size:0.82rem;">
            <thead><tr><th>Configuration</th><th class="num">Median</th><th class="num">Ratio</th><th class="num">Peak RSS</th></tr></thead>
            <tbody>
              <tr><td>${esc(baseShort)}</td><td class="num">${fmtTime(r.cpython_s)}</td><td class="num">1.00×</td><td class="num">${r.cpython_rss_mb.toFixed(1)} MiB</td></tr>
              <tr><td>PyJIT 3.16 BOLT (+Tr, ${esc(meta.iter_tag)})</td><td class="num">${fmtTime(r.pyjit_on_s)}</td><td class="num ${speedupClass(r.speedup_trace_on)}">${fmtX(r.speedup_trace_on)}</td><td class="num">${r.pyjit_rss_mb.toFixed(1)} MiB (${r.rss_delta_mb >= 0 ? "+" : ""}${r.rss_delta_mb.toFixed(1)})</td></tr>
              <tr><td>PyJIT 3.16 BOLT (-Tr, ${esc(meta.iter_tag)})</td><td class="num">${fmtTime(r.pyjit_off_s)}</td><td class="num ${speedupClass(r.speedup_trace_off)}">${fmtX(r.speedup_trace_off)}</td><td class="num">${r.pyjit_off_rss_mb !== null && r.pyjit_off_rss_mb !== undefined ? r.pyjit_off_rss_mb.toFixed(1) + " MiB" : "—"}</td></tr>
            </tbody>
          </table>
        </div>
        <div style="margin-top:0.45rem;font-size:0.79rem;display:flex;flex-wrap:wrap;gap:0.35rem 0.7rem;align-items:center;">
          ${srcLinks ? `<span>${srcLinks}</span>` : ""}
          ${suiteObj.candidate_file ? `<span>Raw: <a href="/data/raw/${esc(suiteObj.candidate_file)}">${esc(suiteObj.candidate_file)}</a></span>` : ""}
        </div>
        <div style="margin-top:0.35rem;font-size:0.76rem;" class="mono break-any">
          <strong>SHA-256 digests (${r.digest_match === true ? "3/3 match" : "mismatch"}):</strong>
          <code>${esc(digs.pyjit_trace_on || "—")}</code>
        </div>
      </div>
    `;
  }

  function reproCommand(suiteKey, name, profile) {
    const capturedCmd = profile && profile.capture && profile.capture.harness_command;
    if (capturedCmd) return capturedCmd;
    if (suiteKey === "showcase") {
      return `python3 pyjit/ports/benchmarks/jit_showcase/run_showcase.py --only ${name}`;
    }
    if (suiteKey === "real8") {
      return `python3 pyjit/ports/benchmarks/run_benchmarks.py --skip-build --only ${name}`;
    }
    if (suiteKey === "apps16") {
      return `python3 ho/run.py --build /path/to/tj95-bolt --mode on --only ${name}`;
    }
    return `PYTHON_JIT=on PYTHON_TRACE=on pyperformance run -p /path/to/python-jit -b ${name}`;
  }

  const name = detectBenchName();
  const root = document.getElementById("detail-root");
  document.getElementById("crumb-name").textContent = name || "Unknown";

  try {
    const [iterData, sources, explData] = await Promise.all([
      loadLatestData(),
      loadJson("/data/sources.json").catch(() => ({})),
      loadJson("/data/explanations.json").catch(() => ({ by_name: {}, by_suite: {} })),
    ]);

    syncChromeMeta(iterData.meta);

    const s = iterData.suites;
    const allSuites = [
      { key: "pyperformance", title: "pyperformance 1.14.0", obj: s.pyperformance },
      { key: "apps16", title: "Apps-16", obj: s.apps16 },
      { key: "real8", title: "Real-8 Containers", obj: s.real8 },
      { key: "showcase", title: "Pure JIT Showcase", obj: s.showcase },
    ];

    const matches = [];
    for (const sk of allSuites) {
      const row = (sk.obj.rows || []).find((r) => r.name === name);
      if (row) matches.push({ suiteKey: sk.key, suiteTitle: sk.title, suiteObj: sk.obj, row });
    }

    if (!matches.length) {
      root.innerHTML = `<div class="box box-warn"><h2>Benchmark not found: <code>${esc(name)}</code></h2><p><a href="/benchmarks">Return to benchmarks →</a></p></div>`;
      return;
    }

    const qs = new URLSearchParams(window.location.search);
    const requestedSuite = (qs.get("suite") || "").toLowerCase();
    if (requestedSuite && !allSuites.some((x) => x.key === requestedSuite)) {
      root.innerHTML = `<div class="box box-warn"><h2>Unknown suite: <code>${esc(requestedSuite)}</code></h2><p>Available suites for <code>${esc(name)}</code>: ${matches.map((m) => `<a href="${esc(benchmarkUrl(m.suiteKey, name))}">${esc(m.suiteTitle)}</a>`).join(" · ")}</p></div>`;
      return;
    }
    if (requestedSuite) {
      matches.sort((a, b) => (a.suiteKey === requestedSuite ? -1 : b.suiteKey === requestedSuite ? 1 : 0));
    }

    const primary = matches[0];
    const found = primary.row;
    const suiteKey = primary.suiteKey;
    const suiteTitle = primary.suiteTitle;
    const compKey = benchmarkKey(suiteKey, name);

    document.getElementById("crumb-suite").innerHTML = `<a href="/benchmarks?suite=${esc(suiteKey)}">${esc(suiteTitle)}</a>`;

    const ex =
      (explData.by_suite && explData.by_suite[suiteKey] && explData.by_suite[suiteKey][name]) ||
      (explData.by_name && explData.by_name[name]) ||
      null;

    const otherSuites = matches.slice(1);
    const alsoInHtml = otherSuites.length
      ? ` · also in: ${otherSuites.map((m) => `<a href="${esc(benchmarkUrl(m.suiteKey, name))}">${esc(m.suiteTitle)} (${fmtX(m.row.ratio)})</a>`).join(", ")}`
      : "";

    let html = `
      <div style="display:flex;justify-content:space-between;align-items:flex-start;gap:0.85rem;flex-wrap:wrap;margin-bottom:0.85rem;">
        <div style="min-width:0;">
          <h1 style="margin-bottom:0.2rem;" class="break-any">${esc(found.label || found.name)}</h1>
          <div class="muted mono break-any" style="font-size:0.82rem;">
            <code>${esc(found.name)}</code> · ${esc(suiteTitle)}${alsoInHtml}
          </div>
          ${found.description ? `<p style="max-width:78ch;margin:0.35rem 0 0;font-size:0.9rem;">${esc(found.description)}</p>` : ""}
        </div>
        <div style="display:flex;gap:0.4rem;flex-wrap:wrap;">
          <a class="tab-btn active" href="#asm">Compiler output ↓</a>
          ${found.source_url ? `<a class="tab-btn" href="${esc(found.source_url)}" data-bench-source-link>Source (.py)</a>` : ""}
          <a class="tab-btn" href="/benchmarks?suite=${esc(suiteKey)}">All ${esc(suiteTitle)}</a>
        </div>
      </div>
    `;

    // 1. Primary Timing Card
    html += renderSuiteCard(primary, iterData.meta, primary.suiteObj);

    // 2. Diagnosis & Empirical Probes (honest evidence labeling; clean prose, zero noisy bars)
    const isSlower = Number(found.ratio) < 1.0;
    const diagHeading = isSlower ? "Why slower" : "Why faster";
    if (ex && ex.evidence_level === "profiled_iter36") {
      html += `
        <section class="box" id="diagnosis">
          <div style="display:flex;justify-content:space-between;align-items:center;gap:0.5rem;flex-wrap:wrap;margin-bottom:0.3rem;">
            <h2 style="margin:0;font-size:1.1rem;">${diagHeading}: ${esc(ex.short_cause)}</h2>
            <span class="badge badge-measured">profiled (${esc(ex.evidence_iter || iterData.meta.iter_tag)})</span>
          </div>
          <p style="margin:0.2rem 0 0.35rem;font-size:0.88rem;">${esc(ex.summary)}</p>
          ${renderRunOrderSummary(ex.run_order)}
          ${renderFourModeTable(ex.modes_ms)}
          ${renderPmuTable(ex.pmu)}
        </section>
      `;
    } else {
      html += `
        <section class="box" id="diagnosis">
          <div style="display:flex;justify-content:space-between;align-items:center;gap:0.5rem;flex-wrap:wrap;">
            <h2 style="margin:0;font-size:1.05rem;">Diagnosis</h2>
            <span class="badge">not 4-mode profiled</span>
          </div>
          <p class="muted" style="margin:0.25rem 0 0;font-size:0.85rem;">No 4-mode ablation probe recorded for this benchmark; live JIT compilation telemetry and disassembly appear below.</p>
          ${ex && ex.run_order ? renderRunOrderSummary(ex.run_order) : ""}
        </section>
      `;
    }

    // 3. Real-8 stage breakdown (when applicable)
    if (suiteKey === "real8" && found.stages && found.stages.length) {
      const stageBaseCol = primary.suiteObj.baseline_col || primary.suiteObj.baseline_short || "Baseline";
      const stageRows = found.stages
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
      html += `
        <section style="margin:1rem 0;">
          <h2 style="font-size:1.15rem;">Stage Breakdown (${found.stages.length} stages)</h2>
          <div class="table-wrap">
            <table class="data-table" style="font-size:0.82rem;">
              <thead><tr><th>Stage</th><th class="num">${esc(stageBaseCol)}</th><th class="num">PyJIT (+Tr)</th><th class="num">Ratio (+Tr)</th><th class="num">Ratio (-Tr)</th></tr></thead>
              <tbody>${stageRows}</tbody>
            </table>
          </div>
        </section>
      `;
    }

    // 4. Shared Lazy-Loaded Compiler Output & x86-64 Explorer (#asm)
    html += `
      <section id="asm" style="margin:1.25rem 0;">
        <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;margin-bottom:0.45rem;">
          <h2 style="margin:0;font-size:1.2rem;">Disassembly &amp; SSA IR</h2>
          <a href="/benchmarks?suite=${esc(suiteKey)}" style="font-size:0.82rem;">All ${esc(suiteTitle)} benchmarks →</a>
        </div>
        <div id="asm-viewer-root" class="muted">Loading <code>/data/asm/${esc(compKey)}.json</code>…</div>
      </section>
    `;

    // 5. Reproduce & Collapsible Source
    html += `
      <section id="repro" style="margin:1.2rem 0;">
        <h2 style="font-size:1.1rem;">Reproduce</h2>
        <div class="cmd-block">
          <div class="cmd-head">
            <span>${esc(suiteTitle)}</span>
            <button class="copy-btn" type="button" id="repro-copy-btn" data-copy="${esc(reproCommand(suiteKey, name, null))}">Copy</button>
          </div>
          <pre><code id="repro-cmd-code">${esc(reproCommand(suiteKey, name, null))}</code></pre>
        </div>
      </section>
    `;

    const src = sources[name];
    const srcHeaderLinks = [
      found.source_url ? `<a href="${esc(found.source_url)}">Open raw .py</a>` : "",
      found.upstream_source_url ? `<a href="${esc(found.upstream_source_url)}" target="_blank" rel="noopener">Upstream GitHub ↗</a>` : "",
    ]
      .filter(Boolean)
      .join(" · ");

    if (src && src.segments && src.segments.length) {
      const segsHtml = src.segments
        .map(
          (seg, idx) => `
            <details class="disclosure" ${idx === 0 ? "open" : ""}>
              <summary><code>${esc(seg.symbol)}</code> <span class="muted mono" style="font-size:0.74rem;font-weight:400;">${esc(src.file)}:${seg.start_line}–${seg.end_line}</span></summary>
              <div style="margin-top:0.5rem;">${renderCodeBlock(seg.code, seg.start_line)}</div>
            </details>
          `,
        )
        .join("");
      html += `
        <section id="source" style="margin:1rem 0;">
          <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;margin-bottom:0.35rem;">
            <h2 style="margin:0;font-size:1.1rem;">Benchmark Source</h2>
            ${srcHeaderLinks ? `<span style="font-size:0.82rem;">${srcHeaderLinks}</span>` : ""}
          </div>
          ${segsHtml}
        </section>
      `;
    } else if (found.source_url) {
      html += `
        <section id="source" style="margin:1rem 0;">
          <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;margin-bottom:0.35rem;">
            <h2 style="margin:0;font-size:1.1rem;">Benchmark Source</h2>
            ${srcHeaderLinks ? `<span style="font-size:0.82rem;">${srcHeaderLinks}</span>` : ""}
          </div>
          <details class="disclosure" id="bench-source-disclosure">
            <summary><code>${esc(found.source_file || found.source_url)}</code> <span class="muted mono" style="font-size:0.74rem;font-weight:400;">click to expand Python source</span></summary>
            <div id="bench-source-code" style="margin-top:0.5rem;"><p class="muted" style="margin:0;font-size:0.82rem;">Loading source…</p></div>
          </details>
        </section>
      `;
    }

    root.innerHTML = html;
    bindCopyButtons(root);

    const lazySrcDetails = document.getElementById("bench-source-disclosure");
    if (lazySrcDetails && found.source_url) {
      let srcLoaded = false;
      lazySrcDetails.addEventListener("toggle", async () => {
        if (!lazySrcDetails.open || srcLoaded) return;
        srcLoaded = true;
        const codeHost = document.getElementById("bench-source-code");
        if (!codeHost) return;
        try {
          const resp = await fetch(found.source_url);
          if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
          const text = await resp.text();
          codeHost.innerHTML = renderCodeBlock(text.replace(/\s+$/, ""), 1);
        } catch (err) {
          codeHost.innerHTML = `<p class="muted" style="margin:0;font-size:0.82rem;">Failed to load source: ${esc(err.message)}. <a href="${esc(found.source_url)}">Open raw file →</a></p>`;
        }
      });
    }

    // Lazy-load ONLY this benchmark's per-benchmark ASM JSON (never blocks timing!)
    const asmRoot = document.getElementById("asm-viewer-root");
    try {
      const profile = await loadJson(`/data/asm/${encodeURIComponent(compKey)}.json`);
      const hashParts = (window.location.hash || "").replace(/^#/, "").split("/");
      const initialUnit = hashParts.length >= 2 && hashParts[0] === "asm" ? decodeURIComponent(hashParts[1]) : null;
      window.PyJITAsm.mountAsmExplorer(asmRoot, profile, { initialUnit });
      // Update repro command with exact captured command if recorded
      const exactCmd = reproCommand(suiteKey, name, profile);
      const cmdCode = document.getElementById("repro-cmd-code");
      const cmdBtn = document.getElementById("repro-copy-btn");
      if (cmdCode) cmdCode.textContent = exactCmd;
      if (cmdBtn) cmdBtn.setAttribute("data-copy", exactCmd);
    } catch (asmErr) {
      asmRoot.innerHTML = `<div class="box box-warn">Failed to load compiler capture (<code>/data/asm/${esc(compKey)}.json</code>): ${esc(asmErr.message)}</div>`;
    }
  } catch (err) {
    root.innerHTML = `<div class="box box-warn">Error loading benchmark detail: ${esc(err.message)}</div>`;
  }
})();
