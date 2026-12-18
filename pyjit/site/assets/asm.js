(async function () {
  const { loadJson, loadLatestData, syncChromeMeta, renderAnnotationChips, esc, fmtBytes, highlightPyLine } = window.PyJIT;

  const PREFERRED_ORDER = [
    // Selected Compute Kernels (5)
    "numpy_seam_carving",
    "bytecode_vm_and_expr_eval",
    "raytrace_spheres_vec3",
    "astar_grid_pathfinding",
    "fixed_key_dict_marshal",
    // pyperformance Highlights (7)
    "spectral_norm",
    "crypto_pyaes",
    "nbody",
    "float",
    "richards",
    "bpe_tokeniser",
    "unpack_sequence",
  ];

  let dumps = null;
  let availableKeys = [];
  let activeKernel = "numpy_seam_carving";
  let activeStage = "x86"; // x86 | ssa | rop | bc | split
  let scope = "loop"; // loop | full
  let activeAnnTag = "all";
  let selectedLine = null;
  let zoomToLine = false;

  function readHash() {
    const raw = (window.location.hash || "").replace(/^#/, "");
    const [k, linePart] = raw.split("/");
    if (k && (!availableKeys.length || availableKeys.includes(k))) {
      activeKernel = k;
    }
    if (linePart && /^L\d+$/i.test(linePart)) {
      selectedLine = parseInt(linePart.slice(1), 10);
    }
  }

  function getOrderedKeys() {
    const keys = Object.keys(dumps || {});
    const ordered = PREFERRED_ORDER.filter((k) => keys.includes(k));
    for (const k of keys) {
      if (!ordered.includes(k)) ordered.push(k);
    }
    return ordered;
  }

  const SHORT_TAB_BASES = {
    numpy_seam_carving: "Seam Carving",
    bytecode_vm_and_expr_eval: "Bytecode VM",
    raytrace_spheres_vec3: "Raytracer Vec3",
    astar_grid_pathfinding: "A* Pathfinding",
    fixed_key_dict_marshal: "Fixed-Key Dict",
    spectral_norm: "spectral_norm · Trace",
    crypto_pyaes: "crypto_pyaes",
    nbody: "nbody",
    float: "float",
    richards: "richards",
    bpe_tokeniser: "bpe_tokeniser",
    unpack_sequence: "unpack_sequence",
  };

  let speedupByName = {};

  function getTabLabel(k, d) {
    const base = SHORT_TAB_BASES[k] || d.label;
    const sp = speedupByName[k];
    if (typeof sp === "number" && Number.isFinite(sp)) {
      const digits = sp >= 10 ? 1 : sp < 1 ? 2 : 2;
      return `${base} (${sp.toFixed(digits)}×)`;
    }
    return base;
  }

  function renderTabs() {
    const container = document.getElementById("kernel-tabs");
    const pyperfKeys = availableKeys.filter((k) => dumps[k].suite === "pyperformance");
    const showcaseKeys = availableKeys.filter((k) => dumps[k].suite !== "pyperformance");

    const renderGroup = (title, keys) => {
      if (!keys.length) return "";
      const btns = keys
        .map((k) => {
          const d = dumps[k];
          const label = getTabLabel(k, d);
          return `<button type="button" class="tab-btn ${k === activeKernel ? "active" : ""}" role="tab" aria-selected="${k === activeKernel ? "true" : "false"}" data-kernel="${esc(k)}" title="${esc(d.label)}">${esc(label)}</button>`;
        })
        .join("");
      return `<div class="asm-picker-group"><span class="asm-picker-label">${esc(title)}</span><div class="asm-picker-btns">${btns}</div></div>`;
    };

    container.innerHTML =
      renderGroup(`Compute Kernels (${showcaseKeys.length})`, showcaseKeys) +
      renderGroup(`pyperformance (${pyperfKeys.length})`, pyperfKeys);

    container.querySelectorAll("[data-kernel]").forEach((btn) => {
      btn.addEventListener("click", () => {
        activeKernel = btn.dataset.kernel;
        selectedLine = null;
        zoomToLine = false;
        activeAnnTag = "all";
        scope = "loop";
        history.replaceState(null, "", `#${activeKernel}`);
        renderAll();
      });
    });
  }

  function renderMeta(d) {
    const st = d.stats || {};
    const hl = d.hot_loop || {};
    const fnDisp = d.inlined_function ? `${d.function}() + inlined ${d.inlined_function}()` : `${d.function}()`;
    const annSrcBadge =
      d.annotation_source === "native_jit"
        ? `<span class="badge badge-win">Native JIT block annotations</span>`
        : `<span class="badge">IR/CFG structural block annotations</span>`;
    const x86SrcNote =
      d.x86_source === "trace_jit"
        ? `<span class="badge badge-win">Trace-JIT native x86-64</span>`
        : d.x86_source === "method_jit_host"
        ? `<span class="badge badge-warn" title="Trace-JIT IR shown in SSA/Trace IR tab; host Method-JIT code shown in x86-64 tab until trace_unit_bytes is active">Host Method-JIT x86-64 · Trace IR in IR tab</span>`
        : "";

    document.getElementById("kernel-meta").innerHTML = `
      <div style="display:flex;justify-content:space-between;align-items:flex-start;gap:0.65rem;flex-wrap:wrap;">
        <div style="min-width:0;">
          <div style="display:flex;align-items:center;gap:0.4rem;flex-wrap:wrap;">
            <strong style="font-size:1rem;">${esc(d.label)}</strong>
            <code>${esc(fnDisp)}</code>
            <span class="badge ${d.mode === "trace" ? "badge-win" : "badge-accent"}">${esc(d.tier)}</span>
            ${annSrcBadge}
            ${x86SrcNote}
          </div>
          <div class="mono muted" style="font-size:0.76rem;margin-top:0.2rem;">
            lowered=<strong>${esc(st.lowered)}</strong> ·
            blocks=<strong>${st.blocks_total}</strong> (${st.blocks_hot} hot / ${st.blocks_cold} cold) ·
            hot=<strong>${fmtBytes(st.hot_bytes)}</strong> · cold=${fmtBytes(st.cold_bytes)} ·
            x86-64=<strong>${st.x86_total_insns}</strong> insns
          </div>
          <div style="font-size:0.8rem;margin-top:0.18rem;">
            <strong>${esc(hl.title || "Hot loop")}</strong> (L${hl.lines ? `${hl.lines[0]}–${hl.lines[1]}` : "all"}) ·
            <span class="muted">${esc(d.trace_status)}</span>
            ${d.trace_meta && d.trace_meta.opt ? ` · <span class="mono muted" style="font-size:0.72rem;">opt: ${esc(d.trace_meta.opt)}</span>` : ""}
          </div>
        </div>
        <div style="display:flex;gap:0.4rem;flex-wrap:wrap;">
          <a class="badge badge-accent" href="/benchmarks/${esc(activeKernel)}">Timings &amp; Telemetry →</a>
        </div>
      </div>
    `;
  }

  function updateProvenanceBar(d) {
    const provText = document.getElementById("asm-prov-text");
    const zoomBtn = document.getElementById("btn-zoom-line");
    const clearBtn = document.getElementById("btn-clear-sel");
    const loopBtn = document.getElementById("btn-scope-loop");
    const fullBtn = document.getElementById("btn-scope-full");

    loopBtn.classList.toggle("active", scope === "loop");
    fullBtn.classList.toggle("active", scope === "full");
    fullBtn.textContent = `Full Function (${d.stats.x86_total_insns} insns)`;

    if (selectedLine === null) {
      provText.innerHTML = `Click any Python line with a <code>●n</code> count to highlight and scroll to its lowered <code>.rop</code>, SSA/Trace IR, and annotated x86-64 blocks.`;
      zoomBtn.disabled = true;
      zoomBtn.textContent = "Zoom to line";
      clearBtn.style.display = "none";
      return;
    }

    const pyLine = d.python.find((l) => l.line === selectedLine);
    const ropMatches = d.rop.filter((r) => r.line === selectedLine);
    const ssaMatches = d.ssa_blocks.filter((b) => b.line === selectedLine);
    const x86Blocks = d.x86_blocks || [];
    let x86InsnCnt = 0;
    for (const bb of x86Blocks) {
      for (const ins of bb.insns || []) {
        if (ins.line === selectedLine) x86InsnCnt++;
      }
    }
    const bcMatches = d.bytecode.filter((b) => b.line === selectedLine);

    clearBtn.style.display = "inline-block";
    if (!ropMatches.length && !bcMatches.length && !ssaMatches.length && !x86InsnCnt) {
      provText.innerHTML = `<strong>L${selectedLine}</strong>: no executable code generated (annotation, docstring, comment, or signature).`;
      zoomBtn.disabled = true;
      zoomToLine = false;
      zoomBtn.textContent = "Zoom to line";
      return;
    }

    const ropSpan = ropMatches.length
      ? ropMatches.length === 1
        ? `w${ropMatches[0].pc}`
        : `w${ropMatches[0].pc}..w${ropMatches[ropMatches.length - 1].pc}`
      : "—";
    const ssaSpan = ssaMatches.length ? ssaMatches.map((b) => b.id).slice(0, 4).join(", ") : "—";

    provText.innerHTML =
      `<strong>L${selectedLine}</strong> (${pyLine ? esc(pyLine.func) : ""}) → ` +
      `<code>${bcMatches.length}</code> bytecode → ` +
      `<code>${ropMatches.length}</code> .rop (<code>${esc(ropSpan)}</code>) → ` +
      `<code>${ssaMatches.length}</code> ${d.mode === "trace" ? "trace" : "SSA"} blocks (<code>${esc(ssaSpan)}</code>) → ` +
      `<code>${x86InsnCnt}</code> x86-64 insns`;
    zoomBtn.disabled = false;
    zoomBtn.textContent = zoomToLine ? "Show full slice" : "Zoom to line";
  }

  function renderPythonPane(d) {
    const lines = scope === "loop" ? d.python.filter((l) => l.in_hot_loop) : d.python;
    document.getElementById("pane-py-meta").textContent = `(${lines.length} of ${d.python.length} lines)`;

    const pyEl = document.getElementById("pane-py");
    pyEl.innerHTML = lines
      .map((ln) => {
        const hasCode = (ln.rop_ids && ln.rop_ids.length > 0) || ln.x86_count > 0;
        const isSel = selectedLine === ln.line;
        const cls = [
          "asm-row",
          ln.in_hot_loop ? "hot-loop-line" : "",
          hasCode ? "" : "no-code-line",
          isSel ? "synced" : "",
        ]
          .filter(Boolean)
          .join(" ");
        const gutter = ln.rop_ids && ln.rop_ids.length ? `●${ln.rop_ids.length}` : "";
        const title = hasCode
          ? `L${ln.line}: ${ln.rop_ids.length} .rop ops, ${ln.ssa_ids.length} IR blocks, ${ln.x86_count} x86-64 insns`
          : `L${ln.line}: no executable code generated`;
        return `<div class="${cls}" data-py-line="${ln.line}" title="${esc(title)}">
          <span class="ln-no">${ln.line}</span>
          <span class="asm-count-gutter">${gutter}</span>
          <span class="ln-txt">${highlightPyLine(ln.text)}</span>
        </div>`;
      })
      .join("");

    pyEl.querySelectorAll("[data-py-line]").forEach((row) => {
      row.addEventListener("click", () => {
        const ln = parseInt(row.dataset.pyLine, 10);
        if (selectedLine === ln) {
          selectedLine = null;
          zoomToLine = false;
        } else {
          selectedLine = ln;
        }
        renderAll(true);
      });
    });
  }

  function getVisibleX86Blocks(d) {
    let bbs = d.x86_blocks || [];
    if (scope === "loop") {
      bbs = bbs.filter((b) => b.in_hot_loop);
    }
    if (zoomToLine && selectedLine !== null) {
      bbs = bbs.filter((b) => (b.insns || []).some((ins) => ins.line === selectedLine));
    }
    return bbs;
  }

  function getVisibleSsaBlocks(d) {
    let bbs = scope === "loop" ? d.ssa_blocks.filter((b) => b.in_hot_loop) : d.ssa_blocks;
    if (zoomToLine && selectedLine !== null) {
      bbs = bbs.filter((b) => b.line === selectedLine);
    }
    return bbs;
  }

  function renderBlockAnnotationBar(d, blocks) {
    const bar = document.getElementById("block-ann-bar");
    if (activeStage !== "x86" && activeStage !== "ssa" && activeStage !== "split") {
      bar.style.display = "none";
      return;
    }
    bar.style.display = "flex";

    // Count real JIT block annotations present in the visible blocks
    const tagCounts = new Map();
    for (const blk of blocks) {
      for (const ann of blk.annotations || []) {
        // Normalize trailing count like "bounds guard (3)" -> "bounds guard" for clean filter grouping
        const normTag = ann.tag.replace(/\s*\(\d+\)$/, "");
        tagCounts.set(normTag, (tagCounts.get(normTag) || 0) + 1);
      }
    }

    if (activeAnnTag !== "all" && !tagCounts.has(activeAnnTag)) {
      activeAnnTag = "all";
    }

    const sortedTags = [...tagCounts.entries()].sort((a, b) => b[1] - a[1]).slice(0, 8);
    const pills = [
      `<button type="button" class="pill ${activeAnnTag === "all" ? "active" : ""}" data-ann-filter="all">All blocks (${blocks.length})</button>`,
      ...sortedTags.map(
        ([tag, cnt]) =>
          `<button type="button" class="pill ${activeAnnTag === tag ? "active" : ""}" data-ann-filter="${esc(tag)}">${esc(tag)} (${cnt})</button>`,
      ),
    ];

    bar.innerHTML = `<span class="muted mono" style="font-size:0.72rem;white-space:nowrap;">Block annotations:</span>${pills.join("")}`;
    bar.querySelectorAll("[data-ann-filter]").forEach((btn) => {
      btn.addEventListener("click", () => {
        activeAnnTag = btn.dataset.annFilter;
        renderRightPane(d, false);
      });
    });
  }

  function blockMatchesAnnFilter(blk) {
    if (activeAnnTag === "all") return true;
    return (blk.annotations || []).some((a) => a.tag.replace(/\s*\(\d+\)$/, "") === activeAnnTag);
  }

  function renderX86BlocksHtml(d, blocks) {
    const filtered = blocks.filter(blockMatchesAnnFilter);
    if (!filtered.length) {
      return `<p class="muted" style="padding:0.9rem;">No x86-64 basic blocks match the active block annotation or line filter.</p>`;
    }
    return filtered
      .map((bb) => {
        const isSelBlock = selectedLine !== null && (bb.insns || []).some((ins) => ins.line === selectedLine);
        const offRange = `+0x${bb.start_off.toString(16).padStart(4, "0")}..+0x${bb.end_off.toString(16).padStart(4, "0")}`;
        const lineBadge = bb.line !== null ? `<span class="asm-tag">L${bb.line}</span>` : "";
        const annChips = renderAnnotationChips(bb.annotations);
        const insnsToShow =
          zoomToLine && selectedLine !== null
            ? (bb.insns || []).filter((ins) => ins.line === selectedLine)
            : bb.insns || [];

        const rowsHtml = insnsToShow
          .map((ins) => {
            const isSel = selectedLine !== null && ins.line === selectedLine;
            const offHex = `+0x${ins.off.toString(16).padStart(4, "0")}`;
            const lineTag = ins.line !== null && ins.line !== bb.line ? `<span class="asm-tag">L${ins.line}</span>` : "";
            const marker = ins.is_backedge
              ? `<span class="asm-tag" style="color:var(--accent);">backedge</span>`
              : ins.is_deopt
              ? `<span class="asm-tag" style="color:var(--asm-deopt);">→ cold</span>`
              : ins.is_call
              ? `<span class="asm-tag" style="color:var(--asm-call);">call</span>`
              : "";
            return `<div class="asm-row ${isSel ? "synced" : ""}" data-line="${ins.line ?? ""}" title="${esc(ins.addr)} | bytes: ${esc(ins.bytes)}">
              <span class="asm-addr">${offHex}</span>
              <span class="asm-insn">${esc(ins.insn)}</span>
              ${marker}${lineTag}
            </div>`;
          })
          .join("");

        return `
          <div class="asm-bb-hdr ${isSelBlock ? "synced" : ""}" data-line="${bb.line ?? ""}">
            <div class="asm-bb-title">
              <strong>${esc(bb.id)}</strong>
              <span class="muted">${offRange} · ${bb.nins} insns</span>
              ${lineBadge}
            </div>
            ${annChips ? `<div class="asm-bb-anns">${annChips}</div>` : ""}
          </div>
          ${rowsHtml}
        `;
      })
      .join("");
  }

  function renderRopHtml(d) {
    const loopSet = new Set(d.python.filter((l) => l.in_hot_loop).map((l) => l.line));
    let list = scope === "loop" ? d.rop.filter((r) => loopSet.has(r.line)) : d.rop;
    if (zoomToLine && selectedLine !== null) {
      list = list.filter((r) => r.line === selectedLine);
    }
    if (!list.length) {
      return `<p class="muted" style="padding:0.9rem;">No Register-IR (.rop) words for this selection.</p>`;
    }
    return list
      .map((op) => {
        const isSel = selectedLine !== null && op.line === selectedLine;
        const lineTag = op.line !== null ? `<span class="asm-tag">L${op.line}</span>` : "";
        const statusCls = op.status === "compiled" ? "" : "style='color:var(--warn);'";
        return `<div class="asm-row ${isSel ? "synced" : ""}" data-line="${op.line ?? ""}">
          <span class="asm-addr">w${op.pc}</span>
          <span class="asm-insn">${esc(op.op)}</span>
          <span class="muted" ${statusCls}>${esc(op.status)}</span>
          ${lineTag}
        </div>`;
      })
      .join("");
  }

  function renderSsaHtml(d, blocks) {
    const filtered = blocks.filter(blockMatchesAnnFilter);
    if (!filtered.length) {
      return `<p class="muted" style="padding:0.9rem;">No anchored ${d.mode === "trace" ? "Trace-JIT" : "SSA"} IR blocks match this selection.</p>`;
    }
    return filtered
      .map((blk) => {
        const isSel = selectedLine !== null && blk.line === selectedLine;
        const wTag = blk.word !== null ? ` [w${blk.word} ${blk.rop_op}]` : "";
        const lTag = blk.line !== null ? `L${blk.line}` : "unanchored";
        const annChips = renderAnnotationChips(blk.annotations);
        const insnHtml = blk.insns
          .slice(0, 36)
          .map((ins) => `<div class="asm-row ${isSel ? "synced" : ""}" data-line="${blk.line ?? ""}"><span class="asm-insn">  ${esc(ins)}</span></div>`)
          .join("");
        const more = blk.insns.length > 36 ? `<div class="asm-row muted">  … ${blk.insns.length - 36} more ops in ${esc(blk.id)} …</div>` : "";
        return `
          <div class="ssa-block-hdr ${isSel ? "synced" : ""}" data-line="${blk.line ?? ""}">
            <div class="asm-bb-title">
              <strong>${esc(blk.id)}${esc(wTag)}</strong>
              <span class="muted">(${blk.nins} ops, ${blk.guards} guards → ${esc(blk.term)})</span>
              <span class="asm-tag">${esc(lTag)}</span>
            </div>
            ${annChips ? `<div class="asm-bb-anns">${annChips}</div>` : ""}
          </div>
          ${insnHtml}${more}
        `;
      })
      .join("");
  }

  function renderBytecodeHtml(d) {
    const loopSet = new Set(d.python.filter((l) => l.in_hot_loop).map((l) => l.line));
    let list = scope === "loop" ? d.bytecode.filter((b) => loopSet.has(b.line)) : d.bytecode;
    if (zoomToLine && selectedLine !== null) {
      list = list.filter((b) => b.line === selectedLine);
    }
    if (!list.length) {
      return `<p class="muted" style="padding:0.9rem;">No CPython bytecode instructions for this selection.</p>`;
    }
    return list
      .map((ins) => {
        const isSel = selectedLine !== null && ins.line === selectedLine;
        return `<div class="asm-row ${isSel ? "synced" : ""}" data-line="${ins.line ?? ""}">
          <span class="asm-addr">${ins.offset}</span>
          <span class="asm-insn">${esc(ins.opname)}${ins.argrepr ? "  " + esc(ins.argrepr) : ""}</span>
          <span class="asm-tag">L${ins.line ?? "?"}</span>
        </div>`;
      })
      .join("");
  }

  function scrollFirstMatchInside(container) {
    if (!container || selectedLine === null) return;
    const match = container.querySelector(".synced");
    if (!match) return;
    const targetTop = match.offsetTop - Math.floor(container.clientHeight * 0.25);
    container.scrollTop = Math.max(0, targetTop);
  }

  function bindReverseClicks(container) {
    container.querySelectorAll("[data-line]").forEach((el) => {
      el.addEventListener("click", () => {
        const raw = el.getAttribute("data-line");
        if (!raw) return;
        const ln = parseInt(raw, 10);
        if (!Number.isNaN(ln)) {
          selectedLine = selectedLine === ln ? null : ln;
          if (selectedLine === null) zoomToLine = false;
          renderAll(true);
        }
      });
    });
  }

  function renderRightPane(d, shouldScroll = false) {
    const x86Blocks = getVisibleX86Blocks(d);
    const ssaBlocks = getVisibleSsaBlocks(d);

    renderBlockAnnotationBar(d, activeStage === "ssa" ? ssaBlocks : x86Blocks);

    const contentEl = document.getElementById("pane-right-content");
    const metaEl = document.getElementById("pane-right-meta");

    document.querySelectorAll("#right-stage-tabs [data-stage]").forEach((btn) => {
      btn.classList.toggle("active", btn.dataset.stage === activeStage);
    });

    if (activeStage === "split") {
      contentEl.className = "asm-split";
      contentEl.innerHTML = `
        <div class="asm-pane-body" id="split-rop">${renderRopHtml(d)}</div>
        <div class="asm-pane-body" id="split-x86">${renderX86BlocksHtml(d, x86Blocks)}</div>
      `;
      metaEl.textContent = `.rop + ${x86Blocks.length} x86-64 BBs`;
      const sRop = document.getElementById("split-rop");
      const sX86 = document.getElementById("split-x86");
      bindReverseClicks(sRop);
      bindReverseClicks(sX86);
      if (shouldScroll) {
        scrollFirstMatchInside(sRop);
        scrollFirstMatchInside(sX86);
      }
      return;
    }

    contentEl.className = "asm-pane-body";
    if (activeStage === "x86") {
      const shownInsns = x86Blocks.filter(blockMatchesAnnFilter).reduce((acc, b) => acc + b.nins, 0);
      contentEl.innerHTML = renderX86BlocksHtml(d, x86Blocks);
      metaEl.textContent = `${x86Blocks.filter(blockMatchesAnnFilter).length} BBs · ${shownInsns} / ${d.stats.x86_total_insns} insns`;
    } else if (activeStage === "ssa") {
      contentEl.innerHTML = renderSsaHtml(d, ssaBlocks);
      metaEl.textContent = `${ssaBlocks.filter(blockMatchesAnnFilter).length} / ${d.ssa_blocks.length} ${d.mode === "trace" ? "trace" : "hot SSA"} blocks`;
    } else if (activeStage === "rop") {
      contentEl.innerHTML = renderRopHtml(d);
      metaEl.textContent = `${d.rop.length} .rop words`;
    } else {
      contentEl.innerHTML = renderBytecodeHtml(d);
      metaEl.textContent = `${d.bytecode.length} bytecode ops`;
    }

    bindReverseClicks(contentEl);
    if (shouldScroll) {
      scrollFirstMatchInside(contentEl);
    }
  }

  function renderAll(shouldScroll = false) {
    const d = dumps[activeKernel];
    if (!d) return;
    renderTabs();
    renderMeta(d);
    updateProvenanceBar(d);
    renderPythonPane(d);
    renderRightPane(d, shouldScroll);
  }

  document.querySelectorAll("#right-stage-tabs [data-stage]").forEach((btn) => {
    btn.addEventListener("click", () => {
      activeStage = btn.dataset.stage;
      activeAnnTag = "all";
      renderRightPane(dumps[activeKernel], true);
    });
  });

  document.getElementById("btn-scope-loop").addEventListener("click", () => {
    scope = "loop";
    renderAll(false);
  });
  document.getElementById("btn-scope-full").addEventListener("click", () => {
    scope = "full";
    renderAll(false);
  });
  document.getElementById("btn-zoom-line").addEventListener("click", () => {
    zoomToLine = !zoomToLine;
    renderAll(true);
  });
  document.getElementById("btn-clear-sel").addEventListener("click", () => {
    selectedLine = null;
    zoomToLine = false;
    renderAll(false);
  });

  window.addEventListener("hashchange", () => {
    readHash();
    renderAll(true);
  });

  try {
    const [asmData, iterData] = await Promise.all([
      loadJson("/data/asm_dumps.json"),
      loadLatestData().catch(() => null),
    ]);
    dumps = asmData;
    availableKeys = getOrderedKeys();
    readHash();
    if (!dumps[activeKernel] && availableKeys.length) {
      activeKernel = availableKeys[0];
    }
    if (iterData && iterData.suites) {
      for (const r of iterData.suites.showcase?.rows || []) {
        if (typeof r.speedup_trace_on === "number") speedupByName[r.name] = r.speedup_trace_on;
      }
      for (const r of iterData.suites.pyperformance?.rows || []) {
        if (typeof r.speedup === "number") speedupByName[r.name] = r.speedup;
      }
    }
    if (iterData && iterData.meta) {
      syncChromeMeta(iterData.meta);
    }
    renderAll(selectedLine !== null);
  } catch (err) {
    document.getElementById("kernel-meta").innerHTML =
      `<div class="box box-warn">Error loading compiler dumps: ${esc(err.message)}</div>`;
  }
})();
