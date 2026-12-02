# AI agent guidance

CPython has a [policy on the use of AI tools](https://devguide.python.org/getting-started/ai-tools/).
All use of AI tools and agents when working on or interacting with CPython
must follow it.

> [!important]
> **Primary directive**: Read the policy before making or proposing any changes.

When acting on this repository, apply the policy's core principles:

- Consider whether the change is necessary.
- Make minimal, focused changes.
- Follow existing coding style and patterns.
- Write tests that exercise the change.
- Keep backwards compatibility with prior releases in mind.

## Project documentation

The runtime's design, status and process live in the `pyjit/` directory on
branch `weaver/python-jit` of <https://github.com/rjpower/cpython>, not in
this tree. This tree keeps the internal documentation of the code in
[InternalDocs](InternalDocs/README.md): values, the interpreter, frames, the
compiler and the trace passes. The register IR and the tracing JIT are
described in `InternalDocs/interpreter.md` and `InternalDocs/trace_passes.md`.
