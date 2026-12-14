#!/usr/bin/env python3
"""Benchmark 1: api_json_validation

FastAPI/Starlette-style API request batch processing:
  1. Decode raw JSON request payloads with `orjson`.
  2. Validate & coerce nested schemas with `pydantic` v2 (Rust `pydantic-core` +
     Python field/model validators).
  3. Run realistic Python business rules (fraud scoring, tiered discounts,
     regional tax, inventory allocation, priority routing) with state carried
     across streamed deterministic batches.
  4. Encode response envelopes via `msgspec.Struct` + `msgspec.json.encode`
     and `orjson.dumps`.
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
from typing import Literal

import msgspec
import orjson
from pydantic import BaseModel, Field, field_validator, model_validator


REGIONS = ("US-CA", "US-NY", "US-TX", "US-WA", "EU-DE", "EU-FR", "UK-LDN", "JP-TYO")
TAX_RATES = {
    "US-CA": 0.0875,
    "US-NY": 0.08875,
    "US-TX": 0.0625,
    "US-WA": 0.065,
    "EU-DE": 0.19,
    "EU-FR": 0.20,
    "UK-LDN": 0.20,
    "JP-TYO": 0.10,
}
CURRENCIES = ("USD", "EUR", "GBP", "JPY")
FX_TO_USD = {"USD": 1.0, "EUR": 1.08, "GBP": 1.27, "JPY": 0.0067}
COUPONS = {
    "SAVE10": (0.10, 50.0),
    "VIP20": (0.20, 150.0),
    "WELCOME5": (0.05, 0.0),
    "FLASH15": (0.15, 100.0),
}
CATEGORIES = ("electronics", "apparel", "home", "books", "grocery", "digital")


class Address(BaseModel):
    street: str = Field(min_length=4, max_length=120)
    city: str = Field(min_length=2, max_length=60)
    region: str
    postal_code: str = Field(min_length=4, max_length=12)

    @field_validator("region")
    @classmethod
    def check_region(cls, v: str) -> str:
        v = v.strip().upper()
        if v not in TAX_RATES:
            raise ValueError(f"unsupported region: {v}")
        return v


class LineItem(BaseModel):
    sku: str = Field(min_length=4, max_length=24)
    category: Literal["electronics", "apparel", "home", "books", "grocery", "digital"]
    quantity: int = Field(ge=1, le=100)
    unit_price: float = Field(gt=0.0, le=50000.0)
    warehouse: str = Field(min_length=2, max_length=16)

    @field_validator("sku")
    @classmethod
    def normalize_sku(cls, v: str) -> str:
        return v.strip().upper()


class OrderRequest(BaseModel):
    order_id: str
    customer_id: str
    email: str
    tier: Literal["standard", "plus", "enterprise"]
    currency: Literal["USD", "EUR", "GBP", "JPY"]
    coupon: str | None = None
    account_age_days: int = Field(ge=0, le=5000)
    prior_chargebacks: int = Field(ge=0, le=20)
    shipping: Address
    items: list[LineItem] = Field(min_length=1, max_length=20)
    ip_risk_score: float = Field(ge=0.0, le=1.0)

    @field_validator("email")
    @classmethod
    def check_email(cls, v: str) -> str:
        s = v.strip().lower()
        if "@" not in s or "." not in s.split("@", 1)[1]:
            raise ValueError("invalid email")
        return s

    @model_validator(mode="after")
    def check_total_items(self) -> "OrderRequest":
        if sum(i.quantity for i in self.items) > 250:
            raise ValueError("order exceeds max unit count")
        return self


class OrderDecision(msgspec.Struct, frozen=True):
    order_id: str
    customer_id: str
    status: str
    priority: int
    subtotal_usd: float
    discount_usd: float
    tax_usd: float
    total_usd: float
    fraud_score: int
    fulfillment_hub: str
    item_count: int


def generate_payload_batches(
    batch_size: int = 15000,
    n_batches: int = 6,
    seed: int = 20261213,
) -> list[list[bytes]]:
    tiers = ("standard", "plus", "enterprise")
    warehouses = ("WH-WEST", "WH-EAST", "WH-CENTRAL", "WH-EU1", "WH-AP1")
    coupon_choices = [None, None, None, "SAVE10", "VIP20", "WELCOME5", "FLASH15"]
    batches: list[list[bytes]] = []

    for b in range(n_batches):
        rng = random.Random(seed + b * 9973)
        payloads: list[bytes] = []
        for idx in range(batch_size):
            region = rng.choice(REGIONS)
            currency = rng.choice(CURRENCIES)
            n_items = rng.randint(1, 6)
            items = []
            for _ in range(n_items):
                cat = rng.choice(CATEGORIES)
                base_price = {
                    "electronics": rng.uniform(45.0, 1200.0),
                    "apparel": rng.uniform(15.0, 220.0),
                    "home": rng.uniform(20.0, 450.0),
                    "books": rng.uniform(8.0, 65.0),
                    "grocery": rng.uniform(3.0, 45.0),
                    "digital": rng.uniform(5.0, 199.0),
                }[cat]
                items.append(
                    {
                        "sku": f" sku-{cat[:3]}-{rng.randint(1000, 9999)} ",
                        "category": cat,
                        "quantity": rng.randint(1, 5),
                        "unit_price": round(base_price, 2),
                        "warehouse": rng.choice(warehouses),
                    }
                )

            rec = {
                "order_id": f"ORD-{b:02d}-{idx:06d}",
                "customer_id": f"CUST-{rng.randint(1, 1800):05d}",
                "email": f"User{rng.randint(1, 9999)}@Example-{rng.randint(1, 20)}.com",
                "tier": rng.choice(tiers),
                "currency": currency,
                "coupon": rng.choice(coupon_choices),
                "account_age_days": rng.randint(0, 1800),
                "prior_chargebacks": 0 if rng.random() < 0.92 else rng.randint(1, 3),
                "shipping": {
                    "street": f"{rng.randint(10, 9999)} Market St Apt {rng.randint(1, 40)}",
                    "city": f"City{rng.randint(1, 50)}",
                    "region": region.lower(),
                    "postal_code": f"{rng.randint(10000, 99999)}",
                },
                "items": items,
                "ip_risk_score": round(rng.random() ** 2.2, 4),
            }
            payloads.append(orjson.dumps(rec))
        batches.append(payloads)
    return batches


def evaluate_order(
    order: OrderRequest,
    inventory: dict[str, int],
    customer_spend: dict[str, float],
) -> OrderDecision:
    fx = FX_TO_USD[order.currency]
    subtotal_usd = 0.0
    total_qty = 0
    has_electronics = False
    has_only_digital = True
    wh_counts: dict[str, int] = {}

    for item in order.items:
        line_usd = item.unit_price * item.quantity * fx
        subtotal_usd += line_usd
        total_qty += item.quantity
        if item.category == "electronics":
            has_electronics = True
        if item.category != "digital":
            has_only_digital = False
        wh = item.warehouse
        wh_counts[wh] = wh_counts.get(wh, 0) + item.quantity

    # Tier + coupon discount
    tier_rate = 0.0
    if order.tier == "enterprise":
        tier_rate = 0.08
    elif order.tier == "plus":
        tier_rate = 0.03

    coupon_rate = 0.0
    if order.coupon and order.coupon in COUPONS:
        c_rate, min_spend = COUPONS[order.coupon]
        if subtotal_usd >= min_spend:
            coupon_rate = c_rate

    eff_discount_rate = min(0.28, tier_rate + coupon_rate)
    discount_usd = subtotal_usd * eff_discount_rate
    taxable_usd = subtotal_usd - discount_usd
    tax_rate = 0.0 if has_only_digital else TAX_RATES[order.shipping.region]
    tax_usd = taxable_usd * tax_rate
    total_usd = taxable_usd + tax_usd

    # Fraud scoring rules
    fraud_score = int(order.ip_risk_score * 55.0)
    if order.prior_chargebacks > 0:
        fraud_score += 25 * order.prior_chargebacks
    if order.account_age_days < 14 and total_usd > 400.0:
        fraud_score += 22
    if has_electronics and total_usd > 1200.0 and order.tier == "standard":
        fraud_score += 15
    if customer_spend.get(order.customer_id, 0.0) > 5000.0:
        fraud_score = max(0, fraud_score - 12)

    # Inventory check & reservation
    stock_ok = True
    for item in order.items:
        avail = inventory.get(item.sku, 20)
        if avail < item.quantity:
            stock_ok = False
            break

    if fraud_score >= 70:
        status = "REVIEW_HOLD"
        priority = 3
    elif not stock_ok:
        status = "BACKORDERED"
        priority = 2
    else:
        status = "APPROVED"
        for item in order.items:
            inventory[item.sku] = inventory.get(item.sku, 20) - item.quantity
        customer_spend[order.customer_id] = (
            customer_spend.get(order.customer_id, 0.0) + total_usd
        )
        priority = 0 if order.tier == "enterprise" else (1 if order.tier == "plus" else 2)

    # Pick dominant fulfillment hub deterministically
    best_hub = "DIGITAL"
    if not has_only_digital:
        best_hub = min(wh_counts.items(), key=lambda kv: (-kv[1], kv[0]))[0]

    return OrderDecision(
        order_id=order.order_id,
        customer_id=order.customer_id,
        status=status,
        priority=priority,
        subtotal_usd=round(subtotal_usd, 2),
        discount_usd=round(discount_usd, 2),
        tax_usd=round(tax_usd, 2),
        total_usd=round(total_usd, 2),
        fraud_score=fraud_score,
        fulfillment_hub=best_hub,
        item_count=total_qty,
    )


def run_once(batches: list[list[bytes]]) -> tuple[str, dict[str, float]]:
    inventory: dict[str, int] = {}
    customer_spend: dict[str, float] = {}
    status_counts: dict[str, int] = {}
    revenue_cents = 0
    total_orders = 0

    t_decode = 0.0
    t_validate = 0.0
    t_rules = 0.0
    t_encode = 0.0

    h = hashlib.sha256()

    for payloads in batches:
        t0 = time.perf_counter()
        raw_objs = [orjson.loads(p) for p in payloads]
        t1 = time.perf_counter()

        orders = [OrderRequest.model_validate(obj) for obj in raw_objs]
        t2 = time.perf_counter()

        decisions: list[OrderDecision] = []
        for order in orders:
            dec = evaluate_order(order, inventory, customer_spend)
            decisions.append(dec)
            status_counts[dec.status] = status_counts.get(dec.status, 0) + 1
            if dec.status == "APPROVED":
                revenue_cents += round(dec.total_usd * 100)
        total_orders += len(decisions)
        t3 = time.perf_counter()

        encoded_batch = msgspec.json.encode(decisions)
        t4 = time.perf_counter()

        h.update(encoded_batch)
        t_decode += t1 - t0
        t_validate += t2 - t1
        t_rules += t3 - t2
        t_encode += t4 - t3
        del raw_objs, orders, decisions, encoded_batch

    t4a = time.perf_counter()
    summary_bytes = orjson.dumps(
        {
            "count": total_orders,
            "status_counts": status_counts,
            "revenue_cents": revenue_cents,
            "unique_skus_reserved": len(inventory),
            "unique_customers_approved": len(customer_spend),
        },
        option=orjson.OPT_SORT_KEYS,
    )
    t_encode += time.perf_counter() - t4a
    h.update(summary_bytes)

    stages = {
        "native_orjson_decode": t_decode,
        "pydantic_v2_validate": t_validate,
        "python_business_rules": t_rules,
        "native_msgspec_orjson_encode": t_encode,
    }
    return h.hexdigest(), stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iters", type=int, default=3)
    parser.add_argument("--batch-size", type=int, default=8000)
    parser.add_argument("--batches", type=int, default=9)
    args = parser.parse_args()

    batches = generate_payload_batches(batch_size=args.batch_size, n_batches=args.batches)
    total_orders = args.batch_size * args.batches

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(batches)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(batches)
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
        "benchmark": "api_json_validation",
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
        "ops_per_sec": round(total_orders / med, 2),
        "ops_unit": "orders/s",
        "rss_mb": round(rss_mb, 2),
        "digest": digest,
        "stage_medians_s": {
            k: round(statistics.median(v), 6) for k, v in stage_samples.items()
        },
    }
    print(json.dumps(result))


if __name__ == "__main__":
    main()
