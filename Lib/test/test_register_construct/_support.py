"""Tests of the bounded loop, the allocation constructs and the recipes of
the register instruction definitions (pyjit/design/jit.md §3.3, §3.4):
`cf.Each` as a structured statement, its bound, reentry and balance rules
(rop_verify) and its C loop (rop_cgen); `frame.Allocate` and
`obj.InitField`, the init fields of an unescaped allocation and their C;
`fb.MakeRecipe` and the C of a macro that runtime C calls; named C
constants, locked macros and allocator-set fields."""

import io
import re
import unittest

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_cgen
    import rop_check
    import rop_generator
    import rop_model
    import rop_print
    import rop_syntax
    import rop_verify

LAYOUTS = rop_syntax.parse_file(rop_check.ROP_DIR / "lib" / "layouts.rop")
# The fact declarations, and the rows they use
FACTS = [rop_syntax.parse_file(p) for p in rop_check.FACT_FILES]

LOOP = """\
family py.L(dst: Dst, x: Src, fb: Fb<Binary>)
  exits(next) generic(Each);

point py.L.Done(current, next_head, clear) keep(x) spent() defs();

extern obj.Touch(%i: Size)
  -> Unit
  effects(writes(*))
  c TOUCH as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

arm py.L.Each shared
  effects(reads(Type.version), writes(*))
  feedback()
  exits(next)
{
^entry:
  %t = obj.TypeObject tuple : Obj<Type>
  %n = obj.LoadField %t, Type.version : U32
  cf.Each %k = 0 to 3 {
    // a nested loop with a body of its own
    cf.Each %m = %k to 3 {
      %j = arith.Add %k, %m : Size
      obj.Touch %j : Unit
    }
  }
  frame.Publish {} retire [] at py.L.Done
  cf.Exit next
}
"""


def checked(src: str) -> rop_check.Program:
    program = rop_check.check([rop_syntax.parse(src, "l.rop"), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def diagnostics(src: str) -> list[tuple[int, int, str]]:
    return [(d.span.line, d.span.column, d.message)
            for d in rop_verify.verify(checked(src))]


def lowered(program: rop_check.Program, arm: str) -> str:
    p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
    low = p.lowered[arm]
    return "\n".join(low.body + [line for c in low.cold for line in c.body])


# The fields the allocation fixture reads, added to the real layouts
# The frame layout with the fields the allocation tests set (the init field
# executable) and the links frame.EnterLinks writes
FRAME_LAYOUTS = re.sub(
    r"layout Frame c _PyInterpreterFrame .*?\n}",
    "layout Frame c _PyInterpreterFrame dealloc custom(_PyFrame_ClearExceptCode) {\n"
    "  slots: Ptr<Array<V>> mutable c base;\n"
    "  executable: Own<Ptr<Code>> init c f_executable;\n"
    "  previous: Ptr<Frame> mutable c previous;\n"
    "  return_slot: U16 mutable c return_slot;\n"
    "  return_pc: Head mutable c return_pc;\n"
    "}", (rop_check.ROP_DIR / "lib" / "layouts.rop").read_text(), count=1, flags=re.S)

ALLOC = """\
family py.C(dst: Dst, fn: Src, args: Args, fb: Fb<Call>)
  exits(next, miss) generic(Gen);

point py.C.Next(current, next_head, clear) keep(fn, args) spent() defs();

point py.C.Done(current, next_head, clear) keep() spent(fn, args) defs();

extern obj.CodeOf(%v: O)
  -> O
  effects(reads)
  c CODE_OF as value
  evidence(
    review: "r",
    contract: "c");

extern obj.InitHeader(%c: NewFrame, %f: Frame)
  -> Unit
  effects(writes(*))
  borrows(c)
  inits(Frame.executable)
  c INIT_HEADER as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

macro frame.Push(%t: Thread, %f: Frame, fn: Src, a: Args, %fb: Fb<Call>)
  -> NewFrame
  effects(reads, writes(*))
  feedback(read(entry.callee))
  spends(fn, a)
  requires(frame.Space(t, fb))
{
^entry:
  %ce = fb.Load %fb, callee : Obj<Callee>
  %n = obj.LoadField %ce, Callee.nslots : U16
  %func = own.Take fn : O
  %c = frame.Allocate %t, %n : NewFrame
  %code = obj.CodeOf %func : O
  obj.InitField %c, Frame.executable, %code
  obj.InitField %c, Frame.previous, %f
  own.TakeRange %c, Frame.slots[0], a[0], %n
  cf.Exit %c
}

extern obj.RunFrame(%c: NewFrame)
  -> Unit
  effects(writes(*))
  c RUN_FRAME as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

arm py.C.Gen shared
  effects()
  feedback()
  exits(next)
{
^entry:
  frame.Publish {} retire [] at py.C.Next
  cf.Exit next
}

arm py.C.Push shared
  effects(reads, writes(*))
  feedback(read(entry.callee))
  exits(next, miss)
{
^entry:
  %space = frame.Space %thread, %fb : Bool
  cf.Check %space
  %c = frame.Push %thread, %frame, fn, args, %fb : NewFrame
  obj.RunFrame %c : Unit
  frame.Publish {} retire [] at py.C.Done
  cf.Exit next
}
"""


def alloc_program(src: str) -> rop_check.Program:
    layouts = rop_syntax.parse(FRAME_LAYOUTS, "layouts.rop")
    program = rop_check.check([rop_syntax.parse(src, "a.rop"), layouts, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def alloc_diagnostics(src: str) -> list[tuple[int, int, str]]:
    return [(d.span.line, d.span.column, d.message)
            for d in rop_verify.verify(alloc_program(src))]


# A method object made by its layout's allocator, its init fields set from
# two borrows; the allocation comes before the macro holds an owner
METHOD_LAYOUTS = (rop_check.ROP_DIR / "lib" / "layouts.rop").read_text().replace(
    "exact(method) dealloc owns(func, self) heap(none) {",
    "exact(method) dealloc owns(func, self) alloc(MethodNew) heap(none) {")

BIND = """\
family py.M(dst: Dst, f: Src, s: Src)
  exits(next, raise) generic(Bind);

point py.M.Done(current, next_head, clear) keep(f, s) spent() defs(dst);

macro obj.Bind(%f: B, %s: B)
  -> O
  effects(allocates)
  feedback()
{
^entry:
  %m = obj.Allocate Method : O
  %mv = obj.As %m, Method : Obj<Method>
  %fo = own.Dup %f : O
  obj.InitField %mv, Method.func, %fo
  %so = own.Dup %s : O
  obj.InitField %mv, Method.self, %so
  obj.InitField %mv, Method.weakrefs, 0
  cf.Exit %m
}

arm py.M.Bind shared
  effects(allocates, writes(*), releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %fv = frame.Use f : B
  %sv = frame.Use s : B
  %m = obj.Bind %fv, %sv : O
  frame.Publish {dst = %m} retire [old dst] at py.M.Done
  cf.Exit next
}
"""


def method_program(src: str) -> rop_check.Program:
    layouts = rop_syntax.parse(METHOD_LAYOUTS, "layouts.rop")
    program = rop_check.check([rop_syntax.parse(src, "m.rop"), layouts, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def method_diagnostics(src: str) -> list[str]:
    program, derived = rop_verify.derive_alloc_points(method_program(src))
    return [d.message for d in list(derived) + list(rop_verify.verify(program))]


# An owner taken from a source into an Own<Ptr> field: the lowering steals
# it without a test of its word where the verifier proves val.IsObject of
# the source's value there (rop_cgen.lower_init_field)
TAKE_INTO_FIELD = BIND.replace("exits(next, raise)", "exits(next, miss, raise)") + """
point py.M.Taken(current, next_head, clear) keep(s) spent(f) defs(dst);

extern obj.RunPython()
  -> Unit
  effects(runs_python)
  c RUN_PYTHON as unit
  evidence(
    review: "r",
    contract: "c");

arm py.M.Take shared
  effects(allocates, writes, runs_python, releases on (dst))
  feedback()
  exits(next, miss)
{
^entry:
  %fv = frame.Use f : B
  %is_object = val.IsObject %fv : Bool
  cf.Check %is_object
  obj.RunPython : Unit
  %m = obj.Allocate Method : O
  %mv = obj.As %m, Method : Obj<Method>
  %fo = own.Take f : O
  obj.InitField %mv, Method.func, %fo
  %sv = frame.Use s : B
  %so = own.Dup %sv : O
  obj.InitField %mv, Method.self, %so
  obj.InitField %mv, Method.weakrefs, 0
  frame.Publish {dst = %m} retire [spent f, old dst] at py.M.Taken
  cf.Exit next
}
"""


DROP = """
extern obj.Drop(%v: O)
  -> Unit
  effects(releases)
  c DROP as unit
  evidence(
    review: "r",
    contract: "c");
"""


READER = """\
macro fb.Reader(%f: Fb<Global>)
  cases(hit(%r: Recipe<Global>), cold absent())
  effects()
  feedback(read(entry.globals_version), read(entry.index))
  c _PyTest_Reader
{
^entry:
  %gv = fb.Load %f, globals_version : U32
  %live = arith.Ne %gv, 0 : Bool
  cf.Branch %live -> ^Hit, cold ^Absent
^Hit:
  %at = fb.Load %f, index : U32
  %r = fb.MakeRecipe {GlobalRecipe.globals_version = %gv, GlobalRecipe.index = %at} : Recipe<Global>
  cf.Exit hit(%r)
^Absent:
  cf.Exit absent
}
"""


# A named C constant (`const`), used as a nullary operation, and a macro
# whose local shares its name with the builtin type obj.TypeObject names
CONST = """\
family py.K(dst: Dst, x: Src)
  exits(next) generic(Flags);

point py.K.Done(current, next_head, clear) keep(x) spent() defs();

// Py_TPFLAGS_HEAPTYPE
const obj.TestHeapFlag: U64 c Py_TPFLAGS_HEAPTYPE = 512;

const obj.TestBuilt: Bool c TEST_BUILT;

extern obj.Touch(%i: U64)
  -> Unit
  effects(writes(*))
  c TOUCH as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

macro obj.TestIsTypeType(%o: Obj<Type>)
  -> Bool
  effects(reads(Object.type))
  feedback()
{
^entry:
  %type = obj.LoadField %o, Object.type : Obj<Type>
  %of = obj.TypeObject type : Obj<Type>
  %exact = arith.Eq %type, %of : Bool
  cf.Exit %exact
}

arm py.K.Flags shared
  effects(reads(Object.type, Type.flags), writes(*))
  feedback()
  exits(next)
{
^entry:
  %built = obj.TestBuilt : Bool
  %t = obj.TypeObject tuple : Obj<Type>
  %flags = obj.LoadField %t, Type.flags : U64
  %flag = obj.TestHeapFlag : U64
  %heap = arith.And %flags, %flag : U64
  obj.Touch %heap : Unit
  %is_type = obj.TestIsTypeType %t : Bool
  cf.Branch %is_type -> ^Done, ^Done
^Done:
  frame.Publish {} retire [] at py.K.Done
  cf.Exit next
}
"""


def const_messages(src: str) -> list[str]:
    program = rop_check.check([rop_syntax.parse(src, "k.rop"), LAYOUTS, *FACTS])
    return [d.message for d in program.diagnostics]


LOCKED = """\
family py.X(x: Src, y: Src)
  exits(next) generic(Any);

point py.X.Done(current, next_head, clear) keep() spent(x, y) defs();

macro obj.TestSwapFirst(%v: B, %x: B)
  cases(hit(%old: O), absent())
  effects(reads(List.size, List.items), writes(List.items))
  feedback()
  requires(obj.IsExact(v, list))
  locked(v) else absent
{
^entry:
  %l = obj.As %v, List : Obj<List>
  %size = obj.LoadField %l, List.size : Size
  %empty = arith.Eq %size, 0 : Bool
  cf.Branch %empty -> cold ^Out, ^Store
^Store:
  %new = own.Dup %x : O
  %old = obj.StoreField %l, List.items[0], %new : O
  cf.Exit hit(%old)
^Out:
  cf.Exit absent
}

arm py.X.Any shared
  effects(reads(Object.type, List.size, List.items), writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %exact_list = obj.ExactList %v : Bool
  cf.Branch %exact_list -> ^List, ^Done
^List:
  %w = frame.Use y : B
  obj.TestSwapFirst %v, %w -> hit ^Stored, absent ^Done
^Stored(%old: O):
  frame.Publish {} retire [owned %old, spent x, spent y] at py.X.Done
  cf.Exit next
^Done:
  frame.Publish {} retire [spent x, spent y] at py.X.Done
  cf.Exit next
}
"""


RUN_ROW = """
extern obj.TestRun(%v: B)
  -> Unit
  effects(runs_python)
  c TEST_RUN as unit
  evidence(
    review: "r",
    contract: "c");
"""

INNER = """
macro obj.TestInner(%v: B)
  cases(done(), busy())
  effects(writes(*))
  feedback()
  locked(v) else busy
{
^entry:
  cf.Exit done
}
"""


def locked_program(src: str) -> rop_check.Program:
    return rop_check.check([rop_syntax.parse(src, "x.rop"), LAYOUTS, *FACTS])


def locked_messages(src: str) -> list[str]:
    return [d.message for d in locked_program(src).diagnostics]


import functools


@functools.cache
def _parsed_real_sources():
    return tuple(
        (path, rop_syntax.parse(path.read_text(), str(path)))
        for path in rop_check.source_files()
    )


def edited_messages(*edits: tuple[str, str, str]) -> list[str]:
    """The checker's and verifier's messages for the real sources, each
    edit (file name, old text, new text) applied"""
    edited_names = {name for name, _, _ in edits}
    files = []
    for path, parsed in _parsed_real_sources():
        if path.name in edited_names:
            text = path.read_text()
            for name, old, new in edits:
                if path.name == name:
                    assert old in text, (name, old)
                    text = text.replace(old, new)
            files.append(rop_syntax.parse(text, str(path)))
        else:
            files.append(parsed)
    program = rop_check.check(files)
    if program.diagnostics:
        return [d.message for d in program.diagnostics]
    program, derived = rop_verify.derive_alloc_points(program)
    return [d.message for d in derived + tuple(rop_verify.verify(program))]


TUPLE_ALLOC = "alloc(_PyRop_TupleAlloc sets(size))"
BUILD_LOOP = """  %size = obj.LoadField %tv, Tuple.size : Size
  own.TakeRange %tv, Tuple.items[0], items[0], %size
"""


# A member slot stored under the owner's lock, with the type version checked
# again under it; the old owner, if any, retires in the publish
LOCKED_SLOT = """\
family py.X(x: Src, y: Src, fb: Fb<Attr>)
  exits(next) generic(Any);

point py.X.Done(current, next_head, clear) keep() spent(x, y) defs();

macro obj.TestStoreMember(%v: B, %r: Recipe<Attr>, %x: B)
  cases(hit(%old: Maybe<O>), absent())
  effects(reads, writes(*))
  feedback()
  requires(val.IsObject(v))
  locked(v) else absent
{
^entry:
  %o = val.AsObject %v : Obj
  %instance_version = obj.InstanceVersion %o, %r : Bool
  cf.Branch %instance_version -> ^Store, ^Out
^Store:
  %y = own.Dup %x : O
  %old = obj.StoreMemberSlot %o, %r, %y : Maybe<O>
  cf.Exit hit(%old)
^Out:
  cf.Exit absent
}

extern obj.TestDiscard(%z: Maybe<O>)
  -> Unit
  effects(releases)
  c TEST_DISCARD as unit
  evidence(
    review: "r",
    contract: "c");

arm py.X.Any shared
  effects(reads, writes(*), releases)
  feedback(read(entry.type_version), read(entry.offset))
  exits(next)
{
^entry:
  %tv = fb.Load %fb, type_version : U32
  %slot = fb.Load %fb, offset : U32
  %r = fb.MakeRecipe {AttrRecipe.type_version = %tv, AttrRecipe.offset = %slot} : Recipe<Attr>
  %v = frame.Use x : B
  %is_object = val.IsObject %v : Bool
  cf.Branch %is_object -> ^Object, ^Done
^Object:
  %w = frame.Use y : B
  obj.TestStoreMember %v, %r, %w -> hit ^Stored, absent ^Done
^Stored(%old: Maybe<O>):
  obj.TestDiscard %old : Unit
  frame.Publish {} retire [spent x, spent y] at py.X.Done
  cf.Exit next
^Done:
  frame.Publish {} retire [spent x, spent y] at py.X.Done
  cf.Exit next
}
"""


# A home that may be vacant: its word as Maybe<B>, and its owner, or nothing,
# taken into the destination (LocalWrite.Restore, SaveLocal)
VACANT_READ = """\
macro frame.TestBound(x: Src)
  -> Bool
  effects(reads)
  feedback()
{
^entry:
  %m = frame.Use x : Maybe<B>
  %present = val.Present %m : Bool
  cf.Exit %present
}
"""

VACANT_TAKE = """\
family py.V(dst: Dst, x: Src)
  exits(next) generic(Take);

point py.V.Done(current, next_head, clear) keep() spent(x) defs(dst);

arm py.V.Take shared
  effects(reads, writes(*), releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %v = own.Take x : Maybe<O>
  frame.Publish {dst = %v} retire [spent x, old dst] at py.V.Done
  cf.Exit next
}
"""
