#!/usr/bin/env python3
"""C-API & Runtime Hotspot PGO/BOLT Training Workload (Pure Stdlib).

Designed to run alongside `-m test --pgo` during PGO and BOLT profile collection
for PyJIT (`tj95-bolt`) and CPython builds. Targets the exact hot paths that
pure-Python `--pgo` under-trains (causing BOLT `.text.cold` splits or
un-relocated `.bolt.org.text` symbols):

  1. C-API sequence/borrow/numeric/refcount boundary (`PyList_GetItemRef`,
     `PyTuple_GetItemRef`, `_Py*_BorrowItem*`, `PyDict_GetItemRef`,
     `PyDict_NextEntryRef`, `PyNumber_Index`, `PyLong_AsLongLong`,
     `PyFloat_AsDouble`, `PyIter_Next`, `_Py_IncRef` / `_Py_DecRef`) via
     `_testcapi` / `_testlimitedcapi` (when present) + `array`/`struct`/
     `memoryview`/`bytearray`/`operator`.
  2. Nested generators, `yield from`, empty-return generators, and `asyncio`
     `Queue` coroutines (`ir_tail_start_frame`, `ir_tail_Cold_Return_Empty`,
     generator enter/suspend/return).
  3. Caught exceptions in hot loops (`AttributeError` getattr-fallback,
     `KeyError`, `IndexError`, `ValueError`, `StopIteration`).
  4. Dicts with freshly decoded (unhashed, non-interned) UTF-8 string keys,
     `defaultdict` / `setdefault`, and high-churn small `set` lifecycles.
  5. Megamorphic attribute / descriptor / MRO lookup, `super().__new__` /
     `super()` method dispatch, and `*args` / `**kwargs` (`CALL_EX`) forwarding.
  6. Stdlib C-extension parsers & engines: `json`, `sqlite3`, `re`,
     `html.parser`, and `xml.etree.ElementTree`.

Runs deterministically in ~6-10 seconds with zero external dependencies.
"""

from __future__ import annotations

import argparse
import array
import asyncio
import base64
import binascii
import collections
import html.parser
import json
import math
import operator
import os
import re
import sqlite3
import struct
import subprocess
import sys
import time
import xml.etree.ElementTree as ET


def train_capi_extensions() -> int:
    """Exercise C-API numeric, sequence, borrow, buffer, and refcount paths."""
    acc = 0

    # 1. Pure-stdlib C-API numeric/buffer/sequence hot loops
    n = 4096
    small_ints = [i & 255 for i in range(n)]
    big_ints = [(i * 2654435761) & 0x7FFFFFFFFFFFFFFF for i in range(n)]
    floats = [(i + 0.5) * 0.125 for i in range(n)]

    for _ in range(180):
        aq = array.array("q", big_ints)
        ad = array.array("d", floats)
        ai = array.array("i", small_ints)
        acc += aq[123] + ai[456] + int(ad[789])
        mv_q = memoryview(aq)
        mv_b = mv_q.cast("B")
        acc += mv_b[0] + mv_b[-1] + len(mv_q[10:200].tolist())
        del mv_b, mv_q

    # Hot 1D array.array('d') / ('i') get+set loops (trains _PyRop_BufferGet1D/Set1D
    # and array_buffer_relbuf inside PyBuffer_Release).
    ad_hot = array.array("d", floats[:1024])
    ai_hot = array.array("i", small_ints[:1024])
    f_acc = 0.0
    for _ in range(16):
        for j in range(1024):
            v = ad_hot[j] + 0.25
            ad_hot[j] = v
            iv = ai_hot[j] + 1
            ai_hot[j] = iv
            f_acc += v
            acc += iv
    acc += int(f_acc)

    ba = bytearray(b"abcdefgh01234567" * 512)
    mv = memoryview(ba)
    for k in range(8000):
        off = (k * 13) & 1023
        ba[off] = (ba[off] + 1) & 255
        acc += mv[off] + len(ba[off : off + 64])
    del mv

    packer = struct.Struct("<qdfiH")
    buf = bytearray(packer.size * 512)
    for _ in range(250):
        for j in range(512):
            packer.pack_into(buf, j * packer.size, big_ints[j], floats[j], 0.5, j, j & 0xFFFF)
        for qv, dv, fv, iv, hv in packer.iter_unpack(buf):
            acc += (qv & 7) + iv + hv + int(dv + fv)

    # operator.index directly hits PyNumber_Index
    idx_fn = operator.index
    for _ in range(250):
        for v in small_ints:
            acc += idx_fn(v)
        for v in big_ints[:1024]:
            acc += idx_fn(v) & 15

    # 2. Direct C-API training via _testcapi / _testlimitedcapi when available
    try:
        import _testcapi  # type: ignore[import-not-found]
    except ImportError:
        _testcapi = None
    try:
        import _testlimitedcapi  # type: ignore[import-not-found]
    except ImportError:
        _testlimitedcapi = None

    mixed_list = [
        *(f"str_item_{i}" for i in range(64)),
        *(i for i in range(-5, 64)),
        *(100_000 + i * 7919 for i in range(32)),
        *(i * 0.25 + 0.125 for i in range(32)),
        None,
        True,
        False,
        {"a": 1},
    ]
    mixed_tuple = tuple(mixed_list)
    sample_dict = {f"field_{i}": (f"val_{i}" if i & 1 else i * 3) for i in range(32)}
    sample_keys = list(sample_dict.keys())
    sample_bkeys = [k.encode("utf-8") for k in sample_keys]

    if _testlimitedcapi is not None:
        list_get_ref = getattr(_testlimitedcapi, "list_get_item_ref", None)
        tuple_get = getattr(_testlimitedcapi, "tuple_getitem", None)
        as_ll = getattr(_testlimitedcapi, "pylong_aslonglong", None)
        as_l = getattr(_testlimitedcapi, "pylong_aslong", None)
        as_ull = getattr(_testlimitedcapi, "pylong_asunsignedlonglong", None)
        as_dbl = getattr(_testlimitedcapi, "float_asdouble", None)
        ref_api = getattr(_testlimitedcapi, "test_incref_decref_API", None)

        mlen = len(mixed_list)
        if list_get_ref is not None:
            for _ in range(4500):
                for i in range(mlen):
                    if list_get_ref(mixed_list, i) is not None:
                        acc += 1
        if tuple_get is not None:
            for _ in range(3000):
                for i in range(mlen):
                    if tuple_get(mixed_tuple, i) is not None:
                        acc += 1
        if as_ll is not None and as_l is not None and as_ull is not None:
            for _ in range(2400):
                for v in small_ints[:256]:
                    acc += as_ll(v) + as_l(v) + as_ull(v)
                for v in big_ints[:256]:
                    acc += (as_ll(v) ^ as_ull(v)) & 7
        if as_dbl is not None:
            for _ in range(2400):
                for v in floats[:256]:
                    acc += int(as_dbl(v))
        if ref_api is not None:
            for _ in range(120_000):
                ref_api()

    if _testcapi is not None:
        num_index = getattr(_testcapi, "number_index", None)
        iter_next = getattr(_testcapi, "PyIter_Next", None)
        dict_getref = getattr(_testcapi, "dict_getitemref", None)
        dict_getsref = getattr(_testcapi, "dict_getitemstringref", None)
        dict_next = getattr(_testcapi, "dict_next", None)
        b_list = getattr(_testcapi, "borrow_compat_list_get", None)
        b_tuple = getattr(_testcapi, "borrow_compat_tuple_get", None)
        b_dict_get = getattr(_testcapi, "borrow_compat_dict_get", None)
        b_dict_next = getattr(_testcapi, "borrow_compat_dict_next", None)

        if num_index is not None:
            for _ in range(2000):
                for v in small_ints[:512]:
                    acc += num_index(v)
                for v in big_ints[:256]:
                    acc += num_index(v) & 7
        if iter_next is not None:
            for _ in range(1200):
                it = iter(small_ints[:1024])
                while True:
                    v = iter_next(it)
                    if v is None:
                        break
                    acc += v
                it2 = iter(mixed_list)
                while iter_next(it2) is not None:
                    acc += 1
        if dict_getref is not None and dict_getsref is not None:
            for _ in range(6000):
                for k, bk in zip(sample_keys, sample_bkeys):
                    if dict_getref(sample_dict, k) is not None:
                        acc += 1
                    if dict_getsref(sample_dict, bk) is not None:
                        acc += 1
        if dict_next is not None:
            for _ in range(6000):
                pos = 0
                while True:
                    res = dict_next(sample_dict, pos)
                    if res is None:
                        break
                    _, pos, _, _ = res
                    acc += 1
        if b_list is not None and b_tuple is not None:
            mlen = len(mixed_list)
            for _ in range(1800):
                for i in range(mlen):
                    b_list(mixed_list, i, True)
                    b_tuple(mixed_tuple, i, True)
                    acc += 1
        if b_dict_get is not None:
            for _ in range(5000):
                for k in sample_keys:
                    b_dict_get(sample_dict, k, "getitem")
                    acc += 1
        if b_dict_next is not None:
            for _ in range(5000):
                b_dict_next(sample_dict)
                acc += 1

    return acc


def train_generators_and_coroutines() -> int:
    """Exercise nested generators, yield from, empty returns, and asyncio Queue."""
    acc = 0

    def empty_block(flag: bool):
        if flag:
            yield "banner"
        return

    def render_row(row: dict[str, object]):
        yield "<tr><td>"
        yield str(row["name"])
        yield "</td><td>"
        yield str(row["score"])
        yield "</td></tr>"

    def render_body(rows: list[dict[str, object]], show_banner: bool):
        yield from empty_block(show_banner)
        for row in rows:
            yield from render_row(row)

    def render_page(title: str, rows: list[dict[str, object]], show_banner: bool):
        yield "<html><head><title>"
        yield title
        yield "</title></head><body><table>"
        yield from render_body(rows, show_banner)
        yield "</table></body></html>"

    rows = [{"name": f"item_{i}", "score": i * 3 + 1} for i in range(16)]
    for i in range(40_000):
        page = "".join(render_page(f"Page {i}", rows, (i & 7) == 0))
        acc += len(page)

    # Generator send / close lifecycle
    def accumulator():
        total = 0
        while True:
            val = yield total
            if val is None:
                return total
            total += val

    for _ in range(30_000):
        g = accumulator()
        next(g)
        for v in range(12):
            acc += g.send(v)
        g.close()

    # Asyncio producer/consumer Queue with QueueEmpty caught exceptions
    async def run_broker() -> int:
        q: asyncio.Queue[int] = asyncio.Queue(maxsize=32)
        subtotal = 0

        async def producer() -> None:
            for i in range(1500):
                try:
                    q.put_nowait(i)
                except asyncio.QueueFull:
                    await q.put(i)
                if (i & 7) == 0:
                    await asyncio.sleep(0)
            await q.put(-1)

        async def consumer() -> int:
            local = 0
            while True:
                try:
                    item = q.get_nowait()
                except asyncio.QueueEmpty:
                    item = await q.get()
                if item < 0:
                    return local
                local += item

        t1 = asyncio.create_task(producer())
        t2 = asyncio.create_task(consumer())
        await t1
        subtotal += await t2
        return subtotal

    for _ in range(120):
        acc += asyncio.run(run_broker())

    return acc


def train_caught_exceptions() -> int:
    """Exercise caught AttributeError/KeyError/IndexError/ValueError/StopIteration."""
    acc = 0
    records = [{"title": f"doc_{i}", "count": i, "tag": f"t{i & 7}"} for i in range(64)]

    def env_getattr(obj: object, attr: str):
        try:
            return getattr(obj, attr)
        except AttributeError:
            try:
                return obj[attr]  # type: ignore[index]
            except (TypeError, KeyError):
                return None

    for _ in range(6000):
        for rec in records:
            t = env_getattr(rec, "title")
            c = env_getattr(rec, "count")
            m = env_getattr(rec, "missing")
            acc += len(t) + c + (0 if m is None else 1)

    seq = [1, 2, 3]
    raw_nums = ["10", "20", "bad", "30", "nope"]
    for _ in range(60_000):
        try:
            _ = seq[5]
        except IndexError:
            acc += 1
        for s in raw_nums:
            try:
                acc += int(s)
            except ValueError:
                acc += 1
        it = iter(seq)
        try:
            while True:
                acc += next(it)
        except StopIteration:
            pass

    return acc


def train_dicts_and_sets() -> int:
    """Exercise unhashed fresh UTF-8 dict inserts, defaultdict, and small set churn."""
    acc = 0
    raw_key_bytes = [f"payload_key_{i}".encode("utf-8") for i in range(12)]
    field_names = ("id", "name", "email", "score", "active", "tags", "meta", "role")

    # Freshly decoded (unhashed, non-interned) string keys into fresh dicts
    for r in range(180_000):
        d: dict[str, int] = {}
        for j, kb in enumerate(raw_key_bytes):
            k = kb.decode("utf-8")
            d[k] = r + j
        acc += d["payload_key_0"] + d.get("payload_key_5", 0)
        d.setdefault("extra_field", r)
        acc += d.pop("extra_field")

    # defaultdict + setdefault grouping
    dd: collections.defaultdict[str, list[int]] = collections.defaultdict(list)
    for i in range(120_000):
        k = f"grp_{i & 63}".encode("utf-8").decode("utf-8")
        dd[k].append(i)
    acc += sum(len(v) for v in dd.values())

    # High-churn small sets (like Pydantic __pydantic_fields_set__)
    for i in range(500_000):
        s: set[str] = set()
        s.add(field_names[0])
        s.add(field_names[1])
        s.add(field_names[2])
        s.add(field_names[3 + (i & 3)])
        s.add(field_names[7])
        if "email" in s:
            acc += len(s)
        s.discard("role")
        fs = frozenset(s)
        acc += len(fs)

    return acc


def train_oop_super_callex() -> int:
    """Exercise megamorphic getattr/MRO, super().__new__/method, and *args/**kwargs."""
    acc = 0

    class Markup(str):
        def __new__(cls, base: object = ""):
            return super().__new__(cls, base)

        def escape_wrap(self) -> "Markup":
            return Markup(self.replace("&", "&amp;").replace("<", "&lt;"))

    for i in range(200_000):
        m = Markup(f"<span>row & {i}</span>").escape_wrap()
        acc += len(m)

    # 24-subclass megamorphic hierarchy with descriptors, properties, and super()
    class BaseExpr:
        is_number = False
        is_symbol = False
        is_mul = False
        is_add = False

        def __init__(self, *args: int, **opts: int):
            self.args = args
            self.weight = opts.get("weight", 1)
            self.scale = opts.get("scale", 2)

        @property
        def total(self) -> int:
            return sum(self.args) * self.weight

        def compute(self, x: int) -> int:
            return self.total + x * self.scale

    subclasses = []
    for k in range(24):
        attrs = {
            "kind_id": k,
            "is_number": (k % 3 == 0),
            "is_mul": (k % 4 == 0),
            "is_add": (k % 5 == 0),
            f"extra_{k % 6}": k * 7,
        }

        def _make_compute(bias: int):
            def compute(self, x: int) -> int:
                return super(type(self), self).compute(x) + bias
            return compute

        attrs["compute"] = _make_compute(k)
        subclasses.append(type(f"ExprKind{k}", (BaseExpr,), attrs))

    def forward_call(fn, *args, **kwargs):
        return fn(*args, **kwargs)

    objs = [
        forward_call(subclasses[i % 24], i & 7, (i + 1) & 7, weight=(i & 3) + 1, scale=2)
        for i in range(240)
    ]

    for r in range(6000):
        for o in objs:
            if o.is_number:
                acc += o.total
            elif o.is_mul:
                acc += o.weight + o.scale
            else:
                acc += o.compute(r & 7)
            o.dynamic_tag = r & 15
            acc += o.dynamic_tag

    return acc


def train_stdlib_parsers() -> int:
    """Exercise json, sqlite3, re, html.parser, and xml.etree.ElementTree."""
    acc = 0

    # 1. JSON encode / decode
    payload = [
        {
            "id": i,
            "big": (i + 1) * 1_000_000_007,
            "name": f"record_{i}",
            "score": round(i * 0.37125, 5),
            "active": (i & 1) == 0,
            "note": None if (i % 5 == 0) else f"note {i}",
            "tags": [f"t{i & 7}", f"g{(i + 3) & 7}"],
            "meta": {"region": f"r{i & 3}", "rank": i % 100},
        }
        for i in range(160)
    ]
    for _ in range(300):
        encoded = json.dumps(payload)
        decoded = json.loads(encoded)
        acc += len(decoded) + decoded[-1]["id"]

    # 2. sqlite3 in-memory CRUD + aggregation
    conn = sqlite3.connect(":memory:")
    cur = conn.cursor()
    cur.execute(
        "CREATE TABLE events (id INTEGER PRIMARY KEY, cat TEXT, val REAL, mask INTEGER, raw BLOB)"
    )
    rows = [
        (i, f"cat_{i & 15}", (i + 1) * 0.25, (i * 1103515245) & 0x7FFFFFFF, b"bin" * (1 + (i & 3)))
        for i in range(12_000)
    ]
    cur.executemany("INSERT INTO events VALUES (?, ?, ?, ?, ?)", rows)
    conn.commit()
    for _ in range(120):
        for cat, cnt, total in cur.execute(
            "SELECT cat, COUNT(*), SUM(val) FROM events WHERE id >= ? GROUP BY cat ORDER BY cat",
            (100,),
        ):
            acc += len(cat) + cnt + int(total)
    conn.close()

    # 3. re pattern matching & substitution
    pat_word = re.compile(r"\b([a-zA-Z_][a-zA-Z0-9_]{2,16})\s*=\s*(\d+(?:\.\d+)?)\b")
    pat_tag = re.compile(r"<([a-z]+)(?:\s+[^>]*)?>([^<]*)</\1>")
    sample_text = "\n".join(
        f"alpha_{i} = {i * 3}; beta_{i} = {i}.25; <span class='x'>val_{i}</span> <em>ok_{i}</em>"
        for i in range(250)
    )
    for _ in range(200):
        for m in pat_word.finditer(sample_text):
            acc += len(m.group(1)) + len(m.group(2))
        replaced = pat_tag.sub(r"[\1:\2]", sample_text)
        acc += len(replaced)

    # 4. html.parser + xml.etree.ElementTree DOM traversal & serialization
    class MiniHTMLParser(html.parser.HTMLParser):
        def __init__(self) -> None:
            super().__init__()
            self.count = 0

        def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
            self.count += len(tag) + len(attrs)

        def handle_data(self, data: str) -> None:
            self.count += len(data)

    html_doc = (
        "<html><body><div id='main'>"
        + "".join(
            f"<article data-id='{i}'><h2>Heading {i}</h2><p>Body &amp; text {i}</p></article>"
            for i in range(120)
        )
        + "</div></body></html>"
    )
    for _ in range(250):
        parser = MiniHTMLParser()
        parser.feed(html_doc)
        parser.close()
        acc += parser.count

    xml_doc = (
        "<catalog>"
        + "".join(
            f"<item id='{i}' group='g{i & 7}'><name>Item {i}</name><price>{i}.99</price></item>"
            for i in range(200)
        )
        + "</catalog>"
    )
    for _ in range(250):
        root = ET.fromstring(xml_doc)
        for item in root.findall("item"):
            item.set("checked", "1")
            name_el = item.find("name")
            if name_el is not None and name_el.text:
                acc += len(name_el.text)
        acc += len(ET.tostring(root, encoding="unicode"))

    return acc


def train_iter23_hotpaths() -> int:
    """Train Iter 22/23 hot paths so BOLT keeps them in hot .text (not .cold.0):
    - str-subclass ASCII ''.join (markupsafe.Markup -> unicode_join_values_ascii_fast)
    - namedtuple subclass alloc/dealloc (urllib.parse.SplitResult -> subtype_dealloc)
    - zero-alloc ForIter.Dict / DictItems / DictValues / Set / FrozenSet
    - sync-completing async def + asyncio.Queue (MJ_INL_SYNC_CORO + 2-bucket generators)
    - 0/1-arg METH_VARARGS calls (call.CVarargs0 / call.CVarargs1)
    """
    acc = 0

    # 1. str-subclass ASCII ''.join (matches markupsafe.Markup in Jinja2)
    class MarkupStr(str):
        __slots__ = ()

    pieces = [
        MarkupStr(f"<div class='row-{i & 15}'>item-{i}</div>") if (i & 1) else f"<span>{i}</span>"
        for i in range(64)
    ]
    for _ in range(3000):
        joined = "".join(pieces)
        acc += len(joined)

    # 2. namedtuple subclass alloc/teardown (matches urllib.parse.SplitResult in ETL)
    SplitRec = collections.namedtuple("SplitRec", "scheme netloc path query fragment")

    class SplitRecSub(SplitRec):
        __slots__ = ()

    for i in range(40_000):
        r = SplitRecSub("https", f"h{i & 31}.example.com", "/api/v1/items", "q=1", "")
        acc += len(r.netloc) + len(r.path)

    # 3. Zero-alloc ForIter.Dict / DictItems / DictValues / Set / FrozenSet
    d_str = {f"node_{i}": i * 3 + 1 for i in range(64)}
    d_int = {i: i * 5 + 2 for i in range(64)}
    s_str = {f"edge_{i}" for i in range(64)}
    fs_str = frozenset(s_str)
    for _ in range(2500):
        for k in d_str:
            acc += len(k)
        for k, v in d_str.items():
            acc += v
        for v in d_int.values():
            acc += v
        for x in s_str:
            acc += len(x)
        for x in fs_str:
            acc += len(x)

    # 4. Sync-completing async def + asyncio.Queue (MJ_INL_SYNC_CORO)
    async def fast_add(a: int, b: int) -> int:
        return (a * 3 + b) & 0xFFFF

    async def fast_outer(n: int) -> int:
        s = 0
        for i in range(n):
            s += await fast_add(i, i & 7)
        return s

    async def run_sync_coro() -> int:
        q: asyncio.Queue[int] = asyncio.Queue(maxsize=128)
        total = await fast_outer(12_000)
        for _ in range(150):
            for i in range(64):
                await q.put(i)
            for _ in range(64):
                total += await q.get()
        return total

    acc += asyncio.run(run_sync_coro())

    # 5. 0/1-arg METH_VARARGS calls via sqlite3/struct/array C methods
    conn = sqlite3.connect(":memory:")
    cur = conn.cursor()
    cur.execute("CREATE TABLE t (x INT)")
    cur.execute("INSERT INTO t VALUES (42)")
    for _ in range(8000):
        cur.execute("SELECT x FROM t")
        row = cur.fetchone()
        if row:
            acc += row[0]
    conn.close()

    # 6. Train the 5 hot BOLT paths that previously split into .cold.0:
    #    eval_vector_value_slow (defaults+kwargs), _PyRop_DictStore,
    #    ir_tail_GetMethod_LazyDict (lazy NULL __dict__ method call),
    #    _PyAttr_FrameClaimable (megamorphic attr), _PyRop_RetireFixed.
    def fn_defaults_kw(a: int, b: int = 1, c: int = 2, *, scale: int = 3) -> int:
        return (a + b + c) * scale

    for i in range(25_000):
        acc += fn_defaults_kw(i)
        acc += fn_defaults_kw(i, 4, scale=5)
        acc += fn_defaults_kw(i, c=7)

    class LazyMethodObj:
        def ping(self, x: int) -> int:
            return x + 1

    # Fresh instances with lazy/unallocated __dict__ (hits GetMethod.LazyDict)
    lazy_objs = [LazyMethodObj() for _ in range(64)]
    for _ in range(400):
        for o in lazy_objs:
            acc += o.ping(1)

    # Megamorphic attribute reads across 8 distinct classes (hits _PyAttr_FrameClaimable)
    mega_classes = [type(f"MegaAttr{k}", (), {"tag": k, "val": k * 7}) for k in range(8)]
    mega_objs = [cls() for cls in mega_classes]
    for _ in range(4000):
        for obj in mega_objs:
            acc += obj.tag + obj.val

    # Dict stores across unicode + general + growth transitions (hits _PyRop_DictStore)
    for _ in range(2000):
        dd: dict[object, int] = {}
        for j in range(20):
            dd[f"k{j}"] = j
        for j in range(10):
            dd[(j, j & 3)] = j
        acc += len(dd)

    return acc


def train_jit_core_externs() -> int:
    """Train core-hot JIT-callable PYJIT_EXTERN helpers so BOLT places them in
    hot 2 MiB .text instead of .bolt.org.text:
      - PyValue_FromObjectBorrow, _PyRop_CompareTruth, _PyRop_SetItem
      - _PyAttr_AppendShapeSlot, _PyMethodJit_AllocInit, _PyRop_CallClassValues
      - _PyRop_BufferGet1D / _PyRop_BufferSet1D (typed 1D array loops)
      - _PyRop_EnterForGenerator (for-loop over generators)
      - _PyRop_ListSlice (list[a:b] / list[a:b:c] slicing)
      - _PyRop_MathSin / _PyRop_MathCos / _PyRop_LoadGlobal / _PyAttr_GetMethod
    """
    acc = 0

    # 1. _PyAttr_AppendShapeSlot + _PyMethodJit_AllocInit + _PyRop_CallClassValues
    class ShapePoint:
        def __init__(self, x: float, y: float, z: float) -> None:
            self.x = x
            self.y = y
            self.z = z

    class DynamicNode:
        def __init__(self, k: int) -> None:
            self.a = k
            self.b = k + 1
            if k & 1:
                self.c = k + 2
            if k & 2:
                self.d = k + 3

    pts = []
    for i in range(40_000):
        p = ShapePoint(float(i), float(i + 1), float(i + 2))
        if i < 64:
            pts.append(p)
        acc += int(p.x + p.y + p.z)

    for i in range(25_000):
        nd = DynamicNode(i)
        nd.extra = i & 7
        acc += nd.a + nd.b + nd.extra

    # 2. _PyRop_EnterForGenerator (direct for-loop over generators)
    def gen_seq(n: int):
        for i in range(n):
            yield i * 3 + 1

    for _ in range(15_000):
        for v in gen_seq(12):
            acc += v

    # 3. _PyRop_ListSlice + _PyRop_SetItem + _PyRop_CompareTruth
    src = list(range(128))
    tgt = list(range(128))
    for i in range(30_000):
        lo = i & 31
        hi = lo + 48
        sl = src[lo:hi]
        sl2 = src[lo:hi:2]
        tgt[lo] = len(sl) + len(sl2)
        if sl and sl[0] < sl[-1]:
            acc += tgt[lo]

    # 4. _PyRop_BufferGet1D / _PyRop_BufferSet1D + _PyRop_MathSin / _PyRop_MathCos
    ad = array.array("d", [i * 0.01 for i in range(512)])
    ai = array.array("i", list(range(512)))
    f_acc = 0.0
    for _ in range(60):
        for j in range(512):
            v = ad[j]
            s = math.sin(v) + math.cos(v)
            ad[j] = v + s * 1e-4
            ai[j] = ai[j] + 1
            f_acc += s
    acc += int(f_acc) + ai[0]

    # 5. Dynamic non-exact subscript / comparison / object borrow paths
    class Box:
        __slots__ = ("val",)
        def __init__(self, val: int) -> None:
            self.val = val
        def __lt__(self, other: "Box") -> bool:
            return self.val < other.val

    boxes = [Box(i & 31) for i in range(64)]
    for _ in range(2000):
        for j in range(63):
            if boxes[j] < boxes[j + 1]:
                acc += 1

    return acc


def train_bytes_and_binascii() -> int:
    """Exercise binascii codecs, base64 wrappers, and bulk bytes/bytearray kernels.

    Under Clang PGO on a large working-set binary (such as PyJIT), LLVM PGSO
    (--pgso-cutoff-instr-prof=950000) downgrades functions below the 95%
    cumulative count threshold to -Os, disabling loop/SLP SIMD vectorization,
    peeling, and loop alignment.  Training bulk C kernels on realistic 64 KiB
    buffers keeps every binascii and bytes inner loop comfortably above the
    hotness cutoff while adding <0.4s per pass.
    """
    acc = 0

    # 64 KiB binary payload + ascii85 payload containing 'z'/'y' runs and spaces
    raw_64k = bytes(range(256)) * 256
    raw_yz = (b"\x00\x00\x00\x00    " + bytes(range(32, 128))) * 600
    raw_small = bytes(range(48))

    a85_64k = binascii.b2a_ascii85(raw_64k)
    a85_yz = binascii.b2a_ascii85(raw_yz, foldspaces=True)
    b85_64k = binascii.b2a_base85(raw_64k)
    b64_64k = binascii.b2a_base64(raw_64k, newline=False)
    b32_64k = binascii.b2a_base32(raw_64k)
    hex_64k = binascii.b2a_hex(raw_64k)
    qp_64k = binascii.b2a_qp(raw_64k[:16384])
    uu_line = binascii.b2a_uu(raw_small[:45])

    # 1. ascii85 / base85 (bulk + y/z prescan + small)
    #    Match a2b_base85 / a2b_ascii85 loop counts with b2a_base85 / b2a_ascii85
    #    so their inner 4-byte emit loops exceed LLVM's 95% PGSO cutoff and stay
    #    unrolled at -O3 under dual-mode PGO profiles.
    for _ in range(1280):
        acc += len(binascii.b2a_ascii85(raw_64k))
        acc += len(binascii.b2a_base85(raw_64k))
        acc += len(binascii.a2b_ascii85(a85_64k))
        acc += len(binascii.a2b_base85(b85_64k))
    for _ in range(480):
        acc += len(binascii.a2b_ascii85(a85_yz, foldspaces=True))

    # 2. base64 / base32 / hex / qp / uu / crc32
    #    Keep per-codec loop counts well above LLVM PGSO's 95% cutoff even on
    #    dual-mode profiles: scale bulk 64 KiB loops 4x and drive 60k small
    #    padded calls so outer decode entry/trailing-pad blocks (e.g.
    #    binascii_a2b_base64_impl around static base64_decode_fast) stay hot.
    for _ in range(1440):
        acc += len(binascii.b2a_base64(raw_64k, newline=False))
        acc += len(binascii.a2b_base64(b64_64k))
    for _ in range(1920):
        acc += len(binascii.b2a_base32(raw_64k))
        acc += len(binascii.a2b_base32(b32_64k))
    for _ in range(960):
        acc += len(binascii.b2a_hex(raw_64k))
        acc += len(binascii.a2b_hex(hex_64k))
        acc += len(binascii.hexlify(raw_64k))
        acc += len(binascii.unhexlify(hex_64k))
        acc += binascii.crc32(raw_64k) & 0xFFFF
    pad_b64 = b"YWJjZA=="
    pad_b32 = binascii.b2a_base32(b"abcd")
    pad_a85 = binascii.b2a_ascii85(b"abcde")
    pad_b85 = binascii.b2a_base85(b"abcde")
    pad_hex = binascii.b2a_hex(b"abcd")
    for _ in range(60_000):
        acc += len(binascii.a2b_base64(pad_b64))
        acc += len(binascii.a2b_base32(pad_b32))
        acc += len(binascii.a2b_ascii85(pad_a85))
        acc += len(binascii.a2b_base85(pad_b85))
        acc += len(binascii.a2b_hex(pad_hex))
    for _ in range(120):
        acc += len(binascii.b2a_qp(raw_64k[:16384]))
        acc += len(binascii.a2b_qp(qp_64k))
    uu_in = raw_small[:45]
    uu_line_bt = binascii.b2a_uu(uu_in, backtick=True)
    for _ in range(240_000):
        acc += len(binascii.b2a_uu(uu_in))
        acc += len(binascii.a2b_uu(uu_line))
    for _ in range(40_000):
        acc += len(binascii.b2a_uu(uu_in, backtick=True))
        acc += len(binascii.a2b_uu(uu_line_bt))

    # 3. High-level base64 wrappers (both large & small buffers)
    for _ in range(40):
        acc += len(base64.b64decode(base64.b64encode(raw_64k)))
        acc += len(base64.urlsafe_b64decode(base64.urlsafe_b64encode(raw_64k)))
        acc += len(base64.b32decode(base64.b32encode(raw_64k)))
        acc += len(base64.b16decode(base64.b16encode(raw_64k)))
        acc += len(base64.a85decode(base64.a85encode(raw_64k)))
        acc += len(base64.b85decode(base64.b85encode(raw_64k)))
    for _ in range(2000):
        acc += len(base64.b64decode(base64.b64encode(raw_small)))
        acc += len(base64.b32decode(base64.b32encode(raw_small)))
        acc += len(base64.b16decode(base64.b16encode(raw_small)))

    # 4. Bulk bytes & bytearray C kernels (upper/lower/translate/replace/find/join)
    ascii_64k = (b"aBcDeFgHiJkLmNoPqRsTuVwXyZ0123456789_-+=,.;:/?! ") * 1365
    ba_64k = bytearray(ascii_64k)
    trans_tbl = bytes(range(255, -1, -1))
    chunks = [b"chunk_" + bytes([65 + (i % 26)]) * 32 for i in range(128)]
    for _ in range(160):
        up = ascii_64k.upper()
        lo = up.lower()
        tr = lo.translate(trans_tbl)
        acc += len(up) + len(lo) + len(tr)
        acc += len(ba_64k.upper()) + len(ba_64k.lower())
        acc += ascii_64k.count(b"XyZ") + ascii_64k.find(b"9_-+=")
        acc += len(ascii_64k.replace(b"_-+=", b"::::"))
        acc += len(b",".join(chunks))

    return acc


def _run_phases() -> int:
    t0 = time.perf_counter()
    phases = [
        ("capi_extensions", train_capi_extensions),
        ("bytes_and_binascii", train_bytes_and_binascii),
        ("generators_coroutines", train_generators_and_coroutines),
        ("caught_exceptions", train_caught_exceptions),
        ("dicts_and_sets", train_dicts_and_sets),
        ("oop_super_callex", train_oop_super_callex),
        ("stdlib_parsers", train_stdlib_parsers),
        ("iter23_hotpaths", train_iter23_hotpaths),
        ("jit_core_externs", train_jit_core_externs),
    ]
    total = 0
    for name, fn in phases:
        p0 = time.perf_counter()
        res = fn()
        dt = time.perf_counter() - p0
        total ^= res
        print(f"pgo_train: {name:24s} {dt:6.3f}s (check={res & 0xFFFFFFFF:#x})")
    elapsed = time.perf_counter() - t0
    print(f"pgo_train: TOTAL {elapsed:6.3f}s (checksum={total & 0xFFFFFFFF:#x})")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="PyJIT dual-mode PGO/BOLT trainer")
    parser.add_argument(
        "--with-pgo-tests",
        action="store_true",
        help="Run `-m test --pgo -j 8` plus both JIT=on and JIT=off training",
    )
    parser.add_argument(
        "--timeout",
        type=str,
        default="1200",
        help="Timeout passed to `python -m test --pgo`",
    )
    parser.add_argument(
        "--allow-pgo-test-failures",
        action="store_true",
        help="Continue training even if `-m test --pgo` exits non-zero",
    )
    args = parser.parse_args(argv)
    if not args.with_pgo_tests:
        return _run_phases()

    pgo_cmd = [sys.executable, "-m", "test", "--pgo", "-j", "8"]
    if args.timeout:
        pgo_cmd.append(f"--timeout={args.timeout}")
    pgo_res = subprocess.run(pgo_cmd, check=False)
    if pgo_res.returncode != 0:
        msg = f"pgo_train: `-m test --pgo` exited with code {pgo_res.returncode}"
        if args.allow_pgo_test_failures:
            print(f"WARNING: {msg} (continuing due to --allow-pgo-test-failures)", file=sys.stderr)
        else:
            print(f"ERROR: {msg}", file=sys.stderr)
            return pgo_res.returncode
    script = os.path.abspath(__file__)
    for mode_name, extra_env in (
        ("jit_on", {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"}),
        ("jit_off", {"PYTHON_JIT": "off", "PYTHON_TRACE": "off"}),
    ):
        env = dict(os.environ)
        env.update(extra_env)
        print(f"pgo_train: launching dual-mode pass ({mode_name})")
        subprocess.run([sys.executable, script], env=env, check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
