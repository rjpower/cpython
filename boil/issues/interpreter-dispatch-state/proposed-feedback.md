# Held feedback proposal

This source proposal grants no compiler, target or measurement execution.
The coordinator must bind the frozen commit, independent source acceptance,
actual helper/configuration/toolchain/origin hashes and one finite deadline
before activation. The rejected operand worktree and all prior images remain
preserved. The candidate is the maintained baseline plus local slot aliases.

## First correctness feedback

Use a fresh owned O1/Py_DEBUG build first, under the existing build/gate,
worker, main-root-counter and terminal cleanup protocol. This exercises the
actual generated C and ordinary CFG verification. Keep hash seed zero, explicit
OFF/N0 baseline settings and actual worker origins; do not use -I for the
instrumented outer worker. A test's own naturally isolated child keeps its
existing scope and must not gain false environment or determinism credit.

The focused selection consists of these existing target cases, all pending:

| Module | Exact class/method |
| --- | --- |
| test_ir | AssemblerTest.test_exception_from_a_pushed_frame |
| test_ir | AssemblerTest.test_frames_when_instrumented |
| test_ir | AssemblerTest.test_yield_to_each_kind_of_resumer |
| test_ir | RegCfgTest.test_call_result_to_a_local |
| test_ir | RegCfgTest.test_pushed_frame_result_to_a_local |
| test_ir | RegCfgTest.test_generator_keeps_the_loop_variable |
| test_ir | RegCfgTest.test_frame_holds_the_handler_depth |
| test_generators | ExceptionTest.test_except_throw |
| test_generators | GeneratorThrowTest.test_exception_context_with_yield_from |
| test_generators | GeneratorCloseTest.test_close_releases_frame_locals |
| test_generators | GeneratorDeallocTest.test_escaped_frame_preserves_mutable_payload |
| test_coroutines | CoroutineTest.test_stack_in_coroutine_throw |
| test_coroutines | CoroutineTest.test_call_generator_in_frame_clear |
| test_monitoring | MonitoringStorageTest.test_uninstrumented_generator_throw |
| test_monitoring | ExceptionMonitoringTest.test_throw |
| test_monitoring | TestBranchAndJumpEvents.test_callback_set_frame_lineno |
| test_gc | TracingCollectorTests.test_eval_loop_frame_is_not_a_root |
| test_gc | TracingCollectorTests.test_precise_frames_are_not_roots |
| test_gc | ManagedScanningTests.test_call_and_exception_frame_values_survive_collection |
| test_gc | TracingCollectorTests.test_finalizer_work_oom_recovers_next_collection |

After that selection passes, run the entire existing test_ir and
test_generated_cases modules and the relevant generator/coroutine,
sys.settrace and monitoring modules. A separately pinned stress/KILL replay
of the focused selection should exercise collecting observer/transition paths;
actual modes, child roots, skips and execution rosters must be observed.
The coordinator's frozen manifest chooses exact rows/caps and validates the
module/case roster before exposure. Stop the first unexpected failure and
preserve its raw output, terminal result and idle cleanup; do not correct
goldens or retry automatically. No ISA, opcode, instruction offset or pyc
expectation should change from this source cut.

## Native mechanism after correctness

Only after independent source and correctness review, use a separately
authorized fresh matched GCC O3 image. Keep the accepted parent's compiler,
optimization, dispatch and frame-pointer policy; no flag search, PGO, LTO,
tail convention or larger handler family is part of this candidate.

Inspect actual YIELD_VALUE, RETURN_VALUE and RETURN_GENERATOR normal exits,
their frame transitions and the dispatch receiver. Compare against the bound
accepted image's outgoing frame-base load/cache-store pairs. Record whether
the pair disappears, what replaces the receiver's cached-base load, and any
new dependency, spill or frame/IP traffic. Also compare UNPACK_SEQUENCE_TUPLE,
UNPACK_SEQUENCE_LIST, FOR_ITER_RANGE, LOAD_FAST_BORROW and STORE_FAST controls.
Follow branches on nominated continuations rather than claiming an entry
prefix proves the complete path. Preserve complete evaluator text as a
diagnostic; no size or instruction threshold supplies automatic acceptance.

If GCC reconstructs the cache, the proposed work-removal mechanism failed.
If frame/IP allocation gets worse, report it. These facts inform the next
bounded decision; elapsed performance has its own acceptance rule.

## Performance remains a separate decision

No new workload or timing is included in this source scope. A later reviewed
campaign can reuse the fixed four registered workloads, counts, rotating
rounds and five samples per cell: coroutines 4 as primary call/return consumer,
generators 2 for yield/resume, unpack_sequence 4000 and spectral_norm 1 as
common-dispatch controls. Bind the original hot loops and actual origins,
preserve all raw samples and quiet checks, and predeclare useful elapsed
benefit/control limits before seeing scores. Counters are optional diagnostics;
their absence does not veto elapsed evidence. No automatic retiming or revival
of the rejected thirteen-handler increment follows from this proposal.
