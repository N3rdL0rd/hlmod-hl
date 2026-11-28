#ifndef HLMOD_MOD_LOADER_H
#define HLMOD_MOD_LOADER_H
#include <Python.h>
#include "platform.h"
#include <stdbool.h>

/* Runs the embedded mod resolver script against `mods_dir`, populating
 * `*resolution` with the resolver's result dict on success: `order` (a
 * dependency-ordered list of mod info dicts), `skipped` (mods whose
 * requirements are unmet, with reasons) and `report` (a printable banner).
 * Returns 1 on success, 0 on failure (a message has already been printed;
 * failure means the framework mod `modcore` cannot load). The caller owns the
 * returned reference. */
int get_mod_load_order(const char *mods_dir, PyObject **resolution);

/* Loads and initializes one Python mod, described by a `{"id", "name",
 * "dependencies", "version", "requirements", "resolved"}` dict from `get_mod_load_order`, within its ownership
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
