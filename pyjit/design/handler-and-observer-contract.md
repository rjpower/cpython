# Handlers, points and observation

This page states the contract of handlers and of observation on this
runtime: how a word reaches its arm, the two compiled evaluators, the points
and resume labels at which an arm leaves, and what an observer sees.
[register IR](register-ir.md) gives the words, the body form, speculation and
points; [jit.md](jit.md) gives the tiers;
[calls and frames](call-and-frame-lifetimes.md) gives the frame and its
homes. [Status](../STATUS.md) owns qualification.

## Handlers

A word's low bits name a handler, an arm `py.Family.Arm` that the generator
prints from `Python/register_ops/*.rop`. Dispatch is a tail call through a
static table with `(tstate, frame, next_instr, word)` in registers
([jit.md](jit.md), tail-call convention). Specialization patches the handler field of the executing
copy and never the operands; monitoring rewrites no word.

An arm declares the exits it may take. Each family declares the exits its
arms may use and the monitoring events its words fire (`events(...)`).

| Exit | The arm leaves by |
| --- | --- |
| `next` | a tail call to the following word |
| `branch`, `jump` | a tail call to the word its target operand names |
| `miss` | the family's generic arm, with the word untouched (restartable) |
| `again` | the word runs again under the arm that adaptation installed |
| `raise` | the exception is set, then `process_error` runs at the raise point |
| `unwind` | an exception already reported propagates: no traceback entry, no RAISE event |
| `enter`, `return`, `yield`, `exit` | a frame transfer: the callee's first word, the caller's return head, the consumer, or the activation's end |
| `redirect` | the word at `frame->return_pc`, which a callback or a monitoring change set |

A handler starts with every home holding a valid `PyValue` or NULL. Before
it runs code it does not own, it publishes through `frame.Publish`, which
writes the homes and then closes the retired owners, so the frame is
coherent when a close reaches zero. A close that reaches zero leaves through
`close_dispatch`, which drains the finalizer queue, and an arm that ran a
`runs_python` leaf leaves through `drain_dispatch` when entries are queued
([finalizer queue](call-and-frame-lifetimes.md#finalizer-queue-and-drain-points)).

## Points and resume labels

Every normal and raise edge of an arm ends at a declared point,
`py.Family.Name`. A point states the frame role, the pc role, the exception
role, and the kept, spent and defined operands of the family. The generator
numbers the points into `_PyRop_Points`; the number is the checkpoint that
`process_error` receives with the raise's origin, so the unwinder knows
which homes the word had published (`_PyEval_ProcessError`). From the same
points the generator derives each family's home states on each normal edge:
untouched, vacated, defined, or unknown where arms disagree.

`frame.Enter %c resume P` is a resume label. The caller's `return_pc` holds
the word to continue at and `return_slot` the home for the result, and P
names the caller's state when the child returns. `frame.Deliver` stores the
result into `return_slot`, closes the displaced owner, which may drain, and
only then reads `return_pc`, because a finalizer can change the caller's
tracing and with it the return head.

An edge is restartable or post-action ([register IR](register-ir.md)). A `miss` is
restartable, so a second evaluator or a JIT can resume before the word. A
post-action edge ends at a point, which is the only place a tier can leave.

## The two evaluators

One template, `Python/ceval_evaluator.h`, is compiled twice.

| Evaluator | Unit | Dispatch table | Runs |
| --- | --- | --- | --- |
| Normal | `ceval_normal.c` (`IR_OBSERVING 0`) | `IR_TARGETS` | code that no tool observes |
| Observing | `ceval_observing.c` (`IR_OBSERVING 1`) | `IR_OBSERVING_TARGETS` | code that a tool observes |

The normal evaluator has no monitoring: its words pay no test. A code
object is marked observed (`_PyCode_OBSERVED_MARK`) while a tool listens at
some word, and its executing copy holds one byte per word, `observe`, which
monitoring writes and the observing evaluator reads. Monitoring never
rewrites a word, so the words keep their specialization.

| Bit | Meaning |
| --- | --- |
| `_PyIR_OBSERVE_LINE` | a LINE event fires before the word |
| `_PyIR_OBSERVE_INSTRUCTION` | an INSTRUCTION event fires before the word |
| `_PyIR_OBSERVE_EVENTS` | the family's observer runs in place of the word's arm |

Before each word the observing evaluator (`observe_word`) reads the bits.
`_PyEval_LocationEvents` runs LINE and then INSTRUCTION. Then the word is
read again, because a callback may have run the code, which specializes
it. If `_PyIR_OBSERVE_EVENTS` is set, the handler is
`_PyIR_ObservingHandler[handler]`, the family's observer; otherwise it is
the arm itself.

**Observers.** A family with events has one observer arm, declared
`arm py.Family.Observed split observes`. It performs the word as the
family's `Generic` arm does, with no adaptation (it has no `miss` or
`again` exit), and fires the family's events through leaves such as
`call_event`, `return_event`, `branch_event` and `stop_iteration_event`.
Each event leaf has a `moved` case, which takes the `redirect` exit, and an
error case, which raises at the family's event point. An observer that
`gates` (`py.Resume.Observed`) runs for every word of its family, because it
keeps the frame in the right evaluator. Observers are not part of a
generator chain.

**Which evaluator a frame runs in.** A frame runs in the evaluator that its
code's observed mark asks for, and moves at the switch word.
- `_PyEval_SwitchesLoop` decides: observed code runs in the observing
  evaluator, other code in the normal one. A generator frame does not leave
  the observing evaluator, because its return completes in its consumer in
  the evaluator it ran in.
- The switch word has the handler id `IR_H_SWITCH`. The frame's `return_pc`
  becomes `_PyEval_SwitchWord`, and the thread keeps the real word in
  `eval_switches`. Either evaluator's `switch_loop` handler removes the
  entry and tail-calls the other evaluator's entry at the real word.
- A `Resume` word that finds its code's instrumentation stale re-instruments
  it and switches the frame, so the word runs again in the right evaluator.
- A monitoring change runs with the world stopped and rewrites each waiting
  caller's `return_pc` to the switch word (`_PyEval_RedirectFrames`), so the
  caller resumes in the right evaluator when its child returns.
- The baseline JIT never holds observed code: monitoring retires the code's
  unit before the walk ([jit.md](jit.md), hand-offs).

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

An event has a phase, and the phase says what state the callback finds.

| Event | Fired by | Phase | State during the callback |
| --- | --- | --- | --- |
| LINE, INSTRUCTION | the evaluator, before the word | PRE | the word has not run; every input is in its home; `instr_ptr` is the word |
| PY_START, PY_RESUME | the Resume observer, after instrumentation and the poll | PRE | the frame has started; a move leaves the word to run at `return_pc` |
| CALL | the Call, CallKw and CallEx observers | PRE | operands in their homes; the callable is counted by the arm; the callee has not been entered |
| C_RETURN, C_RAISE | the native-call leaf | around the callee | the result is held by the leaf, not yet published |
| PY_RETURN | the Return observer | PRE | the value is held by the arm and given back by the event leaf |
| BRANCH_LEFT, BRANCH_RIGHT, JUMP | the branch, jump and iteration observers | POST, committed | the word's output homes are published, `return_pc` is the successor, and `instr_ptr` the word |
| STOP_ITERATION | the ForIter observer | before retirement | the iterator pair is still owned; BRANCH_RIGHT follows after it retires |

- A PRE callback sees the state of the generic route, whatever arm the word
  has. A POST callback sees the word's effect committed: the arm publishes
  first and fires after, so a callback never sees a half-published word.
- A callback runs with `tstate->tracing` raised and `what_event` set, and
  `observed_frame` names the frame whose event it is; the callback's own
  frames are not suspended children of that frame.
- A source-only LINE event (a statement whose words the compiler removed)
  comes from the code's position records, after the committed branch that
  leaves the previous line. The frame object exposes the record's span for
  the callback.
- An event the arm cannot give a phase for is delivered as `UNSUPPORTED`:
  the callback runs, with display and error routing, and has no authority
  to move the frame.

**Observer scopes.** While a callback runs, the activation holds one
`_PyIRObserverSpec`: the frame, the site, the physical successor, the frame
object's redirect generation, the event, the phase (`PRE_WORD`,
`POST_COMMITTED`, `SOURCE_POST`, `STEP_READY`, `YIELD_READY` or
`UNSUPPORTED`) and the edge. A nested activation links a fresh scope and
restores the outer one on exit. The scope is the only authority for a
transfer from inside the callback; the event bits alone give none.

**Redirects.** A callback moves its frame by assigning `f_lineno`. The
observer detects a move by a changed `instr_ptr` or a changed redirect
generation; the generation advances at every successful setter commit, even
when the word does not change. The arm then takes the `redirect` exit, and
the word at `return_pc` runs. If the callback raises after a committed move,
the raise attributes to the committed word.

**Errors.** A callback that raises takes the family's event point, with the
owners the point names released. An error inside a source callback
copies the resolved exception recipe to the activation, which the unwinder
consumes once for the matching frame.

## Debugger transfers

`frame.f_lineno = n` is the debugger's transfer; the refusal of a jump
during a call is in [call and frame lifetimes](call-and-frame-lifetimes.md#refused-caller-jumps). `frame_lineno_set_impl` (`Objects/frameobject.c`) admits a jump
only from an event that allows one, and applies these rules:
- A running frame that is not this thread's observed frame has a call in
  flight or runs on another thread: the jump is refused with "can't jump
  during a call". This refusal comes before the setter resolves the
  frame's switch word (`_PyEval_SwitchResolve`). A later refusal leaves the
  switch word resolved, which is harmless: resolving sets the loop-switch
  bit, so the frame switches at its next poll.
- The setter reads the scope of the running callback
  (`_PyEval_GetObserverContext`) and classifies the stop:

  | Stop | Meaning |
  | --- | --- |
  | `PRE_WORD` | a real LINE event at the word that is about to run; the frame state is the word's inputs |
  | `COMMITTED_NEUTRAL` | a JUMP event on an unconditional jump that touches no home |
  | `COMMITTED` | another committed edge whose homes the word's points describe |
  | `OTHER` | anything else: the callback has no authority to move the frame |

  A scope is valid only for its own frame, site, event and generation, and
  only for the frame that the thread observes.
- The setter's analysis (`_PyFrameJump_Analyze`) computes, for each word,
  the homes that hold values or owners and the protected regions that
  apply. A jump whose target needs a home or a context that the stopped
  state does not provide is refused. Locals that the target needs and the
  stopped state has moved are restored from the plan
  (`_PyFrameJumpPlan`).
- A successful commit advances the frame's redirect generation, so a
  callback transaction that compares the generation sees the move.

## Boundaries

- The tracing JIT records in the observing evaluator and leaves observed
  code uncompiled ([jit.md](jit.md), recording); it adds no observation contract.
- Observation is a mode of execution, not an instruction property
  ([lifetimes](lifetimes-and-language-semantics.md#observation-and-re-entry)).
  The normal path pays nothing for it.
- The [debugger transfer model](debugger-frame-transfers.md) describes the
  transfer plans and their proofs.
