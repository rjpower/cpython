# Object-map inventory source prototype

State: source review; no build, target, benchmark or native probe has run.
Base47ccf35e21a94fde9351d1c2e4571bf207257a4c. Coordinator grant01:00–01:30UTC
on2026-11-01; first runtime edit01:02:19UTC, checkpoint reported01:09:16UTC.
Hard source freeze01:30UTC and overall04:18:11UTC remain unchanged.

Accepted design: PRIMARY gc-nursery-old-work/object-map-inventory-proposal-20261101.md
SHA1411d4567bc1a85f124b6631a570a15e016b0ae6a19c061ada83957551bbbfe2;
independent review reviews/object-map-inventory-design-20261101-v1.md
SHAf239f65584f8efdd99bfdf5e42d9b2d0bf80055efd4f0688ef67ed317c2fdac3.
These are exact separately held coordinator artifacts, not source acceptance.

## Change and scope

`live_walk_heaps` now visits domain/thread OBJECT/GC pages through existing
false-block allocator APIs and scans their initialized-object map words.
Object-route selection is separate from the false visit flag. MEM-page
discovery, abandoned subprocess locking/free collection and existing classifier
`live_walk_block` remain intact. Singleton huge pages test one canonical start;
ordinary pages mask committed bounds, skip absent chunks and validate debug
offset/canonical stride before passing an object to the classifier. No allocator,
registry, write barrier, age policy, scheduling or enable switch is added.

New helpers carry precise-frame annotations and pass the host C root checker;
actual compiler outlining/linked audits remain unexecuted. Bitmap consumption
allocates nothing. Classifier/dead-array OOM and all lifecycle work remain on
the existing paths. The generic callback may still compile to an indirect
per-object call: elimination of that machine cost is not claimed without
emitted evidence. Removing free-list reconstruction is the concrete source
change; the historical12.138% inventory/classification bucket is not recoverable
time by assertion. The explicit allocator-leaf example was1.1473% sampled CPU.

## Necessary failure-cleanup refinement

A new geometry/overflow rejection could stop an inventory prefix before all
MARKED bits were cleared. On a failed walk with a mark result, the wrapper now
uses the independent allocator block visitor in keep-everything mode solely
to clear remaining marks; the outer failure still rejects the death array.
This cold cleanup also serves diagnostic root walks. It cannot select a legacy
collector, reset debt, promote objects or sweep. No successful collection takes
that path. Its native failure/mark-bit witness remains required.

## Independent oracle and finite fixture

`gc_object_map_inventory(known, fault=0)` is a private C test entry, not a
collection control. It records only address/usable-size/tag tuples through
the old allocator block API and the new map-page API. Both share membership
gating; therefore it separately checks initialized publication, a raw block's
clear bit, and actual free clearing. The known rooted object must be listed
exactly once; the freed address must be absent from the reference.

Two uniquely owned one-item tuples contain only immortal None. A same-page
live keeper must be observed before the target is freed. Both capture arrays
are reserved first. Until capture/comparison and synthetic-bit restoration,
there is no Python allocation, callback, collection, buffer reservation or
header inspection. In-place heapsort avoids libc qsort's possible allocation.
The stale start is written through its already-existing map word and cleared
on every return from the capture walks. Scratch arrays never become roots.
Failure to obtain the same-page keeper is an explicit missing-witness failure,
not a silently passing test or a retry.

Fault1 omits the known populated word from candidate capture; fault2 clips its
page before the known block; fault3 injects the exact freed start while the
reference allocator excludes that storage. Every mismatch is address-only and
precedes any object classifier. A subsequent fault0 comparison must match.
These are local oracle controls; there is no permanent production fault flag.

## Checks and unexecuted obligations

Host-only: modified C/header precise-root check passed; four new test methods
produce six fully assembled source-derived child strings, all compiled without
execution. Receipts and exact child bodies are under build/object-map-source.
No handler/generator source changed. Final source capsule names exact inputs,
checks and committed HEAD separately.

New IDs under `test.test_gc.NurseryTests`:

- test_object_map_inventory_matches_allocator: one child, major/minor snapshots,
  mixed cells/tuples/bytes and known/free/raw/same-page checks.
- test_object_map_inventory_rejects_missing_and_stale_starts: three children,
  faults1/2/3, mismatch plus subsequent exact positive comparison.
- test_object_map_inventory_huge_singleton: one child,40MiB bytes, named singleton
  and at least two map chunks; no payload-sized map scan.
- test_object_map_inventory_abandoned_thread: one child, named4097-byte object
  retained after thread exit; actual heap=NULL abandoned-page witness required.

Before native activation independently review the exact source and finite
helpers. First feedback must bind actual debug offsets/OFF/retain/KILL extras,
roots and child PIDs, prove no ordinary object true-block callbacks, and retain
missing fixture witnesses as failures. Include existing segment/raw/huge checks,
private tuple in-place/failed/moving realloc and free/reuse tests, real minor and
major lifecycle/finalization/weakref/native-owner tests, inventory/preparation
OOM recovery and canonical stale-root controls. The new address oracle does
not by itself prove weakrefs, constructor readiness or C pointer lifetimes.

The stale/boundary oracle validates mismatch detection, not arbitrary production
map corruption recovery. A complete supported publication/free audit remains
an acceptance gate. No speedup, complete root proof, qualification or landing
is claimed. Elapsed benefit versus matched parent remains a separate decision.
