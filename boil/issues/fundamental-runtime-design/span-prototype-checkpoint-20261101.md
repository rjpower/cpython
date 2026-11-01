# Stable-span source checkpoint

Grant: 2026-11-01 02:51–04:21 UTC. Isolated branch
`boil/gc-integrated-spans`, base `5ece3dc211a3cae1a4aadc8aac41826f9c133e61`.
The worktree was clean before edits. First source edits occurred between the
recorded 02:51:45 and 02:54:19 host clock reads. This is source preparation;
no compiler, target, workload, census or timing has run.

## Ownership and routing at the 03:21 checkpoint

The route is `coroutine_span_route`, a scoped integer beside a genuine
`current_object_heap` pointer. Both typed allocation helpers restore it on
return, including failure. `collect_pass` saves, clears and restores it across
collection callbacks and queue execution. The backend consumes it once.
Admission requires the entire default allocator tuple, or the entire default
debug tuple and its entire underlying default tuple. Unknown wrappers forward
to normal object allocation; they cannot smuggle their own raw allocation
into the cohort. Oversize/reservation failure also uses that normal path.
The existing unbound-thread fallback/report remains a baseline limitation;
this policy never puts that case in NOSCAN storage.

Backing uses the existing attached thread's NOSCAN heap after its explicit
thread-id check. Actual base/extent is indexed, without assuming 64 KiB
alignment. Domain descriptors outlive detached threads; they retain no heap
or thread pointer. Existing NOSCAN abandonment and cross-thread `mi_free`
own backing lifetime. The slot allocator uses class-indexed nonfull lists,
free-word bitmaps, `mi_ctz` and an integer cursor; it does not search payloads.

The headerless lookup returns outside / owned-invalid / allocated extent.
It distinguishes client object from raw debug base, and allocation from the
existing publication bitmap. Bad boundaries, free slots and span tail never
fall through to mimalloc. Ownership remains indexed after future admission
stops, and through quarantine or collector close. The last retirement removes
the index and releases the real backing base without fallible work.

| Reader or phase | Draft disposition |
| --- | --- |
| `gc_block_object`, debug object-heap validation | Resolve span ownership before mimalloc page metadata; no unpublished-header read |
| `live_lookup`, conservative interior roots | Exact client/interior raw bounds plus collection-domain and publication checks |
| Partial-object shallow scan, value-span assertion | Bound to one requested raw extent, never whole backing |
| Legacy verifier, live inventory/listing, all-old seed/promotion | Enumerate occupied span reservations and reuse the existing initialized-object classifier; lifecycle body unchanged |
| Failed marking | One-shot debug fault after real span roots were marked; full allocation-free span MARKED/SHALLOW/DEAD cleanup and before/after receipt |
| MiRealloc / debug copy path | Copy requested bytes into ordinary compatible storage; failure retains old ownership; retirement uses the span backend |
| Ordinary free, final deferred block free | Existing object-map/weakref/deallocator phases retained; raw retirement only at the old storage boundary |
| Quarantine, OOM and release/unpoison | Owner-aware raw size/free, distinct quarantine bitmap, exact unpoison/repoison; no slot enters mimalloc size/free/realloc |
| Thread detach / interpreter close | Existing backing abandonment; admission stops with live collector closure, while descriptor ownership/free survives |
| Allocated-block count | Replace the backing-block contribution by occupied slot count |

Slot geometry includes a 16-byte front redzone, rounded raw extent and at least
16-byte tail redzone. CPython's existing debug prefix/tail remain inside that
raw extent. Debug guards and ASan poisoning are separate; every retirement
entry unpoisons exactly the raw bytes before writing them. Cumulative counters
are debug-only; occupancy/geometry remain inspectable without reading
unpublished or quarantined headers.

Collector charge is explicitly the unchanged hypothetical mimalloc usable
class, `mi_good_size(raw_request) - MI_PADDING_SIZE`. Requested-byte allocation
debt is unchanged. Raw size, physical slot stride, backing request and slack
are distinct witnesses. These are not RSS or committed-page measurements.
The global lookup and index maintenance add common-path work; there is no
claim that this draft is faster than mimalloc or sufficient for upstream parity.

## Remaining work, before source freeze

The modified-source root checker has passed twice. Native execution has not
validated any of the above paths. Complete focused semantic/failure test source,
explicit realloc failure and actual constructor-prefix/quarantine witnesses;
finish source-reader/metadata accounting review and host root regression tests.
The segment-probe helper still describes underlying mimalloc segments, not
span slots, and must be classified or adapted. Counter geometry is logical;
native feedback must separately bind actual class/backing and RSS.

The 03:51 progress and 04:21 hard freeze remain. Freeze a review candidate only
if ownership closure is defensible; otherwise retain the incomplete patch and
name the boundary. The user's new 15:14:44 UTC GC decision deadline does not
grant native work or extend this source scope. All prior candidates/helpers
remain untouched.
