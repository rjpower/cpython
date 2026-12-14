#!/usr/bin/env python3
"""Benchmark 5: ml_tabular_workflow

Real tabular ML & scientific feature engineering + CV workflow
(`numpy` + `scipy` + `scikit-learn` on Fortran/OpenBLAS base):
  1. Pure-Python feature engineering over 35,000 heterogeneous tabular records
     (missing-value imputation, per-account causal rolling stats, out-of-fold
     smoothed target & frequency encoding, quantile bins, pairwise feature
     interactions, deterministic sparse feature hashing -> dense NumPy + SciPy CSR).
  2. 3-fold cross-validation fitting `RandomForestClassifier(n_estimators=16,
     max_depth=7)`, `Ridge`, `KMeans` (single-threaded deterministic) +
     `scipy.stats.spearmanr`.
  3. Pure-Python ROC-AUC (trapezoidal), 10-bin ECE calibration, 50-point
     threshold sweep, and per-(segment, country) slice AUC/ECE/RMSE evaluation.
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


def _det_bucket(s: str, n_buckets: int) -> int:
    h = 2166136261
    for ch in s:
        h = ((h ^ ord(ch)) * 16777619) & 0xFFFFFFFF
    return h % n_buckets


def _quantile_bin(val: float, cuts: list[float]) -> int:
    lo = 0
    hi = len(cuts)
    while lo < hi:
        mid = (lo + hi) // 2
        if val < cuts[mid]:
            hi = mid
        else:
            lo = mid + 1
    return lo


def generate_raw_records(n_rows: int = 35000, seed: int = 20261213) -> list[dict]:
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
        acct_id = f"A-{rng.randint(1, 1200):04d}"

        sessions = rng.randint(1, 60)
        spend = round(rng.gammavariate(2.2, 45.0), 2) if rng.random() > 0.04 else None
        latency = round(rng.uniform(18.0, 420.0), 2) if rng.random() > 0.03 else None
        tickets = rng.randint(0, 8)
        tenure = rng.randint(1, 1200)
        usage_ratio = round(rng.random(), 4)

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
        target_reg = round(
            max(
                0.0,
                12.0
                + 0.65 * (spend or 70.0)
                + 1.8 * sessions
                - 4.5 * tickets
                + rng.gauss(0.0, 8.0),
            ),
            3,
        )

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
    n = len(records)
    # Pass 1: medians, decile cuts, category frequencies, and OOF smoothed target encoding
    spends = sorted(r["spend"] for r in records if r["spend"] is not None)
    lats = sorted(r["latency_ms"] for r in records if r["latency_ms"] is not None)
    med_spend = spends[len(spends) // 2]
    med_lat = lats[len(lats) // 2]

    spend_cuts = [spends[(len(spends) * q) // 10] for q in range(1, 10)]
    lat_cuts = [lats[(len(lats) * q) // 10] for q in range(1, 10)]

    cat_freq: dict[tuple[str, str], int] = defaultdict(int)
    # Out-of-fold target encoding accumulators (3 folds)
    te_sc_sum: dict[tuple[int, str, str], float] = defaultdict(float)
    te_sc_cnt: dict[tuple[int, str, str], int] = defaultdict(int)
    te_cd_sum: dict[tuple[int, str, str], float] = defaultdict(float)
    te_cd_cnt: dict[tuple[int, str, str], int] = defaultdict(int)
    te_sc_tot_sum: dict[tuple[str, str], float] = defaultdict(float)
    te_sc_tot_cnt: dict[tuple[str, str], int] = defaultdict(int)
    te_cd_tot_sum: dict[tuple[str, str], float] = defaultdict(float)
    te_cd_tot_cnt: dict[tuple[str, str], int] = defaultdict(int)

    pos_total = 0
    for i, r in enumerate(records):
        seg = r["segment"]
        chan = r["channel"]
        ctry = r["country"]
        dev = r["device"]
        lbl = r["label"]
        fold = i % 3
        pos_total += lbl

        cat_freq[("seg", seg)] += 1
        cat_freq[("chan", chan)] += 1
        cat_freq[("ctry", ctry)] += 1
        cat_freq[("dev", dev)] += 1

        sc = (seg, chan)
        cd = (ctry, dev)
        te_sc_tot_sum[sc] += lbl
        te_sc_tot_cnt[sc] += 1
        te_cd_tot_sum[cd] += lbl
        te_cd_tot_cnt[cd] += 1
        te_sc_sum[(fold, seg, chan)] += lbl
        te_sc_cnt[(fold, seg, chan)] += 1
        te_cd_sum[(fold, ctry, dev)] += lbl
        te_cd_cnt[(fold, ctry, dev)] += 1

    global_prior = pos_total / max(1, n)
    smooth_m = 20.0

    # Pass 2: causal per-account rolling stats, quantile bins, pairwise interactions, sparse hashing
    n_dense = 22
    X_dense = np.empty((n, n_dense), dtype=np.float64)
    y_cls = np.empty(n, dtype=np.int64)
    y_reg = np.empty(n, dtype=np.float64)

    # [count, spend_sum, spend_sq, ticket_sum, usage_sum]
    acct_roll: dict[str, list[float]] = {}

    rows_idx: list[int] = []
    cols_idx: list[int] = []
    vals: list[float] = []

    seg_vocab = {"smb": 0, "midmarket": 1, "enterprise": 2, "consumer": 3}
    chan_vocab = {"organic": 4, "paid_search": 5, "partner": 6, "direct": 7, "referral": 8}
    dev_vocab = {"desktop": 9, "mobile": 10, "tablet": 11}
    ctry_vocab = {"US": 12, "DE": 13, "GB": 14, "FR": 15, "JP": 16, "CA": 17, "AU": 18, "BR": 19}
    # 16 hashed interaction buckets -> columns 20..35 (total 36 sparse cols)
    n_sparse = 36

    inv_n = 1.0 / n
    for i, r in enumerate(records):
        sp = r["spend"] if r["spend"] is not None else med_spend
        lat = r["latency_ms"] if r["latency_ms"] is not None else med_lat
        sess = float(r["sessions"])
        tix = float(r["tickets"])
        ten = float(r["tenure_days"])
        ur = float(r["usage_ratio"])
        seg = r["segment"]
        chan = r["channel"]
        ctry = r["country"]
        dev = r["device"]
        aid = r["account_id"]

        # Causal per-account rolling aggregates (before updating with current row)
        st = acct_roll.get(aid)
        if st is None:
            roll_cnt = 0.0
            roll_sp_mean = med_spend
            roll_sp_std = 0.0
            roll_tix_rate = 0.0
            roll_ur_mean = 0.5
            acct_roll[aid] = [1.0, sp, sp * sp, tix, ur]
        else:
            roll_cnt = st[0]
            roll_sp_mean = st[1] / roll_cnt
            roll_var = max(0.0, (st[2] / roll_cnt) - roll_sp_mean * roll_sp_mean)
            roll_sp_std = math.sqrt(roll_var)
            roll_tix_rate = st[3] / roll_cnt
            roll_ur_mean = st[4] / roll_cnt
            st[0] = roll_cnt + 1.0
            st[1] += sp
            st[2] += sp * sp
            st[3] += tix
            st[4] += ur

        # Out-of-fold smoothed target encodings
        fold = i % 3
        sc_c = te_sc_tot_cnt[(seg, chan)] - te_sc_cnt[(fold, seg, chan)]
        sc_s = te_sc_tot_sum[(seg, chan)] - te_sc_sum[(fold, seg, chan)]
        te_sc = (sc_s + smooth_m * global_prior) / (sc_c + smooth_m)

        cd_c = te_cd_tot_cnt[(ctry, dev)] - te_cd_cnt[(fold, ctry, dev)]
        cd_s = te_cd_tot_sum[(ctry, dev)] - te_cd_sum[(fold, ctry, dev)]
        te_cd = (cd_s + smooth_m * global_prior) / (cd_c + smooth_m)

        sp_bin = float(_quantile_bin(sp, spend_cuts))
        lat_bin = float(_quantile_bin(lat, lat_cuts))
        log_sp = math.log1p(sp)

        X_dense[i, 0] = sess
        X_dense[i, 1] = sp
        X_dense[i, 2] = log_sp
        X_dense[i, 3] = lat
        X_dense[i, 4] = tix
        X_dense[i, 5] = ten
        X_dense[i, 6] = ur
        X_dense[i, 7] = sp / (sess + 1.0)
        X_dense[i, 8] = tix / (sess + 1.0)
        X_dense[i, 9] = sess * ur
        X_dense[i, 10] = roll_sp_mean
        X_dense[i, 11] = roll_sp_std
        X_dense[i, 12] = roll_cnt
        X_dense[i, 13] = roll_tix_rate
        X_dense[i, 14] = sp / (roll_sp_mean + 1.0)
        X_dense[i, 15] = log_sp * (tix + 1.0)
        X_dense[i, 16] = sess / (ten + 30.0)
        X_dense[i, 17] = sp_bin
        X_dense[i, 18] = lat_bin
        X_dense[i, 19] = te_sc
        X_dense[i, 20] = te_cd
        X_dense[i, 21] = (cat_freq[("seg", seg)] + cat_freq[("chan", chan)]) * inv_n + (ur - roll_ur_mean)

        y_cls[i] = r["label"]
        y_reg[i] = r["target_ltv"]

        h1 = 20 + _det_bucket(f"{seg}:{chan}", 16)
        h2 = 20 + _det_bucket(f"{ctry}:{dev}:{int(sp_bin)}", 16)
        for col in (
            seg_vocab[seg],
            chan_vocab[chan],
            dev_vocab[dev],
            ctry_vocab[ctry],
            h1,
            h2,
        ):
            rows_idx.append(i)
            cols_idx.append(col)
            vals.append(1.0)

    mean = X_dense.mean(axis=0)
    std = X_dense.std(axis=0) + 1e-8
    X_std = (X_dense - mean) / std
    X_sparse = sparse.csr_matrix((vals, (rows_idx, cols_idx)), shape=(n, n_sparse), dtype=np.float64)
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
    inv_pos = 1.0 / n_pos
    inv_neg = 1.0 / n_neg
    for _, yt in pairs:
        if yt == 1:
            tp += 1
        else:
            fp += 1
        tpr = tp * inv_pos
        fpr = fp * inv_neg
        auc += (fpr - prev_fpr) * (tpr + prev_tpr) * 0.5
        prev_tpr = tpr
        prev_fpr = fpr
    return auc


def compute_ece_python(y_true: list[int], y_prob: list[float], n_bins: int = 10) -> float:
    n = len(y_true)
    if n == 0:
        return 0.0
    bin_cnt = [0] * n_bins
    bin_prob = [0.0] * n_bins
    bin_pos = [0] * n_bins
    for yt, yp in zip(y_true, y_prob):
        b = int(yp * n_bins)
        if b >= n_bins:
            b = n_bins - 1
        elif b < 0:
            b = 0
        bin_cnt[b] += 1
        bin_prob[b] += yp
        bin_pos[b] += yt
    ece = 0.0
    inv_n = 1.0 / n
    for b in range(n_bins):
        cnt = bin_cnt[b]
        if cnt > 0:
            ece += (cnt * inv_n) * abs((bin_pos[b] / cnt) - (bin_prob[b] / cnt))
    return ece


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
            n_estimators=20,
            max_depth=7,
            min_samples_leaf=8,
            n_jobs=1,
            random_state=42 + fold,
        )
        rf.fit(X_tr, y_cls_tr)
        oof_probs[val_mask] = rf.predict_proba(X_val)[:, 1]

        ridge = Ridge(alpha=1.5)
        ridge.fit(X_tr, y_reg_tr)
        oof_preds[val_mask] = ridge.predict(X_val)

    km = KMeans(n_clusters=6, n_init=4, max_iter=40, random_state=42)
    cluster_ids = km.fit_predict(X[:, :22])
    spearman_rho = float(stats.spearmanr(y_reg, oof_preds).statistic)
    t2 = time.perf_counter()

    # Pure-Python evaluation metrics: ROC-AUC, ECE, 50-pt threshold sweep, per-(segment, country) slices
    y_true_list = y_cls.tolist()
    y_prob_list = oof_probs.tolist()
    y_reg_list = y_reg.tolist()
    y_pred_list = oof_preds.tolist()

    auc = compute_roc_auc_python(y_true_list, y_prob_list)
    ece = compute_ece_python(y_true_list, y_prob_list, n_bins=10)

    # 50-point threshold sweep for best F1
    best_f1 = 0.0
    best_th = 0.5
    for th_i in range(25, 75):
        th = th_i / 100.0
        tp = fp = fn = 0
        for yt, yp in zip(y_true_list, y_prob_list):
            if yp >= th:
                if yt == 1:
                    tp += 1
                else:
                    fp += 1
            elif yt == 1:
                fn += 1
        denom = 2 * tp + fp + fn
        f1 = (2.0 * tp) / denom if denom else 0.0
        if f1 > best_f1:
            best_f1 = f1
            best_th = th

    # Per-(segment, country) slice AUC, ECE, and RMSE
    slice_y_true: dict[tuple[str, str], list[int]] = defaultdict(list)
    slice_y_prob: dict[tuple[str, str], list[float]] = defaultdict(list)
    slice_sqerr: dict[tuple[str, str], float] = defaultdict(float)
    seg_sqerr: dict[str, float] = defaultdict(float)
    seg_cnt: dict[str, int] = defaultdict(int)

    for rec, yt, yp, yr, ypr in zip(records, y_true_list, y_prob_list, y_reg_list, y_pred_list):
        s = rec["segment"]
        k = (s, rec["country"])
        slice_y_true[k].append(yt)
        slice_y_prob[k].append(yp)
        diff = yr - ypr
        d2 = diff * diff
        slice_sqerr[k] += d2
        seg_sqerr[s] += d2
        seg_cnt[s] += 1

    slice_metrics: dict[str, list[float]] = {}
    for k in sorted(slice_y_true):
        yt_s = slice_y_true[k]
        yp_s = slice_y_prob[k]
        s_auc = compute_roc_auc_python(yt_s, yp_s)
        s_ece = compute_ece_python(yt_s, yp_s, n_bins=10)
        s_rmse = math.sqrt(slice_sqerr[k] / len(yt_s))
        slice_metrics[f"{k[0]}:{k[1]}"] = [round(s_auc, 4), round(s_ece, 4), round(s_rmse, 2)]

    cluster_hist = [0] * 6
    for c in cluster_ids.tolist():
        cluster_hist[c] += 1
    t3 = time.perf_counter()

    summary = {
        "auc": round(auc, 4),
        "ece": round(ece, 4),
        "best_th": best_th,
        "best_f1": round(best_f1, 4),
        "spearman_rho": round(spearman_rho, 4),
        "seg_rmse": {
            s: round(math.sqrt(seg_sqerr[s] / seg_cnt[s]), 2) for s in sorted(seg_cnt)
        },
        "slice_metrics": slice_metrics,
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
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iters", type=int, default=3)
    parser.add_argument("--rows", type=int, default=45000)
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
