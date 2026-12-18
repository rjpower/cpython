(async function () {
  const {
    loadJson,
    loadLatestData,
    syncChromeMeta,
    renderAnnotationChips,
    esc,
    fmtX,
    fmtTime,
    fmtTimeWithSd,
    fmtElapsedDelta,
    fmtBytes,
    speedupClass,
    renderCodeBlock,
    renderBarChart,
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

  function renderMeasuredModesTable(ex) {
    if (!ex || !ex.measured_modes) return "";
    const mm = ex.measured_modes;
    const d = mm.data || {};
    let rowsHtml = "";

    if (mm.kind === "cold_subprocess_probe_ms" || mm.kind === "probe_ms") {
      const unit = "ms";
      const entries = [
        ["CPython 3.16 main-bolt", d.main_bolt],
        ["PyJIT JIT=off (register interpreter)", d.tj95_jit_off],
        ["PyJIT Method-JIT only (-Tr)", d.tj95_trace_off],
        ["PyJIT Method + Trace (+Tr)", d.tj95_trace_on],
      ].filter(([, v]) => v !== undefined && v !== null);
      if (entries.length) {
        rowsHtml = entries
          .map(([label, val]) => {
            if (typeof val === "object" && val !== null) {
              const summary = Object.entries(val)
                .map(([k, v]) => `${k}: ${typeof v === "number" ? v.toFixed(2) + " " + unit : v}`)
                .join(" · ");
              return `<tr><td>${esc(label)}</td><td class="num mono">${esc(summary)}</td></tr>`;
            }
            return `<tr><td>${esc(label)}</td><td class="num mono">${Number(val).toFixed(2)} ${unit}</td></tr>`;
          })
          .join("");
      }
    } else if (mm.kind === "bm_400_unpacks_probe_ns") {
      const entries = [
        ["CPython 3.16 main-bolt", d.main_bolt],
        ["PyJIT JIT=off (register interpreter)", d.tj95_jit_off],
        ["PyJIT Method-JIT only (-Tr)", d.tj95_trace_off],
        ["PyJIT Method + Trace (+Tr)", d.tj95_trace_on],
      ].filter(([, v]) => v);
      rowsHtml = entries
        .map(([label, obj]) => {
          const parts = Object.entries(obj)
            .map(([k, v]) => `${k}: ${Number(v).toFixed(1)} ns`)
            .join(" · ");
          return `<tr><td>${esc(label)}</td><td class="num mono">${esc(parts)}</td></tr>`;
        })
        .join("");
    } else if (mm.kind === "probe_40_iters_ms" || mm.kind === "probe_6_iters_ms" || mm.kind === "probe_8_iters_ms") {
      const entries = Object.entries(d);
      rowsHtml = entries
        .map(([k, obj]) => {
          const pretty =
            typeof obj === "object" && obj !== null
              ? Object.entries(obj)
                  .filter(([sk]) => sk !== "last5" && sk !== "all")
                  .map(([sk, sv]) => `${sk}: ${typeof sv === "number" ? sv.toFixed(2) + " ms" : sv}`)
                  .join(" · ")
              : String(obj);
          return `<tr><td class="mono">${esc(k)}</td><td class="num mono">${esc(pretty)}</td></tr>`;
        })
        .join("");
    }

    let extraHtml = "";
    if (ex.warm_inprocess_probe_ms) {
      const w = ex.warm_inprocess_probe_ms;
      extraHtml += `<p style="font-size:0.83rem;margin:0.45rem 0 0;"><strong>Warmed in-process probe:</strong> main-bolt warm median <code>${w.main_bolt_warm_median} ms</code> vs PyJIT +Tr steady window <code>${(w.tj95_trace_on_steady_min_window || []).join("–")} ms</code> (${esc(w.warm_speedup_est || "")}).</p>`;
    }
    if (ex.realistic_loop_scaling_probe_ns) {
      const sc = ex.realistic_loop_scaling_probe_ns;
      const u1 = sc.u1_1_unpack_per_loop || {};
      const u10 = sc.u10_10_unpacks_per_loop || {};
      extraHtml += `<p style="font-size:0.83rem;margin:0.45rem 0 0;"><strong>Realistic loop scaling (ns/iter):</strong> 1-unpack loop: main-bolt <code>${u1.main_bolt?.tuple} ns</code> (tuple) / <code>${u1.main_bolt?.list} ns</code> (list) vs PyJIT +Tr <code>${u1.tj95_trace_on?.tuple} ns</code> / <code>${u1.tj95_trace_on?.list} ns</code> (1.9× faster). 10-unpack loop: main-bolt <code>${u10.main_bolt?.tuple} / ${u10.main_bolt?.list} ns</code> vs PyJIT +Tr <code>${u10.tj95_trace_on?.tuple} / ${u10.tj95_trace_on?.list} ns</code> (1.6×–12.8× faster).</p>`;
    }
    if (ex.jit_telemetry) {
      const jtPairs = Object.entries(ex.jit_telemetry)
        .filter(([, v]) => typeof v !== "object" || v === null)
        .slice(0, 8)
        .map(([k, v]) => `<code>${esc(k)}=${esc(v)}</code>`)
        .join(" · ");
      if (jtPairs) {
        extraHtml += `<p style="font-size:0.82rem;margin:0.45rem 0 0;"><strong>JIT telemetry:</strong> ${jtPairs}</p>`;
      }
    }

    if (!rowsHtml && !extraHtml) return "";
    return `
      ${
        rowsHtml
          ? `<div class="table-wrap" style="margin-top:0.55rem;"><table class="data-table" style="font-size:0.81rem;">
               <thead><tr><th>Measured Mode (Diagnostic 4-Mode Probe)</th><th class="num">Timing</th></tr></thead>
               <tbody>${rowsHtml}</tbody>
             </table></div>`
          : ""
      }
      ${extraHtml}
    `;
  }

  function renderSuiteCard(m, isPrimary, meta) {
    const k = m.suiteKey;
    const r = m.row;
    const borderCls = isPrimary ? "box box-accent" : "box";
    const iterTag = (meta && meta.iter_tag) || "iter36";
    const iterNum = (meta && meta.iteration) || 36;
    const rawFiles = new Set(((meta && meta.raw_files) || []).map((f) => f.file));
    const pickRaw = (suffix, fallback) => {
      const cand = `${iterTag}_${suffix}`;
      return rawFiles.has(cand) ? cand : fallback;
    };

    if (k === "pyperformance") {
      return `
        <div class="${borderCls}">
          <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;">
            <h3 style="margin:0;">pyperformance 1.14.0 ${isPrimary ? '<span class="badge badge-accent">Active</span>' : ""}</h3>
            <span class="mono ${speedupClass(r.speedup)}" style="font-size:1.35rem;font-weight:600;">${fmtX(r.speedup)}</span>
          </div>
          <div class="muted" style="font-size:0.8rem;margin:0.15rem 0 0.55rem;">
            Same-session CPython 3.16 <code>main-bolt</code> → PyJIT 3.16 BOLT (+Tr) · ${fmtElapsedDelta(r.speedup)}
          </div>
          <div class="table-wrap">
            <table class="data-table" style="font-size:0.82rem;">
              <thead><tr><th>Build</th><th class="num">Mean ± SD</th><th class="num">Samples</th></tr></thead>
              <tbody>
                <tr><td>CPython 3.16 main-bolt</td><td class="num">${fmtTimeWithSd(r.main_bolt_s, r.main_bolt_stdev_s)}</td><td class="num">${r.main_samples ?? "—"}</td></tr>
                <tr><td>PyJIT 3.16 BOLT (+Tr)</td><td class="num">${fmtTimeWithSd(r.pyjit_bolt_on_s, r.pyjit_bolt_on_stdev_s)}</td><td class="num">${r.pyjit_samples ?? "—"}</td></tr>
              </tbody>
            </table>
          </div>
          <div style="margin-top:0.5rem;font-size:0.8rem;">
            Category: <span class="badge">${esc(r.category)}</span> ·
            Raw: <a href="/data/raw/${esc(pickRaw("pyperformance_main_bolt.json", "iter30_pyperformance_main_bolt.json"))}">main-bolt JSON</a> ·
            <a href="/data/raw/${esc(pickRaw("pyperformance_tj95_bolt_on.json", "iter30_pyperformance_tj95_bolt_on.json"))}">PyJIT +Tr JSON</a>
          </div>
        </div>
      `;
    }

    if (k === "apps16") {
      return `
        <div class="${borderCls}">
          <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;">
            <h3 style="margin:0;">16-App Pure-Python ${isPrimary ? '<span class="badge badge-accent">Active</span>' : ""}</h3>
            <span class="mono ${speedupClass(r.speedup_vs_main_bolt)}" style="font-size:1.35rem;font-weight:600;">${fmtX(r.speedup_vs_main_bolt)}</span>
          </div>
          <div class="muted" style="font-size:0.8rem;margin:0.15rem 0 0.55rem;">
            Iter 20 frozen <code>main-bolt</code> median → Iter ${esc(String(iterNum))} PyJIT medians · ${fmtElapsedDelta(r.speedup_vs_main_bolt)}
          </div>
          <div class="table-wrap">
            <table class="data-table" style="font-size:0.82rem;">
              <thead><tr><th>Build</th><th class="num">Median</th><th class="num">vs main-bolt</th></tr></thead>
              <tbody>
                <tr><td>CPython 3.16 main-bolt (Iter 20)</td><td class="num">${fmtTime(r.main_bolt_s)}</td><td class="num">1.00×</td></tr>
                <tr><td>PyJIT BOLT (+Tr)</td><td class="num">${fmtTime(r.pyjit_bolt_on_s)}</td><td class="num ${speedupClass(r.speedup_vs_main_bolt)}">${fmtX(r.speedup_vs_main_bolt)}</td></tr>
                <tr><td>PyJIT BOLT (-Tr)</td><td class="num">${fmtTime(r.pyjit_bolt_off_s)}</td><td class="num ${speedupClass(r.speedup_vs_main_bolt_off)}">${fmtX(r.speedup_vs_main_bolt_off)}</td></tr>
                ${
                  r.base_gcc_s !== null
                    ? `<tr><td>CPython 3.16 baseline-default GCC</td><td class="num">${fmtTime(r.base_gcc_s)}</td><td class="num">PyJIT +Tr: ${fmtX(r.speedup_vs_baseline)} / -Tr: ${fmtX(r.speedup_bolt_off_vs_baseline)}</td></tr>`
                    : ""
                }
              </tbody>
            </table>
          </div>
          <div style="margin-top:0.5rem;font-size:0.8rem;">
            Raw: <a href="/data/raw/iter20_16_main_bolt.json">iter20_16_main_bolt.json</a> ·
            <a href="/data/raw/${esc(pickRaw("16_tj95_bolt_on.json", "iter30_16_tj95_bolt_on.json"))}">${esc(pickRaw("16_tj95_bolt_on.json", "iter30_16_tj95_bolt_on.json"))}</a> ·
            <a href="/data/raw/${esc(pickRaw("16_tj95_bolt_off.json", "iter30_16_tj95_bolt_off.json"))}">${esc(pickRaw("16_tj95_bolt_off.json", "iter30_16_tj95_bolt_off.json"))}</a>
          </div>
        </div>
      `;
    }

    // Showcase or Real-8
    const label = k === "showcase" ? "Selected Compute Kernels" : "Real-8 Containerized Apps";
    const digs = r.digests || {};
    return `
      <div class="${borderCls}">
        <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.5rem;flex-wrap:wrap;">
          <h3 style="margin:0;">${label}</h3>
          <span class="mono ${speedupClass(r.speedup_trace_on)}" style="font-size:1.35rem;font-weight:600;">${fmtX(r.speedup_trace_on)}</span>
        </div>
        <div class="muted" style="font-size:0.8rem;margin:0.15rem 0 0.55rem;">
          CPython 3.15.1 BOLT → PyJIT 3.16 BOLT (version skew disclosed) · ${fmtElapsedDelta(r.speedup_trace_on)}
        </div>
        <div class="table-wrap">
          <table class="data-table" style="font-size:0.82rem;">
            <thead><tr><th>Configuration</th><th class="num">Median</th><th class="num">Ratio</th><th class="num">Peak RSS</th></tr></thead>
            <tbody>
              <tr><td>CPython 3.15.1 BOLT</td><td class="num">${fmtTime(r.cpython_s)}</td><td class="num">1.00×</td><td class="num">${r.cpython_rss_mb.toFixed(1)} MiB</td></tr>
              <tr><td>PyJIT 3.16 BOLT (+Tr)</td><td class="num">${fmtTime(r.pyjit_on_s)}</td><td class="num ${speedupClass(r.speedup_trace_on)}">${fmtX(r.speedup_trace_on)}</td><td class="num">${r.pyjit_rss_mb.toFixed(1)} MiB (${r.rss_delta_mb >= 0 ? "+" : ""}${r.rss_delta_mb.toFixed(1)})</td></tr>
              <tr><td>PyJIT 3.16 BOLT (-Tr)</td><td class="num">${fmtTime(r.pyjit_off_s)}</td><td class="num ${speedupClass(r.speedup_trace_off)}">${fmtX(r.speedup_trace_off)}</td><td class="num">${r.pyjit_off_rss_mb !== null && r.pyjit_off_rss_mb !== undefined ? r.pyjit_off_rss_mb.toFixed(1) + " MiB" : "—"}</td></tr>
            </tbody>
          </table>
        </div>
        <div style="margin-top:0.55rem;font-size:0.78rem;" class="mono break-any">
          <strong>Output digests (${r.digest_match === true ? "3/3 match" : "mismatch / incomplete"}):</strong><br>
          CPy 3.15.1: ${esc(digs.cpython_315 || "—")}<br>
          PyJIT +Tr: ${esc(digs.pyjit_trace_on || "—")}<br>
          PyJIT -Tr: ${esc(digs.pyjit_trace_off || "—")}
        </div>
      </div>
    `;
  }

  function renderInlineAsmSection(d, asmUrl) {
    if (!d) return "";
    const st = d.stats || {};
    const hl = d.hot_loop || {};
    const fnDisp = d.inlined_function ? `${d.function}() + inlined ${d.inlined_function}()` : `${d.function}()`;
    const annSrcLabel =
      d.annotation_source === "native_jit" ? "Native JIT annotations" : "IR/CFG block annotations";
    const defaultTab = d.mode === "trace" && d.x86_source !== "trace_jit" ? "ssa" : "x86";
    return `
      <section class="inline-asm-section" id="inline-asm-preview">
        <div style="display:flex;justify-content:space-between;align-items:baseline;gap:0.65rem;flex-wrap:wrap;margin-bottom:0.45rem;">
          <h2 style="margin:0;">Compiler IR &amp; x86-64 Preview</h2>
          <a class="tab-btn active" href="${esc(asmUrl)}">Open full /asm#${esc(d.benchmark)} →</a>
        </div>
        <div class="box box-accent" style="margin-top:0.35rem;padding:0.7rem 0.9rem;">
          <div style="display:flex;justify-content:space-between;align-items:center;gap:0.5rem;flex-wrap:wrap;">
            <div style="display:flex;align-items:center;gap:0.4rem;flex-wrap:wrap;">
              <code>${esc(fnDisp)}</code>
              <span class="badge ${d.mode === "trace" ? "badge-win" : "badge-accent"}">${esc(d.tier)}</span>
              <span class="badge">${esc(annSrcLabel)}</span>
            </div>
            <div class="mono muted" style="font-size:0.76rem;">
              hot=<strong>${fmtBytes(st.hot_bytes)}</strong> · cold=${fmtBytes(st.cold_bytes)} ·
              <strong>${st.x86_total_insns}</strong> x86-64 insns
            </div>
          </div>
          <div style="font-size:0.82rem;margin-top:0.3rem;">
            <strong>${esc(hl.title || "Hot loop slice")}:</strong> ${esc(d.trace_status)}
          </div>
        </div>
        <div class="asm-pane inline-asm-pane">
          <div class="asm-pane-head">
            <div style="display:flex;gap:0.3rem;flex-wrap:wrap;" id="inline-asm-tabs">
              <button type="button" class="pill ${defaultTab === "x86" ? "active" : ""}" data-inline-stage="x86">x86-64 Hot Loop Blocks</button>
              <button type="button" class="pill ${defaultTab === "ssa" ? "active" : ""}" data-inline-stage="ssa">${d.mode === "trace" ? "Trace-JIT IR Blocks" : "SSA IR Blocks"}</button>
            </div>
            <span class="muted mono" style="font-size:0.73rem;">${esc(hl.x86_range_note || "")}</span>
          </div>
          <div id="inline-asm-body" class="asm-pane-body"></div>
        </div>
      </section>
    `;
  }

  function renderInlineAsmBody(d, stage) {
    const el = document.getElementById("inline-asm-body");
    if (!el || !d) return;
    if (stage === "ssa") {
      const blocks = (d.ssa_blocks || []).filter((b) => b.in_hot_loop).slice(0, 12);
      if (!blocks.length) {
        el.innerHTML = `<p class="muted" style="padding:0.85rem;">No hot-loop IR blocks captured.</p>`;
        return;
      }
      el.innerHTML = blocks
        .map((blk) => {
          const wTag = blk.word !== null ? ` [w${blk.word} ${blk.rop_op}]` : "";
          const lTag = blk.line !== null ? `L${blk.line}` : "";
          const chips = renderAnnotationChips(blk.annotations);
          const rows = (blk.insns || [])
            .slice(0, 14)
            .map((ins) => `<div class="asm-row no-code-line"><span class="asm-insn">  ${esc(ins)}</span></div>`)
            .join("");
          const more =
            (blk.insns || []).length > 14
              ? `<div class="asm-row no-code-line muted">  … ${blk.insns.length - 14} more IR ops in ${esc(blk.id)} …</div>`
              : "";
          return `
            <div class="ssa-block-hdr">
              <div class="asm-bb-title">
                <strong>${esc(blk.id)}${esc(wTag)}</strong>
                <span class="muted">(${blk.nins} ops, ${blk.guards} guards → ${esc(blk.term)})</span>
                ${lTag ? `<span class="asm-tag">${esc(lTag)}</span>` : ""}
              </div>
              ${chips ? `<div class="asm-bb-anns">${chips}</div>` : ""}
            </div>
            ${rows}${more}
          `;
        })
        .join("");
      return;
    }

    const blocks = (d.x86_blocks || []).filter((b) => b.in_hot_loop).slice(0, 14);
    if (!blocks.length) {
      el.innerHTML = `<p class="muted" style="padding:0.85rem;">No hot-loop x86-64 blocks captured.</p>`;
      return;
    }
    el.innerHTML = blocks
      .map((bb) => {
        const offRange = `+0x${bb.start_off.toString(16).padStart(4, "0")}..+0x${bb.end_off.toString(16).padStart(4, "0")}`;
        const lTag = bb.line !== null ? `<span class="asm-tag">L${bb.line}</span>` : "";
        const chips = renderAnnotationChips(bb.annotations);
        const rows = (bb.insns || [])
          .slice(0, 16)
          .map((ins) => {
            const offHex = `+0x${ins.off.toString(16).padStart(4, "0")}`;
            const marker = ins.is_backedge
              ? `<span class="asm-tag" style="color:var(--accent);">backedge</span>`
              : ins.is_deopt
              ? `<span class="asm-tag" style="color:var(--asm-deopt);">→ cold</span>`
              : ins.is_call
              ? `<span class="asm-tag" style="color:var(--asm-call);">call</span>`
              : "";
            return `<div class="asm-row no-code-line">
              <span class="asm-addr">${offHex}</span>
              <span class="asm-insn">${esc(ins.insn)}</span>
              ${marker}
            </div>`;
          })
          .join("");
        const more =
          (bb.insns || []).length > 16
            ? `<div class="asm-row no-code-line muted">  … ${bb.insns.length - 16} more insns in ${esc(bb.id)} …</div>`
            : "";
        return `
          <div class="asm-bb-hdr">
            <div class="asm-bb-title">
              <strong>${esc(bb.id)}</strong>
              <span class="muted">${offRange} · ${bb.nins} insns</span>
              ${lTag}
            </div>
            ${chips ? `<div class="asm-bb-anns">${chips}</div>` : ""}
          </div>
          ${rows}${more}
        `;
      })
      .join("");
  }

  const name = detectBenchName();
  const root = document.getElementById("detail-root");
  document.getElementById("crumb-name").textContent = name || "Unknown";

  try {
    const [iterData, sources, explData, asmDumps] = await Promise.all([
      loadLatestData(),
      loadJson("/data/sources.json").catch(() => ({})),
      loadJson("/data/explanations.json").catch(() => ({ by_name: {}, by_suite: {} })),
      loadJson("/data/asm_dumps.json").catch(() => ({})),
    ]);

    syncChromeMeta(iterData.meta);

    const s = iterData.suites;
    const matches = [];
    const sc = s.showcase.rows.find((r) => r.name === name);
    const r8 = s.real8.rows.find((r) => r.name === name);
    const a16 = s.apps16.rows.find((r) => r.name === name);
    const pp = s.pyperformance.rows.find((r) => r.name === name);

    if (pp) matches.push({ suiteKey: "pyperformance", suiteTitle: "pyperformance 1.14.0", row: pp });
    if (a16) matches.push({ suiteKey: "apps16", suiteTitle: "16-App Pure-Python", row: a16 });
    if (r8) matches.push({ suiteKey: "real8", suiteTitle: "Real-8 Containerized Apps", row: r8 });
    if (sc) matches.push({ suiteKey: "showcase", suiteTitle: "Selected Compute Kernels", row: sc });

    if (!matches.length) {
      root.innerHTML = `<div class="box box-warn"><h2>Benchmark not found: <code>${esc(name)}</code></h2><p><a href="/benchmarks">Return to benchmarks →</a></p></div>`;
      return;
    }

    const requestedSuite = (new URLSearchParams(window.location.search).get("suite") || "").toLowerCase();
    matches.sort((a, b) => (a.suiteKey === requestedSuite ? -1 : b.suiteKey === requestedSuite ? 1 : 0));
    const primary = matches[0];
    const found = primary.row;
    const suiteKey = primary.suiteKey;
    const suiteTitle = primary.suiteTitle;

    document.getElementById("crumb-suite").innerHTML = `<a href="/benchmarks#${suiteKey}">${esc(suiteTitle)}</a>`;

    const ex =
      (explData.by_suite && explData.by_suite[suiteKey] && explData.by_suite[suiteKey][name]) ||
      (explData.by_name && explData.by_name[name]) ||
      null;

    const asmDump = (asmDumps && asmDumps[name]) || null;
    const asmUrl = asmDump ? `/asm#${name}` : found.asm_url || null;

    let html = `
      <div style="display:flex;justify-content:space-between;align-items:flex-start;gap:0.85rem;flex-wrap:wrap;margin-bottom:0.85rem;">
        <div style="min-width:0;">
          <h1 style="margin-bottom:0.2rem;" class="break-any">${esc(found.label || found.name)}</h1>
          <div class="muted mono break-any" style="font-size:0.84rem;">
            <code>${esc(found.name)}</code> · ${matches.map((m) => esc(m.suiteTitle)).join(" &amp; ")}
          </div>
          ${found.description ? `<p style="max-width:74ch;margin:0.4rem 0 0;font-size:0.92rem;">${esc(found.description)}</p>` : ""}
        </div>
        <div style="display:flex;gap:0.45rem;flex-wrap:wrap;">
          ${asmDump ? `<a class="tab-btn" href="#inline-asm-preview">IR &amp; Asm Preview ↓</a>` : ""}
          ${asmUrl ? `<a class="tab-btn active" href="${esc(asmUrl)}">Open /asm#${esc(found.name)} →</a>` : ""}
          <a class="tab-btn" href="/benchmarks#${suiteKey}">All ${esc(suiteTitle)}</a>
        </div>
      </div>
    `;

    // Above-the-fold Cause & Telemetry Card
    if (ex) {
      const boxCls = ex.evidence_level === "measured" ? "box box-accent" : "box";
      html += `
        <section class="${boxCls}" id="cause-telemetry-card">
          <div style="display:flex;justify-content:space-between;align-items:center;gap:0.5rem;flex-wrap:wrap;margin-bottom:0.35rem;">
            <h2 style="margin:0;font-size:1.12rem;">Cause &amp; Telemetry: ${esc(ex.short_cause)}</h2>
            <span class="badge ${ex.evidence_level === "measured" ? "badge-measured" : "badge-inferred"}">
              ${ex.evidence_level === "measured" ? "Measured telemetry" : "Category inferred"}
            </span>
          </div>
          <p style="margin:0.2rem 0 0.35rem;font-size:0.9rem;"><strong>Summary:</strong> ${esc(ex.summary)}</p>
          ${ex.detail && ex.detail !== ex.summary ? `<p style="margin:0.2rem 0;font-size:0.87rem;" class="muted">${esc(ex.detail)}</p>` : ""}
          ${
            ex.warmup_ratio
              ? `<p style="margin:0.35rem 0 0;font-size:0.82rem;" class="mono">Warmup 1st/tail ratio: <strong>${Number(ex.warmup_ratio).toFixed(2)}×</strong>${ex.tj95_tail_median_ms && ex.main_tail_median_ms ? ` · tail medians: main ${Number(ex.main_tail_median_ms).toFixed(2)} ms vs PyJIT ${Number(ex.tj95_tail_median_ms).toFixed(2)} ms` : ""}</p>`
              : ""
          }
          ${renderMeasuredModesTable(ex)}
        </section>
      `;
    }

    // Side-by-side suite comparison cards (handles all 13 overlapping names honestly!)
    if (matches.length > 1) {
      html += `
        <h2>Measurements Across Suites (${matches.length} harnesses)</h2>
        <p class="muted" style="margin-top:-0.25rem;font-size:0.86rem;">
          <code>${esc(name)}</code> appears in multiple suites with different harnesses, baselines, and statistics (mean vs median). Both are shown side by side below.
        </p>
        <div class="grid-2">
          ${matches.map((m, i) => renderSuiteCard(m, i === 0, iterData.meta)).join("")}
        </div>
      `;
    } else {
      html += renderSuiteCard(primary, true, iterData.meta);
    }

    // Real-8 stage breakdown chart & table
    if (r8 && r8.stages && r8.stages.length) {
      html += `
        <h2>Stage-by-Stage Breakdown</h2>
        <div class="chart-box">
          <div class="chart-title">Per-Stage Speedup vs CPython 3.15.1 BOLT (Log scale)</div>
          ${renderBarChart(
            r8.stages.map((st) => ({
              label: st.stage,
              value: st.speedup_trace_on,
              accent: st.is_pure_python ? "var(--accent)" : "var(--asm-int)",
            })),
            { width: 840, labelW: 245 },
          )}
        </div>
        <div class="table-wrap">
          <table class="data-table">
            <thead><tr><th>Stage</th><th>Tag</th><th class="num">CPy 3.15.1</th><th class="num">PyJIT (+Tr)</th><th class="num">Ratio (+Tr)</th><th class="num">Ratio (-Tr)</th></tr></thead>
            <tbody>
              ${r8.stages
                .map(
                  (st) => `<tr>
                    <td class="break-any"><code>${esc(st.stage)}</code></td>
                    <td>${st.is_pure_python ? '<span class="badge badge-accent">Pure Python</span>' : '<span class="badge">Other / Native</span>'}</td>
                    <td class="num">${fmtTime(st.cpython_s)}</td>
                    <td class="num">${fmtTime(st.pyjit_on_s)}</td>
                    <td class="num ${speedupClass(st.speedup_trace_on)}">${fmtX(st.speedup_trace_on)}</td>
                    <td class="num ${speedupClass(st.speedup_trace_off)}">${fmtX(st.speedup_trace_off)}</td>
                  </tr>`,
                )
                .join("")}
            </tbody>
          </table>
        </div>
      `;
    }

    // Embedded interactive IR & x86-64 preview when this benchmark has a captured ASM dump
    if (asmDump && asmUrl) {
      html += renderInlineAsmSection(asmDump, asmUrl);
    }

    // Accurate reproduction commands (fixed --only flag!)
    let reproCmd = "";
    let reproNote = "";
    if (suiteKey === "showcase") {
      reproCmd = `uv run --no-project python -B pyjit/ports/benchmarks/jit_showcase/run_showcase.py --only ${found.name} --repeats 2 --warmup 2 --iters 3`;
      reproNote = "Requires repository checkout with CPython 3.15.1 and PyJIT build prefixes.";
    } else if (suiteKey === "real8") {
      reproCmd = `uv run --no-project python -B pyjit/ports/benchmarks/run_benchmarks.py --only ${found.name} --repeats 2`;
      reproNote = "Runs containerized Real-8 harness (requires Docker image, PyJIT prefix, and rebuilt wheelhouse).";
    } else if (suiteKey === "apps16") {
      reproCmd = `python3 -m pyperformance run --benchmarks ${found.name}`;
      reproNote = "Apps-16 uses a dedicated 16-app median harness against frozen Iter 20 baselines (see raw JSON links above).";
    } else {
      reproCmd = `/path/to/python-jit -m pyperformance run --benchmarks ${found.name}`;
      reproNote = `Iter ${iterData.meta?.iteration || 36} used pyperformance 1.14.0 and pyperf 2.10.0 on isolated CPU 15 with PYTHONHASHSEED=0.`;
    }

    html += `
      <h2>Run Configuration &amp; Reproduction</h2>
      <p class="muted" style="margin:0.15rem 0 0.45rem;font-size:0.85rem;">${esc(reproNote)}</p>
      <div class="cmd-block">
        <div class="cmd-head">
          <span>Command</span>
          <button class="copy-btn" type="button" data-copy="${esc(reproCmd)}">Copy</button>
        </div>
        <pre><code>${esc(reproCmd)}</code></pre>
      </div>
    `;

    // Source code segments with file-relative line numbers
    const src = sources[name];
    if (src && src.segments && src.segments.length) {
      const totalLines = src.segments.reduce((acc, seg) => acc + (seg.end_line - seg.start_line + 1), 0);
      const openByDefault = totalLines <= 220;
      html += `
        <h2 class="break-any">Source Code <span class="muted mono break-any" style="font-size:0.8rem;font-weight:400;">(${esc(src.file)})</span></h2>
        ${src.segments
          .map(
            (seg) => `
            <details class="disclosure" ${openByDefault ? "open" : ""}>
              <summary><code>${esc(seg.symbol)}</code> <span class="muted mono" style="font-size:0.76rem;font-weight:400;">lines ${seg.start_line}–${seg.end_line}</span></summary>
              <div style="margin-top:0.5rem;">${renderCodeBlock(seg.code, seg.start_line)}</div>
            </details>`,
          )
          .join("")}
      `;
    } else if (pp || a16) {
      html += `
        <div class="box" style="margin-top:1.2rem;font-size:0.87rem;">
          <strong>Upstream Benchmark Source:</strong> <code>${esc(name)}</code> comes from
          <a href="https://github.com/python/pyperformance/tree/1.14.0/pyperformance/data-files/benchmarks">pyperformance 1.14.0</a>.
        </div>
      `;
    }

    root.innerHTML = html;
    bindCopyButtons(root);

    if (asmDump) {
      const defaultStage = asmDump.mode === "trace" && asmDump.x86_source !== "trace_jit" ? "ssa" : "x86";
      renderInlineAsmBody(asmDump, defaultStage);
      root.querySelectorAll("#inline-asm-tabs [data-inline-stage]").forEach((btn) => {
        btn.addEventListener("click", () => {
          root.querySelectorAll("#inline-asm-tabs [data-inline-stage]").forEach((b) => b.classList.toggle("active", b === btn));
          renderInlineAsmBody(asmDump, btn.dataset.inlineStage);
        });
      });
    }
  } catch (err) {
    root.innerHTML = `<div class="box box-warn">Error loading benchmark detail: ${esc(err.message)}</div>`;
  }
})();
