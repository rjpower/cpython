#!/usr/bin/env python3
"""Benchmark 5: ml_tabular_workflow

Real tabular ML & scientific feature engineering + CV workflow
(`numpy` + `scipy` + `scikit-learn` on Fortran/OpenBLAS base):
  1. Pure-Python feature engineering over 3,000 raw heterogeneous tabular
     records (missing-value imputation, rolling customer aggregates, frequency
     encoding, interaction terms, categorical hashing -> dense NumPy + SciPy CSR).
  2. 3-fold cross-validation fitting `Ridge`, `KMeans`, and
     `RandomForestClassifier` (single-threaded deterministic) + `scipy.stats.spearmanr`.
  3. Pure-Python ROC-AUC (trapezoidal), calibration ECE bins, threshold sweep,
     and per-segment confusion matrix aggregation.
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
from collections import defaultdict

os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")
os.environ.setdefault("OMP_NUM_THREADS", "1")
os.environ.setdefault("MKL_NUM_THREADS", "1")

import numpy as np
from scipy import sparse, stats
from sklearn.cluster import KMeans
from sklearn.ensemble import RandomForestClassifier
from sklearn.linear_model import Ridge


def generate_raw_records(n_rows: int = 3000, seed: int = 20261213) -> list[dict]:
    rng = random.Random(seed)
    segments = ("smb", "midmarket", "enterprise", "consumer")
    channels = ("organic", "paid_search", "partner", "direct", "referral")
    devices = ("desktop", "mobile", "tablet")
    countries = ("US", "DE", "GB", "FR", "JP", "CA", "AU", "BR")

    records: list[dict] = []
    for i in range(n_rows):
        seg = rng.choice(segments)
        chan = rng.choice(channels)
        dev = rng.choice(devices)
        ctry = rng.choice(countries)
        acct_id = f"A-{rng.randint(1, 350):04d}"

        sessions = rng.randint(1, 60)
        spend = round(rng.gammavariate(2.2, 45.0), 2) if rng.random() > 0.04 else None
        latency = round(rng.uniform(18.0, 420.0), 2) if rng.random() > 0.03 else None
        tickets = rng.randint(0, 8)
        tenure = rng.randint(1, 1200)
        usage_ratio = round(rng.random(), 4)

        # Latent conversion / retention signal
        logit = (
            -0.6
            + 0.025 * sessions
            + 0.004 * (spend if spend is not None else 75.0)
            - 0.003 * (latency if latency is not None else 180.0)
            - 0.28 * tickets
            + 0.0012 * tenure
            + 1.3 * usage_ratio
            + (0.45 if seg == "enterprise" else (-0.2 if seg == "consumer" else 0.1))
            + (0.25 if chan in ("organic", "partner") else -0.1)
            + rng.gauss(0.0, 0.75)
        )
        prob = 1.0 / (1.0 + math.exp(-logit))
        label = 1 if prob >= 0.52 else 0
        target_reg = round(max(0.0, 12.0 + 0.65 * (spend or 70.0) + 1.8 * sessions - 4.5 * tickets + rng.gauss(0.0, 8.0)), 3)

        records.append(
            {
                "row_id": i,
                "account_id": acct_id,
                "segment": seg,
                "channel": chan,
                "device": dev,
                "country": ctry,
                "sessions": sessions,
                "spend": spend,
                "latency_ms": latency,
                "tickets": tickets,
                "tenure_days": tenure,
                "usage_ratio": usage_ratio,
                "label": label,
                "target_ltv": target_reg,
            }
        )
    return records


def build_features(records: list[dict]):
    # Pass 1: medians & frequency maps in pure Python
    spends = sorted(r["spend"] for r in records if r["spend"] is not None)
    lats = sorted(r["latency_ms"] for r in records if r["latency_ms"] is not None)
    med_spend = spends[len(spends) // 2]
    med_lat = lats[len(lats) // 2]

    acct_counts: dict[str, int] = defaultdict(int)
    acct_spend_sum: dict[str, float] = defaultdict(float)
    cat_freq: dict[tuple[str, str], int] = defaultdict(int)

    for r in records:
        sp = r["spend"] if r["spend"] is not None else med_spend
        aid = r["account_id"]
        acct_counts[aid] += 1
        acct_spend_sum[aid] += sp
        cat_freq[("seg", r["segment"])] += 1
        cat_freq[("chan", r["channel"])] += 1
        cat_freq[("ctry", r["country"])] += 1

    n = len(records)
    n_dense = 14
    X_dense = np.empty((n, n_dense), dtype=np.float64)
    y_cls = np.empty(n, dtype=np.int64)
    y_reg = np.empty(n, dtype=np.float64)

    # Sparse one-hot feature hashing (32 buckets)
    rows_idx: list[int] = []
    cols_idx: list[int] = []
    vals: list[float] = []

    seg_vocab = {"smb": 0, "midmarket": 1, "enterprise": 2, "consumer": 3}
    chan_vocab = {"organic": 4, "paid_search": 5, "partner": 6, "direct": 7, "referral": 8}
    dev_vocab = {"desktop": 9, "mobile": 10, "tablet": 11}
    ctry_vocab = {"US": 12, "DE": 13, "GB": 14, "FR": 15, "JP": 16, "CA": 17, "AU": 18, "BR": 19}

    for i, r in enumerate(records):
        sp = r["spend"] if r["spend"] is not None else med_spend
        lat = r["latency_ms"] if r["latency_ms"] is not None else med_lat
        sess = float(r["sessions"])
        tix = float(r["tickets"])
        ten = float(r["tenure_days"])
        ur = float(r["usage_ratio"])
        aid = r["account_id"]
        ac = float(acct_counts[aid])
        acct_mean_sp = acct_spend_sum[aid] / ac

        X_dense[i, 0] = sess
        X_dense[i, 1] = sp
        X_dense[i, 2] = math.log1p(sp)
        X_dense[i, 3] = lat
        X_dense[i, 4] = tix
        X_dense[i, 5] = ten
        X_dense[i, 6] = ur
        X_dense[i, 7] = sp / (sess + 1.0)
        X_dense[i, 8] = tix / (sess + 1.0)
        X_dense[i, 9] = sess * ur
        X_dense[i, 10] = acct_mean_sp
        X_dense[i, 11] = ac
        X_dense[i, 12] = cat_freq[("seg", r["segment"])] / n
        X_dense[i, 13] = cat_freq[("chan", r["channel"])] / n

        y_cls[i] = r["label"]
        y_reg[i] = r["target_ltv"]

        for col in (
            seg_vocab[r["segment"]],
            chan_vocab[r["channel"]],
            dev_vocab[r["device"]],
            ctry_vocab[r["country"]],
        ):
            rows_idx.append(i)
            cols_idx.append(col)
            vals.append(1.0)

    # Standardize dense features
    mean = X_dense.mean(axis=0)
    std = X_dense.std(axis=0) + 1e-8
    X_std = (X_dense - mean) / std
    X_sparse = sparse.csr_matrix((vals, (rows_idx, cols_idx)), shape=(n, 20), dtype=np.float64)
    X_full = np.hstack([X_std, X_sparse.toarray()])
    return X_full, y_cls, y_reg


def compute_roc_auc_python(y_true: list[int], y_score: list[float]) -> float:
    pairs = sorted(zip(y_score, y_true), key=lambda x: x[0], reverse=True)
    n_pos = sum(y_true)
    n_neg = len(y_true) - n_pos
    if n_pos == 0 or n_neg == 0:
        return 0.5
    tp = 0
    fp = 0
    prev_tpr = 0.0
    prev_fpr = 0.0
    auc = 0.0
    for _, yt in pairs:
        if yt == 1:
            tp += 1
        else:
            fp += 1
        tpr = tp / n_pos
        fpr = fp / n_neg
        auc += (fpr - prev_fpr) * (tpr + prev_tpr) * 0.5
        prev_tpr = tpr
        prev_fpr = fpr
    return auc


def run_once(records: list[dict]) -> tuple[str, dict[str, float]]:
    t0 = time.perf_counter()
    X, y_cls, y_reg = build_features(records)
    t1 = time.perf_counter()

    n = len(records)
    oof_probs = np.zeros(n, dtype=np.float64)
    oof_preds = np.zeros(n, dtype=np.float64)
    n_folds = 3

    for fold in range(n_folds):
        val_mask = (np.arange(n) % n_folds) == fold
        tr_mask = ~val_mask
        X_tr, X_val = X[tr_mask], X[val_mask]
        y_cls_tr = y_cls[tr_mask]
        y_reg_tr = y_reg[tr_mask]

        rf = RandomForestClassifier(
            n_estimators=24,
            max_depth=8,
            min_samples_leaf=4,
            n_jobs=1,
            random_state=42 + fold,
        )
        rf.fit(X_tr, y_cls_tr)
        oof_probs[val_mask] = rf.predict_proba(X_val)[:, 1]

        ridge = Ridge(alpha=1.5)
        ridge.fit(X_tr, y_reg_tr)
        oof_preds[val_mask] = ridge.predict(X_val)

    km = KMeans(n_clusters=5, n_init=4, max_iter=50, random_state=42)
    cluster_ids = km.fit_predict(X[:, :14])
    spearman_rho = float(stats.spearmanr(y_reg, oof_preds).statistic)
    t2 = time.perf_counter()

    # Pure-Python evaluation metrics: ROC-AUC, ECE calibration, threshold sweep, per-segment confusion
    y_true_list = y_cls.tolist()
    y_prob_list = oof_probs.tolist()
    y_reg_list = y_reg.tolist()
    y_pred_list = oof_preds.tolist()

    auc = compute_roc_auc_python(y_true_list, y_prob_list)

    # 10-bin Expected Calibration Error
    bin_cnt = [0] * 10
    bin_prob = [0.0] * 10
    bin_pos = [0] * 10
    for yt, yp in zip(y_true_list, y_prob_list):
        b = min(9, int(yp * 10.0))
        bin_cnt[b] += 1
        bin_prob[b] += yp
        bin_pos[b] += yt
    ece = 0.0
    for b in range(10):
        if bin_cnt[b] > 0:
            ece += (bin_cnt[b] / n) * abs((bin_pos[b] / bin_cnt[b]) - (bin_prob[b] / bin_cnt[b]))

    # Threshold sweep for best F1
    best_f1 = 0.0
    best_th = 0.5
    for th_i in range(25, 76, 5):
        th = th_i / 100.0
        tp = fp = fn = 0
        for yt, yp in zip(y_true_list, y_prob_list):
            pred = 1 if yp >= th else 0
            if pred == 1 and yt == 1:
                tp += 1
            elif pred == 1 and yt == 0:
                fp += 1
            elif pred == 0 and yt == 1:
                fn += 1
        f1 = (2.0 * tp) / (2 * tp + fp + fn) if (2 * tp + fp + fn) else 0.0
        if f1 > best_f1:
            best_f1 = f1
            best_th = th

    # Per-segment RMSE and cluster histogram
    seg_sqerr: dict[str, float] = defaultdict(float)
    seg_cnt: dict[str, int] = defaultdict(int)
    for rec, yr, yp in zip(records, y_reg_list, y_pred_list):
        s = rec["segment"]
        diff = yr - yp
        seg_sqerr[s] += diff * diff
        seg_cnt[s] += 1

    cluster_hist = [0] * 5
    for c in cluster_ids.tolist():
        cluster_hist[c] += 1
    t3 = time.perf_counter()

    summary = {
        "auc": round(auc, 5),
        "ece": round(ece, 5),
        "best_th": best_th,
        "best_f1": round(best_f1, 5),
        "spearman_rho": round(spearman_rho, 5),
        "seg_rmse": {
            s: round(math.sqrt(seg_sqerr[s] / seg_cnt[s]), 3) for s in sorted(seg_cnt)
        },
        "cluster_hist": sorted(cluster_hist),
    }
    digest = hashlib.sha256(json.dumps(summary, sort_keys=True).encode("utf-8")).hexdigest()
    stages = {
        "python_feature_engineering": t1 - t0,
        "native_sklearn_scipy_cv": t2 - t1,
        "python_eval_calibration": t3 - t2,
    }
    return digest, stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--iters", type=int, default=5)
    parser.add_argument("--rows", type=int, default=5000)
    args = parser.parse_args()

    records = generate_raw_records(n_rows=args.rows)

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(records)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(records)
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
        "benchmark": "ml_tabular_workflow",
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
        "ops_per_sec": round(args.rows / med, 2),
        "ops_unit": "rows/s",
        "rss_mb": round(rss_mb, 2),
        "digest": digest,
        "stage_medians_s": {
            k: round(statistics.median(v), 6) for k, v in stage_samples.items()
        },
    }
    print(json.dumps(result))


if __name__ == "__main__":
    main()
