#!/usr/bin/env python3
"""Benchmark 3: template_doc_render

Real web/docs static site & SSR rendering pipeline:
  1. Parse YAML frontmatter (`yaml.CSafeLoader` libyaml) + pure-Python Markdown
     block/heading/code/link parser across 3,600 multi-section documents
     streamed in 8 chunks of 450 docs.
  2. Render complete HTML pages with `Jinja2` (template inheritance, macros,
     custom filters, navigation sidebar, tag clouds, table rendering, `markupsafe`).
  3. Post-process rendered HTML with `lxml.html` (DOM parse, heading anchor
     injection, link rewriting, merged search-index extraction, canonical serialize).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import random
import re
import resource
import statistics
import sys
import time

import jinja2
import yaml
from lxml import html as lxml_html


BASE_TEMPLATE = """<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <title>{{ page.title }} | {{ site.name }}</title>
  <meta name="author" content="{{ page.author }}">
  <meta name="tags" content="{{ page.tags | join(', ') }}">
</head>
<body class="theme-{{ page.category }}">
  <header>
    <nav class="breadcrumbs">
      <a href="/">Home</a> / <a href="/{{ page.category }}/">{{ page.category | title }}</a> / <span>{{ page.title }}</span>
    </nav>
  </header>
  <aside class="sidebar">
    <ul>
    {% for nav in nav_links %}
      <li class="{{ 'active' if nav.slug == page.slug else '' }}">
        <a href="/docs/{{ nav.slug }}.html">{{ nav.title }}</a>
      </li>
    {% endfor %}
    </ul>
  </aside>
  <main>
    {% block content %}{% endblock %}
  </main>
  <footer>
    <p>Reading time: {{ page.word_count | reading_time }} &bull; Updated {{ page.updated }}</p>
  </footer>
</body>
</html>
"""

DOC_TEMPLATE = """{% extends "base.html" %}
{% macro render_badge(tag) -%}
  <span class="badge badge-{{ tag | slugify }}">{{ tag }}</span>
{%- endmacro %}
{% block content %}
<article data-slug="{{ page.slug }}" data-version="{{ page.version }}">
  <h1>{{ page.title }}</h1>
  <div class="tags">
    {% for t in page.tags %}{{ render_badge(t) }}{% endfor %}
  </div>
  <nav class="toc">
    <ol>
    {% for h in page.headings %}
      <li class="lvl-{{ h.level }}"><a href="#{{ h.id }}">{{ h.text }}</a></li>
    {% endfor %}
    </ol>
  </nav>
  <section class="body">
  {% for blk in page.blocks %}
    {% if blk.kind == 'heading' %}
      <h{{ blk.level }}>{{ blk.text }}</h{{ blk.level }}>
    {% elif blk.kind == 'code' %}
      <pre><code class="lang-{{ blk.lang }}">{{ blk.text }}</code></pre>
    {% elif blk.kind == 'list' %}
      <ul>{% for it in blk.entries %}<li>{{ it }}</li>{% endfor %}</ul>
    {% else %}
      <p>{{ blk.text }}</p>
    {% endif %}
  {% endfor %}
  </section>
  <section class="metrics">
    <table>
      <thead><tr><th>Metric</th><th>Baseline</th><th>Target</th><th>Delta</th></tr></thead>
      <tbody>
      {% for row in page.metrics %}
        <tr>
          <td>{{ row.name }}</td>
          <td>{{ "%.2f"|format(row.baseline) }}</td>
          <td>{{ "%.2f"|format(row.target) }}</td>
          <td>{{ "%+.1f%%"|format(row.delta_pct) }}</td>
        </tr>
      {% endfor %}
      </tbody>
    </table>
  </section>
</article>
{% endblock %}
"""

INLINE_LINK_RE = re.compile(r"\[([^\]]+)\]\(([^)]+)\)")
SLUG_RE = re.compile(r"[^a-z0-9]+")


def slugify(text: str) -> str:
    return SLUG_RE.sub("-", text.lower()).strip("-")


def reading_time(words: int) -> str:
    mins = max(1, (words + 199) // 200)
    return f"{mins} min read"


def generate_docs(n_docs: int = 3600, seed: int = 20261213) -> list[str]:
    rng = random.Random(seed)
    categories = ("runtime", "compiler", "storage", "networking", "security", "observability")
    authors = ("Alice Chen", "Bob Patel", "Carol Diaz", "David Kim", "Eve Novak")
    tag_pool = (
        "jit", "pgo", "lto", "sqlite", "parquet", "containers",
        "async", "metrics", "tracing", "memory", "linux", "python",
    )
    vocab = (
        "interpreter", "bytecode", "inline", "cache", "guard", "trace", "register",
        "allocator", "scheduler", "pipeline", "throughput", "latency", "kernel",
        "vectorized", "schema", "protocol", "serialization", "snapshot", "checkpoint",
        "workload", "benchmark", "container", "sandbox", "deterministic", "verification",
    )

    docs: list[str] = []
    for i in range(n_docs):
        cat = categories[i % len(categories)]
        tags = sorted(rng.sample(tag_pool, rng.randint(2, 5)))
        fm = {
            "slug": f"{cat}-guide-{i:04d}",
            "title": f"{cat.title()} Architecture Guide #{i:04d}",
            "category": cat,
            "author": rng.choice(authors),
            "version": f"2.{rng.randint(0, 9)}.{rng.randint(0, 15)}",
            "updated": f"2026-{rng.randint(1, 12):02d}-{rng.randint(1, 28):02d}",
            "tags": tags,
            "metrics": [
                {
                    "name": f"metric_{m}",
                    "baseline": round(rng.uniform(10.0, 500.0), 2),
                    "target": round(rng.uniform(10.0, 500.0), 2),
                }
                for m in range(6)
            ],
        }
        lines = ["---", yaml.safe_dump(fm, sort_keys=True).strip(), "---", ""]
        for sec in range(4):
            lines.append(f"## Section {sec + 1}: {rng.choice(vocab).title()} & {rng.choice(vocab).title()}")
            for _ in range(2):
                words = [rng.choice(vocab) for _ in range(rng.randint(18, 30))]
                sent = " ".join(words).capitalize() + f". See [related doc](/docs/{cat}-guide-{(i + 1) % n_docs:04d}.html)."
                lines.append(sent)
            lines.append("- " + " ".join(rng.choice(vocab) for _ in range(7)))
            lines.append("- " + " ".join(rng.choice(vocab) for _ in range(7)))
            lines.append("- " + " ".join(rng.choice(vocab) for _ in range(7)))
            lines.append("```python")
            lines.append(f"def step_{sec}(x: int) -> int:")
            lines.append(f"    return (x * {sec + 3} + {i}) & 0xFFFF")
            lines.append("```")
        docs.append("\n".join(lines))
    return docs


def parse_markdown_doc(raw: str) -> dict:
    _, fm_text, body = raw.split("---", 2)
    meta = yaml.load(fm_text, Loader=yaml.CSafeLoader)

    blocks = []
    headings = []
    word_count = 0
    in_code = False
    code_lang = ""
    code_lines: list[str] = []
    list_items: list[str] = []

    def flush_list() -> None:
        nonlocal list_items
        if list_items:
            blocks.append({"kind": "list", "entries": list_items})
            list_items = []

    for line in body.splitlines():
        s = line.strip()
        if s.startswith("```"):
            flush_list()
            if not in_code:
                in_code = True
                code_lang = s[3:].strip() or "text"
                code_lines = []
            else:
                blocks.append({"kind": "code", "lang": code_lang, "text": "\n".join(code_lines)})
                in_code = False
            continue
        if in_code:
            code_lines.append(line)
            continue
        if not s:
            flush_list()
            continue
        if s.startswith("#"):
            flush_list()
            lvl = len(s) - len(s.lstrip("#"))
            text = s[lvl:].strip()
            hid = slugify(text)
            headings.append({"level": lvl, "text": text, "id": hid})
            blocks.append({"kind": "heading", "level": lvl, "text": text})
            word_count += len(text.split())
        elif s.startswith("- "):
            item_txt = s[2:].strip()
            list_items.append(item_txt)
            word_count += len(item_txt.split())
        else:
            flush_list()
            cleaned = INLINE_LINK_RE.sub(r"\1 (\2)", s)
            blocks.append({"kind": "para", "text": cleaned})
            word_count += len(cleaned.split())
    flush_list()

    for m in meta["metrics"]:
        base = m["baseline"]
        tgt = m["target"]
        m["delta_pct"] = ((tgt - base) / base) * 100.0 if base else 0.0

    meta["blocks"] = blocks
    meta["headings"] = headings
    meta["word_count"] = word_count
    return meta


def build_jinja_template() -> jinja2.Template:
    env = jinja2.Environment(
        loader=jinja2.DictLoader({"base.html": BASE_TEMPLATE, "doc.html": DOC_TEMPLATE}),
        autoescape=True,
    )
    env.filters["slugify"] = slugify
    env.filters["reading_time"] = reading_time
    return env.get_template("doc.html")


def run_once(
    raw_docs: list[str], tmpl: jinja2.Template, n_chunks: int = 8
) -> tuple[str, dict[str, float]]:
    site = {"name": "PyJIT Engineering Docs"}
    h = hashlib.sha256()
    search_index: list[dict] = []
    nav_links: list[dict] | None = None

    t_parse = 0.0
    t_render = 0.0
    t_dom = 0.0

    chunk_size = max(1, (len(raw_docs) + n_chunks - 1) // n_chunks)
    for start in range(0, len(raw_docs), chunk_size):
        chunk = raw_docs[start : start + chunk_size]

        t0 = time.perf_counter()
        pages = [parse_markdown_doc(d) for d in chunk]
        if nav_links is None:
            nav_links = [{"slug": p["slug"], "title": p["title"]} for p in pages[:25]]
        t1 = time.perf_counter()

        rendered = [tmpl.render(page=p, site=site, nav_links=nav_links) for p in pages]
        t2 = time.perf_counter()

        for p, html_str in zip(pages, rendered):
            tree = lxml_html.fromstring(html_str)
            for h2 in tree.xpath("//h2"):
                hid = slugify(h2.text_content())
                h2.set("id", hid)
            for a in tree.xpath("//a[@href]"):
                href = a.get("href", "")
                if href.startswith("/docs/"):
                    a.set("href", "/v2" + href)
            article_text = " ".join(tree.xpath("//article//p/text()"))
            search_index.append(
                {
                    "slug": p["slug"],
                    "title": p["title"],
                    "snippet": article_text[:120],
                    "headings": len(tree.xpath("//h2")),
                }
            )
            h.update(lxml_html.tostring(tree, encoding="utf-8"))
        t3 = time.perf_counter()

        t_parse += t1 - t0
        t_render += t2 - t1
        t_dom += t3 - t2

    t_idx = time.perf_counter()
    h.update(json.dumps(search_index, sort_keys=True).encode("utf-8"))
    t_dom += time.perf_counter() - t_idx

    stages = {
        "yaml_and_markdown_parse": t_parse,
        "jinja2_template_render": t_render,
        "lxml_dom_postprocess": t_dom,
    }
    return h.hexdigest(), stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iters", type=int, default=3)
    parser.add_argument("--docs", type=int, default=3600)
    parser.add_argument("--chunks", type=int, default=8)
    args = parser.parse_args()

    raw_docs = generate_docs(n_docs=args.docs)
    tmpl = build_jinja_template()

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(raw_docs, tmpl, n_chunks=args.chunks)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(raw_docs, tmpl, n_chunks=args.chunks)
        dt = time.perf_counter() - t0
        if d != digest:
            raise RuntimeError(f"Non-deterministic digest: {d} != {digest}")
        times.append(dt)
        for k, v in stages.items():
            stage_samples.setdefault(k, []).append(v)

    rss_mb = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024.0
    med = statistics.median(times)
    is_pyjit = "3.16" in sys.version and "pyjit" in sys.version.lower()
    result = {
        "benchmark": "template_doc_render",
        "python_version": sys.version.split()[0],
        "implementation": "pyjit" if is_pyjit else "cpython",
        "jit": os.environ.get("PYTHON_JIT", "n/a") if is_pyjit else "n/a",
        "trace": os.environ.get("PYTHON_TRACE", "n/a") if is_pyjit else "n/a",
        "iterations": args.iters,
        "warmup": args.warmup,
        "times_s": [round(x, 6) for x in times],
        "median_s": round(med, 6),
        "min_s": round(min(times), 6),
        "max_s": round(max(times), 6),
        "ops_per_sec": round(args.docs / med, 2),
        "ops_unit": "pages/s",
        "rss_mb": round(rss_mb, 2),
        "digest": digest,
        "stage_medians_s": {
            k: round(statistics.median(v), 6) for k, v in stage_samples.items()
        },
    }
    print(json.dumps(result))


if __name__ == "__main__":
    main()
