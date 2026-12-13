#!/usr/bin/env python3
"""Benchmark 2: orm_sqlite_analytics

Real SQLAlchemy 2.0 (native Cython) + SQLite transactional analytics workload:
  1. Build a 4-table relational schema (User, Product, Order, OrderItem) in SQLite.
  2. Bulk insert users, products, orders, and line items via SQLAlchemy Session.
  3. Execute joined ORM queries with eager loading (`selectinload`/`joinedload`)
     and hydrate Python ORM entities.
  4. Run Python-side cohort retention, RFM segmentation, category margin rollup,
     and serialize a deterministic analytics report.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import random
import resource
import statistics
import sys
import time
from collections import defaultdict

from sqlalchemy import ForeignKey, Integer, Float, String, create_engine, select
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
    n_users: int = 400,
    n_products: int = 120,
    n_orders: int = 1800,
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


def run_once(seed_data) -> tuple[str, dict[str, float]]:
    users_rows, prod_rows, order_rows, item_rows = seed_data

    t0 = time.perf_counter()
    engine = create_engine("sqlite:///:memory:", future=True)
    Base.metadata.create_all(engine)

    with Session(engine) as session:
        session.add_all([User(**r) for r in users_rows])
        session.add_all([Product(**r) for r in prod_rows])
        session.add_all([Order(**r) for r in order_rows])
        session.add_all([OrderItem(**r) for r in item_rows])
        session.commit()
    t1 = time.perf_counter()

    with Session(engine) as session:
        stmt = (
            select(Order)
            .where(Order.status == "paid")
            .options(
                joinedload(Order.user),
                selectinload(Order.items).joinedload(OrderItem.product),
            )
            .order_by(Order.id)
        )
        paid_orders = session.scalars(stmt).unique().all()

        top_users_stmt = (
            select(User)
            .options(selectinload(User.orders))
            .order_by(User.id)
        )
        all_users = session.scalars(top_users_stmt).all()
        t2 = time.perf_counter()

        # Python-side cohort retention, RFM segmentation, and category margin rollup
        cohort_active: dict[tuple[int, int], set[int]] = defaultdict(set)
        cat_rev: dict[str, float] = defaultdict(float)
        cat_profit: dict[str, float] = defaultdict(float)
        region_rev: dict[str, float] = defaultdict(float)
        user_stats: dict[int, list[float]] = {}  # [last_month, freq, monetary]

        for order in paid_orders:
            u = order.user
            delta_m = order.order_month - u.cohort_month
            cohort_active[(u.cohort_month, delta_m)].add(u.id)

            mult = 1.0 - order.discount_pct
            order_total = 0.0
            for it in order.items:
                p = it.product
                rev = it.unit_price * it.quantity * mult
                cost = p.unit_cost * it.quantity
                order_total += rev
                cat_rev[p.category] += rev
                cat_profit[p.category] += rev - cost

            region_rev[u.region] += order_total
            st = user_stats.get(u.id)
            if st is None:
                user_stats[u.id] = [float(order.order_month), 1.0, order_total]
            else:
                if order.order_month > st[0]:
                    st[0] = float(order.order_month)
                st[1] += 1.0
                st[2] += order_total

        rfm_buckets: dict[str, int] = defaultdict(int)
        for u in all_users:
            st = user_stats.get(u.id)
            if st is None:
                rfm_buckets["dormant"] += 1
                continue
            recency = 24 - int(st[0])
            freq = int(st[1])
            monetary = st[2]
            score = (
                (3 if recency <= 2 else (2 if recency <= 6 else 1))
                + (3 if freq >= 6 else (2 if freq >= 3 else 1))
                + (3 if monetary >= 4000.0 else (2 if monetary >= 1500.0 else 1))
            )
            if score >= 8:
                rfm_buckets["champion"] += 1
            elif score >= 6:
                rfm_buckets["loyal"] += 1
            elif score >= 4:
                rfm_buckets["regular"] += 1
            else:
                rfm_buckets["at_risk"] += 1

        report = {
            "paid_orders": len(paid_orders),
            "cohort_cells": {
                f"{cm}:{dm}": len(uids)
                for (cm, dm), uids in sorted(cohort_active.items())
            },
            "category_metrics": {
                c: {
                    "rev": round(cat_rev[c], 2),
                    "profit": round(cat_profit[c], 2),
                    "margin_pct": round(100.0 * cat_profit[c] / cat_rev[c], 3),
                }
                for c in sorted(cat_rev)
            },
            "region_rev": {r: round(v, 2) for r, v in sorted(region_rev.items())},
            "rfm_buckets": dict(sorted(rfm_buckets.items())),
        }
        payload = json.dumps(report, sort_keys=True).encode("utf-8")
    t3 = time.perf_counter()
    engine.dispose()

    stages = {
        "orm_seed_and_commit": t1 - t0,
        "orm_query_and_hydrate": t2 - t1,
        "python_cohort_rfm_analytics": t3 - t2,
    }
    return hashlib.sha256(payload).hexdigest(), stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--iters", type=int, default=5)
    parser.add_argument("--orders", type=int, default=1800)
    args = parser.parse_args()

    seed_data = generate_seed_data(n_orders=args.orders)
    total_rows = sum(len(x) for x in seed_data)

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(seed_data)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(seed_data)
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
