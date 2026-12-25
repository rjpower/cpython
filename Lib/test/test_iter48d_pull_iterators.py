"""Tests for Iter 48D Method-JIT inline pull iterators (cfg_iter.h),
canonical pea.c / licm.c / dom_opt.c / sink_copies.c / late_cleanup.c
migrations, and pass_template.c.txt.
"""

import os
import pathlib
import re
import shutil
import subprocess
import sys
import sysconfig
import tempfile
import unittest


def _find_repo_root():
    here = pathlib.Path(__file__).resolve()
    for parent in here.parents:
        if (parent / "Python" / "jit" / "method" / "cfg_iter.h").is_file():
            return parent
    return None


REPO_ROOT = _find_repo_root()


def _run_py(code, jit_mode, trace_mode="off", timeout=30):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit_mode
    env["PYTHON_TRACE"] = trace_mode
    env.pop("PYTHON_METHOD_DUMP", None)
    cmd = [sys.executable, "-S", "-c", code]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


_C_HARNESS_SRC = r"""
#define Py_BUILD_CORE 1
#include "Python.h"
#include "pycore_jit_memory.h"

#ifdef _PY_JIT_SUPPORTED
#define PYJIT_ALLOW_CFG_IMPL 1
#include "cfg_impl.h"
#include "cfg_iter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provide _PyMethodTermSpec[] and CFG pull-iterator constructors locally so
 * the standalone harness links cleanly without libpython. */
#define MJ_TEST_TERM_ROW(kind, tname, skind, smin, smax, eff, ew, lowered) \
    [(unsigned)(kind)] = {                                                 \
        .name = (tname),                                                   \
        .succ_kind = (uint8_t)(skind),                                     \
        .nsucc_min = (uint8_t)(smin),                                      \
        .nsucc_max = (uint8_t)(smax),                                      \
        .effects = (uint16_t)(eff),                                        \
        .edge_write = (uint8_t)(ew),                                       \
        .lowered_before_emit = (uint8_t)(lowered),                         \
    },

const MJTermSpec _PyMethodTermSpec[MJ_TERM_COUNT] = {
    MJ_TERM_LIST(MJ_TEST_TERM_ROW)
};
#undef MJ_TEST_TERM_ROW

static int
test_block_nsucc(const MJBlock *b)
{
    int n = (int)_PyMethodTermSpec[b->term].nsucc_max;
    if (b->term == MJ_TERM_CASES) {
        n = (int)b->u.cases.ncases;
    }
    if (n > MJ_MAX_CASES) {
        n = MJ_MAX_CASES;
    }
    return n;
}

uint32_t
_PyMethodCfg_Epoch(const MJMethod *m)
{
    return (m != NULL && m->cfg != NULL) ? m->cfg->cfg_epoch : 0u;
}

uint32_t
_PyMethodCfg_NumBlocks(const MJMethod *m)
{
    return (m != NULL && m->cfg != NULL) ? m->cfg->nblocks : 0u;
}

MJSuccIter
_PyMethodCfg_SuccIter(const MJMethod *m, JitBlockId bid)
{
    MJSuccIter it;
    it.pos = 0;
    it.idx = -1;
    if (m == NULL || m->cfg == NULL || bid.v < 0 ||
        (uint32_t)bid.v >= m->cfg->nblocks)
    {
        it.nsucc = 0;
        return it;
    }
    const MJBlock *b = &m->cfg->blocks[bid.v];
    int n = test_block_nsucc(b);
    it.nsucc = n;
    for (int i = 0; i < n; i++) {
        it.succ[i] = b->succ[i];
    }
    return it;
}

MJEdgeIter
_PyMethodCfg_EdgeIter(const MJMethod *m, JitBlockId bid, uint8_t kinds)
{
    MJEdgeIter it;
    it.guard_targets = NULL;
    it.pos = 0u;
    it.kinds = kinds;
    it.kind = 0u;
    it.idx = 0u;
    if (m == NULL || m->cfg == NULL || bid.v < 0 ||
        (uint32_t)bid.v >= m->cfg->nblocks || kinds == 0u)
    {
        it.nsucc = 0u;
        it.nguards = 0u;
        it.phase = 3u;
        return it;
    }
    const MJBlock *b = &m->cfg->blocks[bid.v];
    it.nsucc = (kinds & MJ_EDGE_SUCC) ? (uint16_t)test_block_nsucc(b) : 0u;
    for (uint16_t i = 0; i < it.nsucc; i++) {
        it.succ[i] = b->succ[i];
    }
    it.guard_targets = b->guard_targets;
    it.nguards = ((kinds & MJ_EDGE_GUARD) && b->guard_targets != NULL)
        ? b->nguards : 0u;
    if (kinds & MJ_EDGE_AUX) {
#define MJ_TEST_COLLECT_AUX(id, field, cond)                               \
        do {                                                               \
            it.aux[(id)] = (cond) ? (field) : -1;                          \
        } while (0);
        MJ_BLOCK_AUX_EDGES(b, MJ_TEST_COLLECT_AUX)
#undef MJ_TEST_COLLECT_AUX
    }
    if (it.nsucc > 0u) {
        it.phase = 0u;
    }
    else if (it.nguards > 0u) {
        it.phase = 1u;
    }
    else if (kinds & MJ_EDGE_AUX) {
        it.phase = 2u;
    }
    else {
        it.phase = 3u;
    }
    return it;
}

static int failures = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, (msg));        \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static MJCfgStore test_cfg_store;

static void
init_block(MJMethod *m, MJBlock *b, MJTermKind term)
{
    memset(m, 0, sizeof(*m));
    memset(b, 0, sizeof(*b));
    memset(&test_cfg_store, 0, sizeof(test_cfg_store));
    test_cfg_store.blocks = b;
    test_cfg_store.nblocks = 1u;
    m->cfg = &test_cfg_store;
    b->term = term;
    b->fast_t2_bid = -1;
    b->viter_divert_bid = -1;
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        b->succ[i] = -1;
    }
}

static void
test_succ_iter(void)
{
    /* NULL method / invalid block id */
    MJSuccIter it = mj_succ_iter_init(NULL, JIT_BLOCK_NONE);
    int32_t dst = -1;
    CHECK(!mj_succ_next(&it, &dst), "NULL method must yield 0 succs");

    /* Exit terminator ignores stale succ[] entries */
    MJMethod m;
    MJBlock b;
    JitBlockId bid = jit_block_id(0);
    init_block(&m, &b, MJ_TERM_EXIT_INTERPRET);
    b.succ[0] = 10;
    b.succ[1] = 20;
    b.succ[2] = 30;
    it = mj_succ_iter_init(&m, bid);
    CHECK(!mj_succ_next(&it, &dst), "EXIT_INTERPRET must yield 0 succs");

    /* JUMP yields only succ[0] */
    init_block(&m, &b, MJ_TERM_JUMP);
    b.succ[0] = 7;
    b.succ[1] = 88;
    b.succ[2] = 99;
    it = mj_succ_iter_init(&m, bid);
    int count = 0;
    while (mj_succ_next(&it, &dst)) {
        CHECK(count == 0 && dst == 7 && it.idx == 0, "JUMP single succ");
        count++;
    }
    CHECK(count == 1, "JUMP count == 1");

    /* BRANCH yields succ[0], succ[1], skips -1 and preserves idx */
    init_block(&m, &b, MJ_TERM_BRANCH);
    b.succ[0] = -1;
    b.succ[1] = 42;
    b.succ[2] = 99;
    it = mj_succ_iter_init(&m, bid);
    count = 0;
    while (mj_succ_next(&it, &dst)) {
        CHECK(count == 0 && dst == 42 && it.idx == 1, "BRANCH skipped -1 preserves idx=1");
        count++;
    }
    CHECK(count == 1, "BRANCH count with one -1 == 1");

    /* CASES with ncases=1, 2, 3 and over-max clamping */
    for (uint8_t nc = 1; nc <= 3; nc++) {
        init_block(&m, &b, MJ_TERM_CASES);
        b.u.cases.ncases = nc;
        b.succ[0] = 100;
        b.succ[1] = 200;
        b.succ[2] = 300;
        it = mj_succ_iter_init(&m, bid);
        int32_t got[4] = {-1, -1, -1, -1};
        int n = 0;
        while (mj_succ_next(&it, &dst)) {
            CHECK(it.idx == n, "CASES idx matches order");
            got[n++] = dst;
        }
        CHECK(n == (int)nc, "CASES count matches ncases");
        for (int i = 0; i < (int)nc; i++) {
            CHECK(got[i] == (i + 1) * 100, "CASES target value");
        }
    }

    /* Over-max ncases safely clamped to MJ_MAX_CASES */
    init_block(&m, &b, MJ_TERM_CASES);
    b.u.cases.ncases = 9;
    b.succ[0] = 1;
    b.succ[1] = 2;
    b.succ[2] = 3;
    it = mj_succ_iter_init(&m, bid);
    count = 0;
    while (mj_succ_next(&it, &dst)) {
        count++;
    }
    CHECK(count == MJ_MAX_CASES, "CASES clamps ncases > MJ_MAX_CASES");

    /* Snapshot safety: mutating b.succ during iteration does not corrupt walk */
    init_block(&m, &b, MJ_TERM_BRANCH);
    b.succ[0] = 11;
    b.succ[1] = 22;
    it = mj_succ_iter_init(&m, bid);
    int32_t seen[2] = {-1, -1};
    count = 0;
    while (mj_succ_next(&it, &dst)) {
        seen[count++] = dst;
        b.succ[0] = 999;
        b.succ[1] = 888;
    }
    CHECK(count == 2 && seen[0] == 11 && seen[1] == 22, "snapshot safety");

    /* Native break works cleanly inside while loop */
    init_block(&m, &b, MJ_TERM_CASES);
    b.u.cases.ncases = 3;
    b.succ[0] = 5;
    b.succ[1] = 6;
    b.succ[2] = 7;
    it = mj_succ_iter_init(&m, bid);
    int32_t stopped = -1;
    while (mj_succ_next(&it, &dst)) {
        if (dst == 6) {
            stopped = dst;
            break;
        }
    }
    CHECK(stopped == 6, "break exits MJSuccIter cleanly");
}

static void
test_edge_iter(void)
{
    /* Multi-case MJ_TERM_CASES + guard_targets + aux edges with ir == NULL
     * (proves target-only traversal never touches b->ir). */
    MJMethod m;
    MJBlock b;
    JitBlockId bid = jit_block_id(0);
    init_block(&m, &b, MJ_TERM_CASES);
    b.ir = NULL;
    b.u.cases.ncases = 3;
    b.succ[0] = 10;
    b.succ[1] = 11;
    b.succ[2] = 12;

    int32_t guards[4] = {20, -1, 20, 21};
    b.guard_targets = guards;
    b.nguards = 4;

    b.fast_t2_bid = 30;
    b.has_body_gate = 1;
    b.has_viter_divert = 1;
    b.viter_divert_bid = 31;

    MJEdgeIter eit = mj_edge_iter_init(&m, bid);
    int32_t got_dst[16];
    int got_guard[16];
    uint8_t got_kind[16];
    uint16_t got_idx[16];
    int n = 0;
    int32_t dst;
    int is_guard;
    while (mj_edge_next(&eit, &dst, &is_guard)) {
        got_dst[n] = dst;
        got_guard[n] = is_guard;
        got_kind[n] = eit.kind;
        got_idx[n] = eit.idx;
        n++;
    }
    CHECK(n == 8, "3 succ + 3 non-neg guards + 2 active aux == 8 edges");
    CHECK(got_dst[0] == 10 && got_guard[0] == 0 && got_kind[0] == MJ_EDGE_SUCC && got_idx[0] == 0, "edge 0");
    CHECK(got_dst[1] == 11 && got_guard[1] == 0 && got_kind[1] == MJ_EDGE_SUCC && got_idx[1] == 1, "edge 1");
    CHECK(got_dst[2] == 12 && got_guard[2] == 0 && got_kind[2] == MJ_EDGE_SUCC && got_idx[2] == 2, "edge 2");
    CHECK(got_dst[3] == 20 && got_guard[3] == 1 && got_kind[3] == MJ_EDGE_GUARD && got_idx[3] == 0, "edge 3");
    CHECK(got_dst[4] == 20 && got_guard[4] == 1 && got_kind[4] == MJ_EDGE_GUARD && got_idx[4] == 2, "edge 4 (dup guard kept)");
    CHECK(got_dst[5] == 21 && got_guard[5] == 1 && got_kind[5] == MJ_EDGE_GUARD && got_idx[5] == 3, "edge 5");
    CHECK(got_dst[6] == 30 && got_guard[6] == 0 && got_kind[6] == MJ_EDGE_AUX && got_idx[6] == MJ_AUX_FAST_T2, "edge 6");
    CHECK(got_dst[7] == 31 && got_guard[7] == 0 && got_kind[7] == MJ_EDGE_AUX && got_idx[7] == MJ_AUX_DIVERT, "edge 7");

    /* EXIT_DISPATCH aux edge gating: fast_call vs leaf_call */
    init_block(&m, &b, MJ_TERM_EXIT_DISPATCH);
    b.u.dispatch.fast_call = 1;
    b.u.dispatch.ret1_bid = 50;
    b.u.dispatch.ret2_bid = 51;
    b.u.dispatch.tail_t2_bid = 52;
    b.u.dispatch.leaf_fb_bid = 99; /* inactive because leaf_call == 0 */
    eit = mj_edge_iter_init(&m, bid);
    n = 0;
    while (mj_edge_next(&eit, &dst, NULL)) {
        got_dst[n++] = dst;
    }
    CHECK(n == 3 && got_dst[0] == 50 && got_dst[1] == 51 && got_dst[2] == 52,
          "EXIT_DISPATCH fast_call aux edges exclude inactive leaf_fb_bid");

    /* mj_block_targets with kinds filtering */
    CHECK(mj_block_targets(&m, bid, 51, MJ_EDGE_ALL) == 1, "targets aux under ALL");
    CHECK(mj_block_targets(&m, bid, 51, MJ_EDGE_SUCC | MJ_EDGE_GUARD) == 0, "targets aux false without AUX");
    CHECK(mj_block_targets(&m, bid, 99, MJ_EDGE_ALL) == 0, "inactive aux not targeted");
    CHECK(mj_block_targets(&m, bid, -1, MJ_EDGE_ALL) == 0, "negative target always 0");

    /* Guard-only iteration and NULL method */
    init_block(&m, &b, MJ_TERM_JUMP);
    b.succ[0] = 1;
    b.guard_targets = guards;
    b.nguards = 4;
    eit = mj_edge_iter_init_kinds(&m, bid, MJ_EDGE_GUARD);
    n = 0;
    while (mj_edge_next(&eit, &dst, &is_guard)) {
        CHECK(is_guard == 1 && eit.kind == MJ_EDGE_GUARD, "guard-only mask");
        n++;
    }
    CHECK(n == 3, "guard-only yields 3 non-neg guards");

    eit = mj_edge_iter_init(NULL, JIT_BLOCK_NONE);
    CHECK(!mj_edge_next(&eit, &dst, NULL), "NULL method edge iter");
}

static void
test_rpo_iter(void)
{
    uint32_t bid = 999u;

    /* NULL / empty / root-only */
    MJRpoIter rit = mj_rpo_iter_init(NULL);
    CHECK(!mj_rpo_next(&rit, &bid), "NULL dt yields 0");

    MJDomTree dt;
    memset(&dt, 0, sizeof(dt));
    rit = mj_rpo_iter_init(&dt);
    CHECK(!mj_rpo_next(&rit, &bid), "empty dt yields 0");

    uint32_t order_root_only[1] = {777u};
    dt.rpo_order = order_root_only;
    dt.nrpo = 1u;
    rit = mj_rpo_iter_init(&dt);
    CHECK(!mj_rpo_next(&rit, &bid), "nrpo==1 (synthetic root only) yields 0");

    /* Standard 1-based rpo_order skips slot 0 synthetic root */
    uint32_t order[5] = {999u, 4u, 2u, 7u, 1u};
    dt.rpo_order = order;
    dt.nrpo = 5u;
    rit = mj_rpo_iter_init(&dt);
    uint32_t expected[4] = {4u, 2u, 7u, 1u};
    int n = 0;
    while (mj_rpo_next(&rit, &bid)) {
        CHECK(bid != 999u, "synthetic root at slot 0 must never be yielded");
        CHECK(n < 4 && bid == expected[n], "RPO order matches");
        n++;
    }
    CHECK(n == 4, "RPO yielded exactly nrpo - 1 blocks");

    /* Early break works cleanly */
    rit = mj_rpo_iter_init(&dt);
    n = 0;
    while (mj_rpo_next(&rit, &bid)) {
        n++;
        if (bid == 2u) {
            break;
        }
    }
    CHECK(n == 2 && bid == 2u, "RPO break stops cleanly");
}

int
main(void)
{
    test_succ_iter();
    test_edge_iter();
    test_rpo_iter();
    if (failures != 0) {
        fprintf(stderr, "TOTAL FAILURES: %d\n", failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
#else
#include <stdio.h>
int main(void) { printf("UNSUPPORTED\n"); return 0; }
#endif
"""


class PullIteratorCUnitTests(unittest.TestCase):
    """Compile and execute direct C-level unit tests against cfg_iter.h."""

    def test_c_pull_iterators_unit(self):
        if REPO_ROOT is None:
            self.skipTest("source tree not available")
        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if cc is None:
            self.skipTest("no C compiler available")
        build_inc = sysconfig.get_config_var("CONFINCLUDEPY")
        builddir = pathlib.Path(sys.executable).resolve().parent
        pyconfig_dir = builddir if (builddir / "pyconfig.h").is_file() else (
            pathlib.Path(build_inc) if build_inc else None
        )
        if pyconfig_dir is None or not (pyconfig_dir / "pyconfig.h").is_file():
            self.skipTest("pyconfig.h not found")

        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / "test_cfg_iter.c"
            exe = pathlib.Path(tmp) / "test_cfg_iter"
            src.write_text(_C_HARNESS_SRC, encoding="utf-8")
            inc_dirs = [
                str(pyconfig_dir),
                str(REPO_ROOT / "Include"),
                str(REPO_ROOT / "Include" / "internal"),
                str(REPO_ROOT / "Python" / "jit" / "core" / "api"),
                str(REPO_ROOT / "Python" / "jit" / "ir" / "api"),
                str(REPO_ROOT / "Python" / "jit" / "generated"),
                str(REPO_ROOT / "Python" / "jit" / "target" / "api"),
                str(REPO_ROOT / "Python" / "jit" / "method" / "api"),
                str(REPO_ROOT / "Python" / "jit" / "method"),
            ]
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra",
                "-Wno-unused-parameter", "-Wno-missing-field-initializers",
                "-Werror",
            ]
            for d in inc_dirs:
                cmd.append(f"-I{d}")
            cmd.extend([str(src), "-o", str(exe)])
            comp = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
            self.assertEqual(
                comp.returncode, 0,
                f"C harness compile failed:\n{comp.stderr}",
            )
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            self.assertEqual(
                run.returncode, 0,
                f"C harness failed:\nstdout={run.stdout}\nstderr={run.stderr}",
            )
            self.assertIn(run.stdout.strip(), ("OK", "UNSUPPORTED"))


class PullIteratorStaticContractTests(unittest.TestCase):
    """Verify structural invariants of cfg_iter.h, migrated passes, and template."""

    def setUp(self):
        if REPO_ROOT is None:
            self.skipTest("source tree not available")

    def test_cfg_iter_header_surface(self):
        text = (REPO_ROOT / "Python/jit/method/cfg_iter.h").read_text(encoding="utf-8")
        self.assertIn("#ifndef Py_JIT_METHOD_CFG_ITER_H", text)
        self.assertIn("#endif /* !Py_JIT_METHOD_CFG_ITER_H */", text)
        for sym in (
            "MJSuccIter",
            "mj_succ_iter_init",
            "mj_succ_next",
            "MJEdgeIter",
            "mj_edge_iter_init",
            "mj_edge_iter_init_kinds",
            "mj_edge_next",
            "mj_block_targets",
            "MJRpoIter",
            "mj_rpo_iter_init",
            "mj_rpo_next",
        ):
            self.assertIn(sym, text)
        # Never use nested for-loop macros or include sealed cfg_impl.h.
        self.assertIsNone(re.search(r"#\s*define\s+\w+\([^)]*\)\s+for\s*\(", text))
        self.assertNotIn("cfg_impl.h", text)

    def test_no_hardcoded_max_cases_in_pea(self):
        pea = (REPO_ROOT / "Python/jit/method/passes/pea.c").read_text(encoding="utf-8")
        self.assertNotIn("MJ_MAX_CASES", pea)
        self.assertNotIn("_PyMethodOpt_BlockForEachEdge", pea)

    def test_no_raw_rpo_or_callback_edges_in_migrated_passes(self):
        rpo_re = re.compile(r"for\s*\([^;]*ri\s*=\s*1\b")
        for rel in (
            "Python/jit/method/passes/dom_opt.c",
            "Python/jit/method/passes/licm.c",
        ):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertIsNone(rpo_re.search(text), f"raw RPO loop left in {rel}")
        for rel in (
            "Python/jit/method/passes/licm.c",
            "Python/jit/method/passes/sink_copies.c",
            "Python/jit/method/passes/late_cleanup.c",
        ):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertNotIn("_PyMethodOpt_BlockForEachEdge", text, rel)

    def test_method_pass_template_present_and_complete(self):
        tpl = (
            REPO_ROOT / "Python/jit/method/passes/pass_template.c.txt"
        ).read_text(encoding="utf-8")
        for token in (
            "pycore_jit_memory.h",
            "#ifdef _PY_JIT_SUPPORTED",
            '#include "opt.h"',
            '#include "cfg_iter.h"',
            "mj_term_effects",
            "MJSuccIter",
            "MJEdgeIter",
            "MJRpoIter",
            "mj_work",
            "_PyMethodCfg_SealPending",
        ):
            self.assertIn(token, tpl)


_PARITY_WORKLOAD = r"""
class Pt:
    __slots__ = ("x", "y")
    def __init__(self, x, y):
        self.x = x
        self.y = y

def pea_and_switch_workload(items, mode):
    acc = 0
    for i, v in enumerate(items):
        # Multi-way dispatch + non-escaping tuple/list/instance PEA + cold exits
        pair = (v, i + 1)
        box = [pair[0] + 1, pair[1] * 2]
        p = Pt(box[0], box[1])
        tag = (v + mode) & 7
        if tag == 0:
            acc += p.x + p.y
        elif tag == 1:
            acc += p.x - p.y
        elif tag == 2:
            acc += (p.x ^ p.y)
        elif tag == 3:
            acc += (p.x * 3) + p.y
        elif tag == 4:
            acc += p.x + (p.y * 5)
        elif tag == 5:
            # Cold escape / materialization path on rare element
            if v == 777:
                acc += len((pair, box, p))
            else:
                acc += p.x + 11
        elif tag == 6:
            acc += p.y + 13
        else:
            acc += (p.x + p.y) * 2
    return acc

def licm_and_dom_workload(arr, n):
    mv = memoryview(arr)
    total = 0
    for r in range(n):
        s = 0
        for c in range(len(mv)):
            s += mv[c] + (r if (c & 1) == 0 else -r)
        total += s
    return total

def sink_and_branch_workload(seq):
    a = 0.0
    b = 0
    for x in seq:
        if isinstance(x, float):
            a += x * 1.5
        elif isinstance(x, int):
            b += x + 1
        else:
            b -= 1
    return (round(a, 6), b)

out = []
data = [i for i in range(40)] + [777, -5, 13, 29]
for m in range(12):
    out.append(pea_and_switch_workload(data, m))

buf = bytearray(range(1, 33))
for n in (1, 5, 12, 20):
    out.append(licm_and_dom_workload(buf, n))

mixed = [1, 2.5, 3, 4.25, "z", 5, 6.5] * 8
for _ in range(15):
    out.append(sink_and_branch_workload(mixed))

print(repr(out))
"""


class PullIteratorMethodJitParityTests(unittest.TestCase):
    """End-to-end parity across JIT=off, JIT=on+TRACE=on, and JIT=always."""

    def test_workload_parity_across_modes(self):
        p_off = _run_py(_PARITY_WORKLOAD, "off", "off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)

        for jit_mode, trace_mode in (("on", "on"), ("always", "off")):
            with self.subTest(jit=jit_mode, trace=trace_mode):
                p = _run_py(_PARITY_WORKLOAD, jit_mode, trace_mode)
                self.assertEqual(p.returncode, 0, f"stderr:\n{p.stderr}")
                self.assertEqual(p.stdout, p_off.stdout)


if __name__ == "__main__":
    unittest.main()
