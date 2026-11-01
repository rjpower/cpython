# Integrated coroutine spans: source candidate

2026-11-01. Source-only attempt from `5ece3dc211a3cae1a4aadc8aac41826f9c133e61`.
The original 04:21 source ceiling was not used as a waiting period. This is a
candidate for critical review and focused native feedback, not runtime,
performance or landing acceptance. No compiler, target, workload or timing ran.

The implementation uses one coroutine policy with 64 KiB NOSCAN backing,
8-byte requested-size buckets up to 4096 bytes, 16-byte-aligned raw extents and
separate 16-byte minimum redzones. Every coroutine state uses ordinary
classification/dead records and `gen_dealloc`. Oversize, unsupported wrapper,
unbound or failed span admission follows the existing ordinary allocation path.
There is no alternate user-facing allocator option or deallocator shortcut.

The [checkpoint](span-prototype-checkpoint-20261101.md) records route and reader
closure. Subsequent changes close its source TODOs: real backend realloc failure,
constructor-prefix failed-mark and quarantine/OOM witnesses; span-aware segment
probes; legal-minimum fresh-class fault fixture; and 20 focused native cases.
The root-checker bodies and arithmetic/IR generators are unchanged.

The indexed lookup first rejects an empty index or addresses outside its actual
first/last backing extents. Bounds are loaded from descriptors, not retained as
payload-like addresses in scanned state. Mutator free-word allocation and
inventory use persistent occupancy bits. Legacy allocator-class charge is
cached per exact requested-size bucket; valid lookup/shallow bounds remain the
requested extent. Allocation debt and collection scheduling code are unchanged.

Debug cumulative and current occupancy witnesses report requested raw bytes,
stride, logical backing request, metadata/index bytes, publication, quarantine,
mark/death state and retired bytes. They do not claim OS commit or RSS. Native
feedback must record actual memory, collection counts and throughput: global
ownership lookups, index updates and partial-span slack can cancel the benefit.

## Host verification and retained corrections

`build/span-source/check_host.py` ran existing `TestRootCheckC`: 22 methods,
21 ordinary passes and one existing expected failure. The modified C/header
source root audit and `git diff --check` passed. The new Python module and its
three literal child strings parsed on the host; none executed. The host report
contains all 20 actual case IDs and child SHA256 values.

The first host harness omitted `ir_generator` from its extracted-class imports;
its error log/report remain as `root-regressions-first.log` and
`host-checks-first.json`. The corrected harness passed. Independent source
preview also found a fresh-class fixture below `sizeof(PyObject)`; its search
now starts at the legal minimum, preserving the missing-witness and exact fault
consumption failures. Two draft patch-placement mistakes were caught by source
inspection before host checks: non-mimalloc stubs were moved outside ASan, and
failed-mark cleanup was moved to the actual live-mark exit. No native failure
was overwritten or retried.

The failed-prefix witness requires real MARKED and SHALLOW counts before the
injected inventory failure and zero flags after cleanup. It uses the new span
inventory, not an independent mimalloc block oracle; NOSCAN exclusion is
intentional. The same-page free witness reserves an otherwise impossible
16-byte coroutine class and keeps another slot live across address-only checks.

## Proposed first native feedback, held

Reuse the accepted build-once/run-row/gate/cleanup executor with four rows:
fresh GCC computed O1/Py_DEBUG build; `-m test --randseed 0 -j1
test_gc_spans`; fresh matched GCC computed O3 build; the same module. The new
module has 20 methods; four explicitly debug-only methods skip in O3, leaving
16 ordinary methods. Three debug child strings cover quarantine/release/OOM
and expected raw-boundary/guard aborts; only the boundary child runs in O3.
Pin actual source, tools, configurations, test origins and expected optional
extension omissions. Use hash seed 0, verifier OFF/stress 0 in ordinary workers,
and the existing explicit child modes. No `-I`, retries or rebuilds after an
unexpected result; retain first failures and prove terminal idle cleanup.

Configure from the accepted GCC computed recipe, retaining strict frame/root,
zero-init, GIL and mimalloc policy; debug adds `--with-pydebug` and
`CFLAGS='-O1 -g'`, release uses `CFLAGS='-O3'`; no PGO or pystats. Exact command
and manifest review still precede root activation. No expensive whole-suite,
ASan or extension matrix precedes a promising early elapsed result.

Parent/candidate/upstream pilot and all-29 parity use the coordinator's current
measurement protocol. A source ablation is deferred unless needed for a
concrete attribution question. The user's 15:14:44 UTC GC decision deadline is
binding; the old adoption deadline is not extended. Main shutdown/fork and full
stress coverage remain required later; the present source review cannot credit
their native behavior. No performance result exists for this candidate.

## First native failure and supported C-call correction

The original source `7f982b3ecb6` and its four-row feedback remain frozen.
Its fresh debug build passed, then the selected module aborted in
`test_c_api_constructor`; release rows never ran. The failure was the legacy
`gen_new_with_qualname` assertion `frame->frame_obj == f`. A newly constructed
`PyFrame_New` frame has a NULL back pointer, which `_PyFrame_Copy` copies.
The same contradictory path exists in pinned upstream `321925c92c9`.

The pinned [coroutine C API documentation](../../../Doc/c-api/coro.rst)
and [generator documentation](../../../Doc/c-api/gen.rst) explicitly say
these frame-taking constructors have not been used since 3.10 and cannot be
given a proper frame. They were deprecated in 3.16 for removal in 3.18.
This storage slice does not repair that unsupported legacy transfer protocol,
change its assertions or claim native coverage of `PyCoro_New`.

The successor removes the invalid new helper. Its replacement,
`gc_span_coro_from_function`, calls the supplied native async function through
the supported `PyObject_CallNoArgs` API, with an explicit root and ordinary
error propagation. This preserves real defaults rather than synthesizing a
function from a code object. The renamed `test_c_api_call_constructor` keeps
admission, suspension, identity-preserving completion and default-payload
lifetime checks, and adds missing-argument and non-async rejection checks.
All other methods, child strings and production span code remain unchanged.
This establishes one supported construction path entered from C; it does not
establish two independent usable constructor protocols.

Successor native feedback requires fresh debug and release build directories,
new source/helper bindings and a new finite root activation. Original products,
failed logs, case selection and cleanup receipts remain untouched. The actual
v1 manifest selected all 20 new cases plus six existing root/lifecycle controls;
the release recipe used the default GCC O3 policy, not an explicit CFLAGS
override. Host source checks do not prove the corrected native behavior.

## Disabled-automatic-GC witness correction

The fresh v2 debug build passed. Its selected run passed backend realloc and
the supported C-call constructor, then failed because the route-reset callback
list was empty. Release rows never ran. The fixture deliberately disables
automatic GC in `setUp`, while its new C helper used `PyGC_Collect`, whose
implementation returns immediately when automatic GC is disabled. The new
constructor-prefix fault helper contained the same mistake; the failed run
had not reached that case. Original v2 products and receipts remain frozen.

Both witness helpers now use the same forced manual full-major entry as
`gc.collect`: `_PyGC_Collect(tstate, NUM_GENERATIONS - 1,
_Py_GC_REASON_MANUAL)`. They retain the disabled automatic-GC state. The route
helper restores the heap and scoped route before propagating an error; the
prefix helper resets its fault and frees its raw reservation on that exit.
Both follow the existing clinic convention of treating -1 with an exception
as an error, rather than returning NULL for an exception-free count.

The two selected tests now assert that automatic GC stays disabled before
and after the helpers. Nonempty actual callback observation, false callback
allocation routes, positive real MARKED/SHALLOW counts and zero post-failure
flags remain required. No method, child string or selection is removed.
The source audit found only these two gated calls among the new span helpers.
Production marking, allocation, scheduling and collection policy are unchanged;
the gcspan.c change is confined to its cold debug witness. Native behavior
requires new source review, fresh images and a separately activated batch.
