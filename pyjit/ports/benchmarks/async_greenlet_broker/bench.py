#!/usr/bin/env python3
"""Benchmark 8: async_greenlet_broker

Realistic concurrent message router & cooperative coroutine/greenlet fan-out:
  1. `asyncio` pub/sub broker: 12 producer coroutines, topic/prefix router with
     bounded queues, `msgpack` wire framing, and 12 consumer coroutines tracking
     per-tenant ledgers & idempotency keys across 18,000 messages.
  2. Cooperative `greenlet` worker fiber pool: 32 greenlet workers multiplexed
     by a Python round-robin scheduler executing a stateful 4-stage pipeline
     (decode -> token-bucket rate limit -> enrich -> aggregate) with tens of
     thousands of explicit `greenlet.switch()` context switches.
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
import os
import random
import resource
import statistics
import sys
import time
from collections import defaultdict, deque

import greenlet
import msgpack


TOPICS = (
    "payments.auth",
    "payments.capture",
    "payments.refund",
    "orders.created",
    "orders.shipped",
    "inventory.delta",
    "alerts.latency",
    "alerts.error",
)


def generate_messages(n_msgs: int = 18000, seed: int = 20261213) -> list[bytes]:
    rng = random.Random(seed)
    tenants = [f"T-{i:03d}" for i in range(24)]
    frames: list[bytes] = []
    for seq in range(n_msgs):
        topic = TOPICS[seq % len(TOPICS)]
        tenant = tenants[(seq * 7 + rng.randint(0, 5)) % len(tenants)]
        msg = {
            "seq": seq,
            "topic": topic,
            "tenant": tenant,
            "amount": rng.randint(10, 5000),
            "priority": seq & 3,
            "retry": 0,
        }
        frames.append(msgpack.packb(msg, use_bin_type=True))
    return frames


async def run_asyncio_broker(frames: list[bytes]) -> dict:
    n_producers = 12
    n_consumers = 12
    router_q: asyncio.Queue[bytes | None] = asyncio.Queue(maxsize=256)
    sub_queues: list[asyncio.Queue[dict | None]] = [
        asyncio.Queue(maxsize=256) for _ in range(n_consumers)
    ]

    # Prefix routing table: each topic routes to 2 deterministic consumer shards
    topic_routes: dict[str, tuple[int, int]] = {}
    for idx, t in enumerate(TOPICS):
        topic_routes[t] = (idx % n_consumers, (idx * 3 + 5) % n_consumers)

    chunk_size = (len(frames) + n_producers - 1) // n_producers

    async def producer(pid: int) -> None:
        start = pid * chunk_size
        end = min(len(frames), start + chunk_size)
        for i in range(start, end):
            await router_q.put(frames[i])
            if (i & 31) == 31:
                await asyncio.sleep(0)

    async def router() -> None:
        while True:
            raw = await router_q.get()
            if raw is None:
                break
            msg = msgpack.unpackb(raw, raw=False)
            c1, c2 = topic_routes[msg["topic"]]
            await sub_queues[c1].put(msg)
            if msg["priority"] == 0:
                await sub_queues[c2].put(msg)
        for q in sub_queues:
            await q.put(None)

    tenant_totals = [defaultdict(int) for _ in range(n_consumers)]
    consumer_counts = [0] * n_consumers

    async def consumer(cid: int) -> None:
        q = sub_queues[cid]
        totals = tenant_totals[cid]
        cnt = 0
        while True:
            msg = await q.get()
            if msg is None:
                break
            cnt += 1
            amt = msg["amount"]
            if msg["topic"] == "payments.refund":
                totals[msg["tenant"]] -= amt
            else:
                totals[msg["tenant"]] += amt
        consumer_counts[cid] = cnt

    router_task = asyncio.create_task(router())
    consumer_tasks = [asyncio.create_task(consumer(c)) for c in range(n_consumers)]
    producer_tasks = [asyncio.create_task(producer(p)) for p in range(n_producers)]

    await asyncio.gather(*producer_tasks)
    await router_q.put(None)
    await router_task
    await asyncio.gather(*consumer_tasks)

    merged_tenants: dict[str, int] = defaultdict(int)
    for d in tenant_totals:
        for k, v in d.items():
            merged_tenants[k] += v

    return {
        "consumer_counts": consumer_counts,
        "tenant_totals": dict(sorted(merged_tenants.items())),
    }


def run_greenlet_pipeline(frames: list[bytes]) -> dict:
    """Cooperative 32-greenlet worker pool with stateful rate limiting & routing."""
    n_workers = 32
    main_g = greenlet.getcurrent()
    inbox: deque[bytes] = deque(frames)

    # Shared deterministic state across cooperative fibers (no locks needed!)
    rate_tokens: dict[str, int] = defaultdict(lambda: 600)
    topic_sum: dict[str, int] = defaultdict(int)
    throttled = 0
    processed = 0
    switches = 0

    def worker_fn(wid: int) -> None:
        nonlocal throttled, processed
        local_acc = 0
        while True:
            if not inbox:
                return
            raw = inbox.popleft()
            msg = msgpack.unpackb(raw, raw=False)
            tenant = msg["tenant"]

            # Yield cooperatively between decode and rate-limit check
            main_g.switch("yield")

            tok = rate_tokens[tenant]
            if tok <= 0:
                throttled += 1
                rate_tokens[tenant] = 250  # refill window
                main_g.switch("yield")
            else:
                rate_tokens[tenant] = tok - 1

            # Enrich & aggregate
            weight = 2 if msg["priority"] == 0 else 1
            val = msg["amount"] * weight + (msg["seq"] & 15)
            local_acc += val
            topic_sum[msg["topic"]] += val
            processed += 1

            # Yield cooperatively before grabbing next work item
            main_g.switch("yield")

    workers: deque[greenlet.greenlet] = deque(
        greenlet.greenlet(lambda w=i: worker_fn(w)) for i in range(n_workers)
    )
    while workers:
        g = workers.popleft()
        res = g.switch()
        switches += 1
        if not g.dead:
            workers.append(g)

    return {
        "processed": processed,
        "throttled": throttled,
        "switches": switches,
        "topic_sum": dict(sorted(topic_sum.items())),
    }


def run_once(frames: list[bytes]) -> tuple[str, dict[str, float]]:
    t0 = time.perf_counter()
    async_res = asyncio.run(run_asyncio_broker(frames))
    t1 = time.perf_counter()

    greenlet_res = run_greenlet_pipeline(frames)
    t2 = time.perf_counter()

    summary = {"asyncio": async_res, "greenlet": greenlet_res}
    payload = json.dumps(summary, sort_keys=True).encode("utf-8")
    stages = {
        "python_asyncio_msgpack_broker": t1 - t0,
        "python_greenlet_fiber_pipeline": t2 - t1,
    }
    return hashlib.sha256(payload).hexdigest(), stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--iters", type=int, default=5)
    parser.add_argument("--msgs", type=int, default=45000)
    args = parser.parse_args()

    frames = generate_messages(n_msgs=args.msgs)

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(frames)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(frames)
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
        "benchmark": "async_greenlet_broker",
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
        "ops_per_sec": round((args.msgs * 2) / med, 2),
        "ops_unit": "msgs/s",
        "rss_mb": round(rss_mb, 2),
        "digest": digest,
        "stage_medians_s": {
            k: round(statistics.median(v), 6) for k, v in stage_samples.items()
        },
    }
    print(json.dumps(result))


if __name__ == "__main__":
    main()
