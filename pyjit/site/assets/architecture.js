(function () {
  const { esc, loadLatestData, syncChromeMeta } = window.PyJIT;

  // Exact bit layout constants from Include/pytypedefs.h & Include/internal/pycore_pyvalue.h
  const PTR_LIMIT = 1n << 48n;
  const INDEX_BASE = 1n << 48n;
  const DOUBLE_OFFSET = 1n << 49n;
  const INT_BASE = 0xfff8000000000000n;
  const INT51_MASK = (1n << 51n) - 1n;
  const INT51_MIN = -(1n << 50n);
  const INT51_MAX = (1n << 50n) - 1n;
  const MAX_U64 = (1n << 64n) - 1n;

  function encodeInt51(nBig) {
    if (nBig < INT51_MIN || nBig > INT51_MAX) {
      throw new Error(
        `Integer ${nBig} exceeds signed int51 range [${INT51_MIN}, ${INT51_MAX}] — promoted to heap PyLongObject*`,
      );
    }
    return INT_BASE | (nBig & INT51_MASK);
  }

  function encodeFloat64(num) {
    if (Number.isNaN(num)) {
      throw new Error(
        "NaN is never inline: computed NaN (PyValue_FromDouble) returns immortal _PyFloat_NaN[sign] | 1; stored NaN (PyValue_FromStoredDouble) boxes a fresh PyFloatObject* to preserve payload.",
      );
    }
    const buf = new ArrayBuffer(8);
    const dv = new DataView(buf);
    dv.setFloat64(0, num, false);
    const ieeeBits = dv.getBigUint64(0, false);
    return ieeeBits + DOUBLE_OFFSET;
  }

  function decodePyValue(bits) {
    const hex = "0x" + bits.toString(16).padStart(16, "0");

    if (bits === 0n) {
      return {
        kind: "PyValue_NULL",
        hex,
        valueStr: "unbound / empty slot",
        rc: "none",
        asmSeq: "test rax, rax",
        rule: "All-zero word represents an empty slot. PyValue_IsObjectOrNull() accepts 0 or any valid object pointer.",
        brackets: [{ label: "zero (64b)", span: 64, cls: "b-zero" }],
        classifyBit: () => "b-zero",
      };
    }

    if (bits >= INT_BASE) {
      let signed = bits & INT51_MASK;
      if (signed >= 1n << 50n) signed -= 1n << 51n;
      return {
        kind: "Inline int51",
        hex,
        valueStr: signed.toString(),
        rc: "inline (no heap alloc, no refcount)",
        asmSeq: "shl rax, 13 ; add rax, rdx ; jo slow_path ; sar rax, 13",
        rule: "Top 13 bits all 1s (0xFFF8 << 48); low 51 bits store two's-complement signed integer. Overflow exits to heap PyLong slow path.",
        brackets: [
          { label: "int51 tag 0x1FFF (13b)", span: 13, cls: "b-tag" },
          { label: "signed int51 payload (51b)", span: 51, cls: "b-pay" },
        ],
        classifyBit: (idx) => (idx >= 51 ? "b-tag" : "b-pay"),
      };
    }

    if (bits >= DOUBLE_OFFSET) {
      const ieee = bits - DOUBLE_OFFSET;
      const buf = new ArrayBuffer(8);
      const dv = new DataView(buf);
      dv.setBigUint64(0, ieee, false);
      const val = dv.getFloat64(0, false);
      if (Number.isNaN(val)) {
        return {
          kind: "Unused NaN image",
          hex,
          valueStr: `unused (unbiased IEEE 0x${ieee.toString(16).padStart(16, "0")} is NaN)`,
          rc: "invalid language value",
          asmSeq: "PyValue_IsLanguageValue() == 0",
          rule: "Biased NaN bit patterns are never valid inline floats; computed NaNs use immortal _PyFloat_NaN[sign] | 1.",
          brackets: [{ label: "unused NaN image (64b)", span: 64, cls: "b-rc" }],
          classifyBit: () => "b-rc",
        };
      }
      const sign = Number((ieee >> 63n) & 1n);
      const exp = Number((ieee >> 52n) & 0x7ffn);
      const frac = (ieee & ((1n << 52n) - 1n)).toString(16).padStart(13, "0");
      const valStr = Object.is(val, -0) ? "-0.0" : String(val);
      return {
        kind: "Inline float64",
        hex,
        valueStr: `${valStr} (IEEE: s=${sign}, exp=${exp - 1023}, frac=0x${frac})`,
        rc: "inline (no heap alloc, no refcount)",
        asmSeq: "movabs r11, 1<<49 ; sub rax, r11 ; movq xmm0, rax",
        rule: `Stored as ieee_bits + 2^49 (0x${ieee.toString(16).padStart(16, "0")} + 0x0002000000000000). Disjoint from pointers (< 2^48) and int51 (>= 0xFFF8<<48).`,
        brackets: [
          { label: "biased sign+exp (12b)", span: 12, cls: "b-tag" },
          { label: "IEEE-754 mantissa (52b)", span: 52, cls: "b-pay" },
        ],
        classifyBit: (idx) => (idx >= 52 ? "b-tag" : "b-pay"),
      };
    }

    if (bits >= INDEX_BASE) {
      const idxVal = bits - INDEX_BASE;
      return {
        kind: "Internal int48 index",
        hex,
        valueStr: idxVal.toString(),
        rc: "internal only (never exposed to Python)",
        asmSeq: "sub rax, 1<<48",
        rule: "[2^48, 2^49) holds internal int48 indices for virtual iterator cursors (FOR_ITER) and saved lasti during exception unwinding.",
        brackets: [
          { label: "0x0001 tag (16b)", span: 16, cls: "b-tag" },
          { label: "int48 index (48b)", span: 48, cls: "b-pay" },
        ],
        classifyBit: (idx) => (idx >= 48 ? "b-tag" : "b-pay"),
      };
    }

    // Pointer space: bits < 2^48
    if (bits <= 3n) {
      return {
        kind: "Invalid sentinel (1..3)",
        hex,
        valueStr: `invalid word ${bits}`,
        rc: "never produced",
        asmSeq: "PyValue_IsObject() == 0",
        rule: "Words 1, 2, and 3 are invalid sentinels; PyValue_IsObject() requires bits > 2 && bits < 2^48 && (bits & 2) == 0.",
        brackets: [{ label: "invalid low sentinel (64b)", span: 64, cls: "b-rc" }],
        classifyBit: (idx) => (idx <= 1 ? "b-rc" : "b-zero"),
      };
    }

    const isInvalidBit = (bits & 2n) === 2n;
    const isImmortal = (bits & 1n) === 1n;
    const ptr = bits & ~3n;
    const ptrHex = "0x" + ptr.toString(16).padStart(12, "0");

    if (isInvalidBit) {
      return {
        kind: "Debug-wrapped pointer (bit 1 = 1)",
        hex,
        valueStr: `${ptrHex} | TAG_INVALID`,
        rc: "non-language internal pointer",
        asmSeq: "test al, 2",
        rule: "Bit 1 (_PyValue_TAG_INVALID) excludes a language object and marks PyValue_Wrap() pointers in debug builds.",
        brackets: [
          { label: "0x0000 (16b)", span: 16, cls: "b-zero" },
          { label: "46-bit aligned addr", span: 46, cls: "b-pay" },
          { label: "b1:0", span: 2, cls: "b-rc" },
        ],
        classifyBit: (idx) => (idx >= 48 ? "b-zero" : idx <= 1 ? "b-rc" : "b-pay"),
      };
    }

    return {
      kind: isImmortal ? "Immortal PyObject* (bit 0 = 1)" : "Mortal PyObject* (bit 0 = 0)",
      hex,
      valueStr: ptrHex,
      rc: isImmortal
        ? "bit 0 = 1: immortal (no refcount; DUP/CLOSE are no-ops)"
        : "bit 0 = 0: mortal refcounted (borrows preserve owner's exact bits)",
      asmSeq: isImmortal
        ? "and rax, -2  ; clear bit 0 -> PyObject*"
        : "mov rdi, rax ; bit 0 == 0 -> PyObject* directly",
      rule: "Bit 0 (_PyValue_TAG_REFCNT) marks immortal (1) vs mortal refcounted (0) objects — NOT owned vs borrowed. Borrows keep the owner's exact bits.",
      brackets: [
        { label: "0x0000 (16b)", span: 16, cls: "b-zero" },
        { label: "46-bit aligned PyObject* address", span: 46, cls: "b-pay" },
        { label: "immortal/refcounted", span: 2, cls: "b-rc" },
      ],
      classifyBit: (idx) => (idx >= 48 ? "b-zero" : idx <= 1 ? "b-rc" : "b-pay"),
    };
  }

  function showError(msg) {
    const errEl = document.getElementById("pv-error");
    errEl.textContent = msg;
    errEl.style.display = "block";
    document.querySelectorAll("#pv-presets [data-preset]").forEach((b) => b.classList.remove("active"));
  }

  function clearError() {
    const errEl = document.getElementById("pv-error");
    errEl.textContent = "";
    errEl.style.display = "none";
  }

  function renderBits(bits) {
    clearError();
    const info = decodePyValue(bits);

    // Proportional field brackets
    document.getElementById("pv-brackets").innerHTML = info.brackets
      .map(
        (b) =>
          `<div class="pv-bracket ${b.cls}" style="flex:${b.span} 0 0%;">${esc(b.label)}</div>`,
      )
      .join("");

    // Single horizontal row of 16 nibbles (64 bits, MSB 63 -> LSB 0)
    let nibblesHtml = "";
    for (let nib = 15; nib >= 0; nib--) {
      const nibVal = Number((bits >> BigInt(nib * 4)) & 0xfn);
      let bitsHtml = "";
      for (let sub = 3; sub >= 0; sub--) {
        const idx = nib * 4 + sub;
        const bit = Number((bits >> BigInt(idx)) & 1n);
        const cls = info.classifyBit(idx);
        bitsHtml += `<span class="pv-bit ${cls}" title="bit ${idx} = ${bit}">${bit}</span>`;
      }
      const rangeTitle = `bits ${nib * 4 + 3}..${nib * 4}`;
      nibblesHtml += `<div class="pv-nibble" title="${rangeTitle}">
        <div class="pv-nibble-bits">${bitsHtml}</div>
        <div class="pv-nibble-hex">${nibVal.toString(16).toUpperCase()}</div>
      </div>`;
    }
    document.getElementById("pv-nibbles").innerHTML = nibblesHtml;

    document.getElementById("pv-readout").innerHTML = `
      <div class="break-any">
        <strong>${esc(info.kind)}</strong> · <code class="mono">${esc(info.hex)}</code> ·
        <span class="mono" style="color:var(--win);">${esc(info.valueStr)}</span>
        <div class="muted" style="font-size:0.78rem;margin-top:0.15rem;">${esc(info.rc)} — ${esc(info.rule)}</div>
      </div>
      <div class="mono muted" style="font-size:0.74rem;white-space:nowrap;"><code>${esc(info.asmSeq)}</code></div>
    `;
  }

  const PRESETS = {
    int42: () => {
      document.getElementById("pv-custom-input").value = "42";
      renderBits(encodeInt51(42n));
    },
    intneg: () => {
      document.getElementById("pv-custom-input").value = "-1";
      renderBits(encodeInt51(-1n));
    },
    floatpi: () => {
      document.getElementById("pv-custom-input").value = "3.141592653589793";
      renderBits(encodeFloat64(Math.PI));
    },
    floatneg0: () => {
      document.getElementById("pv-custom-input").value = "-0.0";
      renderBits(encodeFloat64(-0.0));
    },
    // Synthetic aligned example addresses: bit 0 = 0 (mortal refcounted), bit 0 = 1 (immortal)
    mortal: () => {
      document.getElementById("pv-custom-input").value = "0x000055a2c4018b40";
      renderBits(0x000055a2c4018b40n);
    },
    immortal: () => {
      document.getElementById("pv-custom-input").value = "0x000055a2c0481021";
      renderBits(0x000055a2c0481021n);
    },
    index: () => {
      document.getElementById("pv-custom-input").value = "0x0001000000000007";
      renderBits(INDEX_BASE + 7n);
    },
    null: () => {
      document.getElementById("pv-custom-input").value = "0x0000000000000000";
      renderBits(0n);
    },
  };

  function handleCustomDecode() {
    const raw = document.getElementById("pv-custom-input").value.trim();
    if (!raw) {
      showError("Enter an integer (e.g. 42), a float (e.g. 3.14 or -0.0), or a 64-bit hex word (0x...).");
      return;
    }
    document.querySelectorAll("#pv-presets [data-preset]").forEach((b) => b.classList.remove("active"));
    try {
      if (/^0x[0-9a-fA-F_]+$/.test(raw)) {
        const bits = BigInt(raw.replace(/_/g, ""));
        if (bits < 0n || bits > MAX_U64) throw new Error("Hex word must fit in unsigned 64 bits.");
        renderBits(bits);
        return;
      }
      if (/^[+-]?\d+$/.test(raw)) {
        renderBits(encodeInt51(BigInt(raw)));
        return;
      }
      if (/^[+-]?(\d+\.\d*|\.\d+|\d+[eE][+-]?\d+|\d+\.\d*[eE][+-]?\d+|inf|infinity|nan)$/i.test(raw)) {
        const low = raw.toLowerCase();
        if (low.includes("nan")) {
          encodeFloat64(NaN);
          return;
        }
        const f = low === "inf" || low === "+inf" || low === "infinity" || low === "+infinity"
          ? Infinity
          : low === "-inf" || low === "-infinity"
          ? -Infinity
          : Number(raw);
        renderBits(encodeFloat64(f));
        return;
      }
      throw new Error(`Unrecognized syntax "${raw}". Enter an integer, float, or 0x hex word.`);
    } catch (err) {
      showError(err.message);
    }
  }

  document.querySelectorAll("#pv-presets [data-preset]").forEach((btn) => {
    btn.addEventListener("click", () => {
      document.querySelectorAll("#pv-presets [data-preset]").forEach((b) => b.classList.toggle("active", b === btn));
      PRESETS[btn.dataset.preset]();
    });
  });

  document.getElementById("pv-decode-btn").addEventListener("click", handleCustomDecode);
  document.getElementById("pv-custom-input").addEventListener("keydown", (e) => {
    if (e.key === "Enter") handleCustomDecode();
  });

  // Sync iter pill, footer, and live Iter metrics from latest.json (zero hardcoded stale numbers!)
  loadLatestData()
    .then((d) => {
      if (!d) return;
      if (d.meta) syncChromeMeta(d.meta);
      const { fmtX } = window.PyJIT;
      const s = d.suites || {};
      const ppRows = (s.pyperformance && s.pyperformance.rows) || [];
      const a16Rows = (s.apps16 && s.apps16.rows) || [];
      const scRows = (s.showcase && s.showcase.rows) || [];
      const r8 = s.real8 || {};
      const byName = (arr, n) => arr.find((r) => r.name === n);

      const lead = document.getElementById("arch-lead");
      if (lead && d.meta) {
        lead.innerHTML = `How PyJIT executes Python on Linux <code>x86_64</code>. Numbers below come from <code>${esc(d.meta.iter_tag)}</code> (<code>${esc(String(d.meta.commit || "").slice(0, 11))}</code>).`;
      }

      const startup = byName(ppRows, "python_startup");
      const startupNoSite = byName(ppRows, "python_startup_no_site");
      const seam = byName(scRows, "numpy_seam_carving");
      const flt = byName(ppRows, "float");
      const nbody = byName(ppRows, "nbody");
      const astar = byName(scRows, "astar_grid_pathfinding");
      const fk = byName(scRows, "fixed_key_dict_marshal");
      const spec = byName(ppRows, "spectral_norm");
      const b2to3 = byName(ppRows, "2to3");
      const unpack = byName(ppRows, "unpack_sequence");
      const sympySum = byName(ppRows, "sympy_sum");

      const tiersEl = document.getElementById("arch-tiers-table");
      if (tiersEl) {
        tiersEl.innerHTML = `
          <table class="data-table" style="font-size:0.83rem;">
            <thead>
              <tr><th>Tier</th><th>Flag</th><th>What Runs</th><th>Measured Effects (${esc(d.meta.iter_tag)})</th><th>Known Costs</th></tr>
            </thead>
            <tbody>
              <tr>
                <td><strong>Register Interpreter</strong></td>
                <td class="mono"><code>JIT=off</code></td>
                <td>64-bit <code>.rop</code> dispatch over unboxed <code>PyValue</code> slots + feedback ICs.</td>
                <td>Avoids scalar heap allocation before any JIT compile runs.</td>
                <td>Cold startup: <a href="/benchmarks/python_startup?suite=pyperformance"><code>python_startup</code></a> <strong class="speedup-neg">${fmtX(startup?.speedup)}</strong>, <code>no_site</code> <strong class="speedup-neg">${fmtX(startupNoSite?.speedup)}</strong> (0 JIT compiles).</td>
              </tr>
              <tr>
                <td><strong>Tier-2 Method-JIT</strong></td>
                <td class="mono"><code>JIT=on, TRACE=off</code></td>
                <td>Per-function SSA compiler with LICM, RC elision, PEA, linear-scan RA, hot/cold split.</td>
                <td><a href="/benchmarks/numpy_seam_carving?suite=showcase#asm"><code>numpy_seam_carving</code></a> <strong class="speedup-pos">${fmtX(seam?.speedup_trace_on)}</strong>, <a href="/benchmarks/float?suite=pyperformance#asm"><code>float</code></a> <strong class="speedup-pos">${fmtX(flt?.speedup)}</strong>, <a href="/benchmarks/nbody?suite=pyperformance#asm"><code>nbody</code></a> <strong class="speedup-pos">${fmtX(nbody?.speedup)}</strong>, <a href="/benchmarks/astar_grid_pathfinding?suite=showcase#asm"><code>astar</code></a> <strong class="speedup-pos">${fmtX(astar?.speedup_trace_on)}</strong>, <a href="/benchmarks/unpack_sequence?suite=pyperformance#asm"><code>unpack_sequence</code></a> <strong class="speedup-pos">${fmtX(unpack?.speedup)}</strong>.</td>
                <td>Compile storms on broad call graphs: <a href="/benchmarks/2to3?suite=pyperformance#asm"><code>2to3</code></a> <strong class="speedup-neg">${fmtX(b2to3?.speedup)}</strong>, <a href="/benchmarks/sympy_sum?suite=pyperformance#asm"><code>sympy_sum</code></a> <strong class="speedup-neg">${fmtX(sympySum?.speedup)}</strong>.</td>
              </tr>
              <tr>
                <td><strong>Trace-JIT</strong></td>
                <td class="mono"><code>PYTHON_TRACE=on</code></td>
                <td>Linear loop recorder with callee inlining, side-traces, and W^X OSR entry.</td>
                <td>Large gains where inlining applies: <a href="/benchmarks/spectral_norm?suite=pyperformance#asm"><code>spectral_norm</code></a> <strong class="speedup-pos">${fmtX(spec?.speedup)}</strong> (<code>eval_A</code> inlined).</td>
                <td>Small whole-suite delta across Apps-16, Real-8, and Showcase (table below).</td>
              </tr>
            </tbody>
          </table>
        `;
      }

      const traceEl = document.getElementById("arch-trace-table");
      if (traceEl && s.apps16 && s.real8 && s.showcase) {
        const mako = byName(a16Rows, "mako");
        const tomli = byName(a16Rows, "tomli_loads");
        const deltaStr = (a, b) => {
          if (!a || !b) return "—";
          const pct = (a / b - 1) * 100;
          return `${pct >= 0 ? "+" : ""}${pct.toFixed(2)}%`;
        };
        const rows = [
          ["Apps-16 (16 medians)", s.apps16.geomean_vs_main_bolt_off, s.apps16.geomean_vs_main_bolt],
          ["Real-8 (8 apps)", s.real8.geomean_trace_off, s.real8.geomean_trace_on],
          ["Showcase (5 kernels)", s.showcase.geomean_trace_off, s.showcase.geomean_trace_on],
          ["mako (Apps-16)", mako?.speedup_vs_main_bolt_off, mako?.speedup_vs_main_bolt],
          ["tomli_loads (Apps-16)", tomli?.speedup_vs_main_bolt_off, tomli?.speedup_vs_main_bolt],
        ];
        traceEl.innerHTML = `
          <table class="data-table" style="font-size:0.8rem;">
            <thead><tr><th>Workload (${esc(d.meta.iter_tag)})</th><th class="num">Method (−Tr)</th><th class="num">+Trace (+Tr)</th><th class="num">Delta</th></tr></thead>
            <tbody>
              ${rows.map(([lbl, off, on]) => `<tr><td>${esc(lbl)}</td><td class="num">${fmtX(off, 3)}</td><td class="num">${fmtX(on, 3)}</td><td class="num">${esc(deltaStr(on, off))}</td></tr>`).join("")}
            </tbody>
          </table>
        `;
      }

      const memEl = document.getElementById("arch-memory-block");
      const mem = (d.methodology && d.methodology.memory_summary) || {};
      if (memEl && fk) {
        memEl.innerHTML = `
          <ul class="ref-list">
            <li><strong>Peak RSS:</strong> +${Number(mem.real8_min_delta_mb || 0).toFixed(0)} to +${Number(mem.real8_max_delta_mb || 0).toFixed(0)} MiB on ${mem.real8_higher_count}/${mem.real8_total} Real-8 apps; +${Number(mem.showcase_pos_min_mb || 0).toFixed(0)} to +${Number(mem.showcase_pos_max_mb || 0).toFixed(0)} MiB on ${mem.showcase_higher_count}/${mem.showcase_total} showcase kernels.</li>
            <li><strong>Fixed-key dict savings:</strong> <a href="/benchmarks/fixed_key_dict_marshal?suite=showcase#asm"><code>fixed_key_dict_marshal</code></a> drops from ${Number(fk.cpython_rss_mb).toFixed(1)} to ${Number(fk.pyjit_rss_mb).toFixed(1)} MiB (${Number(fk.rss_delta_mb).toFixed(1)} MiB) at ${fmtX(fk.speedup_trace_on)}.</li>
            <li><strong>Real-8 Python vs native split:</strong> ${r8.pure_python_stage_count} Python stages average <strong>${fmtX(r8.pure_python_geomean_trace_on)}</strong>; end-to-end geomean is <strong>${fmtX(r8.geomean_trace_on)}</strong> across C/Rust-heavy stages.</li>
          </ul>
        `;
      }
    })
    .catch(() => {});

  PRESETS.int42();
})();
