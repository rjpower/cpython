#!/usr/bin/env python3
"""Benchmark 7: graph_config_policy

Real infrastructure/service dependency analyzer & policy engine:
  1. Parse a large multi-service YAML deployment manifest (500 services, teams,
     tiers, SLOs, dependencies, resource quotas) with `yaml.CSafeLoader` (libyaml).
  2. Build a 500-node service DAG with `networkx`, verify acyclicity, compute
     topological deployment waves, shortest latency paths from edge gateways,
     criticality/blast-radius (`ancestors`/`descendants`), and betweenness-style
     bottleneck centrality.
  3. Run a pure-Python organizational policy evaluator checking SLO propagation,
     tier isolation, blast-radius caps, team resource budgets, and canary waves.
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

import networkx as nx
import yaml


def generate_service_manifest(n_services: int = 500, seed: int = 20261213) -> str:
    rng = random.Random(seed)
    teams = [f"team-{t:02d}" for t in range(18)]
    zones = ("us-west", "us-east", "eu-central")

    # Assign services to tiers 0 (edge) -> 4 (core storage) so dependencies mostly flow downward
    services = []
    tier_nodes: dict[int, list[str]] = defaultdict(list)
    for i in range(n_services):
        if i < 25:
            tier = 0
        elif i < 110:
            tier = 1
        elif i < 260:
            tier = 2
        elif i < 410:
            tier = 3
        else:
            tier = 4
        name = f"svc-t{tier}-{i:03d}"
        tier_nodes[tier].append(name)
        services.append(
            {
                "name": name,
                "tier": tier,
                "team": rng.choice(teams),
                "zone": rng.choice(zones),
                "cpu_cores": rng.choice((1, 2, 4, 8, 16)),
                "mem_gb": rng.choice((2, 4, 8, 16, 32)),
                "slo_pct": rng.choice((99.5, 99.9, 99.95, 99.99)),
                "latency_ms": round(rng.uniform(1.5, 45.0), 2),
                "pii_access": rng.random() < 0.18,
                "deps": [],
            }
        )

    # Create DAG edges strictly from lower index to higher index (guarantees DAG!)
    for idx, svc in enumerate(services):
        tier = svc["tier"]
        if tier == 4:
            continue
        candidates = []
        for next_t in range(tier + 1, min(5, tier + 3)):
            candidates.extend(tier_nodes[next_t])
        k = rng.randint(1, min(5, len(candidates)))
        chosen = sorted(rng.sample(candidates, k))
        svc["deps"] = [
            {"target": dep, "rpc_ms": round(rng.uniform(0.5, 18.0), 2), "critical": rng.random() < 0.65}
            for dep in chosen
        ]

    manifest = {
        "version": "2026.12",
        "policies": {
            "max_blast_radius": 65,
            "max_team_cores": 220,
            "max_chain_latency_ms": 180.0,
            "tier0_min_slo": 99.9,
        },
        "services": services,
    }
    return yaml.safe_dump(manifest, sort_keys=True)


def run_once(manifest_yaml: str) -> tuple[str, dict[str, float]]:
    t0 = time.perf_counter()
    cfg = yaml.load(manifest_yaml, Loader=yaml.CSafeLoader)
    t1 = time.perf_counter()

    services = cfg["services"]
    policies = cfg["policies"]

    G = nx.DiGraph()
    svc_by_name: dict[str, dict] = {}
    for svc in services:
        name = svc["name"]
        svc_by_name[name] = svc
        G.add_node(
            name,
            tier=svc["tier"],
            team=svc["team"],
            slo=svc["slo_pct"],
            latency=svc["latency_ms"],
            pii=svc["pii_access"],
        )

    for svc in services:
        u = svc["name"]
        for dep in svc["deps"]:
            G.add_edge(
                u,
                dep["target"],
                weight=dep["rpc_ms"] + svc_by_name[dep["target"]]["latency_ms"],
                critical=dep["critical"],
            )

    assert nx.is_directed_acyclic_graph(G)
    topo_waves = [sorted(gen) for gen in nx.topological_generations(G)]

    # Shortest weighted latency paths from every tier-0 edge service
    edge_nodes = [s["name"] for s in services if s["tier"] == 0]
    shortest_reach: dict[str, dict[str, float]] = {}
    for src in edge_nodes:
        shortest_reach[src] = nx.single_source_dijkstra_path_length(G, src, weight="weight")

    # Blast radius (reverse ancestors = services affected if node fails) and transitive deps
    blast_radius: dict[str, int] = {}
    trans_deps: dict[str, int] = {}
    for node in G.nodes():
        blast_radius[node] = len(nx.ancestors(G, node))
        trans_deps[node] = len(nx.descendants(G, node))

    # Compute criticality via betweenness + weighted closeness centrality on the 500-node DAG
    centrality = nx.betweenness_centrality(G, normalized=True)
    pr = nx.closeness_centrality(G, distance="weight")
    t2 = time.perf_counter()

    # Pure-Python policy & SLO propagation engine
    violations: list[str] = []
    team_cores: dict[str, int] = defaultdict(int)
    team_mem: dict[str, int] = defaultdict(int)
    effective_slo: dict[str, float] = {}

    # Compute bottom-up effective availability along critical dependencies
    for wave in reversed(topo_waves):
        for name in wave:
            svc = svc_by_name[name]
            team_cores[svc["team"]] += svc["cpu_cores"]
            team_mem[svc["team"]] += svc["mem_gb"]

            avail = svc["slo_pct"] / 100.0
            for dep in svc["deps"]:
                if dep["critical"]:
                    dep_avail = effective_slo[dep["target"]]
                    avail *= dep_avail
                    # Tier isolation check: edge/tier0 must not directly depend on tier4 storage
                    if svc["tier"] == 0 and svc_by_name[dep["target"]]["tier"] >= 3:
                        violations.append(f"TIER_SKIP:{name}->{dep['target']}")
                    # PII leakage check: non-PII service depending critically on PII store
                    if (not svc["pii_access"]) and svc_by_name[dep["target"]]["pii_access"]:
                        violations.append(f"PII_BOUNDARY:{name}->{dep['target']}")
            effective_slo[name] = avail

            if blast_radius[name] > policies["max_blast_radius"]:
                violations.append(f"BLAST_CAP:{name}:{blast_radius[name]}")

    # Check edge SLOs and max chain latency
    max_chain_ms = policies["max_chain_latency_ms"]
    min_edge_slo = policies["tier0_min_slo"] / 100.0
    slow_paths = 0
    for src, dists in shortest_reach.items():
        if effective_slo[src] < min_edge_slo:
            violations.append(f"EDGE_SLO:{src}:{effective_slo[src]:.5f}")
        for dst, lat in dists.items():
            if lat > max_chain_ms:
                slow_paths += 1

    for team, cores in sorted(team_cores.items()):
        if cores > policies["max_team_cores"]:
            violations.append(f"TEAM_QUOTA:{team}:{cores}")

    top_critical = sorted(
        ((round(centrality[n], 6), round(pr[n], 6), blast_radius[n], n) for n in G.nodes()),
        key=lambda x: (-x[0], -x[1], -x[2], x[3]),
    )[:15]

    report = {
        "nodes": G.number_of_nodes(),
        "edges": G.number_of_edges(),
        "waves": [len(w) for w in topo_waves],
        "violation_count": len(violations),
        "violations_sample": sorted(violations)[:40],
        "slow_paths": slow_paths,
        "top_critical": top_critical,
        "team_cores": dict(sorted(team_cores.items())),
        "mean_trans_deps": round(sum(trans_deps.values()) / len(trans_deps), 4),
    }
    payload = json.dumps(report, sort_keys=True).encode("utf-8")
    t3 = time.perf_counter()

    stages = {
        "native_libyaml_load": t1 - t0,
        "python_networkx_dag_analysis": t2 - t1,
        "python_policy_slo_eval": t3 - t2,
    }
    return hashlib.sha256(payload).hexdigest(), stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--iters", type=int, default=5)
    parser.add_argument("--services", type=int, default=500)
    args = parser.parse_args()

    manifest_yaml = generate_service_manifest(n_services=args.services)

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(manifest_yaml)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(manifest_yaml)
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
        "benchmark": "graph_config_policy",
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
        "ops_per_sec": round(args.services / med, 2),
        "ops_unit": "services/s",
        "rss_mb": round(rss_mb, 2),
        "digest": digest,
        "stage_medians_s": {
            k: round(statistics.median(v), 6) for k, v in stage_samples.items()
        },
    }
    print(json.dumps(result))


if __name__ == "__main__":
    main()
