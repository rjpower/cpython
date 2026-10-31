# Handler-local slot-base prototype

The coordinator authorized this host-only source prototype at
2026-10-31 23:41:19 UTC, with checkpoint 23:51:19 and freeze deadline
2026-11-01 00:11:19 UTC. First source edit: 2026-10-31 23:42:53 UTC.
Base is `5163eadffafeaa82fdb8d37e9ef65bfa239e6630`, whose runtime/generator
paths match accepted native source `e9e10d5b503eaf219797a5db44766eeab6fad4dc`.

This implements the accepted design SHA256
`73b1386d90067f586b360daa47cade1f0725ad109756f647d5166e98f26ad855`,
independently reviewed as SHA256
`12e6d416163ef270b97c769a17323bbf2d4bf2d3e87cf09d582173fa9afaf70f`.
The rejected thirteen-handler operand source and images remain untouched.

Compilation, native tests, workloads and timing are not authorized here.
Host generator/root checks and structural entry/reload tests are permitted.
Exact source, checks and remaining native proof will be sealed at freeze.

## Source result

Non-tail handlers and common labels derive a mutable local slot alias through
one generator helper. It follows the predicted join where present. ceval's
initial slots variable/throw assignment remain only for the existing tail ABI.
All 26 old reload assignments and every pre-existing generated body statement
are preserved. The IR_SLOT comment now describes the current alias rather
than asserting a machine-register location.

The generated file has 287 handlers plus five common labels, hence 292 new
guarded aliases. Stripping only those four-line blocks produces the entire
base generated file byte for byte. All seven generator products reproduce;
the other six products, including dispatch/format/ID metadata, are byte-identical
to base. The handler domain remains 302 positions. No ISA, pyc magic, runtime
option, body semantics or root/audit rule changed.

## Host evidence

The full generator/root-check test module passes 79 tests: 78 ordinary passes
and one existing expected failure. The adapter supplies only stderr capture
and the tool import context because the target test.support uses lazy-import
syntax absent from the host Python 3.14. It does not rewrite test methods,
inputs or assertions and imports no target interpreter.

New regression methods inspect entry initialization for every actual handler,
including all 19 predicted joins, and each of the five common labels. They
verify the non-tail guard, mutable declaration and entry ordering before slot
access. In-memory missing-alias and inverted-backend-guard mutations both fail
at all 292 entries. Those are host structural negatives, not native execution.
The existing C precise-root checker reports zero errors for Python/ceval.c;
full DSL analysis also retains its existing root checks. Linked precise-frame
coverage, actual C backend syntax and runtime roots remain untested here.

The first two new-test runs failed because the label matcher also matched
JUMP_TO_LABEL text, then because the guard assertion counted unrelated
non-tail guards in INTERPRETER_EXIT/CLEANUP_THROW. Their logs are retained.
Only those new assertions were corrected; runtime/generator source did not
change to resolve them.

Evidence is under `build/dispatch-slot-base`: host-tests.log, root-check.log,
host-audit.json and its exact-product/entry-negative logs. The adjacent
host_audit.py can replay generation and the two intentional negatives without
running a compiler or target. The [held feedback proposal](proposed-feedback.md)
lists pending exact target cases and the native work-removal question.
