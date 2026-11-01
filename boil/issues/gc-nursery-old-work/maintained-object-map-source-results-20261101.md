# Maintained object-map inventory source candidate

2026-11-01. Source only, awaiting exact independent review and a separate
native grant. Work started at 05:45:27 UTC; the first runtime port was applied
before 05:47:11. Source ceiling 06:16, checkpoint 06:00 and hard GC deadline
15:14:44 UTC remain unchanged. No C compiler, target, workload or timing ran.

Base `417a9443a599e879c76c34c13ae76943bd6f6b3e` has the same non-boil tree as
qualified runtime `e9e10d5b503eaf219797a5db44766eeab6fad4dc`. Design PRIMARY
`maintained-object-map-port-design-20261101.md` SHA
`6a7982abc29c79f2f50c2d5c48550330b091a808a11e9acf64dedacdf47f0a7b`
and the coordinator's root review authorize this bounded source attempt.
The old c43 source, rejected spans, VM0 products and every prior receipt stay
unchanged. Their source acceptance is not acceptance of this port.

The four production iterator/route/cleanup hunks reuse reviewed c43. The
maintained `live_walk_block` classifier is byte-identical, with none of 47cc's
fault selector, diagnostic ledger, nursery adoption or cadence. Allocator,
collector lifecycle, interpreter state and mimalloc files are unchanged.
OBJECT/GC page visits enumerate committed initialized starts; MEM pages retain
their route, huge singleton payloads are not scanned, and abandoned ownership
uses the existing allocator API. A rejected page falls back only to the cold
allocator-based keep-everything clear; outer failure rejects its death array.
No registry, allocator policy or collector switch is added.

The new debug-only witness observes actual production work. Its scoped context
is rejected for reentry, active collection, enabled automatic GC or young
admission. The unchanged classifier must clear actual marks and produce a
nonempty death-record prefix. Independent allocator block counts must observe
initial MARKED and SHALLOW objects before production page visitation. The
wrapper counts actual flag clears and requires positive non-underflowing
remainders before consuming the trigger and aborting. Once the allocator
visitor unwinds, independent true-block counts must match those exact positive
remainders and the real DEAD prefix before cleanup receives witness credit.
They then observe zero remaining MARKED/SHALLOW after
cold clearing, the same nonempty DEAD prefix before rollback, and zero flags
after outer rollback. The prefix array is discarded; `_PyGC_TraceLiveMark`
returns failure, so the unchanged caller cannot dispatch its deaths. Unavailable
counts remain -1. No header flags are manufactured and no missing witness retries.
No allocator or abandoned-page visitor is entered recursively. Self-review
caught and removed an initial nested-count design before source freeze.

An ordinary opaque extension frame interleaves 4,096 unrooted empty lists with
4,096 volatile-rooted lists explicitly untracked for the existing constructor
SHALLOW contract. Every initialized held list regains normal tracking on error
and success. The core exported hook performs forced manual collection even
when automatic GC is disabled; the extension never calls hidden `_PyGC_Collect`.
The context is removed before result construction. The core precisely roots
the result dict and every inserted integer, and the module roots the returned
result through cleanup. Native code must prove the intended opaque-frame
classification: positive SHALLOW and death-prefix observations are mandatory,
not assumed from source. The following fixed fault-free major must reclaim
garbage, advance successful major statistics and preserve the rooted payload.

Five prepared methods under `test.test_gc.ObjectMapInventoryTests` produce
seven source-assembled children: actual failed prefix, ordinary comparison,
huge singleton, exited-thread page and three missing/stale/boundary negatives.
The comparison is major-only with OFF/N0 and young admission disabled; it no
longer inherits 47cc's nursery prelude. Missing same-page keeper or abandoned
page remains a failure. Release skips only
`test_object_map_inventory_clears_real_failed_prefix` because its hook is debug
only. Existing five `MinimalNurseryTests` retain their explicit experimental
enable/restore and should accompany focused frame/lifecycle/OOM controls in
the first native selection; no default nursery is enabled by this patch.

Host evidence is under `build/object-map-maintained-source`: 22 root methods
(21 ordinary passes, one existing expected failure), three root source audits
with zero errors, seven assembled child AST compilations, seven structural guard
mutations rejected and an actual missing-result-root mutation rejected. Release
source projections match c43's iterator and the maintained mark-failure policy.
These are source/structure/root-checker evidence, not executed GC behavior.
The first root audit rejected bulk field-based varargs as possible borrows;
explicit casts did not resolve it, so packaging now uses a scalar snapshot and
precisely rooted dictionary construction. The first host projection check
incorrectly stripped inherited debug blocks only on the candidate; its retained
script and corrected symmetric comparison record that host-check failure.

Native emitted-path inspection and elapsed benefit remain open. This removes
allocator free-map reconstruction, not all inventory/classification: the old
12.1377% umbrella and 1.1473% allocator leaf are historical observations, not
speedup forecasts. Use one selected compiler/backend for fresh focused feedback;
do not repeat a GCC/backend matrix. Any future pilot needs a fresh exact binding,
fixed predeclared samples, independent outcome review and the 15:14:44 cutoff.
