(async function () {
  const { loadJson, loadLatestData, syncChromeMeta, fmtX, esc, renderSuiteLanes, speedupClass } = window.PyJIT;

  function countOutcomes(rows, ratioFn) {
    let faster = 0;
    let tie = 0;
    let slower = 0;
    for (const r of rows || []) {
      const v = Number(ratioFn(r));
      if (!Number.isFinite(v) || v <= 0) continue;
      if (v > 1.01) faster++;
      else if (v < 0.99) slower++;
      else tie++;
    }
    return { faster, tie, slower };
  }

  try {
    const [data, expl] = await Promise.all([
      loadLatestData(),
      loadJson("/data/explanations.json").catch(() => ({ by_name: {} })),
    ]);
    const s = data.suites;
    const pp = s.pyperformance;
    const a16 = s.apps16;
    const r8 = s.real8;
    const sc = s.showcase;
    const exMap = expl.by_name || {};

    syncChromeMeta(data.meta);

    // 1. Clean academic benchmark summary table (Table 1)
    const ppOut = {
      faster: pp.faster ?? countOutcomes(pp.rows, (r) => r.speedup).faster,
      tie: pp.tie ?? Math.max(0, (pp.completed || 0) - (pp.faster || 0) - (pp.slower || 0)),
      slower: pp.slower ?? countOutcomes(pp.rows, (r) => r.speedup).slower,
    };
    const a16Out = countOutcomes(a16.rows, (r) => r.speedup_vs_main_bolt ?? r.ratio);
    const r8Out = countOutcomes(r8.rows, (r) => r.speedup_trace_on ?? r.ratio);
    const scOut = countOutcomes(sc.rows, (r) => r.speedup_trace_on ?? r.ratio);

    const summaryRows = [
      {
        suite: "pyperformance 1.14.0",
        href: "/benchmarks?suite=pyperformance",
        n: `${pp.completed} results (${pp.targets_completed}/${pp.targets_total} targets)`,
        baseline: pp.baseline_short || pp.baseline_label || "CPython baseline",
        geomean: pp.geomean,
        geomeanNote: "",
        outcomes: ppOut,
      },
      {
        suite: "Apps-16",
        href: "/benchmarks?suite=apps16",
        n: `${(a16.rows || []).length} held-out apps`,
        baseline: a16.baseline_short || a16.baseline_label || "CPython baseline",
        geomean: a16.geomean_vs_main_bolt ?? a16.geomean_bolt_on_vs_main_bolt,
        geomeanNote: "",
        outcomes: a16Out,
      },
      {
        suite: "Real-8 Containers",
        href: "/benchmarks?suite=real8",
        n: `${r8.count} apps (${r8.sha_verified}/${r8.count} SHA match)`,
        baseline: r8.baseline_short || r8.baseline_label || "CPython baseline",
        geomean: r8.geomean_trace_on,
        geomeanNote: r8.pure_python_geomean_trace_on ? ` (${fmtX(r8.pure_python_geomean_trace_on)} Python stages)` : "",
        outcomes: r8Out,
      },
      {
        suite: "Pure JIT Showcase (selected)",
        href: "/benchmarks?suite=showcase",
        n: `${sc.count} kernels (${sc.sha_verified}/${sc.count} SHA match)`,
        baseline: sc.baseline_short || sc.baseline_label || "CPython baseline",
        geomean: sc.geomean_trace_on,
        geomeanNote: "",
        outcomes: scOut,
      },
    ];

    const tbody = document.getElementById("home-summary-tbody");
    if (tbody) {
      tbody.innerHTML = summaryRows
        .map(
          (row) => `<tr>
            <td><a href="${esc(row.href)}"><strong>${esc(row.suite)}</strong></a></td>
            <td>${esc(row.n)}</td>
            <td class="muted">${esc(row.baseline)}</td>
            <td class="num"><span class="${speedupClass(row.geomean)}">${fmtX(row.geomean)}</span><span class="muted" style="font-size:0.78rem;font-family:var(--sans);">${esc(row.geomeanNote)}</span></td>
            <td class="num">${row.outcomes.faster} / ${row.outcomes.tie} / ${row.outcomes.slower}</td>
          </tr>`,
        )
        .join("");
    }

    // 2. Unified 4-lane aligned chart (Figure 1)
    renderSuiteLanes(document.getElementById("home-suite-lanes"), s, { showControls: true });

    // 3. Slowest 8 in pyperformance
    const regHeading = document.getElementById("home-regressions-heading");
    if (regHeading) regHeading.textContent = `Slowest 8 (${pp.slower} slower in pyperformance)`;
    const regLink = document.getElementById("home-regressions-link");
    if (regLink) regLink.textContent = `View all ${pp.slower} slower benchmarks →`;

    const worst = (pp.worst_regressions || []).slice(0, 8);
    document.getElementById("home-regressions-list").innerHTML = worst
      .map((w) => {
        const ex = exMap[w.name];
        const shortCause = ex && ex.short_cause ? ` — ${esc(ex.short_cause)}` : "";
        return `<li><a href="${esc(w.url)}"><code>${esc(w.name)}</code></a> <strong class="speedup-neg">${fmtX(w.speedup)}</strong>${shortCause}</li>`;
      })
      .join("");

    // 4. Memory & ASM coverage (strictly from data)
    const mem = (data.methodology && data.methodology.memory_summary) || {};
    const cov = (data.meta && data.meta.asm_coverage) || {};
    document.getElementById("home-memory-note").innerHTML = `
      <p style="margin:0.15rem 0 0.45rem;">
        Peak RSS: <strong>+${Number(mem.real8_min_delta_mb || 0).toFixed(0)} to +${Number(mem.real8_max_delta_mb || 0).toFixed(0)} MiB</strong>
        on ${mem.real8_higher_count}/${mem.real8_total} Real-8 apps;
        <strong>+${Number(mem.showcase_pos_min_mb || 0).toFixed(0)} to +${Number(mem.showcase_pos_max_mb || 0).toFixed(0)} MiB</strong>
        on ${mem.showcase_higher_count}/${mem.showcase_total} showcase kernels;
        <strong>${Number(mem.fixed_key_delta_mb || 0).toFixed(1)} MiB</strong> on <code>fixed_key_dict_marshal</code>
        (${Number(mem.fixed_key_cpython_mb || 0).toFixed(1)} → ${Number(mem.fixed_key_pyjit_mb || 0).toFixed(1)} MiB).
      </p>
      <p style="margin:0;">
        Disassembly and JIT telemetry captured for <strong>${cov.captured ?? 0}/${cov.total ?? 150}</strong> suite entries
        (${cov.no_compiled_units ?? 0} with 0 compiled units).
      </p>
    `;
  } catch (err) {
    const root = document.getElementById("home-suite-lanes");
    if (root) root.innerHTML = `<div class="box box-warn">Failed to load benchmark data: ${esc(err.message)}</div>`;
  }
})();
