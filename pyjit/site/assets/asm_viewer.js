/**
 * Shared compiler disassembly & SSA IR explorer mounted on /benchmarks/<name>?suite=<suite>#asm.
 *
 * Design invariants:
 *   1. Highlight, NEVER hide: annotation lens toggles highlight matching blocks
 *      and step with Prev/Next (n/N) without removing or reordering blocks.
 *   2. Rich SSA IR provenance for BOTH Method-JIT (native blocks/spans + post-opt IR)
 *      and Trace-JIT (exit-aligned trace SSA IR + peel/loop + inlined callee provenance).
 *   3. Clickable resolved branch targets (→ Bxx, ↺ Bxx, → Bxxᶜ) that auto-open
 *      collapsible cold stubs and offer a return jump.
 *   4. Bidirectional source-line sync: ONLY lines matching >= 1 rendered block are
 *      interactive; clicking a source line highlights & scrolls to matching blocks with
 *      Prev/Next stepping, and clicking a block highlights & scrolls its source line.
 */
window.PyJITAsm = (function () {
  const { esc, fmtBytes, highlightPyLine } = window.PyJIT;

  function fmtHexOff(off) {
    if (off === null || off === undefined) return "";
    return "+0x" + Number(off).toString(16).padStart(4, "0");
  }

  function formatSsaHtml(line) {
    const m = /^((?:%\d+|↳\s*%\d+))\s*=\s*(\S+)(.*)$/.exec(line);
    if (m) {
      return `<span class="asm-ssa-id">${esc(m[1])}</span> = <span class="asm-ssa-op">${esc(m[2])}</span><span class="asm-ssa-args">${esc(m[3])}</span>`;
    }
    return esc(line);
  }

  function renderTelemetryPanel(profile) {
    const tel = profile.telemetry || {};
    const js = tel.jit_stats || {};
    const ts = tel.trace_summary || {};
    const cap = profile.capture || {};
    const exits = js.exits || {};

    const hasJit = typeof js.compiles === "number";
    const hasTrace = typeof ts.roots_compiled === "number";
    if (!hasJit && !hasTrace) return "";

    const exitParts = ["switch", "interpret", "rejoin", "error", "miss", "diverted"]
      .filter((k) => typeof exits[k] === "number" && exits[k] > 0)
      .map((k) => `<code>${k}=${Number(exits[k]).toLocaleString()}</code>`)
      .join(" · ");

    const covNote =
      cap.runtime_compiled_codes > 0
        ? `discovered ${cap.discovered_compiled_count ?? 0}/${cap.runtime_compiled_codes} live compiled codes`
        : "0 compiled codes";

    return `
      <div class="asm-telemetry-strip">
        <div class="asm-tel-row mono">
          <span><strong>Method-JIT:</strong> ${Number(js.compiles || 0).toLocaleString()} compiles · ${Number(js.codes || 0).toLocaleString()} codes · hot ${fmtBytes(js.hot_bytes || 0)} · cold ${fmtBytes(js.cold_bytes || 0)} · handoffs ${Number(js.handoffs || 0).toLocaleString()}</span>
          <span><strong>Trace-JIT:</strong> ${Number(ts.roots_compiled || 0)} roots · ${Number(ts.sides_compiled || 0)} sides · ${fmtBytes(ts.trace_code_bytes || 0)} · ${Number(ts.compile_ms || 0).toFixed(2)} ms</span>
        </div>
        <div class="asm-tel-row mono muted" style="font-size:0.74rem;">
          <span>${exitParts ? `Exits: ${exitParts}` : "Exits: 0"}</span>
          <span>Capture: ${esc(cap.status || "unknown")} · ${esc(covNote)}${cap.commit ? ` · <code>${esc(String(cap.commit).slice(0, 11))}</code>` : ""}</span>
        </div>
      </div>
    `;
  }

  function renderCompiledFunctionsTable(funcs, units) {
    if (!funcs || !funcs.length) return "";
    const unitByQual = new Map();
    for (const u of units || []) {
      if (!unitByQual.has(u.qualname)) unitByQual.set(u.qualname, u.unit_id);
    }
    const rows = funcs
      .map((f) => {
        const uid = unitByQual.get(f.qualname);
        const shortFile = f.filename ? f.filename.split("/").slice(-2).join("/") : "—";
        const tierBadge =
          f.tier === "trace_jit"
            ? `<span class="badge badge-win">Trace</span>`
            : `<span class="badge badge-accent">${esc(f.tier || "Method")}</span>`;
        const action = uid
          ? `<button type="button" class="copy-btn" data-select-unit="${esc(uid)}">Inspect</button>`
          : `<span class="muted">—</span>`;
        return `<tr>
          <td class="mono break-any" style="font-size:0.78rem;"><strong>${esc(f.qualname)}</strong></td>
          <td class="mono muted" style="font-size:0.74rem;">${esc(shortFile)}:${f.first_lineno ?? "?"}</td>
          <td>${tierBadge}</td>
          <td class="num">${f.compiles ?? 0}</td>
          <td class="num">${fmtBytes(f.hot_bytes || 0)}</td>
          <td class="num">${fmtBytes(f.cold_bytes || 0)}</td>
          <td class="num">${f.deopts ?? 0}</td>
          <td class="num">${f.trace_iterations ? Number(f.trace_iterations).toLocaleString() : "—"}</td>
          <td>${action}</td>
        </tr>`;
      })
      .join("");

    return `
      <details class="disclosure" style="margin-top:0.65rem;">
        <summary>
          <span>Compiled functions (${funcs.length} shown)</span>
          <span class="muted mono" style="font-size:0.76rem;font-weight:400;">sorted by trace activity &amp; hot bytes</span>
        </summary>
        <div class="table-wrap" style="margin-top:0.55rem;">
          <table class="data-table" style="font-size:0.79rem;">
            <thead>
              <tr>
                <th>Function</th>
                <th>Location</th>
                <th>Tier</th>
                <th class="num">Compiles</th>
                <th class="num">Hot</th>
                <th class="num">Cold</th>
                <th class="num">Deopts</th>
                <th class="num">Trace iters</th>
                <th>ASM</th>
              </tr>
            </thead>
            <tbody>${rows}</tbody>
          </table>
        </div>
      </details>
    `;
  }

  function formatSummaryLine(u) {
    const s = u.summary || {};
    const hot = s.hot || {};
    const loop = s.loop || null;
    const tierLbl = u.tier === "trace_jit" ? "Trace-JIT root" : "Method-JIT T2";
    const hasFrameSplit = typeof hot.frame_slot_st === "number" && typeof hot.frame_hdr_st === "number";
    const framePart = hasFrameSplit
      ? `slots st ${hot.frame_slot_st} ld ${hot.frame_slot_ld || 0} · hdr st ${hot.frame_hdr_st} ld ${hot.frame_hdr_ld || 0}`
      : `frame st ${hot.frame_st || 0} ld ${hot.frame_ld || 0}`;
    const parts = [
      tierLbl,
      `hot ${fmtBytes(s.hot_bytes)}`,
      `cold ${fmtBytes(s.cold_bytes)}`,
      loop ? `loop ${loop.insns} insns / ${loop.blocks} blk` : `hot ${hot.insns || 0} insns / ${hot.blocks || 0} blk`,
      `guards ${hot.guards || 0}`,
      `rc +${hot.rc_inc || 0}/−${hot.rc_dec || 0}`,
      ...(hot.counter_ops ? [`ctrs ${hot.counter_ops}`] : []),
      framePart,
      `calls ${hot.calls || 0}`,
      `sse ${hot.sse_total || 0}`,
    ];
    if (u.tier === "trace_jit" && u.trace_meta) {
      parts.push(`iters ${Number(u.trace_meta.iterations || 0).toLocaleString()}`);
      parts.push(`exits ${(u.trace_meta.exits || []).length}`);
    } else {
      parts.push(`traces ${s.traces_linked || 0} linked / ${s.traces_blacklisted || 0} blacklisted`);
    }
    return parts.join(" · ");
  }

  function renderInsnTextWithLink(ins, sectionPrefix) {
    const text = ins.text || "";
    if (ins.tgt_bid) {
      const targetDomId = `${sectionPrefix}-blk-${ins.tgt_bid}`;
      const sym = ins.backedge ? "↺" : "→";
      const coldSup = ins.tgt_cold ? "ᶜ" : "";
      const cls = ins.backedge
        ? "asm-tgt-link asm-tgt-backedge"
        : ins.tgt_cold
        ? "asm-tgt-link asm-tgt-cold"
        : "asm-tgt-link";
      const cleaned = text.replace(/\s+0x[0-9a-f]+$/i, "");
      return `${esc(cleaned)} <a href="#${esc(targetDomId)}" class="${cls}" data-jump-bid="${esc(ins.tgt_bid)}" data-jump-cold="${ins.tgt_cold ? "1" : "0"}" data-from-off="${ins.off}">${sym} ${esc(ins.tgt_bid)}${coldSup}</a>`;
    }
    if (ins.tgt_cold_off !== undefined && ins.tgt_cold_off !== null) {
      const cleaned = text.replace(/\s+0x[0-9a-f]+$/i, "");
      return `${esc(cleaned)} <span class="asm-tgt-cold-off">→ cold+${fmtHexOff(ins.tgt_cold_off).slice(1)}</span>`;
    }
    return esc(text);
  }

  function blockLinesArray(blk) {
    if (Array.isArray(blk.lines) && blk.lines.length) {
      return blk.lines.map((n) => Number(n)).filter((n) => Number.isFinite(n));
    }
    if (blk.line !== null && blk.line !== undefined && blk.line !== "") {
      const n = Number(blk.line);
      return Number.isFinite(n) ? [n] : [];
    }
    return [];
  }

  function renderBlocksHtml(blocks, sectionPrefix, isColdSection, showAllIr) {
    return blocks
      .map((blk) => {
        const tagNames = (blk.tags || []).map((t) => t.tag);
        const domId = `${sectionPrefix}-blk-${blk.bid}`;
        const offRange = `${fmtHexOff(blk.off_start)}..${fmtHexOff(blk.off_end)}`;
        const depthBadge = blk.loop_depth > 0 ? `<span class="asm-tag">depth ${blk.loop_depth}</span>` : "";
        const blkLines = blockLinesArray(blk);
        const lineLabel =
          blkLines.length > 1
            ? `L${blkLines[0]}–${blkLines[blkLines.length - 1]}`
            : blkLines.length === 1
            ? `L${blkLines[0]}`
            : "";
        const lineBadge = lineLabel
          ? `<span class="asm-tag" title="Python source line(s): ${blkLines.map((l) => "L" + l).join(", ")}">${lineLabel}</span>`
          : "";
        const predsStr = (blk.preds || []).length
          ? `<span class="muted asm-edges">← ${(blk.preds || []).slice(0, 4).map((p) => `<a href="#${esc(sectionPrefix)}-blk-${esc(p)}" class="asm-edge-link" data-jump-bid="${esc(p)}" data-jump-cold="0">${esc(p)}</a>`).join(", ")}</span>`
          : "";
        const succsStr = (blk.succs || []).length
          ? `<span class="muted asm-edges">→ ${(blk.succs || []).slice(0, 4).map((s) => `<a href="#${esc(sectionPrefix)}-blk-${esc(s)}" class="asm-edge-link" data-jump-bid="${esc(s)}" data-jump-cold="${s.startsWith("C") || s.startsWith("Exit") ? "1" : "0"}">${esc(s)}</a>`).join(", ")}</span>`
          : "";

        const chips = (blk.tags || [])
          .map(
            (t) =>
              `<span class="ann-chip ann-${esc(t.kind || "jit")}" title="${esc(t.detail || t.tag)} [${esc(t.source || "derived")}]">${esc(t.tag)}</span>`,
          )
          .join("");

        const ssaList = (blk.ssa_ir && blk.ssa_ir.length) ? blk.ssa_ir : (blk.span_ops || []);
        const hasInlineIr = ssaList.length > 0 || Boolean(blk.rop_op);
        const irOpen = showAllIr && !isColdSection && hasInlineIr;
        const irToggle = hasInlineIr
          ? `<button type="button" class="asm-ir-toggle" data-toggle-ir="${esc(domId)}" aria-expanded="${irOpen ? "true" : "false"}">${irOpen ? "SSA ▾" : "SSA ▸"}</button>`
          : "";

        const irDrawer = hasInlineIr
          ? `<div class="asm-ir-drawer" id="${esc(domId)}-ir" style="display:${irOpen ? "block" : "none"};">
              ${blk.rop_op ? `<div><strong>.rop${blk.rop_pc_start !== null && blk.rop_pc_start !== undefined ? ` w${blk.rop_pc_start}` : ""}:</strong> <code>${esc(blk.rop_op)}</code></div>` : ""}
              ${
                ssaList.length
                  ? `<ul class="asm-ssa-list">${ssaList.slice(0, 48).map((ln) => `<li>${formatSsaHtml(ln)}</li>`).join("")}${ssaList.length > 48 ? `<li class="muted">… +${ssaList.length - 48} more SSA instructions</li>` : ""}</ul>`
                  : ""
              }
            </div>`
          : "";

        const insnsHtml = (blk.insns || [])
          .map((ins) => {
            const clsBadge =
              ins.cls === "guard"
                ? `<span class="asm-cls-dot asm-cls-guard" title="guard branch to cold"></span>`
                : ins.cls === "backedge"
                ? `<span class="asm-cls-dot asm-cls-backedge" title="loop backedge"></span>`
                : ins.cls === "rc_inc" || ins.cls === "rc_dec"
                ? `<span class="asm-cls-dot asm-cls-rc" title="${esc(ins.cls)}"></span>`
                : ins.cls === "counter"
                ? `<span class="asm-cls-dot asm-cls-backedge" title="loop/trace counter"></span>`
                : ins.cls === "frame_st" || ins.cls === "frame_slot_st" || ins.cls === "frame_hdr_st"
                ? `<span class="asm-cls-dot asm-cls-frame" title="${esc(ins.cls.replace(/_/g, " "))}"></span>`
                : ins.cls === "fp_arith" || ins.cls === "fp_cmp"
                ? `<span class="asm-cls-dot asm-cls-fp" title="${esc(ins.cls)}"></span>`
                : ins.cls === "call"
                ? `<span class="asm-cls-dot asm-cls-call" title="call"></span>`
                : "";
            const opStr = ins.op || "";
            const pillCls =
              ins.cls === "guard" || opStr.includes("trace.Guard") || opStr.includes("PollGuard")
                ? "asm-span-op is-guard"
                : ins.cls === "fp_arith" || opStr.includes("Doubles")
                ? "asm-span-op is-fp"
                : "asm-span-op";
            const spanPill = opStr
              ? `<span class="${pillCls}" title="${esc(opStr)}">${esc(opStr)}</span>`
              : "";
            return `<div class="asm-insn-row" data-off="${ins.off}" data-cls="${esc(ins.cls || "other")}" data-op="${esc(opStr)}">
              <span class="asm-addr">${fmtHexOff(ins.off)}</span>
              <span class="asm-insn">${renderInsnTextWithLink(ins, sectionPrefix)}</span>
              ${spanPill}${clsBadge}
            </div>`;
          })
          .join("");

        return `
          <div class="asm-block ${isColdSection ? "asm-block-cold" : ""}" id="${esc(domId)}" data-machine-block="${esc(blk.bid)}" data-block-id="${esc(blk.bid)}" data-section="${isColdSection ? "cold" : "hot"}" data-line="${blk.line ?? ""}" data-lines="${esc(JSON.stringify(blkLines))}" data-loop-depth="${blk.loop_depth || 0}" data-annotation-tags="${esc(JSON.stringify(tagNames))}">
            <div class="asm-bb-hdr" tabindex="0" title="${blkLines.length ? `Click to highlight Python source line L${blkLines[0]}` : `Block ${esc(blk.bid)}`}">
              <div class="asm-bb-title">
                <strong>${esc(blk.bid)}</strong>
                <span class="muted">${offRange} · ${(blk.insns || []).length} insns</span>
                ${lineBadge}${depthBadge}${predsStr}${succsStr}${irToggle}
              </div>
              ${chips ? `<div class="asm-bb-anns">${chips}</div>` : ""}
            </div>
            ${irDrawer}
            <div class="asm-block-insns">${insnsHtml}</div>
          </div>
        `;
      })
      .join("");
  }

  function mountAsmExplorer(container, profile, opts = {}) {
    if (!container) return;
    if (!profile) {
      container.innerHTML = `<div class="box"><p class="muted" style="margin:0;">Compiler capture unavailable.</p></div>`;
      return;
    }

    const cap = profile.capture || {};
    const status = cap.status || "failed";
    const units = profile.units || [];
    const funcs = profile.compiled_functions || [];

    if (status === "no_compiled_units" || !units.length) {
      const msg =
        status === "no_compiled_units"
          ? "Diagnostic run recorded 0 Method-JIT compilations and 0 Trace-JIT roots for this benchmark."
          : status === "failed"
          ? `Diagnostic capture failed: ${cap.error || "unknown error"}`
          : "No compiled units were recovered from live objects for this capture.";
      container.innerHTML = `
        <div class="box">
          <div style="display:flex;justify-content:space-between;align-items:center;gap:0.5rem;flex-wrap:wrap;margin-bottom:0.35rem;">
            <strong>Disassembly &amp; Telemetry</strong>
            <span class="badge">${esc(status.replace(/_/g, " "))}</span>
          </div>
          <p class="muted" style="margin:0 0 0.5rem;font-size:0.86rem;">${esc(msg)}</p>
          ${renderTelemetryPanel(profile)}
          ${renderCompiledFunctionsTable(funcs, units)}
        </div>
      `;
      return;
    }

    let activeUnitIdx = 0;
    if (opts.initialUnit) {
      const foundIdx = units.findIndex((u) => u.unit_id === opts.initialUnit || u.qualname === opts.initialUnit || u.name === opts.initialUnit);
      if (foundIdx >= 0) activeUnitIdx = foundIdx;
    }

    let activeTab = "x86"; // x86 | rop | bc
    let activeLens = ""; // highlight tag, NEVER hides blocks
    let matchEls = [];
    let matchIdx = -1;
    let selectedLine = null;
    let lineMatchEls = [];
    let lineMatchIdx = -1;
    let showOutline = true;
    let showSource = true;
    let showAllIr = false;

    const sectionPrefix = "asmv-" + Math.random().toString(36).slice(2, 7);

    function renderUnit() {
      const u = units[activeUnitIdx];
      const prov = u.provenance || {};
      const hotBlocks = u.hot_blocks || [];
      const coldBlocks = u.cold_blocks || [];
      const pyLines = u.python || [];
      const s = u.summary || {};

      // Build exact count of rendered targets per Python source line for the ACTIVE tab!
      const mappedCountByLine = new Map();
      if (activeTab === "x86") {
        for (const blk of hotBlocks) {
          for (const ln of blockLinesArray(blk)) {
            mappedCountByLine.set(ln, (mappedCountByLine.get(ln) || 0) + 1);
          }
        }
      } else if (activeTab === "rop") {
        for (const r of u.rop || []) {
          if (r.line !== null && r.line !== undefined) {
            const ln = Number(r.line);
            mappedCountByLine.set(ln, (mappedCountByLine.get(ln) || 0) + 1);
          }
        }
      } else {
        for (const b of u.bytecode || []) {
          if (b.line !== null && b.line !== undefined) {
            const ln = Number(b.line);
            mappedCountByLine.set(ln, (mappedCountByLine.get(ln) || 0) + 1);
          }
        }
      }

      const unitOptions = units
        .map((un, i) => {
          const tShort = un.tier === "trace_jit" ? "Trace" : "Method";
          return `<option value="${i}" ${i === activeUnitIdx ? "selected" : ""}>[${tShort}] ${esc(un.qualname)} (${fmtBytes((un.summary || {}).hot_bytes || 0)})</option>`;
        })
        .join("");

      const unitSelectorHtml =
        units.length > 1
          ? `<label class="asm-unit-select-wrap"><span class="muted">Unit:</span><select class="select-input asm-unit-select" title="${esc(u.qualname)}">${unitOptions}</select></label>`
          : `<code class="asm-unit-name">${esc(u.qualname)}</code>`;

      const lensItems = (u.tag_inventory || []).slice(0, 14);
      const lensChips = lensItems
        .map(
          (item) =>
            `<button type="button" class="pill ${activeLens === item.tag ? "active" : ""}" data-lens-tag="${esc(item.tag)}">${esc(item.tag)} (${item.count})</button>`,
        )
        .join("");

      const provBadges = [
        `<span class="badge ${u.tier === "trace_jit" ? "badge-win" : "badge-accent"}">${u.tier === "trace_jit" ? "Trace-JIT" : "Method-JIT"}</span>`,
        `<span class="badge" title="Annotation provenance">${esc((prov.annotation_origin || "").replace(/_/g, " "))}</span>`,
        `<span class="badge" title="Source line attribution">${esc((prov.source_mapping_quality || "none").replace(/_/g, " "))}</span>`,
        prov.completeness && prov.completeness !== "full"
          ? `<span class="badge badge-warn">${esc(prov.completeness.replace(/_/g, " "))}</span>`
          : "",
      ]
        .filter(Boolean)
        .join(" ");

      const outlineHtml = hotBlocks
        .map((b) => {
          const indent = Math.min(3, b.loop_depth || 0) * 10;
          const n = (b.insns || []).length;
          const hasGuard = (b.tags || []).some((t) => t.kind === "guard");
          const hasLoop = b.loop_depth > 0;
          return `<button type="button" class="asm-outline-item ${hasLoop ? "is-loop" : ""}" data-outline-bid="${esc(b.bid)}" style="padding-left:${8 + indent}px;">
            <span class="mono">${esc(b.bid)}</span>
            <span class="muted mono">${n}i${b.line ? ` · L${b.line}` : ""}</span>
            ${hasGuard ? `<span class="asm-outline-dot"></span>` : ""}
          </button>`;
        })
        .join("");

      // Source pane HTML: ONLY lines with >= 1 rendered block/row in active tab are interactive!
      const hasPy = pyLines.length > 0;
      const mappedLineCount = [...mappedCountByLine.values()].filter((c) => c > 0).length;
      const pyHtml = hasPy
        ? pyLines
            .map((ln) => {
              const cnt = mappedCountByLine.get(ln.line) || 0;
              const isMapped = cnt > 0;
              const isSel = selectedLine === ln.line && isMapped;
              const gutterPrefix = activeTab === "x86" ? "B" : activeTab === "rop" ? "r" : "b";
              const gutter = isMapped ? `${gutterPrefix}${cnt}` : "";
              const tip = isMapped
                ? `L${ln.line}: click to jump to ${cnt} matching ${activeTab === "x86" ? "assembly block(s)" : activeTab === "rop" ? ".rop op(s)" : "bytecode op(s)"}`
                : `L${ln.line}: no emitted ${activeTab === "x86" ? "hot assembly blocks" : "ops"} mapped to this line`;
              return `<div class="asm-row ${isMapped ? "is-mapped" : "no-code-line"} ${isSel ? "synced" : ""}" data-py-line="${ln.line}" data-mapped="${isMapped ? "1" : "0"}" title="${esc(tip)}">
                <span class="ln-no">${ln.line}</span>
                <span class="asm-count-gutter">${gutter}</span>
                <span class="ln-txt">${highlightPyLine(ln.text)}</span>
              </div>`;
            })
            .join("")
        : `<p class="muted" style="padding:0.85rem;">Source file unavailable for ${esc(u.filename || u.qualname)}.</p>`;

      const prefixNote =
        prov.omitted_hot_prefix_blocks > 0
          ? `<div class="asm-gap-banner mono">${prov.omitted_hot_prefix_blocks} earlier hot block(s) omitted (contiguous window starts at ${esc(hotBlocks[0]?.bid || "")})</div>`
          : "";
      const suffixNote =
        prov.omitted_hot_suffix_blocks > 0
          ? `<div class="asm-gap-banner mono">${prov.omitted_hot_suffix_blocks} trailing hot block(s) omitted</div>`
          : "";

      const coldSectionHtml = coldBlocks.length
        ? `<details class="asm-cold-section" id="${esc(sectionPrefix)}-cold-details">
            <summary class="mono">Cold section: ${s.cold_blocks_total || coldBlocks.length} blocks, ${fmtBytes(s.cold_bytes || 0)}${prov.omitted_cold_blocks > 0 ? ` (showing first ${coldBlocks.length})` : ""}</summary>
            <div class="asm-return-bar" id="${esc(sectionPrefix)}-return-bar" style="display:none;"></div>
            ${renderBlocksHtml(coldBlocks, sectionPrefix, true, false)}
          </details>`
        : "";

      let mainCodeHtml = "";
      if (activeTab === "x86") {
        mainCodeHtml = prefixNote + renderBlocksHtml(hotBlocks, sectionPrefix, false, showAllIr) + suffixNote + coldSectionHtml;
      } else if (activeTab === "rop") {
        const rops = u.rop || [];
        mainCodeHtml = rops.length
          ? rops
              .map(
                (r) =>
                  `<div class="asm-insn-row" data-line="${r.line ?? ""}"><span class="asm-addr">w${r.pc}</span><span class="asm-insn">${esc(r.op)}</span><span class="muted mono" style="font-size:0.72rem;">${esc(r.status)}</span>${r.line ? `<span class="asm-tag">L${r.line}</span>` : ""}</div>`,
              )
              .join("")
          : `<p class="muted" style="padding:0.85rem;">No Register-IR (.rop) plan records captured.</p>`;
      } else {
        const bcs = u.bytecode || [];
        mainCodeHtml = bcs.length
          ? bcs
              .map(
                (b) =>
                  `<div class="asm-insn-row" data-line="${b.line ?? ""}"><span class="asm-addr">${b.offset}</span><span class="asm-insn">${esc(b.opname)}${b.argrepr ? "  " + esc(b.argrepr) : ""}</span>${b.line ? `<span class="asm-tag">L${b.line}</span>` : ""}</div>`,
              )
              .join("")
          : `<p class="muted" style="padding:0.85rem;">No bytecode instructions captured.</p>`;
      }

      let traceExitInfo = "";
      if (u.tier === "trace_jit" && u.trace_meta) {
        const tm = u.trace_meta;
        const opt = tm.opt_stats || {};
        const optParts = [];
        if (opt.hoisted) optParts.push(`hoisted ${opt.hoisted}`);
        if (opt.cse) optParts.push(`cse ${opt.cse}`);
        if (opt.folds) optParts.push(`folds ${opt.folds}`);
        if (opt.guards) optParts.push(`guards elided ${opt.guards}`);
        if (opt.sunk) optParts.push(`sunk ${opt.sunk}`);
        const inl = (tm.inlined_callees || []).length
          ? ` · inlined: <code>${esc(tm.inlined_callees.join(", "))}</code>`
          : "";
        const optHtml = optParts.length ? ` · opt: ${esc(optParts.join(", "))}` : "";
        traceExitInfo = `<div class="asm-trace-banner mono">Trace root at <code>w${tm.word}</code> (header <code>w${tm.anchor}</code>) · <strong>${Number(tm.iterations || 0).toLocaleString()}</strong> iterations · ${(tm.exits || []).length} exits · ${(tm.sides || []).length} sides${inl}${optHtml}</div>`;
      }

      container.innerHTML = `
        <div class="asm-explorer" tabindex="-1">
          ${renderTelemetryPanel(profile)}

          <div class="asm-unit-bar">
            <div style="display:flex;align-items:center;gap:0.5rem;flex-wrap:wrap;">
              ${unitSelectorHtml}
              ${provBadges}
            </div>
            <div style="display:flex;align-items:center;gap:0.35rem;flex-wrap:wrap;">
              <button type="button" class="pill ${activeTab === "x86" ? "active" : ""}" data-vtab="x86">x86-64</button>
              <button type="button" class="pill ${activeTab === "rop" ? "active" : ""}" data-vtab="rop">Register-IR (${(u.rop || []).length})</button>
              <button type="button" class="pill ${activeTab === "bc" ? "active" : ""}" data-vtab="bc">Bytecode (${(u.bytecode || []).length})</button>
              ${activeTab === "x86" ? `<button type="button" class="copy-btn" data-toggle-all-ir>${showAllIr ? "Collapse SSA" : "Expand SSA"}</button>` : ""}
              <button type="button" class="copy-btn" data-toggle-outline>${showOutline ? "Hide outline" : "Outline"}</button>
              ${hasPy ? `<button type="button" class="copy-btn" data-toggle-source>${showSource ? "Hide source" : "Source"}</button>` : ""}
              <a class="copy-btn" href="/data/asm/${esc(profile.key)}.json" download>JSON</a>
            </div>
          </div>

          <div class="asm-summary-strip mono">${esc(formatSummaryLine(u))}</div>
          ${traceExitInfo}

          ${
            activeTab === "x86"
              ? `<div class="asm-lens-bar">
                  <span class="muted mono" style="font-size:0.72rem;white-space:nowrap;">Highlight (all ${hotBlocks.length} blocks visible):</span>
                  <div class="asm-lens-chips">${lensChips}</div>
                  <div class="asm-lens-nav" data-lens-nav style="display:${activeLens ? "inline-flex" : "none"};">
                    <span class="mono" data-lens-count>0 / 0</span>
                    <button type="button" class="copy-btn" data-lens-prev title="Previous match (N)">↑</button>
                    <button type="button" class="copy-btn" data-lens-next title="Next match (n)">↓</button>
                    <button type="button" class="copy-btn" data-lens-clear>Clear</button>
                  </div>
                </div>`
              : ""
          }

          <div class="asm-v4-grid ${showOutline && activeTab === "x86" ? "has-outline" : ""} ${showSource && hasPy ? "has-source" : ""}">
            ${
              showOutline && activeTab === "x86"
                ? `<aside class="asm-outline-rail" aria-label="CFG block outline">
                    <div class="asm-pane-head"><span>Blocks (${hotBlocks.length})</span></div>
                    <div class="asm-outline-body">${outlineHtml}</div>
                  </aside>`
                : ""
            }
            ${
              showSource && hasPy
                ? `<section class="asm-pane asm-v4-pane">
                    <div class="asm-pane-head">
                      <span>Python source <span class="muted" style="font-weight:400;">(${esc((u.filename || "").split("/").pop() || "")}:${u.first_lineno})</span></span>
                      <span class="muted mono" style="font-size:0.7rem;font-weight:400;">${mappedLineCount} mapped line${mappedLineCount === 1 ? "" : "s"} · click to jump</span>
                    </div>
                    <div class="asm-pane-body" data-source-body>${pyHtml}</div>
                  </section>`
                : ""
            }
            <section class="asm-pane asm-v4-pane">
              <div class="asm-pane-head">
                <span>${activeTab === "x86" ? `x86-64 (${hotBlocks.length} hot blocks, ${(s.hot || {}).insns || 0} insns)` : activeTab === "rop" ? "Register-IR (.rop)" : "CPython Bytecode"}</span>
                <span class="asm-line-nav" data-line-nav style="display:none;">
                  <span data-line-nav-label></span>
                  <button type="button" class="copy-btn" data-line-prev title="Previous block for line">↑</button>
                  <button type="button" class="copy-btn" data-line-next title="Next block for line">↓</button>
                  <button type="button" class="copy-btn" data-line-clear title="Clear line selection">✕</button>
                </span>
                <span class="muted mono" data-selection-reason style="font-size:0.72rem;font-weight:400;">${esc(u.selection_reason || "")}</span>
              </div>
              <div class="asm-pane-body" data-code-body>${mainCodeHtml}</div>
            </section>
          </div>

          ${renderCompiledFunctionsTable(funcs, units)}
        </div>
      `;

      bindEvents();
      if (activeLens && activeTab === "x86") {
        applyHighlightLens(activeLens, false);
      }
      if (selectedLine !== null) {
        applyLineHighlight(selectedLine, false);
      }
    }

    function applyHighlightLens(tag, scrollFirst = true) {
      activeLens = tag || "";
      const codeBody = container.querySelector("[data-code-body]");
      if (!codeBody) return;

      container.querySelectorAll("[data-lens-tag]").forEach((b) => {
        b.classList.toggle("active", b.dataset.lensTag === activeLens);
      });

      const blocks = [...codeBody.querySelectorAll('[data-block-id][data-section="hot"]')];
      matchEls = [];
      for (const el of blocks) {
        let tags = [];
        try {
          tags = JSON.parse(el.dataset.annotationTags || "[]");
        } catch {}
        const hit = Boolean(activeLens) && tags.includes(activeLens);
        el.classList.toggle("annotation-match", hit);
        el.classList.toggle("annotation-dim", Boolean(activeLens) && !hit);
        el.classList.remove("annotation-current");
        if (hit) matchEls.push(el);
      }

      const nav = container.querySelector("[data-lens-nav]");
      const cnt = container.querySelector("[data-lens-count]");
      if (nav) nav.style.display = activeLens ? "inline-flex" : "none";
      if (matchEls.length) {
        matchIdx = 0;
        if (cnt) cnt.textContent = `1 / ${matchEls.length}`;
        matchEls[0].classList.add("annotation-current");
        if (scrollFirst) scrollInsidePane(codeBody, matchEls[0]);
      } else {
        matchIdx = -1;
        if (cnt) cnt.textContent = "0 / 0";
      }
    }

    function stepMatch(delta) {
      if (!matchEls.length) return;
      const codeBody = container.querySelector("[data-code-body]");
      if (matchIdx >= 0 && matchEls[matchIdx]) {
        matchEls[matchIdx].classList.remove("annotation-current");
      }
      matchIdx = (matchIdx + delta + matchEls.length) % matchEls.length;
      const cur = matchEls[matchIdx];
      cur.classList.add("annotation-current");
      const cnt = container.querySelector("[data-lens-count]");
      if (cnt) cnt.textContent = `${matchIdx + 1} / ${matchEls.length}`;
      scrollInsidePane(codeBody, cur);
    }

    function updateLineNavUi() {
      const nav = container.querySelector("[data-line-nav]");
      const lbl = container.querySelector("[data-line-nav-label]");
      const reason = container.querySelector("[data-selection-reason]");
      if (!nav || !lbl) return;
      if (selectedLine !== null && lineMatchEls.length > 0) {
        nav.style.display = "inline-flex";
        lbl.textContent = `Line ${selectedLine} → ${lineMatchIdx + 1} / ${lineMatchEls.length} ${activeTab === "x86" ? "blocks" : "ops"}`;
        if (reason) reason.style.display = "none";
      } else {
        nav.style.display = "none";
        if (reason) reason.style.display = "";
      }
    }

    function stepLineMatch(delta) {
      if (!lineMatchEls.length) return;
      const codeBody = container.querySelector("[data-code-body]");
      if (lineMatchIdx >= 0 && lineMatchEls[lineMatchIdx]) {
        lineMatchEls[lineMatchIdx].classList.remove("line-current");
      }
      lineMatchIdx = (lineMatchIdx + delta + lineMatchEls.length) % lineMatchEls.length;
      const cur = lineMatchEls[lineMatchIdx];
      cur.classList.add("line-current");
      updateLineNavUi();
      scrollInsidePane(codeBody, cur);
    }

    function blockMatchesLine(el, lineNo) {
      if (lineNo === null) return false;
      if (el.dataset.lines) {
        try {
          const arr = JSON.parse(el.dataset.lines);
          if (Array.isArray(arr) && arr.includes(lineNo)) return true;
        } catch {}
      }
      return el.dataset.line !== "" && Number(el.dataset.line) === lineNo;
    }

    function applyLineHighlight(lineNo, scrollFirst = true) {
      selectedLine = lineNo;
      const srcBody = container.querySelector("[data-source-body]");
      const codeBody = container.querySelector("[data-code-body]");
      if (srcBody) {
        srcBody.querySelectorAll("[data-py-line]").forEach((row) => {
          row.classList.toggle("synced", lineNo !== null && Number(row.dataset.pyLine) === lineNo);
        });
      }
      lineMatchEls = [];
      lineMatchIdx = -1;
      if (codeBody) {
        if (activeTab === "x86") {
          codeBody.querySelectorAll("[data-block-id]").forEach((blk) => {
            const isHot = blk.dataset.section !== "cold";
            const hit = isHot && blockMatchesLine(blk, lineNo);
            blk.classList.toggle("line-synced", hit);
            blk.classList.remove("line-current");
            if (hit) lineMatchEls.push(blk);
          });
        } else {
          codeBody.querySelectorAll(".asm-insn-row[data-line]").forEach((row) => {
            const hit = lineNo !== null && row.dataset.line !== "" && Number(row.dataset.line) === lineNo;
            row.classList.toggle("is-flash", hit);
            if (hit) lineMatchEls.push(row);
          });
        }
        if (lineMatchEls.length) {
          lineMatchIdx = 0;
          lineMatchEls[0].classList.add("line-current");
          if (scrollFirst) scrollInsidePane(codeBody, lineMatchEls[0]);
        }
      }
      updateLineNavUi();
    }

    function syncSourceFromBlock(blkEl) {
      const codeBody = container.querySelector("[data-code-body]");
      const srcBody = container.querySelector("[data-source-body]");
      if (codeBody) {
        codeBody.querySelectorAll(".asm-block.is-selected").forEach((el) => el.classList.remove("is-selected"));
        blkEl.classList.add("is-selected");
      }
      let ln = blkEl.dataset.line !== "" ? parseInt(blkEl.dataset.line, 10) : NaN;
      if (!Number.isFinite(ln) && blkEl.dataset.lines) {
        try {
          const arr = JSON.parse(blkEl.dataset.lines);
          if (Array.isArray(arr) && arr.length) ln = Number(arr[0]);
        } catch {}
      }
      if (Number.isFinite(ln) && srcBody) {
        selectedLine = ln;
        let hitRow = null;
        srcBody.querySelectorAll("[data-py-line]").forEach((row) => {
          const hit = Number(row.dataset.pyLine) === ln;
          row.classList.toggle("synced", hit);
          if (hit) hitRow = row;
        });
        if (hitRow) scrollInsidePane(srcBody, hitRow);
      }
    }

    function scrollInsidePane(pane, targetEl) {
      if (!pane || !targetEl) return;
      const paneRect = pane.getBoundingClientRect();
      const targetRect = targetEl.getBoundingClientRect();
      const relTop = targetRect.top - paneRect.top + pane.scrollTop;
      pane.scrollTo({ top: Math.max(0, relTop - 28), behavior: "auto" });
    }

    function jumpToBlock(bid, isCold, fromOff) {
      const codeBody = container.querySelector("[data-code-body]");
      if (!codeBody) return;
      if (isCold) {
        const coldDetails = document.getElementById(`${sectionPrefix}-cold-details`);
        if (coldDetails) coldDetails.open = true;
        if (fromOff !== undefined && fromOff !== null) {
          const retBar = document.getElementById(`${sectionPrefix}-return-bar`);
          if (retBar) {
            retBar.style.display = "flex";
            retBar.innerHTML = `<span class="mono">Jumped from hot <code>${fmtHexOff(fromOff)}</code></span> <button type="button" class="copy-btn" data-return-hot="${fromOff}">← Back to ${fmtHexOff(fromOff)}</button>`;
            const retBtn = retBar.querySelector("[data-return-hot]");
            if (retBtn) {
              retBtn.addEventListener("click", () => {
                const origRow = codeBody.querySelector(`.asm-insn-row[data-off="${fromOff}"]`);
                if (origRow) {
                  scrollInsidePane(codeBody, origRow);
                  origRow.classList.add("is-flash");
                  setTimeout(() => origRow.classList.remove("is-flash"), 1400);
                }
              });
            }
          }
        }
      }
      const target = document.getElementById(`${sectionPrefix}-blk-${bid}`);
      if (target) {
        syncSourceFromBlock(target);
        scrollInsidePane(codeBody, target);
      }
    }

    function bindEvents() {
      const sel = container.querySelector(".asm-unit-select");
      if (sel) {
        sel.addEventListener("change", () => {
          activeUnitIdx = parseInt(sel.value, 10) || 0;
          activeLens = "";
          selectedLine = null;
          renderUnit();
        });
      }

      container.querySelectorAll("[data-select-unit]").forEach((btn) => {
        btn.addEventListener("click", () => {
          const idx = units.findIndex((u) => u.unit_id === btn.dataset.selectUnit);
          if (idx >= 0) {
            activeUnitIdx = idx;
            activeLens = "";
            selectedLine = null;
            renderUnit();
          }
        });
      });

      container.querySelectorAll("[data-vtab]").forEach((btn) => {
        btn.addEventListener("click", () => {
          activeTab = btn.dataset.vtab;
          selectedLine = null;
          renderUnit();
        });
      });

      const allIrBtn = container.querySelector("[data-toggle-all-ir]");
      if (allIrBtn) {
        allIrBtn.addEventListener("click", () => {
          showAllIr = !showAllIr;
          renderUnit();
        });
      }

      const outBtn = container.querySelector("[data-toggle-outline]");
      if (outBtn) {
        outBtn.addEventListener("click", () => {
          showOutline = !showOutline;
          renderUnit();
        });
      }

      const srcBtn = container.querySelector("[data-toggle-source]");
      if (srcBtn) {
        srcBtn.addEventListener("click", () => {
          showSource = !showSource;
          renderUnit();
        });
      }

      // Highlight lens chips (NEVER hides blocks!)
      container.querySelectorAll("[data-lens-tag]").forEach((btn) => {
        btn.addEventListener("click", () => {
          const tag = btn.dataset.lensTag;
          applyHighlightLens(activeLens === tag ? "" : tag, true);
        });
      });

      const prevBtn = container.querySelector("[data-lens-prev]");
      const nextBtn = container.querySelector("[data-lens-next]");
      const clrBtn = container.querySelector("[data-lens-clear]");
      if (prevBtn) prevBtn.addEventListener("click", () => stepMatch(-1));
      if (nextBtn) nextBtn.addEventListener("click", () => stepMatch(1));
      if (clrBtn) clrBtn.addEventListener("click", () => applyHighlightLens("", false));

      const linePrev = container.querySelector("[data-line-prev]");
      const lineNext = container.querySelector("[data-line-next]");
      const lineClear = container.querySelector("[data-line-clear]");
      if (linePrev) linePrev.addEventListener("click", () => stepLineMatch(-1));
      if (lineNext) lineNext.addEventListener("click", () => stepLineMatch(1));
      if (lineClear) lineClear.addEventListener("click", () => applyLineHighlight(null, false));

      const expEl = container.querySelector(".asm-explorer");
      if (expEl) {
        expEl.addEventListener("keydown", (e) => {
          if (e.target && (e.target.tagName === "INPUT" || e.target.tagName === "SELECT")) return;
          if (e.key === "n") {
            e.preventDefault();
            if (matchEls.length) stepMatch(1);
            else if (lineMatchEls.length) stepLineMatch(1);
          } else if (e.key === "N") {
            e.preventDefault();
            if (matchEls.length) stepMatch(-1);
            else if (lineMatchEls.length) stepLineMatch(-1);
          }
        });
      }

      container.querySelectorAll("[data-outline-bid]").forEach((btn) => {
        btn.addEventListener("click", () => jumpToBlock(btn.dataset.outlineBid, false, null));
      });

      container.querySelectorAll("[data-jump-bid]").forEach((a) => {
        a.addEventListener("click", (e) => {
          e.preventDefault();
          e.stopPropagation();
          const bid = a.dataset.jumpBid;
          const isCold = a.dataset.jumpCold === "1";
          const fromOff = a.dataset.fromOff !== undefined ? parseInt(a.dataset.fromOff, 10) : null;
          jumpToBlock(bid, isCold, fromOff);
        });
      });

      container.querySelectorAll("[data-toggle-ir]").forEach((btn) => {
        btn.addEventListener("click", (e) => {
          e.stopPropagation();
          const drawer = document.getElementById(`${btn.dataset.toggleIr}-ir`);
          if (!drawer) return;
          const open = drawer.style.display === "none";
          drawer.style.display = open ? "block" : "none";
          btn.setAttribute("aria-expanded", open ? "true" : "false");
          btn.textContent = open ? "SSA ▾" : "SSA ▸";
        });
      });

      // Bidirectional sync: clicking an assembly block header highlights & scrolls its source line
      container.querySelectorAll(".asm-bb-hdr").forEach((hdr) => {
        hdr.addEventListener("click", (e) => {
          if (e.target && e.target.closest("a, button")) return;
          const blk = hdr.closest("[data-block-id]");
          if (blk) syncSourceFromBlock(blk);
        });
      });

      // Python source line click -> ONLY for mapped lines (data-mapped="1")!
      container.querySelectorAll('[data-py-line][data-mapped="1"]').forEach((row) => {
        row.addEventListener("click", () => {
          const ln = parseInt(row.dataset.pyLine, 10);
          applyLineHighlight(selectedLine === ln ? null : ln, true);
        });
      });
    }

    renderUnit();
  }

  return {
    mountAsmExplorer,
    renderTelemetryPanel,
  };
})();
