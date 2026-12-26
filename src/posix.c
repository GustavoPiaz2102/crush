/**
 * @file posix.c
 * @brief POSIX shell state; see posix.h for the contract.
 *
 * Variables live in a table with an exported flag; exported
 * variables are mirrored into environ on every change so external
 * commands and getenv() readers keep working. Function bodies are
 * cloned ASTs; a body replaced or unset while it is running is
 * retired, not freed, until the call depth returns to zero, so a
 * function that redefines itself mid-call never frees the tree it
 * is executing. Trap handlers only set pending flags; actions run
 * from normal context via trap_run_pending()/trap_run_exit().
 */
#include "crush.h"
#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

/* ------------------------------------------------------------------ */
/* Shell options                                                       */
/* ------------------------------------------------------------------ */

ShellOptions g_shell_opts;
int g_pipefail = 0;

int shell_option_get(ShellOption opt) {
    switch (opt) {
    case OPT_ERREXIT:    return g_shell_opts.errexit;
    case OPT_NOUNSET:    return g_shell_opts.nounset;
    case OPT_XTRACE:     return g_shell_opts.xtrace;
    case OPT_NOCLOBBER:  return g_shell_opts.noclobber;
    case OPT_NOGLOB:     return g_shell_opts.noglob;
    case OPT_ALLEXPORT:  return g_shell_opts.allexport;
    case OPT_NOTIFY:     return g_shell_opts.notify;
    case OPT_HASHALL:    return g_shell_opts.hashall;
    case OPT_MONITOR:    return g_shell_opts.monitor;
    case OPT_NOEXEC:     return g_shell_opts.noexec;
    case OPT_VERBOSE:    return g_shell_opts.verbose;
    case OPT_WORD_SPLIT: return g_shell_opts.word_split;
    case OPT_PIPEFAIL:   return g_pipefail;
    case OPT_TRACE:      return g_trace;
    case OPT_IGNOREEOF:  return g_shell_opts.ignoreeof;
    case OPT_POSIX:      return g_shell_opts.posix;
    }
    return 0;
}

void shell_option_set(ShellOption opt, int on) {
    on = on != 0;
    switch (opt) {
    case OPT_ERREXIT:    g_shell_opts.errexit = on; break;
    case OPT_NOUNSET:    g_shell_opts.nounset = on; break;
    case OPT_XTRACE:     g_shell_opts.xtrace = on; break;
    case OPT_NOCLOBBER:  g_shell_opts.noclobber = on; break;
    case OPT_NOGLOB:     g_shell_opts.noglob = on; break;
    case OPT_ALLEXPORT:  g_shell_opts.allexport = on; break;
    case OPT_NOTIFY:     g_shell_opts.notify = on; break;
    case OPT_HASHALL:    g_shell_opts.hashall = on; break;
    case OPT_MONITOR:    g_shell_opts.monitor = on; break;
    case OPT_NOEXEC:     g_shell_opts.noexec = on; break;
    case OPT_VERBOSE:    g_shell_opts.verbose = on; break;
    case OPT_WORD_SPLIT: g_shell_opts.word_split = on; break;
    case OPT_PIPEFAIL:   g_pipefail = on; break;
    case OPT_TRACE:      g_trace = on; break;
    case OPT_IGNOREEOF:  g_shell_opts.ignoreeof = on; break;
    case OPT_POSIX: {
        static int saved_word_split, saved_pipefail, saved_trace;
        if (on && !g_shell_opts.posix) {
            saved_word_split = g_shell_opts.word_split;
            saved_pipefail = g_pipefail;
            saved_trace = g_trace;
            g_shell_opts.word_split = 1;
            g_pipefail = 0;
            g_trace = 0;
        } else if (!on && g_shell_opts.posix) {
            g_shell_opts.word_split = saved_word_split;
            g_pipefail = saved_pipefail;
            g_trace = saved_trace;
        }
        g_shell_opts.posix = on;
        break;
    }
    }
}

const char *shell_option_name(ShellOption opt) {
    switch (opt) {
    case OPT_ERREXIT:    return "errexit";
    case OPT_NOUNSET:    return "nounset";
    case OPT_XTRACE:     return "xtrace";
    case OPT_NOCLOBBER:  return "noclobber";
    case OPT_NOGLOB:     return "noglob";
    case OPT_ALLEXPORT:  return "allexport";
    case OPT_NOTIFY:     return "notify";
    case OPT_HASHALL:    return "hashall";
    case OPT_MONITOR:    return "monitor";
    case OPT_NOEXEC:     return "noexec";
    case OPT_VERBOSE:    return "verbose";
    case OPT_WORD_SPLIT: return "wordsplit";
    case OPT_PIPEFAIL:   return "pipefail";
    case OPT_TRACE:      return "trace";
    case OPT_IGNOREEOF:  return "ignoreeof";
    case OPT_POSIX:      return "posix";
    }
    return "unknown";
}

int shell_option_from_name(const char *name, ShellOption *out) {
    if (!name)
        return -1;
    for (int opt = OPT_ERREXIT; opt <= OPT_POSIX; opt++) {
        if (strcmp(name, shell_option_name((ShellOption)opt)) == 0) {
            if (out)
                *out = (ShellOption)opt;
            return 0;
        }
    }
    return -1;
}

char *shell_option_flags(void) {
    StrBuf flags = {0};
    if (g_shell_opts.errexit)
        sb_putc(&flags, 'e');
    if (g_shell_opts.nounset)
        sb_putc(&flags, 'u');
    if (g_shell_opts.xtrace)
        sb_putc(&flags, 'x');
    if (g_shell_opts.noclobber)
        sb_putc(&flags, 'C');
    if (g_shell_opts.noglob)
        sb_putc(&flags, 'f');
    if (g_shell_opts.allexport)
        sb_putc(&flags, 'a');
    if (g_shell_opts.notify)
        sb_putc(&flags, 'b');
    if (g_shell_opts.hashall)
        sb_putc(&flags, 'h');
    if (g_shell_opts.monitor)
        sb_putc(&flags, 'm');
    if (g_shell_opts.noexec)
        sb_putc(&flags, 'n');
    if (g_shell_opts.verbose)
        sb_putc(&flags, 'v');
    if (g_interactive)
        sb_putc(&flags, 'i');
    return sb_steal(&flags);
}

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

Var *g_vars = NULL;
static int g_vars_initialised = 0;

/* getopts state, reset when OPTIND is assigned (see crush_getopts). */
static int g_getopts_char = 0; /* next char in the current cluster */
static int g_getopts_idx = -1; /* argv index of that cluster */

static Var *var_find(const char *name) {
    for (Var *v = g_vars; v; v = v->next)
        if (strcmp(v->name, name) == 0)
            return v;
    return NULL;
}

static int var_name_valid(const char *name) {
    if (!name || !*name)
        return 0;
    return strchr(name, '=') == NULL;
}

static void var_sync_environ(const Var *v) {
    if (v->exported)
        setenv(v->name, v->value, 1);
    else
        unsetenv(v->name);
}

/* Assign bypassing the readonly check, with explicit flags. */
static void var_set_raw(const char *name, const char *value,
                        int exported, int readonly) {
    Var *v = var_find(name);
    if (!v) {
        v = xmalloc(sizeof(Var));
        v->name = xstrdup(name);
        v->value = NULL;
        v->next = g_vars;
        g_vars = v;
    }
    free(v->value);
    v->value = xstrdup(value);
    v->exported = exported;
    v->readonly = readonly;
    var_sync_environ(v);
    if (strcmp(name, "OPTIND") == 0) {
        g_getopts_char = 0;
        g_getopts_idx = -1;
    }
}

static void var_remove(Var *v) {
    Var **link = &g_vars;
    while (*link && *link != v)
        link = &(*link)->next;
    if (*link)
        *link = v->next;
    if (v->exported)
        unsetenv(v->name);
    if (strcmp(v->name, "OPTIND") == 0) {
        g_getopts_char = 0;
        g_getopts_idx = -1;
    }
    free(v->name);
    free(v->value);
    free(v);
}

void var_init_from_environ(void) {
    if (g_vars_initialised)
        return;
    g_vars_initialised = 1;

    if (environ) {
        for (int i = 0; environ[i]; i++) {
            const char *eq = strchr(environ[i], '=');
            if (!eq || eq == environ[i])
                continue;
            char *name = xstrndup(environ[i],
                                  (size_t)(eq - environ[i]));
            /* Import only names a script could reference; other
             * entries stay in environ untouched for children. */
            int shape = isalpha((unsigned char)name[0]) ||
                        name[0] == '_';
            for (int j = 1; shape && name[j]; j++)
                shape = isalnum((unsigned char)name[j]) ||
                        name[j] == '_';
            /* IFS is not imported from the environment in sh
             * mode (POSIX security rule); the seed below wins. */
            if (shape && !var_find(name) &&
                !(g_invoked_as_sh && strcmp(name, "IFS") == 0))
                var_set_raw(name, eq + 1, 1, 0);
            free(name);
        }
    }

    /* PWD: trust the environment only when it names ".". */
    const char *pwd = var_get("PWD");
    int pwd_ok = 0;
    if (pwd && pwd[0] == '/') {
        struct stat a, b;
        if (stat(pwd, &a) == 0 && stat(".", &b) == 0 &&
            a.st_dev == b.st_dev && a.st_ino == b.st_ino)
            pwd_ok = 1;
    }
    if (!pwd_ok) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)))
            var_set_raw("PWD", cwd, 1, 0);
    }

    /* Seeds POSIX scripts expect, unexported unless imported. */
    static const struct {
        const char *name;
        const char *value;
    } seeds[] = {
        {"IFS", " \t\n"}, {"PS4", "+ "},
        {"OPTIND", "1"},  {"OPTERR", "1"},
        {NULL, NULL}
    };
    for (int i = 0; seeds[i].name; i++)
        if (!var_find(seeds[i].name))
            var_set_raw(seeds[i].name, seeds[i].value, 0, 0);

    char num[32];
    if (!var_find("PPID")) {
        snprintf(num, sizeof(num), "%ld", (long)getppid());
        var_set_raw("PPID", num, 0, 0);
    }
    if (!var_find("UID")) {
        snprintf(num, sizeof(num), "%ld", (long)getuid());
        var_set_raw("UID", num, 0, 0);
    }
    if (!var_find("EUID")) {
        snprintf(num, sizeof(num), "%ld", (long)geteuid());
        var_set_raw("EUID", num, 0, 0);
    }
    if (!var_find("HOSTNAME")) {
        char host[256];
        if (gethostname(host, sizeof(host)) == 0 && host[0]) {
            host[sizeof(host) - 1] = '\0';
            var_set_raw("HOSTNAME", host, 0, 0);
        }
    }
}

const char *var_get(const char *name) {
    if (strcmp(name, "LINENO") == 0) {
        static char buf[32];
        snprintf(buf, sizeof(buf), "%d", g_current_line);
        return buf;
    }
    Var *v = var_find(name);
    if (v)
        return v->value;
    if (strcmp(name, "RANDOM") == 0) {
        static char buf[32];
        static int seeded = 0;
        if (!seeded) {
            seeded = 1;
            srand((unsigned)(time(NULL) ^ (long)getpid()));
        }
        snprintf(buf, sizeof(buf), "%d", rand() % 32768);
        return buf;
    }
    return NULL;
}

int var_is_set(const char *name) {
    if (strcmp(name, "LINENO") == 0 || strcmp(name, "RANDOM") == 0)
        return 1;
    return var_find(name) != NULL;
}

int var_is_readonly(const char *name) {
    Var *v = var_find(name);
    return v && v->readonly;
}

int var_set(const char *name, const char *value) {
    if (!var_name_valid(name) || !value)
        return -1;
    Var *v = var_find(name);
    if (v && v->readonly)
        return -1;
    int exported = v ? v->exported : g_shell_opts.allexport;
    int readonly = v ? v->readonly : 0;
    var_set_raw(name, value, exported, readonly);
    return 0;
}

int var_export(const char *name, const char *value) {
    if (!var_name_valid(name))
        return -1;
    Var *v = var_find(name);
    if (v && v->readonly && value && strcmp(v->value, value) != 0)
        return -1;
    const char *use = value ? value : (v ? v->value : "");
    /* Copy before set_raw frees the old value it may alias. */
    char *copy = xstrdup(use);
    var_set_raw(name, copy, 1, v ? v->readonly : 0);
    free(copy);
    return 0;
}

int var_readonly(const char *name, const char *value) {
    if (!var_name_valid(name))
        return -1;
    Var *v = var_find(name);
    if (v && v->readonly && value && strcmp(v->value, value) != 0)
        return -1;
    const char *use = value ? value : (v ? v->value : "");
    char *copy = xstrdup(use);
    int exported = v ? v->exported : g_shell_opts.allexport;
    var_set_raw(name, copy, exported, 1);
    free(copy);
    return 0;
}

int var_unset(const char *name) {
    Var *v = var_find(name);
    if (!v)
        return 0;
    if (v->readonly)
        return -1;
    var_remove(v);
    return 0;
}

void var_save(const char *name, VarState *out) {
    Var *v = var_find(name);
    out->existed = v != NULL;
    out->value = v ? xstrdup(v->value) : NULL;
    out->exported = v ? v->exported : 0;
    out->readonly = v ? v->readonly : 0;
}

void var_restore(const char *name, VarState *state) {
    if (state->existed) {
        var_set_raw(name, state->value ? state->value : "",
                    state->exported, state->readonly);
    } else {
        Var *v = var_find(name);
        if (v)
            var_remove(v);
    }
    var_state_free(state);
}

void var_state_free(VarState *state) {
    free(state->value);
    state->value = NULL;
    state->existed = 0;
    state->exported = 0;
    state->readonly = 0;
}

/* Local-variable frames: a stack of shadowed variables with frame
 * boundaries recorded as stack heights. */
typedef struct LocalSave {
    char *name;
    VarState state;
    struct LocalSave *next;
} LocalSave;

static LocalSave *g_local_saves = NULL;
static int g_local_depth = 0;  /* entries in g_local_saves */
static int *g_local_frames = NULL; /* stack of frame marks */
static int g_local_nframes = 0;
static int g_local_frame_cap = 0;

int var_local_frame_begin(void) {
    if (g_local_nframes + 1 > g_local_frame_cap) {
        g_local_frame_cap = g_local_frame_cap ? g_local_frame_cap * 2
                                              : 8;
        g_local_frames = xrealloc(g_local_frames,
                                  sizeof(int) *
                                      (size_t)g_local_frame_cap);
    }
    g_local_frames[g_local_nframes++] = g_local_depth;
    return g_local_depth;
}

int var_set_local(const char *name, const char *value) {
    if (!var_name_valid(name) || g_local_nframes == 0)
        return -1;
    Var *v = var_find(name);
    /* A readonly variable cannot be shadowed (dash), and a local
     * shadow made readonly inside the function cannot be
     * reassigned with `local` either. */
    int frame_mark = g_local_frames[g_local_nframes - 1];
    LocalSave *existing = NULL;
    int depth = g_local_depth;
    for (LocalSave *s = g_local_saves; s && depth > frame_mark;
         s = s->next, depth--) {
        if (strcmp(s->name, name) == 0) {
            existing = s;
            break;
        }
    }
    if (v && v->readonly)
        return -1;
    if (!existing) {
        LocalSave *save = xmalloc(sizeof(LocalSave));
        save->name = xstrdup(name);
        var_save(name, &save->state);
        save->next = g_local_saves;
        g_local_saves = save;
        g_local_depth++;
    }
    var_set_raw(name, value ? value : "", g_shell_opts.allexport, 0);
    return 0;
}

void var_local_frame_end(int mark) {
    while (g_local_depth > mark && g_local_saves) {
        LocalSave *save = g_local_saves;
        g_local_saves = save->next;
        g_local_depth--;
        var_restore(save->name, &save->state);
        free(save->name);
        free(save);
    }
    if (g_local_nframes > 0)
        g_local_nframes--;
}

static int var_cmp(const void *a, const void *b) {
    const Var *va = *(Var *const *)a;
    const Var *vb = *(Var *const *)b;
    return strcmp(va->name, vb->name);
}

static void print_quoted(FILE *out, const char *value) {
    fputc('\'', out);
    for (const char *p = value; *p; p++) {
        if (*p == '\'')
            fputs("'\\''", out);
        else
            fputc(*p, out);
    }
    fputc('\'', out);
}

int var_print(FILE *out, VarPrintMode mode) {
    int count = 0;
    for (Var *v = g_vars; v; v = v->next)
        count++;
    Var **sorted = xmalloc(sizeof(Var *) * (size_t)(count ? count : 1));
    int i = 0;
    for (Var *v = g_vars; v; v = v->next)
        sorted[i++] = v;
    qsort(sorted, (size_t)count, sizeof(Var *), var_cmp);
    for (i = 0; i < count; i++) {
        Var *v = sorted[i];
        if (mode == VAR_PRINT_EXPORTED && !v->exported)
            continue;
        if (mode == VAR_PRINT_READONLY && !v->readonly)
            continue;
        if (mode == VAR_PRINT_EXPORTED)
            fputs("export ", out);
        else if (mode == VAR_PRINT_READONLY)
            fputs("readonly ", out);
        fprintf(out, "%s=", v->name);
        print_quoted(out, v->value);
        fputc('\n', out);
    }
    free(sorted);
    return 0;
}

void var_free_all(void) {
    while (g_vars) {
        Var *v = g_vars;
        g_vars = v->next;
        free(v->name);
        free(v->value);
        free(v);
    }
    while (g_local_saves) {
        LocalSave *save = g_local_saves;
        g_local_saves = save->next;
        var_state_free(&save->state);
        free(save->name);
        free(save);
    }
    g_local_depth = 0;
    free(g_local_frames);
    g_local_frames = NULL;
    g_local_nframes = 0;
    g_local_frame_cap = 0;
    g_vars_initialised = 0;
}

/* ------------------------------------------------------------------ */
/* Positional parameters                                               */
/* ------------------------------------------------------------------ */

char *g_script_name = NULL;
char **g_script_argv = NULL;
int g_script_argc = 0;

typedef struct PosFrame {
    char *name0;
    char **argv;
    int argc;
    struct PosFrame *next;
} PosFrame;

static PosFrame *g_pos_top = NULL;
static int g_pos_nframes = 0;

static void pos_sync_mirror(void) {
    if (g_pos_top) {
        g_script_name = g_pos_top->name0;
        g_script_argv = g_pos_top->argv;
        g_script_argc = g_pos_top->argc;
    } else {
        g_script_name = NULL;
        g_script_argv = NULL;
        g_script_argc = 0;
    }
}

static PosFrame *pos_frame_new(const char *name0, char **argv,
                               int argc) {
    PosFrame *frame = xmalloc(sizeof(PosFrame));
    frame->name0 = xstrdup(name0 ? name0 : "crush");
    frame->argc = argc;
    frame->argv = xmalloc(sizeof(char *) * (size_t)(argc + 1));
    for (int i = 0; i < argc; i++)
        frame->argv[i] = xstrdup(argv[i]);
    frame->argv[argc] = NULL;
    frame->next = NULL;
    return frame;
}

static void pos_frame_free(PosFrame *frame) {
    free(frame->name0);
    for (int i = 0; i < frame->argc; i++)
        free(frame->argv[i]);
    free(frame->argv);
    free(frame);
}

static void pos_ensure_bottom(void) {
    if (!g_pos_top) {
        g_pos_top = pos_frame_new(NULL, NULL, 0);
        g_pos_nframes = 1;
        pos_sync_mirror();
    }
}

void pos_set(const char *name0, char **argv, int argc) {
    pos_ensure_bottom();
    PosFrame *frame = g_pos_top;
    if (name0) {
        free(frame->name0);
        frame->name0 = xstrdup(name0);
    }
    for (int i = 0; i < frame->argc; i++)
        free(frame->argv[i]);
    free(frame->argv);
    frame->argc = argc;
    frame->argv = xmalloc(sizeof(char *) * (size_t)(argc + 1));
    for (int i = 0; i < argc; i++)
        frame->argv[i] = xstrdup(argv[i]);
    frame->argv[argc] = NULL;
    pos_sync_mirror();
}

void pos_push(const char *name0, char **argv, int argc) {
    pos_ensure_bottom();
    PosFrame *frame = pos_frame_new(
        name0 ? name0 : g_pos_top->name0, argv, argc);
    frame->next = g_pos_top;
    g_pos_top = frame;
    g_pos_nframes++;
    pos_sync_mirror();
}

void pos_pop(void) {
    if (!g_pos_top || g_pos_nframes <= 1)
        return;
    PosFrame *frame = g_pos_top;
    g_pos_top = frame->next;
    g_pos_nframes--;
    pos_frame_free(frame);
    pos_sync_mirror();
}

int pos_shift(int n) {
    pos_ensure_bottom();
    if (n < 0 || n > g_pos_top->argc)
        return -1;
    PosFrame *frame = g_pos_top;
    for (int i = 0; i < n; i++)
        free(frame->argv[i]);
    memmove(frame->argv, frame->argv + n,
            sizeof(char *) * (size_t)(frame->argc - n + 1));
    frame->argc -= n;
    pos_sync_mirror();
    return 0;
}

int pos_count(void) {
    pos_ensure_bottom();
    return g_pos_top->argc;
}

const char *pos_get(int index) {
    pos_ensure_bottom();
    if (index == 0)
        return g_pos_top->name0;
    if (index < 1 || index > g_pos_top->argc)
        return NULL;
    return g_pos_top->argv[index - 1];
}

/* ------------------------------------------------------------------ */
/* Functions                                                           */
/* ------------------------------------------------------------------ */

ShellFunction *g_functions = NULL;

/* Bodies replaced or unset while a call is running. Freed only
 * when the call depth returns to zero: the running frame may be
 * shallower than the frame that redefined the function (f calls
 * g, g redefines f), so no shallower depth is provably safe. */
typedef struct RetiredFunction {
    Node *body;
    Redir *redirs;
    int nredirs;
    ShellFunction *entry; /* set when the whole entry was unset */
    struct RetiredFunction *next;
} RetiredFunction;

static RetiredFunction *g_retired = NULL;

static void function_retire(Node *body, Redir *redirs, int nredirs,
                            ShellFunction *entry) {
    if (g_function_depth == 0) {
        free_node(body);
        redirs_free(redirs, nredirs);
        if (entry) {
            free(entry->name);
            free(entry);
        }
        return;
    }
    RetiredFunction *r = xmalloc(sizeof(RetiredFunction));
    r->body = body;
    r->redirs = redirs;
    r->nredirs = nredirs;
    r->entry = entry;
    r->next = g_retired;
    g_retired = r;
}

static void function_sweep_retired(void) {
    if (g_function_depth != 0)
        return;
    while (g_retired) {
        RetiredFunction *r = g_retired;
        g_retired = r->next;
        free_node(r->body);
        redirs_free(r->redirs, r->nredirs);
        if (r->entry) {
            free(r->entry->name);
            free(r->entry);
        }
        free(r);
    }
}

int function_define(const char *name, const Node *body,
                    const Redir *redirs, int nredirs) {
    function_sweep_retired();
    ShellFunction *fn = NULL;
    for (ShellFunction *f = g_functions; f; f = f->next)
        if (strcmp(f->name, name) == 0) {
            fn = f;
            break;
        }
    Node *body_copy = node_clone(body);
    Redir *redirs_copy = redirs_clone(redirs, nredirs);
    if (fn) {
        function_retire(fn->body, fn->redirs, fn->nredirs, NULL);
        fn->line_offset = g_line_offset;
        fn->body = body_copy;
        fn->redirs = redirs_copy;
        fn->nredirs = nredirs;
    } else {
        fn = xmalloc(sizeof(ShellFunction));
        fn->name = xstrdup(name);
        fn->line_offset = g_line_offset;
        fn->body = body_copy;
        fn->redirs = redirs_copy;
        fn->nredirs = nredirs;
        fn->next = g_functions;
        g_functions = fn;
    }
    return 0;
}

ShellFunction *function_get(const char *name) {
    function_sweep_retired();
    for (ShellFunction *f = g_functions; f; f = f->next)
        if (strcmp(f->name, name) == 0)
            return f;
    return NULL;
}

int function_unset(const char *name) {
    function_sweep_retired();
    ShellFunction **link = &g_functions;
    while (*link && strcmp((*link)->name, name) != 0)
        link = &(*link)->next;
    if (!*link)
        return 0;
    ShellFunction *fn = *link;
    *link = fn->next;
    fn->next = NULL;
    function_retire(fn->body, fn->redirs, fn->nredirs, fn);
    return 1;
}

int function_print(const ShellFunction *fn, FILE *out) {
    if (fn->body && fn->body->text) {
        fprintf(out, "%s() %s", fn->name, fn->body->text);
        size_t len = strlen(fn->body->text);
        if (len == 0 || fn->body->text[len - 1] != '\n')
            fputc('\n', out);
    } else {
        fprintf(out, "%s is a function\n", fn->name);
    }
    return 0;
}

void function_free_all(void) {
    while (g_functions) {
        ShellFunction *fn = g_functions;
        g_functions = fn->next;
        free_node(fn->body);
        redirs_free(fn->redirs, fn->nredirs);
        free(fn->name);
        free(fn);
    }
    int saved_depth = g_function_depth;
    g_function_depth = 0;
    function_sweep_retired();
    g_function_depth = saved_depth;
}

/* ------------------------------------------------------------------ */
/* Traps                                                               */
/* ------------------------------------------------------------------ */

Trap g_traps[CRUSH_TRAP_MAX + 1];
static volatile sig_atomic_t g_trap_pending[CRUSH_TRAP_MAX + 1];
static int g_trap_running = 0;
static int g_trap_entry_status = 0;
static int g_trap_entry_depth = -1;

int trap_default_status(int *out) {
    if (g_trap_running > 0 &&
        g_subshell_depth == g_trap_entry_depth) {
        *out = g_trap_entry_status;
        return 1;
    }
    return 0;
}
static int g_exit_trap_ran = 0;
/* Snapshot of parent traps for `trap` printing in a command
 * substitution, where actions are reset but the listing must
 * still show them (POSIX). */
static Trap g_trap_snapshot[CRUSH_TRAP_MAX + 1];
static int g_trap_snapshot_valid = 0;

static void trap_handler(int sig) {
    if (sig >= 1 && sig <= CRUSH_TRAP_MAX)
        g_trap_pending[sig] = 1;
}

void trap_note_signal(int sig) {
    if (sig >= 1 && sig <= CRUSH_TRAP_MAX)
        g_trap_pending[sig] = 1;
}

/* The shell's own disposition for a signal with no trap. The REPL
 * installs these at startup (shell_install_signals); resetting a
 * trap restores them, including the interactive SIGHUP/SIGTERM
 * graceful-terminate handler, which only repl.c can name.
 * SIGCHLD belongs to the job reaper and is never touched here. */
static void trap_reset_disposition(int sig) {
    shell_restore_signal(sig);
}

void trap_init_ignored(void) {
    for (int sig = 1; sig <= CRUSH_TRAP_MAX; sig++) {
        if (sig == SIGKILL || sig == SIGSTOP || sig == SIGCHLD)
            continue;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        if (sigaction(sig, NULL, &sa) == 0 &&
            sa.sa_handler == SIG_IGN) {
            g_traps[sig].state = TRAP_IGNORE;
            g_traps[sig].initially_ignored = 1;
        }
    }
}

int trap_set(int sig, const char *action) {
    if (sig < 0 || sig > CRUSH_TRAP_MAX)
        return -1;
    if (sig == SIGKILL || sig == SIGSTOP)
        return -1;
    Trap *trap = &g_traps[sig];
    if (sig > 0 && trap->initially_ignored)
        return 0; /* ignored on entry: cannot trap or reset */
    g_trap_snapshot_valid = 0;
    free(trap->action);
    trap->action = NULL;
    g_trap_pending[sig] = 0;
    if (!action) {
        trap->state = TRAP_DEFAULT;
        if (sig > 0)
            trap_reset_disposition(sig);
    } else if (action[0] == '\0') {
        trap->state = TRAP_IGNORE;
        if (sig > 0 && sig != SIGCHLD)
            signal(sig, SIG_IGN);
    } else {
        trap->state = TRAP_ACTION;
        trap->action = xstrdup(action);
        if (sig > 0 && sig != SIGCHLD) {
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sigemptyset(&sa.sa_mask);
            /* No SA_RESTART: a trapped signal interrupts wait()
             * so the `wait` builtin can return 128+signal; the
             * executor's foreground wait simply retries. */
            sa.sa_flags = 0;
            sa.sa_handler = trap_handler;
            sigaction(sig, &sa, NULL);
        }
    }
    return 0;
}

const Trap *trap_get(int sig) {
    if (sig < 0 || sig > CRUSH_TRAP_MAX)
        return NULL;
    return &g_traps[sig];
}

/* Run one trap action in the current context, preserving $? and
 * any flow unwind already in progress. */
static int trap_run_action(const char *action) {
    int saved_status = g_last_status;
    FlowKind saved_flow = g_flow;
    int saved_count = g_flow_count;
    int saved_flow_status = g_flow_status;
    int saved_entry = g_trap_entry_status;
    int saved_depth = g_trap_entry_depth;
    g_trap_entry_status = saved_status;
    g_trap_entry_depth = g_subshell_depth;
    g_trap_running++;
    int status = run_line(action);
    g_trap_running--;
    g_trap_entry_status = saved_entry;
    g_trap_entry_depth = saved_depth;
    g_last_status = saved_status;
    if (saved_flow != FLOW_NONE) {
        g_flow = saved_flow;
        g_flow_count = saved_count;
        g_flow_status = saved_flow_status;
    }
    return status;
}

int trap_pending_action_signal(void) {
    for (int sig = 1; sig <= CRUSH_TRAP_MAX; sig++) {
        if (sig == SIGCHLD)
            continue; /* routine while waiting; see posix.h */
        if (g_trap_pending[sig] &&
            g_traps[sig].state == TRAP_ACTION)
            return sig;
    }
    return 0;
}

int trap_run_pending(void) {
    if (g_trap_running > 0)
        return -1; /* the outer call keeps scanning */
    int last_status = -1;
    for (;;) {
        int found = 0;
        for (int sig = 1; sig <= CRUSH_TRAP_MAX; sig++) {
            if (!g_trap_pending[sig])
                continue;
            g_trap_pending[sig] = 0;
            if (g_traps[sig].state != TRAP_ACTION)
                continue;
            found = 1;
            /* Copy: the action may reset its own trap. */
            char *action = xstrdup(g_traps[sig].action);
            last_status = trap_run_action(action);
            free(action);
            if (g_should_exit)
                return last_status;
        }
        if (!found)
            return last_status;
    }
}

int trap_run_exit(int status) {
    if (g_exit_trap_ran)
        return status;
    g_exit_trap_ran = 1;
    if (g_traps[0].state != TRAP_ACTION)
        return status;
    char *action = xstrdup(g_traps[0].action);
    int saved_should_exit = g_should_exit;
    g_should_exit = 0;
    g_last_status = status; /* `exit` with no argument reads $? */
    int saved_entry = g_trap_entry_status;
    int saved_depth = g_trap_entry_depth;
    g_trap_entry_status = status;
    g_trap_entry_depth = g_subshell_depth;
    g_trap_running++;
    run_line(action);
    g_trap_running--;
    g_trap_entry_status = saved_entry;
    g_trap_entry_depth = saved_depth;
    free(action);
    if (g_should_exit) {
        int code = g_exit_code;
        g_should_exit = 1;
        return code;
    }
    g_should_exit = saved_should_exit;
    return status;
}

void trap_reset_for_subshell(void) {
    for (int sig = 0; sig <= CRUSH_TRAP_MAX; sig++) {
        g_trap_snapshot[sig].state = g_traps[sig].state;
        g_trap_snapshot[sig].initially_ignored =
            g_traps[sig].initially_ignored;
        g_trap_snapshot[sig].action =
            g_traps[sig].action ? xstrdup(g_traps[sig].action)
                                : NULL;
    }
    g_trap_snapshot_valid = 1;
    for (int sig = 0; sig <= CRUSH_TRAP_MAX; sig++) {
        g_trap_pending[sig] = 0;
        if (g_traps[sig].state == TRAP_ACTION) {
            free(g_traps[sig].action);
            g_traps[sig].action = NULL;
            g_traps[sig].state = TRAP_DEFAULT;
            if (sig > 0)
                trap_reset_disposition(sig);
        }
        /* TRAP_IGNORE stays ignored, disposition included. */
    }
    g_trap_running = 0;
    g_exit_trap_ran = 0;
}

static void trap_print_entry(FILE *out, int sig, const Trap *trap) {
    const char *name = sig == 0 ? "EXIT" : sigabbrev_np(sig);
    char numeric[16];
    if (!name) {
        snprintf(numeric, sizeof(numeric), "%d", sig);
        name = numeric;
    }
    fputs("trap -- ", out);
    if (trap->state == TRAP_DEFAULT)
        fputc('-', out);
    else
        print_quoted(out, trap->state == TRAP_IGNORE
                              ? ""
                              : trap->action);
    fprintf(out, " %s\n", name);
}

static const Trap *trap_effective(int sig) {
    if (g_trap_snapshot_valid)
        return &g_trap_snapshot[sig];
    return &g_traps[sig];
}

int trap_print(FILE *out) {
    for (int sig = 0; sig <= CRUSH_TRAP_MAX; sig++) {
        const Trap *trap = trap_effective(sig);
        if (trap->state == TRAP_DEFAULT)
            continue;
        trap_print_entry(out, sig, trap);
    }
    return 0;
}

int trap_print_all(FILE *out) {
    for (int sig = 0; sig < 32; sig++) {
        if (sig == SIGKILL || sig == SIGSTOP)
            continue;
        trap_print_entry(out, sig, trap_effective(sig));
    }
    return 0;
}

int trap_print_one(FILE *out, int sig) {
    if (sig < 0 || sig > CRUSH_TRAP_MAX)
        return 1;
    trap_print_entry(out, sig, trap_effective(sig));
    return 0;
}

void trap_free_all(void) {
    for (int sig = 0; sig <= CRUSH_TRAP_MAX; sig++) {
        free(g_traps[sig].action);
        g_traps[sig].action = NULL;
        g_traps[sig].state = TRAP_DEFAULT;
        g_trap_pending[sig] = 0;
    }
    g_trap_running = 0;
    g_exit_trap_ran = 0;
}

/* ------------------------------------------------------------------ */
/* Control-flow unwinding and execution depth                          */
/* ------------------------------------------------------------------ */

FlowKind g_flow = FLOW_NONE;
int g_flow_count = 0;
int g_flow_status = 0;
int g_loop_depth = 0;
int g_function_depth = 0;
int g_subshell_depth = 0;
int g_current_line = 0;
int g_line_offset = 0;

void flow_set(FlowKind kind, int count, int status) {
    g_flow = kind;
    g_flow_count = count;
    g_flow_status = status;
}

void flow_clear(void) {
    g_flow = FLOW_NONE;
    g_flow_count = 0;
    g_flow_status = 0;
}

/* ------------------------------------------------------------------ */
/* getopts                                                             */
/* ------------------------------------------------------------------ */

/* OPTARG/OPTIND assignment for getopts: -1 when readonly, so
 * the builtin can fail instead of silently succeeding. A NULL
 * value unsets OPTARG (POSIX: no argument / unknown option in
 * non-silent mode / end of options). */
static int getopts_set_optarg(const char *value) {
    if (!value)
        return var_unset("OPTARG");
    return var_set("OPTARG", value);
}

static int getopts_set_optind(int idx) {
    char num[32];
    snprintf(num, sizeof(num), "%d", idx);
    return var_set("OPTIND", num);
}

int crush_getopts(const char *optstring, char **argv, int argc) {
    if (!optstring)
        return -1;
    int silent = optstring[0] == ':';
    const char *opts = silent ? optstring + 1 : optstring;
    int opterr = 1;
    const char *opterr_value = var_get("OPTERR");
    if (opterr_value && strcmp(opterr_value, "0") == 0)
        opterr = 0;

    int idx;
    if (g_getopts_char > 0 && g_getopts_idx >= 0) {
        idx = g_getopts_idx;
    } else {
        const char *optind_value = var_get("OPTIND");
        int optind = optind_value ? atoi(optind_value) : 1;
        if (optind < 1)
            optind = 1;
        idx = optind - 1;
        g_getopts_char = 0;
    }

    if (g_getopts_char == 0) {
        if (idx >= argc || !argv[idx] || argv[idx][0] != '-' ||
            argv[idx][1] == '\0') {
            if (getopts_set_optarg(NULL) < 0)
                return -2;
            return -1;
        }
        if (strcmp(argv[idx], "--") == 0) {
            if (getopts_set_optind(idx + 2) < 0 ||
                getopts_set_optarg(NULL) < 0)
                return -2;
            return -1;
        }
        g_getopts_char = 1;
        g_getopts_idx = idx;
    }
    if (idx >= argc || !argv[idx])
        return -1;

    unsigned char c = (unsigned char)argv[idx][g_getopts_char];
    if (c == '\0') {
        g_getopts_char = 0;
        g_getopts_idx = -1;
        return -1;
    }
    const char *found = c == ':' ? NULL : strchr(opts, c);
    int next_char = g_getopts_char + 1;
    int cluster_done = argv[idx][next_char] == '\0';

    char letter[2] = {(char)c, '\0'};

    if (!found) {
        if (!silent && opterr)
            fprintf(stderr,
                    "crush: getopts: illegal option -- '%c'\n", c);
        if (getopts_set_optarg(silent ? letter : NULL) < 0 ||
            getopts_set_optind(idx + 2) < 0)
            return -2;
        g_getopts_idx = idx;
        g_getopts_char = cluster_done ? 0 : next_char;
        return '?';
    }
    if (found[1] == ':') {
        /* Option takes an argument. */
        if (!cluster_done) {
            if (getopts_set_optarg(argv[idx] + next_char) < 0 ||
                getopts_set_optind(idx + 2) < 0)
                return -2;
        } else if (idx + 1 < argc && argv[idx + 1]) {
            if (getopts_set_optarg(argv[idx + 1]) < 0 ||
                getopts_set_optind(idx + 3) < 0)
                return -2;
        } else {
            if (!silent && opterr)
                fprintf(stderr,
                        "crush: getopts: option requires an "
                        "argument -- '%c'\n", c);
            if (getopts_set_optarg(silent ? letter : NULL) < 0 ||
                getopts_set_optind(idx + 2) < 0)
                return -2;
            g_getopts_idx = idx;
            g_getopts_char = 0;
            /* Silent mode distinguishes a missing argument
             * (':') from an unknown option ('?'), POSIX. */
            return silent ? ':' : '?';
        }
        g_getopts_idx = idx;
        g_getopts_char = 0;
        return c;
    }
    if (getopts_set_optarg(NULL) < 0)
        return -2;
    /* OPTIND advances past this argument even mid-cluster (dash);
     * the internal character index tracks the cluster. Assigning
     * OPTIND reset that index via var_set, so restore it after. */
    if (getopts_set_optind(idx + 2) < 0)
        return -2;
    g_getopts_idx = idx;
    g_getopts_char = cluster_done ? 0 : next_char;
    return c;
}
