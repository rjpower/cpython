/* Rows of the GlobalRead family's recipes (Python/register_ops/names.rop).

   A recipe is the evidence of one site: the keys versions of the frame's
   globals (and builtins) with the index of the name in the keys.  A keys
   object has one owner and a version that is never reused, so a match names
   the dictionary the specializer saw. */

#ifndef Py_INTERNAL_GLOBAL_RECIPE_H
#define Py_INTERNAL_GLOBAL_RECIPE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_dict.h"          // DK_UNICODE_ENTRIES()
#include "pycore_feedback.h"      // _PyFbGlobal
#include "pycore_frame.h"         // _PyInterpreterFrame

typedef struct {
    uint32_t globals_version;
    uint32_t builtins_version;     // zero for a module-level name
    uint32_t index;
} _PyGlobalRecipe;

/* The position of the case among the cases of classify_global: module,
   builtin, none */
PyAPI_FUNC(int) _PyGlobal_Classify(_PyInterpreterFrame *frame, _PyInstr *site,
                                   const _PyFbGlobal *fb, PyObject *name,
                                   _PyGlobalRecipe *recipe);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_GLOBAL_RECIPE_H */
