(async function () {
  const { loadJson, benchmarkUrl, esc } = window.PyJIT;

  // Legacy /asm#<name> redirect map for original slugs (instant, 0 extra fetch)
  const LEGACY_SUITES = {
    numpy_seam_carving: "showcase",
    fixed_key_dict_marshal: "showcase",
    raytrace_spheres_vec3: "showcase",
    astar_grid_pathfinding: "showcase",
    bytecode_vm_and_expr_eval: "showcase",
    spectral_norm: "pyperformance",
    crypto_pyaes: "pyperformance",
    nbody: "pyperformance",
    float: "pyperformance",
    richards: "pyperformance",
    bpe_tokeniser: "pyperformance",
    unpack_sequence: "pyperformance",
  };

  const rawHash = (window.location.hash || "").replace(/^#/, "").trim();
  if (!rawHash) {
    window.location.replace("/benchmarks");
    return;
  }

  const slug = rawHash.split("/")[0];
  if (LEGACY_SUITES[slug]) {
    window.location.replace(benchmarkUrl(LEGACY_SUITES[slug], slug, "asm"));
    return;
  }

  try {
    const asmIdx = await loadJson("/data/asm_index.json");
    const entries = Object.values((asmIdx && asmIdx.entries) || {});
    const hits = entries.filter((e) => e.name === slug || e.key === slug);
    if (hits.length === 1) {
      window.location.replace(benchmarkUrl(hits[0].suite, hits[0].name, "asm"));
      return;
    }
    const notice = document.getElementById("asm-redirect-notice");
    if (notice) {
      notice.innerHTML = hits.length > 1
        ? `<p style="margin:0;"><code>${esc(slug)}</code> appears in multiple suites: ${hits.map((h) => `<a href="${esc(benchmarkUrl(h.suite, h.name, "asm"))}">${esc(h.suite)}</a>`).join(" · ")}</p>`
        : `<p style="margin:0;">No benchmark matched <code>#${esc(slug)}</code>. <a href="/benchmarks">Browse all benchmarks →</a></p>`;
    }
  } catch {
    window.location.replace("/benchmarks");
  }
})();
