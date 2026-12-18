(async function () {
  const { loadJson, loadLatestData, syncChromeMeta, fmtX, esc, renderBarChart, renderDistributionPlot } = window.PyJIT;
  try {
    const [data, expl] = await Promise.all([
      loadLatestData(),
      loadJson("/data/explanations.json").catch(() => ({ by_name: {} })),
    ]);
    const s = data.suites;
    const pp = s.pyperformance;
    const exMap = expl.by_name || {};

    syncChromeMeta(data.meta);

    // 1. KPI strip (pyperformance first, selected kernels last)
    document.getElementById("kpi-pyperf").textContent = fmtX(pp.geomean);
    document.getElementById("kpi-pyperf-sub").textContent =
      `vs same-commit CPython 3.16 main-bolt · ${pp.significant_faster} faster, ${pp.ties} tie, ${pp.significant_slower} slower`;

    document.getElementById("kpi-apps16").textContent = fmtX(s.apps16.geomean_vs_main_bolt);
    document.getElementById("kpi-apps16-sub").textContent =
      `vs main-bolt (Iter 20 frozen baseline) · ${s.apps16.wins_vs_main_bolt}/${s.apps16.count} ≥ 1.00×`;

    document.getElementById("kpi-real8").textContent = fmtX(s.real8.geomean_trace_on);
    document.getElementById("kpi-real8-sub").textContent =
      `${fmtX(s.real8.pure_python_geomean_trace_on)} across ${s.real8.pure_python_stage_count} pure-Python stages · vs CPython 3.15.1 BOLT`;

    document.getElementById("kpi-showcase").textContent = fmtX(s.showcase.geomean_trace_on);
    document.getElementById("kpi-showcase-sub").textContent =
      `Python-loop micro-workloads vs CPython 3.15.1 BOLT · ${s.showcase.sha_verified}/${s.showcase.count} digests match`;

    // 2. pyperformance unclamped distribution plot
    document.getElementById("home-pyperf-dist").innerHTML = renderDistributionPlot(pp.rows);

    // 3. Data-generated named regressions summary (top 8 worst)
    const regHeading = document.getElementById("home-regressions-heading");
    if (regHeading) {
      regHeading.textContent = `Named Regressions (${pp.significant_slower} slower in pyperformance)`;
    }
    const regLink = document.getElementById("home-regressions-link");
    if (regLink) {
      regLink.textContent = `Inspect all ${pp.significant_slower} regressions and root causes in /benchmarks →`;
    }
    const worst = (pp.worst_regressions || []).slice(0, 8);
    document.getElementById("home-regressions-list").innerHTML = worst
      .map((w) => {
        const ex = exMap[w.name];
        const shortCause = ex ? ` — ${esc(ex.short_cause)}` : "";
        return `<li><a href="${esc(w.url)}"><code>${esc(w.name)}</code></a> <strong class="speedup-neg">${fmtX(w.speedup)}</strong>${shortCause}</li>`;
      })
      .join("");

    // 4. Data-generated memory overhead note
    const mem = data.methodology.memory_summary || {};
    const maxRssApp = [...(s.real8.rows || [])].sort((a, b) => (b.rss_delta_mb || 0) - (a.rss_delta_mb || 0))[0];
    const maxRssLabel = maxRssApp
      ? `<code>${esc(maxRssApp.name)}</code> ${Number(maxRssApp.cpython_rss_mb).toFixed(1)} → ${Number(maxRssApp.pyjit_rss_mb).toFixed(1)} MiB`
      : `<code>etl_parquet_pipeline</code> 136.7 → 250.9 MiB`;
    document.getElementById("home-memory-note").innerHTML = `
      <p style="margin:0.2rem 0 0.4rem;">
        Peak RSS <strong>increases</strong> on <strong>${mem.real8_higher_count}/${mem.real8_total} Real-8 apps</strong>
        (<code>+${Number(mem.real8_min_delta_mb || 0).toFixed(0)}</code> to <code>+${Number(mem.real8_max_delta_mb || 0).toFixed(0)} MiB</code>;
        largest: ${maxRssLabel}) and on
        <strong>${mem.showcase_higher_count}/${mem.showcase_total} Selected Kernels</strong>
        (<code>+${Number(mem.showcase_pos_min_mb || 0).toFixed(0)}</code> to <code>+${Number(mem.showcase_pos_max_mb || 0).toFixed(0)} MiB</code>)
        due to JIT code caches, IR side tables, and inline caches.
      </p>
      <p style="margin:0;">
        Peak RSS decreases only on <code>fixed_key_dict_marshal</code>
        (<code>${Number(mem.fixed_key_cpython_mb || 583.7).toFixed(1)} → ${Number(mem.fixed_key_pyjit_mb || 488.5).toFixed(1)} MiB</code>,
        <strong>${Number(mem.fixed_key_delta_mb || -95.2).toFixed(1)} MiB</strong>), where inline <code>PyValue</code> storage avoids heap boxing across 260,000 records.
      </p>
    `;

    // 5. Methodology list
    const m = data.methodology;
    document.getElementById("methodology-list").innerHTML = [
      `<strong>Host &amp; isolation:</strong> ${esc(m.cpu)} · <code>${esc(m.hashseed)}</code>`,
      `<strong>Same-version baseline:</strong> ${esc(m.baseline_main_bolt)}`,
      `<strong>Release-build baseline:</strong> ${esc(m.baseline_315_bolt)}`,
      `<strong>PyJIT build:</strong> ${esc(m.pyjit_build)}`,
      `<strong>Output digests:</strong> ${esc(m.verification)}`,
    ]
      .map((x) => `<li>${x}</li>`)
      .join("");

    // 6. App suites summaries
    const slowestA16 = [...(s.apps16.rows || [])].sort((a, b) => a.speedup_vs_main_bolt - b.speedup_vs_main_bolt)[0];
    const slowestA16Note = slowestA16
      ? `slowest: <code>${esc(slowestA16.name)}</code> ${fmtX(slowestA16.speedup_vs_main_bolt)}`
      : `slowest: <code>argparse_many_optionals</code> 0.88×`;
    document.getElementById("home-apps16-summary").innerHTML =
      `Geomean <strong>${fmtX(s.apps16.geomean_vs_main_bolt)}</strong> (+Tr) and <strong>${fmtX(s.apps16.geomean_vs_main_bolt_off)}</strong> (-Tr) against CPython 3.16 <code>main-bolt</code> (${s.apps16.wins_vs_main_bolt}/${s.apps16.count} &ge; 1.00×; ${slowestA16Note}).`;

    document.getElementById("home-real8-summary").innerHTML =
      `End-to-end geomean <strong>${fmtX(s.real8.geomean_trace_on)}</strong> (+Tr) and <strong>${fmtX(s.real8.geomean_trace_off)}</strong> (-Tr) across 8 containerized workloads (${s.real8.wins}/${s.real8.count} &ge; 1.00×; ${s.real8.sha_verified}/${s.real8.count} 3-way digests match). Across 11 name-selected pure-Python stages: <strong>${fmtX(s.real8.pure_python_geomean_trace_on)}</strong>.`;

    // 7. Selected Compute Kernels chart (placed last)
    document.getElementById("home-showcase-svg").innerHTML = renderBarChart(
      s.showcase.rows.map((r) => ({
        label: r.label,
        value: r.speedup_trace_on,
        href: r.asm_url,
      })),
      { width: 840, labelW: 245 },
    );
  } catch (err) {
    const root = document.getElementById("home-pyperf-dist");
    if (root) root.innerHTML = `<div class="box box-warn">Failed to load benchmark data: ${esc(err.message)}</div>`;
  }
})();
