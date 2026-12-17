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
    try {
      return await loadJson("/data/latest.json");
    } catch {
      return await loadJson("/data/iter30.json");
    }
  }

  function syncChromeMeta(meta) {
    if (!meta) return;
    const iterNum = meta.iteration ?? 30;
    const commit = String(meta.commit || "bbf9a744fa5");
    const shortCommit = commit.slice(0, 8);
    const pill = document.getElementById("iter-pill") || document.querySelector(".iter-pill");
    if (pill) {
      pill.textContent = `iter${iterNum} · ${shortCommit}`;
      pill.title = `Iter ${iterNum} commit ${commit}`;
    }
    document.querySelectorAll("[data-footer-meta]").forEach((el) => {
      el.innerHTML = `PyJIT 3.16 · Iter ${esc(iterNum)} (<code>${esc(commit)}</code>) · Linux x86-64`;
    });
  }

  function renderAnnotationChips(annotations) {
    if (!annotations || !annotations.length) return "";
    return annotations
      .map((a) => {
        const kind = esc(a.kind || "jit");
        const srcTag = a.source === "native_jit" ? " [JIT]" : "";
        return `<span class="ann-chip ann-${kind}" title="${esc((a.detail || a.tag) + srcTag)}">${esc(a.tag)}</span>`;
      })
      .join("");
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

  // Adaptive time formatter: ns (<1 us), us (<1 ms), ms (<1 s), s (>=1 s)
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

  // Elapsed time change: negative is faster, positive is slower
  function fmtElapsedDelta(speedup) {
    if (!speedup || Number.isNaN(Number(speedup)) || Number(speedup) <= 0) return "—";
    const pct = (1 / Number(speedup) - 1) * 100;
    const sign = pct > 0 ? "+" : "";
    return `${sign}${pct.toFixed(1)}% time`;
  }

  function fmtPct(speedup) {
    return fmtElapsedDelta(speedup);
  }

  function fmtBytes(n) {
    if (n === null || n === undefined || Number.isNaN(Number(n))) return "—";
    const v = Number(n);
    if (v >= 1024 * 1024) return `${(v / (1024 * 1024)).toFixed(2)} MiB`;
    if (v >= 1024) return `${(v / 1024).toFixed(1)} KiB`;
    return `${v} B`;
  }

  function fmtMiB(v, digits = 1) {
    if (v === null || v === undefined || Number.isNaN(Number(v))) return "—";
    return `${Number(v).toFixed(digits)} MiB`;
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

  // Log-scale diverging bar chart anchored at 1.0x baseline
  function renderBarChart(items, opts = {}) {
    if (!items || !items.length) return `<p class="muted">No data to plot.</p>`;
    const {
      width = 820,
      rowH = 26,
      labelW = 225,
      valW = 74,
    } = opts;
    const padL = labelW;
    const padR = valW + 14;
    const plotW = Math.max(220, width - padL - padR);

    const vals = items.map((x) => Math.max(0.05, Number(x.value || 1.0)));
    const minV = Math.min(0.8, ...vals);
    const maxV = Math.max(1.25, ...vals);
    const minLog = Math.log2(minV) - 0.15;
    const maxLog = Math.log2(maxV) + 0.2;
    const xOf = (v) => padL + ((Math.log2(Math.max(0.05, v)) - minLog) / (maxLog - minLog)) * plotW;
    const baseX = xOf(1.0);
    const height = items.length * rowH + 30;

    const candidateTicks = [0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 3.0, 4.0, 8.0, 16.0];
    const ticks = candidateTicks.filter((t) => Math.log2(t) >= minLog + 0.02 && Math.log2(t) <= maxLog - 0.02);
    const tickSvg = ticks
      .map((t) => {
        const x = xOf(t);
        const isBase = t === 1.0;
        return `<line x1="${x.toFixed(1)}" y1="4" x2="${x.toFixed(1)}" y2="${height - 20}" stroke="${isBase ? "var(--border-strong)" : "var(--border)"}" stroke-dasharray="${isBase ? "3,2" : "2,4"}" stroke-width="${isBase ? "1.3" : "1"}" />
          <text x="${x.toFixed(1)}" y="${height - 5}" text-anchor="middle" fill="var(--text-muted)" font-family="var(--mono)" font-size="10">${t}×</text>`;
      })
      .join("");

    const rowsSvg = items
      .map((item, idx) => {
        const y = idx * rowH + 6;
        const v = Number(item.value || 1.0);
        const vx = xOf(v);
        const rx = Math.min(baseX, vx);
        const rw = Math.max(2, Math.abs(vx - baseX));
        const color = v >= 1.0 ? (item.accent || "var(--accent)") : "var(--loss)";
        const shortLabel = esc(item.label.length > 30 ? item.label.slice(0, 29) + "…" : item.label);
        const valX = v >= 1.0 ? vx + 6 : baseX + 6;
        const inner = `
          <text x="${padL - 8}" y="${y + 15}" text-anchor="end" fill="${item.href ? "var(--accent)" : "var(--text)"}" font-family="var(--mono)" font-size="11">${shortLabel}</text>
          <rect x="${rx.toFixed(1)}" y="${y + 4}" width="${rw.toFixed(1)}" height="14" rx="2" fill="${color}" opacity="0.88" />
          <text x="${valX.toFixed(1)}" y="${y + 15}" fill="var(--text)" font-family="var(--mono)" font-size="11" font-weight="500">${esc(fmtX(v))}</text>
        `;
        return item.href ? `<a href="${esc(item.href)}">${inner}</a>` : inner;
      })
      .join("");

    return `<svg viewBox="0 0 ${width} ${height}" role="img" aria-label="Log-scale speedup bar chart relative to 1.0x baseline">
      ${tickSvg}
      ${rowsSvg}
    </svg>`;
  }

  // Dynamic unclamped log-scale beeswarm/strip distribution plot
  function renderDistributionPlot(rows) {
    if (!rows || !rows.length) return `<p class="muted" style="margin:0;">No matching benchmarks to plot.</p>`;
    const width = 920;
    const height = 132;
    const padL = 44;
    const padR = 26;
    const plotW = width - padL - padR;

    const minVal = Math.min(...rows.map((r) => r.speedup));
    const maxVal = Math.max(...rows.map((r) => r.speedup));
    const loBound = Math.min(0.14, minVal * 0.9);
    const hiBound = Math.max(14.5, maxVal * 1.12);
    const minLog = Math.log2(loBound);
    const maxLog = Math.log2(hiBound);
    const xOf = (s) => padL + ((Math.log2(s) - minLog) / (maxLog - minLog)) * plotW;

    const allTicks = [0.15, 0.25, 0.5, 1.0, 2.0, 4.0, 8.0, 16.0];
    const ticks = allTicks.filter((t) => t >= loBound * 0.98 && t <= hiBound * 1.02);
    const tickSvg = ticks
      .map((t) => {
        const x = xOf(t);
        const isBase = t === 1.0;
        return `<line x1="${x.toFixed(1)}" y1="14" x2="${x.toFixed(1)}" y2="${height - 26}" stroke="${isBase ? "var(--border-strong)" : "var(--border)"}" stroke-dasharray="${isBase ? "4,3" : "2,4"}" stroke-width="${isBase ? "1.3" : "1"}" />
          <text x="${x.toFixed(1)}" y="${height - 9}" text-anchor="middle" fill="var(--text-muted)" font-family="var(--mono)" font-size="10.5">${t}×</text>`;
      })
      .join("");

    // Simple deterministic beeswarm packing (no diagonal stripe artifacts)
    const sorted = [...rows].sort((a, b) => a.speedup - b.speedup);
    const placed = [];
    const midY = 56;
    const rDot = 4.2;
    const minDist = rDot * 2.15;
    for (const r of sorted) {
      const x = xOf(r.speedup);
      let bestY = midY;
      for (let step = 0; step < 30; step++) {
        const dy = step === 0 ? 0 : (step % 2 === 1 ? 1 : -1) * Math.ceil(step / 2) * 5.5;
        const candY = midY + dy;
        if (candY < 18 || candY > height - 32) continue;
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
    }

    const dots = placed
      .map(({ x, y, row }) => {
        const fill = row.speedup >= 1.0 ? "var(--win)" : "var(--loss)";
        return `<a href="${esc(row.url)}"><circle cx="${x.toFixed(1)}" cy="${y.toFixed(1)}" r="${rDot}" fill="${fill}" opacity="0.84"><title>${esc(row.name)}: ${fmtX(row.speedup)} (${esc(row.category)})</title></circle></a>`;
      })
      .join("");

    return `<svg viewBox="0 0 ${width} ${height}" role="img" aria-label="Unclamped log-scale speedup distribution across benchmarks">
      ${tickSvg}
      ${dots}
    </svg>`;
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
    syncChromeMeta,
    renderAnnotationChips,
    esc,
    fmtX,
    fmtTime,
    fmtMs: fmtTime,
    fmtTimeWithSd,
    fmtElapsedDelta,
    fmtPct,
    fmtBytes,
    fmtMiB,
    speedupClass,
    highlightPyLine,
    renderCodeBlock,
    renderBarChart,
    renderDistributionPlot,
    bindCopyButtons,
  };
})();
