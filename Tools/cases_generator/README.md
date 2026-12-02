# Tooling to generate the interpreter

The interpreter's behavior is defined by the register instruction arms in
`Python/register_ops/**/*.rop`. The stack ops that `co_code` and `.pyc` files
hold are data, in `stack_ops.py`: transport that the translator lowers to
register instructions.

What's currently here:

- `rop_syntax.py`, `rop_model.py`, `rop_check.py`, `rop_verify.py`,
  `rop_catalog.py`: the definition language,
  its checker and the declared catalogs
- `rop_eval.py`, `rop_eval_table.py`: the reference evaluator, a graph
  interpreter checked against the build, and the C tables it reads
- `rop_expand.py`: macro expansion and fact propagation over checked arm
  graphs, shared by the C lowering, the templates and the evaluator
- `rop_facts.py`, `rop_layouts.py`, `rop_alloc.py`, `rop_bind.py`: facts and
  what they imply, the C struct layouts that bodies read, implicit allocation
  failure, and bindings of module functions to bodies
- `rop_print.py`: prints the checked model back as `.rop` source
- `rop_cgen.py`: lowering of the checked definitions to C
- `rop_generator.py`: writes the interpreter cases, the completion arms of
  `gen_return`, the dispatch tables, the stencil declarations,
  `Include/internal/pycore_rop_metadata.h`, and
  `Include/internal/pycore_rop_macros.h`, the macros declared `c SYMBOL` as
  C functions for the runtime C that calls them
- `rop_templates.py`, `rop_record.py`, `rop_trace_ops.py`: the tracing JIT's
  templates (`Python/generated_trace_templates.h`), the path log's entries and
  the trace op table (`Python/generated_trace_ops.c.h`)
- `rop_differential.py`: compares the reference evaluator with the build's own
  arms
- `ir_metadata_generator.py`: writes the handler formats and other tables of
  the register IR to `Include/internal/pycore_ir_metadata.h`
- `regcfg_metadata_generator.py`: writes the translator's rows of the stack
  ops to `Include/internal/pycore_regcfg_metadata.h`
- `handler_table.py`, `ir_arms.py`: the handler ids, which are dense and
  independent of the stack opcodes
- `stack_ops.py`: the stack ops, their pinned numbers and the translator's rows
- `opcode_id_generator.py`, `opcode_metadata_generator.py`,
  `py_metadata_generator.py`: write the opcode ids and metadata from
  `stack_ops.py`
- `lexer.py`, `cwriter.py`, `generators_common.py`: helpers

`make regen-cases` runs the generators.
