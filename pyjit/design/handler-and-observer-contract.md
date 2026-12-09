# Handlers, points and observation

This page states the contract of handlers and observation on this runtime: how a
word reaches its arm, the two compiled evaluators, the points and resume labels
where an arm leaves, and what an observer sees. Related:
[register IR](register-ir.md), [jit.md](jit.md),
[calls and frames](call-and-frame-lifetimes.md), [Status](../STATUS.md).

## Handlers

A word's low bits name an arm `py.Family.Arm` generated from
`Python/register_ops/*.rop`. Dispatch is a tail call through a static table with
`(tstate, frame, next_instr, word)` in registers ([jit.md](jit.md), tail-call
convention). Specialization patches only the handler field of the executing copy
and never its operands; monitoring rewrites no words.

Each arm declares the exits it may take, and each family declares its allowed
exits and monitoring events (`events(...)`):

| Exit | The arm leaves by |
| --- | --- |
| `next` | tail call to the following word |
| `branch`, `jump` | tail call to the word its target operand names |
| `miss` | the family's generic arm, word untouched (restartable) |
| `again` | re-running the word under the newly installed arm |
| `raise` | setting the exception and entering `process_error` at the raise point |
| `unwind` | propagating an already-reported exception (no traceback entry, no `RAISE` event) |
| `enter`, `return`, `yield`, `exit` | frame transfer: callee word 0, caller `return_pc`, consumer, or activation exit |
| `redirect` | continuing at `frame->return_pc`, set by a callback or monitoring change |

Every handler enters with all homes holding valid `PyValue`s or NULL. Before
calling external code it publishes via `frame.Publish` (writing output homes
before closing retired owners so the frame stays coherent if a close reaches
zero). A close reaching zero exits through `close_dispatch` to drain the
finalizer queue; a `runs_python` leaf leaves through `drain_dispatch` when
entries are queued ([finalizer queue](call-and-frame-lifetimes.md#finalizer-queue-and-drain-points)).

## Points and resume labels

Every normal and raise edge ends at a declared point `py.Family.Name` specifying
frame role, pc role, exception role, and kept/spent/defined operands. The
generator numbers points into `_PyRop_Points`; `process_error` receives the
raise checkpoint so `_PyEval_ProcessError` knows which homes were published, and
normal edges derive per-family home states (untouched, vacated, defined, or
unknown).

`frame.Enter %c resume P` marks a resume label: the caller writes `return_pc`
and `return_slot`, and `P` names its state upon return. `frame.Deliver` stores
the result into `return_slot`, closes the displaced owner (which may drain), and
only then reads `return_pc`, because a finalizer can alter tracing and rewrite
`return_pc`.

An edge is either restartable (`miss`: a second evaluator or JIT can resume
before the word) or post-action (ends at a point, the only place a tier may
leave; see [register IR](register-ir.md)).

## The two evaluators

One template (`Python/ceval_evaluator.h`) compiles twice:

| Evaluator | Unit | Dispatch table | Runs |
| --- | --- | --- | --- |
| Normal | `ceval_normal.c` (`IR_OBSERVING 0`) | `IR_TARGETS` | unobserved code (zero monitoring checks) |
| Observing | `ceval_observing.c` (`IR_OBSERVING 1`) | `IR_OBSERVING_TARGETS` | observed code (tool attached) |

A code object carries `_PyCode_OBSERVED_MARK` while a tool listens at any word,
and its executing copy holds one byte per word (`observe`) written by monitoring
without touching specialized words:

| Bit | Meaning |
| --- | --- |
| `_PyIR_OBSERVE_LINE` | fire a `LINE` event before the word |
| `_PyIR_OBSERVE_INSTRUCTION` | fire an `INSTRUCTION` event before the word |
| `_PyIR_OBSERVE_EVENTS` | run the family's observer arm instead of the word's arm |

Before each word, `observe_word` reads these bits, fires `LINE` then
`INSTRUCTION` via `_PyEval_LocationEvents`, reloads the word (a callback may
have specialized it), and dispatches to `_PyIR_ObservingHandler[handler]` when
`_PyIR_OBSERVE_EVENTS` is set or to the arm itself otherwise.

**Observers.** Each event-firing family defines `arm py.Family.Observed split
observes`, performing the `Generic` semantics without adaptation (no `miss` or
`again`) and invoking event leaves (`call_event`, `return_event`,
`branch_event`, `stop_iteration_event`) whose `moved` case takes `redirect` and
whose error case raises at the event point. A gating observer
(`py.Resume.Observed`) runs for every word of its family to keep frames in the
right evaluator; observers never join generator delegation chains.

**Evaluator transitions.** `_PyEval_SwitchesLoop` routes observed code to the
observing evaluator and unobserved code to the normal one (generator frames stay
in the observing evaluator once entered there because completion runs in the
consumer). Waiting frames switch via `_PyEval_SwitchWord` (`IR_H_SWITCH`), with
the real target stored in `tstate->eval_switches`: `switch_loop` pops the entry
and tail-calls the other evaluator at the real word. A stale `Resume`
re-instruments and switches; a stop-the-world monitoring change rewrites waiting
callers' `return_pc` to `_PyEval_SwitchWord` (`_PyEval_RedirectFrames`). The
Method JIT never holds observed code — monitoring retires the code's compiled
unit before the stack walk ([jit.md](jit.md)).

```mermaid
flowchart TD
    word[Word at next_instr] --> mode{Evaluator}
    mode -->|normal| arm[Arm]
    mode -->|observing| bits[observe bits of the word]
    bits -->|LINE, INSTRUCTION| loc[Location events, PRE]
    loc -->|redirect| redirect[Word at return_pc]
    loc -->|error| error[process_error]
    loc --> events
    bits --> events{EVENTS bit}
    events -->|set| observer[Family observer]
    events -->|clear| arm
    observer -->|moved| redirect
    arm --> next[Exit: next, branch, enter, raise]
    observer --> next
```

## What an observer sees

| Event | Fired by | Phase | State during the callback |
| --- | --- | --- | --- |
| `LINE`, `INSTRUCTION` | observing evaluator before word | PRE | word has not run; inputs in homes; `instr_ptr` at word |
| `PY_START`, `PY_RESUME` | `Resume` observer after instrumentation & poll | PRE | frame started; a redirect runs at `return_pc` |
| `CALL` | `Call`, `CallKw`, `CallEx` observers | PRE | operands in homes; callable counted; callee not entered |
| `C_RETURN`, `C_RAISE` | native-call leaf | around callee | result held by leaf, not yet published |
| `PY_RETURN` | `Return` observer | PRE | return value held by arm and returned by event leaf |
| `BRANCH_LEFT`, `BRANCH_RIGHT`, `JUMP` | branch, jump, iteration observers | POST, committed | output homes published; `return_pc` is successor; `instr_ptr` is word |
| `STOP_ITERATION` | `ForIter` observer | before retirement | iterator pair still owned; `BRANCH_RIGHT` follows retirement |

A PRE callback always sees generic-route state regardless of the specialized
arm; a POST callback sees committed state (never a half-published word).
Callbacks run with `tstate->tracing` raised, `what_event` set, and
`observed_frame` naming the observed frame (callback frames are not suspended
children of it). Source-only `LINE` events (for compiler-elided statements)
fire from position records after the committed branch leaving the prior line.
Unsupported phases deliver as `UNSUPPORTED` (display/error routing only, no
jump authority).

**Observer scopes, redirects and errors.** While a callback runs, the activation
links a `_PyIRObserverSpec` (frame, site, physical successor, redirect
generation, event, phase — `PRE_WORD`, `POST_COMMITTED`, `SOURCE_POST`,
`STEP_READY`, `YIELD_READY`, `UNSUPPORTED` — and edge); this scope is the sole
authority for debugger jumps. Assigning `f_lineno` advances
`f_lineno_generation`, which the observer checks alongside `instr_ptr` to take
the `redirect` exit to `return_pc` (a raise after a committed move attributes
to the new word). A raising callback exits through the family's event point; a
source-callback error records its exception recipe on the activation for the
unwinder.

## Debugger transfers

`frame.f_lineno = n` (`frame_lineno_set_impl`, `Objects/frameobject.c`) enforces:

- **No jump during a call.** Refuses any running frame other than the calling
  thread's innermost observed frame (`"can't jump during a call"`) before
  calling `_PyEval_SwitchResolve` ([refused caller jumps](call-and-frame-lifetimes.md#refused-caller-jumps)).
- **Scope classification.** `_PyEval_GetObserverContext` classifies the stop
  (valid only for its own frame, site, event, and generation):

  | Stop | Meaning |
  | --- | --- |
  | `PRE_WORD` | real `LINE` event before the word runs; frame holds the word's inputs |
  | `COMMITTED_NEUTRAL` | `JUMP` on an unconditional jump touching no home |
  | `COMMITTED` | committed edge whose homes the word's points describe |
  | `OTHER` | no authority to move the frame |
- **Proof and commit.** `_PyFrameJump_Analyze` computes required homes and
  protected contexts per word, refusing jumps whose target needs unavailable
  state and restoring moved locals via `_PyFrameJumpPlan`. A successful commit
  increments `f_lineno_generation`.

## Boundaries

- The tracing JIT records in the observing evaluator and leaves observed code
  uncompiled ([jit.md](jit.md)); it adds no observation contract.
- Observation is an execution mode, not an instruction property
  ([lifetimes](lifetimes-and-language-semantics.md#observation-and-re-entry)).
- Transfer plans and proofs live in
  [debugger frame transfers](debugger-frame-transfers.md).
