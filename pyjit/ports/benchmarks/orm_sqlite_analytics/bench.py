#!/usr/bin/env python3
"""Benchmark 2: orm_sqlite_analytics

Real SQLAlchemy 2.0 (native Cython) + pysqlite3 (system libsqlite3.so.0)
transactional analytics workload:
  1. Build a 4-table relational schema (User, Product, Order, OrderItem) in
     in-memory SQLite via `pysqlite3` (`PRAGMA secure_delete=OFF`) and bulk
     seed users, products, orders, and line items once per run.
  2. Run 4 multi-join ORM query + targeted transactional update waves with
     eager loading (`selectinload`/`joinedload`) hydrating Python ORM entities.
  3. Run expanded Python-side cohort retention, net dollar retention, RFM
     segmentation, LTV & churn risk scoring, category/region/tier margin
     rollups, product category affinity pairs, and basket anomaly detection.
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

import pysqlite3.dbapi2 as pysqlite3_dbapi
from sqlalchemy import Float, ForeignKey, Integer, String, create_engine, event, select
from sqlalchemy.orm import (
    DeclarativeBase,
    Mapped,
    Session,
    joinedload,
    mapped_column,
    relationship,
    selectinload,
)


class Base(DeclarativeBase):
    pass


class User(Base):
    __tablename__ = "users"
    id: Mapped[int] = mapped_column(Integer, primary_key=True)
    cohort_month: Mapped[int] = mapped_column(Integer, index=True)
    region: Mapped[str] = mapped_column(String(16))
    tier: Mapped[str] = mapped_column(String(16))
    orders: Mapped[list["Order"]] = relationship(back_populates="user")


class Product(Base):
    __tablename__ = "products"
    id: Mapped[int] = mapped_column(Integer, primary_key=True)
    sku: Mapped[str] = mapped_column(String(24), unique=True)
    category: Mapped[str] = mapped_column(String(24), index=True)
    unit_cost: Mapped[float] = mapped_column(Float)
    unit_price: Mapped[float] = mapped_column(Float)


class Order(Base):
    __tablename__ = "orders"
    id: Mapped[int] = mapped_column(Integer, primary_key=True)
    user_id: Mapped[int] = mapped_column(ForeignKey("users.id"), index=True)
    order_month: Mapped[int] = mapped_column(Integer, index=True)
    status: Mapped[str] = mapped_column(String(16), index=True)
    discount_pct: Mapped[float] = mapped_column(Float)
    user: Mapped[User] = relationship(back_populates="orders")
    items: Mapped[list["OrderItem"]] = relationship(back_populates="order")


class OrderItem(Base):
    __tablename__ = "order_items"
    id: Mapped[int] = mapped_column(Integer, primary_key=True)
    order_id: Mapped[int] = mapped_column(ForeignKey("orders.id"), index=True)
    product_id: Mapped[int] = mapped_column(ForeignKey("products.id"), index=True)
    quantity: Mapped[int] = mapped_column(Integer)
    unit_price: Mapped[float] = mapped_column(Float)
    order: Mapped[Order] = relationship(back_populates="items")
    product: Mapped[Product] = relationship()


def generate_seed_data(
    n_users: int = 1200,
    n_products: int = 300,
    n_orders: int = 4500,
    seed: int = 20261213,
):
    rng = random.Random(seed)
    regions = ("US-W", "US-E", "EU-C", "AP-N")
    tiers = ("free", "pro", "enterprise")
    categories = ("compute", "storage", "network", "analytics", "security", "ai")

    users = [
        {
            "id": uid,
            "cohort_month": rng.randint(1, 12),
            "region": rng.choice(regions),
            "tier": rng.choice(tiers),
        }
        for uid in range(1, n_users + 1)
    ]

    products = []
    prod_prices: dict[int, float] = {}
    for pid in range(1, n_products + 1):
        cost = round(rng.uniform(5.0, 220.0), 2)
        margin = rng.uniform(1.25, 2.4)
        price = round(cost * margin, 2)
        prod_prices[pid] = price
        products.append(
            {
                "id": pid,
                "sku": f"PRD-{pid:04d}",
                "category": rng.choice(categories),
                "unit_cost": cost,
                "unit_price": price,
            }
        )

    orders = []
    items = []
    item_id = 1
    statuses = ("paid", "paid", "paid", "paid", "refunded", "pending")
    for oid in range(1, n_orders + 1):
        u = users[rng.randrange(n_users)]
        order_month = min(24, u["cohort_month"] + rng.randint(0, 12))
        orders.append(
            {
                "id": oid,
                "user_id": u["id"],
                "order_month": order_month,
                "status": rng.choice(statuses),
                "discount_pct": round(rng.choice((0.0, 0.0, 0.05, 0.10, 0.15)), 2),
            }
        )
        n_lines = rng.randint(1, 5)
        for _ in range(n_lines):
            pid = rng.randint(1, n_products)
            items.append(
                {
                    "id": item_id,
                    "order_id": oid,
                    "product_id": pid,
                    "quantity": rng.randint(1, 8),
                    "unit_price": prod_prices[pid],
                }
            )
            item_id += 1

    return users, products, orders, items


def analyze_wave(
    wave_idx: int,
    paid_orders: list[Order],
    all_users: list[User],
    rolling_ltv: dict[int, float],
) -> dict:
    cohort_active: dict[tuple[int, int], set[int]] = defaultdict(set)
    cohort_rev: dict[tuple[int, int], float] = defaultdict(float)
    cat_rev: dict[str, float] = defaultdict(float)
    cat_profit: dict[str, float] = defaultdict(float)
    cat_qty: dict[str, int] = defaultdict(int)
    region_tier_rev: dict[tuple[str, str], float] = defaultdict(float)
    pair_affinity: dict[tuple[str, str], int] = defaultdict(int)
    sku_pair_affinity: dict[tuple[str, str], int] = defaultdict(int)
    sku_rev: dict[str, float] = defaultdict(float)
    user_order_months: dict[int, list[int]] = defaultdict(list)
    # [first_month, last_month, freq, monetary, profit, total_items, discount_sum]
    user_stats: dict[int, list[float]] = {}
    order_baskets: list[tuple[int, str, float, float, int]] = []

    for order in paid_orders:
        u = order.user
        delta_m = order.order_month - u.cohort_month
        key_c = (u.cohort_month, delta_m)
        cohort_active[key_c].add(u.id)
        user_order_months[u.id].append(order.order_month)

        mult = 1.0 - order.discount_pct
        order_total = 0.0
        order_profit = 0.0
        order_qty = 0
        cats_seen: list[str] = []
        skus_seen: list[str] = []

        for it in order.items:
            p = it.product
            rev = it.unit_price * it.quantity * mult
            cost = p.unit_cost * it.quantity
            prof = rev - cost
            order_total += rev
            order_profit += prof
            order_qty += it.quantity
            cat = p.category
            cat_rev[cat] += rev
            cat_profit[cat] += prof
            cat_qty[cat] += it.quantity
            sku_rev[p.sku] += rev
            if cat not in cats_seen:
                cats_seen.append(cat)
            if p.sku not in skus_seen:
                skus_seen.append(p.sku)

        # Category & SKU co-purchase affinity pairs
        if len(cats_seen) > 1:
            cats_seen.sort()
            nc = len(cats_seen)
            for i in range(nc):
                ci = cats_seen[i]
                for j in range(i + 1, nc):
                    pair_affinity[(ci, cats_seen[j])] += 1
        if len(skus_seen) > 1:
            skus_seen.sort()
            ns = len(skus_seen)
            for i in range(ns):
                si = skus_seen[i]
                for j in range(i + 1, ns):
                    sku_pair_affinity[(si, skus_seen[j])] += 1

        cohort_rev[key_c] += order_total
        region_tier_rev[(u.region, u.tier)] += order_total
        order_baskets.append((order.id, u.tier, order_total, order.discount_pct, order_qty))

        st = user_stats.get(u.id)
        om = float(order.order_month)
        if st is None:
            user_stats[u.id] = [om, om, 1.0, order_total, order_profit, float(order_qty), order.discount_pct]
        else:
            if om < st[0]:
                st[0] = om
            if om > st[1]:
                st[1] = om
            st[2] += 1.0
            st[3] += order_total
            st[4] += order_profit
            st[5] += float(order_qty)
            st[6] += order.discount_pct

    # Basket anomaly detection via per-tier mean/stddev z-scores
    tier_sum: dict[str, float] = defaultdict(float)
    tier_sq: dict[str, float] = defaultdict(float)
    tier_cnt: dict[str, int] = defaultdict(int)
    for _, tier, tot, _, _ in order_baskets:
        tier_sum[tier] += tot
        tier_sq[tier] += tot * tot
        tier_cnt[tier] += 1

    tier_stats: dict[str, tuple[float, float]] = {}
    for tier, cnt in tier_cnt.items():
        mu = tier_sum[tier] / cnt
        var = max(1e-6, (tier_sq[tier] / cnt) - mu * mu)
        tier_stats[tier] = (mu, math.sqrt(var))

    anomaly_count = 0
    high_discount_anomalies = 0
    for _, tier, tot, disc, qty in order_baskets:
        mu, sd = tier_stats[tier]
        z = (tot - mu) / sd
        if z > 2.2 or (disc >= 0.15 and qty >= 14):
            anomaly_count += 1
            if disc >= 0.10:
                high_discount_anomalies += 1

    # RFM segmentation + 12-month predicted LTV + churn risk scoring
    rfm_buckets: dict[str, int] = defaultdict(int)
    churn_high = 0
    churn_med = 0
    total_pred_ltv = 0.0
    horizon_month = 21 + wave_idx

    for u in all_users:
        st = user_stats.get(u.id)
        if st is None:
            rfm_buckets["dormant"] += 1
            churn_high += 1
            continue
        first_m, last_m, freq, monetary, profit, total_items, disc_sum = st
        recency = max(0, horizon_month - int(last_m))
        active_span = max(1.0, last_m - first_m + 1.0)
        monthly_rate = freq / active_span
        aov = monetary / freq
        avg_disc = disc_sum / freq

        # Exponential decay survival + tier multiplier -> predicted 12m LTV
        tier_mult = 1.25 if u.tier == "enterprise" else (1.08 if u.tier == "pro" else 0.92)
        churn_prob = 1.0 - math.exp(-0.18 * recency - 0.35 * avg_disc + 0.08 * min(freq, 8.0))
        churn_prob = min(0.99, max(0.01, churn_prob))
        pred_12m = aov * monthly_rate * 12.0 * (1.0 - churn_prob) * tier_mult
        prev_ltv = rolling_ltv.get(u.id, pred_12m)
        blended_ltv = 0.65 * pred_12m + 0.35 * prev_ltv
        rolling_ltv[u.id] = blended_ltv
        total_pred_ltv += blended_ltv

        if churn_prob >= 0.65:
            churn_high += 1
        elif churn_prob >= 0.35:
            churn_med += 1

        score = (
            (3 if recency <= 2 else (2 if recency <= 6 else 1))
            + (3 if freq >= 5 else (2 if freq >= 3 else 1))
            + (3 if monetary >= 4500.0 else (2 if monetary >= 1800.0 else 1))
        )
        if score >= 8:
            rfm_buckets["champion"] += 1
        elif score >= 6:
            rfm_buckets["loyal"] += 1
        elif score >= 4:
            rfm_buckets["regular"] += 1
        else:
            rfm_buckets["at_risk"] += 1

    # Net dollar retention (NDR) per cohort month relative to delta_m == 0
    ndr_summary: dict[str, float] = {}
    for cm in range(1, 13):
        base_rev = cohort_rev.get((cm, 0), 0.0)
        if base_rev > 0.0:
            later_rev = sum(cohort_rev.get((cm, dm), 0.0) for dm in range(1, 13))
            ndr_summary[str(cm)] = round(later_rev / base_rev, 4)

    top_skus = sorted(sku_rev.items(), key=lambda kv: (-round(kv[1], 2), kv[0]))[:10]
    top_pairs = sorted(pair_affinity.items(), key=lambda kv: (-kv[1], kv[0]))[:10]
    top_sku_pairs = sorted(sku_pair_affinity.items(), key=lambda kv: (-kv[1], kv[0]))[:10]
    # Per-user inter-purchase cadence volatility
    cadence_irregular = 0
    for uid, ms in user_order_months.items():
        if len(ms) >= 3:
            ms.sort()
            gaps = [ms[i + 1] - ms[i] for i in range(len(ms) - 1)]
            mean_g = sum(gaps) / len(gaps)
            var_g = sum((g - mean_g) * (g - mean_g) for g in gaps) / len(gaps)
            if math.sqrt(var_g) > 2.5:
                cadence_irregular += 1

    return {
        "wave": wave_idx,
        "paid_orders": len(paid_orders),
        "cohort_cells": len(cohort_active),
        "ndr": ndr_summary,
        "category_metrics": {
            c: {
                "rev": round(cat_rev[c], 2),
                "profit": round(cat_profit[c], 2),
                "qty": cat_qty[c],
                "margin_pct": round(100.0 * cat_profit[c] / cat_rev[c], 3) if cat_rev[c] else 0.0,
            }
            for c in sorted(cat_rev)
        },
        "region_tier_rev": {
            f"{r}:{t}": round(v, 2) for (r, t), v in sorted(region_tier_rev.items())
        },
        "rfm_buckets": dict(sorted(rfm_buckets.items())),
        "churn_high": churn_high,
        "churn_med": churn_med,
        "total_pred_ltv": round(total_pred_ltv, 2),
        "anomalies": [anomaly_count, high_discount_anomalies],
        "top_skus": [[k, round(v, 2)] for k, v in top_skus],
        "top_pairs": [[f"{a}+{b}", cnt] for (a, b), cnt in top_pairs],
        "top_sku_pairs": [[f"{a}+{b}", cnt] for (a, b), cnt in top_sku_pairs],
        "cadence_irregular": cadence_irregular,
    }


def run_once(seed_data, n_waves: int = 4) -> tuple[str, dict[str, float]]:
    users_rows, prod_rows, order_rows, item_rows = seed_data

    t0 = time.perf_counter()
    engine = create_engine("sqlite+pysqlite:///:memory:", module=pysqlite3_dbapi, future=True)

    @event.listens_for(engine, "connect")
    def _set_sqlite_pragmas(dbapi_conn, _connection_record):
        cur = dbapi_conn.cursor()
        cur.execute("PRAGMA secure_delete=OFF")
        cur.close()

    Base.metadata.create_all(engine)

    with Session(engine) as session:
        session.add_all([User(**r) for r in users_rows])
        session.add_all([Product(**r) for r in prod_rows])
        session.add_all([Order(**r) for r in order_rows])
        session.add_all([OrderItem(**r) for r in item_rows])
        session.commit()
    t_seed = time.perf_counter() - t0

    t_query = 0.0
    t_analytics = 0.0
    rolling_ltv: dict[int, float] = {}
    wave_reports: list[dict] = []

    for wave in range(n_waves):
        tq0 = time.perf_counter()
        with Session(engine) as session:
            # Wave transactional mutation: settle a slice of pending orders & grant loyalty rebates
            pending_stmt = (
                select(Order)
                .where(Order.status == "pending")
                .where((Order.id % n_waves) == wave)
                .order_by(Order.id)
            )
            pending_orders = session.scalars(pending_stmt).all()
            for po in pending_orders:
                po.status = "paid"
                po.discount_pct = min(0.20, round(po.discount_pct + 0.02, 2))
            if pending_orders:
                session.commit()

            # Multi-join eager hydration for paid orders up to wave horizon
            max_month = 18 + wave * 2
            stmt = (
                select(Order)
                .where(Order.status == "paid")
                .where(Order.order_month <= max_month)
                .options(
                    joinedload(Order.user),
                    selectinload(Order.items).joinedload(OrderItem.product),
                )
                .order_by(Order.id)
            )
            paid_orders = session.scalars(stmt).unique().all()

            users_stmt = (
                select(User)
                .options(selectinload(User.orders))
                .order_by(User.id)
            )
            all_users = session.scalars(users_stmt).all()
            tq1 = time.perf_counter()

            # Expanded Python analytics (cohort/NDR/RFM/LTV/churn/affinity/anomaly)
            w_rep = analyze_wave(wave, paid_orders, all_users, rolling_ltv)
            wave_reports.append(w_rep)
            ta1 = time.perf_counter()

        t_query += tq1 - tq0
        t_analytics += ta1 - tq1

    tp0 = time.perf_counter()
    payload = json.dumps({"waves": wave_reports}, sort_keys=True).encode("utf-8")
    digest = hashlib.sha256(payload).hexdigest()
    t_analytics += time.perf_counter() - tp0
    engine.dispose()

    stages = {
        "orm_seed_and_commit": t_seed,
        "orm_query_and_hydrate": t_query,
        "python_cohort_rfm_analytics": t_analytics,
    }
    return digest, stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iters", type=int, default=3)
    parser.add_argument("--users", type=int, default=1200)
    parser.add_argument("--products", type=int, default=300)
    parser.add_argument("--orders", type=int, default=4500)
    parser.add_argument("--waves", type=int, default=6)
    args = parser.parse_args()

    seed_data = generate_seed_data(
        n_users=args.users,
        n_products=args.products,
        n_orders=args.orders,
    )
    total_rows = sum(len(x) for x in seed_data) * args.waves

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(seed_data, n_waves=args.waves)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(seed_data, n_waves=args.waves)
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
        "benchmark": "orm_sqlite_analytics",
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
        "ops_per_sec": round(total_rows / med, 2),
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
