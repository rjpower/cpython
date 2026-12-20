"""Unit and mutation tests for the PyJIT divergence contract and dual-layer oracle."""

from __future__ import annotations

import contextlib
import copy
import importlib.util
import io
from pathlib import Path
import tempfile
import tomllib
import unittest

from test.support.pyjit_divergence import (
    DEFAULT_MANIFEST_PATH,
    DivergenceContractError,
    OracleTelemetry,
    UnknownDivergenceError,
    classify_diff,
    expect_divergence,
    load_manifest,
    validate_manifest_data,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECKER_PATH = REPO_ROOT / "Tools" / "pyjit" / "check_divergences.py"

EXPECTED_IDS = frozenset(
    {
        "DIV-MON-001",
        "DIV-JUMP-001",
        "DIV-VAL-001",
        "DIV-GC-001",
        "DIV-LIMIT-001",
    }
)

ALL_PYJIT_MODES = (
    "JIT=off",
    "JIT=on TRACE=on",
    "JIT=always",
    "TRACE=always",
    "TRACE=exits",
    "TRACE=deopt",
)


def _load_checker_module():
    spec = importlib.util.spec_from_file_location(
        "pyjit_check_divergences", CHECKER_PATH
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _all_modes(payload):
    return {mode: copy.deepcopy(payload) for mode in ALL_PYJIT_MODES}


class DivergenceManifestSchemaTests(unittest.TestCase):
    def test_authoritative_manifest_loads_and_matches_contract(self):
        manifest = load_manifest(DEFAULT_MANIFEST_PATH)
        self.assertEqual(manifest.schema_version, 1)
        self.assertEqual(manifest.default_action, "fail")
        self.assertIs(manifest.internal_pyjit_waivers, False)
        self.assertEqual(manifest.ids, EXPECTED_IDS)
        for entry in manifest.entries.values():
            self.assertEqual(entry.status, "accepted")
            self.assertEqual(entry.tier, "B")
            self.assertTrue(entry.category)
            self.assertTrue(entry.rationale)
            self.assertTrue(entry.scope)
            self.assertTrue(entry.normalizer)
            self.assertIsInstance(entry.removed_symbols, tuple)
            self.assertTrue(entry.tests)

    def _raw_manifest(self):
        with DEFAULT_MANIFEST_PATH.open("rb") as fh:
            return tomllib.load(fh)

    def test_schema_rejects_default_action_not_fail(self):
        data = self._raw_manifest()
        data["default_action"] = "allow"
        errors = validate_manifest_data(data)
        self.assertTrue(any("default_action" in e for e in errors), errors)

    def test_schema_rejects_internal_pyjit_waivers_enabled(self):
        data = self._raw_manifest()
        data["internal_pyjit_waivers"] = True
        errors = validate_manifest_data(data)
        self.assertTrue(any("internal_pyjit_waivers" in e for e in errors), errors)

    def test_schema_rejects_tier_a_divergence(self):
        data = self._raw_manifest()
        data["divergences"][0]["tier"] = "A"
        errors = validate_manifest_data(data)
        self.assertTrue(any("tier must be 'B'" in e for e in errors), errors)

    def test_schema_rejects_non_accepted_status(self):
        data = self._raw_manifest()
        data["divergences"][0]["status"] = "proposed"
        errors = validate_manifest_data(data)
        self.assertTrue(any("status must be 'accepted'" in e for e in errors), errors)

    def test_schema_rejects_unknown_normalizer(self):
        data = self._raw_manifest()
        data["divergences"][0]["normalizer"] = "fuzzy_offset_tolerance"
        errors = validate_manifest_data(data)
        self.assertTrue(any("not a registered matcher" in e for e in errors), errors)

    def test_schema_rejects_missing_required_fields(self):
        data = self._raw_manifest()
        del data["divergences"][0]["rationale"]
        del data["divergences"][0]["removed_symbols"]
        errors = validate_manifest_data(data)
        self.assertTrue(any("missing required keys" in e for e in errors), errors)

    def test_schema_rejects_duplicate_ids_and_colliding_normalizers(self):
        data = self._raw_manifest()
        data["divergences"].append(copy.deepcopy(data["divergences"][0]))
        errors = validate_manifest_data(data)
        self.assertTrue(any("duplicate divergence id" in e for e in errors), errors)
        self.assertTrue(any("collides with" in e for e in errors), errors)

    def test_load_manifest_raises_on_invalid_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "bad.toml"
            bad.write_text('schema_version = 1\ndefault_action = "pass"\n', encoding="utf-8")
            with self.assertRaises(DivergenceContractError):
                load_manifest(bad)


class CheckDivergencesToolTests(unittest.TestCase):
    def setUp(self):
        self.checker = _load_checker_module()
        self.manifest = load_manifest(DEFAULT_MANIFEST_PATH)

    def _make_matching_docs(self, directory: Path) -> Path:
        lines = ["# PyJIT Divergence Contract\n"]
        for div_id in sorted(self.manifest.ids):
            lines.append(f"### `{div_id}` — Spec\n\nBody for `{div_id}`.\n")
        docs = directory / "DIVERGENCES.md"
        docs.write_text("\n".join(lines), encoding="utf-8")
        return docs

    def test_docs_parity_passes_on_exact_match(self):
        with tempfile.TemporaryDirectory() as tmp:
            docs = self._make_matching_docs(Path(tmp))
            errors = self.checker.check_docs_parity(self.manifest, docs)
            self.assertEqual(errors, [])

    def test_docs_parity_fails_on_missing_heading(self):
        with tempfile.TemporaryDirectory() as tmp:
            docs = Path(tmp) / "DIVERGENCES.md"
            kept = sorted(self.manifest.ids)[:-1]
            docs.write_text(
                "\n".join(f"### `{d}`\n" for d in kept),
                encoding="utf-8",
            )
            errors = self.checker.check_docs_parity(self.manifest, docs)
            self.assertTrue(any("missing '###' section headings" in e for e in errors), errors)

    def test_docs_parity_fails_on_undeclared_stray_id(self):
        with tempfile.TemporaryDirectory() as tmp:
            docs = self._make_matching_docs(Path(tmp))
            with docs.open("a", encoding="utf-8") as fh:
                fh.write("\nAlso see `DIV-BOGUS-999`.\n")
            errors = self.checker.check_docs_parity(self.manifest, docs)
            self.assertTrue(any("DIV-BOGUS-999" in e for e in errors), errors)

    def test_docs_parity_fails_on_duplicate_heading(self):
        with tempfile.TemporaryDirectory() as tmp:
            docs = self._make_matching_docs(Path(tmp))
            with docs.open("a", encoding="utf-8") as fh:
                fh.write("\n### `DIV-MON-001` — Duplicate\n")
            errors = self.checker.check_docs_parity(self.manifest, docs)
            self.assertTrue(any("duplicate" in e for e in errors), errors)

    def test_removed_symbols_detects_reintroduced_symbol(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            py_dir = root / "Python"
            py_dir.mkdir()
            src = py_dir / "instrumentation.c"
            src.write_text("static int caller_raise_offset(void) { return 0; }\n", encoding="utf-8")

            entry = self.manifest.entries["DIV-MON-001"]
            mutated = entry.__class__(
                **{**entry.__dict__, "removed_symbols": ("caller_raise_offset",)}
            )
            errors = self.checker.check_removed_symbols(root, [mutated])
            self.assertEqual(len(errors), 1)
            self.assertIn("caller_raise_offset", errors[0])
            self.assertIn("Python/instrumentation.c:1", errors[0])

            # Deleting the symbol makes the check pass cleanly.
            src.write_text("static int word_offset_only(void) { return 0; }\n", encoding="utf-8")
            self.assertEqual(self.checker.check_removed_symbols(root, [mutated]), [])

    def test_cli_main_pass_and_fail_exit_codes(self):
        with tempfile.TemporaryDirectory() as tmp:
            docs = self._make_matching_docs(Path(tmp))
            out_buf = io.StringIO()
            err_buf = io.StringIO()
            with (
                contextlib.redirect_stdout(out_buf),
                contextlib.redirect_stderr(err_buf),
            ):
                rc = self.checker.main(
                    [
                        "--manifest",
                        str(DEFAULT_MANIFEST_PATH),
                        "--docs-md",
                        str(docs),
                        "--repo-root",
                        str(REPO_ROOT),
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertIn("check_divergences: OK", out_buf.getvalue())
            self.assertEqual(err_buf.getvalue(), "")

            bad_docs = Path(tmp) / "DRIFTED.md"
            bad_docs.write_text("### `DIV-MON-001`\n", encoding="utf-8")
            out_buf = io.StringIO()
            err_buf = io.StringIO()
            with (
                contextlib.redirect_stdout(out_buf),
                contextlib.redirect_stderr(err_buf),
            ):
                rc_fail = self.checker.main(
                    [
                        "--manifest",
                        str(DEFAULT_MANIFEST_PATH),
                        "--docs-md",
                        str(bad_docs),
                        "--repo-root",
                        str(REPO_ROOT),
                    ]
                )
            self.assertNotEqual(rc_fail, 0)
            self.assertIn("check_divergences: FAILED", err_buf.getvalue())


class ExpectDivergenceUnitHelperTests(unittest.TestCase):
    def test_unregistered_id_raises_unknown_divergence(self):
        with self.assertRaises(UnknownDivergenceError):
            expect_divergence("DIV-UNDECLARED-999")

    def test_div_jump_001_valid_atomic_refusal_passes_with_telemetry(self):
        telemetry = OracleTelemetry()
        frame_state = {"lineno": 12, "exc": None, "cms": ["cm1"]}

        with expect_divergence(
            "DIV-JUMP-001",
            exc_type=ValueError,
            get_state=lambda: copy.deepcopy(frame_state),
            telemetry=telemetry,
        ) as ctx:
            raise ValueError("PyJIT DIV-JUMP-001: cannot jump across sibling with bodies")

        self.assertIsInstance(ctx.exception, ValueError)
        self.assertEqual(ctx.state_before, ctx.state_after)
        self.assertEqual(telemetry.unit_expect_fires, {"DIV-JUMP-001": 1})

    def test_div_jump_001_rejects_missing_prefix(self):
        with self.assertRaises(AssertionError):
            with expect_divergence("DIV-JUMP-001", exc_type=ValueError):
                raise ValueError("cannot jump across sibling with bodies")

    def test_div_jump_001_rejects_mutated_state(self):
        frame_state = {"lineno": 12, "cms": ["cm1"]}
        with self.assertRaises(AssertionError):
            with expect_divergence(
                "DIV-JUMP-001",
                exc_type=ValueError,
                get_state=lambda: copy.deepcopy(frame_state),
            ):
                frame_state["cms"].pop()
                raise ValueError("PyJIT DIV-JUMP-001: corrupted state before refusal")

    def test_div_jump_001_rejects_missing_exception(self):
        with self.assertRaises(AssertionError):
            with expect_divergence("DIV-JUMP-001", exc_type=ValueError):
                pass

    def test_div_limit_001_live_runtime_slot_ceiling(self):
        telemetry = OracleTelemetry()
        # 4096 distinct local assignments exceed IR_MAX_SLOTS (4095).
        lines = ["def _too_many_locals():"]
        lines.extend(f"    v{i} = {i}" for i in range(4096))
        lines.append("    return v0")
        source = "\n".join(lines)
        ns: dict[str, object] = {}
        with expect_divergence(
            "DIV-LIMIT-001",
            exc_type=RuntimeError,
            match=r"limit 4095",
            telemetry=telemetry,
        ) as ctx:
            exec(compile(source, "<test_div_limit_001>", "exec"), ns)
            ns["_too_many_locals"]()
        self.assertIn("4095", str(ctx.exception))
        self.assertEqual(telemetry.unit_expect_fires, {"DIV-LIMIT-001": 1})


class DualLayerOracleMutationTests(unittest.TestCase):
    def setUp(self):
        self.manifest = load_manifest(DEFAULT_MANIFEST_PATH)
        self.telemetry = OracleTelemetry()

    def test_exact_match_passes_with_zero_normalizer_fires(self):
        payload = {"returncode": 0, "result": [1, 2, 3], "exception": None}
        verdict = classify_diff(
            _all_modes(payload), payload, self.manifest, telemetry=self.telemetry
        )
        self.assertTrue(verdict.ok)
        self.assertEqual(verdict.status, "PASS")
        self.assertEqual(verdict.layer, "external")
        self.assertIsNone(verdict.matched_id)
        self.assertEqual(verdict.normalizer_hits, {})
        self.assertEqual(self.telemetry.normalizer_fires, {})

    def test_undeclared_divergence_fails_by_default(self):
        pyjit = {"returncode": 0, "result": 41, "exception": None}
        cpython = {"returncode": 0, "result": 42, "exception": None}
        verdict = classify_diff(
            _all_modes(pyjit), cpython, self.manifest, telemetry=self.telemetry
        )
        self.assertFalse(verdict.ok)
        self.assertEqual(verdict.status, "FAIL")
        self.assertEqual(verdict.layer, "external")
        self.assertEqual(verdict.reason, "undeclared_divergence")
        self.assertEqual(verdict.fired_ids, ())
        self.assertEqual(self.telemetry.external_failures, 1)
        self.assertEqual(self.telemetry.normalizer_fires, {})

    def test_internal_pyjit_mismatch_always_fails_even_for_div_mon_001(self):
        """Zero internal waivers: TRACE=always offset drift vs JIT=off MUST FAIL."""
        base_events = [
            {
                "event": "RAISE",
                "code": "f",
                "line": 10,
                "offset": 12,
                "code_len": 40,
                "semantic_word": 4,
                "word_span": [12, 24],
                "exc_type": "KeyError",
            }
        ]
        cpython = {"returncode": 0, "result": "ok", "monitoring_events": copy.deepcopy(base_events)}
        modes = _all_modes(cpython)
        # Mutate ONLY TRACE=always within the exact DIV-MON-001 word span.
        modes["TRACE=always"]["monitoring_events"][0]["offset"] = 18

        verdict = classify_diff(
            modes, cpython, self.manifest, telemetry=self.telemetry
        )
        self.assertFalse(verdict.ok)
        self.assertEqual(verdict.status, "FAIL")
        self.assertEqual(verdict.layer, "internal")
        self.assertEqual(verdict.reason, "internal_pyjit_mismatch")
        self.assertEqual(verdict.fired_ids, ())
        self.assertEqual(self.telemetry.internal_failures, 1)
        self.assertEqual(self.telemetry.normalizer_fires, {})

    def test_div_mon_001_valid_word_offset_passes_with_exact_telemetry(self):
        cpython = {
            "returncode": 0,
            "result": "handled",
            "monitoring_events": [
                {"event": "LINE", "code": "f", "line": 9, "offset": 8, "code_len": 48},
                {
                    "event": "RAISE",
                    "code": "f",
                    "line": 10,
                    "offset": 20,
                    "code_len": 48,
                    "semantic_word": 5,
                    "word_span": [14, 24],
                    "exc_type": "ZeroDivisionError",
                },
                {
                    "event": "PY_UNWIND",
                    "code": "f",
                    "line": 10,
                    "offset": 22,
                    "code_len": 48,
                    "semantic_word": 5,
                    "word_span": [14, 24],
                    "exc_type": "ZeroDivisionError",
                },
            ],
        }
        pyjit = copy.deepcopy(cpython)
        pyjit["monitoring_events"][1]["offset"] = 14
        pyjit["monitoring_events"][2]["offset"] = 14

        verdict = classify_diff(
            _all_modes(pyjit), cpython, self.manifest, telemetry=self.telemetry
        )
        self.assertTrue(verdict.ok, verdict)
        self.assertEqual(verdict.status, "EXPECTED_DIVERGENCE")
        self.assertEqual(verdict.matched_id, "DIV-MON-001")
        self.assertEqual(verdict.fired_ids, ("DIV-MON-001",))
        self.assertEqual(verdict.normalizer_hits, {"DIV-MON-001": 2})
        self.assertEqual(self.telemetry.normalizer_fires, {"DIV-MON-001": 2})

    def test_div_mon_001_mutations_fail_strictly(self):
        base = {
            "returncode": 0,
            "result": "ok",
            "monitoring_events": [
                {"event": "LINE", "code": "f", "line": 9, "offset": 8, "code_len": 48},
                {
                    "event": "BRANCH_LEFT",
                    "code": "f",
                    "line": 10,
                    "offset": 12,
                    "dest_offset": 20,
                    "code_len": 48,
                },
                {
                    "event": "RAISE",
                    "code": "f",
                    "line": 11,
                    "offset": 24,
                    "code_len": 48,
                    "semantic_word": 6,
                    "word_span": [22, 30],
                    "exc_type": "ValueError",
                },
            ],
        }

        # Mutation 1: shifted BRANCH_LEFT offset (Tier-A coverage.py contract) MUST FAIL.
        mut_branch = copy.deepcopy(base)
        mut_branch["monitoring_events"][1]["offset"] = 14
        self.assertFalse(classify_diff(_all_modes(mut_branch), base, self.manifest).ok)

        # Mutation 2: dropped LINE event MUST FAIL.
        mut_drop = copy.deepcopy(base)
        mut_drop["monitoring_events"].pop(0)
        self.assertFalse(classify_diff(_all_modes(mut_drop), base, self.manifest).ok)

        # Mutation 3: RAISE offset outside semantic word_span MUST FAIL.
        mut_span = copy.deepcopy(base)
        mut_span["monitoring_events"][2]["offset"] = 36
        self.assertFalse(classify_diff(_all_modes(mut_span), base, self.manifest).ok)

        # Mutation 4: odd (invalid) bytecode offset MUST FAIL.
        mut_odd = copy.deepcopy(base)
        mut_odd["monitoring_events"][2]["offset"] = 23
        self.assertFalse(classify_diff(_all_modes(mut_odd), base, self.manifest).ok)

        # Mutation 5: mismatched line number MUST FAIL.
        mut_line = copy.deepcopy(base)
        mut_line["monitoring_events"][2]["offset"] = 22
        mut_line["monitoring_events"][2]["line"] = 12
        self.assertFalse(classify_diff(_all_modes(mut_line), base, self.manifest).ok)

    def test_div_jump_001_valid_refusal_passes_and_mutations_fail(self):
        cpython = {
            "returncode": 0,
            "result": [1, 2, 3, 5, -2],
            "exception": None,
            "jump_outcome": {
                "kind": "sibling_with_body",
                "accepted": True,
                "error_type": None,
                "error_message": None,
            },
        }
        pyjit = {
            "returncode": 0,
            "result": [1, 2, 3, -2, 4, 5, -4],
            "exception": None,
            "jump_outcome": {
                "kind": "sibling_with_body",
                "accepted": False,
                "error_type": "ValueError",
                "error_message": "PyJIT DIV-JUMP-001: sibling with-body jump refused",
                "state_before": {"lineno": 3, "exc": None, "cms": ["cm2"]},
                "state_after": {"lineno": 3, "exc": None, "cms": ["cm2"]},
                "control_result": [1, 2, 3, -2, 4, 5, -4],
            },
        }

        verdict = classify_diff(
            _all_modes(pyjit), cpython, self.manifest, telemetry=self.telemetry
        )
        self.assertTrue(verdict.ok, verdict)
        self.assertEqual(verdict.status, "EXPECTED_DIVERGENCE")
        self.assertEqual(verdict.matched_id, "DIV-JUMP-001")
        self.assertEqual(verdict.normalizer_hits, {"DIV-JUMP-001": 1})
        self.assertEqual(self.telemetry.normalizer_fires, {"DIV-JUMP-001": 1})

        # Mutation 1: missing PyJIT DIV-JUMP-001: prefix MUST FAIL.
        bad_prefix = copy.deepcopy(pyjit)
        bad_prefix["jump_outcome"]["error_message"] = "cannot jump into with block"
        self.assertFalse(classify_diff(_all_modes(bad_prefix), cpython, self.manifest).ok)

        # Mutation 2: non-atomic state corruption MUST FAIL.
        bad_atomic = copy.deepcopy(pyjit)
        bad_atomic["jump_outcome"]["state_after"]["cms"] = []
        self.assertFalse(classify_diff(_all_modes(bad_atomic), cpython, self.manifest).ok)

        # Mutation 3: Tier-A jump safety ceiling — PyJIT accepts what CPython rejects MUST FAIL.
        cp_reject = copy.deepcopy(cpython)
        cp_reject["jump_outcome"]["accepted"] = False
        py_accept = copy.deepcopy(cpython)
        py_accept["jump_outcome"]["accepted"] = True
        self.assertFalse(classify_diff(_all_modes(py_accept), cp_reject, self.manifest).ok)

        # Mutation 4: ordinary pdb jump kind cannot be waived by DIV-JUMP-001.
        bad_kind_cp = copy.deepcopy(cpython)
        bad_kind_py = copy.deepcopy(pyjit)
        bad_kind_cp["jump_outcome"]["kind"] = "ordinary_same_block"
        bad_kind_py["jump_outcome"]["kind"] = "ordinary_same_block"
        self.assertFalse(
            classify_diff(_all_modes(bad_kind_py), bad_kind_cp, self.manifest).ok
        )

        # Mutation 5: control_result mismatch after refusal MUST FAIL.
        bad_ctrl = copy.deepcopy(pyjit)
        bad_ctrl["result"] = [1, 2, 3, -2]
        self.assertFalse(classify_diff(_all_modes(bad_ctrl), cpython, self.manifest).ok)

    def test_div_val_001_valid_and_nan_mutation(self):
        cpython = {
            "returncode": 0,
            "result": True,
            "value_introspection": {
                "kind": "float",
                "op": "is",
                "value_equal": True,
                "type_equal": True,
                "hash_equal": True,
                "distinct_nans_preserved": True,
                "observed": False,
            },
        }
        pyjit = copy.deepcopy(cpython)
        pyjit["value_introspection"]["observed"] = True

        verdict = classify_diff(
            _all_modes(pyjit), cpython, self.manifest, telemetry=self.telemetry
        )
        self.assertTrue(verdict.ok, verdict)
        self.assertEqual(verdict.matched_id, "DIV-VAL-001")
        self.assertEqual(verdict.normalizer_hits, {"DIV-VAL-001": 1})

        # Mutation: collapsing distinct computed NaNs MUST FAIL.
        bad_nan = copy.deepcopy(pyjit)
        bad_nan["value_introspection"]["distinct_nans_preserved"] = False
        cpython_nan = copy.deepcopy(cpython)
        cpython_nan["value_introspection"]["distinct_nans_preserved"] = False
        self.assertFalse(
            classify_diff(_all_modes(bad_nan), cpython_nan, self.manifest).ok
        )

    def test_div_gc_001_valid_and_noncyclic_mutation(self):
        cpython = {
            "returncode": 0,
            "result": "done",
            "gc_events": {
                "kind": "frame_exit_local_teardown",
                "finalized_order": ["a", "b", "c"],
                "synchronous_noncyclic_intact": True,
                "reachable_collected": False,
                "duplicate_finalizers": False,
            },
        }
        pyjit = copy.deepcopy(cpython)
        pyjit["gc_events"]["finalized_order"] = ["c", "a", "b"]

        verdict = classify_diff(
            _all_modes(pyjit), cpython, self.manifest, telemetry=self.telemetry
        )
        self.assertTrue(verdict.ok, verdict)
        self.assertEqual(verdict.matched_id, "DIV-GC-001")

        # Mutation: broken synchronous non-cyclic refcount destruction MUST FAIL.
        bad_sync = copy.deepcopy(pyjit)
        bad_sync["gc_events"]["synchronous_noncyclic_intact"] = False
        self.assertFalse(classify_diff(_all_modes(bad_sync), cpython, self.manifest).ok)

        # Mutation: missing finalizer on frame exit MUST FAIL.
        bad_drop = copy.deepcopy(pyjit)
        bad_drop["gc_events"]["finalized_order"] = ["c", "a"]
        self.assertFalse(classify_diff(_all_modes(bad_drop), cpython, self.manifest).ok)

    def test_div_limit_001_valid_and_below_limit_mutation(self):
        cpython = {"returncode": 0, "result": 0, "exception": None}
        msg = "too many local variables and temporaries in function (needs 4100 slots, limit 4095)"
        pyjit = {
            "returncode": 0,
            "result": None,
            "exception": {"type": "RuntimeError", "message": msg},
            "ir_limit": {
                "nslots": 4100,
                "limit": 4095,
                "error_type": "RuntimeError",
                "error_message": msg,
            },
        }
        verdict = classify_diff(
            _all_modes(pyjit), cpython, self.manifest, telemetry=self.telemetry
        )
        self.assertTrue(verdict.ok, verdict)
        self.assertEqual(verdict.matched_id, "DIV-LIMIT-001")

        # Mutation: failing below IR_MAX_SLOTS (<= 4095) MUST FAIL.
        bad_low = copy.deepcopy(pyjit)
        bad_low["ir_limit"]["nslots"] = 500
        self.assertFalse(classify_diff(_all_modes(bad_low), cpython, self.manifest).ok)


if __name__ == "__main__":
    unittest.main()
