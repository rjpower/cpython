window.PyJIT = (function () {
  const cache = new Map();

  async function loadJson(url) {
    if (cache.has(url)) return cache.get(url);
    const p = fetch(url).then((r) => {
      if (!r.ok) throw new Error(`HTTP ${r.status} fetching ${url}`);
      return r.json();
    });
    cache.set(url, p);
    p.catch(() => cache.delete(url));
    return p;
  }

  async function loadLatestData() {
    return loadJson("/data/latest.json");
  }

  function benchmarkKey(suite, name) {
    return `${suite}__${name}`;
  }

  function benchmarkUrl(suite, name, section = "") {
    const query = new URLSearchParams({ suite });
    const path = `/benchmarks/${encodeURIComponent(name)}`;
    return `${path}?${query}${section ? `#${section}` : ""}`;
  }

  function syncChromeMeta(meta) {
    if (!meta) return;
    const iterNum = meta.iteration ?? "";
    const commit = String(meta.commit || "");
    const shortCommit = commit.slice(0, 8);
    const pill = document.getElementById("iter-pill") || document.querySelector(".iter-pill");
    if (pill && iterNum) {
      pill.textContent = `iter${iterNum} · ${shortCommit}`;
      pill.title = `Iter ${iterNum} commit ${commit}`;
    }
    document.querySelectorAll("[data-footer-meta]").forEach((el) => {
      el.innerHTML = `PyJIT 3.16 · Iter ${esc(iterNum)} (<code>${esc(commit)}</code>) · Linux x86-64`;
    });
    document.querySelectorAll("[data-build-subline]").forEach((el) => {
      el.innerHTML = `CPython 3.16 fork: NaN-boxed <code>PyValue</code>, register interpreter, method and trace JITs. Build <code>iter${esc(iterNum)}</code> · <code>${esc(commit)}</code>.`;
    });
  }

  function esc(s) {
    return String(s ?? "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function fmtX(v, d = 2) {
    if (v === null || v === undefined || Number.isNaN(Number(v))) return "—";
    return `${Number(v).toFixed(d)}×`;
  }

  function pickTimeUnit(seconds) {
    const a = Math.abs(Number(seconds));
    if (!Number.isFinite(a) || a === 0) return { scale: 1e3, unit: "ms", digits: 2 };
    if (a < 1e-6) return { scale: 1e9, unit: "ns", digits: 1 };
    if (a < 1e-3) return { scale: 1e6, unit: "µs", digits: a < 1e-5 ? 2 : 1 };
    if (a < 1.0) return { scale: 1e3, unit: "ms", digits: a >= 0.01 ? 1 : 2 };
    return { scale: 1, unit: "s", digits: 2 };
  }

  function fmtTime(seconds, forcedUnit = null) {
    if (seconds === null || seconds === undefined || Number.isNaN(Number(seconds))) return "—";
    const s = Number(seconds);
    const u = forcedUnit || pickTimeUnit(s);
    return `${(s * u.scale).toFixed(u.digits)} ${u.unit}`;
  }

  function fmtTimeWithSd(meanS, sdS) {
    if (meanS === null || meanS === undefined || Number.isNaN(Number(meanS))) return "—";
    const u = pickTimeUnit(meanS);
    const base = `${(Number(meanS) * u.scale).toFixed(u.digits)} ${u.unit}`;
    if (sdS === null || sdS === undefined || Number.isNaN(Number(sdS))) return base;
    return `${base} ± ${(Number(sdS) * u.scale).toFixed(u.digits)} ${u.unit}`;
  }

  function fmtElapsedDelta(speedup) {
    if (!speedup || Number.isNaN(Number(speedup)) || Number(speedup) <= 0) return "—";
    const pct = (1 / Number(speedup) - 1) * 100;
    const sign = pct > 0 ? "+" : "";
    return `${sign}${pct.toFixed(1)}% time`;
  }

  function fmtBytes(n) {
    if (n === null || n === undefined || Number.isNaN(Number(n))) return "—";
    const v = Number(n);
    if (v >= 1024 * 1024) return `${(v / (1024 * 1024)).toFixed(2)} MiB`;
    if (v >= 1024) return `${(v / 1024).toFixed(1)} KiB`;
    return `${v} B`;
  }

  function speedupClass(v) {
    if (v === null || v === undefined || Number.isNaN(Number(v))) return "speedup-flat";
    if (v >= 1.02) return "speedup-pos";
    if (v <= 0.98) return "speedup-neg";
    return "speedup-flat";
  }

  const PY_KW = new Set([
    "def", "class", "return", "for", "in", "while", "if", "elif", "else",
    "import", "from", "as", "try", "except", "finally", "with", "yield",
    "pass", "break", "continue", "and", "or", "not", "is", "None", "True",
    "False", "lambda", "raise", "assert", "del", "global", "nonlocal", "async", "await",
  ]);

  function highlightPyLine(raw) {
    let out = "";
    let i = 0;
    const n = raw.length;
    while (i < n) {
      const ch = raw[i];
      if (ch === "#") {
        out += `<span class="tok-cmt">${esc(raw.slice(i))}</span>`;
        break;
      }
      if (ch === '"' || ch === "'") {
        const q = ch;
        let j = i + 1;
        while (j < n && raw[j] !== q) {
          if (raw[j] === "\\") j++;
          j++;
        }
        j = Math.min(n, j + 1);
        out += `<span class="tok-str">${esc(raw.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      if (/[0-9]/.test(ch) && (i === 0 || !/[A-Za-z0-9_]/.test(raw[i - 1]))) {
        let j = i;
        while (j < n && /[0-9a-fA-FxXoObB._eE+-]/.test(raw[j])) j++;
        out += `<span class="tok-num">${esc(raw.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      if (/[A-Za-z_]/.test(ch)) {
        let j = i;
        while (j < n && /[A-Za-z0-9_]/.test(raw[j])) j++;
        const word = raw.slice(i, j);
        if (PY_KW.has(word)) {
          out += `<span class="tok-kw">${esc(word)}</span>`;
        } else if (raw[j] === "(") {
          out += `<span class="tok-fn">${esc(word)}</span>`;
        } else {
          out += esc(word);
        }
        i = j;
        continue;
      }
      out += esc(ch);
      i++;
    }
    return out;
  }

  function renderCodeBlock(code, startLine = 1) {
    const lines = String(code || "").split("\n");
    return `<div class="code-view">${lines
      .map(
        (ln, idx) =>
          `<div class="code-line"><span class="ln-no">${startLine + idx}</span><span class="ln-txt">${highlightPyLine(ln)}</span></div>`,
      )
      .join("")}</div>`;
  }

  /**
   * Unified 4-lane aligned log2 speedup chart across all suites,
   * grouped honestly by baseline (NO combined geomean across baselines).
   * Every single benchmark dot links to /benchmarks/<name>?suite=<suite>.
   */
  function renderSuiteLanes(container, suites, opts = {}) {
    if (!container || !suites) return;
    const { showControls = true, highlightSuite = null } = opts;

    const pp = suites.pyperformance;
    const a16 = suites.apps16;
    const r8 = suites.real8;
    const sc = suites.showcase;

    const lanes = [
      {
        group: pp.baseline_group || `vs ${pp.baseline_label || "frozen CPython 3.16 main-bolt"}`,
        id: "pyperformance",
        label: `pyperformance (${pp.completed})`,
        sub: pp.baseline_date ? `baseline ${pp.baseline_date}` : (pp.baseline_short || "baseline"),
        geomean: pp.geomean,
        height: 82,
        shape: "circle",
        muted: false,
        rows: (pp.rows || []).map((r) => ({
          key: r.key || benchmarkKey("pyperformance", r.name),
          suite: "pyperformance",
          name: r.name,
          label: r.name,
          ratio: Number(r.ratio ?? r.speedup),
          baseline_s: r.baseline_s ?? r.main_bolt_s,
          pyjit_s: r.pyjit_s ?? r.pyjit_bolt_on_s,
          pyjit_sd_s: r.pyjit_sd_s ?? r.pyjit_bolt_on_stdev_s,
          has_asm: Boolean(r.has_asm),
          asm_units: r.asm_units || 0,
          profiled: Boolean(r.profiled),
          category: r.category || "",
          url: r.url || benchmarkUrl("pyperformance", r.name),
        })),
      },
      {
        group: a16.baseline_group || `vs ${a16.baseline_label || "frozen CPython 3.16 main-bolt"}`,
        id: "apps16",
        label: `Apps-16 (${a16.count})`,
        sub: "Iter 20 baseline · 13 overlap",
        geomean: a16.geomean_vs_main_bolt,
        height: 44,
        shape: "diamond",
        muted: false,
        rows: (a16.rows || []).map((r) => ({
          key: r.key || benchmarkKey("apps16", r.name),
          suite: "apps16",
          name: r.name,
          label: r.name,
          ratio: Number(r.ratio ?? r.speedup_vs_main_bolt),
          baseline_s: r.baseline_s ?? r.main_bolt_s,
          pyjit_s: r.pyjit_s ?? r.pyjit_bolt_on_s,
          pyjit_sd_s: null,
          has_asm: Boolean(r.has_asm),
          asm_units: r.asm_units || 0,
          profiled: Boolean(r.profiled),
          category: "",
          url: r.url || benchmarkUrl("apps16", r.name),
        })),
      },
      {
        group: r8.baseline_group || `vs ${r8.baseline_label || "baseline"}`,
        id: "real8",
        label: `Real-8 (${r8.count})`,
        sub: "containerized apps",
        geomean: r8.geomean_trace_on,
        height: 48,
        shape: "square",
        muted: false,
        rows: (r8.rows || []).map((r) => ({
          key: r.key || benchmarkKey("real8", r.name),
          suite: "real8",
          name: r.name,
          label: r.label || r.name,
          ratio: Number(r.ratio ?? r.speedup_trace_on),
          baseline_s: r.baseline_s ?? r.cpython_s,
          pyjit_s: r.pyjit_s ?? r.pyjit_on_s,
          pyjit_sd_s: null,
          has_asm: Boolean(r.has_asm),
          asm_units: r.asm_units || 0,
          profiled: Boolean(r.profiled),
          category: "",
          url: r.url || benchmarkUrl("real8", r.name),
        })),
      },
      {
        group: sc.baseline_group || `vs ${sc.baseline_label || "baseline"}`,
        id: "showcase",
        label: `Showcase (${sc.count})`,
        sub: "selected loops, not representative",
        geomean: sc.geomean_trace_on,
        height: 48,
        shape: "triangle",
        muted: true,
        rows: (sc.rows || []).map((r) => ({
          key: r.key || benchmarkKey("showcase", r.name),
          suite: "showcase",
          name: r.name,
          label: r.label || r.name,
          ratio: Number(r.ratio ?? r.speedup_trace_on),
          baseline_s: r.baseline_s ?? r.cpython_s,
          pyjit_s: r.pyjit_s ?? r.pyjit_on_s,
          pyjit_sd_s: null,
          has_asm: Boolean(r.has_asm),
          asm_units: r.asm_units || 0,
          profiled: Boolean(r.profiled),
          category: r.category || "",
          url: r.url || benchmarkUrl("showcase", r.name),
        })),
      },
    ];

    const state = { filter: "all", q: "" };

    const width = 960;
    const padL = 178;
    const padR = 68;
    const plotW = width - padL - padR;
    const minLog = Math.log2(0.125);
    const maxLog = Math.log2(32);
    const xOf = (v) => padL + ((Math.log2(Math.max(0.125, Math.min(32, v))) - minLog) / (maxLog - minLog)) * plotW;

    // Layout lanes vertically with explicit baseline group headers
    let curY = 22;
    let lastGroup = null;
    const layoutLanes = [];
    const groupHeaders = [];
    for (const lane of lanes) {
      if (lane.group !== lastGroup) {
        if (lastGroup !== null) curY += 10;
        groupHeaders.push({ y: curY + 11, text: lane.group });
        curY += 20;
        lastGroup = lane.group;
      }
      layoutLanes.push({ ...lane, y0: curY, midY: curY + lane.height / 2 });
      curY += lane.height + 6;
    }
    const axisY = curY + 4;
    const totalH = axisY + 26;

    const ticks = [0.125, 0.25, 0.5, 1, 2, 4, 8, 16, 32];
    const gridSvg = ticks
      .map((t) => {
        const x = xOf(t);
        const isOne = t === 1;
        return `<line x1="${x.toFixed(1)}" y1="18" x2="${x.toFixed(1)}" y2="${axisY}" stroke="${isOne ? "var(--border-strong)" : "var(--border)"}" stroke-dasharray="${isOne ? "4,2" : "2,4"}" stroke-width="${isOne ? "1.4" : "1"}" />
          <text x="${x.toFixed(1)}" y="${axisY + 14}" text-anchor="middle" fill="${isOne ? "var(--text)" : "var(--text-muted)"}" font-family="var(--mono)" font-size="10" font-weight="${isOne ? "600" : "400"}">${t}×</text>`;
      })
      .join("");

    const groupSvg = groupHeaders
      .map(
        (g) =>
          `<text x="6" y="${g.y}" fill="var(--text-muted)" font-family="var(--sans)" font-size="10.5" font-weight="600">${esc(g.text)}</text>
           <line x1="6" y1="${g.y + 4}" x2="${width - 6}" y2="${g.y + 4}" stroke="var(--border)" stroke-width="0.8" />`,
      )
      .join("");

    const rowMap = new Map();

    function shapeMarkup(shape, x, y, r, fill, hasAsm, muted) {
      const op = muted ? "0.78" : "0.9";
      const ring = hasAsm ? `<circle cx="${x.toFixed(1)}" cy="${y.toFixed(1)}" r="${(r + 2.1).toFixed(1)}" fill="none" stroke="${fill}" stroke-width="0.8" opacity="0.45" />` : "";
      let body = "";
      if (shape === "diamond") {
        const d = r + 1.1;
        body = `<polygon points="${x.toFixed(1)},${(y - d).toFixed(1)} ${(x + d).toFixed(1)},${y.toFixed(1)} ${x.toFixed(1)},${(y + d).toFixed(1)} ${(x - d).toFixed(1)},${y.toFixed(1)}" fill="${fill}" opacity="${op}" />`;
      } else if (shape === "square") {
        const s = r * 1.85;
        body = `<rect x="${(x - s / 2).toFixed(1)}" y="${(y - s / 2).toFixed(1)}" width="${s.toFixed(1)}" height="${s.toFixed(1)}" rx="1" fill="${fill}" opacity="${op}" />`;
      } else if (shape === "triangle") {
        const h = r + 1.5;
        body = `<polygon points="${x.toFixed(1)},${(y - h).toFixed(1)} ${(x + h).toFixed(1)},${(y + h * 0.85).toFixed(1)} ${(x - h).toFixed(1)},${(y + h * 0.85).toFixed(1)}" fill="${fill}" opacity="${op}" />`;
      } else {
        body = `<circle cx="${x.toFixed(1)}" cy="${y.toFixed(1)}" r="${r}" fill="${fill}" opacity="${op}" />`;
      }
      return `${ring}${body}<circle cx="${x.toFixed(1)}" cy="${y.toFixed(1)}" r="8" fill="transparent" />`;
    }

    const lanesSvg = layoutLanes
      .map((lane) => {
        const sorted = [...lane.rows].sort((a, b) => a.ratio - b.ratio);
        const placed = [];
        const rDot = lane.id === "pyperformance" ? 3.5 : 4.2;
        const minDist = rDot * 2.25;
        const maxOffset = lane.height / 2 - 8;

        for (const r of sorted) {
          const x = xOf(r.ratio);
          let bestY = lane.midY;
          for (let step = 0; step < 30; step++) {
            const dy = step === 0 ? 0 : (step % 2 === 1 ? 1 : -1) * Math.ceil(step / 2) * (rDot * 1.45);
            const candY = lane.midY + dy;
            if (Math.abs(candY - lane.midY) > maxOffset) continue;
            let collides = false;
            for (let k = placed.length - 1; k >= 0; k--) {
              const p = placed[k];
              if (x - p.x > minDist) break;
              if (Math.hypot(x - p.x, candY - p.y) < minDist) {
                collides = true;
                break;
              }
            }
            if (!collides) {
              bestY = candY;
              break;
            }
          }
          placed.push({ x, y: bestY, row: r });
          rowMap.set(r.key, r);
        }

        // Geomean tick
        const gmX = xOf(lane.geomean);
        const gmTick = `<line x1="${gmX.toFixed(1)}" y1="${(lane.midY - 12).toFixed(1)}" x2="${gmX.toFixed(1)}" y2="${(lane.midY + 12).toFixed(1)}" stroke="var(--accent)" stroke-width="2.2" />`;

        // Short edge labels (worst 2 & best 2 on pyperf; all on showcase)
        let dotLabels = "";
        if (lane.id === "pyperformance" && placed.length >= 4) {
          const labelPts = [placed[0], placed[1], placed[placed.length - 2], placed[placed.length - 1]];
          dotLabels = labelPts
            .map((p, idx) => {
              // Place 2nd slowest (idx 1) to the left into open space so it never collides with dense red cluster
              const anchor = idx === 0 ? "start" : "end";
              const dx = idx === 0 ? 7 : -7;
              const dy = idx === 1 ? 3 : idx % 2 === 0 ? -8 : 13;
              return `<text x="${(p.x + dx).toFixed(1)}" y="${(p.y + dy).toFixed(1)}" text-anchor="${anchor}" fill="var(--text-muted)" font-family="var(--mono)" font-size="9" pointer-events="none">${esc(p.row.name)}</text>`;
            })
            .join("");
        } else if (lane.id === "showcase") {
          dotLabels = placed
            .map((p, idx) => {
              const dy = idx % 2 === 0 ? -9 : 14;
              const anchor = idx === 0 ? "end" : idx === 2 ? "start" : "middle";
              const dx = idx === 0 ? -4 : idx === 2 ? 4 : 0;
              const short = p.row.name.replace(/_and_expr_eval|_grid_pathfinding|_spheres_vec3|_dict_marshal|numpy_/, "");
              return `<text x="${(p.x + dx).toFixed(1)}" y="${(p.y + dy).toFixed(1)}" text-anchor="${anchor}" fill="var(--text-muted)" font-family="var(--mono)" font-size="8.5" pointer-events="none">${esc(short)}</text>`;
            })
            .join("");
        }

        const dotsSvg = placed
          .map(({ x, y, row }) => {
            const fill = row.ratio < 1.0 ? "var(--loss)" : lane.muted ? "var(--text-muted)" : "var(--win)";
            const aria = `${row.name}, ${row.suite}, ${fmtX(row.ratio)}`;
            return `<a class="lane-dot" href="${esc(row.url)}" data-benchmark-key="${esc(row.key)}" data-suite="${esc(row.suite)}" data-name="${esc(row.name)}" data-ratio="${row.ratio.toFixed(4)}" data-has-asm="${row.has_asm ? "1" : "0"}" aria-label="${esc(aria)}">${shapeMarkup(lane.shape, x, y, rDot, fill, row.has_asm, lane.muted)}</a>`;
          })
          .join("");

        const isActiveSuite = highlightSuite && highlightSuite === lane.id;
        return `
          <g class="lane-group ${isActiveSuite ? "lane-active" : ""}" data-lane="${esc(lane.id)}">
            <rect x="0" y="${lane.y0}" width="${width}" height="${lane.height}" fill="${isActiveSuite ? "var(--accent-soft)" : "transparent"}" opacity="${isActiveSuite ? "0.32" : "0"}" rx="4" />
            <text x="6" y="${(lane.midY - 2).toFixed(1)}" fill="var(--text)" font-family="var(--sans)" font-size="11.5" font-weight="600">${esc(lane.label)}</text>
            <text x="6" y="${(lane.midY + 11).toFixed(1)}" fill="var(--text-muted)" font-family="var(--sans)" font-size="9.5">${esc(lane.sub)}</text>
            <line x1="${padL}" y1="${lane.midY.toFixed(1)}" x2="${width - padR}" y2="${lane.midY.toFixed(1)}" stroke="var(--border)" stroke-width="0.8" />
            ${gmTick}
            ${dotsSvg}
            ${dotLabels}
            <text x="${width - 6}" y="${(lane.midY + 4).toFixed(1)}" text-anchor="end" fill="var(--accent)" font-family="var(--mono)" font-size="11" font-weight="600">${fmtX(lane.geomean)}</text>
          </g>
        `;
      })
      .join("");

    const totalCount = lanes.reduce((acc, l) => acc + l.rows.length, 0);
    const controlsHtml = showControls
      ? `<div class="lanes-toolbar">
          <div class="pill-bar" style="margin:0;">
            <button type="button" class="pill active" data-lfilter="all">All (${totalCount})</button>
            <button type="button" class="pill" data-lfilter="slower">Slower (&lt; 1×)</button>
            <button type="button" class="pill" data-lfilter="asm">Has ASM</button>
          </div>
          <div style="display:flex;align-items:center;gap:0.5rem;flex-wrap:wrap;">
            <input type="search" class="search-input lanes-search" placeholder="Highlight benchmark…" aria-label="Highlight benchmark in chart" style="min-width:170px;max-width:220px;padding:0.24rem 0.5rem;font-size:0.78rem;" />
            <span class="muted mono" style="font-size:0.72rem;">ring = ASM captured · vertical bar = lane geomean</span>
          </div>
        </div>`
      : "";

    container.innerHTML = `
      <div class="lanes-wrap">
        ${controlsHtml}
        <div class="lanes-svg-box">
          <svg viewBox="0 0 ${width} ${totalH}" role="img" aria-label="Speedup relative to CPython across all 4 benchmark suites on a shared log2 scale">
            <text x="${width - padR}" y="12" text-anchor="end" fill="var(--text-muted)" font-family="var(--sans)" font-size="9.5">faster →</text>
            <text x="${width - 6}" y="12" text-anchor="end" fill="var(--text-muted)" font-family="var(--sans)" font-size="9.5">geomean</text>
            ${gridSvg}
            ${groupSvg}
            ${lanesSvg}
          </svg>
          <div class="lanes-tooltip" style="display:none;" role="status"></div>
        </div>
      </div>
    `;

    const svgBox = container.querySelector(".lanes-svg-box");
    const tip = container.querySelector(".lanes-tooltip");

    function applyFilter() {
      const q = state.q.trim().toLowerCase();
      container.querySelectorAll(".lane-dot").forEach((el) => {
        const ratio = Number(el.dataset.ratio || 1);
        const hasAsm = el.dataset.hasAsm === "1";
        const name = (el.dataset.name || "").toLowerCase();
        const suite = (el.dataset.suite || "").toLowerCase();
        let match = true;
        if (state.filter === "slower" && ratio >= 1.0) match = false;
        if (state.filter === "asm" && !hasAsm) match = false;
        if (q && !name.includes(q) && !suite.includes(q)) match = false;
        el.classList.toggle("is-dimmed", !match);
      });
    }

    container.querySelectorAll("[data-lfilter]").forEach((btn) => {
      btn.addEventListener("click", () => {
        state.filter = btn.dataset.lfilter;
        container.querySelectorAll("[data-lfilter]").forEach((b) => b.classList.toggle("active", b === btn));
        applyFilter();
      });
    });

    const searchInput = container.querySelector(".lanes-search");
    if (searchInput) {
      searchInput.addEventListener("input", (e) => {
        state.q = e.target.value;
        applyFilter();
      });
    }

    function showTip(el, evt) {
      const r = rowMap.get(el.dataset.benchmarkKey);
      if (!r || !tip || !svgBox) return;
      const sdStr = r.pyjit_sd_s ? ` ± ${fmtTime(r.pyjit_sd_s)}` : "";
      tip.innerHTML = `
        <div style="display:flex;justify-content:space-between;gap:0.75rem;">
          <strong><code>${esc(r.name)}</code></strong>
          <span class="mono ${speedupClass(r.ratio)}">${fmtX(r.ratio)}</span>
        </div>
        <div class="muted mono" style="font-size:0.72rem;margin-top:0.12rem;">
          ${esc(r.suite)} · ${fmtTime(r.baseline_s)} → ${fmtTime(r.pyjit_s)}${sdStr} · ${fmtElapsedDelta(r.ratio)}
        </div>
        <div class="muted" style="font-size:0.72rem;margin-top:0.1rem;">
          ${r.has_asm ? `ASM captured (${r.asm_units} unit${r.asm_units === 1 ? "" : "s"})` : "0 compiled units"}${r.profiled ? " · profiled" : ""} · click to inspect
        </div>
      `;
      tip.style.display = "block";
      const boxRect = svgBox.getBoundingClientRect();
      let left = 12;
      let top = 12;
      if (evt && typeof evt.clientX === "number") {
        left = evt.clientX - boxRect.left + 12;
        top = evt.clientY - boxRect.top - 12;
      } else {
        const er = el.getBoundingClientRect();
        left = er.left - boxRect.left + 12;
        top = er.top - boxRect.top - 12;
      }
      if (left + 280 > boxRect.width) left = Math.max(8, left - 295);
      if (top < 6) top = 6;
      tip.style.left = `${left}px`;
      tip.style.top = `${top}px`;
    }

    function hideTip() {
      if (tip) tip.style.display = "none";
    }

    container.querySelectorAll(".lane-dot").forEach((el) => {
      el.addEventListener("mouseenter", (e) => showTip(el, e));
      el.addEventListener("mousemove", (e) => showTip(el, e));
      el.addEventListener("mouseleave", hideTip);
      el.addEventListener("focus", () => showTip(el, null));
      el.addEventListener("blur", hideTip);
    });
  }

  function bindCopyButtons(root = document) {
    root.querySelectorAll("[data-copy]").forEach((btn) => {
      if (btn.dataset.copyBound) return;
      btn.dataset.copyBound = "1";
      btn.dataset.origLabel = btn.textContent;
      let timer = null;
      btn.addEventListener("click", async () => {
        const text = btn.getAttribute("data-copy") || "";
        if (timer) clearTimeout(timer);
        try {
          await navigator.clipboard.writeText(text);
          btn.textContent = "Copied";
          timer = setTimeout(() => {
            btn.textContent = btn.dataset.origLabel || "Copy";
          }, 1400);
        } catch {
          btn.textContent = "Select text";
          timer = setTimeout(() => {
            btn.textContent = btn.dataset.origLabel || "Copy";
          }, 1800);
        }
      });
    });
  }

  function syncThemeButtonLabel() {
    const btn = document.getElementById("theme-toggle");
    if (!btn) return;
    const cur = document.documentElement.getAttribute("data-theme") || "light";
    btn.textContent = cur === "dark" ? "Light" : "Dark";
    btn.setAttribute("aria-pressed", cur === "dark" ? "true" : "false");
  }

  function initThemeToggle() {
    const btn = document.getElementById("theme-toggle");
    if (!btn) return;
    syncThemeButtonLabel();
    btn.addEventListener("click", () => {
      const cur = document.documentElement.getAttribute("data-theme") || "light";
      const next = cur === "dark" ? "light" : "dark";
      document.documentElement.setAttribute("data-theme", next);
      try {
        localStorage.setItem("pyjit-theme", next);
      } catch {}
      syncThemeButtonLabel();
    });
  }

  document.addEventListener("DOMContentLoaded", () => {
    initThemeToggle();
    bindCopyButtons();
  });

  return {
    loadJson,
    loadLatestData,
    benchmarkKey,
    benchmarkUrl,
    syncChromeMeta,
    esc,
    fmtX,
    fmtTime,
    fmtMs: fmtTime,
    fmtTimeWithSd,
    fmtElapsedDelta,
    fmtBytes,
    speedupClass,
    highlightPyLine,
    renderCodeBlock,
    renderSuiteLanes,
    bindCopyButtons,
  };
})();
