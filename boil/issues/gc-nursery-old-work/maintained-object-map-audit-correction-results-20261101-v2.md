# Object-map linked-audit correction

2026-11-01. Source successor to `dc2ec2c059152933e8804f5f997e81370883460f`;
no compiler or target run is authorized by this record. The failed v1 build,
587 frozen products, cleanup and zero focused-test count remain unchanged.
Coordinator failure receipt: PRIMARY
`build/object-map-native-failure-review-20261101-v1/receipt.json`.

The fresh GCC O1 image failed its unchanged linked inline audit on two edges:
precise `live_map_area` inlined mimalloc's `mi_ctz`, whose body the audit excludes,
and precise debug `live_fault_block` called outlined opaque `live_walk_block`.
Mimalloc's GNU definition is a zero guard and compiler ctz intrinsic. The map
loop already has a nonzero `uint64_t` mask, so it now uses `__builtin_ctzll`
directly under `__GNUC__`, preserving the old non-GNU source fallback. No effect
table, audit implementation or exemption changes.

Simply marking the classifier precise exposed mutable type-borrow errors.
Reloading its type after opaque `tp_is_gc` would change the original type
snapshot; local documentation does not promise no type mutation. Precisely
rooting the original snapshot fixed those errors, but retained-image disassembly
then exposed outlined `live_mark`/`rangelist_add` and a larger collector precision
closure. Those abandoned annotation/span attempts are retained as a patch under
`build/object-map-maintained-source-v2`; none is in this successor.

The accepted narrow correction removes the newly introduced precise debug
adapter. The original opaque allocator callback observes actual before/after
MARKED/SHALLOW transitions immediately beside its existing marked-clear store,
only for the active owner and armed debug context. Checked counter overflow
fails through the same unconditional cleanup. Both ordinary and faulted page
walks pass the identical original callback. The page trigger, independent
initial/before/after/rollback counts, real nonempty death prefix and fixed
recovery test remain unchanged. There is no nested visitor or new precision
boundary. Removing the debug-only observation reproduces the baseline classifier
byte for byte, including its original type snapshot, weakref snapshot, complete
kinds expression and callback ordering. No per-death production root was added.

Focused host replay passes: 22 root methods (21 ordinary passes and one existing
expected failure), three source root audits, seven guard mutations, missing
result-root mutation, five prepared methods/seven compiled child strings and
the one exact release skip. These checks establish source/root/structural facts,
not native success. The prior v1 source capsule and helper plan stay frozen.
Fresh debug-v2/release-v2 images and unchanged native gates are required. If the
native audit exposes another expansion, stop for rejection rather than silently
convert the collector or exempt its calls. Hard GC cutoff remains 15:14:44 UTC.
