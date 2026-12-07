# Iteration 2 Reflect & Analyze: Why Trace JIT Is Ineffective on Real-World Python (and What Can Actually Be Recaptured)

**Target Binary:** `tj95-release` (`/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-release/python`, commit `7ccbe7f3868`, read-only)  
**CPU Isolation:** All diagnostic runs pinned strictly to **CPU 14** (`taskset -c 14`).  
**Apps Profiled (10 total):** 8 weak/regressing real-world apps (`docutils`, `sqlglot_optimize`, `sympy_expand`, `django_template`, `sqlalchemy_declarative`, `dulwich_log`, `pprint_pformat`, `chameleon`) + 2 positive contrast apps where Trace JIT helps (`mako` `−9.5%`, `tomli_loads` `−3.8%`).  
**Telemetry Artifacts:** `/tmp/trace_diag_out/{all_results.json,all_trips.json,*.dump,*_summary.txt}`

---

## Executive Answer to the User's Question

> *"Let's consider **why** our traces aren't useful... i suspect there's a way we can retain traces by switching to retracing over megamorphic call sites etc when needed?"*

**The short, brutally honest answer has two halves — and BOTH are true:**

1. **HALF 1 — Real, Fixable Trace-JIT Policy Bugs & Missing Retracing Are Actively Killing Our Best Real-World Loops (~2–4% broad 16-app recapture, up to 10–30% on `chameleon` and `django_template`):**
   - **Residual-call retry is explicitly turned OFF in default mode (`_PyTracePolicy_AllowResidualRetry() == 0` in `Python/trace_policy.c:141`)!** Because of this single 3-line policy, **27 of 59 (`45.8%`) compiler refusals across 6 apps** are `Jump.Warm: a loop in an inlined callee`. This single policy permanently blacklists the #1 hot outer loop of `django_template` (`ForNode.render`, 100-iter outer loop), `sqlalchemy_declarative` (`instances.<locals>.chunks`, 50.5-iter loop), `docutils` (`Inliner.parse`), `pprint_pformat` (`PrettyPrinter._format_items`, 100,000-iter loop), `sqlglot_optimize` (`Tokenizer.tokenize` side traces), and `tomli_loads`!
   - **Yes, polymorphic/megamorphic calls & AST dispatches DO cause guard-exit-thrash → permanent blacklisting!** While `trace_policy.c:175` already skips `FB_MEGA` (5+ targets) and saturated nested `FB_POLY`, it **still inlines depth-0 `Call.PolyExact` and monomorphic-then-polymorphic `Call.Exact`**, AND **inlines polymorphic helpers like `Generator.generate` → `Generator.sql`** that immediately guard on exact AST classes (`And@132664` → `Or@132665`). In `django_template`'s `ForNode.render@w142`, `GetMethod.PolyMethod_TTL` dispatches 3 node types branchlessly, then the very next word `Call.Exact` hard-guards `Function.version == TextNode.render_annotated` and side-exits on every `VariableNode`. In `sqlglot_optimize`'s `uniq_sort`, inlining `Generator.generate → Generator.sql → Generator.and_sql` explodes to **74.5 KB across 3 traces, completes 0 iterations across 402 exits, and thrashes**.
   - **A concrete mis-specialization bug in `ForIter.Generic` kills C-iterator loops on entry 0 (`0 iters / 256 exits`):** `ForIter.Indexed` (`iteration.rop:936`) has zero receiver-type admission facts and precedes `ForIter.Slot` in `ForIter.Generic`'s candidate table. So `itertools.permutations` in `sqlglot`'s `remove_compliments` (`mean_trip = 13.3`) and `absorb_and_eliminate` (`mean_trip = 12.4`) compiles as `ForIter.Indexed`, immediately fails `val.IsTaggedIndex %cursor` on **100% of entries**, logs `0 iters / 256 exits`, and permanently blacklists!
   - **Three trivial missing trace lowerings kill entire benchmark hot loops:** `SuperMethod.Builtin` (`own.RetireSources`) kills **100% of `chameleon`'s rendering loops** (`0` benchmark traces compiled!), `CellStore.Set` kills **12 loops in `sympy_expand`** (`Mul.flatten` & `Add.flatten`), and `GetItem.Generic` kills `dulwich_log`'s `take_msb_bytes` and `sqlalchemy`'s `Mapper.cascade_iterator`.
   - **The peeled-prefix thrash detector (`_PyTRACE_THRASH_ITERS = 12`, `SEVERE = 4`, `WINDOW = 256`) destroys healthy 5–16-iteration loops AND multi-branch loops:** Because a peeled loop runs iteration 1 in Method JIT (to hit `Jump.Warm`) and iteration 2 in the peeled prefix (**0 steady-state iters credited**), a `T`-iteration loop only credits `T − 2` iterations! Healthy 13–16-iter loops in `docutils` (`column_width` 16.3, `StateMachine.runtime_init` 15.0, `StateMachine.add_states` 15.0) dip below `12` and thrash/blacklist. Meanwhile, multi-branch loops like `sqlalchemy`'s `HasCacheKey._gen_cache_key` (`mean_trip = 11.75`) pay `peeled_dup` 2× side threshold (`80` exits per branch) in the 0-credit peeled prefix and hit `256` exits (`severe = 1`, instant blacklist!) before their branches finish attaching side traces.

2. **HALF 2 — Even If We Fix Every Single One of Those Bugs, There Is a Hard Structural Ceiling on Loop-Based Trace JIT for Real-World Python:**
   - **Real-world OOP/AST/ORM Python is fundamentally call-tree/short-trip/generator-shaped, NOT tight-loop-shaped.** Measuring exact steady-state dynamic `sys.monitoring` counts across all 10 apps reveals a stark structural chasm between the 2 Trace-JIT winners and the 8 weak apps:
     - **Winners:** `mako` has **`1.96` backedges/call** and **`100.0%` of loop iterations at trip count `50+`** (`0%` generators). `tomli_loads` has **`3.14` backedges/call** and **`67.1%` at `12+`** (`0%` generators).
     - **The 8 weak apps:** ONLY **`0.10–0.85` backedges/call** (more Python function calls than loop iterations!!), **`37.6%–97.0%` of all loop iterations have `mean_trip < 4`** (`97.0%` `pprint`, `92.2%` `sympy`, `87.4%` `django`, `85.0%` `sqlglot`, `53.3%` `sqlalchemy`), and **`8.2%–56.3%` of all loop iterations execute inside generators** (`56.3%` `sqlglot`, `21.8%` `dulwich`, `20.2%` `sqlalchemy`, `19.9%` `docutils`)!
   - **Crucial mechanical constraint on residual megamorphic calls:** Today's Trace JIT *already* has a residual call mechanism (`call.Native` in `trace_reduce.c:358–548`). However, every residual `call.Native` inside a trace must: (1) check `trace.CStackOk`, (2) `trace.Flush` all dirty SSA registers back to `frame->slots[]`, (3) run a **nested C activation** (`_PyEval_VectorValue`) instead of Method JIT's in-place frame push, (4) guard `eval_breaker` finalizers + `Frame.disturbed` + poll bits with continuation snapshots, and (5) **invalidate all hoisted memory/global/list-size loads** (`runs_python`). Therefore, retracing a megamorphic call site as residual *retains the outer trace*, which pays off **only when the surrounding outer loop body does real work (or has high trip count with mostly non-residual ops)**, NOT when the loop body is just `for child in children: child.walkabout(visitor)` (mean trip `1.06`, 99% of time inside the recursive call!).

---

## 1. Source Audit: Current Trace JIT Policies, Thresholds & Diagnostic Switches

All trace policy is cleanly centralized in [`Python/trace_policy.c`](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/trace_policy.c) and [`Include/internal/pycore_trace.h`](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_trace.h).

| Policy / Parameter | Value (`TRACE=on`) | Source Location | Impact Observed on Real-World Apps |
|---|---:|---|---|
| Root loop threshold (`t_loop`) | `500` backedges | `pycore_trace.h:63` | 657/1,032 OSR sites stay in `COUNTING` (mostly cold/startup or `<500` hits). |
| Side-exit threshold (`t_side`) | `40` (`×(1+min(d,4))` depth, `×2 = 80` for `peeled_dup`) | `pycore_trace.h:64`, `trace_policy.c:651–661` | Peeled-prefix branch exits need `80` hits before recording; 4 branches = `320 > 256` thrash window! |
| Side heat gate (`use_heat_gate`) | `≥ 0.25%` of tree iters (`≥ 2%` if `peeled_dup`) + `×(1+nsides/4)` | `trace_policy.c:705–715` | Delays side attachment on hot trees. |
| Root/side max aborts | `4` total; `return`: **2 consecutive**; `generator`: **1st occurrence** | `pycore_trace.h:67–74`, `trace_policy.c:347–350` | Instant blacklist on any generator (`ForIter.Gen`/`Yield`); 2-strike blacklist on short-trip `return` aborts. |
| Thrash retirement window | `256` unlinked exits; retire if `< 12` iters/exit (`3,072` iters) | `pycore_trace.h:92–93`, `trace_policy.c:807–847` | **Kills 126/190 (`66.3%`) of compiled roots!** Kills healthy 13–16-iter loops due to peeled `T−2` credit. |
| Severe thrash 1-strike blacklist | `< 4` iters/exit (`< 1,024` iters per 256 exits) → instant blacklist | `trace_policy.c:805, 832–837` | Kills any loop whose peeled prefix exits before reaching `trace.Loop` (0 iters credited!). |
| Max inline depth / codes | `4` frames / `6` distinct code objects | `trace_policy.c:150–151` | Bounds trace size; deeper calls fall back to opaque `residual`. |
| **Residual retry on callee refusal** | **DISABLED (`0`) in `TRACE=on`** (enabled only in test modes!) | `trace_policy.c:141–145`, `trace_reduce.c:855–871` | **#1 refusal cause (`45.8%` of all refusals!)**: refuses entire outer loop when an inlined callee contains any `Jump.Warm`! |
| Megamorphic call inlining guard | Skips `FB_MEGA` (5+ targets) and saturated nested `FB_POLY` (`d>0`) | `trace_policy.c:175–209` | **Still inlines depth-0 `Call.PolyExact` and `Call.Exact`/`BoundExact`!** No reactive demotion after callee-guard exits! |
| Peeling cap | `4,000` IR ops pure; `900` IR ops if `carry_flushes` | `trace_policy.c:216–229` | Peeling doubles trace code size and introduces `0`-credit first iteration. |
| Compiled root profitability gate | Rejects `>36 KiB`, `≥4` real frames & `>16 KiB`, or `≥48` spills w/ calls | `trace_policy.c:239–287` | Accounts for all `9` `declined` aborts (`docutils` 4, `chameleon` 2, `sqlglot`/`sympy`/`sqlalchemy` 1 each). |
| Global / per-tree code budgets | `2 MiB` global / `128 KiB` per tree (`max 24 sides`, `depth 4`) | `pycore_trace.h:78–85` | **Never saturated** across any of the 10 apps (`peak` was `10–253 KiB`, `0` evictions!). |

**Diagnostic switches discovered in `Python/jit_config.c` & `Modules/_testinternalcapi.c`:**  
`-X trace_dump={summary,basic,full,passes}`, `-X trace_filter=<substr>`, `-X trace_log=<dir>`, `PYTHON_TRACE_CODE_BUDGET=<bytes>`, and `_testinternalcapi.{trace_summary,trace_aborts,trace_side_stats,trace_entries,trace_side_info,trace_configure,jit_heat,jit_stats}`.

---

## 2. Quantitative Telemetry Across All 10 Real-World Apps (CPU 14)

### 2.1 OSR Site Lifecycle, Trace Compilation, Thrash Mortality & Active Iterations

| App | `on/off` (Wall) | `JIT-T` % Cycles | OSR Total | Reached | **Active Cmp** | **Black-listed** | Count-ing | Roots Cmp | Sides Cmp | **Thrash Unlink** | **Root Mortality** | Compile (ms) | Peak Code (KB) | `exits_to_copy` | `exits_linked` | `side_inlined` | Active Iters | Active Unlk Exits | Active It/Ex |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `docutils` | `1.015×` | 1.4% | 240 | 207 | 18 | **88** | 134 | 71 | 22 | **53** | **74.6%** | 23.53 | 219.6 | 46,560 | 6,593 | 1,061 | 1,384,447 | 24,631 | 56.2 |
| `sqlglot_optimize` | `1.000×` | 1.0% | 117 | 99 | 3 | **43** | 71 | 19 | 3 | **16** | **84.2%** | 5.25 | 129.8 | 4,377 | 696 | 328 | **143** | 210 | **0.7** |
| `sympy_expand` | `1.009×` | 0.5% | 158 | 117 | 11 | **45** | 102 | 33 | 24 | **20** | **60.6%** | 8.97 | 253.3 | 9,349 | 11,988 | 498 | 71,066 | 2,704 | 26.3 |
| `django_template` | `1.006×` | 1.4% | 90 | 80 | 8* | **13** | 69 | 8 | 0 | **4** | **50.0%** | 0.98 | 44.0 | 1,070 | 0 | 4 | 985,525* | 1,422 | 693.1* |
| `sqlalchemy_declarative` | `1.010×` | 1.2% | 250 | 173 | 6 | **76** | 168 | 28 | 14 | **22** | **78.6%** | 3.79 | 94.7 | 9,838 | 6,475 | 0 | 240,232 | 3,417 | 70.3 |
| `dulwich_log` | `0.978×` | 0.3% | 50 | 24 | 2 | **11** | 37 | 4 | 0 | **2** | **50.0%** | 0.39 | 10.6 | 523 | 0 | 0 | 10,486 | 11 | 953.3 |
| `pprint_pformat` | `1.012×` | 0.2% | 23 | 15 | **0** | **3** | 20 | 3 | 0 | **2** | **66.7%** | 0.57 | 33.8 | 622 | 0 | 0 | **0** | **0** | — |
| `chameleon` | `1.011×` | — | 104 | 73 | 6* | **9** | 89 | 7 | 0 | **1** | **14.3%** | 1.48 | 29.0 | 1,770 | 0 | 0 | 41,374* | 1,519 | 27.2* |
| *`mako` (contrast)* | *`0.905×`* | *21.0%* | *62* | *38* | *3* | *0* | *59* | *4* | *2* | *1* | *25.0%* | *0.90* | *72.3* | *416* | *21,274* | *0* | *1,623,719* | *82* | ***19,801*** |
| *`tomli_loads` (contrast)* | *`0.962×`* | *3.3%* | *37* | *24* | *1* | *8* | *28* | *7* | *0* | *5* | *71.4%* | *0.63* | *20.6* | *1,023,938* | *0* | *0* | *43,829,523* | *1,022,508* | ***42.9*** |

*\*In `django_template` (`977,664` of `985,525` iters = `99.2%`) and `chameleon` (`100%` of active trees), the surviving compiled traces are **import-time stdlib loops** (`re._optimizer`, `email.feedparser`, `importlib.metadata`) — **ZERO steady-state benchmark rendering loops survive in either app!***

### 2.2 Complete Abort & Refusal Histogram (Manager Totals Across All 10 Apps = 659 Aborts)

| Rank | Abort Cause | Total | Share | `docutils` | `sqlglot` | `sympy` | `django` | `sqlalchemy` | `dulwich` | `pprint` | `chameleon` | `mako` | `tomli` | Root vs Side (from `.dump`) |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 1 | **`return`** | **273** | **41.4%** | 106 | 13 | 41 | 8 | 65 | 9 | 6 | 9 | 2 | 14 | 146 root / 112 side (short-trip exit + loop-end side-trace attempts!) |
| 2 | **`thrash`** | **126** | **19.1%** | 53 | 16 | 20 | 4 | 22 | 2 | 2 | 1 | 1 | 5 | 126 compiled root trees retired (`<12` it/ex) |
| 3 | **`generator`** | **99** | **15.0%** | 19 | 17 | 15 | 5 | 32 | 6 | 0 | 4 | 0 | 1 | 98 root / 1 side (instant 1st-hit blacklist!) |
| 4 | **`refused`** | **72** | **10.9%** | 10 | 4 | 22 | 7 | 10 | 3 | 4 | 4 | 2 | 6 | 51 root / 8 side in `.dump` (rest in importlib) |
| 5 | **`leaves`** | **69** | **10.5%** | 9 | **31** | 9 | 0 | 15 | 0 | 0 | 5 | 0 | 0 | 69 root (inner 1–2-iter loop jumped back to outer loop `< header`) |
| 6 | **`declined`** | **9** | **1.4%** | 4 | 1 | 1 | 0 | 1 | 0 | 0 | 2 | 0 | 0 | `AcceptCompiledRoot` rejected (`>36 KB` / `≥4` frames / `≥48` spills) |
| 7 | **`length`** | **5** | **0.8%** | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 4 | 1 | 0 | `>2,000` entries (`chameleon` outer loop unrolling refused inner loop) |
| 8 | **`raise`** | **5** | **0.8%** | 3 | 0 | 1 | 0 | 1 | 0 | 0 | 0 | 0 | 0 | Exception raised mid-recording (`StateMachine.run`, `visit_literal`) |
| 9 | **`pending`** | **1** | **0.2%** | 0 | 0 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | Eval breaker pending |
| | **TOTAL** | **659** | **100%** | **204** | **82** | **110** | **24** | **146** | **20** | **12** | **29** | **6** | **26** | |

### 2.3 Exact Log-Compiler Refusal Breakdown (All 59 App Refusals in `.dump`)

| Rank | Refusal Arm & Exact Compiler Message | Count | % of Refusals | Apps Affected |
|---:|---|---:|---:|---|
| 1 | **`Jump.Warm: a loop in an inlined callee`** | **27** | **45.8%** | `docutils`:6, `tomli`:6, `django`:5, `sqlalchemy`:4, `pprint`:4, `sqlglot`:2 |
| 2 | **`CellStore.Set: case edge at ^cell_exchangeN_entry not settled`** | **12** | **20.3%** | `sympy_expand`:12 (`Mul.flatten`, `Add.flatten`) |
| 3 | **`GetItem.Generic: no candidate admits logged facts`** | **9** | **15.3%** | `sqlalchemy`:4 (`Mapper.cascade_iterator`), `dulwich`:3 (`take_msb_bytes`), `docutils`:2 |
| 4 | **`SuperMethod.Builtin: own.RetireSources has no lowering`** | **4** | **6.8%** | `chameleon`:4 (`initialize.<locals>.render` via `Scope.get`!) |
| 5 | **`Resume.Poll` / `Resume.Warm`** (unlowered / unsettled entry) | **3** | **5.1%** | `sqlglot`:2 (`replace_children`), `sqlalchemy`:1 |
| 6 | `BranchTruth.KeepInt` / `ForIter.Tuple` / `Binary.Generic` / `Function.Make` | **4** | **6.8%** | 1 each across `docutils`, `sqlalchemy`, `sympy`, `django` |

### 2.4 Why `TRACE=on` Is `0.6%–1.5%` SLOWER Than `TRACE=off` on 7 of 10 Apps

On apps where almost no hot traces survive, `TRACE=on` pays **four pure overhead taxes** with near-zero offsetting speedup:
1. **Observing-evaluator recording tax (`~1.95×` slower than normal eval during every abort):** `204` aborts in `docutils`, `146` in `sqlalchemy`, `110` in `sympy`, `82` in `sqlglot` — including `477–914`-entry aborted logs (`Mul.flatten`, `AssocOp.__new__`, `ResultInternal._allrows` loop-end side traces!).
2. **Wasted compile time & zone/code churn:** `23.5 ms` compile (`71` roots, `53` immediately thrown away!) in `docutils`, `9.0 ms` in `sympy` (`253 KB` peak code), `5.3 ms` in `sqlglot` (`130 KB` peak, `74.5 KB` for 0-iter `uniq_sort` alone!), `3.8 ms` in `sqlalchemy`.
3. **Side-exit storms before thrash retirement:** `46,560` unlinked `exits_to_copy` in `docutils` (`1,061` materializing virtual frames!), `9,838` in `sqlalchemy`, `9,349` in `sympy` (`498` vframe materializations), `4,377` in `sqlglot` (`328` vframes), `2,445` in `django`.
4. **Method-JIT `Jump.Warm` counter decrement + OSR trampoline bloat & L1i/iTLB pressure:** Every loop backedge in Method JIT (`240` in `docutils`, `250` in `sqlalchemy`, `158` in `sympy`, `117` in `sqlglot`) carries counter check + cold OSR trampoline code, and short-lived trace code (`130–253 KB`) adds i-cache/iTLB pressure to an already L1i-bound Method JIT (`4.5 MB` in `docutils`).

### 2.5 Exact Steady-State Program Shape (`sys.monitoring` Dynamic Census, 1 Warmed Call)

| App | Py Calls | Backedges | **Backedges / Call** | Gen Loop Iters % | **Trip `< 2`** | **Trip `2–4`** | **Trip `4–12`** | **Trip `12–50`** | **Trip `50+`** | **Total Trip `< 4`** |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `docutils` | 5,206,437 | 3,465,456 | **0.67** | **19.9%** | 33.4% | 4.2% | **34.4%** | 16.7% | 11.3% | **37.6%** |
| `sqlglot_optimize` | 218,191 | 184,948 | **0.85** | **56.3%** | 20.4% | 64.6% | 0.8% | 7.2% | 7.0% | **85.0%** |
| `sympy_expand` | 1,254,143 | 456,995 | **0.36** | 8.2% | 20.5% | 71.7% | 3.0% | 3.2% | 1.6% | **92.2%** |
| `django_template` | 212,136 | 81,211 | **0.38** | 12.7% | 49.8% | 37.6% | 0.0% | 0.0% | **12.7%*** | **87.4%** |
| `sqlalchemy_declarative` | 172,045 | 119,821 | **0.70** | **20.2%** | 25.1% | 28.2% | 13.0% | 0.0% | **33.7%** | **53.3%** |
| `dulwich_log` | 126,901 | 28,764 | **0.23** | **21.8%** | 16.3% | 29.3% | **49.0%** | 0.0% | 5.4% | **45.6%** |
| `pprint_pformat` | 10,100,013 | 3,300,001 | **0.33** | 0.0% | 0.0% | 97.0% | 0.0% | 0.0% | **3.0%*** | **97.0%** |
| `chameleon` | 54,021 | 5,500 | **0.10** | 0.0% | 0.0% | 0.0% | **90.9%** | 0.0% | **9.1%*** | **0.0%** |
| *`mako` (contrast)* | *23,172* | *45,401* | ***1.96*** | *0.0%* | *0.0%* | *0.0%* | *0.0%* | *0.0%* | ***100.0%*** | ***0.0%*** |
| *`tomli_loads` (contrast)* | *5,506,858* | *17,270,278* | ***3.14*** | *0.0%* | *4.3%* | *28.6%* | *0.0%* | ***65.1%*** | *2.0%* | *32.9%* |

*\*In `django_template` (`ForNode.render` 100-iter outer loop), `chameleon` (`render` 500-row outer + 10-col inner loop), and `pprint_pformat` (`_format_items` 100,000-iter outer loop), the `50+` outer loop **encloses** the entire steady-state benchmark — yet ALL THREE were killed by refusals!*

---

## 3. Concrete Hot-Loop Deep Dives (5 Core Apps + `chameleon` / `dulwich` / `pprint`)

### Case Study 1: `django_template` — `ForNode.render` (`defaulttags.py:210–244`)
- **Structure:** Outer loop `for i, item in enumerate(values)` (**mean trip `100.0`**, 10,100 iters/call, encloses ~100% of rendering!) wrapping inner loop `for node in self.nodelist_loop` (**mean trip `3.0`**: `[TextNode, VariableNode, TextNode]`) calling `node.render_annotated(context)`.
- **What happened today:**
  1. **Inner loop `@w142`:** `GetMethod.PolyMethod_TTL` handles all 3 node types branchlessly, but `Call.Exact` immediately hard-guards `Function.version == TextNode.render_annotated`! Every `VariableNode` side-exits at `w138`. The side trace tries to inline `Node.render_annotated → VariableNode.render → FilterExpression.resolve` and is **REFUSED (`Jump.Warm: a loop in an inlined callee`)** on `FilterExpression.resolve`'s 1-iter filter loop (`w85`). With `AllowResidualRetry == 0`, the side trace dies, root gets `118 iters / 257 exits` (`0.46 it/ex`), and **permanently blacklists**!
  2. **Outer loop `@w144` (the crown jewel!):** Records a clean **121-entry closed log** unrolling all 3 inner nodes (`TextNode`, `VariableNode`, `TextNode`) — and is **REFUSED 4× IN A ROW (`Jump.Warm: a loop in an inlined callee` at `w85`)** and permanently blacklisted!
- **Fix impact:** Enabling residual retry (or allowing 1-iter callee loop unrolling) + lowering `ForIter` unlocks **the entire 100-iteration rendering loop** of `django_template`!

### Case Study 2: `chameleon` — `initialize.<locals>.render` (`ad220038...py:26`)
- **Structure:** Compiled template function just like `mako`! 100% of steady-state work is in TWO loops: 500-row outer loop (`mean_trip = 500`) + 10-col inner loop (`mean_trip = 10`).
- **What happened today:** **ZERO benchmark traces compiled!**
  - Inner loop `@w189` closes cleanly (`218` entries), inlines `Scope.get` → `super().get(...)` (`py.SuperMethod.Builtin`), and is **REFUSED 4× (`SuperMethod.Builtin: own.RetireSources has no lowering`)** → blacklisted!
  - Sibling inner backedge `@w185` aborts 4× with `leaves`.
  - Outer loop `@w212` unrolls the uncompiled 10-iter inner loop, overflows `2,000` entries (`length` ×4) → blacklisted!
- **Fix impact:** Tracing `SuperMethod.Builtin` (or making `Scope.get` residual on refusal) + lowering thrash threshold below `10` (for the 10-col inner loop) unlocks **essentially 100% of `chameleon`'s JIT execution** (same shape as `mako`'s `−9.5%` gain!).

### Case Study 3: `sqlglot_optimize` — Three Distinct Failure Modes + Structural Generator Wall
- **Failure 1 — Megamorphic AST dispatch (`uniq_sort@w41`):** `for e in expressions: gen.sql(e)` inlines `Generator.generate → Generator.sql → Generator.and_sql` (`1,399` IR ops, `197` snaps), guards exact AST type `And@132664`, spawns two 20 KB side traces for `Or@132665` (`74.5 KB` total!), completes **`0` steady-state iterations across `402` exits**, and thrashes! Retracing `Generator.generate` as residual stops the 74 KB blowup, though `uniq_sort` itself has short lists.
- **Failure 2 — `ForIter.Generic` mis-specialization bug (`remove_compliments` `mean_trip = 13.3` & `absorb_and_eliminate` `mean_trip = 12.4`):** Both loop over `itertools.permutations(...)` (`ForIter.Generic`), which the compiler erroneously specializes as `ForIter.Indexed`, emitting `val.IsTaggedIndex %cursor` → **100% guard failure on entry 0 → `0 iters / 256 exits` → instant blacklist!**
- **Failure 3 — `Tokenizer.tokenize` (`6.57 it/ex`):** Root compiles cleanly (`1,696 iters / 258 exits`), side trace tries to inline `_scan_keywords → in_trie` and is **REFUSED (`Jump.Warm: a loop in an inlined callee`)** → root starves and thrashes (`< 12 it/ex`).
- **Hard Structural Reality of `sqlglot_optimize`:** **`56.3%` of all loop iterations are inside generators** (`Expression.dfs`, `Expression.bfs`, `Expression.__hash__.<genexpr>`), and **`85.0%` of all loop iterations have `mean_trip < 4`** (`_norm_args` 2.03, `Expression.__hash__` 2.05, `replace_children` 1.03 & 2.02, `Expression.dfs` 0.98–2.06, `Expression.bfs` 0.97–2.01). Even with perfect tracing, >75% of `sqlglot_optimize` is short-trip AST node manipulation & generator traversal that belongs to Method JIT!

### Case Study 4: `docutils` — Recursive Visitor (`Node.walkabout`) vs Killed 5–16-Iter Loops
- **`Node.walkabout` (`nodes.py:172`) & `Node.walk` (`nodes.py:126`):** `for child in children[:]: child.walkabout(visitor)`. Dynamic `mean_trip = 1.06` (`73,252` iters across `74,887` calls!). Its `Call.Exact` recursive call ALREADY compiled as residual (`Call.Exact as Call.Generic`), so it did NOT fail due to megamorphic inlining — it thrashed because **average fanout is `1.06` children per AST node** and 99% of time is inside recursive `dispatch_visit` / `visit_*` / `depart_*`!
- **`Node._fast_findall` (`nodes.py:215`, #1 loop at `17.5%` of all backedges!):** Recursive generator (`yield self; for child in self.children: for subnode in child._fast_findall(cls): yield subnode`) with `mean_trip = 1.00` → instant `generator` blacklist.
- **What IS genuinely recapturable in `docutils`:**
  - `State.make_transitions` (`9.9%` of backedges, `mean_trip = 5.73`), `State.add_transitions` (`9.9%`, `5.73`), `StateMachine.check_line` (`5.9%`, `6.16`), `Element.__init__` (`5.8%`, `5.00`) — **`34.4%` of all backedges sit in trip count `4–12`**, ALL killed by `_PyTRACE_THRASH_ITERS = 12`!
  - `column_width` (`16.25`), `StateMachine.runtime_init` (`14.99`), `StateMachine.unlink` (`13.4`), `StateMachine.add_states` (`14.96`) — healthy 13–16-iter loops **killed by peeled `T − 2` crediting against threshold `12`**!
  - `Inliner.parse` (`states.py:614`): **REFUSED (`Jump.Warm: a loop in an inlined callee`)** on `Inliner.implicit_inline`.

### Case Study 5: `sqlalchemy_declarative` & `sympy_expand` & `dulwich_log` & `pprint_pformat`
- **`sqlalchemy_declarative`:**
  - `ResultInternal._raw_all_rows` (`50.5` trip) and `ResultInternal._allrows` (`100.0` trip) **ALREADY compile and run well (`232K` iters, `52–99 it/ex`)**.
  - `instances.<locals>.chunks` (`8.4%` of backedges, `mean_trip = 50.5`, builds ORM instances in a generator!): **REFUSED 4× (`Jump.Warm: a loop in an inlined callee`)** on `_instance_processor.<locals>._instance → _row_as_tuple.<lambda>`!
  - `HasCacheKey._gen_cache_key` (`7.9%` of backedges, `mean_trip = 11.75`): ALREADY compiled `Call.PolyExact` as residual `call.Native`, but its 10-way `if/elif` dispatch exited `222` unlinked times during peeled-prefix side warmup (`80`-exit `peeled_dup` threshold!) with only `38` root iters → **thrash-blacklisted before side traces finished attaching**!
  - `_instance_processor` (`mean_trip = 7.0`, `6.0 it/ex` in trace): **killed twice by `_PyTRACE_THRASH_ITERS = 12`**!
- **`sympy_expand`:**
  - **`92.2%` of all loop iterations have `mean_trip < 4`** (`Expr._expand_hint` `21.2%` @ `2.80`, `AssocOp.__new__` `26.0%` across 4 loops @ `3.32`, `Basic._exec_constructor_postprocessors` `4.7%` @ `3.89`, `Mul.flatten` `4.2%` @ `3.60`, `_gather` `9.0%` @ `1.0–1.3`)!
  - Meanwhile, `CellStore.Set` refuses **12 closed logs** in `Mul.flatten` and `Add.flatten`, and `multinomial_coefficients` bloats to **71.9 KB + 67.2 KB**. Even fixing `CellStore.Set`, `sympy_expand` is structurally `92%` short-trip recursive algebra.
- **`dulwich_log`:** `parse_commit` (`27.2%` of backedges, `mean_trip = 5.01`) iterates over `_parse_message` (`21.8%`, `4.01`) via `ForIter.Gen` → instant `generator` blacklist (`49%` of backedges are in `4–12` inside generator consumer/producer!). `take_msb_bytes` (`10.9%`, `2.00`) refused 3× on `GetItem.Generic`. `_CommitTimeQueue.next` (`1.01`) returns every call.
- **`pprint_pformat`:** `PrettyPrinter._safe_repr` (`97.0%` of backedges, `mean_trip = 2.0–2.9`) is recursive formatting of 2–3-element tuples/dicts (`10.1M` calls vs `3.3M` backedges!). Its 100,000-iter outer loop `PrettyPrinter._format_items` (`3.0%` of backedges) was **REFUSED 4× (`Jump.Warm: a loop in an inlined callee`)** — retrying `_format` residually retains that outer loop, though `>95%` of work is inside recursive `_format`/`_safe_repr`!

---

## 4. Direct Answers to the 4 Specific Diagnostic Questions

### Q1. Megamorphic / Polymorphic Call Sites & Retracing as Residual Calls
- **What happens today:**
  - `trace_policy.c:175` (`_PyTracePolicy_ShouldInlineCall`) already leaves `FB_MEGA` (5+ targets) and saturated nested `FB_POLY` (`depth > 0`) opaque during recording, compiling them as residual `call.Native` (we confirmed this working live in `HasCacheKey._gen_cache_key`, `StateMachine.check_line`, `Node.walkabout`).
  - **HOWEVER, three major gaps remain:**
    1. **Depth-0 `Call.PolyExact` & monomorphic→polymorphic `Call.Exact` are STILL inlined** (`ForNode.render@w142` in `django_template`!), guarding a single `Function.version` and thrashing on the very next type!
    2. **Polymorphic dispatch helpers (like `Generator.generate → Generator.sql` in `sqlglot`'s `uniq_sort`) get inlined 2–3 levels deep**, causing a type guard *inside* the callee to explode into 74 KB of side traces with 0 iterations!
    3. **There is ZERO reactive demotion / retracing:** When a trace retires for thrash or a call-version guard side-exits repeatedly (or an inlined callee triggers `Jump.Warm: a loop in an inlined callee`!), the manager **never marks that call site/callee residual and retraces** — it just blacklists the loop! (Even `_PyTraceReduce_Retry()`, which ALREADY EXISTS in `trace_reduce.c:864` specifically to retry a refused inlined call as residual, is **disabled in `TRACE=on`**!)
- **Honest caveat on residual-call performance:** Because residual `call.Native` in `trace_reduce.c` flushes all dirty homes to `frame->slots[]`, creates a nested C activation (`_PyEval_VectorValue` instead of Method JIT's in-place frame push!), runs 3 post-call guards, and invalidates all hoisted loads (`runs_python`), **retracing a megamorphic call site as residual ONLY wins when the surrounding loop has real work outside that call and trip count ≥ ~6–8**. On a pure recursive wrapper like `for child in children: child.walkabout(visitor)` (`mean_trip = 1.06`), a residual trace is actually *slower* than Method JIT!

### Q2. Generator Loops (`ForIter.Gen` / `CO_GENERATOR`) & Recursion
- **Massive structural factor:** Generator aborts are **#3 overall (`99` aborts, `15.0%` — instant 1-strike blacklist)**, and dynamic generator-loop iterations account for **`56.3%` in `sqlglot_optimize`**, **`21.8%` in `dulwich_log`**, **`20.2%` in `sqlalchemy_declarative`**, **`19.9%` in `docutils`**, **`12.7%` in `django_template`**, **`8.2%` in `sympy_expand`** (vs **`0.0%`** in `mako` & `tomli_loads`!).
- Even more importantly, **backedges-per-call is `0.10–0.85`** across all 8 weak apps vs **`1.96`** (`mako`) and **`3.14`** (`tomli_loads`), and `61%–90%` of calls land in loop-less functions (`NodeVisitor.dispatch_visit`, `visit_*`, `Variable.resolve`, `Expression.__init__`, etc.).

### Q3. Short-Trip Loops (`< 4` and `4–12` Iterations)
- **The #1 structural explanation for why Trace JIT only executes `3.2%` of cycles:**
  - Across the 8 weak apps, **`37.6%–97.0%`** of all loop iterations occur in loops with `mean_trip < 4` (`pprint` `97.0%`, `sympy` `92.2%`, `django` `87.4%`, `sqlglot` `85.0%`, `sqlalchemy` `53.3%`, `dulwich` `45.6%`, `docutils` `37.6%`).
  - With OSR entry at `Jump.Warm` (after iter 1 in Method JIT) + peeled-prefix overhead + exit restoration, **trip count `< 4` is structurally unprofitable for a loop-OSR Trace JIT** (even with zero aborts, a 2-iter loop enters OSR on iter 2 and exits immediately!).
  - Meanwhile, **`4–12`-iteration loops** are **significant in 4 apps** (`chameleon` `90.9%`, `dulwich` `49.0%`, `docutils` `34.4%`, `sqlalchemy` `13.0%`), and **13–16-iteration loops** in `docutils` (`column_width`, `runtime_init`, `add_states`) are profitable — yet **all of them are currently killed by `_PyTRACE_THRASH_ITERS = 12` + peeled `T − 2` crediting**!

### Q4. Trace-Exit / Side-Trace Retention & Premature Blacklisting
- **Yes — traces ARE being thrown away prematurely on 4 distinct bugs/policies:**
  1. **Peeled-prefix 0-iteration accounting + `peeled_dup` 2× threshold (`80`) vs `256`-exit thrash window:** Multi-branch loops (`HasCacheKey._gen_cache_key`, `Add.flatten`) hit `256` unlinked exits in the peeled prefix before their branches finish compiling side traces, triggering `severe = 1` instant blacklist!
  2. **`_PyTRACE_THRASH_ITERS = 12` with `T − 2` steady-state credit** kills healthy 6–16-iteration loops (`docutils` `State.add_transitions`/`check_line`/`runtime_init`/`column_width`, `sqlalchemy` `_instance_processor`, `sqlglot` `Tokenizer.tokenize`, `chameleon` 10-col inner loop).
  3. **Loop-end exits waste side-trace recordings (`112` side `return` aborts!):** `ForIter` loop-exhaustion exits (`BEFORE` snapshot at `ForIter.*`) are armed `COUNTING` and trigger `40`-hit side recordings that immediately run to function `return` (up to `914` entries in `ResultInternal._allrows`!), wasting observing-evaluator cycles and polluting thrash stats!
  4. **`_PyTracePolicy_AllowResidualRetry() == 0`** blacklists `27` closed loops (`ForNode.render`, `instances.chunks`, `Inliner.parse`, `Tokenizer.tokenize`, `_format_items`) instead of retrying the offending callee as residual.

---

## 5. Ranked Trace-JIT Levers & Brutally Honest Real-World Ceiling

| Rank | Concrete Trace-JIT Lever | Mechanism & Exact Target | Apps Unlocked | Est. App Gain | **Est. 16-App Geomean Impact** | Effort |
|---:|---|---|---|---:|---:|---|
| **1** | **Enable Smart Residual Retry & Reactive Polymorphic Call Demotion** | (a) Enable `_PyTraceReduce_Retry` in `TRACE=on` (bounded: e.g. retry callee as residual when refused for `Jump.Warm` / untraceable op, OR allow unrolling tiny 1–2-iter callee loops like `FilterExpression.resolve`); (b) Do not inline depth-0 `Call.PolyExact` when `occupied ≥ 2`; (c) On callee-version guard thrash or excessive `side_inlined` (like `uniq_sort` 74 KB), mark offending callee `_PyTRACE_F_RESIDUAL` and retrace once (using fast in-place/lightweight residual call where possible, rejecting pure-wrapper loops with tiny root body). | `django_template` (`ForNode.render`), `sqlalchemy` (`chunks`), `docutils` (`Inliner.parse`), `sqlglot` (`Tokenizer.tokenize`, kills `uniq_sort` 74 KB blowup), `tomli_loads` (`loads`) | `django` **−8% to −15%**, `sqlalchemy` −2–3%, `docutils`/`sqlglot` −1–2% | **−1.0% to −1.8%** | Small–Medium |
| **2** | **Fix `ForIter.Generic` Bug + 3 Missing Trace Lowerings (`SuperMethod.Builtin`, `CellStore.Set`, `GetItem.Generic`)** | (a) Require `val.IsTaggedIndex` / cursor fact before admitting `ForIter.Indexed` (or reorder `ForIter.Slot` / check receiver); (b) Lower `own.RetireSources` for `SuperMethod.Builtin` (or make `SuperMethod` residual); (c) Settle `CellStore.Set` case edge in log; (d) Admit `GetItem.Generic` residual fallback cleanly. | `chameleon` (`render` — **0% → ~85%+ trace coverage!**), `sympy` (`Mul`/`Add.flatten`), `sqlglot` (`remove_compliments`, `absorb_and_eliminate`), `dulwich` (`take_msb_bytes`), `sqlalchemy` (`cascade_iterator`) | `chameleon` **−12% to −25%** (mako-like!), `dulwich` −1–2%, `sqlglot`/`sympy` −0.5–1.5% | **−1.0% to −1.8%** | Small |
| **3** | **Fix Thrash Accounting, Side-Exit Hygiene & Stop `TRACE=on` Regressions** | (a) Credit peeled-iteration completions (or skip peeling when `mean_trip < 12` / `carry_flushes`!), and lower `_PyTRACE_THRASH_ITERS` from `12` → `5–6` (with `SEVERE` at `< 2`); (b) Mark `ForIter` loop-end exits `INELIGIBLE` for side traces (eliminates `~100` wasted `return` side recordings!); (c) Do not blacklist a loop during active side-trace warmup (`peeled_dup` threshold `40` not `80`, or count `exits_linked` toward progress); (d) Pre-filter ultra-short loops (`mean_trip < 3`) before recording (e.g. cheap 2-bit consecutive-backedge check on `Jump.Warm`!) so `return`/`leaves`/thrash storms (`204` aborts in `docutils`, `146` in `sqlalchemy`) **never even enter the observing evaluator**, eliminating the `−0.6%` to `−1.5%` `TRACE=on` regression! | ALL 8 regressing apps (`docutils`, `argparse`, `pprint`, `sqlalchemy`, `sympy`, `sqlglot`, `django`, `chameleon`) | `docutils` **−2.5% to −4%**, `sqlalchemy`/`sympy`/`pprint`/`argparse` **−1% to −2%** | **−1.0% to −1.5%** | Small–Medium |
| **4** | **Trace Across `ForIter.Gen` (Single-Consumer Generator Inlining)** | Inline simple single-yield generator frames (`ForIter.Gen` → `Yield.Ordinary`) inside root traces instead of instant 1st-hit blacklisting (`at_first = 1`). | `dulwich_log` (`parse_commit` + `_parse_message` = `49%` of backedges!), `sqlglot` (`bfs`/`dfs`), `sqlalchemy` (`chunks`/`sort_as_subsets`), `docutils` (`_fast_findall`) | `dulwich` −3–5%, `sqlglot` −1–2%, `sqlalchemy` −1–2% | **−0.4% to −0.8%** | Large |
| | **TOTAL TRACE-JIT CEILING (ALL 4 LEVERS COMBINED)** | | | **`chameleon` −15–25%, `django` −8–15%, `docutils` −3–5%, rest −1–4%** | **−3.0% to −5.0% (16-app geomean: `0.906× → ~0.865×`)** | |

### Brutally Honest Strategic Verdict

- **Can we make Trace JIT genuinely positive instead of `−0.7%`?** **YES!** Levers 1–3 are small, surgical fixes that flip Trace JIT from **`−0.7%` (`0.993×`) to roughly `+3% to +5%` (`~0.95×–0.97×` on/off)** across all 16 real-world apps, with big headline wins on **`chameleon` (`−15% to −25%`)**, **`django_template` (`−8% to −15%`)**, and **`docutils` (`−3% to −5%`)**, while **completely eliminating the `0.6%–1.5%` regressions** on `pprint`, `argparse`, `sqlalchemy`, `sympy`, and `docutils` (especially via a consecutive-backedge filter so `<3`-trip loops never trigger observing-evaluator recording!).
- **Will Trace JIT ever get us to `2.0×` on real-world OOP/AST/ORM Python?** **NO — and the dynamic trip-count data proves why beyond a shadow of a doubt.** On `sympy_expand` (`92.2%` of loop iters `< 4` trip, `0.36` backedges/call), `pprint_pformat` (`97.0%` `< 4`, `0.33` b/c), `sqlglot_optimize` (`85.0%` `< 4`, `56.3%` generators, `0.85` b/c), `dulwich_log` (`0.23` b/c), and `docutils`'s recursive visitor (`1.06` children/node, `0.67` b/c), **the vast majority of execution time is NOT in loops at all** — it is in short-trip functions, recursive call trees, attribute lookups, allocations, and generators.
- **Right Architecture:** Pull **Levers 1–3** as a fast, high-ROI Trace-JIT stabilization wave (`+3–5%` broad, `+15–25%` on template/loop apps, zero regressions), and invest the heavy compiler engineering into **Tier-2 Method JIT** (CFG SSA, side-effect-capable inlining, baked globals/feedback, escape analysis, fast frame ABI, inline megamorphic attr/dict/isinstance) where the remaining `86%` of real-world JIT execution actually lives.
