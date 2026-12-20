"""Machine-checkable PyJIT CPython divergence contract and dual-layer oracle.

Provides:
- Authoritative loader and schema validator for `Lib/test/pyjit_divergences.toml`.
- Unit-test helper `expect_divergence(div_id, ...)` for pinned Tier-B tests.
- Dual-layer differential fuzzer oracle `classify_diff(pyjit_modes_outputs,
  cpython_output, manifest)` enforcing:
  1. Zero internal waivers across all PyJIT execution tiers.
  2. Strict, ID-keyed single-matcher classification against upstream CPython
     with zero fuzzy tolerances and exact per-ID normalizer-fire telemetry.
"""

from __future__ import annotations

from collections.abc import Callable, Mapping
from dataclasses import dataclass, field
import math
from pathlib import Path
import re
import tomllib
from typing import Any

DEFAULT_MANIFEST_PATH = (
    Path(__file__).resolve().parents[1] / "pyjit_divergences.toml"
)

ID_PATTERN = re.compile(r"^DIV-[A-Z]+-\d{3}$")

REQUIRED_TOP_LEVEL_KEYS = (
    "schema_version",
    "default_action",
    "internal_pyjit_waivers",
    "pyjit_modes",
    "tier_a",
    "divergences",
)

REQUIRED_ENTRY_KEYS = (
    "id",
    "status",
    "tier",
    "category",
    "rationale",
    "scope",
    "normalizer",
    "removed_symbols",
    "tests",
)

OPTIONAL_ENTRY_KEYS = (
    "invariants",
    "events",
    "error_prefix",
    "jump_kinds",
    "scalar_kinds",
    "introspection_ops",
    "gc_kinds",
    "limit_value",
)

ALLOWED_ENTRY_KEYS = frozenset(REQUIRED_ENTRY_KEYS) | frozenset(OPTIONAL_ENTRY_KEYS)


class DivergenceContractError(ValueError):
    """Raised when the divergence manifest violates schema or policy rules."""


class UnknownDivergenceError(KeyError):
    """Raised when code references an unregistered or unaccepted divergence ID."""


@dataclass(frozen=True)
class DivergenceEntry:
    id: str
    status: str
    tier: str
    category: str
    rationale: str
    scope: str
    normalizer: str
    removed_symbols: tuple[str, ...]
    tests: tuple[str, ...]
    invariants: tuple[str, ...] = ()
    events: tuple[str, ...] = ()
    error_prefix: str | None = None
    jump_kinds: tuple[str, ...] = ()
    scalar_kinds: tuple[str, ...] = ()
    introspection_ops: tuple[str, ...] = ()
    gc_kinds: tuple[str, ...] = ()
    limit_value: int | None = None


@dataclass(frozen=True)
class DivergenceManifest:
    schema_version: int
    default_action: str
    internal_pyjit_waivers: bool
    pyjit_modes: tuple[str, ...]
    tier_a_guarantees: tuple[str, ...]
    entries: dict[str, DivergenceEntry]
    path: Path | None = None

    @property
    def ids(self) -> frozenset[str]:
        return frozenset(self.entries.keys())


@dataclass(frozen=True)
class MatcherResult:
    matched: bool
    div_id: str
    hits: int = 0
    details: str = ""


@dataclass(frozen=True)
class DiffVerdict:
    ok: bool
    status: str  # "PASS" | "EXPECTED_DIVERGENCE" | "FAIL"
    layer: str  # "internal" | "external"
    matched_id: str | None
    fired_ids: tuple[str, ...]
    normalizer_hits: dict[str, int]
    reason: str
    details: str


@dataclass
class OracleTelemetry:
    """Strict counters for differential oracle verdicts and normalizer fires."""

    total_runs: int = 0
    internal_failures: int = 0
    external_exact_matches: int = 0
    external_expected_divergences: int = 0
    external_failures: int = 0
    normalizer_fires: dict[str, int] = field(default_factory=dict)
    unit_expect_fires: dict[str, int] = field(default_factory=dict)

    def record_verdict(self, verdict: DiffVerdict) -> None:
        self.total_runs += 1
        if verdict.layer == "internal":
            self.internal_failures += 1
            return
        if verdict.status == "PASS":
            self.external_exact_matches += 1
        elif verdict.status == "EXPECTED_DIVERGENCE":
            self.external_expected_divergences += 1
            for div_id, count in verdict.normalizer_hits.items():
                self.normalizer_fires[div_id] = (
                    self.normalizer_fires.get(div_id, 0) + count
                )
        else:
            self.external_failures += 1

    def record_expect(self, div_id: str) -> None:
        self.unit_expect_fires[div_id] = self.unit_expect_fires.get(div_id, 0) + 1

    def snapshot(self) -> dict[str, Any]:
        return {
            "total_runs": self.total_runs,
            "internal_failures": self.internal_failures,
            "external_exact_matches": self.external_exact_matches,
            "external_expected_divergences": self.external_expected_divergences,
            "external_failures": self.external_failures,
            "normalizer_fires": dict(sorted(self.normalizer_fires.items())),
            "unit_expect_fires": dict(sorted(self.unit_expect_fires.items())),
        }

    def reset(self) -> None:
        self.total_runs = 0
        self.internal_failures = 0
        self.external_exact_matches = 0
        self.external_expected_divergences = 0
        self.external_failures = 0
        self.normalizer_fires.clear()
        self.unit_expect_fires.clear()


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def exact_equal(a: Any, b: Any) -> bool:
    """Strict structural equality distinguishing bool/int, signed zero, and types."""
    if type(a) is not type(b):
        return False
    if isinstance(a, float):
        if math.isnan(a) and math.isnan(b):
            return True
        if a == 0.0 and b == 0.0:
            return math.copysign(1.0, a) == math.copysign(1.0, b)
        return a == b
    if isinstance(a, dict):
        if a.keys() != b.keys():
            return False
        return all(exact_equal(a[k], b[k]) for k in a)
    if isinstance(a, (list, tuple)):
        if len(a) != len(b):
            return False
        return all(exact_equal(x, y) for x, y in zip(a, b))
    if isinstance(a, (set, frozenset)):
        return a == b
    return bool(a == b)


def _other_keys_equal(
    pyjit_out: Mapping[str, Any],
    cpython_out: Mapping[str, Any],
    exempt_keys: frozenset[str],
) -> tuple[bool, list[str]]:
    all_keys = (set(pyjit_out.keys()) | set(cpython_out.keys())) - set(exempt_keys)
    diffs: list[str] = []
    for key in sorted(all_keys):
        in_p = key in pyjit_out
        in_c = key in cpython_out
        if in_p != in_c or not exact_equal(pyjit_out[key], cpython_out[key]):
            diffs.append(key)
    return (not diffs, diffs)


def _match_mon_word_offset(
    pyjit_out: Any,
    cpython_out: Any,
    entry: DivergenceEntry,
) -> MatcherResult:
    """DIV-MON-001: exact matcher for word-granular exception monitoring offsets.

    Zero fuzzy offset tolerances: requires identical event kind (within the
    declared exception-class set), identical event count and order, identical
    line and semantic register-IR word, valid even co_code offset, and exact
    equality on every field other than `offset`.
    """
    if not isinstance(pyjit_out, Mapping) or not isinstance(cpython_out, Mapping):
        return MatcherResult(False, entry.id, details="outputs are not mappings")

    ok_other, bad_keys = _other_keys_equal(
        pyjit_out, cpython_out, frozenset({"monitoring_events"})
    )
    if not ok_other:
        return MatcherResult(
            False, entry.id, details=f"non-monitoring fields differ: {bad_keys}"
        )

    p_events = pyjit_out.get("monitoring_events")
    c_events = cpython_out.get("monitoring_events")
    if not isinstance(p_events, list) or not isinstance(c_events, list):
        return MatcherResult(False, entry.id, details="missing monitoring_events list")
    if len(p_events) != len(c_events):
        return MatcherResult(
            False,
            entry.id,
            details=(
                f"monitoring event count mismatch: pyjit={len(p_events)} "
                f"cpython={len(c_events)}"
            ),
        )

    allowed_events = frozenset(entry.events)
    hits = 0
    for idx, (pe, ce) in enumerate(zip(p_events, c_events)):
        if exact_equal(pe, ce):
            continue
        if not isinstance(pe, Mapping) or not isinstance(ce, Mapping):
            return MatcherResult(
                False, entry.id, details=f"event[{idx}] is not a mapping"
            )
        ev_kind = pe.get("event")
        if ev_kind != ce.get("event") or ev_kind not in allowed_events:
            return MatcherResult(
                False,
                entry.id,
                details=(
                    f"event[{idx}] kind {ev_kind!r}/{ce.get('event')!r} "
                    f"not eligible for {entry.id}"
                ),
            )
        ev_ok, ev_diffs = _other_keys_equal(pe, ce, frozenset({"offset"}))
        if not ev_ok:
            return MatcherResult(
                False,
                entry.id,
                details=f"event[{idx}] differs outside offset: {ev_diffs}",
            )
        if pe.get("line") is None or pe.get("line") != ce.get("line"):
            return MatcherResult(
                False, entry.id, details=f"event[{idx}] missing or mismatched line"
            )
        p_off = pe.get("offset")
        c_off = ce.get("offset")
        if not _is_int(p_off) or not _is_int(c_off) or p_off < 0 or (p_off % 2) != 0:
            return MatcherResult(
                False,
                entry.id,
                details=f"event[{idx}] invalid pyjit offset {p_off!r}",
            )
        code_len = pe.get("code_len")
        if code_len is not None:
            if not _is_int(code_len) or not (0 <= p_off < code_len):
                return MatcherResult(
                    False,
                    entry.id,
                    details=(
                        f"event[{idx}] offset {p_off} out of co_code bounds "
                        f"[0, {code_len})"
                    ),
                )
        word_span = pe.get("word_span")
        if word_span is not None:
            if (
                not isinstance(word_span, (list, tuple))
                or len(word_span) != 2
                or not _is_int(word_span[0])
                or not _is_int(word_span[1])
                or not (word_span[0] <= p_off < word_span[1])
                or not (word_span[0] <= c_off < word_span[1])
            ):
                return MatcherResult(
                    False,
                    entry.id,
                    details=(
                        f"event[{idx}] offsets ({p_off}, {c_off}) outside "
                        f"semantic word_span {word_span!r}"
                    ),
                )
        hits += 1

    if hits == 0:
        return MatcherResult(False, entry.id, details="no eligible offset diff found")
    return MatcherResult(
        True,
        entry.id,
        hits=hits,
        details=f"matched {hits} word-granular exception monitoring offset(s)",
    )


def _match_jump_conservative_refusal(
    pyjit_out: Any,
    cpython_out: Any,
    entry: DivergenceEntry,
) -> MatcherResult:
    """DIV-JUMP-001: exact matcher for conservative exotic jump refusal.

    Enforces the jump safety ceiling (never waives PyJIT accepting a jump that
    CPython rejects), requires the exact `PyJIT DIV-JUMP-001:` ValueError prefix,
    and requires atomic unchanged state_before == state_after.
    """
    if not isinstance(pyjit_out, Mapping) or not isinstance(cpython_out, Mapping):
        return MatcherResult(False, entry.id, details="outputs are not mappings")

    py_jump = pyjit_out.get("jump_outcome")
    cp_jump = cpython_out.get("jump_outcome")
    if not isinstance(py_jump, Mapping) or not isinstance(cp_jump, Mapping):
        return MatcherResult(False, entry.id, details="missing jump_outcome mapping")

    if pyjit_out.get("returncode", 0) != 0:
        return MatcherResult(
            False,
            entry.id,
            details=f"non-zero pyjit returncode {pyjit_out.get('returncode')!r}",
        )

    ok_other, bad_keys = _other_keys_equal(
        pyjit_out,
        cpython_out,
        frozenset({"jump_outcome", "result", "exception", "returncode"}),
    )
    if not ok_other:
        return MatcherResult(
            False, entry.id, details=f"unrelated fields differ: {bad_keys}"
        )

    py_accepted = py_jump.get("accepted")
    cp_accepted = cp_jump.get("accepted")
    cp_unsound = bool(cp_jump.get("cpython_unsound", False))

    # Tier-A soundness ceiling: NEVER waive PyJIT accepting what CPython rejects.
    if py_accepted is True and cp_accepted is False:
        return MatcherResult(
            False,
            entry.id,
            details="Tier-A violation: PyJIT accepted a jump that CPython rejected",
        )
    if py_accepted is not False or (cp_accepted is not True and not cp_unsound):
        return MatcherResult(
            False,
            entry.id,
            details=(
                f"not a conservative refusal (pyjit={py_accepted!r}, "
                f"cpython={cp_accepted!r}, cpython_unsound={cp_unsound!r})"
            ),
        )

    kind = py_jump.get("kind")
    if kind != cp_jump.get("kind") or kind not in frozenset(entry.jump_kinds):
        return MatcherResult(
            False,
            entry.id,
            details=f"jump kind {kind!r} not in DIV-JUMP-001 scope",
        )

    if py_jump.get("error_type") != "ValueError":
        return MatcherResult(
            False,
            entry.id,
            details=f"expected ValueError, got {py_jump.get('error_type')!r}",
        )
    err_msg = py_jump.get("error_message")
    prefix = entry.error_prefix or "PyJIT DIV-JUMP-001:"
    if not isinstance(err_msg, str) or not err_msg.startswith(prefix):
        return MatcherResult(
            False,
            entry.id,
            details=f"ValueError message missing required prefix {prefix!r}",
        )

    # Atomicity invariant: frame, locals, exception stack, and CMs untouched.
    if "state_before" not in py_jump or "state_after" not in py_jump:
        return MatcherResult(
            False,
            entry.id,
            details="missing state_before/state_after atomicity proof",
        )
    if not exact_equal(py_jump["state_before"], py_jump["state_after"]):
        return MatcherResult(
            False,
            entry.id,
            details="refusal violated atomicity: state_before != state_after",
        )

    # Verify control-run equivalence if return value changed due to refusal.
    if "control_result" in py_jump:
        if not exact_equal(pyjit_out.get("result"), py_jump["control_result"]):
            return MatcherResult(
                False,
                entry.id,
                details="post-refusal result does not match control_result",
            )
    elif not exact_equal(pyjit_out.get("result"), cpython_out.get("result")):
        return MatcherResult(
            False,
            entry.id,
            details="result differs without control_result verification",
        )

    # Any top-level exception difference must match the exact refusal error.
    if not exact_equal(pyjit_out.get("exception"), cpython_out.get("exception")):
        expected_exc = {"type": "ValueError", "message": err_msg}
        if not exact_equal(pyjit_out.get("exception"), expected_exc):
            return MatcherResult(
                False,
                entry.id,
                details="top-level exception does not match DIV-JUMP-001 refusal",
            )

    return MatcherResult(
        True,
        entry.id,
        hits=1,
        details=f"matched atomic conservative refusal for {kind}",
    )


def _match_inline_scalar_identity(
    pyjit_out: Any,
    cpython_out: Any,
    entry: DivergenceEntry,
) -> MatcherResult:
    """DIV-VAL-001: exact matcher for inline int51/float identity introspection.

    Preserves value equality, hashing, type(), and distinct computed NaNs.
    """
    if not isinstance(pyjit_out, Mapping) or not isinstance(cpython_out, Mapping):
        return MatcherResult(False, entry.id, details="outputs are not mappings")

    ok_other, bad_keys = _other_keys_equal(
        pyjit_out, cpython_out, frozenset({"value_introspection"})
    )
    if not ok_other:
        return MatcherResult(
            False, entry.id, details=f"non-introspection fields differ: {bad_keys}"
        )

    p_val = pyjit_out.get("value_introspection")
    c_val = cpython_out.get("value_introspection")
    if isinstance(p_val, Mapping) and isinstance(c_val, Mapping):
        p_records = [p_val]
        c_records = [c_val]
    elif isinstance(p_val, list) and isinstance(c_val, list):
        p_records = p_val
        c_records = c_val
    else:
        return MatcherResult(
            False, entry.id, details="missing value_introspection records"
        )

    if len(p_records) != len(c_records):
        return MatcherResult(
            False, entry.id, details="value_introspection record count mismatch"
        )

    allowed_kinds = frozenset(entry.scalar_kinds)
    allowed_ops = frozenset(entry.introspection_ops)
    hits = 0
    for idx, (pr, cr) in enumerate(zip(p_records, c_records)):
        if exact_equal(pr, cr):
            continue
        if not isinstance(pr, Mapping) or not isinstance(cr, Mapping):
            return MatcherResult(
                False, entry.id, details=f"record[{idx}] is not a mapping"
            )
        kind = pr.get("kind")
        op = pr.get("op")
        if kind != cr.get("kind") or kind not in allowed_kinds:
            return MatcherResult(
                False,
                entry.id,
                details=f"record[{idx}] kind {kind!r} outside DIV-VAL-001 scope",
            )
        if op != cr.get("op") or op not in allowed_ops:
            return MatcherResult(
                False,
                entry.id,
                details=f"record[{idx}] op {op!r} outside DIV-VAL-001 scope",
            )
        rec_ok, rec_diffs = _other_keys_equal(pr, cr, frozenset({"observed"}))
        if not rec_ok:
            return MatcherResult(
                False,
                entry.id,
                details=f"record[{idx}] differs outside observed: {rec_diffs}",
            )
        if (
            pr.get("value_equal") is not True
            or pr.get("type_equal") is not True
            or pr.get("hash_equal") is not True
        ):
            return MatcherResult(
                False,
                entry.id,
                details=f"record[{idx}] failed value/type/hash invariant",
            )
        if kind == "float" and pr.get("distinct_nans_preserved") is not True:
            return MatcherResult(
                False,
                entry.id,
                details=f"record[{idx}] failed distinct computed NaN invariant",
            )
        hits += 1

    if hits == 0:
        return MatcherResult(False, entry.id, details="no eligible scalar identity diff")
    return MatcherResult(
        True,
        entry.id,
        hits=hits,
        details=f"matched {hits} inline scalar identity introspection diff(s)",
    )


def _match_gc_and_teardown_order(
    pyjit_out: Any,
    cpython_out: Any,
    entry: DivergenceEntry,
) -> MatcherResult:
    """DIV-GC-001: exact matcher for cyclic GC timing and frame-exit slot order.

    Non-cyclic immediate refcount destruction must remain synchronous, no
    reachable object may be collected, and no finalizer may run twice.
    """
    if not isinstance(pyjit_out, Mapping) or not isinstance(cpython_out, Mapping):
        return MatcherResult(False, entry.id, details="outputs are not mappings")

    ok_other, bad_keys = _other_keys_equal(
        pyjit_out, cpython_out, frozenset({"gc_events"})
    )
    if not ok_other:
        return MatcherResult(
            False, entry.id, details=f"non-gc fields differ: {bad_keys}"
        )

    p_gc = pyjit_out.get("gc_events")
    c_gc = cpython_out.get("gc_events")
    if not isinstance(p_gc, Mapping) or not isinstance(c_gc, Mapping):
        return MatcherResult(False, entry.id, details="missing gc_events mapping")

    kind = p_gc.get("kind")
    if kind != c_gc.get("kind") or kind not in frozenset(entry.gc_kinds):
        return MatcherResult(
            False, entry.id, details=f"gc kind {kind!r} outside DIV-GC-001 scope"
        )

    if p_gc.get("synchronous_noncyclic_intact") is not True:
        return MatcherResult(
            False,
            entry.id,
            details="Tier-A violation: non-cyclic immediate refcount destruction changed",
        )
    if p_gc.get("reachable_collected") is not False:
        return MatcherResult(
            False, entry.id, details="invariant violation: reachable object collected"
        )
    if p_gc.get("duplicate_finalizers") is not False:
        return MatcherResult(
            False, entry.id, details="invariant violation: duplicate finalizer ran"
        )

    if kind == "frame_exit_local_teardown":
        p_order = p_gc.get("finalized_order")
        c_order = c_gc.get("finalized_order")
        if not isinstance(p_order, list) or not isinstance(c_order, list):
            return MatcherResult(
                False, entry.id, details="missing finalized_order list"
            )
        if exact_equal(p_order, c_order):
            return MatcherResult(
                False, entry.id, details="finalized_order did not differ"
            )
        if sorted(p_order) != sorted(c_order):
            return MatcherResult(
                False,
                entry.id,
                details="finalized multiset mismatch on frame exit teardown",
            )
        gc_ok, gc_diffs = _other_keys_equal(p_gc, c_gc, frozenset({"finalized_order"}))
        if not gc_ok:
            return MatcherResult(
                False,
                entry.id,
                details=f"gc_events differs outside finalized_order: {gc_diffs}",
            )
        return MatcherResult(
            True,
            entry.id,
            hits=1,
            details="matched frame-exit local teardown __del__ permutation",
        )

    # cyclic_gc_timing
    p_after = p_gc.get("after_collect_finalized")
    c_after = c_gc.get("after_collect_finalized")
    if not isinstance(p_after, list) or not isinstance(c_after, list):
        return MatcherResult(
            False, entry.id, details="missing after_collect_finalized list"
        )
    if sorted(p_after) != sorted(c_after):
        return MatcherResult(
            False,
            entry.id,
            details="post-gc.collect() finalized set mismatch",
        )
    gc_ok, gc_diffs = _other_keys_equal(
        p_gc,
        c_gc,
        frozenset({"pre_collect_finalized", "after_collect_finalized"}),
    )
    if not gc_ok:
        return MatcherResult(
            False,
            entry.id,
            details=f"gc_events differs outside cyclic timing fields: {gc_diffs}",
        )
    return MatcherResult(
        True,
        entry.id,
        hits=1,
        details="matched cyclic GC collection timing difference",
    )


def _match_ir_slot_limit(
    pyjit_out: Any,
    cpython_out: Any,
    entry: DivergenceEntry,
) -> MatcherResult:
    """DIV-LIMIT-001: exact matcher for per-function IR_MAX_SLOTS = 4095 ceiling."""
    if not isinstance(pyjit_out, Mapping) or not isinstance(cpython_out, Mapping):
        return MatcherResult(False, entry.id, details="outputs are not mappings")

    if pyjit_out.get("returncode", 0) != 0:
        return MatcherResult(
            False,
            entry.id,
            details=f"non-zero pyjit returncode {pyjit_out.get('returncode')!r}",
        )

    ok_other, bad_keys = _other_keys_equal(
        pyjit_out,
        cpython_out,
        frozenset({"ir_limit", "result", "exception", "returncode"}),
    )
    if not ok_other:
        return MatcherResult(
            False, entry.id, details=f"unrelated fields differ: {bad_keys}"
        )

    py_lim = pyjit_out.get("ir_limit")
    if not isinstance(py_lim, Mapping):
        return MatcherResult(False, entry.id, details="missing ir_limit payload")

    limit_value = entry.limit_value if entry.limit_value is not None else 4095
    nslots = py_lim.get("nslots")
    if not _is_int(nslots) or nslots <= limit_value:
        return MatcherResult(
            False,
            entry.id,
            details=(
                f"nslots={nslots!r} does not exceed IR_MAX_SLOTS={limit_value}"
            ),
        )
    if py_lim.get("limit") != limit_value:
        return MatcherResult(
            False,
            entry.id,
            details=f"reported limit {py_lim.get('limit')!r} != {limit_value}",
        )
    if py_lim.get("error_type") != "RuntimeError":
        return MatcherResult(
            False,
            entry.id,
            details=f"expected RuntimeError, got {py_lim.get('error_type')!r}",
        )
    err_msg = py_lim.get("error_message")
    if not isinstance(err_msg, str) or f"limit {limit_value}" not in err_msg:
        return MatcherResult(
            False,
            entry.id,
            details=f"RuntimeError message missing 'limit {limit_value}'",
        )
    if pyjit_out.get("result") is not None:
        return MatcherResult(
            False,
            entry.id,
            details="expected None result when assembly raises IR_MAX_SLOTS error",
        )
    if pyjit_out.get("exception") is not None:
        expected_exc = {"type": "RuntimeError", "message": err_msg}
        if not exact_equal(pyjit_out.get("exception"), expected_exc):
            return MatcherResult(
                False,
                entry.id,
                details="top-level exception does not match ir_limit RuntimeError",
            )
    return MatcherResult(
        True,
        entry.id,
        hits=1,
        details=f"matched IR_MAX_SLOTS ({limit_value}) ceiling for nslots={nslots}",
    )


MatcherFn = Callable[[Any, Any, DivergenceEntry], MatcherResult]

MATCHERS: dict[str, MatcherFn] = {
    "mon_word_offset": _match_mon_word_offset,
    "jump_conservative_refusal": _match_jump_conservative_refusal,
    "inline_scalar_identity": _match_inline_scalar_identity,
    "gc_and_teardown_order": _match_gc_and_teardown_order,
    "ir_slot_limit": _match_ir_slot_limit,
}


def validate_manifest_data(data: Mapping[str, Any]) -> list[str]:
    """Validate parsed TOML manifest structure and contract invariants.

    Returns a list of human-readable error strings (empty when valid).
    """
    errors: list[str] = []
    if not isinstance(data, Mapping):
        return ["manifest root must be a TOML table"]

    for key in REQUIRED_TOP_LEVEL_KEYS:
        if key not in data:
            errors.append(f"missing required top-level key: {key!r}")

    unknown_top = set(data.keys()) - set(REQUIRED_TOP_LEVEL_KEYS)
    if unknown_top:
        errors.append(f"unknown top-level keys: {sorted(unknown_top)}")

    if data.get("schema_version") != 1:
        errors.append(
            f"schema_version must be 1, got {data.get('schema_version')!r}"
        )
    if data.get("default_action") != "fail":
        errors.append(
            f"default_action must be 'fail', got {data.get('default_action')!r}"
        )
    if data.get("internal_pyjit_waivers") is not False:
        errors.append(
            "internal_pyjit_waivers must be false (zero waivers across PyJIT tiers)"
        )

    modes = data.get("pyjit_modes")
    if (
        not isinstance(modes, list)
        or not modes
        or not all(isinstance(m, str) and m.strip() for m in modes)
    ):
        errors.append("pyjit_modes must be a non-empty list of non-empty strings")

    tier_a = data.get("tier_a")
    if not isinstance(tier_a, Mapping):
        errors.append("tier_a must be a TOML table")
    else:
        if tier_a.get("waivers_allowed") is not False:
            errors.append("tier_a.waivers_allowed must be false")
        guarantees = tier_a.get("guarantees")
        if (
            not isinstance(guarantees, list)
            or not guarantees
            or not all(isinstance(g, str) and g.strip() for g in guarantees)
        ):
            errors.append(
                "tier_a.guarantees must be a non-empty list of non-empty strings"
            )

    raw_entries = data.get("divergences")
    if not isinstance(raw_entries, list) or not raw_entries:
        errors.append("divergences must be a non-empty array of tables")
        return errors

    seen_ids: set[str] = set()
    seen_normalizers: dict[str, str] = {}
    for idx, item in enumerate(raw_entries):
        prefix = f"divergences[{idx}]"
        if not isinstance(item, Mapping):
            errors.append(f"{prefix}: entry must be a table")
            continue

        missing = [k for k in REQUIRED_ENTRY_KEYS if k not in item]
        if missing:
            errors.append(f"{prefix}: missing required keys {missing}")

        unknown = set(item.keys()) - ALLOWED_ENTRY_KEYS
        if unknown:
            errors.append(f"{prefix}: unknown keys {sorted(unknown)}")

        div_id = item.get("id")
        if not isinstance(div_id, str) or not ID_PATTERN.match(div_id):
            errors.append(
                f"{prefix}: id {div_id!r} must match {ID_PATTERN.pattern!r}"
            )
        else:
            prefix = f"{prefix} ({div_id})"
            if div_id in seen_ids:
                errors.append(f"{prefix}: duplicate divergence id {div_id!r}")
            seen_ids.add(div_id)

        if item.get("status") != "accepted":
            errors.append(
                f"{prefix}: status must be 'accepted', got {item.get('status')!r}"
            )
        if item.get("tier") != "B":
            errors.append(
                f"{prefix}: tier must be 'B' (Tier A is never waived), "
                f"got {item.get('tier')!r}"
            )

        for str_field in ("category", "rationale", "scope"):
            val = item.get(str_field)
            if not isinstance(val, str) or not val.strip():
                errors.append(f"{prefix}: {str_field} must be a non-empty string")

        normalizer = item.get("normalizer")
        if not isinstance(normalizer, str) or normalizer not in MATCHERS:
            errors.append(
                f"{prefix}: normalizer {normalizer!r} is not a registered matcher "
                f"(known: {sorted(MATCHERS)})"
            )
        else:
            if normalizer in seen_normalizers:
                errors.append(
                    f"{prefix}: normalizer {normalizer!r} collides with "
                    f"{seen_normalizers[normalizer]!r}"
                )
            elif isinstance(div_id, str):
                seen_normalizers[normalizer] = div_id

        removed = item.get("removed_symbols")
        if not isinstance(removed, list) or not all(
            isinstance(sym, str) and sym.strip() for sym in removed
        ):
            errors.append(
                f"{prefix}: removed_symbols must be a list of non-empty strings"
            )

        tests = item.get("tests")
        if (
            not isinstance(tests, list)
            or not tests
            or not all(isinstance(t, str) and t.strip() for t in tests)
        ):
            errors.append(f"{prefix}: tests must be a non-empty list of strings")

        for list_opt in (
            "invariants",
            "events",
            "jump_kinds",
            "scalar_kinds",
            "introspection_ops",
            "gc_kinds",
        ):
            if list_opt in item:
                val = item[list_opt]
                if not isinstance(val, list) or not all(
                    isinstance(x, str) and x.strip() for x in val
                ):
                    errors.append(
                        f"{prefix}: {list_opt} must be a list of non-empty strings"
                    )

        if "error_prefix" in item:
            ep = item["error_prefix"]
            if not isinstance(ep, str) or not ep.strip():
                errors.append(f"{prefix}: error_prefix must be a non-empty string")

        if "limit_value" in item:
            lv = item["limit_value"]
            if not _is_int(lv) or lv <= 0:
                errors.append(f"{prefix}: limit_value must be a positive integer")

    return errors


def load_manifest(path: str | Path | None = None) -> DivergenceManifest:
    """Load and validate a PyJIT divergence TOML manifest."""
    manifest_path = Path(path) if path is not None else DEFAULT_MANIFEST_PATH
    with manifest_path.open("rb") as fh:
        data = tomllib.load(fh)

    errors = validate_manifest_data(data)
    if errors:
        raise DivergenceContractError(
            f"Invalid divergence manifest {manifest_path}:\n- "
            + "\n- ".join(errors)
        )

    entries: dict[str, DivergenceEntry] = {}
    for item in data["divergences"]:
        entry = DivergenceEntry(
            id=item["id"],
            status=item["status"],
            tier=item["tier"],
            category=item["category"],
            rationale=item["rationale"],
            scope=item["scope"],
            normalizer=item["normalizer"],
            removed_symbols=tuple(item["removed_symbols"]),
            tests=tuple(item["tests"]),
            invariants=tuple(item.get("invariants", ())),
            events=tuple(item.get("events", ())),
            error_prefix=item.get("error_prefix"),
            jump_kinds=tuple(item.get("jump_kinds", ())),
            scalar_kinds=tuple(item.get("scalar_kinds", ())),
            introspection_ops=tuple(item.get("introspection_ops", ())),
            gc_kinds=tuple(item.get("gc_kinds", ())),
            limit_value=item.get("limit_value"),
        )
        entries[entry.id] = entry

    return DivergenceManifest(
        schema_version=data["schema_version"],
        default_action=data["default_action"],
        internal_pyjit_waivers=data["internal_pyjit_waivers"],
        pyjit_modes=tuple(data["pyjit_modes"]),
        tier_a_guarantees=tuple(data["tier_a"]["guarantees"]),
        entries=entries,
        path=manifest_path,
    )


def get_divergence(
    div_id: str,
    manifest: DivergenceManifest | None = None,
) -> DivergenceEntry:
    """Look up a registered accepted Tier-B divergence by ID."""
    mf = manifest if manifest is not None else load_manifest()
    entry = mf.entries.get(div_id)
    if entry is None or entry.status != "accepted" or entry.tier != "B":
        raise UnknownDivergenceError(
            f"Divergence {div_id!r} is not an accepted Tier-B entry in manifest"
        )
    return entry


class _DivergenceExpectation:
    """Context manager returned by `expect_divergence`."""

    def __init__(
        self,
        entry: DivergenceEntry,
        *,
        exc_type: type[BaseException] | tuple[type[BaseException], ...] | None,
        match: str | None,
        get_state: Callable[[], Any] | None,
        telemetry: OracleTelemetry | None,
    ) -> None:
        self.entry = entry
        self._exc_type = exc_type
        self._match = match
        self._get_state = get_state
        self._telemetry = telemetry
        self.exception: BaseException | None = None
        self.state_before: Any = None
        self.state_after: Any = None

    def __enter__(self) -> _DivergenceExpectation:
        if self._get_state is not None:
            self.state_before = self._get_state()
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: Any,
    ) -> bool:
        if self._exc_type is not None:
            if exc_val is None:
                raise AssertionError(
                    f"{self.entry.id}: expected {self._exc_type!r} to be raised, "
                    "but no exception occurred"
                )
            if not isinstance(exc_val, self._exc_type):
                return False
            msg = str(exc_val)
            if self.entry.error_prefix and not msg.startswith(self.entry.error_prefix):
                raise AssertionError(
                    f"{self.entry.id}: exception message {msg!r} does not start "
                    f"with required prefix {self.entry.error_prefix!r}"
                )
            if (
                self.entry.limit_value is not None
                and f"limit {self.entry.limit_value}" not in msg
            ):
                raise AssertionError(
                    f"{self.entry.id}: exception message {msg!r} does not contain "
                    f"'limit {self.entry.limit_value}'"
                )
            if self._match is not None and re.search(self._match, msg) is None:
                raise AssertionError(
                    f"{self.entry.id}: exception message {msg!r} did not match "
                    f"regex {self._match!r}"
                )
            if self._get_state is not None:
                self.state_after = self._get_state()
                if not exact_equal(self.state_before, self.state_after):
                    raise AssertionError(
                        f"{self.entry.id}: refusal violated atomicity invariant "
                        f"(before={self.state_before!r}, after={self.state_after!r})"
                    )
            self.exception = exc_val
            if self._telemetry is not None:
                self._telemetry.record_expect(self.entry.id)
            return True

        if exc_val is not None:
            return False
        if self._get_state is not None:
            self.state_after = self._get_state()
        if self._telemetry is not None:
            self._telemetry.record_expect(self.entry.id)
        return False


def expect_divergence(
    div_id: str,
    *,
    exc_type: type[BaseException] | tuple[type[BaseException], ...] | None = None,
    match: str | None = None,
    get_state: Callable[[], Any] | None = None,
    manifest: DivergenceManifest | None = None,
    telemetry: OracleTelemetry | None = None,
) -> _DivergenceExpectation:
    """Assert or scope a registered accepted Tier-B divergence in unit tests.

    Raises `UnknownDivergenceError` immediately if `div_id` is unregistered.
    When `exc_type` is supplied, validates the raised exception, required prefix
    (e.g. `PyJIT DIV-JUMP-001:`), optional regex `match`, and optional state
    atomicity (`get_state`).
    """
    entry = get_divergence(div_id, manifest=manifest)
    return _DivergenceExpectation(
        entry,
        exc_type=exc_type,
        match=match,
        get_state=get_state,
        telemetry=telemetry,
    )


def classify_diff(
    pyjit_modes_outputs: Mapping[str, Any],
    cpython_output: Any,
    manifest: DivergenceManifest | None = None,
    *,
    telemetry: OracleTelemetry | None = None,
) -> DiffVerdict:
    """Classify a differential execution across PyJIT tiers and CPython.

    Layer 1 (Internal): Compares every PyJIT mode raw against the baseline
    PyJIT mode (`JIT=off` if present, else the first mode). Zero waivers are
    permitted — any internal mismatch is always a hard FAIL.

    Layer 2 (External): Compares the unanimous PyJIT output against CPython.
    Applies ONLY exact, ID-keyed single matchers registered in `manifest`.
    Zero matches or multiple overlapping matches both FAIL (`default_action = "fail"`).
    """
    if not isinstance(pyjit_modes_outputs, Mapping) or not pyjit_modes_outputs:
        raise ValueError("pyjit_modes_outputs must be a non-empty mapping")

    mf = manifest if manifest is not None else load_manifest()
    if mf.default_action != "fail" or mf.internal_pyjit_waivers is not False:
        raise DivergenceContractError(
            "Manifest violates core policy (default_action='fail', "
            "internal_pyjit_waivers=false)"
        )

    # Layer 1: Zero internal waivers across PyJIT execution tiers.
    baseline_mode = (
        "JIT=off" if "JIT=off" in pyjit_modes_outputs else next(iter(pyjit_modes_outputs))
    )
    baseline_out = pyjit_modes_outputs[baseline_mode]
    mismatched_modes = [
        mode
        for mode, out in pyjit_modes_outputs.items()
        if mode != baseline_mode and not exact_equal(out, baseline_out)
    ]
    if mismatched_modes:
        verdict = DiffVerdict(
            ok=False,
            status="FAIL",
            layer="internal",
            matched_id=None,
            fired_ids=(),
            normalizer_hits={},
            reason="internal_pyjit_mismatch",
            details=(
                f"PyJIT internal tier mismatch vs {baseline_mode!r}: "
                f"{mismatched_modes} (zero internal waivers permitted)"
            ),
        )
        if telemetry is not None:
            telemetry.record_verdict(verdict)
        return verdict

    # Layer 2: External comparison against CPython.
    if exact_equal(baseline_out, cpython_output):
        verdict = DiffVerdict(
            ok=True,
            status="PASS",
            layer="external",
            matched_id=None,
            fired_ids=(),
            normalizer_hits={},
            reason="exact_match",
            details="PyJIT tiers agree and match CPython raw",
        )
        if telemetry is not None:
            telemetry.record_verdict(verdict)
        return verdict

    matched_results: list[MatcherResult] = []
    rejection_notes: list[str] = []
    for entry in mf.entries.values():
        if entry.status != "accepted" or entry.tier != "B":
            continue
        matcher = MATCHERS.get(entry.normalizer)
        if matcher is None:
            raise DivergenceContractError(
                f"{entry.id}: unknown normalizer {entry.normalizer!r}"
            )
        res = matcher(baseline_out, cpython_output, entry)
        if res.matched:
            matched_results.append(res)
        elif res.details:
            rejection_notes.append(f"{entry.id}: {res.details}")

    if len(matched_results) == 1:
        hit = matched_results[0]
        verdict = DiffVerdict(
            ok=True,
            status="EXPECTED_DIVERGENCE",
            layer="external",
            matched_id=hit.div_id,
            fired_ids=(hit.div_id,),
            normalizer_hits={hit.div_id: hit.hits},
            reason=mf.entries[hit.div_id].normalizer,
            details=hit.details,
        )
    elif len(matched_results) > 1:
        ids = tuple(r.div_id for r in matched_results)
        verdict = DiffVerdict(
            ok=False,
            status="FAIL",
            layer="external",
            matched_id=None,
            fired_ids=ids,
            normalizer_hits={},
            reason="ambiguous_multiple_matchers",
            details=f"Multiple matchers matched simultaneously: {ids}",
        )
    else:
        verdict = DiffVerdict(
            ok=False,
            status="FAIL",
            layer="external",
            matched_id=None,
            fired_ids=(),
            normalizer_hits={},
            reason="undeclared_divergence",
            details=(
                "PyJIT differs from CPython without matching any accepted "
                "Tier-B divergence (" + "; ".join(rejection_notes) + ")"
            ),
        )

    if telemetry is not None:
        telemetry.record_verdict(verdict)
    return verdict
