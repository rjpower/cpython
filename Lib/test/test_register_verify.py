"""Tests of the register instruction checker, Tools/cases_generator/rop_verify.py:
each arm and macro proved correct against its own declarations."""

import re
import unittest
from pathlib import Path

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_catalog
    import rop_check
    import rop_model
    import rop_syntax
    import rop_verify

# The declared layouts, which a fixture's feedback clauses and field
# operations name
LAYOUTS = rop_syntax.parse_file(rop_check.ROP_DIR / "lib" / "layouts.rop")
# The fact declarations, and the rows they use
FACTS = [rop_syntax.parse_file(p) for p in rop_check.FACT_FILES]

ROP_DIR = Path(test_tools.basepath) / "Python" / "register_ops"


def verify_source(src: str, filename: str = "base.rop") -> list[tuple[int, int, str, str]]:
    program = rop_check.check([rop_syntax.parse(src, filename), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return [(d.span.line, d.span.column, d.definition, d.message)
            for d in rop_verify.verify(program)]


# A release row of the fixture: one that may drain the finalizer queue
CLOSE_ONE = """extern obj.CloseOne()
  -> Unit
  effects(releases)
  pending;"""

# Definitions that pass the checker and use every construct it reasons
# about; each case below changes one piece and lists the diagnostics that
# result (line, column, definition, rule: message)
VERIFY_BASE = """\
enum Op(PLUS, MINUS);

family py.F(dst: Dst, x: Src, y: Src, fb: Fb<Binary>)
  exits(next, miss, again, raise, redirect);

point py.F.Done(current, next_head, clear) keep() spent(y, x) defs(dst);

point py.F.Kept(current, site, pending) keep(x, y) spent() defs();

point py.F.Gone(current, site, pending) keep() spent(y, x) defs();

extern val.Both(%a: B, %b: B)
  -> Bool
  effects()
  test(val.IsInlineInt(a), val.IsInlineInt(b))
  pending;

extern val.Scale(%v: B)
  -> Scaled51
  effects()
  requires(val.IsInlineInt(v))
  pending;

extern val.Unscale(%s: Scaled51)
  -> O
  effects()
  ensures(result.val.IsInlineInt(result))
  pending;

extern val.Add(%a: Scaled51, %b: Scaled51)
  cases(fits(%s: Scaled51), over(%w: I64))
  effects()
  ensures(over.val.IntOutsideInline(w))
  pending;

extern obj.Box(%v: I64)
  cases(ok(%z: O), err(%e: Err))
  effects(allocates, raises)
  requires(val.IntOutsideInline(v))
  ensures(ok.obj.IsExact(z, int))
  pending;

extern obj.Op(%a: B, %b: B)
  cases(ok(%z: O), err(%e: Err))
  effects(runs_python, raises)
  pending;

extern val.IsObj(%v: B)
  -> Bool
  effects()
  test(val.IsObject(v))
  pending;

extern val.AsObj(%v: B)
  -> Obj
  effects()
  requires(val.IsObject(v))
  pending;

extern obj.SlotRecipe(%f: Fb<Binary>)
  cases(hit(%r: Recipe<Binary>), absent())
  effects(reads)
  feedback(read(entry.descr))
  pending;

extern val.Version(%o: Obj, %r: Recipe<Binary>)
  -> Bool
  effects(reads)
  test(obj.TypeIs(o, r))
  pending;

extern val.Valid(%o: Obj)
  -> Bool
  effects(reads)
  test(obj.HasValues(o))
  pending;

extern val.Slot(%o: Obj, %r: Recipe<Binary>)
  -> Maybe<B>
  effects(reads)
  requires(obj.TypeIs(o, r), obj.HasValues(o))
  pending;

// The fixture is checked with the fact declarations and the rows they
// use (rop_check.FACT_FILES): val.Present, the test of the word that
// defines the fact val.Present, is lib/val.rop's, and a fixture row of
// that name would declare it twice.
//

extern obj.Scribble()
  -> Unit
  effects(writes(*))
  pending;

extern val.Peek(%v: B)
  -> B
  effects(reads)
  pending;

extern obj.Op3(%a: B, %b: B)
  cases(ok(%z: O), err(%e: Err), redirected(%r: Route))
  effects(runs_python, raises)
  pending;

extern obj.Alloc()
  -> Unit
  effects(allocates)
  pending;

extern obj.Unpin(%a: Pin)
  -> Unit
  effects(releases)
  pending;

extern obj.CloseOne()
  -> Unit
  effects(releases)
  pending;

extern fb.Tick<K>(%f: Fb<K>)
  cases(quiet(), due())
  effects(reads, writes(*))
  feedback(read(counter), write(counter)) adapts(counter)
  pending;

extern fb.Install<K>(%f: Fb<K>, %c: Candidate<K>)
  cases(changed(%t: Ticket<K>), same())
  effects(reads, writes(*), allocates)
  feedback(read(entry), write(entry), write(handler))
  pending;

extern obj.Commit<K>(%t: Ticket<K>)
  -> Unit
  effects(writes(*))
  pending;

extern obj.Finish(%f: Fb<Binary>)
  cases(done(%h: Head), err(%e: Err))
  effects(reads, raises)
  pending;

extern obj.Fill(%n: Size)
  cases(ok(%s: Span<O>), err(%e: Err, %part: Span<O>))
  effects(allocates, raises)
  pending;

extern obj.DropAll(%s: Span<O>)
  -> Unit
  effects(releases)
  pending;

extern obj.NewFrame()
  cases(ok(%f: NewFrame), err(%e: Err))
  effects(allocates, raises)
  pending;

macro val.Pin(s: Span<Src>)
  -> Pin
  effects()
  feedback()
  pending;

macro val.CallAt(%a: B)
  cases(ok(%z: O), err(%e: Err), redirected(%r: Route))
  effects(runs_python, raises)
  feedback()
  pending;

macro val.RetireFailed(s: Span<Src>, %e: Err)
  -> Err
  effects(writes(*), releases)
  feedback()
  spends(s)
  pending;

macro val.RetireGone(%r: Route)
  -> Route
  effects(releases)
  feedback()
  pending;

macro val.Adapt(%f: Fb<Binary>, x: Src, y: Src)
  cases(run(), changed(%t: Ticket<Binary>))
  effects(reads, writes(*), allocates)
  feedback(read(entry), write(entry), write(handler)) adapts(quiet: run)
{
^entry:
  fb.Tick %f -> quiet ^Run, due ^Sample
^Sample:
  %x_v = frame.Use x : B
  %y_v = frame.Use y : B
  %both = val.Both %x_v, %y_v : Bool
  cf.Branch %both -> ^Chosen, ^Run
^Chosen:
  %c = fb.Candidate py.F.Int : Candidate<Binary>
  fb.Install %f, %c -> changed ^Changed, same ^Run
^Changed(%t: Ticket<Binary>):
  cf.Exit changed(%t)
^Run:
  cf.Exit run
}

macro val.TakeBoth(h: InOut<O>, k: InOut<O>)
  cases(ok(%a: O, %b: O))
  effects(writes(*))
  feedback()
{
^entry:
  %a = own.Move h : O
  %b = own.Move k : O
  cf.Exit ok(%a, %b)
}

macro val.FillOrRaise(%n: Size)
  cases(ok(%s: Span<O>), err(%e: Err))
  effects(allocates, raises, releases)
  feedback()
{
^entry:
  obj.Fill %n -> ok ^Ok, err ^Failed
^Ok(%s: Span<O>):
  cf.Exit ok(%s)
^Failed(%e: Err, %part: Span<O>):
  obj.DropAll %part : Unit
  cf.Exit err(%e)
}

macro val.KeepPin(%a: Pin)
  cases(done())
  effects(releases)
  feedback()
  borrows(a)
{
^entry:
  cf.Exit done
}

macro val.RetireAll(s: Span<Src>, %e: Err)
  -> Err
  effects(writes(*), releases)
  feedback()
  spends(s)
{
^entry:
  %r = val.RetireFailed s, %e : Err
  cf.Exit %r
}

macro val.WalkAll(s: Span<Src>)
  cases(done())
  effects()
  feedback()
{
^entry:
  cf.Each %i = 0 to 4 {
    // one iteration per item
    %j = arith.Add %i, 1 : Size
  }
  cf.Exit done
}

arm py.F.Int inline
  effects(writes(*), allocates, raises, releases on (dst))
  feedback()
  exits(next, miss, raise)
  ensures(next.obj.IsExact(dst, int))
{
^entry:
  %l = frame.Use x : B
  %r = frame.Use y : B
  %both = val.Both %l, %r : Bool
  cf.Check %both
  %a = val.Scale %l : Scaled51
  %b = val.Scale %r : Scaled51
  val.Add %a, %b -> fits ^Fits, over ^Over
^Fits(%s: Scaled51):
  %unscale = val.Unscale %s : O
  cf.Goto ^Finish(%unscale)
^Over(%w: I64):
  obj.Box %w -> ok ^Finish, cold err ^Failed
^Failed(%e: Err):
  cf.Raise py.F.Kept, %e
^Finish(%z: O):
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.F.Done
  cf.Exit next
}

arm py.F.Slot inline
  effects(reads, writes(*), allocates, releases on (dst))
  feedback(read(entry.descr))
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_obj = val.IsObj %v : Bool
  cf.Check %is_obj
  %o = val.AsObj %v : Obj
  obj.SlotRecipe fb -> hit ^Check, cold absent ^Miss
^Check(%r: Recipe<Binary>):
  %version = val.Version %o, %r : Bool
  cf.Check %version
  %valid = val.Valid %o : Bool
  cf.Check %valid
  %item = val.Slot %o, %r : Maybe<B>
  %present = val.Present %item : Bool
  cf.Check %present
  %unwrap = val.Unwrap %item : B
  %z = own.Dup %unwrap : O
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.F.Done
  cf.Exit next
^Miss:
  cf.Miss
}

arm py.F.Generic shared
  effects(runs_python, raises, releases on (dst))
  feedback(read(entry), write(entry), write(handler))
  exits(next, again, raise, redirect)
{
^entry:
  val.Adapt fb, x, y -> run ^Run, cold changed ^Retry
^Retry(%t: Ticket<Binary>):
  cf.Exit again(%t)
^Run:
  %l = frame.Use x : B
  val.CallAt %l -> ok ^Result, cold err ^Failed, cold redirected ^Moved
^Result(%z: O):
  frame.Publish {dst = %z} retire [spent y, spent x, old dst] at py.F.Done
  cf.Exit next
^Failed(%e: Err):
  %saved = val.RetireFailed [y, x], %e : Err
  cf.Raise py.F.Gone, %saved
^Moved(%route: Route):
  %now = val.RetireGone %route : Route
  cf.Exit redirect(%now)
}

family py.H(x: Src, y: Src, fb: Fb<Binary>)
  exits(branch, raise, enter);

point py.H.Kept(current, site, pending) keep(x, y) spent() defs();

point py.H.Back(caller, next_head, clear) keep() spent(y, x) defs();

arm py.H.Cont split
  effects(reads, raises, releases)
  feedback()
  exits(branch, raise)
{
^entry:
  obj.Finish %fb -> done ^Done, cold err ^Failed
^Done(%h: Head):
  cf.Exit branch(%h)
^Failed(%e: Err):
  cf.Raise py.H.Kept, %e
}

arm py.H.Enter split
  effects(runs_python, allocates, raises, writes, releases, switches_frame)
  feedback()
  exits(enter, raise)
{
^entry:
  obj.NewFrame -> ok ^Go, cold err ^Failed
^Failed(%e: Err):
  cf.Raise py.H.Kept, %e
^Go(%f: NewFrame):
  frame.Publish {} retire [spent y, spent x] at py.H.Back
  frame.Enter %f resume py.H.Back
}

family py.Two(p: Dst, q: Dst, x: Src)
  exits(next);

point py.Two.Done(current, next_head, clear) keep() spent(x) defs(p, q);

arm py.Two.Both inline
  effects(writes(*), releases on (p, q))
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %o = own.Dup %v : O
  %o2 = own.Dup %v : O
  frame.Publish {p = %o, q = %o2} retire [spent x, old p, old q] at py.Two.Done
  cf.Exit next
}

extern obj.Reenter()
  -> Unit
  effects(runs_python)
  pending;
"""

VERIFY_CASES = [
    ('miss after dup',
     '  %present = val.Present %item : Bool\n  cf.Check %present\n  %unwrap = val.Unwrap %item : B\n  %z = own.Dup %unwrap : O\n',
     '  %unwrap = val.Unwrap %item : B\n  %z = own.Dup %unwrap : O\n  %present = val.Present %item : Bool\n  cf.Check %present\n', [
         (305, 3, 'F.Slot', 'facts: unwrap(item) requires val.Present(item), which no dominating fact proves'),
         (308, 3, 'F.Slot', 'restart: cf.Check present follows own.Dup unwrap at base.rop:306: the word cannot restart'),
     ]),
    ('interior across runs_python',
     '  %l = frame.Use x : B\n  val.CallAt %l -> ok ^Result',
     '  %xv = frame.Use x : B\n  %w = val.Peek %xv : B\n  obj.Op3 %w, %w -> ok ^Result', [
         (327, 3, 'F.Generic', 'borrow: w (heap interior by val.Peek(...) at base.rop:326) crosses obj.Op3 (runs_python), which can invalidate it; pass an owner'),
     ]),
    ('partial span',
     '  obj.DropAll %part : Unit\n',
     '', [
         (224, 3, 'val.FillOrRaise', 'ownership: cf.Exit err leaves part (made by case err of obj.Fill at base.rop:220) unaccounted'),
     ]),
    ('enter before spending',
     '  frame.Publish {} retire [spent y, spent x] at py.H.Back\n  frame.Enter %f resume py.H.Back',
     '  frame.Enter %f resume py.H.Back', [
         (368, 3, 'H.Enter', 'points: exit enter resume H.Back: H.Back lists x in spent, but x is intact'),
         (368, 3, 'H.Enter', 'points: exit enter resume H.Back: H.Back lists y in spent, but y is intact'),
     ]),
    ('completion target',
     '^Done(%h: Head):\n  cf.Exit branch(%h)',
     '^Done(%h: Head):\n  obj.Reenter : Unit\n  cf.Exit branch(%h)', [
         (353, 3, 'H.Cont', 'effects: obj.Reenter may runs_python, which effects(reads, raises, releases) does not declare'),
         (354, 19, 'H.Cont', 'control: h (control value by case done of obj.Finish at base.rop:351) is used after obj.Reenter (runs_python) at base.rop:353, which can invalidate it'),
     ]),
    ('join extra owner',
     '^Fits(%s: Scaled51):\n  %unscale',
     '^Fits(%s: Scaled51):\n  %k = val.Pin [x, y] : Pin\n  %unscale', [
         (284, 2, 'F.Int', 'ownership: k (made by val.Pin(...) at base.rop:277) is live on the edge from Fits to Finish, which cannot see it: it is never discharged'),
     ]),
    ('join owners',
     '  cf.Check %both\n  %a = val.Scale %l : Scaled51\n  %b = val.Scale %r : Scaled51\n  val.Add %a, %b -> fits ^Fits, over ^Over\n^Fits(%s: Scaled51):\n',
     '  cf.Check %both\n  %k = val.Pin [x, y] : Pin\n  %a = val.Scale %l : Scaled51\n  %b = val.Scale %r : Scaled51\n  val.Add %a, %b -> fits ^Fits, over ^Over\n^Fits(%s: Scaled51):\n  obj.Unpin %k : Unit\n', [
         (284, 3, 'F.Int', 'ownership: cf.Raise leaves k (made by val.Pin(...) at base.rop:273) unaccounted'),
         (285, 2, 'F.Int', 'join: at Finish, k is live from Over but consumed by obj.Unpin at base.rop:278 from Fits: incompatible owners'),
     ]),
    ('guard after action',
     '  %present = val.Present %item : Bool\n',
     '  obj.Alloc : Unit\n  %present = val.Present %item : Bool\n', [
         (307, 3, 'F.Slot', 'restart: cf.Check present follows obj.Alloc at base.rop:305: the word cannot restart'),
     ]),
    ('stale interior',
     '  cf.Check %present\n',
     '  cf.Check %present\n  obj.Scribble : Unit\n', [
         (308, 25, 'F.Slot', 'borrow: item (heap interior by val.Slot(...) at base.rop:304) is used after obj.Scribble (writes) at base.rop:307, which can invalidate it'),
         (309, 17, 'F.Slot', 'borrow: unwrap (heap interior by val.Slot(...) at base.rop:304) is used after obj.Scribble (writes) at base.rop:307, which can invalidate it'),
     ]),
    ('unrelated recipes',
     '^Check(%r: Recipe<Binary>):\n  %version = val.Version %o, %r : Bool\n  cf.Check %version\n  %valid = val.Valid %o : Bool\n  cf.Check %valid\n  %item = val.Slot %o, %r : Maybe<B>',
     '^Check(%r: Recipe<Binary>):\n  %version = val.Version %o, %r : Bool\n  cf.Check %version\n  obj.SlotRecipe fb -> hit ^Other, cold absent ^Miss\n^Other(%r2: Recipe<Binary>):\n  %valid = val.Valid %o : Bool\n  cf.Check %valid\n  %item = val.Slot %o, %r2 : Maybe<B>', [
         (306, 3, 'F.Slot', 'facts: val.Slot requires obj.TypeIs(o, r2), which no dominating fact proves'),
     ]),
    ('duplicate move',
     '  %b = own.Move k : O',
     '  %b = own.Move h : O', [
         (210, 17, 'val.TakeBoth', 'ownership: h is used after the move at base.rop:209 vacated it'),
     ]),
    ('again without ticket',
     '^Retry(%t: Ticket<Binary>):\n  cf.Exit again(%t)',
     '^Retry(%t: Ticket<Binary>):\n  obj.Commit %t : Unit\n  cf.Exit again(%t)', [
         (324, 3, 'F.Generic', 'again: exit again(t) has no fresh ticket: t was consumed by obj.Commit at base.rop:323'),
         (324, 3, 'F.Generic', 'again: exit again follows obj.Commit at base.rop:323: the ticket is not fresh'),
     ]),
    ('token unaccounted',
     '^Failed(%e: Err):\n  cf.Raise py.F.Kept, %e\n^Finish',
     '^Failed(%e: Err):\n  %x_v = frame.Use x : B\n  %extra = own.Dup %x_v : O\n  cf.Raise py.F.Kept, %e\n^Finish', [
         (284, 3, 'F.Int', 'ownership: cf.Raise leaves extra (made by own.Dup x_v at base.rop:283) unaccounted'),
     ]),
    ('point keep',
     '  cf.Raise py.F.Kept, %e\n^Finish',
     '  cf.Raise py.F.Gone, %e\n^Finish', [
         (282, 3, 'F.Int', 'points: raise at F.Gone: F.Gone lists x in spent, but x is intact'),
         (282, 3, 'F.Int', 'points: raise at F.Gone: F.Gone lists y in spent, but y is intact'),
     ]),
    ('undeclared effect',
     '  effects(writes(*), allocates, raises, releases on (dst))\n  feedback()\n  exits(next, miss, raise)',
     '  effects(writes(*), raises, releases on (dst))\n  feedback()\n  exits(next, miss, raise)', [
         (280, 3, 'F.Int', 'effects: obj.Box may allocates, which effects(writes(*), raises, releases on (dst)) does not declare'),
     ]),
    ('requires unproven',
     '  %both = val.Both %l, %r : Bool\n  cf.Check %both\n  %a = val.Scale %l : Scaled51\n',
     '  %a = val.Scale %l : Scaled51\n  %both = val.Both %l, %r : Bool\n  cf.Check %both\n', [
         (271, 3, 'F.Int', 'facts: val.Scale requires val.IsInlineInt(l), which no dominating fact proves'),
     ]),
    ('two outputs one owner',
     '{p = %o, q = %o2}',
     '{p = %o, q = %o}', [
         (386, 26, 'Two.Both', 'publish: p and q both take o: two outputs need two owners'),
         (387, 3, 'Two.Both', 'ownership: cf.Exit next leaves o2 (made by own.Dup v at base.rop:385) unaccounted'),
     ]),
    ('old missing',
     'old p, old q]',
     'old p]', [
         (386, 3, 'Two.Both', 'publish: q is bound but its displaced owner is not retired: add old(q)'),
     ]),
    ('old twice',
     'old p, old q]',
     'old p, old q, old q]', [
         (386, 66, 'Two.Both', 'publish: old(q) is retired twice: one home has one displaced owner'),
     ]),
    ('use after spent',
     'at py.Two.Done\n',
     'at py.Two.Done\n  %w = frame.Use x : B\n', [
         (387, 18, 'Two.Both', 'ownership: x is used after it was spent by frame.Publish at py.Two.Done at base.rop:386'),
     ]),
    ('spent twice',
     'retire [spent x, old p',
     'retire [spent x, spent x, old p', [
         (386, 52, 'Two.Both', 'publish: spent(x) is retired twice: a repeated operand makes one claim on its temporary'),
     ]),
    ('again not fresh',
     '^Retry(%t: Ticket<Binary>):\n  cf.Exit again(%t)',
     '^Retry(%t: Ticket<Binary>):\n  obj.Scribble : Unit\n  cf.Exit again(%t)', [
         (324, 3, 'F.Generic', 'again: exit again follows obj.Scribble at base.rop:323: the ticket is not fresh'),
     ]),
    ('feedback undeclared',
     '  feedback(read(entry.descr))\n  exits(next, miss)',
     '  feedback()\n  exits(next, miss)', [
         (298, 3, 'F.Slot', 'feedback: obj.SlotRecipe may read entry.descr, which feedback() does not declare'),
     ]),
    ('family exits',
     'exits(branch, raise, enter);',
     'exits(branch, raise, enter) generic(Cont);', [
         (359, 3, 'H.Enter', 'family: exits enter of H.Enter are not exits of the generic arm H.Cont'),
     ]),
    ('acquire twice',
     '  %o = own.Dup %v : O\n  %o2 = own.Dup %v : O',
     '  %o = own.Take x : O\n  %o2 = own.Take x : O', [
         (385, 3, 'Two.Both', 'ownership: own.Take x: x was already acquired at base.rop:384; a dying source has one owner'),
     ]),
    ('borrowed consumed',
     '^entry:\n  cf.Exit done\n}',
     '^entry:\n  obj.Unpin %a : Unit\n  cf.Exit done\n}', [
         (235, 3, 'val.KeepPin', 'ownership: obj.Unpin: a is borrowed from the caller (borrows); the macro cannot consume it'),
     ]),
    ('macro ensures',
     'macro val.TakeBoth(h: InOut<O>, k: InOut<O>)\n  cases(ok(%a: O, %b: O))\n  effects(writes(*))\n  feedback()\n',
     'macro val.TakeBoth(h: InOut<O>, k: InOut<O>)\n  cases(ok(%a: O, %b: O))\n  effects(writes(*))\n  feedback()\n  ensures(ok.val.IsInlineInt(a))\n', [
         (212, 3, 'val.TakeBoth', 'facts: cf.Exit ok ensures val.IsInlineInt(a), which no dominating fact proves'),
     ]),
    ('heap kill',
     '  cf.Check %valid\n  %item',
     '  cf.Check %valid\n  obj.Scribble : Unit\n  %item', [
         (305, 3, 'F.Slot', 'facts: val.Slot requires obj.TypeIs(o, r), which no dominating fact proves'),
         (305, 3, 'F.Slot', 'facts: val.Slot requires obj.HasValues(o), which no dominating fact proves'),
         (305, 21, 'F.Slot', 'borrow: o (heap interior by val.AsObj(...) at base.rop:297) is used after obj.Scribble (writes) at base.rop:304, which can invalidate it'),
         (307, 3, 'F.Slot', 'restart: cf.Check present follows obj.Scribble at base.rop:304: the word cannot restart'),
     ]),
    ('join facts',
     'ensures(next.obj.IsExact(dst, int))',
     'ensures(next.val.IsInlineInt(dst))', [
         (285, 3, 'F.Int', 'facts: cf.Exit next ensures val.IsInlineInt(dst), which no dominating fact proves'),
     ]),
    ('acquired at a point',
     '^entry:\n  obj.Finish %fb',
     '^entry:\n  %k = own.Take x : O\n  obj.Finish %fb', [
         (351, 3, 'H.Cont', 'effects: own.Take x may writes Frame.slots, which effects(reads, raises, releases) does not declare'),
         (354, 3, 'H.Cont', 'points: cf.Exit branch: x is acquired by own.Take x at base.rop:351, but no publish names a point for it'),
         (354, 3, 'H.Cont', 'ownership: cf.Exit branch leaves k (made by own.Take x at base.rop:351) unaccounted'),
         (356, 3, 'H.Cont', 'points: raise at H.Kept: x is acquired by own.Take x at base.rop:351 with k outstanding; a point carries no owner, so discharge it first'),
         (356, 3, 'H.Cont', 'ownership: cf.Raise leaves k (made by own.Take x at base.rop:351) unaccounted'),
     ]),
    ('loop reentry',
     '    %j = arith.Add %i, 1 : Size',
     '    obj.CloseOne : Unit', [
         (257, 5, 'val.WalkAll', 'each: obj.CloseOne in a cf.Each body: releases; a loop body does not reenter'),
         (257, 5, 'val.WalkAll', 'effects: obj.CloseOne may releases (a release that may drain the finalizer queue), which effects() does not declare'),
     ]),
    ('spends undeclared',
     '  feedback()\n  spends(s)\n{\n^entry:\n  %r = val.RetireFailed',
     '  feedback()\n{\n^entry:\n  %r = val.RetireFailed', [
         (245, 3, 'val.RetireAll', 'ownership: cf.Exit result: s is spent by val.RetireFailed at base.rop:244, which spends() does not declare'),
     ]),
    # The home may hold another value after reentry: a read after it has
    # none of the facts of the read before (VERIFY_ACCEPTED)
    ('reentry identity',
     '  cf.Check %both\n  %a = val.Scale %l : Scaled51',
     '  cf.Check %both\n  obj.Reenter : Unit\n  %x_v = frame.Use x : B\n  %a = val.Scale %x_v : Scaled51', [
         (273, 3, 'F.Int', 'effects: obj.Reenter may runs_python, which effects(writes(*), allocates, raises, releases on (dst)) does not declare'),
         (275, 3, 'F.Int', 'facts: val.Scale requires val.IsInlineInt(x_v), which no dominating fact proves'),
     ]),
    ('publish releases',
     'arm py.Two.Both inline\n  effects(writes(*), releases on (p, q))',
     'arm py.Two.Both inline\n  effects(writes(*))', [
         (386, 3, 'Two.Both', 'effects: frame.Publish at py.Two.Done (spent(x)) may releases (a release that may drain the finalizer queue), which effects(writes(*)) does not declare'),
         (386, 52, 'Two.Both', "effects: frame.Publish at py.Two.Done: old(p) releases the binding p displaces when it names a local's home, which may run Python: declare releases on (p)"),
         (386, 59, 'Two.Both', "effects: frame.Publish at py.Two.Done: old(q) releases the binding q displaces when it names a local's home, which may run Python: declare releases on (q)"),
     ]),
    ('publish point',
     'point py.Two.Done(current, next_head, clear) keep() spent(x) defs(p, q)',
     'point py.Two.Done(current, next_head, clear) keep(x) spent() defs(p)', [
         (386, 3, 'Two.Both', 'points: frame.Publish at py.Two.Done: Two.Done does not list q in defs, but q is defined by frame.Publish at py.Two.Done at base.rop:386'),
         (386, 3, 'Two.Both', 'points: frame.Publish at py.Two.Done: Two.Done lists x in keep, but x is spent by frame.Publish at py.Two.Done at base.rop:386'),
     ]),
    ('arm requires',
     '  exits(next, miss, raise)\n  ensures(next.obj.IsExact(dst, int))',
     '  exits(next, miss, raise)\n  requires(val.Present(fb))\n  ensures(next.obj.IsExact(dst, int))', [
         (266, 12, 'F.Int', "facts: arm requires val.Present(fb), which nothing before the arm's dispatch establishes"),
     ]),
    ('entry undeclared',
     '^Chosen:\n  %c = fb.Candidate py.F.Int : Candidate<Binary>\n',
     '^Chosen:\n  obj.SlotRecipe %f -> hit ^Hit, absent ^Run\n^Hit(%r: Recipe<Binary>):\n  %c = fb.Candidate py.F.Slot, %r : Candidate<Binary>\n', [
         (197, 3, 'val.Adapt', 'entry: candidate(F.Slot, r): F.Slot is installed with a recipe but declares no entry(...)'),
     ]),
    ('spends unmet',
     '  %r = val.RetireFailed s, %e : Err\n  cf.Exit %r',
     '  obj.CloseOne : Unit\n  cf.Exit %e', [
         (246, 3, 'val.RetireAll', 'ownership: cf.Exit result: spends(s) is declared, but s is intact'),
     ]),
    ('undeclared cold edge',
     '  obj.Box %w -> ok ^Finish, cold err ^Failed',
     '  obj.Box %w -> ok ^Finish, err ^Failed', [
         (280, 29, 'F.Int', 'speculation: edge err of obj.Box leads only to cold exits (raise); declare it cold'),
     ]),
    ('init of an object that others see',
     '    %j = arith.Add %i, 1 : Size',
     '    %t = obj.TypeObject tuple : Obj<Type>\n'
     '    %v = obj.LoadField %t, Type.version : U32\n'
     '    obj.InitField %t, Type.version, %v', [
         (258, 5, 'val.WalkAll', 'effects: obj.LoadField t, Type.version may reads Type.version, which effects() does not declare'),
         (259, 5, 'val.WalkAll', 'allocation: obj.InitField t, Type.version, v: t is not an unescaped allocation'),
     ]),
]

# Variants of VERIFY_BASE the checker accepts: (name, old, new)
VERIFY_ACCEPTED = [
    # A write to a waiting frame's local parks the old owner, so a value
    # read from a home stays alive across reentry, with its facts
    ('home borrow across runs_python',
     '  %l = frame.Use x : B\n  val.CallAt %l -> ok ^Result',
     '  %w = frame.Use x : B\n  obj.Op3 %w, %w -> ok ^Result'),
    ('reentry keeps the value read',
     '  cf.Check %both\n  %a = val.Scale %l : Scaled51',
     '  cf.Check %both\n  obj.CloseOne : Unit\n  %a = val.Scale %l : Scaled51'),
]


# Standalone definitions, each refused by one rule of the language freeze or
# one hole the review unit (RV) confirmed; the name says which.  Each runs
# through rop_check, then rop_verify when rop_check accepts it.
LANGUAGE_CASES = [
    ('h01 block parameter home', """\
extern val.TestInt(%v: B)
  -> Bool
  effects()
  test(val.IsInlineInt(v))
  pending;

extern val.Scaled(%v: B)
  -> Scaled51
  effects()
  requires(val.IsInlineInt(v))
  pending;

extern obj.Reenter()
  -> Unit
  effects(runs_python)
  pending;

family py.F(x: Src)
  exits(next, miss);

arm py.F.Bad split
  effects(runs_python)
  feedback()
  exits(next, miss)
{
^entry:
  cf.Goto ^Body(x)
^Body(h: Src):
  %h_v = frame.Use %h : B
  %test_int = val.TestInt %h_v : Bool
  cf.Check %test_int
  obj.Reenter : Unit
  %h_v1 = frame.Use %h : B
  %s = val.Scaled %h_v1 : Scaled51
  cf.Exit next
}
""", [
        (28, 7, 'F.Bad', 'block parameter h: Src is a home; a block takes values'),
    ]),
    ('h02 unwrap moves the token', """\
extern obj.IsPresent(%m: Maybe<O>)
  -> Bool
  effects()
  borrows(m)
  test(val.Present(m))
  pending;

extern obj.Drop(%o: O)
  -> Unit
  effects(releases)
  pending;

extern obj.DropMaybe(%o: Maybe<O>)
  -> Unit
  effects(releases)
  pending;

macro val.Bad(%m: Maybe<O>)
  cases(done())
  effects(releases)
  feedback()
{
^entry:
  %is_present = obj.IsPresent %m : Bool
  cf.Branch %is_present -> ^Yes, ^No
^Yes:
  %o = val.Unwrap %m : O
  obj.Drop %o : Unit
  obj.DropMaybe %m : Unit
  cf.Exit done
^No:
  obj.DropMaybe %m : Unit
  cf.Exit done
}
""", [
        (29, 3, 'val.Bad', 'ownership: obj.DropMaybe: m was already consumed by unwrap(m) at t.rop:27'),
    ]),
    ('h03 each consumes an owner made before it', """\
extern obj.Drop(%o: O)
  -> Unit
  effects(releases(nodrain))
  pending;

macro val.Bad(%o: O)
  cases(done())
  effects(releases(nodrain))
  feedback()
{
^entry:
  cf.Each %i = 0 to 4 {
    obj.Drop %o : Unit
  }
  cf.Exit done
}
""", [
        (12, 3, 'val.Bad', 'each: cf.Each %i: o, made before the loop, is consumed by obj.Drop at t.rop:13, once per iteration'),
    ]),
    ('h03 each body drains', """\
extern obj.Drop(%o: O)
  -> Unit
  effects(releases)
  pending;

macro val.Bad(%v: B)
  cases(done())
  effects(releases)
  feedback()
{
^entry:
  cf.Each %i = 0 to 4 {
    %d = own.Dup %v : O
    obj.Drop %d : Unit
  }
  cf.Exit done
}
""", [
        (14, 5, 'val.Bad', 'each: obj.Drop in a cf.Each body: releases; a loop body does not reenter'),
    ]),
    # Rule 1: a release that may drain the finalizer queue is a reentry for
    # what follows it.  frame.Deliver's old order read the return head
    # before the close of the slot's old value, whose finalizer may move it.
    ('a head dies at a draining close', """\
macro frame.StaleDeliver(%c: Frame, %v: O)
  -> Head
  effects(reads(Frame.return_slot, Frame.return_pc), writes(Frame.slots), releases)
  feedback()
{
^entry:
  %head = obj.LoadField %c, Frame.return_pc : Head
  %slot = obj.LoadField %c, Frame.return_slot : U16
  %old = obj.StoreField %c, Frame.slots[%slot], %v : O
  own.Close %old
  cf.Exit %head
}
""", [
        (11, 12, 'frame.StaleDeliver', 'control: head (control value by obj.LoadField c, Frame.return_pc at t.rop:7) is used after own.Close old (releases, which may drain) at t.rop:10, which can invalidate it'),
    ]),
    ('a draining close is not releases(nodrain)', """\
macro frame.QuietDeliver(%c: Frame, %v: O)
  -> Head
  effects(reads(Frame.return_slot, Frame.return_pc), writes(Frame.slots), releases(nodrain))
  feedback()
{
^entry:
  %slot = obj.LoadField %c, Frame.return_slot : U16
  %old = obj.StoreField %c, Frame.slots[%slot], %v : O
  own.Close %old
  %head = obj.LoadField %c, Frame.return_pc : Head
  cf.Exit %head
}
""", [
        (9, 3, 'frame.QuietDeliver', 'effects: own.Close old may releases (a release that may drain the finalizer queue), which effects(reads(Frame.return_slot, Frame.return_pc), writes(Frame.slots), releases(nodrain)) does not declare'),
    ]),
    # A move out of a home writes the frame's slots, and no other field
    ('a move out of a home writes Frame.slots', """\
macro val.TakeOne(x: Src)
  -> O
  effects(writes(Tuple.size))
  feedback()
{
^entry:
  %k = own.Take x : O
  cf.Exit %k
}

macro val.TakeSlot(x: Src)
  -> O
  effects(writes(Frame.slots))
  feedback()
{
^entry:
  %k = own.Take x : O
  cf.Exit %k
}
""", [
        (7, 3, 'val.TakeOne', 'effects: own.Take x may writes Frame.slots, which effects(writes(Tuple.size)) does not declare'),
    ]),
    ('releases(nodrain) beside runs_python', """\
extern obj.CallAndDrop(%o: O)
  -> Unit
  effects(runs_python, releases(nodrain))
  pending;
""", [
        (3, 24, 'obj.CallAndDrop', 'releases(nodrain) beside runs_python: a row that runs Python drains the finalizer queue'),
    ]),
    ('releases(nodrain) on a binding', """\
family py.Q(dst: Dst)
  exits(next);

point py.Q.Done(current, next_head, clear) keep() spent() defs(dst);

arm py.Q.Store inline
  effects(writes(*), releases(nodrain) on (dst))
  feedback()
  exits(next)
{
^entry:
  frame.Publish {dst = null} retire [old dst] at py.Q.Done
  cf.Exit next
}
""", [
        (7, 22, 'Q.Store', "releases(nodrain) on (dst): the release of a local's binding may drain"),
    ]),
    ('h03 each body owner left live', """\
macro val.Bad(%v: B)
  cases(done())
  effects()
  feedback()
{
^entry:
  cf.Each %i = 0 to 4 {
    %d = own.Dup %v : O
  }
  cf.Exit done
}
""", [
        (7, 3, 'val.Bad', 'each: cf.Each %i: d (made by own.Dup v at t.rop:8) is live at the end of the iteration'),
    ]),
    ('h03 each body runs Python', """\
extern obj.CallOut(%v: B)
  -> Unit
  effects(runs_python)
  pending;

macro val.Bad(%v: B)
  cases(done())
  effects(runs_python)
  feedback()
{
^entry:
  cf.Each %i = 0 to 4 {
    obj.CallOut %v : Unit
  }
  cf.Exit done
}
""", [
        (13, 5, 'val.Bad', 'each: obj.CallOut in a cf.Each body: runs_python; a loop body does not reenter'),
    ]),
    ('h03 each bound from a mutable field', """\
macro val.Bad(%l: Obj<List>)
  cases(done())
  effects(reads(List.size))
  feedback()
{
^entry:
  %n = obj.LoadField %l, List.size : Size
  cf.Each %i = 0 to %n {
    %j = arith.Add %i, 1 : Size
  }
  cf.Exit done
}
""", [
        (8, 3, 'val.Bad', 'each: cf.Each %i = 0 to n: the bound is List.size, a atomic field; it is read from an init field, a feedback field or an immediate'),
    ]),
    ('h04 completion at redirect', """\
extern own.RetireSources(s: Src)
  -> Unit
  effects(writes(*), releases)
  spends(s)
  pending;

extern obj.FrameMoved(%f: Frame)
  cases(running(), redirected(%r: Route))
  effects(reads)
  pending;

family py.F(x: Src)
  exits(next, redirect);

arm py.F.Bad split
  effects(reads, writes(*), releases)
  feedback()
  exits(next, redirect)
{
^entry:
  own.RetireSources x : Unit
  obj.FrameMoved %frame -> running ^Next, cold redirected ^Gone
^Next:
  cf.Exit next
^Gone(%r: Route):
  cf.Exit redirect(%r)
}
""", [
        (24, 3, 'F.Bad', 'points: cf.Exit next: x is spent by own.RetireSources at t.rop:21, but no publish names a point for it'),
        (26, 3, 'F.Bad', 'points: cf.Exit redirect: x is spent by own.RetireSources at t.rop:21, but no publish names a point for it'),
    ]),
    ('h05 span of borrows', """\
extern obj.CallAll(%s: Span<B>)
  -> Unit
  effects(runs_python)
  pending;

extern obj.CallOne(%b: B)
  -> Unit
  effects(runs_python, switches_frame)
  pending;

family py.F(x: Src)
  exits(next);

arm py.F.Bad split
  effects(runs_python)
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  obj.CallAll [%v] : Unit
  cf.Exit next
}

arm py.F.Refused split
  effects(runs_python, switches_frame)
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  obj.CallOne %v : Unit
  cf.Exit next
}
""", [
        (32, 3, 'F.Refused', 'borrow: v (read from home by use(x) at t.rop:31) crosses obj.CallOne (switches_frame), which can invalidate it; pass an owner'),
    ]),
    ('h06 feedback write writes', """\
extern obj.Note(%f: Fb<Binary>)
  -> Unit
  effects(reads)
  feedback(write(entry))
  pending;

extern val.TestInt(%v: B)
  -> Bool
  effects()
  test(val.IsInlineInt(v))
  pending;

family py.F(x: Src, fb: Fb<Binary>)
  exits(next, miss);

arm py.F.Bad split
  effects(reads)
  feedback(write(entry))
  exits(next, miss)
{
^entry:
  obj.Note fb : Unit
  %x_v = frame.Use x : B
  %test_int = val.TestInt %x_v : Bool
  cf.Check %test_int
  cf.Exit next
}
""", [
        (3, 3, 'obj.Note', 'a feedback write writes memory: declare writes'),
        (17, 3, 'F.Bad', 'a feedback write writes memory: declare writes'),
    ]),
    ('h08 acquire writes', """\
family py.F(x: Src)
  exits(exit);

arm py.F.Bad split
  effects()
  feedback()
  exits(exit)
{
^entry:
  %z = own.Take x : O
  cf.Exit exit(%z)
}
""", [
        (10, 3, 'F.Bad', 'effects: own.Take x may writes Frame.slots, which effects() does not declare'),
    ]),
    ('h10 feedback through a block parameter', """\
extern obj.Write(%f: Fb<Binary>)
  -> Unit
  effects(writes(*))
  feedback(write(entry))
  pending;

family py.F(fb: Fb<Binary>)
  exits(next);

arm py.F.Bad shared
  effects(writes(*))
  feedback()
  exits(next)
{
^entry:
  cf.Goto ^Body(fb)
^Body(%f: Fb<Binary>):
  obj.Write %f : Unit
  cf.Exit next
}
""", [
        (18, 3, 'F.Bad', 'feedback: obj.Write may write entry, which feedback() does not declare'),
    ]),
    ('lead1 one owner twice in a span', """\
extern obj.Drop(%s: Span<O>)
  -> Unit
  effects(releases)
  pending;

macro val.Bad(%o: O)
  cases(done())
  effects(releases)
  feedback()
{
^entry:
  obj.Drop [%o, %o] : Unit
  cf.Exit done
}
""", [
        (12, 18, 'val.Bad', 'ownership: [...] at t.rop:12: o was already consumed by [...] at t.rop:12 at t.rop:12'),
    ]),
    ('lead2 a let is bound to an operation',
     """\
extern obj.Write(%f: Fb<Binary>)
  -> Unit
  effects(writes(*))
  feedback(write(entry))
  pending;

family py.F(fb: Fb<Binary>)
  exits(next);

arm py.F.Bad shared
  effects(writes(*))
  feedback()
  exits(next)
{
^entry:
  %other = fb : Fb<Binary>
  obj.Write %other : Unit
  cf.Exit next
}
""", [
        (16, 3, 'F.Bad', 'no row, macro or primitive fb'),
    ]),
    ('join needs a fresh checkpoint', """\
extern val.Test(%v: B)
  -> Bool
  effects()
  pending;

family py.F(dst: Dst, x: Src)
  exits(next);

point py.F.A(current, next_head, clear) keep() spent(x) defs(dst);

point py.F.B(current, next_head, clear) keep() spent(x) defs(dst);

arm py.F.Bad inline
  effects(writes(*), releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %o = own.Dup %v : O
  %test = val.Test %v : Bool
  cf.Branch %test -> ^Left(%o), ^Right(%o)
^Left(%a: O):
  frame.Publish {dst = %a} retire [spent x, old dst] at py.F.A
  cf.Goto ^Out
^Right(%b: O):
  frame.Publish {dst = %b} retire [spent x, old dst] at py.F.B
  cf.Goto ^Out
^Out:
  cf.Exit next
}
""", [
        (30, 3, 'F.Bad', 'points: cf.Exit next: the paths into it published different points (F.A, F.B); a joined exit needs a fresh checkpoint on each path'),
    ]),
    ('event row needs instrumented', """\
extern obj.Event(%at: Site)
  cases(ok(), err(%e: Err))
  effects(runs_python, raises)
  requires(instrumented(at))
  pending;

family py.F(x: Src)
  exits(next, raise);

point py.F.Failed(current, site, pending) keep(x) spent() defs();

arm py.F.Bad split
  effects(runs_python, raises)
  feedback()
  exits(next, raise)
{
^entry:
  obj.Event %site -> ok ^Go, cold err ^Failed
^Go:
  cf.Exit next
^Failed(%e: Err):
  cf.Raise py.F.Failed, %e
}
""", [
        (18, 3, 'F.Bad', 'facts: obj.Event requires instrumented(site), which no dominating fact proves'),
    ]),
    ('row takes no destination', """\
extern obj.Put(d: Dst, %v: O)
  -> Unit
  effects(writes(*))
  pending;

macro val.M(d: Span<Dst>)
  -> Unit
  effects()
  feedback()
  pending;
""", [
        (1, 16, 'obj.Put', 'parameter d:Dst: a row cannot write a home; return the value and publish it'),
        (6, 13, 'val.M', 'parameter d:Span<Dst>: a row cannot write a home; return the value and publish it'),
    ]),
    ('old of a local runs python', """\
extern own.RetireFailedOperand(%fr: Frame, x: Local)
  cases(ok(%old: O), err(%e: Err))
  effects(reads, writes(*), raises)
  spends(x)
  pending;

family py.F(local: Local)
  exits(next, raise);

point py.F.Unbound(current, site, pending) keep() spent(local) defs();

point py.F.Done(current, next_head, clear) keep() spent(local) defs(local);

arm py.F.Bad shared
  effects(reads, writes(*), raises, releases)
  feedback()
  exits(next, raise)
{
^entry:
  own.RetireFailedOperand %frame, local -> ok ^Done, cold err ^Failed
^Failed(%e: Err):
  cf.Raise py.F.Unbound, %e
^Done(%old: O):
  frame.Publish {local = null} retire [old local, owned %old] at py.F.Done
  cf.Exit next
}
""", [
        (24, 40, 'F.Bad', "effects: frame.Publish at py.F.Done (old(local) closes a local's binding) may runs_python, which effects(reads, writes(*), raises, releases) does not declare"),
    ]),
    ('vector binding operands', """\
family py.F(dsts: Span<Dst>, srcs: Span<Src>, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep() spent(srcs) defs(dsts);

arm py.F.Bad shared
  effects(writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  frame.Publish {dsts[] = x[]} retire [old dsts] at py.F.Done
  cf.Exit next
}
""", [
        (12, 27, 'F.Bad', 'frame.Publish {dsts[] = x[]}: x is not a Span<Src> operand'),
        (12, 40, 'F.Bad', 'old(dsts): a vector binding writes vacant destinations; it displaces no owner'),
    ]),
    ('generic clause', """\
family py.F(x: Src)
  exits(next, miss) generic(Fast);

family py.G(x: Src)
  exits(next, miss) generic(Absent);

arm py.F.Fast inline
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  cf.Exit next
}

arm py.G.Fast inline
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  cf.Exit next
}
""", [
        (1, 1, 'F', 'generic(Fast): F.Fast is inline; the generic arm is shared, or split when it leaves the frame'),
        (1, 1, 'F', 'generic(Fast): F.Fast misses; the generic arm is where a miss restarts'),
        (4, 1, 'G', 'generic(Absent): no arm G.Absent'),
        (8, 3, 'F.Fast', 'declared exit miss is not reached'),
        (17, 3, 'G.Fast', 'declared exit miss is not reached'),
    ]),
    ('select gives its fact', """\
extern val.Peek(%v: B)
  -> B
  effects()
  requires(val.Present(v))
  pending;

family py.F(dst: Dst, local: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep() spent(local) defs(dst);

arm py.F.Read inline
  effects()
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use local : B
  %w = val.Peek %v : B
  cf.Exit next
}
""", [
        (19, 3, 'F.Read', 'facts: val.Peek requires val.Present(v), which no dominating fact proves'),
    ]),
    ('optional operand', """\
extern own.RetireSources(s: Src)
  -> Unit
  effects(writes(*), releases)
  spends(s)
  pending;

extern own.RetireFailedCall(x: Maybe<Src>)
  -> Bool
  effects(reads)
  test(val.Present(x))
  pending;

family py.F(x: Maybe<Src>)
  exits(next);

point py.F.Done(current, next_head, clear) keep() spent(x) defs();

arm py.F.Bad shared
  effects(writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %o = own.Take x : O
  own.RetireSources x : Unit
  frame.Publish {} retire [owned %o] at py.F.Done
  cf.Exit next
}
""", [
        (24, 3, 'F.Bad', 'facts: frame.Use(x) reads the optional operand x: it requires val.Present(x), which no dominating fact proves'),
        (25, 3, 'F.Bad', 'facts: own.Take(x) reads the optional operand x: it requires val.Present(x), which no dominating fact proves'),
        (26, 3, 'F.Bad', 'facts: own.RetireSources reads the optional operand x: it requires val.Present(x), which no dominating fact proves'),
    ]),
    ('owners binding values', """\
extern obj.Split(%v: B)
  -> Span<O>
  effects()
  pending;

family py.F(dsts: Span<Dst>, srcs: Span<Src>, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep(x) spent(srcs) defs(dsts);

arm py.F.Bad shared
  effects(allocates, writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %x_v = frame.Use x : B
  %o = own.Dup %x_v : O
  frame.Publish {dsts[] = srcs[], dsts[] = %o} retire [owned %o] at py.F.Done
  cf.Exit next
}
""", [
        (19, 35, 'F.Bad', 'frame.Publish binds dsts twice'),
        (19, 45, 'F.Bad', 'frame.Publish {dsts[] = o}: o is O, expected Span<O>'),
    ]),
    ('count of a span', """\
family py.F(dsts: Span<Dst>, x: Src)
  exits(next);

arm py.F.Bad inline
  effects()
  feedback()
  exits(next)
{
^entry:
  %n = val.Count x : Size
  %m = val.Count dsts, x : Size
  cf.Exit next
}
""", [
        (10, 3, 'F.Bad', 'count(x): Src is not a Span'),
        (11, 3, 'F.Bad', 'count takes one argument'),
    ]),
    ('owners binding retires', """\
extern obj.Split(%v: B)
  -> Span<O>
  effects()
  pending;

family py.F(dsts: Span<Dst>, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep(x) spent() defs(dsts);

arm py.F.Unretired shared
  effects(allocates, writes(*))
  feedback()
  exits(next)
{
^entry:
  %x_v = frame.Use x : B
  %v = obj.Split %x_v : Span<O>
  frame.Publish {dsts[] = %v} retire [] at py.F.Done
  cf.Exit next
}

arm py.F.Undeclared shared
  effects(allocates, writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %x_v = frame.Use x : B
  %v = obj.Split %x_v : Span<O>
  %n = val.Count dsts : Size
  frame.Publish {dsts[] = %v} retire [old dsts] at py.F.Done
  cf.Exit next
}
""", [
        (19, 3, 'F.Unretired', 'publish: dsts is bound but its displaced owner is not retired: add old(dsts)'),
        (32, 39, 'F.Undeclared', "effects: frame.Publish at py.F.Done: old(dsts) releases the binding dsts displaces when it names a local's home, which may run Python: declare releases on (dsts)"),
    ]),
    ('presence of no optional operand', """\
family py.G(x: Src)
  exits(next);

arm py.G.Bad inline select(present)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}

arm py.G.Vacant inline select(absent)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""", [
        (4, 1, 'G.Bad', "select names an optional operand's presence, but G has no Maybe<Src> operand"),
        (13, 1, 'G.Vacant', "select names an optional operand's presence, but G has no Maybe<Src> operand"),
    ]),

]


def language_diagnostics(src: str) -> list[tuple[int, int, str, str]]:
    program = rop_check.check([rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS])
    found = list(program.diagnostics)
    if not found:
        found = rop_verify.verify(program)
    return [(d.span.line, d.span.column, d.definition, d.message) for d in found]


class LanguageTests(unittest.TestCase):
    def test_language_fixtures(self):
        for name, src, expected in LANGUAGE_CASES:
            with self.subTest(name):
                self.assertTrue(expected)
                self.assertEqual(sorted(language_diagnostics(src)), sorted(expected))

    def test_entry_matches_the_classifier_case(self):
        src = VERIFY_BASE.replace("arm py.F.Slot inline\n", "arm py.F.Slot inline entry(hit)\n", 1)
        src = src.replace(
            "^Chosen:\n  %c = fb.Candidate py.F.Int : Candidate<Binary>\n",
            "^Chosen:\n  obj.SlotRecipe %f -> hit ^Hit, absent ^Run\n"
            "^Hit(%r: Recipe<Binary>):\n"
            "  %c = fb.Candidate py.F.Slot, %r : Candidate<Binary>\n", 1)
        self.assertEqual(verify_source(src), [])
        src = src.replace("entry(hit)", "entry(absent)", 1)
        self.assertEqual(verify_source(src), [
            (197, 3, 'val.Adapt', 'entry: candidate(F.Slot, r): F.Slot reads entry(absent), '
             'but the recipe is the payload of case hit')])

    def test_select_grants_its_fact(self):
        src = dict((n, s) for n, s, _ in LANGUAGE_CASES)["select gives its fact"]
        src = src.replace("arm py.F.Read inline\n", "arm py.F.Read inline select(bound)\n")
        src += ("""arm py.F.Checked inline select(checked)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertEqual(language_diagnostics(src), [])

    def test_owners_binding(self):
        src = dict((n, s) for n, s, _ in LANGUAGE_CASES)["owners binding retires"]
        src = src[:src.index("arm py.F.Unretired")] + src[src.index("arm py.F.Undeclared"):]
        src = src.replace("  effects(allocates, writes(*), releases)",
                          "  effects(allocates, writes, releases on (dsts), runs_python)")
        self.assertEqual(language_diagnostics(src), [])

    def test_present_grants_an_optional_operand(self):
        src = dict((n, s) for n, s, _ in LANGUAGE_CASES)["optional operand"]
        selected = src.replace("arm py.F.Bad shared\n", "arm py.F.Bad shared select(present)\n")
        selected += ("""arm py.F.Absent inline select(absent)
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
""")
        self.assertEqual(language_diagnostics(selected), [])
        tested = src.replace(
            "^entry:\n  %v = frame.Use x : B",
            "^entry:\n  %present_src = own.RetireFailedCall x : Bool\n"
            "  cf.Branch %present_src -> ^Yes, ^No\n"
            "^No:\n  cf.Exit next\n^Yes:\n  %v = frame.Use x : B", 1)
        tested = tested.replace("shared\n  effects(writes(*)", "shared\n  effects(reads, writes(*)", 1)
        self.assertEqual(language_diagnostics(tested), [])

    def test_binding_values_are_operands(self):
        # The grammar has no spelling for a binding whose value is a nested
        # operation, or for an operand span bound without [] (the old checker
        # rejected both); the parser refuses them.
        nested = LANGUAGE_BINDING.replace(
            "{dst = %z}",
            "{dst = val.FromIntScaled(val.IntScaled(frame.Use x))}")
        with self.assertRaisesRegex(rop_model.RopError,
                                    "operation val.FromIntScaled where an operand is expected"):
            rop_syntax.parse(nested, "t.rop")
        span = VERIFY_BASE.replace("{p = %o, q = %o2}", "{p[] = x}")
        with self.assertRaisesRegex(rop_model.RopError, "expected '\\['"):
            rop_syntax.parse(span, "t.rop")


# A publish whose binding value is a plain value
LANGUAGE_BINDING = """\
pure extern val.IntScaled(%v: B)
  -> Scaled51
  effects()
  pending;

pure extern val.FromIntScaled(%s: Scaled51)
  -> O
  effects()
  pending;

family py.F(dst: Dst, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep() spent(x) defs(dst);

arm py.F.Bad inline
  effects(writes(*), releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %s = val.IntScaled %v : Scaled51
  %z = val.FromIntScaled %s : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.F.Done
  cf.Exit next
}
"""


# A source acquired from an operand, then a raise: a checkpoint carries no
# owner, so the acquired owner must be discharged before the raise
HELD = """\
family py.H(x: Src, fb: Fb<Binary>)
  exits(next, raise);

point py.H.Held(current, site, pending) keep() spent() defs();

point py.H.Done(current, next_head, clear) keep() spent(x) defs();

extern obj.KeepO(%o: O)
  cases(ok(), err(%e: Err))
  effects(raises, releases)
  pending;

arm py.H.A inline
  effects(writes(*), releases, raises)
  feedback()
  exits(next, raise)
{
^entry:
  %k = own.Take x : O
  obj.Check %fb -> ok ^Ok, cold err ^Failed
^Ok:
  frame.Publish {} retire [spent x, owned %k] at py.H.Done
  cf.Exit next
^Failed(%e: Err):
  cf.Raise py.H.Held, %e
}

extern obj.Check(%f: Fb<Binary>)
  cases(ok(), err(%e: Err))
  effects(raises)
  pending;
"""



# Frame transfers: a call that enters its child and resumes at a point, and
# a return whose arms are selected statically by the kind of frame
TRANSFERS = """\
family py.K(dst: Dst, fn: Src, a: Args, fb: Fb<Call>)
  exits(enter, miss);

point py.K.Returned(caller, next_head, clear) keep() spent(fn, a) defs(dst);

point py.K.Early(current, next_head, clear) keep(fn, a) spent() defs(dst);

extern val.Admits(%v: B)
  -> Bool
  effects()
  pending;

extern call.PushPython(%t: Thread, fn: Src, a: Args)
  -> NewFrame
  effects(writes(*), releases)
  spends(fn, a)
  pending;

arm py.K.Exact split
  effects(runs_python, writes, releases, switches_frame)
  feedback()
  exits(enter, miss)
{
^entry:
  %fn_v = frame.Use fn : B
  %admits = val.Admits %fn_v : Bool
  cf.Check %admits
  %c = call.PushPython %thread, fn, a : NewFrame
  frame.Enter %c resume py.K.Returned
}

family py.R(value: Src)
  exits(return, exit, raise);

point py.R.Delivered(caller, resume_head, clear) keep() spent(value) defs();

point py.R.ConsumerFailed(consumer, saved_origin, pending) keep() spent(value) defs();

extern frame.MarkDeparture()
  -> Unit
  effects(writes(*))
  pending;

extern val.CallerOf(%f: Frame)
  -> Frame
  effects(reads)
  pending;

extern own.RetireFrame(%t: Thread, %d: DeadFrame)
  -> Unit
  effects(releases)
  pending;

extern obj.Deliver(%c: Frame, %v: O)
  -> Head
  effects(writes(*))
  pending;

extern obj.GenReturn(%t: Thread, %v: O)
  cases(return(%f: Frame, %h: Head), raise(%e: Err))
  effects(runs_python, writes, releases, raises, switches_frame)
  c GEN_RETURN as transfer
  evidence(
    review: "r",
    contract: "c");

arm py.R.Ordinary split select(thread_frame)
  effects(runs_python, reads, writes, releases, switches_frame)
  feedback()
  exits(return)
{
^entry:
  %v = own.Take value : O
  %caller = val.CallerOf %frame : Frame
  %d = frame.Depart %thread, %frame : DeadFrame
  own.RetireFrame %thread, %d : Unit
  %h = obj.Deliver %caller, %v : Head
  frame.Publish {} retire [] at py.R.Delivered
  cf.Exit return(%caller, %h)
}

arm py.R.Generator split select(generator_frame)
  effects(runs_python, writes, releases, raises, switches_frame)
  feedback()
  exits(return, raise)
{
^entry:
  frame.MarkDeparture : Unit
  %v = own.Take value : O
  obj.GenReturn %thread, %v -> return ^Returned, raise ^Failed
^Returned(%f: Frame, %h: Head):
  cf.Exit return(%f, %h)
^Failed(%e: Err):
  cf.Raise py.R.ConsumerFailed, %e
}

arm py.R.External split select(entry_frame)
  effects(writes(*))
  feedback()
  exits(exit)
{
^entry:
  %v = own.Take value : O
  cf.Exit exit(%v)
}
"""

TRANSFER_CASES = [
    ('resume point role',
     'point py.K.Returned(caller, next_head,',
     'point py.K.Returned(current, next_head,', [
         (29, 3, 'K.Exact', 'resume K.Returned: the point is (current, next_head); a resume point is (caller, next_head)'),
     ]),
    ('resume two definitions',
     'family py.K(dst: Dst, fn: Src, a: Args, fb: Fb<Call>)\n  exits(enter, miss);\n\npoint py.K.Returned(caller, next_head, clear) keep() spent(fn, a) defs(dst)',
     'family py.K(dst: Dst, other: Dst, fn: Src, a: Args, fb: Fb<Call>)\n  exits(enter, miss);\n\npoint py.K.Returned(caller, next_head, clear) keep() spent(fn, a) defs(dst, other)', [
         (29, 3, 'K.Exact', "resume K.Returned: the child's value is one definition, not 2"),
     ]),
    ('enter without resume',
     '  frame.Enter %c resume py.K.Returned',
     '  frame.Enter %c', [
         (29, 3, 'K.Exact', "an arm's exit enter or yield names its resume point (exit enter(c) resume P, exit yield(v) resume P), and no other exit does"),
     ]),
    ('resume on another exit',
     '  cf.Exit exit(%v)',
     '  cf.Exit exit(%v) resume py.K.Returned', [
         (104, 3, 'R.External', "an arm's exit enter or yield names its resume point (exit enter(c) resume P, exit yield(v) resume P), and no other exit does"),
         (104, 3, 'R.External', 'point K.Returned is not a point of R'),
     ]),
    ('select twice in a dimension',
     'arm py.R.External split select(entry_frame)',
     'arm py.R.External split select(entry_frame, thread_frame)', [
         (32, 1, 'R', 'selection (entry_frame) is admitted by 0 arms; exactly one admits it'),
         (97, 1, 'R.External', 'select names two members of dimension frame; one holds'),
     ]),
    ('select gap',
     'arm py.R.External split select(entry_frame)',
     'arm py.R.External split select(generator_frame)', [
         (32, 1, 'R', 'selection (generator_frame) is admitted by 2 arms (R.Generator, R.External); exactly one admits it'),
         (32, 1, 'R', 'selection (entry_frame) is admitted by 0 arms; exactly one admits it'),
     ]),
    ('transfer case that is no exit',
     'cases(return(%f: Frame, %h: Head), raise(%e: Err))',
     'cases(back(%f: Frame, %h: Head), raise(%e: Err))', [
         (60, 9, 'obj.GenReturn', 'case back of a transfer row names the exit its callee performs (one of: jump, branch, return, redirect, exit, raise)'),
         (90, 3, 'R.Generator', 'obj.GenReturn at t.rop:90 has no edge for back'),
         (90, 32, 'R.Generator', 'obj.GenReturn at t.rop:90: obj.GenReturn has no case return (cases: back, raise)'),
     ]),
    ('transfer case payload',
     'cases(return(%f: Frame, %h: Head), raise(%e: Err))',
     'cases(return(%f: Frame), raise(%e: Err))', [
         (60, 9, 'obj.GenReturn', 'case return: cf.Exit return carries (Frame, Head)'),
         (90, 40, 'R.Generator', 'edge return -> Returned takes 2 arguments, not 1 (payload 1 + 0 given)'),
     ]),
    ('transfer edge with a statement',
     '^Returned(%f: Frame, %h: Head):\n  cf.Exit return(%f, %h)',
     '^Returned(%f: Frame, %h: Head):\n  frame.MarkDeparture : Unit\n  cf.Exit return(%f, %h)', [
         (90, 32, 'R.Generator', "obj.GenReturn at t.rop:90: edge return: the callee performs exit return, so Returned is entered by this edge only and is exactly `cf.Exit return(...)` of the case's payload"),
     ]),
    ('transfer edge to another exit',
     ', raise ^Failed\n^Returned(',
     ', raise ^Returned\n^Returned(', [
         (83, 3, 'R.Generator', 'declared exit raise is not reached'),
         (90, 32, 'R.Generator', "obj.GenReturn at t.rop:90: edge return: the callee performs exit return, so Returned is entered by this edge only and is exactly `cf.Exit return(...)` of the case's payload"),
         (90, 50, 'R.Generator', "obj.GenReturn at t.rop:90: edge raise: the callee performs exit raise, so Returned is entered by this edge only and is exactly `cf.Exit raise(...)` of the case's payload"),
         (90, 57, 'R.Generator', 'edge raise -> Returned takes 2 arguments, not 1 (payload 1 + 0 given)'),
         (93, 2, 'R.Generator', 'block Failed is unreachable'),
     ]),
    ('defined before the child returns',
     '  %c = call.PushPython %thread, fn, a : NewFrame\n',
     '  %fn_v2 = frame.Use fn : B\n  %o = own.Dup %fn_v2 : O\n  frame.Publish {dst = %o} retire [old dst] at py.K.Early\n  %c = call.PushPython %thread, fn, a : NewFrame\n', [
         (30, 36, 'K.Exact', "effects: frame.Publish at py.K.Early: old(dst) releases the binding dst displaces when it names a local's home, which may run Python: declare releases on (dst)"),
         (32, 3, 'K.Exact', 'points: exit enter resume K.Returned: dst is defined by frame.Publish at py.K.Early at t.rop:30 before the frame resumes there; the resumption defines it'),
     ]),
    ('spent source missing',
     '  -> NewFrame\n  effects(writes(*), releases)\n  spends(fn, a)',
     '  -> NewFrame\n  effects(writes(*), releases)\n  spends(fn)', [
         (29, 3, 'K.Exact', 'points: exit enter resume K.Returned: K.Returned lists a in spent, but a is intact'),
     ]),
    ('transfer unpinned',
     '  frame.MarkDeparture : Unit\n  %v = own.Take value : O\n  obj.GenReturn',
     '  %v = own.Take value : O\n  obj.GenReturn', [
         (91, 3, 'R.Generator', 'control: cf.Exit return releases the departing frame, whose departure is not marked on this path: call frame.MarkDeparture() first'),
     ]),
    ('transfer leaves an owner',
     '  obj.GenReturn %thread, %v -> return',
     '  %fv = frame.Use value : B\n  %w = own.Dup %fv : O\n  obj.GenReturn %thread, %v -> return', [
         (94, 3, 'R.Generator', 'ownership: cf.Exit return leaves w (made by own.Dup fv at t.rop:91) unaccounted'),
         (96, 3, 'R.Generator', 'ownership: cf.Raise leaves w (made by own.Dup fv at t.rop:91) unaccounted'),
     ]),
]


def transfer_diagnostics(src: str) -> list[tuple[int, int, str, str]]:
    program = rop_check.check([rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS])
    found = program.diagnostics + rop_verify.verify(program)
    return [(d.span.line, d.span.column, d.definition, d.message) for d in found]


class TransferTests(unittest.TestCase):
    def test_transfers_are_clean(self):
        self.assertEqual(transfer_diagnostics(TRANSFERS), [])

    def test_transfer_fixtures(self):
        for name, old, new, expected in TRANSFER_CASES:
            with self.subTest(name):
                self.assertIn(old, TRANSFERS)
                found = transfer_diagnostics(TRANSFERS.replace(old, new, 1))
                self.assertTrue(expected)
                self.assertEqual(sorted(found), sorted(expected))


class VerifyTests(unittest.TestCase):
    def test_base_is_clean(self):
        self.assertEqual(verify_source(VERIFY_BASE), [])

    # A release that drains nothing (`releases(nodrain)`) is not reentry
    # (rop_verify.REENTRY): a home read after it keeps the facts of the read
    # before, and control values, heap facts and interior borrows cross it.
    # Only the restart rule still sees it as an action.
    RELEASE_CASES = [
        ('home reads keep their facts',
         '  cf.Check %both\n  %a = val.Scale %l : Scaled51',
         '  cf.Check %both\n  obj.CloseOne : Unit\n  %x_v = frame.Use x : B\n  %a = val.Scale %x_v : Scaled51',
         []),
        ('control value',
         '^Done(%h: Head):\n  cf.Exit branch(%h)',
         '^Done(%h: Head):\n  obj.CloseOne : Unit\n  cf.Exit branch(%h)',
         []),
        ('heap facts and interior borrows',
         '  cf.Check %valid\n  %item',
         '  cf.Check %valid\n  obj.CloseOne : Unit\n  %item',
         [(307, 3, 'F.Slot', 'restart: cf.Check present follows obj.CloseOne at base.rop:304: the word cannot restart')]),
    ]

    def test_release_is_not_reentry(self):
        quiet = VERIFY_BASE.replace(CLOSE_ONE, CLOSE_ONE.replace(
            "releases", "releases(nodrain)"), 1)
        for name, old, new, expected in self.RELEASE_CASES:
            with self.subTest(name):
                self.assertIn(old, quiet)
                found = verify_source(quiet.replace(old, new, 1))
                self.assertEqual(sorted(found), sorted(expected))

    # A release that may drain the finalizer queue runs Python where it
    # reaches zero: what follows it sees a reentry
    DRAIN_CASES = [
        ('home reads lose their facts',
         '  cf.Check %both\n  %a = val.Scale %l : Scaled51',
         '  cf.Check %both\n  obj.CloseOne : Unit\n  %x_v = frame.Use x : B\n  %a = val.Scale %x_v : Scaled51',
         [(275, 3, 'F.Int', 'facts: val.Scale requires val.IsInlineInt(x_v), which no dominating fact proves')]),
        ('control value',
         '^Done(%h: Head):\n  cf.Exit branch(%h)',
         '^Done(%h: Head):\n  obj.CloseOne : Unit\n  cf.Exit branch(%h)',
         [(354, 19, 'H.Cont', 'control: h (control value by case done of obj.Finish at base.rop:351) is used after obj.CloseOne (releases, which may drain) at base.rop:353, which can invalidate it')]),
        ('heap facts and interior borrows',
         '  cf.Check %valid\n  %item',
         '  cf.Check %valid\n  obj.CloseOne : Unit\n  %item',
         [(305, 3, 'F.Slot', 'facts: val.Slot requires obj.HasValues(o), which no dominating fact proves'),
          (305, 3, 'F.Slot', 'facts: val.Slot requires obj.TypeIs(o, r), which no dominating fact proves'),
          (305, 21, 'F.Slot', 'borrow: o (heap interior by val.AsObj(...) at base.rop:297) is used after obj.CloseOne (releases, which may drain) at base.rop:304, which can invalidate it'),
          (307, 3, 'F.Slot', 'restart: cf.Check present follows obj.CloseOne at base.rop:304: the word cannot restart')]),
    ]

    def test_draining_release_is_reentry(self):
        for name, old, new, expected in self.DRAIN_CASES:
            with self.subTest(name):
                self.assertIn(old, VERIFY_BASE)
                found = verify_source(VERIFY_BASE.replace(old, new, 1))
                self.assertEqual(sorted(found), sorted(expected))

    def test_negative_fixtures(self):
        for name, old, new, expected in VERIFY_CASES:
            with self.subTest(name):
                self.assertIn(old, VERIFY_BASE)
                found = verify_source(VERIFY_BASE.replace(old, new, 1))
                self.assertTrue(expected)
                self.assertEqual(sorted(found), sorted(expected))

    def test_accepted_variants(self):
        for name, old, new in VERIFY_ACCEPTED:
            with self.subTest(name):
                self.assertIn(old, VERIFY_BASE)
                self.assertEqual(verify_source(VERIFY_BASE.replace(old, new, 1)), [])

    def test_every_rule_has_a_fixture(self):
        rules = {message.split(":")[0] for _, _, _, diags in VERIFY_CASES
                 for _, _, _, message in diags}
        self.assertEqual(rules, {r.value for r in rop_verify.Rule})

    def test_diagnostic_format(self):
        src = VERIFY_BASE.replace("  %b = own.Move k : O", "  %b = own.Move h : O", 1)
        program = rop_check.check([rop_syntax.parse(src, "core.rop"), LAYOUTS, *FACTS])
        self.assertEqual([str(d) for d in rop_verify.verify(program)], [
            "core.rop:210:17: val.TakeBoth: ownership: h is used after the move at "
            "core.rop:209 vacated it"])

    def test_a_point_carries_no_owner(self):
        self.assertEqual(verify_source(HELD), [
            (25, 3, "H.A", "points: raise at H.Held: x is acquired by own.Take x at "
             "base.rop:19 with k outstanding; a point carries no owner, so discharge "
             "it first"),
            (25, 3, "H.A", "ownership: cf.Raise leaves k (made by own.Take x at "
             "base.rop:19) unaccounted"),
        ])



# W2's transfers (WR): an exit that unwinds an exception the word already
# reported
UNWIND = """\
family py.U(exc: Src)
  exits(unwind, raise);

point py.U.Raised(current, site, pending) keep(exc) spent() defs();

extern own.RetireFailedOperand(%t: Thread, e: Src)
  cases(err(%x: Err))
  effects(runs_python, raises)
  c RESTORE as raised
  evidence(
    review: "r",
    contract: "c");

arm py.U.Restore split
  effects(runs_python, raises)
  feedback()
  exits(unwind)
{
^entry:
  own.RetireFailedOperand %thread, exc -> err ^Failed
^Failed(%e: Err):
  cf.Exit unwind(py.U.Raised, %e)
}
"""

UNWIND_CASES = [
    ('unwind to a point that is not pending',
     'point py.U.Raised(current, site, pending)',
     'point py.U.Raised(current, site, clear)', [
         (22, 3, 'U.Restore', "exit unwind(U.Raised, ...): the exception is pending as the frame unwinds, but U.Raised's exception role is clear"),
     ]),
    ('unwind not declared',
     '  exits(unwind)\n',
     '  exits(raise)\n', [
         (15, 3, 'U.Restore', 'declared exit raise is not reached'),
         (22, 3, 'U.Restore', 'cf.Exit unwind: unwind is not a declared exit of U.Restore (raise)'),
     ]),
    ('unwind without raises',
     '  effects(runs_python, raises)\n  feedback()',
     '  effects(writes(*))\n  feedback()', [
         (20, 3, 'U.Restore', 'effects: own.RetireFailedOperand may raises, which effects(writes(*)) does not declare'),
         (20, 3, 'U.Restore', 'effects: own.RetireFailedOperand may runs_python, which effects(writes(*)) does not declare'),
         (22, 3, 'U.Restore', 'effects: cf.Exit unwind may raises, which effects(writes(*)) does not declare'),
     ]),
    ('unwind in a transfer row',
     '  cases(err(%x: Err))\n  effects(runs_python, raises)\n  c RESTORE as raised',
     '  cases(unwind(%x: Err))\n  effects(runs_python, raises)\n  c RESTORE as transfer', [
         (7, 9, 'own.RetireFailedOperand', 'case unwind of a transfer row names the exit its callee performs (one of: jump, branch, return, redirect, exit, raise)'),
         (20, 3, 'U.Restore', 'own.RetireFailedOperand at t.rop:20 has no edge for unwind'),
         (20, 43, 'U.Restore', 'own.RetireFailedOperand at t.rop:20: own.RetireFailedOperand has no case err (cases: unwind)'),
     ]),
]


class UnwindTests(unittest.TestCase):
    def test_unwind_is_clean(self):
        self.assertEqual(transfer_diagnostics(UNWIND), [])

    def test_unwind_fixtures(self):
        for name, old, new, expected in UNWIND_CASES:
            with self.subTest(name):
                self.assertIn(old, UNWIND)
                found = transfer_diagnostics(UNWIND.replace(old, new, 1))
                self.assertTrue(expected)
                self.assertEqual(sorted(found), sorted(expected))


GROUPS = """\
family py.G(item: Dst, pair: IterPair, done: NearHead)
  exits(next, branch) vacant(pair.cursor);

point py.G.Stepped(current, next_head, clear) keep(pair.receiver) spent(pair.cursor) defs(item, pair.cursor);

point py.G.Done(current, next_head, clear) keep() spent(pair) defs();

extern obj.NextItem(%r: B, %c: B)
  cases(hit(%v: O), absent())
  effects(reads)
  c NEXT_ITEM as bool_out_hit
  evidence(
    review: "r",
    contract: "c");

extern obj.NextIndex(%c: B)
  -> O
  effects()
  c NEXT_INDEX as value
  evidence(
    review: "r",
    contract: "c");

arm py.G.Step split
  effects(reads, allocates, writes(*), releases on (item))
  feedback()
  exits(next, branch)
{
^entry:
  %r = frame.Use pair.receiver : B
  %c = frame.Use pair.cursor : B
  obj.NextItem %r, %c -> hit ^Hit, absent ^Exhausted
^Hit(%v: O):
  %n = obj.NextIndex %c : O
  frame.Publish {item = %v, pair.cursor = %n} retire [old item, old pair.cursor] at py.G.Stepped
  cf.Exit next
^Exhausted:
  frame.Publish {} retire [spent pair] at py.G.Done
  cf.Exit branch(%done)
}

family py.W(window: SendWindow)
  exits(next);

point py.W.Done(current, next_head, clear) keep(window.receiver) spent(window.cursor, window.value) defs();

arm py.W.Drop shared
  effects(writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  frame.Publish {} retire [spent window.value, spent window.cursor] at py.W.Done
  cf.Exit next
}

family py.O(pair: Out<IterPair>, source: Src)
  exits(next, raise);

point py.O.Done(current, next_head, clear) keep() spent(source, pair) defs(pair);

point py.O.Failed(current, site, pending) keep(pair, source) spent() defs();

arm py.O.Open shared
  effects(reads, writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %s = own.Take source : O
  frame.Publish {pair.receiver = %s, pair.cursor = null} retire [spent source, old pair.receiver,
      old pair.cursor] at py.O.Done
  cf.Exit next
}
"""


GROUPS_CASES = [
    ('publish without old',
     'retire [old item, old pair.cursor]',
     'retire [old item]', [
         (35, 3, 'G.Step', 'publish: pair.cursor is bound but its displaced owner is not retired: add old(pair.cursor)'),
         (35, 3, 'G.Step', 'points: frame.Publish at py.G.Stepped: G.Stepped lists pair.cursor in spent, but pair.cursor is intact'),
     ]),
    ('old of a group',
     'old pair.cursor] at py.G.Stepped',
     'old pair] at py.G.Stepped', [
         (35, 65, 'G.Step', 'old(pair): pair is not a destination operand'),
     ]),
    ('use of a whole group',
     '%c = frame.Use pair.cursor : B',
     '%c = frame.Use pair : B', [
         (31, 18, 'G.Step', 'pair is IterPair, expected Src'),
     ]),
    ('unknown projection',
     '%c = frame.Use pair.cursor : B',
     '%c = frame.Use pair.value : B', [
         (31, 18, 'G.Step', 'unknown name pair.value'),
     ]),
    ('point keeps the republished cursor',
     'keep(pair.receiver) spent(pair.cursor) defs(item, pair.cursor)',
     'keep(pair) spent() defs(item, pair.cursor)', [
         (35, 3, 'G.Step', 'points: frame.Publish at py.G.Stepped: G.Stepped lists pair.cursor in keep, but pair.cursor is spent by frame.Publish at py.G.Stepped at t.rop:35'),
     ]),
    ('point names an unknown projection',
     'spent(window.cursor, window.value)',
     'spent(window.cursor, window.sent)', [
         (45, 1, 'W.Done', 'spent(window.sent): W has no operand window.sent'),
         (53, 3, 'W.Drop', 'points: frame.Publish at py.W.Done: W.Done does not list window.value, but window.value is spent by frame.Publish at py.W.Done at t.rop:53'),
     ]),
    ('row takes a group',
     'extern obj.NextIndex(%c: B)',
     'extern obj.NextIndex(%c: B, w: SendWindow)', [
         (16, 29, 'obj.NextIndex', 'parameter w:SendWindow: a row takes one home of a group, a projection g.p, as a Src'),
         (34, 3, 'G.Step', 'obj.NextIndex takes 2 arguments, not 1'),
     ]),
    ('spent twice by group',
     'retire [spent window.value, spent window.cursor]',
     'retire [spent window, spent window.cursor]', [
         (53, 3, 'W.Drop', 'points: frame.Publish at py.W.Done: W.Done lists window.receiver in keep, but window.receiver is spent by frame.Publish at py.W.Done at t.rop:53'),
         (53, 42, 'W.Drop', 'publish: spent(window.cursor) is retired twice: a repeated operand makes one claim on its temporary'),
     ]),
    ('cursor release undeclared',
     'arm py.W.Drop shared\n  effects(writes(*), releases)',
     'arm py.W.Drop shared\n  effects(writes(*))', [
         (53, 3, 'W.Drop', 'effects: frame.Publish at py.W.Done (spent(window.value), spent(window.cursor)) may releases (a release that may drain the finalizer queue), which effects(writes(*)) does not declare'),
     ]),
    ('vacant names no operand',
     'vacant(pair.cursor)',
     'vacant(pair.index)', [
         (1, 1, 'G', 'vacant(pair.index): G has no operand pair.index'),
     ]),
    ('vacant names a destination',
     'vacant(pair.cursor)',
     'vacant(pair.cursor, item)', [
         (1, 1, 'G', 'vacant(item): operand item is Dst, not a source home'),
     ]),
    ('vacant twice',
     'vacant(pair.cursor)',
     'vacant(pair.cursor, pair.cursor)', [
         (1, 1, 'G', 'a vacant home is listed twice'),
     ]),
    ('vacant part of an Out group',
     'source: Src)\n  exits(next, raise);',
     'source: Src)\n  exits(next, raise) vacant(pair.cursor);', [
         (57, 1, 'O', 'vacant(pair.cursor): pair is defined, not read'),
     ]),
    ('two home groups',
     'family py.W(window: SendWindow)',
     'family py.W(window: SendWindow, extra: IterPair)', [
         (42, 1, 'W', 'a family has at most one home group: window, extra'),
         (53, 3, 'W.Drop', 'points: frame.Publish at py.W.Done: W.Done does not list extra.cursor, but extra.cursor is intact'),
         (53, 3, 'W.Drop', 'points: frame.Publish at py.W.Done: W.Done does not list extra.receiver, but extra.receiver is intact'),
     ]),
    ('Out of a home that is no group',
     'source: Src)\n  exits(next, raise)',
     'source: Out<Src>)\n  exits(next, raise)', [
         (57, 34, 'O', 'operand source:Out<Src>: Out wraps a home group'),
         (57, 34, 'O', 'operand source:Out<Src> has no field kind'),
         (70, 17, 'O.Open', 'source is Out<Src>, expected Src'),
         (71, 66, 'O.Open', 'spent(source): source is not a source operand'),
     ]),
    ('Out group read',
     '  %s = own.Take source : O\n',
     '  %s = own.Take source : O\n  %r = frame.Use pair.receiver : B\n', [
         (71, 18, 'O.Open', 'ownership: pair.receiver is read, but pair is Out<IterPair>: the word defines it'),
     ]),
    ('Out group left undefined',
     '  %s = own.Take source : O\n  frame.Publish {pair.receiver = %s, pair.cursor = null} retire [spent source, old pair.receiver,\n      old pair.cursor] at py.O.Done\n',
     '', [
         (70, 3, 'O.Open', 'points: cf.Exit next: pair is Out, but no publish leaves pair.receiver, pair.cursor undefined'),
     ]),
]


class GroupTests(unittest.TestCase):
    """Home groups: IterPair and SendWindow operands stand for their
    projections g.p, temporaries the instruction reads and writes"""
    def test_groups_are_clean(self):
        self.assertEqual(transfer_diagnostics(GROUPS), [])

    def test_group_fixtures(self):
        for name, old, new, expected in GROUPS_CASES:
            with self.subTest(name):
                self.assertIn(old, GROUPS)
                found = transfer_diagnostics(GROUPS.replace(old, new, 1))
                self.assertTrue(expected)
                self.assertEqual(sorted(found), sorted(expected))



COMPLETE = """\
family py.S(completed: Dst, window: SendWindow, done: NearHead)
  exits(branch, enter, raise);

point py.S.Yielded(caller, next_head, clear) keep(window.receiver, window.cursor) spent(window.value) defs(window.value);

point py.S.Completed(current, next_head, clear) keep() spent(window) defs(completed);

point py.S.Failed(current, site, pending) keep(window.receiver, window.cursor) spent(window.value) defs();

extern frame.EnterGenerator(%t: Thread, %f: Frame, %g: B, %v: O)
  cases(entered(%c: NewFrame), err(%e: Err))
  effects(reads, writes(*), raises)
  ensures(entered.generator_frame(c))
  c ENTER_GENERATOR as pointer_or_raised
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

arm py.S.Generator split
  effects(runs_python, reads, writes, raises, switches_frame)
  feedback()
  exits(enter, raise)
{
^entry:
  %g = frame.Use window.receiver : B
  %v = own.Take window.value : O
  frame.EnterGenerator %thread, %frame, %g, %v -> entered ^Enter, cold err ^Failed
^Enter(%c: NewFrame):
  frame.Enter %c resume py.S.Yielded complete py.S.Complete
^Failed(%e: Err):
  cf.Raise py.S.Failed, %e
}

arm py.S.Complete completion(py.S.Yielded) split
  effects(writes(*), releases on (completed))
  feedback()
  exits(branch)
{
^entry(%v: O):
  frame.Publish {completed = %v} retire [spent window.receiver, spent window.cursor,
      old completed] at py.S.Completed
  cf.Exit branch(%done)
}
"""


COMPLETE_SECOND = """\
arm py.S.Twice completion(py.S.Yielded) split
  effects(writes(*), releases on (completed))
  feedback()
  exits(branch)
{
^entry(%v: O):
  frame.Publish {completed = %v} retire [spent window.receiver, spent window.cursor,
      old completed] at py.S.Completed
  cf.Exit branch(%done)
}
"""


COMPLETE_CASES = [
    ('a completion that leaves the frame',
     '  exits(branch)\n{\n^entry(%v: O):',
     '  exits(branch, enter)\n{\n^entry(%v: O):', [
         (35, 3, 'S.Complete', 'a completion runs after its child returned; it cannot leave the frame or restart the word (enter)'),
         (35, 3, 'S.Complete', 'declared exit enter is not reached'),
     ]),
    ('an entry with two parameters',
     '^entry(%v: O):',
     '^entry(%v: O, %w: O):', [
         (39, 2, 'S.Complete', "a completion's first block is entry(v:O), the child's final value"),
     ]),
    ('an entry with no parameter',
     '^entry(%v: O):',
     '^entry:', [
         (39, 2, 'S.Complete', "a completion's first block is entry(v:O), the child's final value"),
         (40, 31, 'S.Complete', 'unknown name v'),
     ]),
    ('complete names a word arm',
     'complete py.S.Complete',
     'complete py.S.Generator', [
         (29, 3, 'S.Generator', 'complete S.Generator: not a plain completion arm of S'),
     ]),
    ('complete at another point',
     'arm py.S.Complete completion(py.S.Yielded)',
     'point py.S.Again(caller, next_head, clear) keep(window.receiver, window.cursor) spent(window.value) defs(window.value);\n\narm py.S.Complete completion(py.S.Again)', [
         (29, 3, 'S.Generator', 'complete S.Complete: it completes S.Again, but the enter resumes at S.Yielded'),
     ]),
    ('a completion point that is not a resume point',
     'arm py.S.Complete completion(py.S.Yielded)',
     'arm py.S.Complete completion(py.S.Completed)', [
         (29, 3, 'S.Generator', 'complete S.Complete: it completes S.Completed, but the enter resumes at S.Yielded'),
         (34, 1, 'S.Complete', 'completion(S.Completed): the point is (current, next_head) with 1 definitions; a resume point is (caller, next_head) with at most one'),
     ]),
    ('two plain completions',
     '  cf.Exit branch(%done)\n}\n',
     '  cf.Exit branch(%done)\n}\n\narm py.S.Twice completion(py.S.Yielded) split\n  effects(writes(*), releases on (completed))\n  feedback()\n  exits(branch)\n{\n^entry(%v: O):\n  frame.Publish {completed = %v} retire [spent window.receiver, spent window.cursor,\n      old completed] at py.S.Completed\n  cf.Exit branch(%done)\n}\n', [
         (45, 1, 'S.Twice', 'S has two plain completions (S.Complete, S.Twice)'),
     ]),
    ('a generator entered without complete',
     ' complete py.S.Complete\n',
     '\n', [
         (29, 3, 'S.Generator', "control: exit enter(c): the frame is a generator's, which returns through a completion: name it (resume P complete A)"),
     ]),
    ("complete on a frame not proved a generator's",
     '  ensures(entered.generator_frame(c))\n',
     '', [
         (28, 3, 'S.Generator', 'control: exit enter(c) complete S.Complete: no fact proves generator_frame(c), and S.Yielded defines a home'),
     ]),
    ('an observed completion without a plain one',
     'arm py.S.Complete completion(py.S.Yielded) split',
     'arm py.S.Complete completion(py.S.Yielded) split observes', [
         (29, 3, 'S.Generator', 'complete S.Complete: not a plain completion arm of S'),
         (34, 1, 'S.Complete', "an observed completion needs its family's events: S declares no events(...)"),
         (34, 1, 'S.Complete', 'an observed completion needs a plain one: S has none'),
     ]),
]


class CompletionTests(unittest.TestCase):
    """Completion arms: a generator child's return runs the consumer
    family's completion, from the resume point of the enter that names it"""
    def test_completion_is_clean(self):
        self.assertEqual(transfer_diagnostics(COMPLETE), [])

    def test_completion_fixtures(self):
        for name, old, new, expected in COMPLETE_CASES:
            with self.subTest(name):
                self.assertIn(old, COMPLETE)
                found = transfer_diagnostics(COMPLETE.replace(old, new, 1))
                self.assertTrue(expected)
                self.assertEqual(sorted(found), sorted(expected))

    def test_completions_are_not_word_arms(self):
        program = rop_check.check([rop_syntax.parse(COMPLETE, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(set(program.completions), {"S.Complete"})
        self.assertNotIn("S.Complete", program.arms)



YIELD = """\
family py.Y(value: Src, resume: Dst)
  exits(yield);

point py.Y.Resumed(current, next_head, clear) keep() spent(value) defs(resume);

extern frame.MarkDeparture()
  -> Unit
  effects()
  c PIN as unit
  evidence(
    review: "r",
    contract: "c");

arm py.Y.Value split
  effects(runs_python, writes, switches_frame)
  feedback()
  exits(yield)
{
^entry:
  %v = own.Take value : O
  frame.MarkDeparture : Unit
  cf.Exit yield(%v) resume py.Y.Resumed
}
"""


YIELD_CASES = [
    ('a yield without resume',
     ' resume py.Y.Resumed\n',
     '\n', [
         (22, 3, 'Y.Value', "an arm's exit enter or yield names its resume point (exit enter(c) resume P, exit yield(v) resume P), and no other exit does"),
     ]),
    ('a resume point of the caller',
     'point py.Y.Resumed(current,',
     'point py.Y.Resumed(caller,', [
         (22, 3, 'Y.Value', 'yield resume Y.Resumed: the point is (caller, next_head) with 1 definitions; a generator resumes at (current, next_head) with one, the sent value'),
     ]),
    ('a resume point whose definition is published before',
     '  %v = own.Take value : O\n',
     '  %w0 = frame.Use value : B\n  %w = own.Dup %w0 : O\n  frame.Publish {resume = %w} retire [old resume] at py.Y.Resumed\n  %v = own.Take value : O\n', [
         (22, 3, 'Y.Value', 'points: frame.Publish at py.Y.Resumed: Y.Resumed lists value in spent, but value is intact'),
         (22, 39, 'Y.Value', "effects: frame.Publish at py.Y.Resumed: old(resume) releases the binding resume displaces when it names a local's home, which may run Python: declare releases on (resume)"),
         (25, 3, 'Y.Value', 'points: exit yield resume Y.Resumed: resume is defined by frame.Publish at py.Y.Resumed at t.rop:22 before the frame resumes there; the resumption defines it'),
     ]),
    ('a yield of a borrowed value',
     '%v = own.Take value : O',
     '%v = frame.Use value : B', [
         (22, 18, 'Y.Value', 'v is B, expected O'),
     ]),
    ('a yield on a path without mark_departure',
     '  frame.MarkDeparture : Unit\n',
     '', [
         (21, 3, 'Y.Value', 'control: cf.Exit yield releases the departing frame, whose departure is not marked on this path: call frame.MarkDeparture() first'),
     ]),
    ('a yield that names a completion',
     ' resume py.Y.Resumed\n',
     ' resume py.Y.Resumed complete py.Y.Value\n', [
         (22, 3, 'Y.Value', 'only an enter names a completion'),
         (22, 3, 'Y.Value', 'complete Y.Value: not a plain completion arm of Y'),
     ]),
]


class YieldTests(unittest.TestCase):
    """exit yield(v) resume P: the generator gives v away and resumes at P,
    the sent value P's one definition"""
    def test_yield_is_clean(self):
        self.assertEqual(transfer_diagnostics(YIELD), [])

    def test_yield_fixtures(self):
        for name, old, new, expected in YIELD_CASES:
            with self.subTest(name):
                self.assertIn(old, YIELD)
                found = transfer_diagnostics(YIELD.replace(old, new, 1))
                self.assertTrue(expected)
                self.assertEqual(sorted(found), sorted(expected))


def rop_files() -> list[Path]:
    return sorted(ROP_DIR.rglob("*.rop"))


def at(filename: str, text: str, column: int | None = None, nth: int = 0,
       last: bool = False, index: int | None = None) -> str:
    """filename:line, and :column if given, of the nth line (the first by
    default; the last, if last; the index'th of all, if index) of the
    checked-in definition file that contains text"""
    lines = (ROP_DIR / filename).read_text().splitlines()
    found = [i for i, source in enumerate(lines, 1) if text in source]
    line = found[index] if index is not None else found[-1] if last else found[nth]
    return f"{filename}:{line}" if column is None else f"{filename}:{line}:{column}"


class ExternHomeTests(unittest.TestCase):
    """An extern takes values, never homes (jit.md 3.7)"""

    @staticmethod
    def check_diagnostics(src: str) -> list[str]:
        program = rop_check.check([rop_syntax.parse(src, "t.rop"), LAYOUTS, *FACTS])
        return [d.message for d in program.diagnostics]

    def test_home_parameters_are_refused(self):
        for param in ("x: Src", "x: Maybe<Src>", "x: Local", "x: Cell",
                      "x: Free", "x: Span<Src>"):
            with self.subTest(param=param):
                got = self.check_diagnostics(
                    f"extern obj.Probe({param})\n  -> Unit\n  effects(reads)\n  pending;\n")
                self.assertEqual(len(got), 1, got)
                self.assertIn("extern obj.Probe: parameter x is", got[0])
                self.assertIn("a home", got[0])

    def test_value_parameters_are_accepted(self):
        for param in ("x: B", "x: Maybe<B>", "x: O", "x: Span<B>", "x: U16"):
            with self.subTest(param=param):
                got = self.check_diagnostics(
                    f"extern obj.Probe(%{param})\n  -> Unit\n  effects(reads)\n  pending;\n")
                self.assertEqual(got, [])

    def test_exceptions_keep_homes(self):
        names = sorted(rop_catalog.RETIRING_EXTERNS | rop_catalog.HOME_PERMUTATIONS)
        for name in names:
            with self.subTest(name=name):
                got = self.check_diagnostics(
                    f"extern {name}(x: Src)\n  -> Unit\n  effects(reads)\n  pending;\n")
                self.assertEqual(got, [])

    def test_args_exempt_only_themselves(self):
        # A call leaf reads its Args through the frame; its callable is a
        # value unless the leaf takes the callable's owner from its home
        args = "(%t: Thread, %f: Frame, fn: Src, a: Args)"
        got = self.check_diagnostics(
            f"extern obj.Probe{args}\n  -> Unit\n  effects(reads)\n  pending;\n")
        self.assertEqual(len(got), 1, got)
        self.assertIn("extern obj.Probe: parameter fn is Src, a home", got[0])
        got = self.check_diagnostics(
            "extern obj.Probe(%t: Thread, %f: Frame, %fn: B, a: Args)\n"
            "  -> Unit\n  effects(reads)\n  pending;\n")
        self.assertEqual(got, [])
        for name in sorted(rop_catalog.CALLEE_TAKERS):
            with self.subTest(name=name):
                got = self.check_diagnostics(
                    f"extern {name}{args}\n  -> Unit\n  effects(writes(*), releases)\n"
                    "  spends(fn, a)\n  pending;\n")
                self.assertEqual(got, [])
                # Only the callable it spends
                got = self.check_diagnostics(
                    f"extern {name}{args}\n  -> Unit\n  effects(reads)\n  pending;\n")
                self.assertEqual(len(got), 1, got)

    def test_exception_sets_name_declared_externs(self):
        declared = set()
        for path in sorted(ROP_DIR.rglob("*.rop")):
            declared.update(re.findall(r"^(?:pure )?extern ([\w.]+)", path.read_text(), re.M))
        exempt = (rop_catalog.RETIRING_EXTERNS | rop_catalog.HOME_PERMUTATIONS
                  | rop_catalog.CALLEE_TAKERS)
        self.assertEqual(sorted(exempt - declared), [])

    def test_value_span_is_passed_by_the_next_statement(self):
        base = """extern obj.Sink(%s: Span<O>)
  -> Unit
  effects(releases)
  pending;

family py.S(items: Span<Src>)
  exits(next);

point py.S.Done(current, next_head, clear) keep() spent(items) defs();

arm py.S.A shared
  effects(releases)
  feedback()
  exits(next)
{
^entry:
  %xs = own.Take items : Span<O>
@@  obj.Sink %xs : Unit
  frame.Publish {} retire [spent items] at py.S.Done
  cf.Exit next
}
"""
        ok = self.check_diagnostics(base.replace("@@", ""))
        self.assertEqual([m for m in ok if "value span" in m], [])
        gap = self.check_diagnostics(base.replace("@@", "  %n = val.Scale %xs : B\n"))
        self.assertNotEqual([m for m in gap if "value span" in m], [])


class PilotTests(unittest.TestCase):
    """The checked-in definitions, rows and pending macros taken at their
    declared signatures."""

    def test_pilot_is_clean(self):
        program = rop_verify.load(rop_files())
        self.assertEqual([str(d) for d in program.diagnostics], [])
        self.assertEqual(rop_verify.missing_generic(program), ())

    def test_pilot_mutations(self):
        # Changes to the pilot that the checker refuses.  Diagnostics name
        # the lines of the checked-in files, found by their text, so that
        # edits elsewhere in the pilot leave the expectations intact.
        box = at("add.rop", "arith.BoxI64 %full", 3)
        # Add.Extended and Add.Generic end alike; the mutations edit the
        # last block, Add.Generic's
        raise_ = at("add.rop", "cf.Raise py.Add.OpFailed, %saved", 3, last=True)
        retire = at("add.rop", "%saved = own.RetireFailedCall ", last=True)
        retire_ext = at("add.rop", "%saved = own.RetireFailedCall ")
        raise_ext = at("add.rop", "cf.Raise py.Add.OpFailed, %saved", 3)
        # Add.Returned, the completion of Add.PyMethod, is between them
        raise_returned = at("add.rop", "cf.Raise py.Add.OpFailed, %saved", 3, nth=1)
        retire_returned = at("add.rop", "%saved = own.RetireFailedCall ", nth=1)
        cell_map = at("cells.rop", "cf.Raise py.CellMapRead.Failed, %saved", 3)
        # The mutation moves unwrap and dup up over the present test, which
        # ends at the line where the test now sits, two below the check's own
        dup = at("getattr.rop", "%present = val.Present %item : Bool")
        guard = at("getattr.rop", "cf.Check %present")
        guard_moved = f"getattr.rop:{int(guard.split(':')[1]) + 2}"
        dup_moved = f"getattr.rop:{int(dup.split(':')[1]) + 1}"
        # The GetSet arm raises first; Generic's is the second
        raise_getset = at("getattr.rop", "cf.Raise py.GetAttr.Failed, %saved", 3)
        raise_attr = at("getattr.rop", "cf.Raise py.GetAttr.Failed, %saved", 3, nth=1)
        raise_method = at("getattr.rop", "cf.Raise py.GetMethod.Failed, %saved", 3)
        # Every arm of items.rop that raises: its family's sources, each of
        # which the arm's raise exit lists in spent
        item_spent = {"GetItem": ("key", "obj"), "SetItem": ("key", "obj", "value"),
                      "DelItem": ("key", "obj"), "SliceRead": ("obj", "start", "stop"),
                      "SliceWrite": ("obj", "start", "stop", "value")}
        item_diagnostics = []
        arm = None
        for number, source in enumerate(
                (ROP_DIR / "items.rop").read_text().splitlines(), 1):
            if source.startswith("arm "):
                arm = source.split()[1].removeprefix("py.")
            elif source.lstrip().startswith("cf.Raise ") and arm.split(".")[0] in item_spent:
                family = arm.split(".")[0]
                item_diagnostics.extend(
                    f"items.rop:{number}:3: {arm}: points: raise at {family}.Failed: "
                    f"{family}.Failed lists {name} in spent, but {name} is intact"
                    for name in item_spent[family])
        iter_open = at("iteration.rop", "cf.Raise py.IterOpen.Failed, %saved", 3)
        iter_gen_method = at("iteration.rop", "cf.Raise py.IterOpen.Failed, %saved", 3, last=True)
        # Every arm of attrs.rop that raises through retire_failed_call: the
        # generic store and delete, the stores that fall back to the generic
        # store, the special lookup.  The super arms refine their parts, so
        # the checker refuses them first (below)
        attr_spent = {"AttrWrite.Failed": ("obj", "value"),
                      "AttrWrite.DeleteFailed": ("obj",),
                      "SpecialLookup.Failed": ("obj",)}
        attr_diagnostics = []
        arm = None
        for number, source in enumerate(
                (ROP_DIR / "attrs.rop").read_text().splitlines(), 1):
            if source.startswith("arm "):
                arm = source.split()[1].removeprefix("py.")
            elif source.lstrip().startswith("cf.Raise ") and \
                    source.split("cf.Raise py.")[1].split(",")[0] in attr_spent:
                point = source.split("cf.Raise py.")[1].split(",")[0]
                attr_diagnostics.extend(
                    f"attrs.rop:{number}:3: {arm}: points: raise at {point}: "
                    f"{point} lists {name} in spent, but {name} is intact"
                    for name in attr_spent[point])
        mapped = at("namespaces.rop", "cf.Raise py.NamespaceReadFrom.Failed, %saved", 3)
        # The arms that refine a list (`parts: [...]`) and retire it through
        # retire_failed_call: without spends(s) the row may no longer receive
        # the list, which the checker refuses before the verifier runs
        refined = []
        for filename in ("attrs.rop", "namespaces.rop", "patterns.rop", "text.rop"):
            arm = None
            for number, source in enumerate(
                    (ROP_DIR / filename).read_text().splitlines(), 1):
                if source.startswith("arm "):
                    arm = source
                elif "own.RetireFailedCall parts, %e" in source and "(parts: [" in arm:
                    name = arm.split()[1].split("(")[0].removeprefix("py.")
                    refined.append(
                        f"{filename}:{number}:3: {name}: own.RetireFailedCall "
                        "receives parts, which the arm refines: pass the element values "
                        "it reads, not the list")
        convert = at("text.rop", "cf.Raise py.Convert.Failed, %saved", 3)
        format_ = at("text.rop", "cf.Raise py.Format.Failed, %saved", 3)
        format_spec = at("text.rop", "cf.Raise py.FormatSpec.Failed, %saved", 3)
        binary_extended = at("numeric.rop", "cf.Raise py.Binary.OpFailed, %saved", 3)
        binary_returned = at("numeric.rop", "cf.Raise py.Binary.OpFailed, %saved", 3, nth=1)
        binary_raise = at("numeric.rop", "cf.Raise py.Binary.OpFailed, %saved", 3, last=True)
        append_text = at("numeric.rop", "cf.Raise py.AppendText.Failed, %saved", 3)
        append_raise = at("numeric.rop", "cf.Raise py.AppendText.OpFailed, %saved", 3)
        # The arms of tests.rop that raise, in order of line: the family, the
        # arm and the operands that its point lists in spent
        tests_raises = [
            f"{at('tests.rop', f'cf.Raise py.{family}.Failed, %saved', 3, nth=nth)}: "
            f"{arm}: points: raise at {family}.Failed: {family}.Failed lists "
            f"{operand} in spent, but {operand} is intact"
            for family, nth, arm, operands in [
                ("Compare", 0, "Compare.Generic", ("x", "y")),
                ("Contains", 0, "Contains.Set", ("container", "item")),
                ("Contains", 1, "Contains.Dict", ("container", "item")),
                ("Contains", 2, "Contains.Generic", ("container", "item")),
                ("TestBranch", 0, "TestBranch.Set_CONTAINS", ("x", "y")),
                ("TestBranch", 1, "TestBranch.Dict_CONTAINS", ("x", "y")),
                ("TestBranch", 2, "TestBranch.Sequence_CONTAINS", ("x", "y")),
                ("TestBranch", 3, "TestBranch.Generic", ("x", "y")),
                ("TestBranch", 4, "TestBranch.Observed", ("x", "y"))]
            for operand in operands]
        truth_slot = at("truth.rop", "cf.Raise py.Truth.Failed, %saved", 3)
        truth_generic = at("truth.rop", "cf.Raise py.Truth.Failed, %saved", 3, last=True)
        branch_slot = at("truth.rop", "cf.Raise py.BranchTruth.Failed, %saved", 3)
        branch_keep_slot = at("truth.rop", "cf.Raise py.BranchTruth.Failed, %saved", 3, index=-3)
        # The last is the observed wrapper's, which has no arm of its own to
        # adapt: the generic arm's is the one before it
        branch_generic = at("truth.rop", "cf.Raise py.BranchTruth.Failed, %saved", 3, index=-2)
        branch_observed = at("truth.rop", "cf.Raise py.BranchTruth.Failed, %saved", 3, last=True)
        mutations = [
            # The call and its generated failure edge both allocate
            ("add.rop", "  effects(writes(Frame.slots), allocates, releases on (dst))\n",
             "  effects(writes(Frame.slots), releases on (dst))\n",
             [f"{box}: Add.Int: effects: arith.BoxI64 may allocates, which "
              "effects(writes(Frame.slots), releases on (dst)) does not declare",
              f"{box}: Add.Int: effects: cf.Raise may allocates, which "
              "effects(writes(Frame.slots), releases on (dst)) does not declare"]),
            ("add.rop", "point py.Add.OpFailed(current, site, pending) keep() spent(y, x) defs();",
             "point py.Add.OpFailed(current, site, pending) keep(x, y) spent() defs();",
             [f"{raise_ext}: Add.Extended: points: raise at Add.OpFailed: Add.OpFailed "
              f"lists {name} in keep, but {name} is spent by "
              f"own.RetireFailedCall at {retire_ext}" for name in ("x", "y")]
             + [f"{raise_returned}: Add.Returned: points: raise at Add.OpFailed: Add.OpFailed "
                f"lists {name} in keep, but {name} is spent by "
                f"own.RetireFailedCall at {retire_returned}" for name in ("x", "y")]
             + [f"{raise_}: Add.Generic: points: raise at Add.OpFailed: Add.OpFailed "
                f"lists {name} in keep, but {name} is spent by "
                f"own.RetireFailedCall at {retire}" for name in ("x", "y")]),
            # The swap moves dup's line up to the guard's, and the guard's down
            ("getattr.rop", "  %present = val.Present %item : Bool\n"
             "  cf.Check %present\n"
             "  %unwrap = val.Unwrap %item : B\n"
             "  %result = own.Dup %unwrap : O\n",
             "  %unwrap = val.Unwrap %item : B\n"
             "  %result = own.Dup %unwrap : O\n"
             "  %present = val.Present %item : Bool\n"
             "  cf.Check %present\n",
             [f"{dup}:3: GetAttr.Instance: facts: unwrap(item) requires "
              "val.Present(item), which no dominating fact proves",
              f"{guard_moved}:3: GetAttr.Instance: restart: cf.Check present "
              f"follows own.Dup unwrap at {dup_moved}: the word cannot restart"]),
            ("call.rop", "  spends(s)\n", "",
             # Without its spends(s), the macro leaves the sources the point
             # declares spent
             [*refined,
              f"{raise_ext}: Add.Extended: points: raise at Add.OpFailed: Add.OpFailed "
              "lists x in spent, but x is intact",
              f"{raise_ext}: Add.Extended: points: raise at Add.OpFailed: Add.OpFailed "
              "lists y in spent, but y is intact",
              f"{raise_returned}: Add.Returned: points: raise at Add.OpFailed: Add.OpFailed "
              "lists x in spent, but x is intact",
              f"{raise_returned}: Add.Returned: points: raise at Add.OpFailed: Add.OpFailed "
              "lists y in spent, but y is intact",
              f"{raise_}: Add.Generic: points: raise at Add.OpFailed: Add.OpFailed "
              "lists x in spent, but x is intact",
              f"{raise_}: Add.Generic: points: raise at Add.OpFailed: Add.OpFailed "
              "lists y in spent, but y is intact",
              *attr_diagnostics,
              f"{cell_map}: CellMapRead.Lookup: points: raise at CellMapRead.Failed: "
              "CellMapRead.Failed lists mapping in spent, but mapping is intact",
              f"{raise_getset}: GetAttr.GetSet: points: raise at GetAttr.Failed: "
              "GetAttr.Failed lists obj in spent, but obj is intact",
              f"{raise_attr}: GetAttr.Generic: points: raise at GetAttr.Failed: "
              "GetAttr.Failed lists obj in spent, but obj is intact",
              f"{raise_method}: GetMethod.Generic: points: raise at GetMethod.Failed: "
              "GetMethod.Failed lists obj in spent, but obj is intact",
              *item_diagnostics,
              f"{iter_open}: IterOpen.Generic: points: raise at IterOpen.Failed: "
              "IterOpen.Failed lists source in spent, but source is intact",
              f"{iter_gen_method}: IterOpen.GenMethod: points: raise at IterOpen.Failed: "
              "IterOpen.Failed lists source in spent, but source is intact",
              f"{mapped}: NamespaceReadFrom.Mapping: points: raise at "
              "NamespaceReadFrom.Failed: NamespaceReadFrom.Failed lists mapping in "
              "spent, but mapping is intact",
              f"{binary_extended}: Binary.Extended: points: raise at Binary.OpFailed: "
              "Binary.OpFailed lists x in spent, but x is intact",
              f"{binary_extended}: Binary.Extended: points: raise at Binary.OpFailed: "
              "Binary.OpFailed lists y in spent, but y is intact",
              f"{binary_returned}: Binary.Returned: points: raise at Binary.OpFailed: "
              "Binary.OpFailed lists x in spent, but x is intact",
              f"{binary_returned}: Binary.Returned: points: raise at Binary.OpFailed: "
              "Binary.OpFailed lists y in spent, but y is intact",
              f"{binary_raise}: Binary.Generic: points: raise at Binary.OpFailed: "
              "Binary.OpFailed lists x in spent, but x is intact",
              f"{binary_raise}: Binary.Generic: points: raise at Binary.OpFailed: "
              "Binary.OpFailed lists y in spent, but y is intact",
              f"{append_text}: AppendText.Text_NB_INPLACE_ADD: points: raise at AppendText.Failed: "
              "AppendText.Failed lists y in spent, but y is intact",
              f"{append_raise}: AppendText.Generic: points: raise at AppendText.OpFailed: "
              "AppendText.OpFailed lists x in spent, but x is intact",
              f"{append_raise}: AppendText.Generic: points: raise at AppendText.OpFailed: "
              "AppendText.OpFailed lists y in spent, but y is intact",
              *tests_raises,
              f"{convert}: Convert.Text: points: raise at Convert.Failed: "
              "Convert.Failed lists value in spent, but value is intact",
              f"{format_}: Format.Simple: points: raise at Format.Failed: "
              "Format.Failed lists value in spent, but value is intact",
              f"{format_spec}: FormatSpec.Value: points: raise at FormatSpec.Failed: "
              "FormatSpec.Failed lists spec in spent, but spec is intact",
              f"{format_spec}: FormatSpec.Value: points: raise at FormatSpec.Failed: "
              "FormatSpec.Failed lists value in spent, but value is intact",
              f"{truth_slot}: Truth.Slot: points: raise at Truth.Failed: "
              "Truth.Failed lists value in spent, but value is intact",
              f"{truth_generic}: Truth.Generic: points: raise at Truth.Failed: "
              "Truth.Failed lists value in spent, but value is intact",
              # One finding per member arm of BranchTruth.Slot (`over(mode: ...)`)
              f"{branch_slot}: BranchTruth.Slot_BRANCH_IF_FALSE: points: raise at "
              "BranchTruth.Failed: BranchTruth.Failed lists value in spent, but value is "
              "intact",
              f"{branch_slot}: BranchTruth.Slot_BRANCH_IF_TRUE: points: raise at "
              "BranchTruth.Failed: BranchTruth.Failed lists value in spent, but value is "
              "intact",
              f"{branch_keep_slot}: BranchTruth.KeepSlot: points: raise at BranchTruth.Failed: "
              "BranchTruth.Failed lists value in spent, but value is intact",
              f"{branch_generic}: BranchTruth.Generic: points: raise at BranchTruth.Failed: "
              "BranchTruth.Failed lists value in spent, but value is intact",
              f"{branch_observed}: BranchTruth.Observed: points: raise at BranchTruth.Failed: "
              "BranchTruth.Failed lists value in spent, but value is intact"]),
        ]
        for filename, old, new, expected in mutations:
            with self.subTest(old):
                files = []
                for path in rop_files():
                    text = path.read_text()
                    if path.name == filename:
                        self.assertIn(old, text)
                        # The last occurrence: Add.Generic's block
                        head, _, tail = text.rpartition(old)
                        text = head + new + tail if "cf.Raise" in old else text.replace(old, new, 1)
                    files.append(rop_syntax.parse(text, path.name))
                program = rop_check.check(files)
                found = [str(d) for d in program.diagnostics + rop_verify.verify(program)]
                self.assertEqual(found, expected)


if __name__ == "__main__":
    unittest.main()
