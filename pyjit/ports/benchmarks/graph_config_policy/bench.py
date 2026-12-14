#!/usr/bin/env python3
"""Benchmark 7: graph_config_policy

Real multi-region infrastructure/service dependency analyzer & policy engine:
  1. Parse 4 regional YAML deployment manifests (4 x 850 services = 3,400
     services, teams, tiers, SLOs, dependencies, quotas) with `yaml.CSafeLoader`
     (libyaml).
  2. Build each regional service DAG with `networkx`, verify acyclicity, compute
     topological deployment waves, shortest latency paths from edge gateways,
     blast-radius (`ancestors`/`descendants`), betweenness centrality, and
     weighted closeness centrality.
  3. Run a pure-Python organizational policy & failover simulation engine:
     bottom-up SLO propagation, tier isolation, PII boundary, team quotas,
     zone-outage degradation simulation, top-50 critical-node failover SLO
     propagation, and core-budgeted canary rollout planning.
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


def generate_service_manifests(
    n_services: int = 850, n_regions: int = 4, seed: int = 20261213
) -> list[str]:
    region_names = ("us-west", "us-east", "eu-central", "ap-northeast")
    manifests: list[str] = []

    for r in range(n_regions):
        rng = random.Random(seed + r * 4099)
        teams = [f"team-{t:02d}" for t in range(24)]
        zones = ("zone-a", "zone-b", "zone-c")

        t0_end = max(8, int(n_services * 0.05))
        t1_end = int(n_services * 0.22)
        t2_end = int(n_services * 0.52)
        t3_end = int(n_services * 0.82)

        services = []
        tier_nodes: dict[int, list[str]] = defaultdict(list)
        for i in range(n_services):
            if i < t0_end:
                tier = 0
            elif i < t1_end:
                tier = 1
            elif i < t2_end:
                tier = 2
            elif i < t3_end:
                tier = 3
            else:
                tier = 4
            name = f"svc-t{tier}-{i:04d}"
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

        # Strictly downward tier edges guarantee a DAG
        for svc in services:
            tier = svc["tier"]
            if tier == 4:
                continue
            candidates = []
            for next_t in range(tier + 1, min(5, tier + 3)):
                candidates.extend(tier_nodes[next_t])
            k = rng.randint(2, min(5, len(candidates)))
            chosen = sorted(rng.sample(candidates, k))
            svc["deps"] = [
                {
                    "target": dep,
                    "rpc_ms": round(rng.uniform(0.5, 18.0), 2),
                    "critical": rng.random() < 0.65,
                }
                for dep in chosen
            ]

        manifest = {
            "region": region_names[r % len(region_names)] + f"-{r}",
            "version": "2026.12",
            "policies": {
                "max_blast_radius": int(n_services * 0.12),
                "max_team_cores": 260,
                "max_chain_latency_ms": 180.0,
                "tier0_min_slo": 99.9,
                "canary_wave_max_cores": 180,
            },
            "services": services,
        }
        manifests.append(yaml.safe_dump(manifest, sort_keys=True))
    return manifests


def propagate_slo(
    topo_waves: list[list[str]],
    svc_by_name: dict[str, dict],
    degraded_nodes: dict[str, float] | None = None,
) -> dict[str, float]:
    eff: dict[str, float] = {}
    for wave in reversed(topo_waves):
        for name in wave:
            svc = svc_by_name[name]
            avail = svc["slo_pct"] / 100.0
            if degraded_nodes is not None and name in degraded_nodes:
                avail *= degraded_nodes[name]
            for dep in svc["deps"]:
                if dep["critical"]:
                    avail *= eff[dep["target"]]
            eff[name] = avail
    return eff


def run_once(manifests: list[str]) -> tuple[str, dict[str, float]]:
    t_yaml = 0.0
    t_nx = 0.0
    t_policy = 0.0
    region_reports: list[dict] = []

    for manifest_yaml in manifests:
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

        edge_nodes = [s["name"] for s in services if s["tier"] == 0]
        shortest_reach: dict[str, dict[str, float]] = {}
        for src in edge_nodes:
            shortest_reach[src] = nx.single_source_dijkstra_path_length(G, src, weight="weight")

        blast_radius: dict[str, int] = {}
        trans_deps: dict[str, int] = {}
        for node in G.nodes():
            blast_radius[node] = len(nx.ancestors(G, node))
            trans_deps[node] = len(nx.descendants(G, node))

        centrality = nx.betweenness_centrality(G, normalized=True)
        closeness = nx.closeness_centrality(G, distance="weight")
        t2 = time.perf_counter()

        # Pure-Python policy, zone-outage, top-50 failover & canary wave simulation
        violations: list[str] = []
        team_cores: dict[str, int] = defaultdict(int)
        team_mem: dict[str, int] = defaultdict(int)
        zone_nodes: dict[str, list[str]] = defaultdict(list)
        effective_slo: dict[str, float] = {}

        for wave in reversed(topo_waves):
            for name in wave:
                svc = svc_by_name[name]
                team_cores[svc["team"]] += svc["cpu_cores"]
                team_mem[svc["team"]] += svc["mem_gb"]
                zone_nodes[svc["zone"]].append(name)

                avail = svc["slo_pct"] / 100.0
                for dep in svc["deps"]:
                    if dep["critical"]:
                        avail *= effective_slo[dep["target"]]
                        if svc["tier"] == 0 and svc_by_name[dep["target"]]["tier"] >= 3:
                            violations.append(f"TIER_SKIP:{name}->{dep['target']}")
                        if (not svc["pii_access"]) and svc_by_name[dep["target"]]["pii_access"]:
                            violations.append(f"PII_BOUNDARY:{name}->{dep['target']}")
                effective_slo[name] = avail

                if blast_radius[name] > policies["max_blast_radius"]:
                    violations.append(f"BLAST_CAP:{name}:{blast_radius[name]}")

        max_chain_ms = policies["max_chain_latency_ms"]
        min_edge_slo = policies["tier0_min_slo"] / 100.0
        slow_paths = 0
        for src, dists in shortest_reach.items():
            if effective_slo[src] < min_edge_slo:
                violations.append(f"EDGE_SLO:{src}:{effective_slo[src]:.5f}")
            for _, lat in dists.items():
                if lat > max_chain_ms:
                    slow_paths += 1

        for team, cores in sorted(team_cores.items()):
            if cores > policies["max_team_cores"]:
                violations.append(f"TEAM_QUOTA:{team}:{cores}")

        # Zone-outage degradation simulation across all zones
        zone_outage_breaches: dict[str, int] = {}
        for z in sorted(zone_nodes):
            degraded = {n: 0.85 for n in zone_nodes[z]}
            eff_z = propagate_slo(topo_waves, svc_by_name, degraded)
            zone_outage_breaches[z] = sum(1 for e in edge_nodes if eff_z[e] < min_edge_slo)

        # Top-50 critical-node single-node failover simulation
        ranked_nodes = sorted(
            (
                (round(centrality[n], 6), round(closeness[n], 6), blast_radius[n], n)
                for n in G.nodes()
            ),
            key=lambda x: (-x[0], -x[1], -x[2], x[3]),
        )
        failover_slo_drop_sum = 0.0
        failover_breaches_total = 0
        for _, _, _, crit_node in ranked_nodes[:100]:
            eff_f = propagate_slo(topo_waves, svc_by_name, {crit_node: 0.90})
            for e in edge_nodes:
                drop = effective_slo[e] - eff_f[e]
                if drop > 0.0:
                    failover_slo_drop_sum += drop
                if eff_f[e] < min_edge_slo:
                    failover_breaches_total += 1

        # Canary rollout wave planner respecting per-batch core cap & zone diversity
        max_wave_cores = policies["canary_wave_max_cores"]
        canary_batches = 0
        single_zone_batches = 0
        for wave in reversed(topo_waves):
            cur_cores = 0
            cur_zones: set[str] = set()
            for name in wave:
                svc = svc_by_name[name]
                c = svc["cpu_cores"]
                if cur_cores > 0 and cur_cores + c > max_wave_cores:
                    canary_batches += 1
                    if len(cur_zones) < 2:
                        single_zone_batches += 1
                    cur_cores = 0
                    cur_zones = set()
                cur_cores += c
                cur_zones.add(svc["zone"])
            if cur_cores > 0:
                canary_batches += 1
                if len(cur_zones) < 2:
                    single_zone_batches += 1

        region_reports.append(
            {
                "region": cfg["region"],
                "nodes": G.number_of_nodes(),
                "edges": G.number_of_edges(),
                "waves": [len(w) for w in topo_waves],
                "violation_count": len(violations),
                "violations_sample": sorted(violations)[:30],
                "slow_paths": slow_paths,
                "zone_outage_breaches": zone_outage_breaches,
                "failover_breaches_total": failover_breaches_total,
                "failover_slo_drop_sum": round(failover_slo_drop_sum, 4),
                "canary_batches": [canary_batches, single_zone_batches],
                "top_critical": ranked_nodes[:12],
                "team_cores": dict(sorted(team_cores.items())),
                "mean_trans_deps": round(sum(trans_deps.values()) / len(trans_deps), 4),
            }
        )
        t3 = time.perf_counter()

        t_yaml += t1 - t0
        t_nx += t2 - t1
        t_policy += t3 - t2

    tp0 = time.perf_counter()
    payload = json.dumps({"regions": region_reports}, sort_keys=True).encode("utf-8")
    digest = hashlib.sha256(payload).hexdigest()
    t_policy += time.perf_counter() - tp0

    stages = {
        "native_libyaml_load": t_yaml,
        "python_networkx_dag_analysis": t_nx,
        "python_policy_slo_eval": t_policy,
    }
    return digest, stages


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iters", type=int, default=3)
    parser.add_argument("--services", type=int, default=1500)
    parser.add_argument("--regions", type=int, default=4)
    args = parser.parse_args()

    manifests = generate_service_manifests(n_services=args.services, n_regions=args.regions)
    total_services = args.services * args.regions

    digest = ""
    for _ in range(args.warmup):
        digest, _ = run_once(manifests)

    times: list[float] = []
    stage_samples: dict[str, list[float]] = {}
    for _ in range(args.iters):
        t0 = time.perf_counter()
        d, stages = run_once(manifests)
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
        "ops_per_sec": round(total_services / med, 2),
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
