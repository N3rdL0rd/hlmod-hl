#include "mod_loader.h"
#include <string.h>

#include <hlmod.h>
#include <hlmod_embedded.h>
#include <stdio.h>

/**
 * @brief Calls a Python function from a script string to determine the mod load order.
 *
 * @param mods_dir The directory where the .py mod files are located.
 * @param resolution A pointer to a PyObject* that will receive the resolver's result dict
 * (`order`, `skipped`, `report`, ...).
 * @return 1 on success (and resolution is populated), 0 on failure; a failure message
 * has been printed. The caller is responsible for DECREF'ing the returned dict.
 */
int get_mod_load_order(const char *mods_dir, PyObject **resolution) {
    *resolution = NULL;
    PyObject *module = PyImport_AddModule("_hlmod_mod_sorter");
    if (module == NULL) goto error;
    PyObject *compiled = Py_CompileString(hlmod_mod_sorter_source, "<hlmod>/mod_sorter.py", Py_file_input);
    if (compiled == NULL) goto error;
    PyObject *globals = PyModule_GetDict(module);
    PyObject *result = PyEval_EvalCode(compiled, globals, globals);
    Py_DECREF(compiled);
    if (result == NULL) goto error;
    Py_DECREF(result);
    result = PyObject_CallMethod(module, "resolve_mod_order", "ss", mods_dir, HLMOD_VERSION);
    if (result == NULL) goto error;
    if (!PyDict_Check(result)) {
        Py_DECREF(result);
        PyErr_SetString(PyExc_TypeError, "Mod resolver did not return a dictionary");
        goto error;
    }
    PyObject *status = PyDict_GetItemString(result, "status");
    PyObject *order = PyDict_GetItemString(result, "order");
    if (status != NULL && PyUnicode_Check(status) && PyUnicode_CompareWithASCIIString(status, "ok") == 0) {
        if (order != NULL && PyList_Check(order)) {
            *resolution = result;
            return 1;
        }
        PyErr_SetString(PyExc_TypeError, "Mod resolver did not return a load-order list");
    } else {
        /* A framework mod cannot load: print the resolver's own report, no traceback. */
        PyObject *message = PyDict_GetItemString(result, "message");
        const char *text = message != NULL && PyUnicode_Check(message) ? PyUnicode_AsUTF8(message) : NULL;
        fprintf(stderr, "[hlmod] Failed to resolve mod load order:\n%s\n", text != NULL ? text : "(no message)");
        PyErr_Clear();
        Py_DECREF(result);
        return 0;
    }
    Py_DECREF(result);
error:
    fprintf(stderr, "[hlmod] Failed to resolve mod load order:\n");
    PyErr_Print();
    return 0;
}

/**
 * @brief Loads and initializes a Python mod within its ownership scope.
 */
bool load_mod(PyObject *framework, PyObject *info) {
    PyObject *id = PyDict_GetItemString(info, "id");
    PyObject *name = PyDict_GetItemString(info, "name");
    PyObject *dependencies = PyDict_GetItemString(info, "dependencies");
    if (id == NULL || name == NULL || dependencies == NULL) {
        PyErr_SetString(PyExc_ValueError, "Incomplete mod resolver entry");
        PyErr_Print();
        return false;
    }
    const char *module_name = PyUnicode_AsUTF8(name);
    if (module_name == NULL) { PyErr_Print(); return false; }
    printf("    -> Loading `%s`\n", module_name);
    PyObject *version = PyDict_GetItemString(info, "version");
    PyObject *requirements = PyDict_GetItemString(info, "requirements");
    PyObject *resolved = PyDict_GetItemString(info, "resolved");
    if (version == NULL) version = Py_None;
    if (requirements == NULL) requirements = Py_None;
    if (resolved == NULL) resolved = Py_None;
    PyObject *mod = PyObject_CallMethod(framework, "load_mod", "OOOOOO", id, name, dependencies, version,
                                        requirements, resolved);
    if (mod == NULL) {
        fprintf(stderr, "[hlmod] Failed to load mod '%s' - aborting startup:\n", module_name);
        PyErr_Print();
        return false;
    }
    Py_DECREF(mod);
    return true;
}

static PyObject *path_to_py(const pchar *file) {
#ifdef HL_WIN
    return PyUnicode_FromWideChar((const wchar_t *)file, -1);
#else
    return PyUnicode_DecodeFSDefault((const char *)file);
#endif
}

/* Returns a PyMem-allocated native path for `text`, or NULL with an exception set. */
static pchar *path_from_py(PyObject *text) {
#ifdef HL_WIN
    return (pchar *)PyUnicode_AsWideCharString(text, NULL);
#else
    PyObject *bytes = PyUnicode_EncodeFSDefault(text);
    if (bytes == NULL) return NULL;
    char *source = NULL;
    Py_ssize_t length = 0;
    if (PyBytes_AsStringAndSize(bytes, &source, &length) < 0) { Py_DECREF(bytes); return NULL; }
    char *copy = (char *)PyMem_Malloc((size_t)length + 1);
    if (copy != NULL) { memcpy(copy, source, (size_t)length); copy[length] = 0; }
    Py_DECREF(bytes);
    return copy;
#endif
}

bool hlmod_prepare_bytecode(const pchar *file, const char *mods_dir, pchar **patched_file, char *original_sha) {
    *patched_file = NULL;
    original_sha[0] = 0;

    /* modcore lives in the mods directory, which is not on sys.path yet. */
    PyObject *sys_path = PySys_GetObject("path");
    PyObject *mods_path = PyUnicode_FromString(mods_dir);
    if (sys_path == NULL || mods_path == NULL) { Py_XDECREF(mods_path); PyErr_Print(); return true; }
    int present = PySequence_Contains(sys_path, mods_path);
    if (present == 0) PyList_Append(sys_path, mods_path);
    Py_DECREF(mods_path);

    PyObject *module = PyImport_ImportModule("modcore._patches");
    if (module == NULL) {
        fprintf(stderr, "[hlmod] Bytecode patching is unavailable (could not import modcore._patches); "
                        "launching unpatched:\n");
        PyErr_Print();
        return true;
    }
    PyObject *py_file = path_to_py(file);
    PyObject *result = py_file == NULL ? NULL : PyObject_CallMethod(module, "prepare", "Os", py_file, mods_dir);
    Py_XDECREF(py_file);
    Py_DECREF(module);
    if (result == NULL || !PyDict_Check(result)) {
        fprintf(stderr, "[hlmod] Bytecode patching failed; launching unpatched:\n");
        if (PyErr_Occurred()) PyErr_Print();
        Py_XDECREF(result);
        return true;
    }

    PyObject *abort_message = PyDict_GetItemString(result, "abort");
    if (abort_message != NULL && abort_message != Py_None) {
        Py_DECREF(result);
        return false; /* `prepare` already printed why */
    }
    PyObject *path = PyDict_GetItemString(result, "path");
    PyObject *sha = PyDict_GetItemString(result, "original_sha256");
    if (path != NULL && PyUnicode_Check(path) && sha != NULL && PyUnicode_Check(sha)) {
        const char *sha_text = PyUnicode_AsUTF8(sha);
        pchar *copy = path_from_py(path);
        if (sha_text != NULL && strlen(sha_text) == 64 && copy != NULL) {
            memcpy(original_sha, sha_text, 65);
            *patched_file = copy;
        } else {
            PyMem_Free(copy);
            PyErr_Clear();
        }
    }
    Py_DECREF(result);
    return true;
}
