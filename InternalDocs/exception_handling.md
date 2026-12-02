Description of exception handling
---------------------------------

Python uses a technique known as "zero-cost" exception handling, which
minimizes the cost of supporting exceptions. In the common case (where
no exception is raised) the cost is reduced to zero (or close to zero).
The cost of raising an exception is increased, but not by much.

The following code:

```python
try:
    g(0)
except:
    res = "fail"

```

compiles into intermediate code like the following:

```python
                  RESUME                   0

     1            SETUP_FINALLY            8 (to L1)

     2            LOAD_NAME                0 (g)
                  PUSH_NULL
                  LOAD_CONST               0 (0)
                  CALL                     1
                  POP_TOP
                  POP_BLOCK

    --   L1:      PUSH_EXC_INFO

     3            POP_TOP

     4            LOAD_CONST               1 ('fail')
                  STORE_NAME               1 (res)
```

`SETUP_FINALLY` and `POP_BLOCK` are pseudo-instructions. This means
that they can appear in intermediate code but they are not bytecode
instructions. `SETUP_FINALLY` specifies that henceforth, exceptions
are handled by the code at label L1. The `POP_BLOCK` instruction
reverses the effect of the last `SETUP` instruction, so that the
active exception handler reverts to what it was before.

`SETUP_FINALLY` and `POP_BLOCK` have no effect when no exceptions
are raised. The idea of zero-cost exception handling is to replace
these pseudo-instructions by metadata which is stored alongside the
bytecode, and which is inspected only when an exception occurs.
This metadata is the exception table, and it is stored in the code
object's `co_exceptiontable` field.

When the pseudo-instructions are translated into bytecode,
`SETUP_FINALLY` and `POP_BLOCK` are removed, and the exception
table is constructed, mapping each instruction to the exception
handler that covers it, if any. Instructions which are not
covered by any exception handler within the same code object's
bytecode, do not appear in the exception table at all.

For the code object in our example above, the table has a single
entry specifying that all instructions that were between the
`SETUP_FINALLY` and the `POP_BLOCK` are covered by the exception
handler located at label `L1`.

Handling Exceptions
-------------------

The interpreter runs the register IR, which has its own exception table
(see [the format](#format-of-the-exception-table)). When an exception
occurs, the handler jumps to the routine `process_error`, which calls
`_PyEval_ProcessError()` in [Python/ceval.c](../Python/ceval.c). It
looks up the offset of the current word in the table with
`get_frame_exception_handler()` in [Python/ceval.h](../Python/ceval.h).
If it finds a handler, control flow transfers to it. Otherwise, the
exception bubbles up to the caller, and the caller's frame is
checked for a handler covering the call word. This
repeats until a handler is found or the topmost frame is reached.
If no handler is found, the evaluator returns NULL to its C caller.
During unwinding, the traceback is constructed as each frame is added
to it by `PyTraceBack_Here()`, which is in
[Python/traceback.c](../Python/traceback.c).

Along with the location of an exception handler, each entry of the
exception table also contains the frame slot that receives the exception,
a boolean `lasti` value, which indicates whether the instruction
offset of the raising instruction should be stored in the slot below it,
and the index of an ingress recipe. A temporary that is not live holds NULL,
so the frame needs no stack pointer.

Handling an exception, once an exception table entry is found, consists
of the following steps:

1. apply the recipe, if any: it moves each value that the handler needs to
   its home, releasing what the home held (`_PyFrame_ApplyRecipe()`).
2. release the temporaries from the handler's first slot (the `lasti` slot,
   or else the exception's) up, leaving NULL.
3. if `lasti` is true, then store the offset that the exception was raised
   at in the slot below the exception's, as an index value.
4. store the exception in its slot.
5. jump to the handler's word and resume execution.

If no entry covers the instruction, every temporary is released.


Reraising Exceptions and `lasti`
--------------------------------

The purpose of storing `lasti` in a slot is for cases where an exception
needs to be re-raised, and be associated with the original instruction that
raised it. This happens, for example, at the end of a `finally` block, when
any in-flight exception needs to be propagated on. As the frame's instruction
pointer now points into the finally block, a `RERAISE` instruction
(with `oparg > 0`) sets it to the `lasti` value from its slot.

Format of the exception table
-----------------------------

Conceptually, the exception table consists of a sequence of 5-tuples:

1. `start-offset` (inclusive)
2. `end-offset` (exclusive)
3. `target`
4. `exception-slot`
5. `push-lasti` (boolean)

The compiler builds this table, and `co_exceptiontable` holds it, with
offsets and lengths in code units of the stack bytecode. When a code object
is lowered to the IR, the table is rewritten in units of IR words with the
same encoding, and each entry gains a sixth value, the index of its ingress
recipe (0 for none). The runtime reads the IR table. The encoding below
applies to both; the recipe follows `slot<<1+lasti` as one more varint.

We want the format to be compact, but quickly searchable.
For it to be compact, it needs to have variable sized entries so that we can store common (small) offsets compactly, but handle large offsets if needed.
For it to be searchable quickly, we need to support binary search giving us `log(n)` performance in all cases.
Binary search typically assumes fixed size entries, but that is not necessary, as long as we can identify the start of an entry.

It is worth noting that the size (end-start) is always smaller than the end, so we encode the entries as:
`start, size, target, slot, push-lasti`.

Also, sizes are limited to `2**30` as the code length cannot exceed `2**31` and each code unit takes 2 bytes.
It also happens that the slot is generally quite small.

So, we need to encode:

```
start   (up to 30 bits)
size    (up to 30 bits)
target  (up to 30 bits)
slot    (up to 12 bits)
lasti   (1 bit)
```

We need a marker for the start of the entry, so the first byte of entry will have the most significant bit set.
Since the most significant bit is reserved for marking the start of an entry, we have 7 bits per byte to encode offsets.
Encoding uses a standard varint encoding, but with only 7 bits instead of the usual 8.
The 8 bits of a byte are (msb left) `SXdddddd` where `S` is the start bit. `X` is the extend bit meaning that the next byte is required to extend the offset.

In addition, we combine `slot` and `lasti` into a single value, `((slot<<1)+lasti)`, before encoding.

For example, the exception entry:

```
start:              20
end:                28
target:             100
slot:               3
lasti:              False
```

is encoded by first converting to the more compact four value form:

```
start:              20
size:               8
target:             100
slot<<1+lasti:      6
```

which is then encoded as:

```
148     (MSB + 20 for start)
8       (size)
65      (Extend bit + 1)
36      (Remainder of target, 100 == (1<<6)+36)
6
```

for a total of five bytes.

The code to construct the exception table is in `assemble_exception_table()`
in [Python/assemble.c](../Python/assemble.c).

The interpreter's function to lookup the table by word offset is
`get_exception_handler()` in [Python/ceval.h](../Python/ceval.h).
The Python function `_parse_exception_table()` in [Lib/dis.py](../Lib/dis.py)
returns the exception table content as a list of namedtuple instances.

Exception Chaining Implementation
---------------------------------

[Exception chaining](https://docs.python.org/dev/tutorial/errors.html#exception-chaining)
refers to setting the `__context__` and `__cause__` fields of an exception as it is
being raised. The `__context__` field is set by `_PyErr_SetObject()` in
[Python/errors.c](../Python/errors.c) (which is ultimately called by all
`PyErr_Set*()` functions).  The `__cause__` field (explicit chaining) is set by
the `RAISE_VARARGS` bytecode.
