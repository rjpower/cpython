/*
 * Compile-time poison and const-correctness prelude for JIT frontend,
 * lowering, and optimization pass translation units outside the kernel tier.
 *
 * Undefines and poisons raw value-tag bitmasks (Py_OWNED_MASK,
 * _Py_IMMORTAL_FLAGS) and raw own.Close immediate bitmasks
 * (_PyJIT_CLOSE_NODRAIN, _PyJIT_CLOSE_SAFE_DEALLOC), and upgrades -Wcast-qual
 * to an error so const-laundering casts over JitInsSpan or opaque IR/CFG
 * views fail to compile under GCC and Clang.
 *
 * Included at the end of consumer headers after all CPython internal headers
 * have been parsed. Kernel-tier translation units define PYJIT_ALLOW_IR_IMPL
 * and bypass the macro poison while still keeping -Wcast-qual clean.
 */

#ifndef Py_JIT_IR_API_PASS_POISON_H
#define Py_JIT_IR_API_PASS_POISON_H

#if !defined(PYJIT_ALLOW_IR_IMPL)
#  ifdef Py_OWNED_MASK
#    undef Py_OWNED_MASK
#  endif
#  ifdef _Py_IMMORTAL_FLAGS
#    undef _Py_IMMORTAL_FLAGS
#  endif
#  ifdef _PyJIT_CLOSE_NODRAIN
#    undef _PyJIT_CLOSE_NODRAIN
#  endif
#  ifdef _PyJIT_CLOSE_SAFE_DEALLOC
#    undef _PyJIT_CLOSE_SAFE_DEALLOC
#  endif
#  ifdef _Py_SET_ASCII_STATE_SHIFT
#    undef _Py_SET_ASCII_STATE_SHIFT
#  endif
#  if defined(__GNUC__) || defined(__clang__)
#    pragma GCC poison Py_OWNED_MASK _Py_IMMORTAL_FLAGS _PyJIT_CLOSE_NODRAIN _PyJIT_CLOSE_SAFE_DEALLOC _Py_SET_ASCII_STATE_SHIFT
#  endif
#endif

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic error "-Wcast-qual"
#endif

#endif /* !Py_JIT_IR_API_PASS_POISON_H */
