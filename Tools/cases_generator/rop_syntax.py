"""Lexing and recursive-descent parsing of `.rop` definition files.

The tokens and source positions are lexer.py's, unchanged.  The wrapper
accepts only the language's tokens, treats C keywords as identifiers (the
language's keywords are contextual), splits `>>` and `>=` where a type
argument list closes, and fails on any byte that no token or trivia
consumed.  The grammar is in the F0 language reference.
"""

import enum
import re
from collections.abc import Callable
from dataclasses import replace
from pathlib import Path
from typing import TypeVar

import lexer
import rop_layouts
from lexer import Token
from rop_catalog import (AccessMode, BuiltinType, DeallocKind, DebtKind, Derive, Effect, ExcRole,
                         FrameRole, Keeps, LayoutRole, Mutability,
                         Handle, MonitoringEvent, PcRole, Region, RowKind, Scalar, Schema, Select,
                         SchemaCtor, TestKind, Wrap)
from rop_model import (ADAPTS_COUNTER, LowerRow, MachineRow, Cond, ConstCond, EngineRule, FactCond, NonNegCond, PatternApp, PatternNum,
                       PatternTerm, PatternVar, RepCond, RewriteRule, SameCond, Admission, Bind, BindParam, ModuleDecl, Element, OperandTest, Refinement, GuardedKind, LOCALS, RESULT_CASE, Access, Arm, Over, Binding, Block, BoolLit, Branch, Build, Call,
                       CallTerm, Cases, CaseDecl, CBinding, Contract, Debt, Decl,
                       Diagnostic, Each, EdgeFact, Edge, EffectDecl, EnumDecl, Freq,
                       EnumType, EvidenceItem, Exit, Operand, Extern, FactUse, Family,
                       Goto, Graph, Guard, HandleType, Implication, Let, Locked, Macro, Match, Name,
                       Nat, Null,
                       Param, PairType, Point, Publish, Result, Returns, RopError,
                       ScalarType, SchemaType, SchemaVar, SourceFile, SpanLit,
                       SrcSpan, Stmt, Target, Term, Type, WrapType, BRANCH_FALSE,
                       BRANCH_TRUE, MISS, ArrayKind, Dealloc, FactDecl, FieldRef, FieldType,
                       InlineKind, Layout, LayoutField, LayoutRef, LayoutType, LoggedInlines, PtrKind,
                       WordKind)

ID = "ID"
NUM = "NUM"
STR = "STR"
EOF = "EOF"

# lexer.py's token kinds that the language uses, by their spelling here
PUNCT = {
    lexer.LPAREN: "(", lexer.RPAREN: ")", lexer.LBRACKET: "[", lexer.RBRACKET: "]",
    lexer.LBRACE: "{", lexer.RBRACE: "}", lexer.COMMA: ",", lexer.PERIOD: ".",
    lexer.SEMI: ";", lexer.COLON: ":", lexer.ARROW: "->", lexer.EQUALS: "=",
    lexer.LT: "<", lexer.GT: ">", lexer.LE: "<=", lexer.MOD: "%", lexer.XOR: "^", lexer.TIMES: "*",
    lexer.MINUS: "-", lexer.EQ: "==", lexer.NE: "!=",
}
DIALECTS = frozenset(("val", "arith", "obj", "own", "frame", "fb", "call", "cf", "mem"))
PY = "py"
# The field operations, whose second operand is a field (`L.f[%i]`)
FIELD_OPS = frozenset(("obj.LoadField", "obj.StoreField", "obj.InitField"))
# Operations that control the graph or publish: statements without a result
CONTROL_OPS = frozenset(("frame.Publish", "frame.Enter"))


def is_control(word: str) -> bool:
    return word.startswith("cf.") or word in CONTROL_OPS
# Operators that close type argument lists, split into one-character tokens
SPLIT = frozenset((lexer.RSHIFT, lexer.GE, lexer.RSHIFTEQUAL))
WORD_KINDS = frozenset((lexer.IDENTIFIER, lexer.ANNOTATION, *lexer.keywords.values()))
DECIMAL = re.compile(r"0|[1-9][0-9]*")
TRIVIA = frozenset(" \t\n")
FREQS = frozenset(f.value for f in Freq)

X = TypeVar("X")
E = TypeVar("E", bound=enum.Enum)


# The concrete syntax that the parser reads and rop_print writes.
# Operations written with no result type: they yield Unit
NO_RESULT_OPS = frozenset(("obj.InitField", "own.Close", "own.TakeRange",
                           "mem.Store8", "mem.Store16", "mem.Store32", "mem.Store64",
                           "mem.Prefetch"))
HOME_HANDLES = frozenset((Handle.Src, Handle.Dst, Handle.Local, Handle.Cell, Handle.Free,
                          Handle.Part, Handle.Args, Handle.IterPair, Handle.SendWindow))


def is_home(t: Type) -> bool:
    """A home operand: written bare, where a value is `%name`"""
    if isinstance(t, HandleType):
        return t.handle in HOME_HANDLES
    if isinstance(t, WrapType):
        return t.wrap in (Wrap.InOut, Wrap.Out) or is_home(t.arg)
    return False


class Tok:
    __slots__ = ("kind", "text", "span")

    def __init__(self, kind: str, text: str, span: SrcSpan) -> None:
        self.kind = kind
        self.text = text
        self.span = span

    def __repr__(self) -> str:
        return f"{self.kind}({self.text!r} {self.span.line}:{self.span.column})"


def _fail(span: SrcSpan, message: str, definition: str = "lexer") -> RopError:
    return RopError(Diagnostic(span, definition, message))


def _point(filename: str, starts: list[int], offset: int) -> tuple[int, int]:
    line = 0
    lo, hi = 0, len(starts)
    while lo < hi:
        mid = (lo + hi) // 2
        if starts[mid] <= offset:
            line, lo = mid, mid + 1
        else:
            hi = mid
    return line + 1, offset - starts[line] + 1


def _at(filename: str, starts: list[int], offset: int, width: int = 1) -> SrcSpan:
    line, col = _point(filename, starts, offset)
    eline, ecol = _point(filename, starts, offset + width)
    return SrcSpan(filename, line, col, eline, ecol)


class Comment:
    __slots__ = ("line", "end_line", "text")

    def __init__(self, line: int, end_line: int, text: str) -> None:
        self.line = line
        self.end_line = end_line
        self.text = text


def tokenize(src: str, filename: str, comments: list | None = None) -> list[Tok]:
    """The language's tokens of `src`.  Raises RopError at the first byte
    that is neither part of a token nor trivia (space, tab, newline,
    comment).  Comments go to `comments`."""
    starts = [0] + [i + 1 for i, ch in enumerate(src) if ch == "\n"]
    out: list[Tok] = []
    covered = 0

    def offset(pos: tuple[int, int]) -> int:
        return starts[pos[0] - 1] + pos[1] - 1

    def gap(upto: int) -> None:
        for i in range(covered, upto):
            if src[i] not in TRIVIA:
                raise _fail(_at(filename, starts, i),
                            f"character {src[i]!r} (U+{ord(src[i]):04X}) is not "
                            "consumed by any token")

    try:
        tokens: list[Token] = list(lexer.tokenize(src, filename=filename))
    except SyntaxError as e:
        line, col = e.lineno or 1, e.offset or 1
        raise _fail(SrcSpan(filename, line, col, line, col + 1),
                    str(e.msg)) from None
    for t in tokens:
        begin, end = offset(t.begin), offset(t.end)
        gap(begin)
        covered = end
        span = SrcSpan(filename, t.begin[0], t.begin[1], t.end[0], t.end[1])
        if t.kind == lexer.COMMENT:
            if comments is not None:
                comments.append(Comment(t.begin[0], t.end[0], t.text))
            continue
        if t.kind in WORD_KINDS:
            out.append(Tok(ID, t.text, span))
        elif t.kind == lexer.NUMBER:
            if not DECIMAL.fullmatch(t.text):
                raise _fail(span, f"number {t.text} is not an unsigned decimal")
            out.append(Tok(NUM, t.text, span))
        elif t.kind == lexer.STRING:
            if "\\" in t.text:
                raise _fail(span, "a string has no escapes")
            out.append(Tok(STR, t.text[1:-1], span))
        elif t.kind in PUNCT:
            out.append(Tok(PUNCT[t.kind], t.text, span))
        elif t.kind in SPLIT:
            line, col = t.begin
            for i, ch in enumerate(t.text):
                out.append(Tok(ch, ch, SrcSpan(filename, line, col + i, line, col + i + 1)))
        else:
            raise _fail(span, f"{t.text!r} is not a token of the language")
    gap(len(src))
    eof = _at(filename, starts, len(src), 0)
    out.append(Tok(EOF, "", eof))
    return out


class Parser:
    """Recursive descent over `tokenize`'s output; one method per rule."""

    def __init__(self, src: str, filename: str) -> None:
        self.filename = filename
        self.comments: list[Comment] = []
        self.toks = tokenize(src, filename, self.comments)
        self.cpos = 0
        self.pos = 0
        self.where = "file"
        # The dialects, and a module file's own name after `module NAME;`
        self.dialects = set(DIALECTS)

    # Comments: the lines before a token that no earlier token took

    def take_comments(self, tok: Tok | None = None) -> tuple[str, ...]:
        tok = tok or self.tok
        line = tok.span.line if tok.kind != EOF else 10**9
        out: list[str] = []
        prev_end = 0
        while (self.cpos < len(self.comments)
               and self.comments[self.cpos].line < line):
            c = self.comments[self.cpos]
            if out and c.line > prev_end + 1:
                out.append("")
            out.extend(part.strip() for part in c.text.split(chr(10)))
            prev_end = c.end_line
            self.cpos += 1
        if out and line > prev_end + 1 and tok.kind != EOF:
            out.append("")
        return tuple(out)

    # Token helpers

    @property
    def tok(self) -> Tok:
        return self.toks[self.pos]

    def error(self, message: str, tok: Tok | None = None) -> RopError:
        tok = tok or self.tok
        return _fail(tok.span, message, self.where)

    def peek(self, text: str, ahead: int = 0) -> bool:
        tok = self.toks[min(self.pos + ahead, len(self.toks) - 1)]
        return tok.text == text and tok.kind != STR

    def take(self) -> Tok:
        tok = self.tok
        if tok.kind != EOF:
            self.pos += 1
        return tok

    def accept(self, text: str) -> Tok | None:
        if self.peek(text):
            return self.take()
        return None

    def expect(self, text: str) -> Tok:
        if not self.peek(text):
            found = self.tok.text or "end of file"
            raise self.error(f"expected '{text}', found '{found}'")
        return self.take()

    def ident(self, what: str = "an identifier") -> Tok:
        if self.tok.kind != ID:
            raise self.error(f"expected {what}, found '{self.tok.text or 'end of file'}'")
        return self.take()

    def qname(self) -> Tok:
        first = self.ident()
        parts = [first.text]
        last = first
        while self.peek(".") and self.toks[self.pos + 1].kind == ID:
            self.take()
            last = self.take()
            parts.append(last.text)
        span = SrcSpan(first.span.filename, first.span.line, first.span.column,
                       last.span.end_line, last.span.end_column)
        if parts[0] == PY and len(parts) > 1:
            parts = parts[1:]
        return Tok(ID, ".".join(parts), span)

    def instr(self, what: str) -> Tok:
        """A family, arm or point name, spelled with its dialect `py.`"""
        if not (self.tok.kind == ID and self.tok.text == PY and self.peek(".", 1)):
            raise self.error(f"expected {what} spelled py.Name, found "
                             f"'{self.tok.text or 'end of file'}'")
        return self.qname()

    def nat(self) -> int:
        if self.tok.kind != NUM:
            raise self.error(f"expected a number, found '{self.tok.text}'")
        return int(self.take().text)

    def signed_int(self) -> int:
        if self.accept("-"):
            return -self.nat()
        return self.nat()

    def comma_list(self, close: str, item: Callable[[], X]) -> tuple[X, ...]:
        items: list[X] = []
        if not self.peek(close):
            items.append(item())
            while self.accept(","):
                items.append(item())
        self.expect(close)
        return tuple(items)

    def nonempty(self, close: str, item: Callable[[], X]) -> tuple[X, ...]:
        if self.peek(close):
            raise self.error("expected at least one item")
        return self.comma_list(close, item)

    def enum_word(self, catalog: type[E], what: str) -> tuple[E, Tok]:
        tok = self.ident(what)
        try:
            return catalog(tok.text), tok
        except ValueError:
            known = ", ".join(m.value for m in catalog)
            raise self.error(f"'{tok.text}' is not {what} (one of: {known})",
                             tok) from None

    # File

    def file(self) -> SourceFile:
        decls: list[Decl] = []
        while self.tok.kind != EOF:
            cm = self.take_comments()
            decls.append(replace(self.decl(), comments=cm))
        return SourceFile(self.filename, tuple(decls), self.take_comments(self.tok))

    def decl(self) -> Decl:
        word = self.tok.text
        self.where = "file"
        if word == "enum":
            return self.enum_decl()
        if word == "family":
            return self.family()
        if word == "point":
            return self.point()
        if word == "arm":
            return self.arm()
        if word == "macro":
            return self.macro()
        if word == "extern" or word == "pure":
            return self.extern()
        if word == "layout":
            return self.layout()
        if word == "fact":
            return self.fact_decl()
        if word == "const":
            return self.constant()
        if word == "module":
            return self.module()
        if word == "bind":
            return self.bind()
        if word == "rule":
            return self.rule()
        if word == "machine":
            return self.machine()
        if word == "lower":
            return self.lower()
        raise self.error(f"expected a declaration (enum, family, point, arm, macro, "
                         f"extern, pure extern, layout, fact, const, module, bind, rule, machine, lower), found "
                         f"'{word or 'end of file'}'")

    def module(self) -> ModuleDecl:
        """`module NAME;`, the first declaration of a module file: NAME is
        the dialect of its declarations"""
        start = self.take()
        name = self.ident("a module name")
        self.expect(";")
        if name.text in DIALECTS or name.text == PY:
            raise self.error(f"module {name.text} is a dialect of the root", name)
        self.dialects.add(name.text)
        return ModuleDecl(name.text, start.span)

    def bind(self) -> Bind:
        """`bind ["method"] "ml_name"(p: Any, q: Exact<T>, ...) -> module.Target;`"""
        start = self.take()
        method = self.peek("method")
        if method:
            self.take()
        if self.tok.kind != STR:
            raise self.error("expected the bound function's name as a string")
        function = self.take().text
        self.expect("(")
        params = self.comma_list(")", self.bind_param)
        self.expect("->")
        target = self.op_name("a binding's target")
        self.expect(";")
        return Bind(function, params, target.text, start.span, method)

    def bind_param(self) -> BindParam:
        name = self.ident("a parameter")
        self.expect(":")
        admission, tok = self.enum_word(Admission, "an admission (Any, Exact<T>)")
        exact = None
        if admission is Admission.exact:
            self.expect("<")
            exact = self.builtin_type()
            self.expect(">")
        return BindParam(name.text, admission, exact, name.span)

    def constant(self) -> Extern:
        """`const dialect.Name: T c SYM [= N];`: a named C constant
        expression, a nullary operation of type T"""
        start = self.take()
        name = self.op_name("a constant name")
        self.where = name.text
        self.expect(":")
        ty = self.type(())
        c = self.expect("c")
        symbol = self.ident("a C constant")
        value = self.nat() if self.accept("=") else None
        self.expect(";")
        binding = CBinding(symbol.text, "constant", (), c.span, value=value)
        return Extern(RowKind.constant, name.text, (), (), Returns(ty, start.span),
                      Contract(), (), binding, start.span)

    def enum_decl(self) -> EnumDecl:
        start = self.take()
        name = self.ident("an enum name")
        self.where = name.text
        self.expect("(")
        members = self.nonempty(")", lambda: self.ident("an enum member").text)
        self.expect(";")
        return EnumDecl(name.text, members, start.span)

    def family(self) -> Family:
        start = self.take()
        name = self.instr("a family name")
        self.where = name.text
        params = self.params(sigil=False)
        self.expect("exits")
        exits = self.names()
        generic: str | None = None
        if self.accept("generic"):
            self.expect("(")
            generic = self.ident("an arm name").text
            self.expect(")")
        events: tuple[MonitoringEvent, ...] = ()
        if self.accept("events"):
            self.expect("(")
            events = self.comma_list(
                ")", lambda: self.enum_word(MonitoringEvent, "a monitoring event")[0])
        vacant: tuple[str, ...] = ()
        if self.accept("vacant"):
            vacant = self.names()
        hot = self.accept("hot") is not None
        self.expect(";")
        return Family(name.text, params, exits, events, start.span, generic, vacant, hot)

    def point(self) -> Point:
        start = self.take()
        name = self.instr("a point name")
        self.where = name.text
        self.expect("(")
        frame, _ = self.enum_word(FrameRole, "a frame role")
        self.expect(",")
        pc, _ = self.enum_word(PcRole, "a pc role")
        self.expect(",")
        exc, _ = self.enum_word(ExcRole, "an exception role")
        self.expect(")")
        lists = []
        for word in ("keep", "spent", "defs"):
            self.expect(word)
            lists.append(self.names())
        self.expect(";")
        keep, spent, defs = lists
        return Point(name.text, frame, pc, exc, keep, spent, defs, start.span)

    def arm(self) -> Arm:
        start = self.take()
        name = self.instr("an arm name")
        self.where = name.text
        signature: tuple[Refinement, ...] = ()
        if self.accept("("):
            signature = self.nonempty(")", self.refinement)
        completion: str | None = None
        if self.accept("completion"):
            self.expect("(")
            completion = self.instr("a point name").text
            self.expect(")")
        region, _ = self.enum_word(Region, "a region")
        select: tuple[Select, ...] = ()
        if self.accept("select"):
            self.expect("(")
            select = self.comma_list(")", lambda: self.enum_word(Select, "a selection")[0])
        over = self.over() if self.peek("over") else None
        locals_over = self.over() if self.peek("over") else None
        if over is not None and over.operand == LOCALS and locals_over is None:
            over, locals_over = None, over
        entry: str | None = None
        if self.accept("entry"):
            self.expect("(")
            entry = self.ident("a classifier case").text
            self.expect(")")
        observes = self.accept("observes") is not None
        trailing = self.accept("trailing") is not None
        gates = self.accept("gates") is not None
        chain: str | None = None
        if self.accept("chain"):
            self.expect("(")
            chain = self.ident("a chain role").text
            self.expect(")")
        inlines = False
        logged: LoggedInlines | None = None
        if self.accept("inlines"):
            if self.accept("("):
                logged = self.logged_inlines()
            else:
                inlines = True
        in_place = self.accept("in_place") is not None
        poly = self.accept("poly") is not None
        contract = self.contract(exits=True)
        graph = self.graph()
        return Arm(name.text, region, contract, graph, start.span, select, entry, observes,
                   completion, trailing, gates, over, chain=chain,
                   locals_over=locals_over, signature=signature, inlines=inlines,
                   in_place=in_place, poly=poly, logged=logged)

    def logged_inlines(self) -> LoggedInlines:
        """`inlines(call.Classifier: case -> py.Arm, ...)`, after the paren"""
        start = self.tok
        classifier = self.qname().text
        self.expect(":")
        cases = self.nonempty(")", self.logged_case)
        return LoggedInlines(classifier, cases, start.span)

    def logged_case(self) -> tuple[str, str]:
        case = self.ident("a classifier case").text
        self.expect("->")
        return case, self.instr("an arm name").text

    def refinement(self) -> Refinement:
        """`op: [e: T, ...]`, a list's exact elements, or `op: T`, a declared
        type (TestKind)"""
        name = self.ident("a family operand")
        self.expect(":")
        if self.accept("["):
            elements = self.nonempty("]", self.element)
            return Refinement(name.text, elements=elements, span=name.span)
        return Refinement(name.text, test=self.operand_test(), span=name.span)

    def element(self) -> Element:
        name = self.ident("an element name")
        self.expect(":")
        if self.peek("Src") and not self.peek("<", 1):
            self.take()
            return Element(name.text, None, name.span)
        return Element(name.text, self.operand_test(), name.span)

    def operand_test(self) -> OperandTest:
        """`Src<T>`, `Index`, `Exception` or `Enum<E>{M, ...}`"""
        tok = self.ident("a declared operand type")
        if tok.text == "Src":
            self.expect("<")
            builtin = self.builtin_type()
            self.expect(">")
            return OperandTest(TestKind.exact, builtin=builtin)
        if tok.text == TestKind.index.value:
            return OperandTest(TestKind.index)
        if tok.text == TestKind.exception.value:
            return OperandTest(TestKind.exception)
        if tok.text == "Enum":
            self.expect("<")
            enum = self.ident("an enum name").text
            self.expect(">")
            self.expect("{")
            members = self.nonempty("}", lambda: self.ident("an enum member").text)
            return OperandTest(TestKind.members, enum=enum, members=members)
        raise self.error(f"'{tok.text}' is not a declared operand type (Src<T>, Index, "
                         "Exception, Enum<E>{...})", tok)

    def over(self) -> Over:
        """`over(operand: M1, M2[; rest])`, or `over(locals: [M.]TL, ...;
        rest)`"""
        start = self.expect("over")
        self.expect("(")
        operand = self.ident("an enum operand").text
        self.expect(":")
        # A slot-class member may be qualified by a member of the arm's
        # other set (`NB_MULTIPLY.TLL`)
        member = self.qname if operand == LOCALS else lambda: self.ident("an enum member")
        members = [member().text]
        while self.accept(","):
            members.append(member().text)
        rest = False
        if self.accept(";"):
            self.expect("rest")
            rest = True
        self.expect(")")
        return Over(operand, tuple(members), rest, start.span)

    def macro(self) -> Macro:
        start = self.take()
        name = self.op_name("a macro name")
        self.where = name.text
        schemas = self.schema_params()
        params = self.params(schemas)
        result = self.result(schemas)
        contract = self.contract(exits=False, schemas=schemas)
        test, test_decides = self.test_clause()
        locked = None
        if self.peek("locked"):
            tok = self.take()
            self.expect("(")
            param = self.ident("a parameter").text
            self.expect(")")
            self.expect("else")
            locked = Locked(param, self.ident("a case").text, tok.span)
        c_symbol = self.ident("a C function name").text if self.accept("c") else None
        free_threaded = None
        if self.peek(Build.free_threaded.value):
            raise self.error("a free_threaded body follows the macro's gil body", self.take())
        if self.accept("pending"):
            self.expect(";")
            graph = None
        elif self.accept(Build.gil.value):
            # One header, a body for each build (jit.md §3.7)
            graph = self.graph(schemas)
            if not self.peek(Build.free_threaded.value):
                raise self.error(f"macro {name.text} has a gil body and no free_threaded "
                                 "body; each build needs its body", name)
            self.take()
            free_threaded = self.graph(schemas)
        else:
            graph = self.graph(schemas)
        return Macro(name.text, schemas, params, result, contract, graph, start.span,
                     test=test, test_decides=test_decides, c_symbol=c_symbol,
                     locked=locked, free_threaded=free_threaded)

    def test_clause(self) -> tuple[tuple[FactUse, ...], bool]:
        """`test(facts)`, then `decides` if the facts are sufficient too"""
        if not self.accept("test"):
            return (), False
        self.expect("(")
        facts = self.nonempty(")", self.fact)
        return facts, self.accept("decides") is not None

    # Layouts and fact definitions

    def layout(self) -> Layout:
        start = self.take()
        name = self.ident("a layout name")
        self.where = name.text
        parent = self.ident("a parent layout").text if self.accept(":") else None
        self.expect("c")
        ctype = self.ident("a C struct").text
        if ctype == "struct":
            ctype = "struct " + self.ident("a C struct tag").text
        exact = schema = role = dealloc = None
        if self.accept("exact"):
            self.expect("(")
            exact = self.builtin_type()
            self.expect(")")
        if self.peek("entry") or self.peek("recipe"):
            role, _ = self.enum_word(LayoutRole, "a layout role")
            self.expect("(")
            schema, _ = self.enum_word(Schema, "a schema")
            self.expect(")")
        view = None
        if self.accept("view"):
            self.expect("(")
            view = self.qname().text
            self.expect(")")
        if self.peek("dealloc"):
            dealloc = self.dealloc()
        alloc = None
        alloc_sets: list[str] = []
        if self.accept("alloc"):
            self.expect("(")
            alloc = self.ident("a C allocator").text
            if self.accept("sets"):
                self.expect("(")
                alloc_sets.append(self.ident("a field").text)
                while self.accept(","):
                    alloc_sets.append(self.ident("a field").text)
                self.expect(")")
            self.expect(")")
        heap_class = None
        if self.accept("heap"):
            self.expect("(")
            heap_class = self.ident("a heap class (none, containers, shapes, python)").text
            self.expect(")")
        self.expect("{")
        fields: list[LayoutField] = []
        while not self.peek("}"):
            cm = self.take_comments()
            fields.append(replace(self.layout_field(), comments=cm))
        self.expect("}")
        return Layout(name.text, parent, ctype, tuple(fields), exact, schema, role, dealloc,
                      start.span, alloc=alloc, view=view, alloc_sets=tuple(alloc_sets),
                      heap_class=heap_class)

    def builtin_type(self) -> BuiltinType:
        name = self.ident("a builtin type")
        if name.text not in BuiltinType.__members__:
            known = ", ".join(BuiltinType.__members__)
            raise self.error(f"'{name.text}' is not a builtin type (one of: {known})", name)
        return BuiltinType[name.text]

    def dealloc(self) -> Dealloc:
        tok = self.expect("dealloc")
        kind, _ = self.enum_word(DeallocKind, "a destructor class")
        if kind is DeallocKind.owns:
            return Dealloc(kind, self.names(), None, tok.span)
        if kind is DeallocKind.custom:
            self.expect("(")
            symbol = self.ident("a C destructor").text
            self.expect(")")
            return Dealloc(kind, (), symbol, tok.span)
        return Dealloc(kind, (), None, tok.span)

    def layout_field(self) -> LayoutField:
        name = self.ident("a field name")
        self.expect(":")
        kind = self.field_type()
        mutability, _ = self.enum_word(Mutability, "a mutability")
        keeps: tuple[Keeps, ...] = ()
        if self.accept("keeps"):
            self.expect("(")
            keeps = self.nonempty(")", lambda: self.enum_word(Keeps, "a kept property")[0])
        self.expect("c")
        member = self.qname().text
        aliases: tuple[str, ...] = ()
        if self.accept("alias"):
            aliases = self.names()
        cast, invariant = None, ""
        if self.accept("cast"):
            # `cast(L, "invariant")`: the member is a pointer to L's struct
            self.expect("(")
            cast = self.ident("a layout").text
            self.expect(",")
            if self.tok.kind != STR:
                raise self.error("expected the invariant that the cast relies on, a string")
            parts = []
            while self.tok.kind == STR:
                parts.append(self.take().text)
            invariant = " ".join(parts)
            self.expect(")")
        derive, derive_via = None, None
        if self.accept("virtual"):
            # `virtual(kind)` or `virtual(via(Layout.field))`
            self.expect("(")
            derive, _ = self.enum_word(Derive, "a derivation")
            if derive is Derive.via:
                self.expect("(")
                derive_via = self.qname().text
                self.expect(")")
            self.expect(")")
        self.expect(";")
        return LayoutField(name.text, kind, mutability, member, aliases, keeps, name.span,
                           cast=cast, invariant=invariant, derive=derive,
                           derive_via=derive_via)

    def field_type(self) -> FieldType:
        tok = self.ident("a field kind")
        word = tok.text
        if word in ("V", "B"):
            return WordKind(word == "V")
        if word in Scalar.__members__:
            return ScalarType(Scalar[word])
        if word == "Maybe":
            self.expect("<")
            inner = self.ident("V or B").text
            self.expect(">")
            if inner not in ("V", "B"):
                raise self.error("Maybe<...> of a field takes V or B", tok)
            return WordKind(inner == "V", optional=True)
        if word == Handle.Head.value:
            return HandleType(Handle.Head)
        if word == "G":
            return GuardedKind()
        if word == "Own":
            self.expect("<")
            inner = self.field_type()
            self.expect(">")
            if not isinstance(inner, PtrKind) or inner.own:
                raise self.error("Own<...> takes a Ptr<...>", tok)
            return replace(inner, own=True)
        if word in ("Ptr", "Inline"):
            self.expect("<")
            if self.peek("Array"):
                self.take()
                self.expect("<")
                element = self.field_type()
                self.expect(">")
                if not isinstance(element, (ScalarType, WordKind)):
                    raise self.error("an array holds scalars or value words", tok)
                to: LayoutRef | ArrayKind = ArrayKind(element)
            else:
                to = LayoutRef(self.ident("a layout").text)
            self.expect(">")
            return PtrKind(to) if word == "Ptr" else InlineKind(to)
        raise self.error(f"'{word}' is not a field kind (a scalar, V, B, Head, Ptr<...>, "
                         "G, Own<Ptr<...>> or Inline<...>)", tok)

    def fact_decl(self) -> FactDecl:
        start = self.take()
        tok = self.qname()
        self.where = f"fact {tok.text}"
        type_params: tuple[str, ...] = ()
        if self.accept("<"):
            type_params = self.nonempty(">", lambda: self.ident("a type parameter").text)
        params = self.params()
        implies: tuple[Implication, ...] = ()
        if self.accept("implies"):
            self.expect("(")
            implies = self.nonempty(")", self.implication)
        reads: tuple[str, ...] = ()
        if self.accept("reads"):
            self.expect("(")
            reads = self.nonempty(")", lambda: self.qname().text)
            self.expect(";")
            return FactDecl(tok.text, type_params, params, None, implies, start.span,
                            reads=reads)
        if self.accept(";"):
            graph = None
        else:
            graph = self.graph()
        return FactDecl(tok.text, type_params, params, graph, implies, start.span)

    def implication(self) -> Implication:
        """`F(subjects)`, or `F(subjects) unless inline(T)`"""
        fact = self.fact()
        if not self.accept("unless"):
            return Implication(fact)
        self.expect("inline")
        self.expect("(")
        param = self.ident("a type parameter").text
        self.expect(")")
        return Implication(fact, param)

    def extern(self) -> Extern:
        """`extern dialect.Name(...)` or `pure extern dialect.Name(...)`"""
        start = self.take()
        pure = start.text == "pure"
        if pure:
            self.expect("extern")
        return self.row(start, RowKind.extern, self.op_name("an extern name"), pure)

    def row(self, start: Tok, kind: RowKind, name: Tok, pure: bool) -> Extern:
        self.where = name.text
        schemas = self.schema_params()
        params = self.params(schemas)
        result = self.result(schemas)
        contract = self.contract(exits=None, schemas=schemas)
        build = None
        if self.accept("build"):
            self.expect("(")
            self.expect(Build.free_threaded.value)
            self.expect(")")
            build = Build.free_threaded
        test, test_decides = self.test_clause()
        sufficient: list[tuple[FactUse, ...]] = []
        while self.accept("sufficient"):
            self.expect("(")
            sufficient.append(self.nonempty(")", self.fact))
        # `decides` after the last set: the sets are jointly necessary too
        sufficient_decides = bool(sufficient) and self.accept("decides") is not None
        commutative = self.accept("commutative") is not None
        restartable = self.accept("restartable") is not None
        virtual_case = None
        if self.accept("virtual"):
            self.expect("(")
            virtual_case = self.ident("the case of a virtual frame").text
            self.expect(")")
        call_homes = None
        if self.accept("call_homes"):
            self.expect("(")
            call_homes = self.ident("a call_homes protocol").text
            self.expect(")")
        binding: CBinding | None = None
        if not self.accept("pending"):
            c = self.expect("c")
            symbol = self.ident("a C symbol")
            self.expect("as")
            convention = self.ident("a C convention")
            inline = self.accept("inline") is not None
            evidence: tuple[EvidenceItem, ...] = ()
            if self.accept("evidence"):
                self.expect("(")
                evidence = self.nonempty(")", self.evidence_item)
            binding = CBinding(symbol.text, convention.text, evidence, c.span, inline)
        self.expect(";")
        return Extern(kind, name.text, schemas, params, result, contract, test,
                      binding, start.span, pure, test_decides, commutative, restartable,
                      tuple(sufficient), sufficient_decides, build=build,
                      virtual_case=virtual_case, call_homes=call_homes)

    def machine(self) -> MachineRow:
        """`machine OP (class, ...) [-> class] reads MODE [reuse] [fuses] [phis]
        [leaves] [calls(CONDITION)];`"""
        start = self.take()
        op = self.qname()
        self.where = op.text
        self.expect("(")
        operands = self.comma_list(")", lambda: self.ident("a register class").text)
        result = self.ident("a register class").text if self.accept("->") else "none"
        self.expect("reads")
        reads = self.ident("reg, any or none").text
        flags = {"reuse": False, "fuses": False, "phis": False, "leaves": False}
        calls = None
        while not self.peek(";"):
            word = self.ident("a flag or ';'")
            if word.text == "calls":
                self.expect("(")
                calls = self.ident("a build condition").text
                self.expect(")")
            elif word.text in flags and not flags[word.text]:
                flags[word.text] = True
            else:
                raise self.error(f"'{word.text}' is not a flag of a machine row (reuse, fuses, "
                                 "phis, leaves, calls(...))", word)
        self.expect(";")
        return MachineRow(op.text, operands, result, reads, flags["reuse"], flags["fuses"],
                          flags["phis"], flags["leaves"], calls, start.span)

    def lower(self) -> LowerRow:
        """`lower TARGET OP family NAME [clobbers(register, ...)];`"""
        start = self.take()
        target = self.ident("a target")
        op = self.qname()
        self.where = op.text
        self.expect("family")
        family = self.ident("a family").text
        clobbers: tuple[str, ...] = ()
        if self.accept("clobbers"):
            self.expect("(")
            clobbers = self.nonempty(")", lambda: self.ident("a register").text)
        self.expect(";")
        return LowerRow(target.text, op.text, family, clobbers, start.span)

    def rule(self) -> RewriteRule | EngineRule:
        """`rule NAME in PASS PATTERN [when COND and ...] => RESULT;` or
        `rule NAME in PASS on SELECTOR [operands_only] [witness(NAME)]
        [true|false] c SYMBOL;`"""
        start = self.take()
        name = self.ident("a rule name")
        self.where = name.text
        self.expect("in")
        pass_name = self.ident("a pass").text
        if self.accept("on"):
            selector = self.qname().text
            operands_only = False
            witness = None
            while True:
                if not operands_only and self.accept("operands_only") is not None:
                    operands_only = True
                elif witness is None and self.accept("witness") is not None:
                    self.expect("(")
                    witness = self.ident("a soundness witness name").text
                    self.expect(")")
                else:
                    break
            constant = None
            if self.peek("true") or self.peek("false"):
                constant = self.take().text == "true"
            self.expect("c")
            symbol = self.ident("a C symbol").text
            self.expect(";")
            return EngineRule(name.text, pass_name, selector, operands_only, symbol, start.span,
                              constant, witness=witness)
        pattern = self.pattern_term()
        if not isinstance(pattern, PatternApp):
            raise self.error("a rule's pattern is an op applied to operands", self.tok)
        conds: list[Cond] = []
        if self.accept("when"):
            conds.append(self.cond())
            while self.accept("and"):
                conds.append(self.cond())
        self.expect("=")
        self.expect(">")
        result = self.pattern_term()
        self.expect(";")
        return RewriteRule(name.text, pass_name, pattern, tuple(conds), result, start.span)

    def pattern_term(self) -> PatternTerm:
        """`%x`, a number, `true`, `false`, `dialect.Op(...)`, or
        `dialect.Op.case(...)`"""
        if self.accept("%"):
            tok = self.ident("a value name")
            return PatternVar(tok.text, tok.span)
        if self.accept("-"):
            span = self.toks[self.pos - 1].span
            return PatternNum(-self.nat(), span)
        if self.tok.kind == NUM:
            tok = self.take()
            return PatternNum(int(tok.text), tok.span)
        if self.peek("true") or self.peek("false"):
            tok = self.take()
            return PatternNum(int(tok.text == "true"), tok.span)
        tok = self.qname()
        parts = tok.text.split(".")
        if len(parts) not in (2, 3):
            raise self.error(f"'{tok.text}' is not an op (dialect.Op or dialect.Op.case)", tok)
        self.expect("(")
        args = self.comma_list(")", self.pattern_term)
        return PatternApp(".".join(parts[:2]), parts[2] if len(parts) == 3 else None, args,
                          tok.span)

    def cond(self) -> Cond:
        """`%x OP N`, `%x == %y`, `const(%x)`, `rep(%x) == R` or `fact(%x, ...)`"""
        if self.peek("%"):
            span = self.take().span
            x = self.ident("a value name").text
            if self.accept("=="):
                if self.accept("%"):
                    y = self.ident("a value name").text
                    return SameCond(x, y, span)
                return ConstCond(x, self.signed_int(), "==", span)
            if self.accept("!="):
                if self.accept("%"):
                    raise self.error("'!=' compares a value with a number", self.toks[self.pos - 1])
                return ConstCond(x, self.signed_int(), "!=", span)
            if self.accept("<="):
                return ConstCond(x, self.signed_int(), "<=", span)
            if self.accept("<"):
                return ConstCond(x, self.signed_int(), "<", span)
            if self.accept(">"):
                op = ">=" if self.accept("=") else ">"
                return ConstCond(x, self.signed_int(), op, span)
            raise self.error("expected '==', '!=', '<', '<=', '>' or '>=' after the value")
        if self.peek("const") and self.pos + 1 < len(self.toks) and self.toks[self.pos + 1].kind == "(":
            span = self.take().span
            self.expect("(")
            self.expect("%")
            x = self.ident("a value name").text
            self.expect(")")
            return ConstCond(x, 0, "const", span)
        if self.peek("nonneg") and self.pos + 1 < len(self.toks) and self.toks[self.pos + 1].kind == "(":
            span = self.take().span
            self.expect("(")
            self.expect("%")
            x = self.ident("a value name").text
            self.expect(")")
            return NonNegCond(x, span)
        if self.peek("rep") and self.pos + 1 < len(self.toks) and self.toks[self.pos + 1].kind == "(":
            span = self.take().span
            self.expect("(")
            self.expect("%")
            x = self.ident("a value name").text
            self.expect(")")
            self.expect("==")
            rep = self.ident("a representation name").text
            return RepCond(x, rep, span)
        tok = self.qname()
        self.expect("(")
        subjects: list[str] = []
        type_arg: BuiltinType | None = None
        while not self.peek(")"):
            if self.accept("%"):
                subjects.append(self.ident("a value name").text)
            else:
                word = self.ident("a value or a type")
                if word.text not in BuiltinType.__members__:
                    raise self.error(f"'{word.text}' is not a builtin type", word)
                type_arg = BuiltinType[word.text]
            if not self.accept(","):
                break
        self.expect(")")
        return FactCond(FactUse(tok.text, tuple(subjects), type_arg, tok.span), tok.span)

    def op_name(self, what: str) -> Tok:
        """`dialect.Name` of an operation row or macro"""
        tok = self.qname()
        dialect, _, name = tok.text.partition(".")
        if dialect not in self.dialects or dialect == "cf" or not name[:1].isupper():
            raise self.error(f"{what} is spelled dialect.Name (val, arith, obj, own, "
                             f"frame, fb or call), found '{tok.text}'", tok)
        return tok

    def evidence_item(self) -> EvidenceItem:
        key = self.ident("an evidence key")
        self.expect(":")
        if self.tok.kind != STR:
            raise self.error("expected a string")
        parts = []
        while self.tok.kind == STR:
            parts.append(self.take().text)
        return EvidenceItem(key.text, " ".join(parts), key.span)

    # Signatures

    def schema_params(self) -> tuple[str, ...]:
        if not self.accept("<"):
            return ()
        return self.nonempty(">", lambda: self.ident("a schema parameter").text)

    def params(self, schemas: tuple[str, ...] = (), sigil: bool = True) -> tuple[Param, ...]:
        self.expect("(")
        return self.comma_list(")", lambda: self.param(schemas, sigil))

    def param(self, schemas: tuple[str, ...] = (), sigil: bool = True) -> Param:
        """`%name: Type`; a home operand is written without the `%`"""
        percent = self.accept("%") if sigil else None
        name = self.ident("a parameter name")
        self.expect(":")
        ty = self.type(schemas)
        if sigil and (percent is None) != is_home(ty):
            raise self.error(f"'{name.text}': a value is written %{name.text} and a home "
                             f"(Src, Dst, ...) {name.text}", name)
        return Param(name.text, ty, name.span)

    def names(self) -> tuple[str, ...]:
        self.expect("(")
        return self.comma_list(")", lambda: self.qname().text)

    def result(self, schemas: tuple[str, ...]) -> Result:
        tok = self.tok
        if self.accept("->"):
            return Returns(self.type(schemas), tok.span)
        if self.accept("cases"):
            self.expect("(")
            return Cases(self.nonempty(")", lambda: self.case_decl(schemas)), tok.span)
        raise self.error("expected '-> type' or 'cases(...)'")

    def freq(self, target: bool = False) -> Freq | None:
        """A frequency word before a case name, or before a target if
        `target`: a case may itself be named `cold`"""
        tok, nxt = self.tok, self.toks[min(self.pos + 1, len(self.toks) - 1)]
        follows = (nxt.text == "^" or nxt.text == MISS) if target else nxt.kind == ID
        if tok.kind == ID and tok.text in FREQS and follows:
            self.take()
            return Freq(tok.text)
        return None

    def case_decl(self, schemas: tuple[str, ...]) -> CaseDecl:
        # `cold name(...)`: the frequency of the case's edges by default
        freq = self.freq()
        name = self.ident("a case name")
        return CaseDecl(name.text, self.params(schemas), name.span, freq or Freq.normal)

    def contract(self, exits: bool | None, schemas: tuple[str, ...] = ()) -> Contract:
        """`exits` True: an arm's contract, effects, feedback and exits
        required; False: a macro's, no exits (its cases are its exits);
        None: an extern's, feedback optional and no exits (a row's
        outcomes are its cases)."""
        start = self.expect("effects")
        self.expect("(")
        effects = self.comma_list(")", self.effect)
        feedback: tuple[Access, ...] = ()
        if exits is not None or self.peek("feedback"):
            self.expect("feedback")
            self.expect("(")
            feedback = self.comma_list(")", self.access)
        adapts = self.adapts() if exits is not True and feedback else None
        exit_names: tuple[str, ...] = ()
        if exits:
            self.expect("exits")
            exit_names = self.names()
        elif self.peek("exits"):
            what = "a macro's" if exits is False else "a row's"
            raise self.error(f"{what} exits are its cases: no 'exits' clause")
        borrows: tuple[str, ...] = ()
        spends: tuple[str, ...] = ()
        if not exits and self.accept("borrows"):
            borrows = self.names()
        if not exits and self.accept("spends"):
            spends = self.names()
        inits: tuple[str, ...] = ()
        if exits is None and self.accept("inits"):
            self.expect("(")
            inits = self.nonempty(")", self.alias_class)
        requires: tuple[FactUse, ...] = ()
        if self.accept("requires"):
            self.expect("(")
            requires = self.comma_list(")", self.fact)
        ensures: tuple[EdgeFact, ...] = ()
        if self.accept("ensures"):
            self.expect("(")
            ensures = self.comma_list(")", self.edge_fact)
        return Contract(effects, feedback, exit_names, requires, ensures, borrows, spends,
                        start.span, inits, adapts)

    def adapts(self) -> str | None:
        """`adapts(quiet: case)` or `adapts(counter)`, after the feedback"""
        if not self.accept("adapts"):
            return None
        self.expect("(")
        if self.accept(ADAPTS_COUNTER):
            role = ADAPTS_COUNTER
        else:
            self.expect("quiet")
            self.expect(":")
            role = self.ident("the quiet case").text
        self.expect(")")
        return role

    def effect(self) -> EffectDecl:
        effect, tok = self.enum_word(Effect, "an effect")
        fields: tuple[str, ...] = ()
        nodrain = False
        absorbed = False
        if effect is Effect.releases and self.accept("("):
            self.expect("nodrain")
            self.expect(")")
            nodrain = True
        elif effect is Effect.allocates and self.accept("("):
            self.expect("absorbed")
            self.expect(")")
            absorbed = True
        elif self.accept("("):
            fields = self.nonempty(")", self.effect_class)
        on: tuple[str, ...] = ()
        if self.accept("on"):
            on = self.names()
        return EffectDecl(effect, on, tok.span, fields, nodrain, absorbed)

    def effect_class(self) -> str:
        """`L.f`, `L.*` or `*`, every field"""
        if self.accept("*"):
            return rop_layouts.ANY_FIELD
        return self.alias_class()

    def alias_class(self) -> str:
        """`L.f` or `L.*`"""
        layout = self.ident("a layout")
        self.expect(".")
        if self.accept("*"):
            return f"{layout.text}.*"
        return f"{layout.text}.{self.ident('a field').text}"


    def access(self) -> Access:
        mode, tok = self.enum_word(AccessMode, "a feedback access")
        self.expect("(")
        field = self.qname()
        self.expect(")")
        return Access(mode, field.text, tok.span)

    def fact(self) -> FactUse:
        """`obj.IsExact(v, T)`, a builtin type last as the type argument;
        `thread_frame(f)`.  The declaration gives the fact's subjects and
        type parameter (rop_check.check_fact)."""
        tok = self.qname()
        self.expect("(")
        args = self.comma_list(")", lambda: self.qname())
        type_arg: BuiltinType | None = None
        if args and args[-1].text in BuiltinType.__members__:
            type_arg = BuiltinType[args[-1].text]
            args = args[:-1]
        return FactUse(tok.text, tuple(a.text for a in args), type_arg, tok.span)

    def edge_fact(self) -> EdgeFact:
        edge = self.ident("an exit or case")
        self.expect(".")
        return EdgeFact(edge.text, self.fact(), edge.span)

    # Types

    def type(self, schemas: tuple[str, ...] = ()) -> Type:
        tok = self.ident("a type")
        word = tok.text
        if word in Scalar.__members__:
            return ScalarType(Scalar[word])
        if word == "Obj" and self.peek("<"):
            self.take()
            layout = self.ident("a layout")
            self.expect(">")
            return LayoutType(layout.text)
        if word in Handle.__members__:
            return HandleType(Handle[word])
        if word in Wrap.__members__:
            self.expect("<")
            arg = self.type(schemas)
            self.expect(">")
            return WrapType(Wrap[word], arg)
        if word == "Pair":
            self.expect("<")
            first = self.type(schemas)
            self.expect(",")
            second = self.type(schemas)
            self.expect(">")
            return PairType(first, second)
        if word in SchemaCtor.__members__:
            self.expect("<")
            schema = self.ident("a schema")
            self.expect(">")
            if schema.text in schemas:
                return SchemaType(SchemaCtor[word], SchemaVar(schema.text))
            if schema.text not in Schema.__members__:
                known = ", ".join(Schema.__members__)
                raise self.error(f"'{schema.text}' is not a schema (one of: {known})",
                                 schema)
            return SchemaType(SchemaCtor[word], Schema[schema.text])
        if word == "Enum":
            self.expect("<")
            name = self.ident("an enum name")
            self.expect(">")
            return EnumType(name.text)
        raise self.error(f"'{word}' is not a type of the catalog", tok)

    # Graph

    def graph(self, schemas: tuple[str, ...] = ()) -> Graph:
        start = self.expect("{")
        blocks = [self.block(schemas)]
        while not self.accept("}"):
            blocks.append(self.block(schemas))
        return Graph(tuple(blocks), start.span)

    def block(self, schemas: tuple[str, ...]) -> Block:
        cm = self.take_comments()
        caret = self.expect("^")
        label = self.ident("a block label")
        params = self.params(schemas) if self.peek("(") else ()
        outline = self.accept("outline") is not None
        self.expect(":")
        stmts: list[Stmt] = []
        while True:
            item_comments = self.take_comments()
            item = self.item(schemas)
            item = replace(item, comments=item_comments)
            if isinstance(item, (Guard, Let, Publish, Each)):
                stmts.append(item)
                continue
            return Block(label.text, params, tuple(stmts), item, label.span, outline, cm)

    # A statement or terminator starts with `%name =` or an operation name

    def at_op(self, ahead: int = 0) -> bool:
        i = self.pos + ahead
        a, b, c = (self.toks[min(i + k, len(self.toks) - 1)] for k in range(3))
        return (a.kind == ID and a.text in self.dialects and b.text == "."
                and c.kind == ID and c.text[:1].isupper())

    def at_let(self) -> bool:
        return (self.peek("%") and self.toks[self.pos + 1].kind == ID
                and self.peek("=", 2))

    def at_operand(self) -> bool:
        tok = self.tok
        if tok.kind == NUM or self.peek("[") or self.peek("%"):
            return not self.at_let()
        if tok.kind != ID or self.at_op() or tok.text in ("retire", "at", "resume", "complete"):
            return False
        return True

    def operands(self) -> tuple[Operand, ...]:
        args: list[Operand] = []
        if self.at_operand():
            args.append(self.expr())
            while self.accept(","):
                args.append(self.expr())
        return tuple(args)

    def operation(self) -> tuple[Tok, str, tuple[Operand, ...]]:
        """`dialect.Op operands`: the first token, the model's callee name
        and the operands"""
        tok = self.tok
        name = self.qname()
        dialect, _, op = name.text.partition(".")
        if dialect not in self.dialects:
            raise self.error(f"'{name.text}' is not an operation (dialect.Name)", name)
        if name.text == "own.TakeRange":
            # `own.TakeRange %o, L.f[%d], a[%first], %n`
            args = [self.expr()]
            self.expect(",")
            args.append(self.field_ref())
            self.expect(",")
            args.append(self.expr())
            self.expect("[")
            args.append(self.expr())
            self.expect("]")
            self.expect(",")
            args.append(self.expr())
            return tok, name.text, tuple(args)
        if name.text == "fb.MakeRecipe":
            # `fb.MakeRecipe {L.f = %v, ...}`: field and value pairs
            self.expect("{")
            pairs: list[Operand] = []
            while True:
                pairs.append(self.field_ref())
                self.expect("=")
                pairs.append(self.expr())
                if not self.accept(","):
                    break
            self.expect("}")
            return tok, name.text, tuple(pairs)
        if name.text in FIELD_OPS:
            args: list[Operand] = [self.expr()]
            self.expect(",")
            args.append(self.field_ref())
            while self.accept(","):
                args.append(self.expr())
            return tok, name.text, tuple(args)
        return tok, name.text, self.operands()

    def field_ref(self) -> FieldRef:
        tok = self.tok
        layout = self.ident("a layout")
        self.expect(".")
        field = self.ident("a field")
        index: Operand | None = None
        if self.accept("["):
            index = self.expr()
            self.expect("]")
        return FieldRef(layout.text, field.text, index, tok.span)

    def item(self, schemas: tuple[str, ...]):
        tok = self.tok
        if self.at_let():
            self.take()
            name = self.ident("a value name")
            self.expect("=")
            _, callee, args = self.result_operation()
            self.expect(":")
            ty = self.type(schemas)
            return Let(name.text, ty, Call(callee, args, tok.span), tok.span)
        if not self.at_op():
            raise self.error("expected a statement or a terminator, found "
                             f"'{tok.text or 'end of file'}'")
        word = self.qname_ahead()
        if is_control(word):
            return self.control(word, schemas)
        _, callee, args = self.operation()
        if callee in NO_RESULT_OPS:
            return Let("_", ScalarType(Scalar.Unit), Call(callee, args, tok.span), tok.span)
        if self.accept(":"):
            return Let("_", self.type(schemas), Call(callee, args, tok.span), tok.span)
        self.expect("->")
        return CallTerm(callee, args, self.successors(), tok.span)

    def result_operation(self) -> tuple[Tok, str, tuple[Operand, ...]]:
        if self.at_op() and is_control(self.qname_ahead()):
            raise self.error(f"{self.qname_ahead()} has no result")
        return self.operation()

    def qname_ahead(self) -> str:
        i = self.pos
        parts = [self.toks[i].text]
        while self.toks[i + 1].text == "." and self.toks[i + 2].kind == ID:
            parts.append(self.toks[i + 2].text)
            i += 2
        return ".".join(parts)

    def control(self, word: str, schemas: tuple[str, ...]):
        tok = self.qname()
        if word == "cf.Check":
            return Guard(self.expr(), tok.span)
        if word == "cf.Goto":
            return Goto(self.target(), tok.span)
        if word == "cf.Branch":
            cond = self.expr()
            self.expect("->")
            if_true = self.successor(BRANCH_TRUE)
            self.expect(",")
            return Branch(cond, if_true, self.successor(BRANCH_FALSE), tok.span)
        if word == "cf.Match":
            subject = self.expr()
            self.expect("->")
            edges = [self.match_edge()]
            while self.accept(","):
                edges.append(self.match_edge())
            return Match(subject, tuple(edges), tok.span)
        if word == "cf.Each":
            self.expect("%")
            index = self.ident("a value name")
            self.expect("=")
            lo = self.expr()
            self.expect("to")
            hi = self.expr()
            self.expect("{")
            body: list[Stmt] = []
            while not self.accept("}"):
                item_comments = self.take_comments()
                if self.accept("}"):
                    break
                start = self.tok
                item = self.item(schemas)
                if not isinstance(item, (Let, Each)):
                    raise self.error("a cf.Each body holds lets and loops only: it has "
                                     "no exits", start)
                body.append(replace(item, comments=item_comments))
            return Each(index.text, lo, hi, tuple(body), tok.span)
        if word == "cf.Miss":
            return Exit("miss", (), tok.span)
        if word == "cf.Raise":
            args = [self.expr()]
            while self.accept(","):
                args.append(self.expr())
            return Exit("raise", tuple(args), tok.span)
        if word == "frame.Enter":
            args = (self.expr(),)
            return self.resumption(Exit("enter", args, tok.span))
        if word == "frame.Publish":
            return self.publish(tok)
        assert word == "cf.Exit", word
        if self.tok.kind == NUM or self.peek("[") or self.peek("%") or (
                self.tok.kind == ID and self.tok.text in ("true", "false", "null")):
            return Exit(RESULT_CASE, (self.expr(),), tok.span)
        kind = self.ident("an exit")
        args = self.args() if self.peek("(") else ()
        return self.resumption(Exit(kind.text, args, tok.span))

    def resumption(self, e: Exit) -> Exit:
        if self.accept("resume"):
            e = replace(e, resume=self.instr("a point name").text)
            if self.accept("complete"):
                e = replace(e, complete=self.instr("an arm name").text)
        return e

    def publish(self, tok: Tok) -> Publish:
        self.expect("{")
        bindings = self.comma_list("}", self.binding)
        self.expect("retire")
        self.expect("[")
        debts = self.comma_list("]", self.debt)
        self.expect("at")
        point = self.instr("a point name")
        return Publish(bindings, debts, point.text, tok.span)

    def binding(self) -> Binding:
        target = self.qname()
        if not self.accept("["):
            self.expect("=")
            return Binding(target.text, self.expr(), target.span)
        self.expect("]")
        self.expect("=")
        # A vector binding's value: `s[]`, `own.Dup s[]`, or a Span<O> value `%v`
        if self.peek("%"):
            return Binding(target.text, self.expr(), target.span, vector=True, owners=True)
        dup = self.tok.text == "own" and self.peek(".", 1)
        if dup:
            op = self.qname()
            if op.text != "own.Dup":
                raise self.error("a vector binding takes `s[]` or `own.Dup s[]`", op)
        source = self.qname()
        self.expect("[")
        self.expect("]")
        return Binding(target.text, Name(source.text, source.span), target.span, vector=True,
                       dup=dup)

    def debt(self) -> Debt:
        kind, tok = self.enum_word(DebtKind, "a debt")
        self.accept("%")
        subject = self.qname()
        return Debt(kind, subject.text, tok.span)

    def successors(self) -> tuple[Edge, ...]:
        edges = [self.edge()]
        while self.accept(","):
            edges.append(self.edge())
        return tuple(edges)

    def edge(self) -> Edge:
        """`[freq] case ^Target(args)` or `[freq] case miss`"""
        freq = self.freq()
        case = self.ident("a case name")
        return self.successor(case.text, freq, case.span)

    def match_edge(self) -> Edge:
        """`[freq] Member ^Target(args)`, the member bare or qualified, or
        `[freq] other ^Target(args)`; either may be `miss`"""
        freq = self.freq()
        case = self.qname()
        return self.successor(case.text, freq, case.span)

    def successor(self, case: str, freq: Freq | None = None,
                  span: SrcSpan | None = None) -> Edge:
        """The rest of an edge: `[freq] ^Target(args)`, or `miss`, which is
        cold and takes no frequency word"""
        if freq is None:
            freq = self.freq(target=True)
        tok = self.tok
        if tok.kind == ID and tok.text == MISS:
            self.take()
            if freq is not None:
                raise self.error(f"a miss edge is cold: it takes no frequency word "
                                 f"('{freq.value}')", tok)
            return Edge(case, None, span or tok.span)
        target = self.target()
        return Edge(case, target, span or target.span, freq)

    def target(self) -> Target:
        self.expect("^")
        label = self.ident("a block label")
        return Target(label.text, self.args() if self.peek("(") else (), label.span)

    def args(self) -> tuple[Operand, ...]:
        self.expect("(")
        return self.comma_list(")", self.expr)

    def expr(self) -> Operand:
        tok = self.tok
        if tok.kind == NUM:
            return Nat(self.nat(), tok.span)
        if self.accept("["):
            return SpanLit(self.comma_list("]", self.expr), tok.span)
        if tok.kind == ID and tok.text in ("true", "false"):
            self.take()
            return BoolLit(tok.text == "true", tok.span)
        if tok.kind == ID and tok.text == "null":
            self.take()
            return Null(tok.span)
        percent = self.accept("%")
        name = self.qname()
        parts = name.text.split(".")
        if percent is None and parts[0] in self.dialects and len(parts) > 1 and parts[1][:1].isupper():
            raise self.error(f"operation {name.text} where an operand is expected "
                             "(an operation is its own statement)", name)
        return Name(name.text, name.span)



def parse(src: str, filename: str) -> SourceFile:
    return Parser(src, filename).file()


def parse_file(path: Path) -> SourceFile:
    data = path.read_bytes()
    try:
        src = data.decode("utf-8")
    except UnicodeDecodeError as e:
        prefix = data[:e.start]
        line = prefix.count(b"\n") + 1
        col = e.start - (prefix.rfind(b"\n") + 1) + 1
        raise _fail(SrcSpan(str(path), line, col, line, col + 1),
                    f"byte 0x{data[e.start]:02x} is not UTF-8") from None
    return parse(src, str(path))
