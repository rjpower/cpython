# Debugger entry and frame transfers

A debugger changes a running frame in three ways: it enters the frame as an
observer, it writes `frame.f_locals`, and it moves the frame with
`frame.f_lineno = n`. A line number alone cannot create an iterator, restore
a shadowed local or select a handled exception, so a jump needs a plan that
proves each of those. A jump without a plan is refused before any mutation.
The refusals are limits of this implementation, not of Python.

The code is `frame_lineno_set_impl` in `Objects/frameobject.c`, the analysis
in `Objects/frame_jump.c` (`pycore_frame_jump.h`) and `sys._debugger_entry`
in `Python/sysmodule.c`. See the [observer
contract](handler-and-observer-contract.md) for phases and [call and frame
lifetimes](call-and-frame-lifetimes.md) for the frame ABI.

## Entry is an observer transaction

`sys._debugger_entry(frame, callback)` requires `frame` to be a strict,
complete ancestor of its caller. The caller is inside the native call and may
hold C arguments, so it cannot be the target. Any other frame raises
`ValueError` and the callback does not run.

The helper saves `observed_frame` and `what_event`, sets the observed frame to
its caller, sets `what_event` to `_PY_DEBUGGER_ENTRY_EVENT` (outside the
monitoring range), raises `tstate->tracing` and opens an observer scope with
phase `_PY_IR_OBSERVER_UNSUPPORTED`. It calls the callback, then restores all
of it on success and on error. It changes no owner, continuation or redirect
generation.

The callback can read the frame and write `f_locals`, but it cannot jump any
frame: the target is an ancestor with a call in flight, so the setter raises
`can't jump during a call`. A jump waits for a later line event of the
innermost observed frame.

`Bdb.set_trace` installs frame hooks, then enters. `_dispatch_entry` starts
tracing inside the suppressed dispatch, runs `user_entry` (by default
`user_opcode`; no instruction event), and stops tracing if the callback raises
or quits. `Pdb.set_trace_async` enters once per interaction through
`_dispatch_async_entry` and awaits outside the transaction.

## Writes to `f_locals`

`FrameLocalsProxy` writes go through `frame_write_home`. A frame with a call
in flight parks the old owner and sets `disturbed`; other frames release it at
once. A cell or free variable is set through its cell. A name that is not a
local goes to `f_extra_locals`. Deleting a local raises `ValueError`. The
protocol is in [call and frame lifetimes](call-and-frame-lifetimes.md#frame-locals).

## A jump

Admission. The setter raises `ValueError` unless a callback is running
(`what_event >= 0`), the value is an in-range integer and the line is not
before `co_firstlineno`. The frame must be the thread's innermost observed
frame (`can't jump during a call`). Allowed events are RESUME, JUMP, BRANCH,
BRANCH_LEFT, BRANCH_RIGHT, LINE and PY_YIELD; PY_START and the call events
are refused by name and the rest raise `can only jump from a 'line' trace
event`. A suspended frame or a PY_YIELD event fails with `jump requires a
suspended or protected owner recipe`.

Target. The target is the first line at or after `n` that has code. A jump to
the line of the current real LINE word keeps every owner and exception link,
sets `return_pc` to `instr_ptr` and increments `f_lineno_generation`.

Analysis. `_PyFrameJump_Analyze` builds a `_PyFrameJumpAnalysis` for this
request and frees it after. Nothing lives on the frame or code object, and
dispatch never reads it. From the executable words and the validated
exception table it derives per word:

- `required`, `value_required`, `null_required`, `safe`: the temporaries the
  word reads, as a value or as NULL;
- `null_states`: homes that are NULL on every path to the word (optimized
  code, PRE phase only);
- `context`, `origins`, `parents`: the handled-exception chain. Context 0 is
  inherited; an `ExceptEnter` word adds a caught node and an `ExceptLeave`
  word pops it. Conflicting joins fail the proof;
- `save_tops`, `save_parents`, `save_columns`: one column per named local
  that a `SaveLocal` word shadows.

Plan. `_PyFrameJump_Plan` returns 1 (plan), 0 (refuse) or -1 (error). The
setter tries each word on the target line, then, unless the stop is a
committed edge, each source-observation landing on it as `OTHER`.

Application. The setter warns `assigning None to N unbound locals` for NULL
named locals the plan does not restore. The handler may run Python: a
redirect of this frame wins; otherwise the setter reproves analysis, phase and
plan, and raises `jump owner state changed during warning` on failure. It
detaches every temporary the plan does not keep and every displaced local,
binds `None` to unbound locals, installs restored locals and commits
(`return_pc` and `instr_ptr` at the target, generation incremented, source
events cleared, source errors invalidated). Only then does it close the
detached owners, so a closing callback sees complete state.

## Stopped phases and plans

`_PyFrameJump_StoppedState` classifies the stop from the observer context,
not from the event number.
| Kind | Stop | Plan may |
| --- | --- | --- |
| `PRE_WORD` | A LINE event before the real word runs; no source or error phase | Cancel the word's inputs |
| `COMMITTED_NEUTRAL` | A JUMP event on the taken edge of an always-jump word with no owning roles | As `COMMITTED` |
| `COMMITTED` | A committed edge of a word that does not push a frame or suspend, moves no locals and is not `ExceptEnter` or `SaveLocal_Take`; empty context and saves after it | Cancel the inputs the edge consumed, using a request-owned copy of the post-edge row |
| `OTHER` | Anything else, including source-only landings | Move between words whose required homes already hold |

Supported plans, all with the same handled context at both words:
| Plan | Condition |
| --- | --- |
| Homes hold | `safe[current]` and `safe[target]`, context 0. |
| Cancel inputs | `PRE_WORD`, or a committed stop with context 0 and `safe[target]`. The skipped word's inputs are retired. |
| NULL-only | `PRE_WORD`, context 0, empty save columns, no value demands; each NULL demand is NULL on every path and in the frame now. Nothing is kept or made. |
| Saved locals | Every save column is empty at the target. A non-empty column at the stop is restored only when the stop may cancel inputs, its tokens form an acyclic chain with each token in a home, and the local is a plain fast local. A restored NULL needs unbound checks on every read before a rebinding. |
| Backward into a `for` | Context 0, no exception table, the iterator and index slot are the only required homes, and a dynamic-phase and slice proof that the pair survives. Both homes are kept. |
| Same caught context | Each chain node has a home with the same origin at both words that holds `None` or an exception. Backward needs a dominance proof over the slice. Forward needs `PRE_WORD`, empty save columns and a slice of normal edges. The slice never reads, writes, pops or overlaps a child frame on a kept home. |

A refusal raises `jump requires an incoming temporary register owner`.
## Gaps

- Suspended frames and yield have no plan.
- A jump into or out of an except block has no plan. Caught exit needs the
  target's exception-restoration link. A callback may hold the target's
  previous context in its own saved-previous cell, so writing
  `tstate->exc_info` could restore the wrong exception.
- A committed edge that creates a saved-local token or ends in a handled
  context cannot cancel inputs. A source-only landing never does.
- Outer `with` and loop roots that a target needs have no availability proof
  outside the plans above.
