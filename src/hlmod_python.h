#ifndef HLMOD_PYTHON_H
#define HLMOD_PYTHON_H
#include "hlmod.h"

#if defined(HL_VCC)
#include <intrin.h>
#endif

/* Publication helpers for the no-GIL JIT path; writers otherwise hold the GIL. */
static inline int hlmod_atomic_load_int(int *value) {
#if defined(HL_VCC)
    return (int)_InterlockedCompareExchange((long volatile *)value, 0, 0);
#else
    return __atomic_load_n(value, __ATOMIC_ACQUIRE);
#endif
}

static inline void hlmod_atomic_store_int(int *value, int next) {
#if defined(HL_VCC)
    _InterlockedExchange((long volatile *)value, next);
#else
    __atomic_store_n(value, next, __ATOMIC_RELEASE);
#endif
}

int hlmod_hook_registry_init(int count);
void hlmod_hook_registry_shutdown(void);
bool hlmod_hook_registered(int findex);
/* Returns an owned reference, or NULL without an exception. Requires the GIL. */
PyObject *hlmod_hook_callback(int findex);
PyObject *hlmod_py_unregister_hook(PyObject *self, PyObject *args);
PyObject *hlmod_py_register_hook(PyObject *self, PyObject *args);
/* Take/format Python error under GIL; throw only after cleanup and GIL release. */
char *hlmod_python_take_error(void);
/* Takes ownership of `error`. Applies the on_uncaught_error policy
   (hlmod_uncaught.c): throws an HL exception and does not return, except under
   `continue` for an error nothing would receive, where it returns true and the
   caller must produce a default result instead. */
bool hlmod_python_throw_error(char *error);
/* Python -> Haxe calls that end in a Haxe exception raise it into Python through
   hlmod_python_raise_haxe: a RuntimeError that remembers the HL exception (requires
   the GIL). When such an error escapes the Python callback unchanged,
   hlmod_python_game_exception (GIL held, error indicator set; call before
   hlmod_python_take_error) stores the HL exception in `*slot` and roots it, or leaves
   it NULL for an error Python itself made. The caller then passes the slot and the
   formatted error text to hlmod_python_rethrow_game, which never returns: the game's
   own exception travels through the hook chain untouched in every on_uncaught_error
   mode. */
void hlmod_python_raise_haxe(vdynamic *exception);
void hlmod_python_game_exception(vdynamic **slot);
void hlmod_python_rethrow_game(vdynamic **slot, char *error);

/* Marks a Python->Haxe call made through hl_dyn_call_safe so a throw that lands
   on its trap is recognised as received by Python. Enter before the call, leave after. */
typedef struct HlCallFrame {
    hl_trap_ctx *outer;
    struct HlCallFrame *previous;
} HlCallFrame;
void hlmod_call_frame_enter(HlCallFrame *frame);
void hlmod_call_frame_leave(HlCallFrame *frame);
/* Number of times this thread entered an original function through a hook. */
extern THREAD_LOCAL unsigned g_original_calls;
void hlmod_uncaught_init(void);

PyObject *hlmod_python_proxy(void *ptr);
PyObject *hlmod_python_type(hl_type *type);
PyObject *hlmod_py_create_subclass(PyObject *, PyObject *);
PyObject *hlmod_py_alloc_obj(PyObject *, PyObject *);
PyObject *hlmod_py_bind_instance(PyObject *, PyObject *);
PyObject *hlmod_py_init_obj(PyObject *, PyObject *);
vdynamic *hlmod_python_alloc_obj(hl_type *);
extern THREAD_LOCAL int hlmod_python_bypass;
int hlmod_python_traverse(void **slot, visitproc visit, void *arg);
void hlmod_python_clear(void **slot);
void hlmod_python_dispose(void);
PyObject *hlmod_py_make_callback(PyObject *, PyObject *);
void *hlmod_python_callback(PyObject *callable, hl_type *signature);
PyObject *hlmod_py_make_dynamic_callback(PyObject *, PyObject *, PyObject *);
vclosure *hlmod_python_dynamic_callback(PyObject *callable, int arity);
void hlmod_python_root(void **slot, bool add);
void hlmod_python_retain(void);
int hlmod_python_dispatch(int findex, int nargs, void **args);
int hlmod_python_init(void);
void hlmod_python_shutdown(void);
/* JIT adapter entry: all arguments are value slots, including pointer arguments. */
void hlmod_python_invoke(void *context, void **slots, vdynamic *result);
#endif
