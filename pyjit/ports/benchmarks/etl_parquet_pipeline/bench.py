#!/usr/bin/env python3
"""Benchmark 4: etl_parquet_pipeline

Real data-engineering ETL pipeline modeled after Zephyr/Marin data pipelines:
  1. Stream 36 Zstandard-compressed NDJSON shards (360,000 web-crawl docs):
     decompress (`zstandard`) and decode structured records (`msgspec`).
  2. Pure-Python cleaning, URL canonicalization, quality scoring, global exact
     & 6-gram prefix shingle deduplication (`xxhash.xxh64_intdigest`), shard
     bucketing, and columnar schema normalization.
  3. Build `pyarrow.Table` per shard, write Zstd-compressed Parquet to in-memory
     buffers, read back with column projection & filtering, concat filtered
     tables, and run PyArrow `group_by("domain").aggregate(...)` + `sort_by`.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import random
import resource
import statistics
import sys
import time
from urllib.parse import urlsplit

import msgspec
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq
import xxhash
import zstandard as zstd

pa.set_cpu_count(1)
pa.set_io_thread_count(1)


class RawDoc(msgspec.Struct):
    doc_id: str
    url: str
    lang: str
    ts: int
    text: str
    tokens: int


def generate_compressed_shards(
    n_docs: int = 360000, n_shards: int = 36, seed: int = 20261213
) -> list[bytes]:
    rng = random.Random(seed)
    domains = (
        "docs.python.org", "arxiv.org", "github.com", "en.wikipedia.org",
        "blog.engineering.io", "news.ycombinator.com", "spam-farm.biz",
    )
    langs = ("en", "en", "en", "en", "de", "fr", "es")
    words = (
        "compiler", "runtime", "memory", "kernel", "distributed", "dataset",
        "parquet", "training", "gradient", "token", "pipeline", "storage",
        "latency", "throughput", "vector", "matrix", "cache", "branch",
        "python", "system", "network", "packet", "schema", "index",
    )

    # Compact template pool + per-doc tail variation so ~82% unique, ~15% dup
    base_pool = [
        " ".join(rng.choice(words) for _ in range(rng.randint(12, 26)))
        for _ in range(12000)
    ]
    dup_pool = base_pool[:500]

    cctx = zstd.ZstdCompressor(level=3)
    shards: list[bytes] = []
    per_shard = n_docs // n_shards
    encode = msgspec.json.encode

    for s in range(n_shards):
        buf = io.BytesIO()
        for i in range(per_shard):
            idx = s * per_shard + i
            dom = rng.choice(domains)
            r = rng.random()
            if r < 0.14:
                txt = dup_pool[idx % len(dup_pool)]
            elif r < 0.19:
                txt = "too short"
            else:
                base = base_pool[rng.randrange(len(base_pool))]
                txt = f"{base} {words[idx % len(words)]} {words[(idx * 7) % len(words)]} id{idx % 9973}"
                if r > 0.92:
                    txt = "  " + txt.upper() + "  \n\t"
            rec = {
                "doc_id": f"D-{idx:07d}",
                "url": f"https://{dom}/articles/{idx % 5000}?utm_source=feed&ref={idx % 9}",
                "lang": rng.choice(langs),
                "ts": 1760000000 + rng.randint(0, 86400 * 30),
                "text": txt,
                "tokens": txt.count(" ") + 1,
            }
            buf.write(encode(rec))
            buf.write(b"\n")
        shards.append(cctx.compress(buf.getvalue()))
    return shards


def run_once(shards: list[bytes]) -> tuple[str, dict[str, float]]:
    dctx = zstd.ZstdDecompressor()
    decoder = msgspec.json.Decoder(RawDoc)

    seen_exact: set[int] = set()
    seen_prefix: set[int] = set()
    dropped_spam = 0
    dropped_short = 0
    dropped_dup = 0
    kept_rows = 0

    t_decode = 0.0
    t_clean = 0.0
    t_arrow = 0.0

    filtered_tables: list[pa.Table] = []

    for comp in shards:
        t0 = time.perf_counter()
        raw_bytes = dctx.decompress(comp)
        raw_docs = [decoder.decode(line) for line in raw_bytes.splitlines() if line]
        t1 = time.perf_counter()

        col_doc_id: list[str] = []
        col_domain: list[str] = []
        col_lang: list[str] = []
        col_bucket: list[int] = []
        col_tokens: list[int] = []
        col_quality: list[float] = []
        col_hash: list[int] = []

        for doc in raw_docs:
            parts = urlsplit(doc.url)
            dom = parts.netloc.lower()
            if dom.endswith(".biz"):
                dropped_spam += 1
                continue

            cleaned = " ".join(doc.text.split()).lower()
            toks = cleaned.split(" ")
            n_toks = len(toks)
            if n_toks < 8:
                dropped_short += 1
                continue

            h_exact = xxhash.xxh64_intdigest(cleaned)
            if h_exact in seen_exact:
                dropped_dup += 1
                continue
            seen_exact.add(h_exact)

            prefix_h = xxhash.xxh64_intdigest(" ".join(toks[:6]))
            if prefix_h in seen_prefix and n_toks < 20:
                dropped_dup += 1
                continue
            seen_prefix.add(prefix_h)

            uniq_ratio = len(set(toks)) / n_toks
            avg_len = len(cleaned) / n_toks
            quality = round(min(1.0, 0.55 * uniq_ratio + 0.045 * avg_len), 4)
            if quality < 0.45:
                dropped_short += 1
                continue

            bucket = h_exact & 15
            col_doc_id.append(doc.doc_id)
            col_domain.append(dom)
            col_lang.append(doc.lang)
            col_bucket.append(bucket)
            col_tokens.append(n_toks)
            col_quality.append(quality)
            col_hash.append(h_exact & 0x7FFFFFFFFFFFFFFF)
        t2 = time.perf_counter()

        if col_doc_id:
            table = pa.table(
                {
                    "doc_id": pa.array(col_doc_id, type=pa.string()),
                    "domain": pa.array(col_domain, type=pa.string()),
                    "lang": pa.array(col_lang, type=pa.dictionary(pa.int8(), pa.string())),
                    "bucket": pa.array(col_bucket, type=pa.int8()),
                    "tokens": pa.array(col_tokens, type=pa.int32()),
                    "quality": pa.array(col_quality, type=pa.float32()),
                    "doc_hash": pa.array(col_hash, type=pa.int64()),
                }
            )
            kept_rows += table.num_rows
            out_buf = pa.BufferOutputStream()
            pq.write_table(table, out_buf, compression="zstd", row_group_size=4096)
            pq_bytes = out_buf.getvalue()

            read_table = pq.read_table(
                pa.BufferReader(pq_bytes),
                columns=["domain", "lang", "bucket", "tokens", "quality", "doc_hash"],
                filters=[("quality", ">=", 0.70)],
            )
            filtered_tables.append(read_table)
        t3 = time.perf_counter()

        t_decode += t1 - t0
        t_clean += t2 - t1
        t_arrow += t3 - t2

    ta0 = time.perf_counter()
    combined = pa.concat_tables(filtered_tables)
    agg_table = (
        combined.group_by("domain")
        .aggregate([("tokens", "sum"), ("quality", "mean"), ("doc_hash", "count")])
        .sort_by([("domain", "ascending")])
    )
    domain_aggs = [
        {
            "domain": row["domain"],
            "tokens_sum": int(row["tokens_sum"]),
            "quality_mean": round(float(row["quality_mean"]), 5),
            "doc_count": int(row["doc_hash_count"]),
        }
        for row in agg_table.to_pylist()
    ]
    total_tokens = int(pc.sum(combined["tokens"]).as_py() or 0)
    mean_quality = round(float(pc.mean(combined["quality"]).as_py() or 0.0), 5)
    hash_xor = 0
    for hv in combined["doc_hash"].to_pylist():
        hash_xor ^= hv
    t_arrow += time.perf_counter() - ta0

    summary = {
        "kept_rows": kept_rows,
        "hq_rows": combined.num_rows,
        "dropped_spam": dropped_spam,
        "dropped_short": dropped_short,
        "dropped_dup": dropped_dup,
        "total_tokens": total_tokens,
        "mean_quality": mean_quality,
        "hash_xor": hash_xor,
        "domain_aggs": domain_aggs,
    }
    digest = hashlib.sha256(json.dumps(summary, sort_keys=True).encode("utf-8")).hexdigest()
    stages = {
        "native_zstd_msgspec_decode": t_decode,
        "python_clean_dedup_normalize": t_clean,
        "native_pyarrow_parquet_rw": t_arrow,
    }
    return digest, stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iters", type=int, default=3)
    parser.add_argument("--docs", type=int, default=360000)
    parser.add_argument("--shards", type=int, default=36)
    args = parser.parse_args()

    shards = generate_compressed_shards(n_docs=args.docs, n_shards=args.shards)

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(shards)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(shards)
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
        "benchmark": "etl_parquet_pipeline",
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
        "ops_unit": "docs/s",
        "rss_mb": round(rss_mb, 2),
        "digest": digest,
        "stage_medians_s": {
            k: round(statistics.median(v), 6) for k, v in stage_samples.items()
        },
    }
    print(json.dumps(result))


if __name__ == "__main__":
    main()
