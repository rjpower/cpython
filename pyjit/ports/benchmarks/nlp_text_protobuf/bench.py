#!/usr/bin/env python3
"""Benchmark 6: nlp_text_protobuf

Real NLP text-processing & structured RPC export pipeline:
  1. Unicode-aware regex text normalization & tokenization (`regex`) across
     2,500 multi-sentence technical documents with a ~3,000-word vocabulary.
  2. Pure-Python vocabulary frequency counting, 120-merge greedy BPE training
     over ~3,000 unique words, full-document BPE encoding, bigram PMI scoring,
     TF-IDF keyword extraction, and sparse cosine document similarity scoring.
  3. Pack all 2,500 processed documents, merges & top bigrams into native `upb`
     Protobuf messages (`protobuf` 6.x), serialize/deserialize wire bytes,
     verify, and export structured metadata with `orjson`.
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
from google.protobuf.internal import api_implementation

assert api_implementation.Type() == "upb", f"Expected native upb protobuf, got {api_implementation.Type()}"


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

    # message DocRecord { string doc_id = 1; int32 token_count = 2; repeated Keyword keywords = 3; repeated int32 bpe_ids = 4; float topic_sim = 5; }
    doc = fdp.message_type.add()
    doc.name = "DocRecord"
    for name, num, typ, label, type_name in (
        ("doc_id", 1, descriptor_pb2.FieldDescriptorProto.TYPE_STRING, descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL, None),
        ("token_count", 2, descriptor_pb2.FieldDescriptorProto.TYPE_INT32, descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL, None),
        ("keywords", 3, descriptor_pb2.FieldDescriptorProto.TYPE_MESSAGE, descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED, ".pyjit.nlp.Keyword"),
        ("bpe_ids", 4, descriptor_pb2.FieldDescriptorProto.TYPE_INT32, descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED, None),
        ("topic_sim", 5, descriptor_pb2.FieldDescriptorProto.TYPE_FLOAT, descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL, None),
    ):
        f = doc.field.add()
        f.name, f.number, f.type, f.label = name, num, typ, label
        if type_name:
            f.type_name = type_name

    # message CorpusBatch { int32 doc_count = 1; repeated string merges = 2; repeated DocRecord docs = 3; repeated string top_bigrams = 4; }
    batch = fdp.message_type.add()
    batch.name = "CorpusBatch"
    for name, num, typ, label, type_name in (
        ("doc_count", 1, descriptor_pb2.FieldDescriptorProto.TYPE_INT32, descriptor_pb2.FieldDescriptorProto.LABEL_OPTIONAL, None),
        ("merges", 2, descriptor_pb2.FieldDescriptorProto.TYPE_STRING, descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED, None),
        ("docs", 3, descriptor_pb2.FieldDescriptorProto.TYPE_MESSAGE, descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED, ".pyjit.nlp.DocRecord"),
        ("top_bigrams", 4, descriptor_pb2.FieldDescriptorProto.TYPE_STRING, descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED, None),
    ):
        f = batch.field.add()
        f.name, f.number, f.type, f.label = name, num, typ, label
        if type_name:
            f.type_name = type_name

    pool = descriptor_pool.DescriptorPool()
    pool.Add(fdp)
    BatchCls = message_factory.GetMessageClass(pool.FindMessageTypeByName("pyjit.nlp.CorpusBatch"))
    return BatchCls


CLEAN_URL_RE = regex.compile(r"https?://\S+|[\w.+-]+@[\w-]+\.[\w.-]+")
TOKEN_RE = regex.compile(r"\p{L}[\p{L}\p{N}_'-]{1,24}")


def _build_realistic_vocab() -> tuple[list[list[str]], list[str]]:
    """Build a deterministic ~3,000-word morphological technical vocabulary."""
    topic_stems = [
        ("compil", "bytecod", "trac", "guard", "special", "regist", "inlin", "alloc", "optim", "deopt", "branch", "jit", "loop", "stack", "frame", "opcode", "ir", "ssa", "codegen", "vector"),
        ("distribut", "consens", "replic", "partit", "checkpt", "snapsh", "quorum", "failov", "thrott", "backpr", "shard", "gossip", "leader", "epoch", "raft", "lease", "broker", "queue", "stream", "mesh"),
        ("transform", "attent", "token", "quant", "gradi", "embed", "infer", "distil", "pretrain", "align", "logit", "tensor", "layer", "norm", "softmax", "kernel", "flash", "cache", "beam", "prompt"),
        ("schedul", "epoll", "futex", "page", "namesp", "cgroup", "seccomp", "virt", "syscal", "socket", "buffer", "mmap", "signal", "thread", "mutex", "atomic", "irq", "timer", "numa", "slab"),
        ("transact", "isolat", "btree", "compact", "wal", "vacuum", "index", "plann", "mater", "cursor", "schema", "tuple", "column", "parqu", "bloom", "merge", "scan", "join", "aggreg", "commit"),
        ("observ", "metric", "span", "alert", "probe", "profil", "sampl", "flame", "dashb", "ingest", "retain", "rollup", "bucket", "histog", "gauge", "count", "logg", "audit", "policy", "quota"),
    ]
    prefixes = ("", "re", "pre", "sub", "un", "micro", "multi", "auto")
    suffixes = ("e", "er", "ed", "ing", "ion", "al", "ive", "able", "ize", "ment", "ness", "s")

    topic_vocabs: list[list[str]] = []
    for stems in topic_stems:
        words: list[str] = []
        for s in stems:
            for p in prefixes[:4]:
                for sf in suffixes[:6]:
                    w = f"{p}{s}{sf}"
                    if len(w) <= 18:
                        words.append(w)
        # Keep ~440 unique words per topic (~2,640 topic words total)
        topic_vocabs.append(sorted(set(words))[:440])

    common_stems = (
        "system", "perform", "work", "laten", "memor", "bench", "execut", "runtim",
        "pipel", "produc", "reliab", "determ", "analy", "report", "servic", "clust",
        "reques", "config", "deploy", "verify", "valid", "format", "encod", "decod",
        "serial", "struct", "module", "packag", "client", "server", "engine", "worker",
    )
    common_words: list[str] = []
    for s in common_stems:
        for p in ("", "re", "pre"):
            for sf in ("", "s", "ed", "ing", "er"):
                common_words.append(f"{p}{s}{sf}")
    common_vocab = sorted(set(common_words))[:360]
    return topic_vocabs, common_vocab


def generate_corpus(n_docs: int = 2500, seed: int = 20261213) -> list[tuple[str, str]]:
    rng = random.Random(seed)
    topic_vocabs, common_vocab = _build_realistic_vocab()

    # Zipfian cumulative weights for realistic heavy-tailed word frequencies
    def make_cdf(size: int) -> list[float]:
        w = [1.0 / ((r + 2.0) ** 0.82) for r in range(size)]
        tot = sum(w)
        acc = 0.0
        cdf = []
        for v in w:
            acc += v / tot
            cdf.append(acc)
        cdf[-1] = 1.0
        return cdf

    topic_cdfs = [make_cdf(len(tv)) for tv in topic_vocabs]
    common_cdf = make_cdf(len(common_vocab))

    import bisect

    def pick_zipf(words: list[str], cdf: list[float]) -> str:
        return words[bisect.bisect_left(cdf, rng.random())]

    docs: list[tuple[str, str]] = []
    n_topics = len(topic_vocabs)
    for i in range(n_docs):
        t1 = i % n_topics
        t2 = (i + 2) % n_topics
        tv1, cdf1 = topic_vocabs[t1], topic_cdfs[t1]
        tv2, cdf2 = topic_vocabs[t2], topic_cdfs[t2]
        parts = []
        for s in range(9):
            sent_words = []
            for _ in range(rng.randint(12, 18)):
                r = rng.random()
                if r < 0.50:
                    sent_words.append(pick_zipf(tv1, cdf1))
                elif r < 0.70:
                    sent_words.append(pick_zipf(tv2, cdf2))
                else:
                    sent_words.append(pick_zipf(common_vocab, common_cdf))
            if s == 3:
                sent_words.append(f"https://docs.example.org/ref/{i}")
            parts.append(" ".join(sent_words).capitalize() + ".")
        docs.append((f"DOC-{i:05d}", " ".join(parts)))
    return docs


def train_bpe_merges(
    word_freqs: dict[str, int], num_merges: int = 120
) -> tuple[list[str], dict[str, list[str]]]:
    splits: dict[str, list[str]] = {w: list(w) + ["</w>"] for w in word_freqs}
    merges: list[str] = []
    word_items = list(word_freqs.items())

    for _ in range(num_merges):
        pair_counts: dict[tuple[str, str], int] = defaultdict(int)
        for w, freq in word_items:
            syms = splits[w]
            n_s = len(syms)
            if n_s < 2:
                continue
            prev = syms[0]
            for j in range(1, n_s):
                cur = syms[j]
                pair = (prev, cur)
                pair_counts[pair] = pair_counts.get(pair, 0) + freq
                prev = cur
        if not pair_counts:
            break
        best_pair = min(pair_counts.items(), key=lambda kv: (-kv[1], kv[0]))[0]
        a, b = best_pair
        merged = a + b
        merges.append(f"{a} {b}")

        for w, _ in word_items:
            syms = splits[w]
            n = len(syms)
            if n < 2:
                continue
            # Fast check before allocating a new list
            found = False
            for idx in range(n - 1):
                if syms[idx] == a and syms[idx + 1] == b:
                    found = True
                    break
            if not found:
                continue
            new_syms: list[str] = []
            idx = 0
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

    # Pure-Python vocab counts, DF/TF-IDF, bigram PMI, 120-merge BPE, full-doc BPE & doc similarity
    word_freqs: Counter[str] = Counter()
    df: Counter[str] = Counter()
    bigram_counts: dict[tuple[str, str], int] = defaultdict(int)
    doc_tfs: list[Counter[str]] = []
    total_tokens = 0

    for _, toks in doc_tokens:
        c = Counter(toks)
        doc_tfs.append(c)
        word_freqs.update(c)
        total_tokens += len(toks)
        for term in c:
            df[term] += 1
        if len(toks) >= 2:
            prev = toks[0]
            for j in range(1, len(toks)):
                cur = toks[j]
                bg = (prev, cur)
                bigram_counts[bg] = bigram_counts.get(bg, 0) + 1
                prev = cur

    # Bigram PMI scoring (min frequency >= 12)
    scored_bigrams: list[tuple[float, str]] = []
    log_total = math.log(max(1, total_tokens))
    for (w1, w2), cnt in bigram_counts.items():
        if cnt >= 12:
            pmi = math.log(cnt) + log_total - math.log(word_freqs[w1]) - math.log(word_freqs[w2])
            scored_bigrams.append((round(pmi, 4), f"{w1}_{w2}"))
    scored_bigrams.sort(key=lambda x: (-x[0], x[1]))
    top_bigrams = [bg for _, bg in scored_bigrams[:40]]

    merges, bpe_splits = train_bpe_merges(dict(word_freqs), num_merges=160)

    # Assign deterministic integer IDs to BPE pieces
    piece_vocab: dict[str, int] = {}
    for w in sorted(bpe_splits):
        for piece in bpe_splits[w]:
            if piece not in piece_vocab:
                piece_vocab[piece] = len(piece_vocab) + 1
    word_to_bpe_ids: dict[str, list[int]] = {
        w: [piece_vocab[p] for p in pieces] for w, pieces in bpe_splits.items()
    }

    # Precompute IDF table
    n_docs = len(doc_tokens)
    idf_map: dict[str, float] = {
        term: math.log((n_docs + 1.0) / (cnt + 1.0)) + 1.0 for term, cnt in df.items()
    }

    # Compute per-doc TF-IDF vectors, full-doc BPE IDs, and consecutive doc cosine similarity
    doc_summaries = []
    prev_vec: dict[str, float] = {}
    prev_norm = 1.0
    for (doc_id, toks), tf_map in zip(doc_tokens, doc_tfs):
        scored = []
        vec: dict[str, float] = {}
        inv_len = 1.0 / max(1, len(toks))
        norm_sq = 0.0
        for term, cnt in tf_map.items():
            w = cnt * inv_len * idf_map[term]
            vec[term] = w
            norm_sq += w * w
            scored.append((round(w, 5), term, cnt))
        norm = math.sqrt(norm_sq) if norm_sq > 0.0 else 1.0

        # Cosine similarity with previous document in corpus
        dot = 0.0
        if prev_vec:
            if len(vec) <= len(prev_vec):
                for term, w in vec.items():
                    pw = prev_vec.get(term)
                    if pw is not None:
                        dot += w * pw
            else:
                for term, pw in prev_vec.items():
                    w = vec.get(term)
                    if w is not None:
                        dot += w * pw
        sim = round(dot / (norm * prev_norm), 5) if prev_vec else 0.0
        prev_vec = vec
        prev_norm = norm

        scored.sort(key=lambda x: (-x[0], x[1]))
        top_kw = scored[:8]

        # Full-document BPE encoding
        bpe_ids: list[int] = []
        for tok in toks:
            bpe_ids.extend(word_to_bpe_ids[tok])
        doc_summaries.append((doc_id, len(toks), top_kw, bpe_ids, sim))
    t2 = time.perf_counter()

    # Pack into native upb Protobuf message, serialize -> deserialize -> verify -> orjson summary
    msg = BatchCls(doc_count=n_docs)
    msg.merges.extend(merges)
    msg.top_bigrams.extend(top_bigrams)
    for doc_id, tok_cnt, top_kw, bpe_ids, sim in doc_summaries:
        d = msg.docs.add()
        d.doc_id = doc_id
        d.token_count = tok_cnt
        d.topic_sim = sim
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
    sim_sum = 0.0
    top_terms: Counter[str] = Counter()
    for d in decoded.docs:
        total_bpe += len(d.bpe_ids)
        sim_sum += d.topic_sim
        if len(d.keywords) > 0:
            top_terms[d.keywords[0].term] += 1

    meta_json = orjson.dumps(
        {
            "doc_count": decoded.doc_count,
            "vocab_size": len(word_freqs),
            "wire_bytes": len(wire),
            "total_bpe_ids": total_bpe,
            "merge_count": len(decoded.merges),
            "mean_sim": round(sim_sum / max(1, decoded.doc_count), 5),
            "top_bigrams": list(decoded.top_bigrams)[:15],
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
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iters", type=int, default=3)
    parser.add_argument("--docs", type=int, default=3800)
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
