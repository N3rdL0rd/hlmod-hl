#ifndef HLMOD_MOD_LOADER_H
#define HLMOD_MOD_LOADER_H
#include <Python.h>
#include "platform.h"
#include <stdbool.h>

/* Runs the embedded mod resolver script against `mods_dir`, populating
 * `*load_order_list` with a dependency-ordered list of mod info dicts on
 * success. Returns 1 on success, 0 on failure (with a Python exception
 * already printed). The caller owns the returned list reference. */
int get_mod_load_order(const char *mods_dir, PyObject **load_order_list);

/* Loads and initializes one Python mod, described by a `{"id", "name",
 * "dependencies"}` dict from `get_mod_load_order`, within its ownership
 * scope in `framework` (the imported `modcore` module). */
bool load_mod(PyObject *framework, PyObject *info);

/* Pre-launch bytecode patching (see `modcore._patches`). Applies enabled
 * mods' `.hlpatch` files to a cached copy of the bytecode at `file`.
 * On success returns true; `*patched_file` is then either NULL (load `file`
 * as is) or a PyMem_Malloc'd path to load instead (free with PyMem_Free),
 * and `original_sha` (65 bytes) is set to the unpatched file's SHA-256 when a
 * patched copy is used. Returns false when a required patch failed and the
 * game must not start (a message has already been printed). Problems with
 * the patching machinery itself are reported and the original is used. */
bool hlmod_prepare_bytecode(const pchar *file, const char *mods_dir, pchar **patched_file, char *original_sha);

#endif // HLMOD_MOD_LOADER_H
