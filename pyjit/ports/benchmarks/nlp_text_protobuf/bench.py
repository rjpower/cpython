#!/usr/bin/env python3
"""Benchmark 6: nlp_text_protobuf

Real NLP text-processing & structured RPC export pipeline:
  1. Unicode-aware regex text normalization & tokenization (`regex`).
  2. Pure-Python vocabulary frequency counting, greedy BPE-style pair merge
     training over word-pieces, and TF-IDF keyword scoring across documents.
  3. Pack processed corpus & vocabulary merges into native `upb` Protobuf
     messages (`protobuf` 6.x), serialize/deserialize wire bytes, verify, and
     export structured metadata with `orjson`.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import random
import resource
import statistics
import sys
import time
from collections import Counter, defaultdict

import orjson
import regex
from google.protobuf import descriptor_pb2, descriptor_pool, message_factory


def build_protobuf_classes():
    """Dynamically register native upb Protobuf message classes (no protoc needed)."""
    fdp = descriptor_pb2.FileDescriptorProto()
    fdp.name = "nlp_batch.proto"
    fdp.package = "pyjit.nlp"
    fdp.syntax = "proto3"

    # message Keyword { string term = 1; float score = 2; int32 tf = 3; }
    kw = fdp.message_type.add()
    kw.name = "Keyword"
    for name, num, typ in (
        ("term", 1, descriptor_pb2.FieldDescriptorProto.TYPE_STRING),
        ("score", 2, descriptor_pb2.FieldDescriptorProto.TYPE_FLOAT),
        ("tf", 3, descriptor_pb2.FieldDescriptorProto.TYPE_INT32),
    ):
        f = kw.field.add()
        f.name, f.number, f.type = name, num, typ
        f.label = descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL

    # message DocRecord { string doc_id = 1; int32 token_count = 2; repeated Keyword keywords = 3; repeated int32 bpe_ids = 4; }
    doc = fdp.message_type.add()
    doc.name = "DocRecord"
    f1 = doc.field.add()
    f1.name, f1.number, f1.type = "doc_id", 1, descriptor_pb2.FieldDescriptorProto.TYPE_STRING
    f1.label = descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL
    f2 = doc.field.add()
    f2.name, f2.number, f2.type = "token_count", 2, descriptor_pb2.FieldDescriptorProto.TYPE_INT32
    f2.label = descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL
    f3 = doc.field.add()
    f3.name, f3.number, f3.type = "keywords", 3, descriptor_pb2.FieldDescriptorProto.TYPE_MESSAGE
    f3.type_name = ".pyjit.nlp.Keyword"
    f3.label = descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED
    f4 = doc.field.add()
    f4.name, f4.number, f4.type = "bpe_ids", 4, descriptor_pb2.FieldDescriptorProto.TYPE_INT32
    f4.label = descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED

    # message CorpusBatch { int32 doc_count = 1; repeated string merges = 2; repeated DocRecord docs = 3; }
    batch = fdp.message_type.add()
    batch.name = "CorpusBatch"
    b1 = batch.field.add()
    b1.name, b1.number, b1.type = "doc_count", 1, descriptor_pb2.FieldDescriptorProto.TYPE_INT32
    b1.label = descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL
    b2 = batch.field.add()
    b2.name, b2.number, b2.type = "merges", 2, descriptor_pb2.FieldDescriptorProto.TYPE_STRING
    b2.label = descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED
    b3 = batch.field.add()
    b3.name, b3.number, b3.type = "docs", 3, descriptor_pb2.FieldDescriptorProto.TYPE_MESSAGE
    b3.type_name = ".pyjit.nlp.DocRecord"
    b3.label = descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED

    pool = descriptor_pool.DescriptorPool()
    pool.Add(fdp)
    BatchCls = message_factory.GetMessageClass(pool.FindMessageTypeByName("pyjit.nlp.CorpusBatch"))
    return BatchCls


CLEAN_URL_RE = regex.compile(r"https?://\S+|[\w.+-]+@[\w-]+\.[\w.-]+")
TOKEN_RE = regex.compile(r"\p{L}[\p{L}\p{N}_'-]{1,24}")


def generate_corpus(n_docs: int = 700, seed: int = 20261213) -> list[tuple[str, str]]:
    rng = random.Random(seed)
    topics = [
        ("compiler", "bytecode", "tracing", "guard", "specialization", "register", "inlining", "allocation", "optimizations", "deoptimization"),
        ("distributed", "consensus", "replication", "partition", "checkpoint", "snapshot", "quorum", "failover", "throughput", "backpressure"),
        ("transformer", "attention", "tokenization", "quantization", "gradient", "embedding", "inference", "distillation", "pretraining", "alignment"),
        ("kernel", "scheduler", "epoll", "futex", "pagecache", "namespaces", "cgroups", "seccomp", "virtualization", "syscall"),
        ("database", "transaction", "isolation", "btree", "compaction", "wal", "vacuum", "index", "planner", "materialized"),
    ]
    common = (
        "system", "performance", "workload", "latency", "memory", "benchmark",
        "execution", "runtime", "pipeline", "production", "reliable", "deterministic",
        "analysis", "metric", "report", "service", "cluster", "request",
    )

    docs: list[tuple[str, str]] = []
    for i in range(n_docs):
        t_words = topics[i % len(topics)]
        t_words2 = topics[(i + 2) % len(topics)]
        parts = []
        for s in range(10):
            sent_words = []
            for _ in range(rng.randint(12, 20)):
                r = rng.random()
                if r < 0.52:
                    sent_words.append(rng.choice(t_words))
                elif r < 0.72:
                    sent_words.append(rng.choice(t_words2))
                else:
                    sent_words.append(rng.choice(common))
            if s == 3:
                sent_words.append(f"https://docs.example.org/ref/{i}")
            parts.append(" ".join(sent_words).capitalize() + ".")
        docs.append((f"DOC-{i:05d}", " ".join(parts)))
    return docs


def train_bpe_merges(word_freqs: dict[str, int], num_merges: int = 35) -> tuple[list[str], dict[str, list[str]]]:
    # Represent each unique word as a list of character symbols + end-of-word marker
    splits: dict[str, list[str]] = {w: list(w) + ["</w>"] for w in word_freqs}
    merges: list[str] = []

    for _ in range(num_merges):
        pair_counts: dict[tuple[str, str], int] = defaultdict(int)
        for w, freq in word_freqs.items():
            syms = splits[w]
            for j in range(len(syms) - 1):
                pair_counts[(syms[j], syms[j + 1])] += freq
        if not pair_counts:
            break
        # Deterministic tie-breaking: highest count, then lexicographically smallest pair
        best_pair = min(pair_counts.items(), key=lambda kv: (-kv[1], kv[0]))[0]
        a, b = best_pair
        merged = a + b
        merges.append(f"{a} {b}")

        for w, syms in splits.items():
            if len(syms) < 2:
                continue
            new_syms: list[str] = []
            idx = 0
            n = len(syms)
            while idx < n:
                if idx + 1 < n and syms[idx] == a and syms[idx + 1] == b:
                    new_syms.append(merged)
                    idx += 2
                else:
                    new_syms.append(syms[idx])
                    idx += 1
            splits[w] = new_syms

    return merges, splits


def run_once(corpus: list[tuple[str, str]], BatchCls) -> tuple[str, dict[str, float]]:
    t0 = time.perf_counter()
    doc_tokens: list[tuple[str, list[str]]] = []
    for doc_id, text in corpus:
        cleaned = CLEAN_URL_RE.sub(" ", text).lower()
        toks = TOKEN_RE.findall(cleaned)
        doc_tokens.append((doc_id, toks))
    t1 = time.perf_counter()

    # Pure-Python vocab counts, DF/TF-IDF, and BPE merge training
    word_freqs: Counter[str] = Counter()
    df: Counter[str] = Counter()
    doc_tfs: list[Counter[str]] = []

    for _, toks in doc_tokens:
        c = Counter(toks)
        doc_tfs.append(c)
        word_freqs.update(c)
        for term in c:
            df[term] += 1

    merges, bpe_splits = train_bpe_merges(dict(word_freqs), num_merges=35)

    # Assign deterministic integer IDs to BPE pieces
    piece_vocab: dict[str, int] = {}
    for w in sorted(bpe_splits):
        for piece in bpe_splits[w]:
            if piece not in piece_vocab:
                piece_vocab[piece] = len(piece_vocab) + 1

    n_docs = len(doc_tokens)
    doc_summaries = []
    for (doc_id, toks), tf_map in zip(doc_tokens, doc_tfs):
        scored = []
        inv_len = 1.0 / max(1, len(toks))
        for term, cnt in tf_map.items():
            idf = math.log((n_docs + 1.0) / (df[term] + 1.0)) + 1.0
            scored.append((round(cnt * inv_len * idf, 5), term, cnt))
        scored.sort(key=lambda x: (-x[0], x[1]))
        top_kw = scored[:8]

        bpe_ids: list[int] = []
        for tok in toks[:48]:
            for piece in bpe_splits[tok]:
                bpe_ids.append(piece_vocab[piece])
        doc_summaries.append((doc_id, len(toks), top_kw, bpe_ids))
    t2 = time.perf_counter()

    # Pack into native upb Protobuf message, serialize -> deserialize -> verify -> orjson summary
    msg = BatchCls(doc_count=n_docs)
    msg.merges.extend(merges)
    for doc_id, tok_cnt, top_kw, bpe_ids in doc_summaries:
        d = msg.docs.add()
        d.doc_id = doc_id
        d.token_count = tok_cnt
        for score, term, cnt in top_kw:
            k = d.keywords.add()
            k.term = term
            k.score = score
            k.tf = cnt
        d.bpe_ids.extend(bpe_ids)

    wire = msg.SerializeToString(deterministic=True)

    decoded = BatchCls()
    decoded.ParseFromString(wire)
    total_bpe = 0
    top_terms: Counter[str] = Counter()
    for d in decoded.docs:
        total_bpe += len(d.bpe_ids)
        if len(d.keywords) > 0:
            top_terms[d.keywords[0].term] += 1

    meta_json = orjson.dumps(
        {
            "doc_count": decoded.doc_count,
            "wire_bytes": len(wire),
            "total_bpe_ids": total_bpe,
            "merge_count": len(decoded.merges),
            "top_terms": sorted(top_terms.items())[:25],
        },
        option=orjson.OPT_SORT_KEYS,
    )
    t3 = time.perf_counter()

    h = hashlib.sha256()
    h.update(wire)
    h.update(meta_json)
    stages = {
        "native_regex_tokenize": t1 - t0,
        "python_bpe_and_tfidf": t2 - t1,
        "native_protobuf_upb_orjson": t3 - t2,
    }
    return h.hexdigest(), stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--iters", type=int, default=5)
    parser.add_argument("--docs", type=int, default=700)
    args = parser.parse_args()

    BatchCls = build_protobuf_classes()
    corpus = generate_corpus(n_docs=args.docs)

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(corpus, BatchCls)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(corpus, BatchCls)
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
        "benchmark": "nlp_text_protobuf",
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
