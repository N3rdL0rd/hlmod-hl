/*
 * Uncaught Python errors inside the game.
 *
 * A Python callback that raises (and that nothing in Python catches) is turned
 * into an HL exception by hlmod_python_throw_error. Whether anything receives
 * it is only decidable here: if the innermost HL trap belongs to a
 * Python->Haxe call (hlmod_invoke), Python gets it back as a RuntimeError;
 * otherwise it is thrown into the game, and this file applies the
 * `on_uncaught_error` policy (docs/known-issues.md, docs/configuration.md):
 *
 *   1. The complete Python traceback and the HL stack are written to stderr
 *      before the exception is thrown, so before any game handler can hang.
 *   2. `continue` swallows the error here (the caller returns a default).
 *      `propagate` / `exit` throw it and are completed from hl_throw's hook
 *      once the exception has no Haxe catch left and is about to reach the
 *      game's top-level handler: `exit` writes the crash report and _exit()s,
 *      `propagate` arms a watchdog for the thread.
 *   3. The watchdog is a plain OS thread (no GIL, no GC, no HL). It fires only
 *      for an armed thread that neither installs an error handler again (the
 *      game's main loop resumed) nor exits within the timeout; the report text
 *      it writes was built before arming.
 *
 * The policy covers errors that ORIGINATE IN PYTHON only. An exception the
 * game's own code threw (seen by Python as the RuntimeError that
 * hlmod_python_raise_haxe builds around a failed Python->Haxe call, e.g.
 * `call_original`) is tagged with the HL exception it carries; when that very
 * error leaves the hook chain, the bridge rethrows the HL exception untouched in
 * every mode (hlmod_python_rethrow_game), so a mod that merely hooks a function
 * never changes whether the game's own `catch` sees its exceptions.
 */
#include "game_profiles.h"
#include "hlmod_internal.h"
#include <hlmod_python.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef HL_WIN
#	undef _GUID /* hl.h type-signature macro vs windows.h GUID */
#	include <windows.h>
#	include <io.h>
#	include <fcntl.h>
#	include <sys/stat.h>
/* `path` is UTF-8 (it comes from Python); the ANSI _open() would fail for a non-ASCII user name. */
static int hlmod_open_utf8(const char *path) {
    wchar_t wide[1300];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)(sizeof wide / sizeof wide[0])) == 0) return -1;
    return _wopen(wide, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
}
#	define HLMOD_OPEN(path) hlmod_open_utf8(path)
#	define HLMOD_WRITE _write
#	define HLMOD_CLOSE _close
#else
#	include <fcntl.h>
#	include <pthread.h>
#	include <unistd.h>
#	define HLMOD_OPEN(path) open(path, O_WRONLY | O_CREAT | O_EXCL, 0644)
#	define HLMOD_WRITE write
#	define HLMOD_CLOSE close
#endif

/* Exported by libhl (std/error.c) but not declared in hl.h. */
HL_API int hl_call_stack_raw(varray *arr);
HL_API uchar *hl_resolve_symbol(void *addr, uchar *out, int *outSize);

#define EXIT_CODE 70 /* EX_SOFTWARE */
#define MAX_PENDING 8
#define MAX_ARMED 4

enum { MODE_PROPAGATE = 0, MODE_EXIT = 1, MODE_CONTINUE = 2 };
static const char *const mode_names[] = {"propagate", "exit", "continue"};

THREAD_LOCAL unsigned g_original_calls = 0;

/* ---- tiny portable helpers ------------------------------------------- */

static volatile int g_lock;
static void ms_sleep(int ms) {
#ifdef HL_WIN
    Sleep(ms);
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}
static void lock(void) {
#ifdef HL_VCC
    while (_InterlockedExchange((long volatile *)&g_lock, 1)) ms_sleep(1);
#else
    while (__atomic_exchange_n(&g_lock, 1, __ATOMIC_ACQUIRE)) ms_sleep(1);
#endif
}
static void unlock(void) {
#ifdef HL_VCC
    _InterlockedExchange((long volatile *)&g_lock, 0);
#else
    __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE);
#endif
}
static long long mono_ms(void) {
#ifdef HL_WIN
    return (long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}
static void raw_stderr(const char *text) {
    HLMOD_WRITE(2, text, (unsigned)strlen(text));
}

typedef struct { char *data; size_t length, capacity; } Text;
static void text_add(Text *t, const char *format, ...) {
    va_list args;
    for (;;) {
        va_start(args, format);
        size_t room = t->capacity - t->length;
        int needed = vsnprintf(t->data ? t->data + t->length : NULL, room, format, args);
        va_end(args);
        if (needed < 0) return;
        if ((size_t)needed < room) { t->length += (size_t)needed; return; }
        size_t capacity = t->capacity ? t->capacity * 2 : 1024;
        while (capacity - t->length <= (size_t)needed) capacity *= 2;
        char *grown = realloc(t->data, capacity);
        if (!grown) return;
        t->data = grown;
        t->capacity = capacity;
    }
}

/* ---- state ------------------------------------------------------------ */

typedef struct {
    vdynamic *exc; /* GC root; identity only, never dereferenced as the error itself */
    char *text, *stack;
    int thread_id;
} Pending;

typedef struct {
    bool active;
    int thread_id;
    long long deadline;
    char *report;
} Armed;

static Pending g_pending[MAX_PENDING];
static unsigned g_pending_next;
static Armed g_armed[MAX_ARMED];
static int g_mode = MODE_PROPAGATE;
static int g_watchdog_ms = 10000;
static char g_watchdog_source[128] = "default"; /* where g_watchdog_ms came from; guarded by lock */
static char g_crash_dir[1024] = ".";
static char *g_context; /* mods list etc., pushed by modcore; guarded by lock */
static volatile int g_watchdog_started;
static THREAD_LOCAL HlCallFrame *g_call_frames;

static int current_mode(void) { return hlmod_atomic_load_int(&g_mode); }
static int current_thread_id(void) {
    hl_thread_info *t = hl_get_thread();
    return t ? t->thread_id : -1;
}

/* ---- Python -> Haxe call frames -------------------------------------- */

void hlmod_call_frame_enter(HlCallFrame *frame) {
    hl_thread_info *t = hl_get_thread();
    frame->outer = t ? t->trap_current : NULL;
    frame->previous = g_call_frames;
    g_call_frames = frame;
}

void hlmod_call_frame_leave(HlCallFrame *frame) {
    g_call_frames = frame->previous;
}

/* True when the innermost HL trap is the one hlmod_invoke's hl_dyn_call_safe set:
   an exception thrown now lands back in Python. */
static bool python_receives(hl_thread_info *t) {
    HlCallFrame *frame = g_call_frames;
    return frame && t && t->trap_current && t->trap_current->prev == frame->outer;
}

/* ---- report ------------------------------------------------------------ */

static char *format_stack(void) {
    Text out = {0};
    varray *frames = hl_alloc_array(&hlt_bytes, 128);
    int count = frames ? hl_call_stack_raw(frames) : 0;
    for (int i = 0; i < count; i++) {
        void *address = hl_aptr(frames, void *)[i];
        uchar symbol[512];
        int size = 512;
        uchar *name = hl_resolve_symbol(address, symbol, &size);
        if (name) text_add(&out, "  %s\n", hl_to_utf8(name));
        else text_add(&out, "  @%p\n", address);
    }
    if (!out.data) return strdup("  (no HL stack available)\n");
    return out.data;
}

/* Lines of a formatted Python error that name the hook (and mod) it passed through:
   `_invoke` adds the note "Hook findex N, mod 'id'" to every exception leaving a hook. */
static bool add_hook_notes(Text *out, const char *error, const char *prefix) {
    bool any = false;
    for (const char *line = error; *line;) {
        const char *end = strchr(line, '\n');
        size_t length = end ? (size_t)(end - line) : strlen(line);
        if (length >= 11 && strncmp(line, "Hook findex", 11) == 0) {
            text_add(out, "%s%.*s\n", prefix, (int)length, line);
            any = true;
        }
        line += length + (end ? 1 : 0);
    }
    return any;
}

static char *build_report(const Pending *error, int mode, int watchdog_ms) {
    Text out = {0};
    time_t now = time(NULL);
    struct tm local;
#ifdef HL_WIN
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char stamp[64];
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local);
    char source[sizeof g_watchdog_source];
    lock();
    char *context = g_context ? strdup(g_context) : NULL;
    memcpy(source, g_watchdog_source, sizeof source);
    unlock();
    text_add(&out, "hlmod version: %s\n", HLMOD_VERSION);
    text_add(&out, "bytecode sha256: %s\n", g_code_sha256[0] ? g_code_sha256 : "(unknown)");
    text_add(&out, "error time: %s\n", stamp);
    text_add(&out, "thread: %d\n", error->thread_id);
    text_add(&out, "origin: Python (code run by hlmod), not an exception of the game itself\n");
    text_add(&out, "on_uncaught_error: %s (watchdog %d ms, from %s)\n\n", mode_names[mode], watchdog_ms, source);
    text_add(&out, "loaded mods:\n%s\n", context ? context : "  (unknown)\n");
    text_add(&out, "Python error (origin: Python):\n%s\n", error->text);
    Text hooks = {0};
    if (add_hook_notes(&hooks, error->text, "  ")) text_add(&out, "Mod hooks on the stack:\n%s\n", hooks.data);
    else text_add(&out, "Mod hooks on the stack: none (a callback, override or other Python code Haxe called)\n\n");
    free(hooks.data);
    text_add(&out, "HL stack at the point of the error:\n%s", error->stack);
    free(context);
    return out.data;
}

/* Safe to call from the watchdog thread: no GIL, no GC, no HL allocation. */
static void write_report(const char *reason, const char *body) {
    char path[1200], note[1400];
    time_t now = time(NULL);
    struct tm local;
#ifdef HL_WIN
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", &local);
    int fd = -1;
    for (int attempt = 0; attempt < 100 && fd < 0; attempt++) {
        if (attempt) snprintf(path, sizeof path, "%s/hlmod_crash_%s_%d.txt", g_crash_dir, stamp, attempt);
        else snprintf(path, sizeof path, "%s/hlmod_crash_%s.txt", g_crash_dir, stamp);
        fd = HLMOD_OPEN(path);
    }
    if (fd < 0) {
        raw_stderr("[hlmod] Could not create a crash report file; the report follows.\n");
        raw_stderr(reason); raw_stderr("\n");
        raw_stderr(body);
        return;
    }
    char header[512];
    snprintf(header, sizeof header, "hlmod crash report\n==================\nreason: %s\n", reason);
    HLMOD_WRITE(fd, header, (unsigned)strlen(header));
    HLMOD_WRITE(fd, body, (unsigned)strlen(body));
    HLMOD_CLOSE(fd);
    snprintf(note, sizeof note, "[hlmod] %s - crash report written to %s\n", reason, path);
    raw_stderr(note);
}

/* ---- watchdog ---------------------------------------------------------- */

#ifdef HL_WIN
static DWORD WINAPI watchdog_main(void *unused) {
#else
static void *watchdog_main(void *unused) {
#endif
    (void)unused;
    for (;;) {
        ms_sleep(50);
        long long now = mono_ms();
        char *report = NULL;
        lock();
        for (int i = 0; i < MAX_ARMED; i++) {
            if (g_armed[i].active && now >= g_armed[i].deadline) {
                /* Take ownership under the lock: disarm_thread()/arm() free an armed entry's report, and a
                   handler that returns just as the deadline passes must not free it under write_report(). */
                report = g_armed[i].report;
                g_armed[i].report = NULL;
                g_armed[i].active = false;
                break;
            }
        }
        unlock();
        if (report) {
            /* The report is never freed here: this process is about to die. */
            write_report("watchdog: the game's error handler did not return in time", report);
            _exit(EXIT_CODE);
        }
    }
}

static void start_watchdog(void) {
    if (g_watchdog_started) return;
    g_watchdog_started = 1;
#ifdef HL_WIN
    HANDLE thread = CreateThread(NULL, 256 * 1024, watchdog_main, NULL, 0, NULL);
    if (thread) CloseHandle(thread);
#else
    pthread_attr_t attributes;
    pthread_t thread;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 256 * 1024);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attributes, watchdog_main, NULL) != 0) g_watchdog_started = 0;
    pthread_attr_destroy(&attributes);
#endif
}

static void arm(int thread_id, char *report, int watchdog_ms) {
    char *replaced = NULL;
    long long deadline = mono_ms() + watchdog_ms;
    lock();
    int slot = -1;
    for (int i = 0; i < MAX_ARMED && slot < 0; i++) if (g_armed[i].active && g_armed[i].thread_id == thread_id) slot = i;
    for (int i = 0; i < MAX_ARMED && slot < 0; i++) if (!g_armed[i].active) slot = i;
    if (slot < 0) slot = 0;
    replaced = g_armed[slot].active ? g_armed[slot].report : NULL;
    g_armed[slot].active = true;
    g_armed[slot].thread_id = thread_id;
    g_armed[slot].deadline = deadline;
    g_armed[slot].report = report;
    unlock();
    free(replaced);
    start_watchdog();
}

static void disarm_thread(void) {
    int id = current_thread_id();
    for (int i = 0; i < MAX_ARMED; i++) {
        char *freed = NULL;
        lock();
        if (g_armed[i].active && g_armed[i].thread_id == id) {
            g_armed[i].active = false;
            freed = g_armed[i].report;
            g_armed[i].report = NULL;
        }
        unlock();
        free(freed);
    }
}

/* ---- pending errors (thrown into the game, not yet consumed) ----------- */

static vdynamic *unwrap(vdynamic *value, const uchar *field) {
    if (!value || !value->t || value->t->kind != HOBJ || !value->t->obj || !value->t->obj->rt) return NULL;
    hl_runtime_obj *rt = value->t->obj->rt;
    hl_field_lookup *found = hl_lookup_find(rt->lookup, rt->nlookup, hl_hash_gen(field, true));
    if (!found || found->field_index < 0 || found->t->kind != HDYN) return NULL;
    return *(vdynamic **)((char *)value + found->field_index);
}

static void remember(vdynamic *exc, char *text, char *stack, int thread_id) {
    lock();
    Pending *slot = &g_pending[g_pending_next++ % MAX_PENDING];
    char *old_text = slot->text, *old_stack = slot->stack;
    slot->exc = exc;
    slot->text = text;
    slot->stack = stack;
    slot->thread_id = thread_id;
    unlock();
    free(old_text);
    free(old_stack);
}

/* Removes and returns (through `out`, strings owned by the caller) the pending
   error whose exception is `value`, or one it was wrapped by Haxe code around. */
static bool take_pending(vdynamic *value, Pending *out) {
    vdynamic *candidates[3] = {value, unwrap(value, USTR("__nativeException")), unwrap(value, USTR("value"))};
    bool found = false;
    lock();
    for (int i = 0; i < MAX_PENDING && !found; i++) {
        Pending *slot = &g_pending[i];
        if (!slot->exc) continue;
        for (int c = 0; c < 3; c++) {
            if (candidates[c] == slot->exc) {
                *out = *slot;
                slot->exc = NULL;
                slot->text = slot->stack = NULL;
                found = true;
                break;
            }
        }
    }
    unlock();
    return found;
}

/* ---- exceptions the bridge itself made from Python errors --------------- */

static vdynamic *g_python_made[MAX_PENDING]; /* GC roots; recent HL exceptions that carry a Python error */
static unsigned g_python_made_next;

static void mark_python_made(vdynamic *exc) {
    lock();
    g_python_made[g_python_made_next++ % MAX_PENDING] = exc;
    unlock();
}

/* True for an exception built by hlmod_python_throw_error, or one Haxe code wrapped around it. */
static bool is_python_made(vdynamic *value) {
    vdynamic *candidates[3] = {value, unwrap(value, USTR("__nativeException")), unwrap(value, USTR("value"))};
    bool found = false;
    lock();
    for (int i = 0; i < MAX_PENDING && !found; i++) {
        if (!g_python_made[i]) continue;
        for (int c = 0; c < 3; c++) if (candidates[c] == g_python_made[i]) found = true;
    }
    unlock();
    return found;
}

/* ---- hooks into hl_throw ----------------------------------------------- */

static void uncaught_hook(vdynamic *value) {
    Pending error;
    if (!value || !take_pending(value, &error)) return;
    int mode = current_mode();
    int watchdog_ms = hlmod_atomic_load_int(&g_watchdog_ms);
    char note[256];
    snprintf(note, sizeof note,
             "[hlmod] The Python error above reached the game's top-level handler (thread %d, on_uncaught_error=%s).\n",
             error.thread_id, mode_names[mode]);
    raw_stderr(note);
    char *report = build_report(&error, mode, watchdog_ms);
    free(error.text);
    free(error.stack);
    if (!report) return;
    if (mode == MODE_EXIT) {
        write_report("on_uncaught_error=exit: exiting before the game's error handler ran", report);
        raw_stderr("[hlmod] Exiting.\n");
        _exit(EXIT_CODE);
    }
    if (watchdog_ms > 0) arm(error.thread_id, report, watchdog_ms);
    else free(report);
}

void hlmod_uncaught_init(void) {
    for (int i = 0; i < MAX_PENDING; i++) hl_add_root(&g_pending[i].exc);
    for (int i = 0; i < MAX_PENDING; i++) hl_add_root(&g_python_made[i]);
    hl_set_uncaught_hooks(uncaught_hook, disarm_thread, disarm_thread);
}

/* ---- the bridge entry point -------------------------------------------- */

bool hlmod_python_throw_error(char *error) {
    if (!error) error = strdup("Python callback failed (unable to format exception)");
    hl_thread_info *t = hl_get_thread();
    vdynamic *exception = hl_alloc_strbytes(USTR("Python callback: %s"), hl_to_utf16(error));
    mark_python_made(exception);
    if (python_receives(t)) {
        free(error);
        hl_throw(exception);
    }
    int mode = current_mode();
    int thread_id = current_thread_id();
    bool reaches = t && t->trap_current && (t->trap_current == t->trap_uncaught || t->trap_current->prev == NULL);
    char *stack = format_stack();
    Text log = {0};
    text_add(&log, "[hlmod] ==================== UNCAUGHT PYTHON ERROR ====================\n");
    text_add(&log, "[hlmod] Origin: PYTHON (a hook, override or callback run by hlmod), not an exception of the game itself.\n");
    text_add(&log, "[hlmod] A Python callback raised and nothing in Python caught it (thread %d, on_uncaught_error=%s).\n",
             thread_id, mode_names[mode]);
    Text hooks = {0};
    if (add_hook_notes(&hooks, error, "[hlmod]   "))
        text_add(&log, "[hlmod] Mod hooks on the stack:\n%s", hooks.data);
    else
        text_add(&log, "[hlmod] No mod hook was on the stack (a callback, override or other Python code Haxe called).\n");
    free(hooks.data);
    if (mode == MODE_CONTINUE)
        text_add(&log, "[hlmod] Swallowed: the call returns a default value and the game carries on.\n");
    else if (reaches)
        text_add(&log, "[hlmod] Thrown into the game with no Haxe catch in between: it reaches the game's top-level handler next.\n");
    else
        text_add(&log, "[hlmod] Thrown into the game; Haxe code further up the stack may still catch it.\n");
    text_add(&log, "[hlmod] --- Python traceback ---\n%s%s", error, error[0] && error[strlen(error) - 1] == '\n' ? "" : "\n");
    text_add(&log, "[hlmod] --- HL stack at the point of the error ---\n%s", stack);
    text_add(&log, "[hlmod] ================================================================\n");
    if (log.data) {
        fputs(log.data, stderr);
        fflush(stderr);
        free(log.data);
    }
    if (mode == MODE_CONTINUE) {
        free(error);
        free(stack);
        return true;
    }
    remember(exception, error, stack, thread_id);
    hl_throw(exception);
    return false;
}

/* ---- the game's own exceptions passing back through Python -------------- */

#define GAME_ATTRIBUTE "_hlmod_game_exception"
#define GAME_CAPSULE "hlmod.game_exception"

typedef struct { vdynamic *exception; } GameCell;

static void game_cell_free(PyObject *capsule) {
    GameCell *cell = PyCapsule_GetPointer(capsule, GAME_CAPSULE);
    if (!cell) return;
    hl_remove_root(&cell->exception);
    free(cell);
}

void hlmod_python_raise_haxe(vdynamic *exception) {
    PyErr_Format(PyExc_RuntimeError, "Haxe call raised: %s", hl_to_utf8(hl_to_string(exception)));
    if (is_python_made(exception)) return; /* a Python error that came back: still Python's */
    GameCell *cell = malloc(sizeof *cell);
    if (!cell) return;
    cell->exception = exception;
    hl_add_root(&cell->exception);
    PyObject *kind, *value, *trace;
    PyErr_Fetch(&kind, &value, &trace);
    PyErr_NormalizeException(&kind, &value, &trace);
    PyObject *capsule = PyCapsule_New(cell, GAME_CAPSULE, game_cell_free);
    if (capsule && value && PyObject_SetAttrString(value, GAME_ATTRIBUTE, capsule) == 0) Py_DECREF(capsule);
    else {
        if (capsule) Py_DECREF(capsule); /* frees the cell */
        else { hl_remove_root(&cell->exception); free(cell); }
        PyErr_Clear();
    }
    PyErr_Restore(kind, value, trace);
}

void hlmod_python_game_exception(vdynamic **slot) {
    *slot = NULL;
    if (!PyErr_Occurred()) return;
    PyObject *kind, *value, *trace;
    PyErr_Fetch(&kind, &value, &trace);
    PyErr_NormalizeException(&kind, &value, &trace);
    PyObject *capsule = value ? PyObject_GetAttrString(value, GAME_ATTRIBUTE) : NULL;
    if (capsule) {
        GameCell *cell = PyCapsule_GetPointer(capsule, GAME_CAPSULE);
        if (cell) {
            *slot = cell->exception;
            hl_add_root(slot);
        }
        Py_DECREF(capsule);
    }
    PyErr_Clear();
    PyErr_Restore(kind, value, trace);
}

void hlmod_python_rethrow_game(vdynamic **slot, char *error) {
    hl_thread_info *t = hl_get_thread();
    int mode = current_mode();
    bool reaches = t && t->trap_current && (t->trap_current == t->trap_uncaught || t->trap_current->prev == NULL);
    /* A game exception its own code catches is the game's business: no noise. Only one
       that goes on to the top-level handler is logged, so the report that follows is
       attributed to the game and not to the mod whose hook it passed through. */
    if (reaches) {
        Text log = {0};
        text_add(&log, "[hlmod] ==================== GAME EXCEPTION (not a Python error) ====================\n");
        text_add(&log, "[hlmod] Origin: the GAME. Its own code threw this exception; it passed through a mod hook or callback "
                       "unchanged and reaches the game's top-level handler next (thread %d; on_uncaught_error=%s does not apply).\n",
                 current_thread_id(), mode_names[mode]);
        Text hooks = {0};
        if (add_hook_notes(&hooks, error, "[hlmod]   ")) text_add(&log, "[hlmod] Mod hooks it passed through:\n%s", hooks.data);
        free(hooks.data);
        text_add(&log, "[hlmod] ==============================================================================\n");
        if (log.data) {
            fputs(log.data, stderr);
            fflush(stderr);
            free(log.data);
        }
    }
    free(error);
    vdynamic *exception = *slot;
    hl_remove_root(slot);
    hl_throw(exception);
}

/* ---- Python API --------------------------------------------------------- */

PyObject *hlmod_py_set_uncaught_policy(PyObject *self, PyObject *args) {
    const char *mode_name, *directory, *source = "";
    double seconds;
    if (!PyArg_ParseTuple(args, "sds|s:set_uncaught_policy", &mode_name, &seconds, &directory, &source)) return NULL;
    int mode = -1;
    for (int i = 0; i < 3; i++) if (strcmp(mode_name, mode_names[i]) == 0) mode = i;
    if (mode < 0) {
        PyErr_Format(PyExc_ValueError, "on_uncaught_error must be 'propagate', 'exit' or 'continue', not %R", PyTuple_GET_ITEM(args, 0));
        return NULL;
    }
    if (seconds < 0 || seconds > 86400) {
        PyErr_SetString(PyExc_ValueError, "The uncaught-error watchdog must be between 0 (off) and 86400 seconds.");
        return NULL;
    }
    if (strlen(directory) >= sizeof g_crash_dir) {
        PyErr_SetString(PyExc_ValueError, "Crash report directory path is too long.");
        return NULL;
    }
    lock();
    strcpy(g_crash_dir, directory[0] ? directory : ".");
    snprintf(g_watchdog_source, sizeof g_watchdog_source, "%s", source[0] ? source : "default");
    unlock();
    hlmod_atomic_store_int(&g_watchdog_ms, (int)(seconds * 1000));
    hlmod_atomic_store_int(&g_mode, mode);
    Py_RETURN_NONE;
}

PyObject *hlmod_py_uncaught_policy(PyObject *self, PyObject *Py_UNUSED(ignored)) {
    return Py_BuildValue("(sds)", mode_names[current_mode()], hlmod_atomic_load_int(&g_watchdog_ms) / 1000.0, g_crash_dir);
}

/* The loaded game's profile defaults: `{"name": str, "uncaught_watchdog": float | None}`, or None. */
PyObject *hlmod_py_game_profile(PyObject *self, PyObject *Py_UNUSED(ignored)) {
    const HlmodGameProfile *profile = hlmod_game_profile_current(g_code_sha256);
    if (!profile) Py_RETURN_NONE;
    if (profile->uncaught_watchdog_seconds > 0)
        return Py_BuildValue("{s:s,s:d}", "name", profile->name, "uncaught_watchdog", (double)profile->uncaught_watchdog_seconds);
    return Py_BuildValue("{s:s,s:O}", "name", profile->name, "uncaught_watchdog", Py_None);
}

PyObject *hlmod_py_set_uncaught_context(PyObject *self, PyObject *args) {
    const char *text;
    if (!PyArg_ParseTuple(args, "s:set_uncaught_context", &text)) return NULL;
    char *copy = strdup(text);
    if (!copy) return PyErr_NoMemory();
    lock();
    char *old = g_context;
    g_context = copy;
    unlock();
    free(old);
    Py_RETURN_NONE;
}
