#include "crush.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

extern char **environ;

/* Defined in exec.c / jobs.c; core-internal helpers. */
extern int crush_source_depth;
extern int crush_no_special_fatal;

/* Error in a special builtin exits a non-interactive shell. */
static void special_builtin_error(void) {
    if (!g_interactive && !crush_no_special_fatal &&
        !g_should_exit) {
        g_should_exit = 1;
        g_exit_code = 1;
    }
}
void jobs_print_long(FILE *out);
int jobs_disown(int id);
const char *crush_abbr_get(const char *name);

/* Weak fallback for configurator_run_ex() (configurator.h): the
 * configurator module provides the strong definition. This keeps
 * the `crush config` builtin linkable and functional (open the TUI,
 * reload afterwards) even without it. */
__attribute__((weak)) int configurator_run_ex(ConfiguratorResult *result) {
    int rc = configurator_run();
    if (result) {
        result->config_saved = rc == 0;
        result->extras_changed = rc == 0;
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Alias table                                                         */
/* ------------------------------------------------------------------ */

Alias *g_aliases = NULL;

const char *alias_get(const char *name) {
    for (Alias *a = g_aliases; a; a = a->next)
        if (strcmp(a->name, name) == 0) return a->value;
    return NULL;
}

void alias_set(const char *name, const char *value) {
    for (Alias *a = g_aliases; a; a = a->next) {
        if (strcmp(a->name, name) == 0) {
            free(a->value);
            a->value = xstrdup(value);
            return;
        }
    }
    Alias *a = xmalloc(sizeof(Alias));
    a->name = xstrdup(name);
    a->value = xstrdup(value);
    a->next = g_aliases;
    g_aliases = a;
}

int alias_unset(const char *name) {
    Alias **pp = &g_aliases;
    while (*pp) {
        if (strcmp((*pp)->name, name) == 0) {
            Alias *dead = *pp;
            *pp = dead->next;
            free(dead->name);
            free(dead->value);
            free(dead);
            return 1;
        }
        pp = &(*pp)->next;
    }
    return 0;
}

void alias_free_all(void) {
    while (g_aliases) {
        Alias *dead = g_aliases;
        g_aliases = dead->next;
        free(dead->name);
        free(dead->value);
        free(dead);
    }
}

/* ------------------------------------------------------------------ */
/* Builtin registry: single source of truth for dispatch, help and   */
/* completion (builtins.h).                                            */
/* ------------------------------------------------------------------ */

const char *const builtin_names[] = {
    "cd", "exit", "export", "unset", "echo", "pwd", "history",
    "jobs", "fg", "bg", "kill", "reap", "wait", "alias", "unalias",
    "source", ".", "env", "help", "crush", "set", "trace", "type",
    "true", "false", ":", "ls", "z", "prevd", "nextd", "dirh",
    "disown", "abbr",
    /* POSIX additions */
    "break", "continue", "return", "shift", "trap", "eval",
    "exec", "getopts", "local", "readonly", "command", "read",
    "test", "[", "umask", "hash", "ulimit", "times", NULL
};

int is_special_builtin(const char *name) {
    static const char *const special[] = {
        ":", ".", "source", "break", "continue", "eval", "exec",
        "exit", "export", "readonly", "return", "set", "shift",
        "trap", "unset", "times", NULL
    };
    for (int i = 0; special[i]; i++)
        if (strcmp(name, special[i]) == 0) return 1;
    return 0;
}

int is_builtin(const char *name) {
    for (int i = 0; builtin_names[i]; i++)
        if (strcmp(name, builtin_names[i]) == 0) return 1;
    return 0;
}

int is_intrinsic_builtin(const char *name) {
    static const char *const intrinsic[] = {
        "alias", "bg", "cd", "command", "fc", "fg", "getopts",
        "hash", "jobs", "kill", "read", "type", "ulimit",
        "umask", "unalias", "wait", NULL
    };
    if (is_special_builtin(name)) return 1;
    for (int i = 0; intrinsic[i]; i++)
        if (strcmp(name, intrinsic[i]) == 0) return 1;
    return 0;
}

int is_crush_only_builtin(const char *name) {
    static const char *const crush_only[] = {
        "history", "reap", "help", "crush", "trace", "z",
        "prevd", "nextd", "dirh", "disown", "abbr", "local",
        "source", NULL
    };
    for (int i = 0; crush_only[i]; i++)
        if (strcmp(name, crush_only[i]) == 0) return 1;
    return 0;
}

static int valid_name(const char *s, size_t len) {
    return lex_is_name(s, len);
}

/* ------------------------------------------------------------------ */
/* Navigation / environment / output                                   */
/* ------------------------------------------------------------------ */

/* Navigation helpers, defined in the navigation section below. */
int crush_change_dir(const char *verb, const char *dir, int print_dir);
static int crush_change_dir_ex(const char *verb, const char *dir,
                               int print_dir, int physical, int dash_e);
static int bi_z(char **argv, int argc);
static int parse_long_arg(const char *s, long *out);
static int bi_prevd_nextd(int delta);
static int bi_dirh(void);

static int bi_cd(char **argv, int argc) {
    int physical = 0; /* default -L */
    int dash_e = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (a[0] != '-' || a[1] == '\0') break;
        int ok = 1;
        for (const char *p = a + 1; *p; p++) {
            if (*p == 'L') physical = 0;
            else if (*p == 'P') physical = 1;
            else if (*p == 'e') dash_e = 1;
            else ok = 0;
        }
        if (!ok) {
            fprintf(stderr, "crush: cd: %s: invalid option\n", a);
            return 1;
        }
    }
    if (argc - i > 1) {
        fprintf(stderr, "crush: cd: too many arguments\n");
        return 1;
    }
    int have_operand = i < argc;
    const char *dir = have_operand ? argv[i] : var_get("HOME");
    if (!dir || !*dir) {
        fprintf(stderr, "crush: cd: %s not set\n",
                have_operand ? "directory" : "HOME");
        return dash_e ? 2 : 1;
    }
    if (have_operand && strcmp(dir, "-") == 0) {
        dir = var_get("OLDPWD");
        if (!dir || !*dir) {
            fprintf(stderr, "crush: cd: OLDPWD not set\n");
            return dash_e ? 2 : 1;
        }
        return crush_change_dir_ex("cd", dir, 1, physical, dash_e);
    }
    /* CDPATH: for a relative operand not starting with ./ or ../,
     * try each entry in order (empty means the current directory,
     * "." likewise but prints), then the operand itself. */
    if (have_operand && dir[0] != '/' &&
        strncmp(dir, "./", 2) != 0 && strncmp(dir, "../", 3) != 0 &&
        strcmp(dir, ".") != 0 && strcmp(dir, "..") != 0) {
        const char *cdpath = var_get("CDPATH");
        if (cdpath) {
            char *copy = xstrdup(cdpath);
            int rc = -1;
            for (char *d = copy; d && rc < 0;) {
                char *colon = strchr(d, ':');
                if (colon) *colon = '\0';
                char *candidate;
                if (!*d) {
                    candidate = xstrdup(dir);
                } else {
                    size_t dl = strlen(d);
                    StrBuf sb = {0};
                    sb_puts(&sb, d);
                    if (d[dl - 1] != '/') sb_putc(&sb, '/');
                    sb_puts(&sb, dir);
                    candidate = sb_steal(&sb);
                }
                struct stat cst;
                if (stat(candidate, &cst) == 0 &&
                    S_ISDIR(cst.st_mode))
                    rc = crush_change_dir_ex("cd", candidate,
                                             *d != '\0', physical,
                                             dash_e);
                free(candidate);
                d = colon ? colon + 1 : NULL;
            }
            free(copy);
            if (rc >= 0) return rc;
        }
    }
    return crush_change_dir_ex("cd", dir, 0, physical, dash_e);
}

static int bi_echo(char **argv, int argc) {
    int newline = 1, escapes = 0, start = 1;
    while (start < argc && argv[start][0] == '-' &&
           argv[start][1] &&
           strspn(argv[start] + 1, "neE") ==
               strlen(argv[start] + 1)) {
        for (const char *p = argv[start] + 1; *p; p++) {
            if (*p == 'n') newline = 0;
            else escapes = *p == 'e';
        }
        start++;
    }
    int stop = 0;
    for (int i = start; i < argc && !stop; i++) {
        if (i > start) putchar(' ');
        if (!escapes) {
            fputs(argv[i], stdout);
            continue;
        }
        for (const char *p = argv[i]; *p && !stop; p++) {
            if (*p != '\\' || !p[1]) {
                putchar(*p);
                continue;
            }
            p++;
            switch (*p) {
            case 'a': putchar('\a'); break;
            case 'b': putchar('\b'); break;
            case 'c': stop = 1; newline = 0; break;
            case 'e': putchar('\033'); break;
            case 'f': putchar('\f'); break;
            case 'n': putchar('\n'); break;
            case 'r': putchar('\r'); break;
            case 't': putchar('\t'); break;
            case 'v': putchar('\v'); break;
            case '\\': putchar('\\'); break;
            case '0': {
                int value = 0, digits = 0;
                while (digits < 3 && p[1] >= '0' && p[1] <= '7') {
                    value = value * 8 + (*++p - '0');
                    digits++;
                }
                putchar(value);
                break;
            }
            case 'x': {
                int value = 0, digits = 0;
                while (digits < 2 &&
                       isxdigit((unsigned char)p[1])) {
                    p++;
                    value = value * 16 +
                        (isdigit((unsigned char)*p)
                             ? *p - '0'
                             : tolower((unsigned char)*p) - 'a' + 10);
                    digits++;
                }
                if (digits) putchar(value);
                else fputs("\\x", stdout);
                break;
            }
            default:
                putchar('\\');
                putchar(*p);
                break;
            }
        }
    }
    if (newline) putchar('\n');
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "crush: echo: %s\n", strerror(errno));
        clearerr(stdout);
        return 1;
    }
    return 0;
}

/* export / readonly / local share NAME[=value] arguments. */
static int bi_export(char **argv, int argc) {
    int unexport = 0;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        if (strcmp(argv[i], "-p") == 0) {
            i++;
        } else if (strcmp(argv[i], "-n") == 0) {
            unexport = 1;
            i++;
        } else if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else {
            fprintf(stderr, "crush: export: %s: invalid option\n",
                    argv[i]);
            return 1;
        }
    }
    if (i >= argc)
        return var_print(stdout, VAR_PRINT_EXPORTED);
    int rc = 0;
    for (; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        size_t nlen = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        if (!valid_name(argv[i], nlen)) {
            fprintf(stderr, "crush: export: '%s': not a valid name\n",
                    argv[i]);
            rc = 1;
            continue;
        }
        char *name = xstrndup(argv[i], nlen);
        if (unexport) {
            for (Var *v = g_vars; v; v = v->next) {
                if (strcmp(v->name, name) == 0) {
                    v->exported = 0;
                    unsetenv(name);
                    break;
                }
            }
        } else if (var_export(name, eq ? eq + 1 : NULL) < 0) {
            fprintf(stderr, "crush: export: %s: readonly variable\n",
                    name);
            rc = 1;
            special_builtin_error();
        }
        free(name);
    }
    return rc;
}

static int bi_readonly(char **argv, int argc) {
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        if (strcmp(argv[i], "-p") == 0) i++;
        else if (strcmp(argv[i], "--") == 0) { i++; break; }
        else {
            fprintf(stderr, "crush: readonly: %s: invalid option\n",
                    argv[i]);
            return 1;
        }
    }
    if (i >= argc)
        return var_print(stdout, VAR_PRINT_READONLY);
    int rc = 0;
    for (; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        size_t nlen = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        if (!valid_name(argv[i], nlen)) {
            fprintf(stderr,
                    "crush: readonly: '%s': not a valid name\n",
                    argv[i]);
            rc = 1;
            continue;
        }
        char *name = xstrndup(argv[i], nlen);
        if (var_readonly(name, eq ? eq + 1 : NULL) < 0) {
            fprintf(stderr,
                    "crush: readonly: %s: readonly variable\n", name);
            rc = 1;
            special_builtin_error();
        }
        free(name);
    }
    return rc;
}

static int bi_local(char **argv, int argc) {
    if (g_function_depth == 0) {
        fprintf(stderr,
                "crush: local: only meaningful inside a function\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) continue;
        char *eq = strchr(argv[i], '=');
        size_t nlen = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        if (!valid_name(argv[i], nlen)) {
            fprintf(stderr, "crush: local: '%s': not a valid name\n",
                    argv[i]);
            rc = 1;
            continue;
        }
        char *name = xstrndup(argv[i], nlen);
        if (var_set_local(name, eq ? eq + 1 : NULL) < 0) {
            fprintf(stderr, "crush: local: %s: readonly variable\n",
                    name);
            rc = 1;
        }
        free(name);
    }
    return rc;
}

static int bi_unset(char **argv, int argc) {
    int mode = 0; /* 0 either, 'v' variable, 'f' function */
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        if (strcmp(argv[i], "-v") == 0) mode = 'v';
        else if (strcmp(argv[i], "-f") == 0) mode = 'f';
        else if (strcmp(argv[i], "--") == 0) { i++; break; }
        else {
            fprintf(stderr, "crush: unset: %s: invalid option\n",
                    argv[i]);
            return 1;
        }
        i++;
    }
    int rc = 0;
    for (; i < argc; i++) {
        if (mode == 'f') {
            function_unset(argv[i]);
            continue;
        }
        if (!valid_name(argv[i], strlen(argv[i]))) {
            fprintf(stderr, "crush: unset: '%s': not a valid name\n",
                    argv[i]);
            rc = 1;
            continue;
        }
        if (mode == 'v' || var_is_set(argv[i])) {
            if (var_unset(argv[i]) < 0) {
                fprintf(stderr,
                        "crush: unset: %s: readonly variable\n",
                        argv[i]);
                rc = 1;
                special_builtin_error();
            }
        } else {
            function_unset(argv[i]);
        }
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Jobs: jobs / reap / fg / bg / kill / wait                           */
/* ------------------------------------------------------------------ */

/* Resolve fg/bg's optional job argument: %n, %%, %+, bare n, or
 * the current job. Caller must have reaped. */
static Job *default_job(void) {
    Job *cur = jobs_default();
    if (!cur && g_njobs > 0) cur = &g_jobs[g_njobs - 1];
    return cur;
}

static Job *resolve_job_arg(const char *a) {
    if (a[0] == '%')
        return jobs_find_spec(a);
    char *end = NULL;
    long id = strtol(a, &end, 10);
    if (end == a || *end != '\0' || id <= 0 || id > 1000000)
        return NULL;
    return jobs_find((int)id);
}

static Job *resolve_job(char **argv, int argc) {
    if (argc <= 1) return default_job();
    return resolve_job_arg(argv[1]);
}

static int bi_fg(char **argv, int argc) {
    if (shell_option_get(OPT_POSIX) &&
        !shell_option_get(OPT_MONITOR)) {
        fprintf(stderr, "crush: fg: job control is disabled\n");
        return 1;
    }
    jobs_reap(0);
    Job *j = resolve_job(argv, argc);
    if (!j) {
        fprintf(stderr, "crush: fg: no such job\n");
        return 1;
    }
    if (!j->done) {
        printf("%s\n", j->cmdline);
        fflush(stdout);
    }
    int rc = jobs_wait(j);
    jobs_remove_done();
    return rc;
}

static int bi_bg(char **argv, int argc) {
    if (shell_option_get(OPT_POSIX) &&
        !shell_option_get(OPT_MONITOR)) {
        fprintf(stderr, "crush: bg: job control is disabled\n");
        return 1;
    }
    jobs_reap(0);
    int rc = 0;
    int n = argc > 1 ? argc - 1 : 1;
    for (int i = 0; i < n; i++) {
        Job *j = argc > 1 ? resolve_job_arg(argv[1 + i])
                           : default_job();
        if (!j || j->done) {
            fprintf(stderr, "crush: bg: no such job\n");
            rc = 1;
            continue;
        }
        int id = j->id;
        pid_t pid = j->pid;
        char *cmdline = xstrdup(j->cmdline);
        if (jobs_is_stopped(j)) {
            jobs_bg(j);
        } else if (!shell_option_get(OPT_POSIX)) {
            fprintf(stderr,
                    "crush: bg: job %d already in background\n",
                    id);
            free(cmdline);
            rc = 1;
            continue;
        }
        /* POSIX: already running is ignored, success. */
        printf("[%d] %s &\n", id, cmdline);
        fflush(stdout);
        free(cmdline);
        g_last_bg_pid = pid;
    }
    return rc;
}

static int bi_kill(char **argv, int argc) {
    int sig = SIGTERM, start = 1;
    if (argc > 1 && strcmp(argv[1], "-l") == 0) {
        if (argc == 2) {
            for (int s = 1; s < 32; s++)
                printf("%d %s\n", s, crush_signal_name_bare(s));
            return 0;
        }
        int rc = 0;
        for (int i = 2; i < argc; i++) {
            long v;
            if (parse_long_arg(argv[i], &v) == 0) {
                /* An exit status 128+n names signal n. */
                if (v > 128) v -= 128;
                if (v >= 0 && v < 65)
                    printf("%s\n", crush_signal_name_bare((int)v));
                else {
                    fprintf(stderr, "crush: kill: %s: invalid "
                                    "signal number\n", argv[i]);
                    rc = 1;
                }
            } else {
                int number = crush_signal_number(argv[i]);
                if (number < 0) {
                    fprintf(stderr, "crush: kill: %s: invalid "
                                    "signal name\n", argv[i]);
                    rc = 1;
                } else {
                    printf("%d\n", number);
                }
            }
        }
        return rc;
    }
    if (argc > 1 && strcmp(argv[1], "-s") == 0) {
        if (argc < 3) {
            fprintf(stderr, "usage: kill -s signal pid|%%job ...\n");
            return 1;
        }
        sig = crush_signal_number(argv[2]);
        if (sig < 0) {
            fprintf(stderr, "crush: kill: unknown signal '%s'\n",
                    argv[2]);
            return 1;
        }
        start = 3;
    } else if (argc > 1 && strcmp(argv[1], "--") == 0) {
        start = 2;
    } else if (argc > 1 && argv[1][0] == '-' && argv[1][1]) {
        sig = crush_signal_number(argv[1] + 1);
        if (sig < 0) {
            /* An unrecognised -signal is an error, never a pid:
             * falling through would send SIGTERM to the next
             * argument (kill -Z $$ used to kill the shell). */
            fprintf(stderr, "crush: kill: %s: invalid signal\n",
                    argv[1]);
            return 1;
        }
        start = 2;
    }
    if (argc <= start) {
        fprintf(stderr, "usage: kill [-signal] pid|%%job ...\n");
        return 1;
    }
    jobs_reap(0);
    int rc = 0;
    for (int i = start; i < argc; i++) {
        if (argv[i][0] == '%') {
            Job *j = jobs_find_spec(argv[i]);
            if (!j) {
                fprintf(stderr, "crush: kill: %s: no such job\n", argv[i]);
                rc = 1;
                continue;
            }
            if (jobs_signal(j, sig) < 0) {
                fprintf(stderr, "crush: kill: %s: %s\n", argv[i],
                        strerror(errno));
                rc = 1;
            }
        } else {
            char *end = NULL;
            long pid = strtol(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0' || pid == 0 ||
                pid == -1 || pid > 4194304 || pid < -4194304 ||
                kill((pid_t)pid, sig) != 0) {
                fprintf(stderr, "crush: kill: %s: %s\n", argv[i],
                        *end ? "not a pid" : strerror(errno));
                rc = 1;
            }
        }
    }
    return rc;
}

static int bi_wait(char **argv, int argc) {
    /* A trapped signal interrupts wait with 128 + signal (POSIX);
     * the executor runs the trap action at the next command
     * boundary, preserving this status as $?. */
    jobs_wait_set_interruptible(1);
    int rc = 0;
    if (argc == 1) {
        rc = jobs_wait_all();
    } else {
        for (int i = 1; i < argc; i++) {
            int st = jobs_wait_spec(argv[i]);
            if (st < 0) {
                rc = 127;
            } else {
                rc = st;
            }
            if (jobs_wait_interrupted()) {
                rc = st;
                break; /* later specs wait for a later wait */
            }
        }
    }
    jobs_wait_set_interruptible(0);
    int sig = jobs_wait_interrupted();
    return sig ? 128 + sig : rc;
}

/* ------------------------------------------------------------------ */
/* Scripts, aliases, history, trace, misc                              */
/* ------------------------------------------------------------------ */

/* Find `name` on $PATH; mode is X_OK (type) or R_OK (source).
 * Returns a malloc'd path or NULL. Names with '/' are not searched. */
const char *crush_default_path(void) {
    static char buf[1024];
    if (!buf[0]) {
        size_t n = confstr(_CS_PATH, buf, sizeof(buf));
        if (n == 0 || n > sizeof(buf))
            snprintf(buf, sizeof(buf), "/bin:/usr/bin");
    }
    return buf;
}

static char *search_path_ex(const char *name, int mode,
                            const char *path_override) {
    if (strchr(name, '/')) return NULL;
    const char *path = path_override;
    if (!path) path = var_get("PATH");
    if (!path) path = crush_default_path();
    char *copy = xstrdup(path);
    char *result = NULL;
    /* Manual split: an empty PATH element means ".", and strtok()
     * would silently skip it. */
    for (char *dir = copy; dir && !result;) {
        char *colon = strchr(dir, ':');
        if (colon) *colon = '\0';
        char *candidate = path_join(*dir ? dir : ".", name);
        if (access(candidate, mode) == 0) result = candidate;
        else free(candidate);
        dir = colon ? colon + 1 : NULL;
    }
    free(copy);
    return result;
}

static char *search_path(const char *name, int mode) {
    return search_path_ex(name, mode, NULL);
}

char *crush_search_path(const char *name, const char *path) {
    return search_path_ex(name, X_OK, path);
}

static int bi_source(char **argv, int argc) {
    int i = 1;
    if (i < argc && strcmp(argv[i], "--") == 0) i++;
    if (i >= argc) {
        fprintf(stderr, "usage: source file [args...]\n");
        return 1;
    }
    const char *path = argv[i];
    char *found = NULL;
    if (access(path, R_OK) != 0) {
        found = search_path(path, R_OK);
        if (found) path = found;
    }
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode) ||
        access(path, R_OK) != 0) {
        fprintf(stderr, "crush: %s: cannot open %s\n", argv[0],
                argv[i]);
        free(found);
        /* A special builtin that cannot open its file exits a
         * non-interactive shell, as in dash. */
        if (!g_interactive && !crush_no_special_fatal &&
            !g_should_exit) {
            g_should_exit = 1;
            g_exit_code = 2;
        }
        return 1;
    }
    /* With arguments they become the file's positional
     * parameters; without, the file sees the caller's. */
    int pushed = 0;
    if (argc > i + 1) {
        pos_push(argv[i], argv + i + 1, argc - i - 1);
        pushed = 1;
    }
    int rc = run_script_file_ex(path, 1);
    if (pushed) pos_pop();
    free(found);
    return rc;
}

/* POSIX alias listing: name='value' with embedded single
 * quotes escaped as '\'', so the output can be re-read. */
static void print_alias(const char *name, const char *value) {
    printf("%s='", name);
    for (const char *p = value; *p; p++) {
        if (*p == '\'')
            printf("'\\''");
        else
            putchar(*p);
    }
    printf("'\n");
}

static int bi_alias(char **argv, int argc) {
    int i = 1;
    if (i < argc && strcmp(argv[i], "-p") == 0)
        i++;
    if (i < argc && strcmp(argv[i], "--") == 0)
        i++;
    if (i >= argc) {
        /* Sorted by name, so listing round-trips through
         * `eval alias $(alias)` unchanged. */
        int n = 0;
        for (Alias *a = g_aliases; a; a = a->next) n++;
        Alias **all = xmalloc(sizeof(Alias *) * (size_t)(n ? n : 1));
        n = 0;
        for (Alias *a = g_aliases; a; a = a->next) all[n++] = a;
        for (int a = 1; a < n; a++) {
            Alias *tmp = all[a];
            int b = a - 1;
            while (b >= 0 && strcmp(all[b]->name, tmp->name) > 0) {
                all[b + 1] = all[b];
                b--;
            }
            all[b + 1] = tmp;
        }
        for (int a = 0; a < n; a++)
            print_alias(all[a]->name, all[a]->value);
        free(all);
        return 0;
    }
    int rc = 0;
    for (; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq && eq != argv[i]) {
            char *name = xstrndup(argv[i], (size_t)(eq - argv[i]));
            alias_set(name, eq + 1);
            free(name);
        } else {
            const char *v = alias_get(argv[i]);
            if (v) print_alias(argv[i], v);
            else {
                fprintf(stderr, "crush: alias: %s: not found\n", argv[i]);
                rc = 1;
            }
        }
    }
    return rc;
}

static int bi_unalias(char **argv, int argc) {
    if (argc < 2) {
        fprintf(stderr, "usage: unalias name...\n");
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "-a") == 0) {
        alias_free_all();
        return 0;
    }
    int rc = 0;
    int start = 1;
    if (start < argc && strcmp(argv[start], "--") == 0)
        start++;
    for (int i = start; i < argc; i++) {
        if (!alias_unset(argv[i])) {
            fprintf(stderr, "crush: unalias: %s: not found\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

static int bi_trace(char **argv, int argc) {
    if (argc == 1) {
        printf("trace %s\n", g_trace ? "on" : "off");
        return 0;
    }
    if (strcmp(argv[1], "on") == 0) { g_trace = 1; return 0; }
    if (strcmp(argv[1], "off") == 0) { g_trace = 0; return 0; }
    fprintf(stderr, "usage: trace [on|off]\n");
    return 1;
}

/* Describe how a name resolves. Returns 0 when found.
 * skip_function is for `command -V`. */
static int is_shell_keyword(const char *name) {
    static const char *const keywords[] = {
        "if", "then", "else", "elif", "fi", "case", "esac",
        "for", "while", "until", "do", "done", "in", "{", "}",
        "!", "function", NULL
    };
    for (int i = 0; keywords[i]; i++)
        if (strcmp(name, keywords[i]) == 0) return 1;
    return 0;
}

/* Absolute form of an executable path with a slash, for
 * `command -v ./foo`. Caller frees. */
static char *absolute_path(const char *name) {
    char *rp = realpath(name, NULL);
    if (rp) return rp;
    if (name[0] == '/') return xstrdup(name);
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) return xstrdup(name);
    StrBuf sb = {0};
    sb_puts(&sb, cwd);
    sb_putc(&sb, '/');
    sb_puts(&sb, name);
    return sb_steal(&sb);
}

static int describe_command_ex(const char *name, int skip_function,
                               int type_only, int command_mode,
                               int default_path) {
    if (is_shell_keyword(name)) {
        if (type_only) printf("keyword\n");
        else printf("%s is a shell keyword\n", name);
        return 0;
    }
    const char *alias = alias_get(name);
    const char *abbr = shell_option_get(OPT_POSIX)
                           ? NULL
                           : crush_abbr_get(name);
    if (alias) {
        if (type_only) printf("alias\n");
        else printf("%s is aliased to '%s'\n", name, alias);
        return 0;
    }
    if (abbr) {
        if (type_only) printf("alias\n");
        else printf("%s is an abbreviation for '%s'\n", name, abbr);
        return 0;
    }
    if (is_special_builtin(name) ||
        (command_mode && is_intrinsic_builtin(name))) {
        if (type_only) printf("builtin\n");
        else printf("%s is a shell builtin\n", name);
        return 0;
    }
    ShellFunction *fn = skip_function ? NULL : function_get(name);
    if (fn) {
        if (type_only) {
            printf("function\n");
        } else {
            printf("%s is a function\n", name);
            function_print(fn, stdout);
        }
        return 0;
    }
    /* In command mode (and POSIX mode generally) substitutive
     * and crush-only builtins resolve through PATH: the
     * description names the external path. */
    int via_path = command_mode || shell_option_get(OPT_POSIX);
    if (is_builtin(name) && !is_crush_only_builtin(name) &&
        !(strcmp(name, "ls") == 0 && !g_cfg.builtin_ls)) {
        if (type_only) {
            printf("builtin\n");
        } else if (via_path && !is_intrinsic_builtin(name)) {
            /* Substitutive builtin: name both the builtin and
             * the PATH entry command -v reports. */
            char *found = search_path_ex(
                name, X_OK,
                default_path ? crush_default_path() : NULL);
            if (found) {
                printf("%s is a shell builtin (%s)\n", name,
                       found);
                free(found);
            } else {
                printf("%s is a shell builtin\n", name);
            }
        } else {
            printf("%s is a shell builtin\n", name);
        }
        return 0;
    }
    if (strchr(name, '/')) {
        if (access(name, X_OK) == 0) {
            if (type_only) {
                printf("file\n");
            } else {
                char *abs = absolute_path(name);
                printf("%s is %s\n", name, abs);
                free(abs);
            }
            return 0;
        }
    } else {
        char *found = search_path_ex(
            name, X_OK,
            default_path ? crush_default_path() : NULL);
        if (found) {
            if (type_only) printf("file\n");
            else printf("%s is %s\n", name, found);
            free(found);
            return 0;
        }
    }
    if (!type_only && !command_mode)
        fprintf(stderr, "crush: type: %s: not found\n", name);
    return 1;
}

static int describe_command(const char *name, int skip_function,
                            int type_only) {
    return describe_command_ex(name, skip_function, type_only, 0, 0);
}

static int bi_type(char **argv, int argc) {
    int type_only = 0;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        if (strcmp(argv[i], "-t") == 0) type_only = 1;
        else if (strcmp(argv[i], "-a") == 0 ||
                 strcmp(argv[i], "-p") == 0 ||
                 strcmp(argv[i], "-P") == 0) {
            /* accepted; single-description output */
        } else if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else break;
        i++;
    }
    if (i >= argc) {
        fprintf(stderr, "usage: type name...\n");
        return 1;
    }
    int rc = 0;
    for (; i < argc; i++)
        if (describe_command(argv[i], 0, type_only) != 0)
            rc = 1;
    return rc;
}


/* ------------------------------------------------------------------ */
/* Navigation: frecency store, z, directory history, autocd support   */
/*                                                                    */
/* Every successful directory change (cd/z/autocd/prevd/nextd) is    */
/* recorded in a frecency store ($XDG_DATA_HOME/crush/dirs, else     */
/* ~/.local/share/crush/dirs; CRUSH_DIRS_FILE overrides, mainly for  */
/* tests). Writes are atomic (temp file + rename), the store is      */
/* capped at 500 entries and stale directories are pruned. The       */
/* session directory history backs prevd/nextd/dirh.                 */
/* ------------------------------------------------------------------ */

typedef struct {
    char *path;
    double rank;
    long last; /* epoch seconds of the last visit */
} DirEnt;

static char *dirs_store_path(void) {
    const char *override = getenv("CRUSH_DIRS_FILE");
    if (override && *override) return xstrdup(override);
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        char *d = path_join(xdg, "crush");
        char *f = path_join(d, "dirs");
        free(d);
        return f;
    }
    const char *home = home_dir();
    if (!home) return xstrdup(".local/share/crush/dirs");
    char *a = path_join(home, ".local");
    char *b = path_join(a, "share");
    char *c = path_join(b, "crush");
    char *f = path_join(c, "dirs");
    free(a); free(b); free(c);
    return f;
}

static double dir_score(const DirEnt *e, long now) {
    long age = now - e->last;
    double factor = age < 3600 ? 4.0
                  : age < 86400 ? 2.0
                  : age < 604800 ? 0.5 : 0.25;
    return e->rank * factor;
}

/* Set by dirs_load() when it dropped stale entries, so callers
 * that do not otherwise save (a failed `z`) can persist the prune
 * instead of leaving deleted directories in the store file. */
static int dirs_pruned = 0;

static DirEnt *dirs_load(int *out_n) {
    *out_n = 0;
    dirs_pruned = 0;
    char *path = dirs_store_path();
    struct stat pst;
    if (stat(path, &pst) != 0 || !S_ISREG(pst.st_mode)) {
        free(path);
        return NULL; /* missing, or a FIFO/device: never block */
    }
    FILE *f = fopen(path, "re");
    free(path);
    if (!f) return NULL;
    DirEnt *ents = NULL;
    int n = 0, cap = 0;
    char *line = NULL;
    size_t linecap = 0;
    ssize_t len;
    int lines = 0;
    while (lines++ < 10000 && (len = getline(&line, &linecap, f)) > 0) {
        if (len > 8192)
            continue; /* no real path is this long */
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        /* Format: path<TAB>rank<TAB>last-visit-epoch. The last two
         * fields are parsed from the right so paths may contain
         * tabs in principle. */
        char *tab2 = strrchr(line, '\t');
        if (!tab2) continue;
        *tab2 = '\0';
        char *tab1 = strrchr(line, '\t');
        if (!tab1) continue;
        *tab1 = '\0';
        if (!*line) continue;
        struct stat st;
        if (stat(line, &st) != 0 || !S_ISDIR(st.st_mode)) {
            dirs_pruned = 1;
            continue; /* prune stale entries */
        }
        if (n + 1 > cap) {
            cap = cap ? cap * 2 : 32;
            ents = xrealloc(ents, sizeof(DirEnt) * (size_t)cap);
        }
        ents[n].path = xstrdup(line);
        double rank = strtod(tab1 + 1, NULL);
        if (!isfinite(rank) || rank < 0)
            rank = 0; /* nan/inf in a hostile store poison scoring */
        if (rank > 10000.0)
            rank = 10000.0;
        ents[n].rank = rank;
        ents[n].last = strtol(tab2 + 1, NULL, 10);
        n++;
    }
    free(line);
    fclose(f);
    *out_n = n;
    return ents;
}

static void dirs_free(DirEnt *ents, int n) {
    for (int i = 0; i < n; i++) free(ents[i].path);
    free(ents);
}

static int dir_ent_cmp(const void *pa, const void *pb) {
    const DirEnt *a = pa, *b = pb;
    long now = (long)time(NULL);
    double sa = dir_score(a, now), sb = dir_score(b, now);
    if (sa != sb) return sa > sb ? -1 : 1;
    return strcmp(a->path, b->path);
}

static void mkdir_parents_of(const char *file) {
    char *copy = xstrdup(file);
    char *slash = strrchr(copy, '/');
    if (slash && slash != copy) {
        *slash = '\0';
        for (char *p = copy + 1; *p; p++) {
            if (*p == '/') {
                *p = '\0';
                mkdir(copy, 0755);
                *p = '/';
            }
        }
        mkdir(copy, 0755);
    }
    free(copy);
}

static void dirs_save(DirEnt *ents, int n) {
    if (n > 500) { /* cap: keep the 500 highest-frecency entries */
        qsort(ents, (size_t)n, sizeof(DirEnt), dir_ent_cmp);
        for (int i = 500; i < n; i++) free(ents[i].path);
        n = 500;
    }
    char *path = dirs_store_path();
    mkdir_parents_of(path);
    StrBuf tmpname = {0};
    sb_printf(&tmpname, "%s.tmpXXXXXX", path);
    char *tmp = sb_steal(&tmpname);
    int fd = mkstemp(tmp);
    if (fd < 0) {
        free(tmp);
        free(path);
        return; /* recording must never break cd */
    }
    FILE *f = fdopen(fd, "w");
    if (f) {
        int ok = 1;
        for (int i = 0; i < n && ok; i++)
            ok = fprintf(f, "%s\t%.4f\t%ld\n", ents[i].path,
                         ents[i].rank, ents[i].last) >= 0;
        if (ok && fflush(f) != 0)
            ok = 0;
        if (ok && fsync(fileno(f)) != 0)
            ok = 0;
        if (fclose(f) != 0)
            ok = 0;
        if (ok)
            rename(tmp, path); /* else keep the old store intact */
    } else {
        close(fd);
    }
    unlink(tmp);
    free(tmp);
    free(path);
}

static void dirs_record(const char *cwd) {
    if (!g_cfg.navigation_z || getenv("CRUSH_NO_Z") != NULL)
        return;
    int n = 0;
    DirEnt *ents = dirs_load(&n);
    long now = (long)time(NULL);
    int found = -1;
    double total = 0;
    for (int i = 0; i < n; i++) {
        total += ents[i].rank;
        if (strcmp(ents[i].path, cwd) == 0) found = i;
    }
    if (found >= 0) {
        ents[found].rank += 1.0;
        ents[found].last = now;
    } else {
        ents = xrealloc(ents, sizeof(DirEnt) * (size_t)(n + 1));
        ents[n].path = xstrdup(cwd);
        ents[n].rank = 1.0;
        ents[n].last = now;
        n++;
    }
    if (total > 1000.0) /* aging: keep ranks bounded */
        for (int i = 0; i < n; i++) ents[i].rank *= 0.9;
    dirs_save(ents, n);
    dirs_free(ents, n > 500 ? 500 : n);
}

/* Session directory history for prevd/nextd/dirh. */
static StrVec dir_history = {0};
static int dir_history_pos = -1;

static void dir_history_seed(void) {
    if (dir_history.len > 0) return;
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        sv_push_dup(&dir_history, cwd);
        dir_history_pos = 0;
    }
}

static void dir_history_push(const char *cwd) {
    dir_history_seed();
    /* A fresh jump truncates any "forward" entries. */
    while (dir_history.len > dir_history_pos + 1) {
        free(dir_history.items[--dir_history.len]);
        dir_history.items[dir_history.len] = NULL;
    }
    if (dir_history.len == 0 ||
        strcmp(dir_history.items[dir_history.len - 1], cwd) != 0)
        sv_push_dup(&dir_history, cwd);
    dir_history_pos = dir_history.len - 1;
}

/* The one directory-change path: chdir, PWD/OLDPWD, frecency and
 * session history stay consistent for cd/z/autocd alike. Also used
 * by exec.c for autocd. Returns the builtin status. */
/* Textually canonicalize @p dir against logical @p base:
 * "." and empty components vanish, ".." pops one component.
 * Symlinks are not resolved (that is -L). Caller frees. */
static char *logical_canonical(const char *base, const char *dir) {
    StrBuf full = {0};
    if (dir[0] == '/') {
        sb_puts(&full, dir);
    } else {
        sb_puts(&full, base);
        if (full.len == 0 || full.buf[full.len - 1] != '/')
            sb_putc(&full, '/');
        sb_puts(&full, dir);
    }
    char *path = sb_steal(&full);
    int double_slash = path[0] == '/' && path[1] == '/' &&
                       path[2] != '/';
    StrVec comps = {0};
    for (char *p = path; *p;) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (comps.len > 0) free(comps.items[--comps.len]);
            continue;
        }
        sv_push(&comps, xstrndup(start, len));
    }
    free(path);
    StrBuf out = {0};
    if (double_slash) sb_putc(&out, '/');
    if (comps.len == 0) sb_putc(&out, '/');
    for (int i = 0; i < comps.len; i++) {
        sb_putc(&out, '/');
        sb_puts(&out, comps.items[i]);
        free(comps.items[i]);
    }
    free(comps.items);
    return sb_steal(&out);
}

static int crush_change_dir_ex(const char *verb, const char *dir,
                               int print_dir, int physical,
                               int dash_e) {
    if (var_is_readonly("PWD") || var_is_readonly("OLDPWD")) {
        fprintf(stderr, "crush: %s: PWD/OLDPWD is readonly\n", verb);
        return 1;
    }
    char before[PATH_MAX];
    int have_before = getcwd(before, sizeof(before)) != NULL;
    /* Old logical directory: $PWD when it names "." */
    char *old_logical = NULL;
    const char *pwd = var_get("PWD");
    struct stat a, b;
    if (pwd && *pwd == '/' && stat(pwd, &a) == 0 &&
        stat(".", &b) == 0 && a.st_dev == b.st_dev &&
        a.st_ino == b.st_ino)
        old_logical = xstrdup(pwd);
    else if (have_before)
        old_logical = xstrdup(before);
    char *logical = NULL;
    if (!physical && old_logical)
        logical = logical_canonical(old_logical, dir);
    if (chdir(dir) != 0) {
        fprintf(stderr, "crush: %s: %s: %s\n", verb, dir,
                strerror(errno));
        free(old_logical);
        free(logical);
        return dash_e ? 2 : 1;
    }
    char cwd[PATH_MAX];
    int have_cwd = getcwd(cwd, sizeof(cwd)) != NULL;
    const char *new_pwd = NULL;
    if (physical) {
        if (have_cwd) new_pwd = cwd;
    } else if (logical) {
        /* -L: the canonicalized pathname is PWD even when a
         * symlink component makes it name another directory
         * than the physical cwd (cd -L link/../dev). */
        new_pwd = logical;
    } else if (have_cwd) {
        new_pwd = cwd;
    }
    const char *old_pwd = physical
                              ? (have_before ? before : NULL)
                              : old_logical;
    if (old_pwd) var_export("OLDPWD", old_pwd);
    int rc = 0;
    if (new_pwd) {
        var_export("PWD", new_pwd);
        if (print_dir) printf("%s\n", new_pwd);
        dirs_record(new_pwd);
        dir_history_push(new_pwd);
    } else {
        if (print_dir) printf("%s\n", dir);
        if (dash_e) rc = 1; /* changed, but PWD undetermined */
    }
    free(old_logical);
    free(logical);
    return rc;
}

int crush_change_dir(const char *verb, const char *dir, int print_dir) {
    return crush_change_dir_ex(verb, dir, print_dir, 0, 0);
}

static int contains_ci(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return 1;
    for (const char *p = haystack; *p; p++)
        if (strncasecmp(p, needle, nlen) == 0) return 1;
    return 0;
}

static int bi_z(char **argv, int argc) {
    if (!g_cfg.navigation_z || getenv("CRUSH_NO_Z") != NULL) {
        fprintf(stderr, "crush: z: disabled (navigation_z)\n");
        return 1;
    }
    if (argc == 1) {
        const char *home = var_get("HOME");
        if (!home) {
            fprintf(stderr, "crush: z: HOME not set\n");
            return 1;
        }
        return crush_change_dir("z", home, 0);
    }
    if (argc == 2 && strcmp(argv[1], "-") == 0) {
        const char *old = var_get("OLDPWD");
        if (!old) {
            fprintf(stderr, "crush: z: OLDPWD not set\n");
            return 1;
        }
        return crush_change_dir("z", old, 1);
    }
    if (argc == 2 && (strcmp(argv[1], "--help") == 0 ||
                      strcmp(argv[1], "-h") == 0)) {
        printf("usage: z [words...]  jump to the most frecent "
               "matching directory\n       z -          previous "
               "directory\n       z            home\n");
        return 0;
    }
    /* An exact existing directory path wins over frecency. */
    if (argc == 2) {
        struct stat st;
        if (stat(argv[1], &st) == 0 && S_ISDIR(st.st_mode) &&
            (strchr(argv[1], '/') || argv[1][0] == '.'))
            return crush_change_dir("z", argv[1], 0);
    }
    int n = 0;
    DirEnt *ents = dirs_load(&n);
    if (dirs_pruned) {
        /* Persist the prune now: a failed jump must not leave
         * deleted directories in the store for the next shell. */
        dirs_save(ents, n);
        if (n > 500)
            n = 500; /* dirs_save freed the tail past the cap */
    }
    char cwd[PATH_MAX];
    const char *here = getcwd(cwd, sizeof(cwd)) ? cwd : "";
    long now = (long)time(NULL);
    /* Two passes: last word matching the basename is preferred. */
    const char *best = NULL;
    double best_score = -1;
    for (int pass = 0; pass < 2 && !best; pass++) {
        for (int i = 0; i < n; i++) {
            int match = 1;
            for (int w = 1; w < argc && match; w++)
                match = contains_ci(ents[i].path, argv[w]);
            if (!match) continue;
            if (pass == 0) {
                const char *base = strrchr(ents[i].path, '/');
                base = base ? base + 1 : ents[i].path;
                if (!contains_ci(base, argv[argc - 1])) continue;
            }
            double score = dir_score(&ents[i], now);
            if (strcmp(ents[i].path, here) == 0)
                score = -0.5; /* staying put is the last resort */
            if (score > best_score) {
                best_score = score;
                best = ents[i].path;
            }
        }
    }
    if (!best) {
        fprintf(stderr, "crush: z: no match for");
        for (int w = 1; w < argc; w++) fprintf(stderr, " %s", argv[w]);
        fprintf(stderr, "\n");
        dirs_free(ents, n);
        return 1;
    }
    char *target = xstrdup(best);
    dirs_free(ents, n);
    int rc = crush_change_dir("z", target, 0);
    free(target);
    return rc;
}

static int bi_prevd_nextd(int delta) {
    dir_history_seed();
    int pos = dir_history_pos + delta;
    if (pos < 0 || pos >= dir_history.len) {
        fprintf(stderr, "crush: %s: no %s directory\n",
                delta < 0 ? "prevd" : "nextd",
                delta < 0 ? "previous" : "next");
        return 1;
    }
    const char *target = dir_history.items[pos];
    char before[PATH_MAX];
    int have_before = getcwd(before, sizeof(before)) != NULL;
    if (chdir(target) != 0) {
        fprintf(stderr, "crush: %s: %s: %s\n",
                delta < 0 ? "prevd" : "nextd", target, strerror(errno));
        return 1;
    }
    dir_history_pos = pos;
    if (have_before) var_export("OLDPWD", before);
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        var_export("PWD", cwd);
        printf("%s\n", cwd);
        dirs_record(cwd);
    }
    return 0;
}

static int bi_dirh(void) {
    dir_history_seed();
    for (int i = 0; i < dir_history.len; i++)
        printf("%s %d  %s\n", i == dir_history_pos ? "*" : " ", i + 1,
               dir_history.items[i]);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Abbreviations: abbr name 'expansion'                                */
/*                                                                     */
/* The table lives here; expansion happens in expand.c's command-    */
/* word scan (alias wins over an abbreviation of the same name).     */
/* The editor-visible expansion is the editor's layer; execution     */
/* always sees the expanded command either way.                      */
/* ------------------------------------------------------------------ */

typedef struct Abbr {
    char *name;
    char *value;
    struct Abbr *next;
} Abbr;

static Abbr *g_abbrs = NULL;

/* Looked up by expand.c during command-word substitution. */
const char *crush_abbr_get(const char *name) {
    for (Abbr *a = g_abbrs; a; a = a->next)
        if (strcmp(a->name, name) == 0) return a->value;
    return NULL;
}

static void abbr_set(const char *name, const char *value) {
    for (Abbr *a = g_abbrs; a; a = a->next) {
        if (strcmp(a->name, name) == 0) {
            free(a->value);
            a->value = xstrdup(value);
            return;
        }
    }
    Abbr *a = xmalloc(sizeof(Abbr));
    a->name = xstrdup(name);
    a->value = xstrdup(value);
    a->next = g_abbrs;
    g_abbrs = a;
}

static int abbr_unset(const char *name) {
    Abbr **pp = &g_abbrs;
    while (*pp) {
        if (strcmp((*pp)->name, name) == 0) {
            Abbr *dead = *pp;
            *pp = dead->next;
            free(dead->name);
            free(dead->value);
            free(dead);
            return 1;
        }
        pp = &(*pp)->next;
    }
    return 0;
}

static int bi_abbr(char **argv, int argc) {
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "-l") == 0)) {
        for (Abbr *a = g_abbrs; a; a = a->next)
            printf("abbr %s '%s'\n", a->name, a->value);
        return 0;
    }
    if (strcmp(argv[1], "-e") == 0 || strcmp(argv[1], "--erase") == 0) {
        if (argc < 3) {
            fprintf(stderr, "usage: abbr -e name...\n");
            return 1;
        }
        int rc = 0;
        for (int i = 2; i < argc; i++)
            if (!abbr_unset(argv[i])) {
                fprintf(stderr, "crush: abbr: %s: not found\n", argv[i]);
                rc = 1;
            }
        return rc;
    }
    if (argc == 2) {
        char *eq = strchr(argv[1], '=');
        if (eq && eq != argv[1]) {
            char *name = xstrndup(argv[1], (size_t)(eq - argv[1]));
            abbr_set(name, eq + 1);
            free(name);
            return 0;
        }
        const char *v = crush_abbr_get(argv[1]);
        if (v) {
            printf("abbr %s '%s'\n", argv[1], v);
            return 0;
        }
        fprintf(stderr, "crush: abbr: %s: not found\n", argv[1]);
        return 1;
    }
    /* abbr name expansion words... */
    StrBuf b = {0};
    for (int i = 2; i < argc; i++) {
        if (i > 2) sb_putc(&b, ' ');
        sb_puts(&b, argv[i]);
    }
    char *value = sb_steal(&b);
    abbr_set(argv[1], value);
    free(value);
    return 0;
}


/* ------------------------------------------------------------------ */
/* crush doctor: name what is wrong instead of failing silently       */
/* ------------------------------------------------------------------ */

static const char *const doctor_known_keys[] = {
    "theme", "prompt", "format", "symbol", "show_exit_code",
    "show_git", "duration_over_ms", "colors", "cwd", "git", "ok",
    "error", "user", "host", "time", "ghost", "history", "file",
    "max_entries", "ignore_dups", "jobs", "report_deaths",
    "completion", "enabled", "case_insensitive",
    "case_insensitive_completion", "editor", "autosuggestions",
    "syntax_highlighting", "listing", "icons", "listing_colors",
    "builtin_ls", "listing_enabled", "dirs_first", "navigation",
    "navigation_z", "export_ls_colors", "trace", "distro",
    "font_family", "font_name", "font", "greeting", "terminal",
    "integration", "title", "terminal_title", "name", "mode", "z",
    "greeting_enabled", "terminal_integration", "color_dir",
    "color_exec", "color_link", "color_broken", "color_code",
    "color_image", "color_archive", "color_doc", NULL
};

static const char *const doctor_bool_keys[] = {
    "show_exit_code", "show_git", "ignore_dups", "report_deaths",
    "enabled", "case_insensitive", "case_insensitive_completion",
    "autosuggestions", "syntax_highlighting",
    "listing_colors", "builtin_ls", "listing_enabled", "dirs_first",
    "navigation_z", "export_ls_colors", "trace", "terminal_title",
    "z", "integration", "title", "greeting", "greeting_enabled",
    "terminal_integration", NULL
};

static int key_in(const char *key, const char *const *list) {
    for (int i = 0; list[i]; i++)
        if (strcmp(key, list[i]) == 0) return 1;
    return 0;
}

static char *read_whole_file(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size > 16 * 1024 * 1024)
        return NULL; /* never block on a FIFO or read unbounded */
    FILE *f = fopen(path, "re");
    if (!f) return NULL;
    StrBuf b = {0};
    char chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        sb_putn(&b, chunk, got);
        if (b.len > 16u * 1024u * 1024u)
            break;
    }
    int bad = ferror(f) || b.len > 16u * 1024u * 1024u;
    fclose(f);
    if (bad) {
        sb_free(&b);
        return NULL;
    }
    return sb_steal(&b);
}

/* String value of "key" in a JSON text, or NULL. String-aware:
 * key names inside string values never match, and the first real
 * key wins, matching config.c. Doctor-grade, not a parser. */
static char *doctor_json_string(const char *json, const char *key) {
    size_t klen = strlen(key);
    const char *p = json;
    while (*p) {
        if (*p != '"') { p++; continue; }
        const char *start = ++p;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p++;
            p++;
        }
        if (!*p) return NULL;
        size_t len = (size_t)(p - start);
        p++; /* closing quote */
        const char *q = p;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        if (*q != ':' || len != klen || strncmp(start, key, klen) != 0)
            continue;
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        if (*q != '"') return NULL;
        q++;
        const char *end = q;
        while (*end && *end != '"') {
            if (*end == '\\' && end[1]) end++;
            end++;
        }
        return xstrndup(q, (size_t)(end - q));
    }
    return NULL;
}

static int bi_doctor(void) {
    int warnings = 0;
    char *dir = config_dir();
    char *json_path = path_join(dir, "config.json");
    char *startup = config_startup_path();
    char *legacy = config_legacy_startup_path();
    const char *state_text = "missing";
    switch (config_startup_state()) {
    case CONFIG_STARTUP_EXISTING: state_text = "present"; break;
    case CONFIG_STARTUP_LEGACY_IGNORED:
        state_text = "present (legacy config.crush runs first)"; break;
    case CONFIG_STARTUP_LEGACY_ONLY:
        state_text = "absent (config.crush will migrate on next "
                     "interactive start)"; break;
    case CONFIG_STARTUP_DISABLED:
        state_text = "disabled by CRUSH_NO_CONFIG"; break;
    default: state_text = "absent (template on next interactive "
                          "start)"; break;
    }
    printf("crush %s - %s\n", CRUSH_VERSION, CRUSH_TAGLINE);
    printf("config dir: %s\n", dir);
    printf("config.json: %s (%s)\n", json_path,
           access(json_path, F_OK) == 0 ? "present" : "absent");
    printf("startup.crush: %s (%s)\n", startup, state_text);
    printf("config.crush (legacy): %s (%s)\n", legacy,
           access(legacy, F_OK) == 0 ? "present" : "absent");
    printf("theme: %s\n", g_cfg.theme ? g_cfg.theme : "default");

    char *json = read_whole_file(json_path);
    if (json) {
        /* Walk string literals; a string followed by ':' is a key. */
        StrVec seen = {0};
        const char *p = json;
        while (*p) {
            if (*p != '"') { p++; continue; }
            const char *start = ++p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (!*p) break;
            char *key = xstrndup(start, (size_t)(p - start));
            p++;
            const char *q = p;
            while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
                q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\n' ||
                       *q == '\r')
                    q++;
                int dup = 0;
                for (int i = 0; i < seen.len; i++)
                    if (strcmp(seen.items[i], key) == 0) dup = 1;
                if (!dup) {
                    sv_push_dup(&seen, key);
                    if (key[0] != '_' &&
                        !key_in(key, doctor_known_keys)) {
                        printf("warning: unknown config key '%s' "
                               "(typo?)\n", key);
                        warnings++;
                    } else if (key_in(key, doctor_bool_keys) &&
                               *q != '{' && /* object form, e.g.
                                                "greeting": {...} */
                               strncmp(q, "true", 4) != 0 &&
                               strncmp(q, "false", 5) != 0) {
                        printf("warning: config key '%s' should be "
                               "true or false\n", key);
                        warnings++;
                    }
                }
            }
            free(key);
        }
        sv_free(&seen);
        char *theme = doctor_json_string(json, "theme");
        if (theme) {
            int nthemes = 0;
            const CrushTheme *all = crush_themes(&nthemes);
            int found = 0;
            for (int i = 0; i < nthemes; i++)
                if (strcmp(all[i].name, theme) == 0) found = 1;
            if (!found) {
                printf("warning: unknown theme '%s'\n", theme);
                warnings++;
            }
            free(theme);
        }
        char *icons = doctor_json_string(json, "icons");
        if (icons && strcmp(icons, "auto") != 0 &&
            strcmp(icons, "nerd") != 0 &&
            strcmp(icons, "unicode") != 0 &&
            strcmp(icons, "ascii") != 0 &&
            strcmp(icons, "none") != 0) {
            printf("warning: invalid icons mode '%s'\n", icons);
            warnings++;
        }
        free(icons);
    }

    const char *hist = g_cfg.history_file;
    char *hist_default = NULL;
    if (!hist) {
        const char *xdg = getenv("XDG_DATA_HOME");
        if (xdg && *xdg) {
            char *d = path_join(xdg, "crush");
            hist_default = path_join(d, "history");
            free(d);
        } else {
            const char *home = home_dir();
            hist_default = xstrdup(home ? home : "~");
            char *a = path_join(hist_default, ".local/share/crush/history");
            free(hist_default);
            hist_default = a;
        }
        hist = hist_default;
    }
    printf("history: %s (%d entries)\n", hist, history_count());
    jobs_reap(0);
    printf("jobs: %d active, %d total\n", jobs_active_count(), g_njobs);
    printf("editor: autosuggestions %s, syntax highlighting %s, "
           "completion %s, case-insensitive matching %s\n",
           g_cfg.autosuggestions ? "on" : "off",
           g_cfg.syntax_highlighting ? "on" : "off",
           g_cfg.completion ? "on" : "off",
           g_cfg.case_insensitive_completion ? "on" : "off");
    CrushIconMode icons = listing_resolve_icons(g_cfg.listing_icons);
    printf("icons: %s (listing colours %s, builtin ls %s)\n",
           icons == CRUSH_ICONS_NERD ? "nerd"
           : icons == CRUSH_ICONS_UNICODE
                 ? (g_cfg.listing_icons_ascii ? "ascii" : "unicode")
                 : "none",
           g_cfg.listing_colors ? "on" : "off",
           g_cfg.builtin_ls ? "on" : "off");
    printf("pipefail: %s, trace: %s\n", g_pipefail ? "on" : "off",
           g_trace ? "on" : "off");

    /* Detected distro (for the prompt identity) and chosen font. */
    char *distro = NULL;
    const char *env_distro = getenv("CRUSH_DISTRO");
    if (env_distro && *env_distro) {
        distro = xstrdup(env_distro);
    } else if (g_cfg.distro && *g_cfg.distro &&
               strcmp(g_cfg.distro, "auto") != 0) {
        distro = xstrdup(g_cfg.distro); /* explicit choice */
    } else {
        char *os = read_whole_file("/etc/os-release");
        if (!os) os = read_whole_file("/usr/lib/os-release");
        if (os) {
            for (char *line = strtok(os, "\n"); line;
                 line = strtok(NULL, "\n")) {
                if (strncmp(line, "ID=", 3) == 0) {
                    const char *v = line + 3;
                    if (*v == '"' || *v == '\'') v++;
                    distro = xstrdup(v);
                    size_t l = strlen(distro);
                    while (l > 0 && (distro[l - 1] == '"' ||
                                     distro[l - 1] == '\''))
                        distro[--l] = '\0';
                    break;
                }
            }
            free(os);
        }
    }
    printf("distro: %s\n", distro ? distro : "unknown");
    /* g_cfg.font_family covers font.name, font_name and
     * font_family alike (config.c is the only reader). */
    printf("font: %s\n",
           (g_cfg.font_family && *g_cfg.font_family)
               ? g_cfg.font_family
               : "not recorded (the terminal owns "
                 "the font; see crush config)");
    free(distro);
    free(json);
    free(hist_default);
    free(dir);
    free(json_path);
    free(startup);
    free(legacy);
    if (warnings)
        printf("doctor: %d warning(s)\n", warnings);
    else
        printf("doctor: ok\n");
    return warnings ? 1 : 0;
}

static int bi_crush(char **argv, int argc) {
    if (argc == 1) {
        jobs_reap(0);
        char *dir = config_dir();
        char *startup = config_startup_path();
        printf("crush %s - %s\n", CRUSH_VERSION, CRUSH_TAGLINE);
        printf("jobs: %d active, last status: %d, trace: %s, "
               "pipefail: %s\n",
               jobs_active_count(), g_last_status,
               g_trace ? "on" : "off", g_pipefail ? "on" : "off");
        printf("theme: %s\n", g_cfg.theme ? g_cfg.theme : "default");
        printf("config: %s/config.json\n", dir);
        printf("startup: %s\n", startup);
        free(dir);
        free(startup);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "reload") == 0) {
        config_load(); /* config.json + startup.crush, immediately */
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "config") == 0) {
        ConfiguratorResult result = {0, 0};
        int rc = configurator_run_ex(&result);
        /* Saved changes take effect in this shell at once: prompt,
         * colours, icons and extra aliases, no restart. */
        if (!g_terminate_sig &&
            (result.config_saved || result.extras_changed))
            config_load();
        return rc;
    }
    if (argc == 2 && strcmp(argv[1], "doctor") == 0)
        return bi_doctor();
    if (argc == 2 && (strcmp(argv[1], "help") == 0 ||
                      strcmp(argv[1], "--help") == 0)) {
        printf("usage: crush [config|reload|doctor]\n"
               "  crush         status summary\n"
               "  crush config  interactive configurator\n"
               "  crush reload  re-read config.json + startup.crush\n"
               "  crush doctor  check configuration and report\n");
        return 0;
    }
    fprintf(stderr, "usage: crush [config|reload|doctor]\n");
    return 1;
}


/* ------------------------------------------------------------------ */
/* POSIX builtins: set, shift, break/continue/return, trap, eval,    */
/* exec, getopts, command, read, test, umask, env                    */
/* ------------------------------------------------------------------ */

static int parse_long_arg(const char *s, long *out) {
    if (!s || !*s) return -1;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0') return -1;
    *out = v;
    return 0;
}

/* set: historical crush forms plus the POSIX dialect. */
static int bi_set(char **argv, int argc) {
    if (argc == 1) {
        if (shell_option_get(OPT_POSIX)) {
            var_print(stdout, VAR_PRINT_ALL);
            for (ShellFunction *fn = g_functions; fn; fn = fn->next)
                function_print(fn, stdout);
            return 0;
        }
        printf("trace %s\n", g_trace ? "on" : "off");
        printf("pipefail %s\n", g_pipefail ? "on" : "off");
        return 0;
    }
    /* Historical forms, unchanged. */
    if (strcmp(argv[1], "trace") == 0 ||
        strcmp(argv[1], "pipefail") == 0) {
        int is_trace = argv[1][0] == 't';
        if (argc == 2) {
            printf("%s %s\n", argv[1],
                   (is_trace ? g_trace : g_pipefail) ? "on" : "off");
            return 0;
        }
        if (argc == 3 && (strcmp(argv[2], "on") == 0 ||
                          strcmp(argv[2], "off") == 0)) {
            int on = strcmp(argv[2], "on") == 0;
            shell_option_set(is_trace ? OPT_TRACE : OPT_PIPEFAIL,
                             on);
            return 0;
        }
        fprintf(stderr, "usage: set [trace|pipefail] [on|off]\n");
        return 1;
    }
    int i = 1;
    while (i < argc) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            pos_set(NULL, argv + i + 1, argc - i - 1);
            return 0;
        }
        if (strcmp(arg, "-") == 0) {
            /* End of options; the rest are positional. Also
             * turns xtrace off, as in dash. */
            shell_option_set(OPT_XTRACE, 0);
            if (i + 1 < argc)
                pos_set(NULL, argv + i + 1, argc - i - 1);
            return 0;
        }
        if ((arg[0] == '-' || arg[0] == '+') && arg[1]) {
            int on = arg[0] == '-';
            /* Validate the whole cluster before applying. */
            const char *o_name = NULL;
            int o_consumes_next = 0;
            for (const char *p = arg + 1; *p; p++) {
                if (strchr("euxCfabhmnv", *p)) continue;
                if (*p == 'o') {
                    if (p[1]) o_name = p + 1;
                    else o_consumes_next = 1;
                    break;
                }
                fprintf(stderr, "crush: set: unknown option '%c'\n",
                        *p);
                return 1;
            }
            ShellOption named_opt = OPT_ERREXIT;
            if (o_name || o_consumes_next) {
                const char *name = o_name;
                if (o_consumes_next) {
                    if (i + 1 >= argc) {
                        /* set -o / set +o: list options. */
                        static const ShellOption all[] = {
                            OPT_ERREXIT, OPT_NOUNSET, OPT_XTRACE,
                            OPT_NOCLOBBER, OPT_NOGLOB,
                            OPT_ALLEXPORT, OPT_NOTIFY,
                            OPT_HASHALL, OPT_MONITOR,
                            OPT_NOEXEC, OPT_VERBOSE,
                            OPT_WORD_SPLIT, OPT_PIPEFAIL,
                            OPT_TRACE, OPT_IGNOREEOF, OPT_POSIX
                        };
                        for (size_t k = 0;
                             k < sizeof(all) / sizeof(all[0]); k++) {
                            const char *n = shell_option_name(all[k]);
                            int is_on = shell_option_get(all[k]);
                            if (on)
                                printf("%-16s%s\n", n,
                                       is_on ? "on" : "off");
                            else
                                printf("set %co %s\n",
                                       is_on ? '-' : '+', n);
                        }
                        return 0;
                    }
                    name = argv[i + 1];
                }
                if (shell_option_from_name(name, &named_opt) < 0) {
                    fprintf(stderr,
                            "crush: set: unknown option '%s'\n",
                            name);
                    return 1;
                }
            }
            for (const char *p = arg + 1; *p; p++) {
                switch (*p) {
                case 'e': shell_option_set(OPT_ERREXIT, on); break;
                case 'u': shell_option_set(OPT_NOUNSET, on); break;
                case 'x': shell_option_set(OPT_XTRACE, on); break;
                case 'C': shell_option_set(OPT_NOCLOBBER, on); break;
                case 'f': shell_option_set(OPT_NOGLOB, on); break;
                case 'a': shell_option_set(OPT_ALLEXPORT, on); break;
                case 'b': shell_option_set(OPT_NOTIFY, on); break;
                case 'h': shell_option_set(OPT_HASHALL, on); break;
                case 'm': shell_option_set(OPT_MONITOR, on); break;
                case 'n': shell_option_set(OPT_NOEXEC, on); break;
                case 'v': shell_option_set(OPT_VERBOSE, on); break;
                case 'o':
                    shell_option_set(named_opt, on);
                    p += strlen(p) - 1; /* name was inline */
                    break;
                }
            }
            i += o_consumes_next ? 2 : 1;
            continue;
        }
        /* First non-option argument: the rest are positional. */
        pos_set(NULL, argv + i, argc - i);
        return 0;
    }
    return 0;
}

static int bi_shift(char **argv, int argc) {
    int i = 1;
    if (i < argc && strcmp(argv[i], "--") == 0) i++;
    if (argc - i > 1) {
        fprintf(stderr, "usage: shift [n]\n");
        return 1;
    }
    long n = 1;
    if (i < argc && parse_long_arg(argv[i], &n) < 0) {
        fprintf(stderr, "crush: shift: '%s': numeric argument "
                        "required\n", argv[i]);
        return 1;
    }
    if (n < 0 || pos_shift((int)n) < 0) {
        fprintf(stderr, "crush: shift: cannot shift %ld "
                        "parameters\n", n);
        return 1;
    }
    return 0;
}

static int bi_break_continue(char **argv, int argc, int is_break) {
    const char *verb = is_break ? "break" : "continue";
    int i = 1;
    if (i < argc && strcmp(argv[i], "--") == 0) i++;
    if (argc - i > 1) {
        fprintf(stderr, "usage: %s [n]\n", verb);
        return 1;
    }
    long n = 1;
    if (i < argc && parse_long_arg(argv[i], &n) < 0) {
        fprintf(stderr, "crush: %s: '%s': numeric argument "
                        "required\n", verb, argv[i]);
        return 1;
    }
    if (g_loop_depth == 0) {
        fprintf(stderr, "crush: %s: no enclosing loop\n", verb);
        return 1;
    }
    if (n < 1) {
        fprintf(stderr, "crush: %s: %ld: loop count out of "
                        "range\n", verb, n);
        return 1;
    }
    flow_set(is_break ? FLOW_BREAK : FLOW_CONTINUE, (int)n, 0);
    return 0;
}

static int bi_return(char **argv, int argc) {
    int i = 1;
    if (i < argc && strcmp(argv[i], "--") == 0) i++;
    if (argc - i > 1) {
        fprintf(stderr, "usage: return [n]\n");
        return 1;
    }
    if (g_function_depth == 0 && crush_source_depth == 0) {
        fprintf(stderr, "crush: return: only meaningful inside "
                        "a function or sourced script\n");
        return 1;
    }
    long n = g_last_status;
    {
        int trap_status;
        if (trap_default_status(&trap_status))
            n = trap_status;
    }
    if (i < argc && parse_long_arg(argv[i], &n) < 0) {
        fprintf(stderr, "crush: return: '%s': numeric argument "
                        "required\n", argv[i]);
        return 1;
    }
    flow_set(FLOW_RETURN, 1, (int)(n & 0xFF));
    return (int)(n & 0xFF);
}

/* Signal name/number for trap: EXIT, 0, INT, SIGINT, 2. */
static int trap_signal_number(const char *s) {
    if (strcmp(s, "EXIT") == 0 || strcmp(s, "exit") == 0)
        return 0;
    if (strcmp(s, "ERR") == 0 || strcmp(s, "DEBUG") == 0 ||
        strcmp(s, "RETURN") == 0)
        return -2;
    int sig = crush_signal_number(s);
    if (sig < 0) {
        /* crush_signal_number may not accept a SIG prefix in
         * every spelling; try stripping it. */
        if (strncmp(s, "SIG", 3) == 0)
            sig = crush_signal_number(s + 3);
    }
    return sig;
}

static int bi_trap(char **argv, int argc) {
    if (argc == 1)
        return trap_print(stdout);
    if (strcmp(argv[1], "-l") == 0) {
        for (int sig = 1; sig < 32; sig++)
            printf("%d %s\n", sig, crush_signal_name_bare(sig));
        return 0;
    }
    int i = 1;
    int print_only = 0;
    if (strcmp(argv[i], "-p") == 0) {
        print_only = 1;
        i++;
        if (i < argc && strcmp(argv[i], "--") == 0) i++;
        if (i >= argc)
            return trap_print_all(stdout);
    } else if (strcmp(argv[i], "--") == 0) {
        i++;
        if (i >= argc) return trap_print(stdout);
    }
    if (print_only) {
        int rc = 0;
        for (; i < argc; i++) {
            int sig = trap_signal_number(argv[i]);
            if (sig < 0 || sig > CRUSH_TRAP_MAX) {
                fprintf(stderr, "crush: trap: '%s' is not a "
                                "signal name\n", argv[i]);
                rc = 1;
            } else {
                trap_print_one(stdout, sig);
            }
        }
        return rc;
    }
    /* A numeric first operand is a signal to reset, not an
     * action: `trap 2 QUIT` resets INT and QUIT. */
    {
        char *end = NULL;
        long v = strtol(argv[i], &end, 10);
        if (end != argv[i] && *end == '\0' && v >= 0 &&
            v <= CRUSH_TRAP_MAX) {
            int rc = 0;
            for (; i < argc; i++) {
                int sig = trap_signal_number(argv[i]);
                if (sig < 0 || trap_set(sig, NULL) < 0) {
                    fprintf(stderr,
                            "crush: trap: '%s' is not a signal "
                            "name\n", argv[i]);
                    rc = 1;
                }
            }
            return rc;
        }
    }
    const char *action = argv[i++];
    if (i >= argc) {
        fprintf(stderr, "usage: trap [action] signal...\n");
        return 1;
    }
    int rc = 0;
    for (; i < argc; i++) {
        int sig = trap_signal_number(argv[i]);
        if (sig == -2) {
            fprintf(stderr, "crush: trap: %s traps are not "
                            "supported\n", argv[i]);
            rc = 1;
            continue;
        }
        if (sig < 0 || sig > CRUSH_TRAP_MAX) {
            fprintf(stderr, "crush: trap: '%s' is not a signal "
                            "name (try EXIT, INT, TERM, ...)\n",
                    argv[i]);
            rc = 1;
            continue;
        }
        const char *act = strcmp(action, "-") == 0 ? NULL : action;
        if (trap_set(sig, act) < 0) {
            fprintf(stderr, "crush: trap: %s: cannot trap this "
                            "signal\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

static int bi_eval(char **argv, int argc) {
    int start = 1;
    if (start < argc && strcmp(argv[start], "--") == 0) start++;
    if (start >= argc) return 0;
    StrBuf b = {0};
    for (int i = start; i < argc; i++) {
        if (i > start) sb_putc(&b, ' ');
        sb_puts(&b, argv[i]);
    }
    char *text = sb_steal(&b);
    int blank = 1;
    for (const char *p = text; *p; p++)
        if (*p != ' ' && *p != '\t' && *p != '\n') blank = 0;
    int status = blank ? 0 : run_line(text);
    free(text);
    return status;
}

static int bi_exec(char **argv, int argc) {
    /* The executor special-cases exec before redirection
     * save/restore; this covers direct callers. */
    int i = 1;
    if (i < argc && strcmp(argv[i], "--") == 0) i++;
    if (i >= argc) return 0;
    return crush_exec_replace(argv + i, argc - i);
}

static int bi_getopts(char **argv, int argc) {
    if (argc < 3) {
        fprintf(stderr, "usage: getopts optstring name [args...]\n");
        return 1;
    }
    if (!valid_name(argv[2], strlen(argv[2]))) {
        fprintf(stderr, "crush: getopts: '%s': not a valid name\n",
                argv[2]);
        return 1;
    }
    char **args = argc > 3 ? argv + 3 : g_script_argv;
    int nargs = argc > 3 ? argc - 3 : g_script_argc;
    int opt = crush_getopts(argv[1], args, nargs);
    if (opt == -2) {
        fprintf(stderr, "crush: getopts: OPTIND/OPTARG: "
                        "readonly variable\n");
        return 1;
    }
    char value[2] = {(char)(opt < 0 ? '?' : opt), '\0'};
    if (var_set(argv[2], value) < 0) {
        fprintf(stderr, "crush: getopts: %s: readonly variable\n",
                argv[2]);
        return 1;
    }
    return opt < 0 ? 1 : 0;
}

static int bi_command(char **argv, int argc) {
    /* Execution is normally resolved by the executor (skipping
     * function lookup); -v/-V reporting lives here, as does the
     * fallback for direct callers. */
    int i = 1;
    int mode = 0; /* 'v' or 'V' */
    int default_path = 0;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (a[0] != '-' || a[1] == '\0') break;
        if (strspn(a + 1, "pvV") != strlen(a + 1)) break;
        for (const char *p = a + 1; *p; p++) {
            if (*p == 'p') default_path = 1;
            else mode = *p;
        }
    }
    if (i >= argc) return mode ? 1 : 0;
    const char *name = argv[i];
    if (mode == 'v') {
        const char *alias = alias_get(name);
        if (alias) {
            printf("alias ");
            print_alias(name, alias);
            return 0;
        }
        if (is_shell_keyword(name) || function_get(name) ||
            is_intrinsic_builtin(name)) {
            printf("%s\n", name);
            return 0;
        }
        if (strchr(name, '/')) {
            if (access(name, X_OK) == 0) {
                char *abs = absolute_path(name);
                printf("%s\n", abs);
                free(abs);
                return 0;
            }
            return 1;
        }
        char *found = search_path_ex(
            name, X_OK,
            default_path ? crush_default_path() : NULL);
        if (found) {
            printf("%s\n", found);
            free(found);
            return 0;
        }
        return 1;
    }
    if (mode == 'V')
        return describe_command_ex(name, 1, 0, 1, default_path);
    /* Nested `command command ...` and direct callers. */
    if (strcmp(name, "command") == 0)
        return bi_command(argv + i, argc - i);
    if (is_builtin(name) &&
        !(shell_option_get(OPT_POSIX) &&
          is_crush_only_builtin(name))) {
        if (shell_option_get(OPT_POSIX) &&
            !is_intrinsic_builtin(name) && !strchr(name, '/')) {
            char *found = search_path_ex(
                name, X_OK,
                default_path ? crush_default_path() : NULL);
            if (!found) {
                fprintf(stderr, "crush: %s: command not found\n",
                        name);
                return 127;
            }
            free(found);
        }
        crush_no_special_fatal++;
        int rc = run_builtin(argv + i, argc - i);
        crush_no_special_fatal--;
        return rc;
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid == 0) {
        if (default_path)
            var_export("PATH", crush_default_path());
        int status = crush_exec_replace(argv + i, argc - i);
        _exit(status & 0xFF);
    }
    return crush_wait_pid(pid, NULL);
}

/* read [-r] [-p prompt] [-u fd] [-d delim] [name...]
 * Reads one line byte-wise from the fd, so it never consumes
 * input belonging to the next command -- the canonical
 * `while read -r line; do ...; done <file` loop. */
static int bi_read(char **argv, int argc) {
    int raw = 0;
    int fd = STDIN_FILENO;
    char delim = '\n';
    const char *prompt = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] &&
           strcmp(argv[i], "--") != 0) {
        const char *opt = argv[i];
        int consumed_next = 0;
        int ok = 1;
        for (const char *p = opt + 1; *p && ok; p++) {
            switch (*p) {
            case 'r': raw = 1; break;
            case 's': break; /* silent: accepted, echo stays */
            case 'p':
                if (p[1]) { prompt = p + 1; p += strlen(p) - 1; }
                else if (i + 1 < argc) {
                    prompt = argv[i + 1];
                    consumed_next = 1;
                } else ok = 0;
                break;
            case 'u':
                if (p[1]) { fd = atoi(p + 1); p += strlen(p) - 1; }
                else if (i + 1 < argc) {
                    fd = atoi(argv[i + 1]);
                    consumed_next = 1;
                } else ok = 0;
                break;
            case 'd':
                if (p[1]) { delim = p[1]; p += strlen(p) - 1; }
                else if (i + 1 < argc) {
                    delim = argv[i + 1][0] ? argv[i + 1][0] : '\0';
                    consumed_next = 1;
                } else ok = 0;
                break;
            case 'n':
            case 'N':
            case 't':
                /* Accepted for compatibility; the count/timeout
                 * is not honoured. */
                if (!p[1] && i + 1 < argc) consumed_next = 1;
                p += strlen(p) - 1;
                break;
            default:
                ok = 0;
                break;
            }
        }
        if (!ok) {
            fprintf(stderr, "crush: read: %s: invalid option\n",
                    opt);
            return 1;
        }
        i += consumed_next ? 2 : 1;
    }
    if (i < argc && strcmp(argv[i], "--") == 0) i++;
    for (int k = i; k < argc; k++) {
        if (!valid_name(argv[k], strlen(argv[k]))) {
            fprintf(stderr, "crush: read: '%s': not a valid name\n",
                    argv[k]);
            return 1;
        }
    }
    if (prompt) {
        fputs(prompt, stderr);
        fflush(stderr);
    }
    StrBuf line = {0};
    StrBuf esc = {0}; /* per-byte: escaped by backslash */
    int got_any = 0;
    int hit_delim = 0;
    for (;;) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break; /* EOF */
        got_any = 1;
        if (delim != '\0' && c == delim) {
            hit_delim = 1;
            break;
        }
        if (delim == '\0' && c == '\0') {
            hit_delim = 1;
            break;
        }
        if (!raw && c == '\\') {
            char next;
            ssize_t m = read(fd, &next, 1);
            if (m <= 0)
                break; /* orphan backslash is ignored */
            if (next == '\n' && delim == '\n')
                continue; /* line continuation */
            sb_putc(&line, next);
            sb_putc(&esc, 1);
            continue;
        }
        sb_putc(&line, c);
        sb_putc(&esc, 0);
    }
    char *text = sb_steal(&line);
    char *escaped = sb_steal(&esc);
    size_t text_len = strlen(text);
    int rc = hit_delim ? 0 : 1;
    if (!got_any && !hit_delim)
        rc = 1;
    int nvars = argc - i;
    if (nvars == 0) {
        if (var_set("REPLY", text) < 0) rc = 1;
        free(text);
        free(escaped);
        return rc;
    }
    /* Field splitting on IFS; escaped characters never act
     * as delimiters. IFS whitespace sequences delimit once
     * and are ignored at the ends; each non-whitespace IFS
     * character delimits a field, with adjacent IFS
     * whitespace ignored. The last variable takes the
     * remainder, trimmed of trailing IFS whitespace (and of
     * a trailing delimiter sequence when it is exactly the
     * last field). */
    const char *ifs = var_get("IFS");
    if (!ifs) ifs = " \t\n";
    size_t pos = 0;
    for (int k = 0; k < nvars; k++) {
        const char *name = argv[i + k];
        char *value;
        if (!*ifs) {
            value = k == 0 ? xstrdup(text) : xstrdup("");
            pos = text_len;
        } else if (k == nvars - 1) {
            /* Skip leading IFS whitespace. */
            while (pos < text_len && !escaped[pos] &&
                   strchr(ifs, text[pos]) &&
                   (text[pos] == ' ' || text[pos] == '\t' ||
                    text[pos] == '\n'))
                pos++;
            size_t end = text_len;
            while (end > pos && !escaped[end - 1] &&
                   strchr(ifs, text[end - 1]) &&
                   (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                    text[end - 1] == '\n'))
                end--;
            /* If the remainder is a single field followed by
             * a delimiter sequence, drop the sequence:
             * "C - " with IFS=' -' is just "C", while
             * "C-C -" keeps its trailing '-'. */
            size_t scan = pos;
            int single = 1;
            while (scan < end) {
                if (!escaped[scan] && strchr(ifs, text[scan])) {
                    size_t d = scan;
                    int saw_nonws = 0;
                    while (d < end && !escaped[d] &&
                           strchr(ifs, text[d])) {
                        int ws = text[d] == ' ' ||
                                 text[d] == '\t' ||
                                 text[d] == '\n';
                        if (!ws) {
                            if (saw_nonws) break;
                            saw_nonws = 1;
                        }
                        d++;
                    }
                    if (d < end)
                        single = 0;
                    else
                        end = scan;
                    break;
                }
                scan++;
            }
            (void)single;
            value = xstrndup(text + pos, end - pos);
            pos = text_len;
        } else {
            while (pos < text_len && !escaped[pos] &&
                   strchr(ifs, text[pos]) &&
                   (text[pos] == ' ' || text[pos] == '\t' ||
                    text[pos] == '\n'))
                pos++;
            size_t start = pos;
            while (pos < text_len &&
                   (escaped[pos] || !strchr(ifs, text[pos])))
                pos++;
            value = xstrndup(text + start, pos - start);
            /* Consume one delimiter sequence: IFS whitespace,
             * optionally one non-whitespace delimiter, then
             * IFS whitespace. */
            int saw_nonws = 0;
            while (pos < text_len && !escaped[pos] &&
                   strchr(ifs, text[pos])) {
                int ws = text[pos] == ' ' || text[pos] == '\t' ||
                         text[pos] == '\n';
                if (!ws) {
                    if (saw_nonws) break;
                    saw_nonws = 1;
                }
                pos++;
            }
        }
        if (var_set(name, value) < 0) {
            fprintf(stderr, "crush: read: %s: readonly variable\n",
                    name);
            rc = 1;
        }
        free(value);
    }
    free(text);
    free(escaped);
    return rc;
}

/* test / [ expression ] */
typedef struct {
    char **argv;
    int argc;
    int pos;
    int error;
} TestParser;

static int test_expr(TestParser *t);

static int test_unary(TestParser *t, const char *op,
                      const char *operand) {
    struct stat st;
    switch (op[1]) {
    case 'e':
    case 'a': return stat(operand, &st) == 0;
    case 'f': return stat(operand, &st) == 0 && S_ISREG(st.st_mode);
    case 'd': return stat(operand, &st) == 0 && S_ISDIR(st.st_mode);
    case 'r': return access(operand, R_OK) == 0;
    case 'w': return access(operand, W_OK) == 0;
    case 'x': return access(operand, X_OK) == 0;
    case 's':
        return stat(operand, &st) == 0 && st.st_size > 0;
    case 'L':
    case 'h': return lstat(operand, &st) == 0 && S_ISLNK(st.st_mode);
    case 'p': return stat(operand, &st) == 0 && S_ISFIFO(st.st_mode);
    case 'S': return stat(operand, &st) == 0 && S_ISSOCK(st.st_mode);
    case 'b': return stat(operand, &st) == 0 && S_ISBLK(st.st_mode);
    case 'c': return stat(operand, &st) == 0 && S_ISCHR(st.st_mode);
    case 'g':
        return stat(operand, &st) == 0 && (st.st_mode & S_ISGID);
    case 'u':
        return stat(operand, &st) == 0 && (st.st_mode & S_ISUID);
    case 'k':
        return stat(operand, &st) == 0 && (st.st_mode & S_ISVTX);
    case 'O':
        return stat(operand, &st) == 0 && st.st_uid == geteuid();
    case 'G':
        return stat(operand, &st) == 0 && st.st_gid == getegid();
    case 'N':
        return stat(operand, &st) == 0 &&
               st.st_mtime > st.st_atime;
    case 'z': return operand[0] == '\0';
    case 'n': return operand[0] != '\0';
    case 't': {
        char *end = NULL;
        long fd = strtol(operand, &end, 10);
        if (end == operand || *end) {
            t->error = 1;
            return 0;
        }
        return isatty((int)fd);
    }
    case 'v': return var_is_set(operand);
    case 'o': {
        ShellOption opt;
        if (shell_option_from_name(operand, &opt) < 0)
            return 0;
        return shell_option_get(opt);
    }
    default:
        t->error = 1;
        return 0;
    }
}

static int is_unary_op(const char *s) {
    return s[0] == '-' && s[1] && !s[2] &&
           strchr("efdrwxsLhpSbcgukOGNzn t voa", s[1]) != NULL &&
           s[1] != ' ';
}

static int test_binary(TestParser *t, const char *lhs,
                       const char *op, const char *rhs) {
    if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0)
        return strcmp(lhs, rhs) == 0;
    if (strcmp(op, "!=") == 0) return strcmp(lhs, rhs) != 0;
    if (strcmp(op, "<") == 0) return strcmp(lhs, rhs) < 0;
    if (strcmp(op, ">") == 0) return strcmp(lhs, rhs) > 0;
    if (strcmp(op, "-nt") == 0 || strcmp(op, "-ot") == 0 ||
        strcmp(op, "-ef") == 0) {
        struct stat a, b;
        int ha = stat(lhs, &a) == 0;
        int hb = stat(rhs, &b) == 0;
        if (strcmp(op, "-ef") == 0)
            return ha && hb && a.st_dev == b.st_dev &&
                   a.st_ino == b.st_ino;
        if (strcmp(op, "-nt") == 0) {
            if (!ha) return 0;
            if (!hb) return 1;
            return a.st_mtime > b.st_mtime;
        }
        if (!hb) return 0;
        if (!ha) return 1;
        return a.st_mtime < b.st_mtime;
    }
    static const char *const num_ops[] = {
        "-eq", "-ne", "-lt", "-le", "-gt", "-ge", NULL
    };
    for (int i = 0; num_ops[i]; i++) {
        if (strcmp(op, num_ops[i]) != 0) continue;
        char *end_a = NULL, *end_b = NULL;
        long long a = strtoll(lhs, &end_a, 10);
        long long b = strtoll(rhs, &end_b, 10);
        if (end_a == lhs || *end_a || end_b == rhs || *end_b) {
            fprintf(stderr, "crush: test: integer expression "
                            "expected\n");
            t->error = 1;
            return 0;
        }
        switch (i) {
        case 0: return a == b;
        case 1: return a != b;
        case 2: return a < b;
        case 3: return a <= b;
        case 4: return a > b;
        default: return a >= b;
        }
    }
    t->error = 1;
    return 0;
}

static int is_binary_op(const char *s) {
    static const char *const ops[] = {
        "=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le",
        "-gt", "-ge", "-nt", "-ot", "-ef", NULL
    };
    for (int i = 0; ops[i]; i++)
        if (strcmp(s, ops[i]) == 0) return 1;
    return 0;
}

static int test_primary(TestParser *t) {
    if (t->pos >= t->argc) {
        t->error = 1;
        return 0;
    }
    const char *arg = t->argv[t->pos];
    if (strcmp(arg, "(") == 0) {
        t->pos++;
        int v = test_expr(t);
        if (t->pos < t->argc && strcmp(t->argv[t->pos], ")") == 0)
            t->pos++;
        else
            t->error = 1;
        return v;
    }
    if (strcmp(arg, "!") == 0 && t->pos + 1 < t->argc) {
        t->pos++;
        return !test_primary(t);
    }
    if (is_unary_op(arg) && t->pos + 1 < t->argc &&
        !(t->pos + 2 < t->argc &&
          is_binary_op(t->argv[t->pos + 1]))) {
        /* Unary form, unless this is really `string op string`
         * with a string that looks like a unary operator and
         * the next token is a binary operator -- that case is
         * excluded by the check above on the operator slot. */
        const char *operand = t->argv[t->pos + 1];
        t->pos += 2;
        return test_unary(t, arg, operand);
    }
    t->pos++;
    if (t->pos < t->argc && is_binary_op(t->argv[t->pos]) &&
        t->pos + 1 < t->argc) {
        const char *op = t->argv[t->pos];
        const char *rhs = t->argv[t->pos + 1];
        t->pos += 2;
        return test_binary(t, arg, op, rhs);
    }
    return arg[0] != '\0';
}

static int test_and(TestParser *t) {
    int v = test_primary(t);
    while (t->pos < t->argc &&
           strcmp(t->argv[t->pos], "-a") == 0) {
        t->pos++;
        int rhs = test_primary(t);
        v = v && rhs;
    }
    return v;
}

static int test_expr(TestParser *t) {
    int v = test_and(t);
    while (t->pos < t->argc &&
           strcmp(t->argv[t->pos], "-o") == 0) {
        t->pos++;
        int rhs = test_and(t);
        v = v || rhs;
    }
    return v;
}

/* POSIX argument-count forms, which resolve ambiguities like
 * `test ! = x` (string comparison) that a plain recursive
 * descent would misread. Returns -1 to fall back to the
 * general parser, -2 on error. */
static int test_by_count(char **args, int n) {
    TestParser t = {args, n, 0, 0};
    if (n == 1)
        return args[0][0] != '\0';
    if (n == 2) {
        if (strcmp(args[0], "!") == 0)
            return args[1][0] == '\0';
        if (is_unary_op(args[0])) {
            int v = test_unary(&t, args[0], args[1]);
            return t.error ? -2 : v;
        }
        return -1;
    }
    if (n == 3) {
        if (is_binary_op(args[1])) {
            int v = test_binary(&t, args[0], args[1], args[2]);
            return t.error ? -2 : v;
        }
        if (strcmp(args[0], "!") == 0) {
            int v = test_by_count(args + 1, 2);
            return v < 0 ? v : !v;
        }
        if (strcmp(args[0], "(") == 0 &&
            strcmp(args[2], ")") == 0)
            return args[1][0] != '\0';
        return -1;
    }
    if (n == 4) {
        if (strcmp(args[0], "!") == 0) {
            int v = test_by_count(args + 1, 3);
            return v < 0 ? v : !v;
        }
        if (strcmp(args[0], "(") == 0 &&
            strcmp(args[3], ")") == 0)
            return test_by_count(args + 1, 2);
        return -1;
    }
    return -1;
}

static int bi_test(char **argv, int argc) {
    int is_bracket = strcmp(argv[0], "[") == 0;
    int n = argc - 1;
    char **args = argv + 1;
    if (is_bracket) {
        if (n < 1 || strcmp(args[n - 1], "]") != 0) {
            fprintf(stderr, "crush: [: missing ']'\n");
            return 2;
        }
        n--;
    }
    if (n == 0) return 1;
    int by_count = test_by_count(args, n);
    if (by_count == -2) return 2;
    if (by_count >= 0) return by_count ? 0 : 1;
    TestParser t = {args, n, 0, 0};
    int v = test_expr(&t);
    if (t.error || t.pos != n) {
        if (!t.error)
            fprintf(stderr, "crush: test: syntax error\n");
        return 2;
    }
    return v ? 0 : 1;
}

static int bi_umask(char **argv, int argc) {
    int symbolic = 0;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        if (strcmp(argv[i], "-S") == 0) symbolic = 1;
        else if (strcmp(argv[i], "-p") == 0) { /* accepted */ }
        else if (strcmp(argv[i], "--") == 0) { i++; break; }
        else {
            fprintf(stderr, "crush: umask: %s: invalid option\n",
                    argv[i]);
            return 1;
        }
        i++;
    }
    if (i >= argc) {
        mode_t mask = umask(0);
        umask(mask);
        if (symbolic) {
            const char *who = "ugo";
            for (int k = 0; k < 3; k++) {
                printf("%s%c=", k ? "," : "", who[k]);
                if (!(mask & (0400 >> (k * 3)))) putchar('r');
                if (!(mask & (0200 >> (k * 3)))) putchar('w');
                if (!(mask & (0100 >> (k * 3)))) putchar('x');
            }
            putchar('\n');
        } else {
            printf("%04o\n", (unsigned)mask);
        }
        return 0;
    }
    if (argc - i > 1) {
        fprintf(stderr, "usage: umask [-S] [mode]\n");
        return 1;
    }
    const char *mode = argv[i];
    if (isdigit((unsigned char)mode[0])) {
        char *end = NULL;
        long v = strtol(mode, &end, 8);
        if (*end || v < 0 || v > 0777) {
            fprintf(stderr, "crush: umask: '%s': invalid mode\n",
                    mode);
            return 1;
        }
        umask((mode_t)v);
        return 0;
    }
    /* Symbolic: [ugoa]*[+-=][rwx]* clauses separated by commas.
     * The mask is the complement of the allowed permissions. */
    mode_t current = umask(0);
    umask(current);
    mode_t allowed = 0777 & ~current;
    char *copy = xstrdup(mode);
    int ok = 1;
    for (char *clause = copy; clause && ok;) {
        char *comma = strchr(clause, ',');
        if (comma) *comma = '\0';
        const char *p = clause;
        int who = 0;
        while (*p && strchr("ugoa", *p)) {
            if (*p == 'u') who |= 0700;
            else if (*p == 'g') who |= 0070;
            else if (*p == 'o') who |= 0007;
            else who |= 0777;
            p++;
        }
        if (!who) who = 0777;
        if (*p != '+' && *p != '-' && *p != '=') {
            ok = 0;
            break;
        }
        /* One clause may carry several operations: u=r+w,
         * u+w=r+x, g=u (copy another class's permissions). */
        while (*p == '+' || *p == '-' || *p == '=') {
            char op = *p++;
            int perms = 0;
            if (*p == 'u' || *p == 'g' || *p == 'o') {
                int src = *p == 'u' ? (allowed >> 6) & 7
                          : *p == 'g' ? (allowed >> 3) & 7
                                      : allowed & 7;
                perms = (src << 6) | (src << 3) | src;
                p++;
            } else {
                for (; *p && *p != '+' && *p != '-' && *p != '=';
                     p++) {
                    if (*p == 'r') perms |= 0444;
                    else if (*p == 'w') perms |= 0222;
                    else if (*p == 'x' || *p == 'X') perms |= 0111;
                    else if (*p == 's' || *p == 't') { }
                    else { ok = 0; break; }
                }
                if (!ok) break;
            }
            perms &= who;
            if (op == '+') allowed |= (mode_t)perms;
            else if (op == '-') allowed &= (mode_t)~perms;
            else allowed = (allowed & (mode_t)~who) | (mode_t)perms;
        }
        if (*p != '\0')
            ok = 0;
        clause = comma ? comma + 1 : NULL;
    }
    free(copy);
    if (!ok) {
        fprintf(stderr, "crush: umask: '%s': invalid mode\n", mode);
        return 1;
    }
    umask(0777 & ~allowed);
    return 0;
}


/* ------------------------------------------------------------------ */
/* hash, ulimit, times (POSIX builtins installers rely on:           */
/* `hash -r` after installing into PATH, `ulimit -n` checks)         */
/* ------------------------------------------------------------------ */

typedef struct HashEnt {
    char *name;
    char *path;
    struct HashEnt *next;
} HashEnt;

static HashEnt *g_hash_table = NULL;

static void hash_remember(const char *name, const char *path) {
    for (HashEnt *h = g_hash_table; h; h = h->next) {
        if (strcmp(h->name, name) == 0) {
            free(h->path);
            h->path = xstrdup(path);
            return;
        }
    }
    HashEnt *h = xmalloc(sizeof(HashEnt));
    h->name = xstrdup(name);
    h->path = xstrdup(path);
    h->next = g_hash_table;
    g_hash_table = h;
}

static int hash_forget(const char *name) {
    HashEnt **link = &g_hash_table;
    while (*link) {
        if (strcmp((*link)->name, name) == 0) {
            HashEnt *dead = *link;
            *link = dead->next;
            free(dead->name);
            free(dead->path);
            free(dead);
            return 1;
        }
        link = &(*link)->next;
    }
    return 0;
}

static void hash_clear(void) {
    while (g_hash_table) {
        HashEnt *dead = g_hash_table;
        g_hash_table = dead->next;
        free(dead->name);
        free(dead->path);
        free(dead);
    }
}

/* crush searches PATH on every exec, so the table is a record
 * of what `hash name...` resolved, kept for `hash` listing and
 * `hash -r`/`-d` compatibility; forgetting an entry can never
 * make a command unfindable. */
static int bi_hash(char **argv, int argc) {
    int i = 1;
    if (i < argc && strcmp(argv[i], "-r") == 0) {
        hash_clear();
        i++;
    }
    if (i >= argc) {
        /* List in name order, like dash. */
        int n = 0;
        for (HashEnt *h = g_hash_table; h; h = h->next) n++;
        HashEnt **v = xmalloc(sizeof(HashEnt *) *
                              (size_t)(n ? n : 1));
        int k = 0;
        for (HashEnt *h = g_hash_table; h; h = h->next)
            v[k++] = h;
        for (int a = 0; a < n; a++)
            for (int b = a + 1; b < n; b++)
                if (strcmp(v[a]->name, v[b]->name) > 0) {
                    HashEnt *tmp = v[a];
                    v[a] = v[b];
                    v[b] = tmp;
                }
        for (int a = 0; a < n; a++)
            printf("%s\n", v[a]->path);
        free(v);
        return 0;
    }
    int rc = 0;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            if (!hash_forget(argv[++i])) {
                fprintf(stderr, "crush: hash: %s: not found\n",
                        argv[i]);
                rc = 1;
            }
            continue;
        }
        if (strcmp(argv[i], "-p") == 0 && i + 2 < argc) {
            hash_remember(argv[i + 2], argv[i + 1]);
            i += 2;
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            fprintf(stderr, "crush: hash: %s: invalid option\n",
                    argv[i]);
            return 1;
        }
        char *found = strchr(argv[i], '/')
                          ? (access(argv[i], X_OK) == 0
                                 ? xstrdup(argv[i]) : NULL)
                          : search_path(argv[i], X_OK);
        if (!found) {
            fprintf(stderr, "crush: hash: %s: not found\n",
                    argv[i]);
            rc = 1;
        } else {
            hash_remember(argv[i], found);
            free(found);
        }
    }
    return rc;
}

typedef struct {
    char letter;
    int resource;
    const char *label;
    long long unit; /* bytes/counts per printed unit */
} LimitDef;

static const LimitDef limit_defs[] = {
    {'t', RLIMIT_CPU,      "cpu time (seconds)",            1},
    {'f', RLIMIT_FSIZE,    "file size (blocks)",            512},
    {'d', RLIMIT_DATA,     "data seg size (kbytes)",        1024},
    {'s', RLIMIT_STACK,    "stack size (kbytes)",           1024},
    {'c', RLIMIT_CORE,     "core file size (blocks)",       512},
    {'m', RLIMIT_RSS,      "resident set size (kbytes)",    1024},
    {'l', RLIMIT_MEMLOCK,  "locked memory (kbytes)",        1024},
    {'v', RLIMIT_AS,       "virtual memory (kbytes)",       1024},
    {'n', RLIMIT_NOFILE,   "open files",                    1},
    {'u', RLIMIT_NPROC,    "max user processes",            1},
    {'i', RLIMIT_SIGPENDING, "pending signals",             1},
    {'q', RLIMIT_MSGQUEUE, "POSIX message queues (bytes)",  1},
    {'r', RLIMIT_RTPRIO,   "real-time priority",            1},
    {'e', RLIMIT_NICE,     "scheduling priority",           1},
    {'x', RLIMIT_LOCKS,    "file locks",                    1},
    {0, 0, NULL, 0}
};

static const LimitDef *limit_by_letter(char letter) {
    for (int i = 0; limit_defs[i].letter; i++)
        if (limit_defs[i].letter == letter)
            return &limit_defs[i];
    return NULL;
}

static void print_limit_value(const LimitDef *def, rlim_t value) {
    if (value == RLIM_INFINITY)
        printf("unlimited\n");
    else
        printf("%lld\n",
               (long long)(value / (rlim_t)def->unit));
}

static int bi_ulimit(char **argv, int argc) {
    int hard = 0, soft = 0, all = 0;
    const LimitDef *def = limit_by_letter('f');
    int i = 1;
    for (; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] != '-' || !arg[1])
            break;
        if (strcmp(arg, "--") == 0) {
            i++;
            break;
        }
        for (const char *p = arg + 1; *p; p++) {
            if (*p == 'H') hard = 1;
            else if (*p == 'S') soft = 1;
            else if (*p == 'a') all = 1;
            else {
                const LimitDef *d = limit_by_letter(*p);
                if (!d) {
                    fprintf(stderr,
                            "crush: ulimit: -%c: invalid option\n",
                            *p);
                    return 1;
                }
                def = d;
            }
        }
    }
    if (all) {
        for (int k = 0; limit_defs[k].letter; k++) {
            const LimitDef *d = &limit_defs[k];
            struct rlimit rl;
            if (getrlimit(d->resource, &rl) != 0)
                continue;
            printf("%-38s (-%c) ", d->label, d->letter);
            print_limit_value(d, hard && !soft ? rl.rlim_max
                                               : rl.rlim_cur);
        }
        return 0;
    }
    struct rlimit rl;
    if (getrlimit(def->resource, &rl) != 0) {
        fprintf(stderr, "crush: ulimit: %s\n", strerror(errno));
        return 1;
    }
    if (i >= argc) {
        print_limit_value(def, hard && !soft ? rl.rlim_max
                                             : rl.rlim_cur);
        return 0;
    }
    if (argc - i > 1) {
        fprintf(stderr, "usage: ulimit [-HSa] [-%c] [limit]\n",
                def->letter);
        return 1;
    }
    const char *value = argv[i];
    rlim_t new_value;
    if (strcmp(value, "unlimited") == 0) {
        new_value = RLIM_INFINITY;
    } else if (strcmp(value, "hard") == 0) {
        new_value = rl.rlim_max;
    } else if (strcmp(value, "soft") == 0) {
        new_value = rl.rlim_cur;
    } else {
        char *end = NULL;
        long long parsed = strtoll(value, &end, 10);
        if (end == value || *end != '\0' || parsed < 0) {
            fprintf(stderr,
                    "crush: ulimit: %s: invalid limit\n", value);
            return 1;
        }
        new_value = (rlim_t)(parsed * def->unit);
    }
    /* Neither -H nor -S sets both, as in dash/bash. */
    if (hard || !soft) rl.rlim_max = new_value;
    if (soft || !hard) rl.rlim_cur = new_value;
    if (rl.rlim_cur > rl.rlim_max &&
        rl.rlim_max != RLIM_INFINITY)
        rl.rlim_cur = rl.rlim_max;
    if (setrlimit(def->resource, &rl) != 0) {
        fprintf(stderr, "crush: ulimit: %s: cannot modify "
                        "limit: %s\n",
                def->label, strerror(errno));
        return 1;
    }
    return 0;
}

static void print_cpu_time(struct timeval tv) {
    long long total_ms = (long long)tv.tv_sec * 1000 +
                         tv.tv_usec / 1000;
    printf("%lldm%lld.%03llds", total_ms / 60000,
           (total_ms / 1000) % 60, total_ms % 1000);
}

static int bi_times(char **argv, int argc) {
    (void)argv;
    (void)argc;
    struct rusage self, children;
    memset(&self, 0, sizeof(self));
    memset(&children, 0, sizeof(children));
    getrusage(RUSAGE_SELF, &self);
    getrusage(RUSAGE_CHILDREN, &children);
    print_cpu_time(self.ru_utime);
    putchar(' ');
    print_cpu_time(self.ru_stime);
    putchar('\n');
    print_cpu_time(children.ru_utime);
    putchar(' ');
    print_cpu_time(children.ru_stime);
    putchar('\n');
    return 0;
}

/* env [-i] [-u name] [NAME=value...] [command...] */
static int bi_env(char **argv, int argc) {
    int i = 1;
    int clear = 0;
    StrVec unset_names = {0};
    while (i < argc) {
        if (strcmp(argv[i], "-i") == 0 ||
            strcmp(argv[i], "-") == 0) {
            clear = 1;
            i++;
        } else if (strcmp(argv[i], "-u") == 0 && i + 1 < argc) {
            sv_push_dup(&unset_names, argv[i + 1]);
            i += 2;
        } else if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else break;
    }
    int first_assign = i;
    while (i < argc) {
        char *eq = strchr(argv[i], '=');
        if (!eq || !valid_name(argv[i], (size_t)(eq - argv[i])))
            break;
        i++;
    }
    if (i >= argc) {
        /* Print the environment as modified. */
        if (!clear) {
            for (char **e = environ; *e; e++) {
                int skip = 0;
                for (int k = 0; k < unset_names.len; k++) {
                    size_t n = strlen(unset_names.items[k]);
                    if (strncmp(*e, unset_names.items[k], n) == 0 &&
                        (*e)[n] == '=')
                        skip = 1;
                }
                /* Assignments override same-name entries. */
                for (int k = first_assign; k < i && !skip; k++) {
                    char *eq = strchr(argv[k], '=');
                    size_t n = (size_t)(eq - argv[k]);
                    if (strncmp(*e, argv[k], n) == 0 &&
                        (*e)[n] == '=')
                        skip = 1;
                }
                if (!skip) printf("%s\n", *e);
            }
        }
        for (int k = first_assign; k < i; k++)
            printf("%s\n", argv[k]);
        sv_free(&unset_names);
        return 0;
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        sv_free(&unset_names);
        return 1;
    }
    if (pid == 0) {
        if (clear) {
            static char *empty_env[] = {NULL};
            environ = empty_env;
        }
        for (int k = 0; k < unset_names.len; k++)
            unsetenv(unset_names.items[k]);
        for (int k = first_assign; k < i; k++) {
            char *eq = strchr(argv[k], '=');
            char *name = xstrndup(argv[k], (size_t)(eq - argv[k]));
            setenv(name, eq + 1, 1);
            free(name);
        }
        int status = crush_exec_replace(argv + i, argc - i);
        _exit(status & 0xFF);
    }
    sv_free(&unset_names);
    return crush_wait_pid(pid, NULL);
}


/* ------------------------------------------------------------------ */
/* Dispatch                                                            */
/* ------------------------------------------------------------------ */

int run_builtin(char **argv, int argc) {
    const char *n = argv[0];
    if (strcmp(n, "cd") == 0) return bi_cd(argv, argc);
    if (strcmp(n, "echo") == 0) return bi_echo(argv, argc);
    if (strcmp(n, "pwd") == 0) {
        int physical = 0;
        for (int i = 1; i < argc; i++) {
            const char *a = argv[i];
            if (strcmp(a, "--") == 0) {
                if (i + 1 < argc) {
                    fprintf(stderr, "usage: pwd [-L|-P]\n");
                    return 1;
                }
                break;
            }
            if (a[0] != '-' || a[1] == '\0' ||
                strspn(a + 1, "LP") != strlen(a + 1)) {
                fprintf(stderr, "usage: pwd [-L|-P]\n");
                return 1;
            }
            for (const char *p = a + 1; *p; p++)
                physical = *p == 'P';
        }
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) {
            fprintf(stderr, "crush: pwd: %s\n", strerror(errno));
            return 1;
        }
        if (!physical) {
            /* Logical pwd: $PWD when absolute with no dot or
             * dot-dot components (POSIX; not inode-checked, so
             * cd -L link/../dev reports the logical path). */
            const char *pwd = var_get("PWD");
            if (pwd && *pwd == '/' &&
                !strstr(pwd, "/./") && !strstr(pwd, "/../") &&
                strcmp(pwd + strlen(pwd) - 2, "/.") != 0 &&
                strcmp(pwd + strlen(pwd) - 3, "/..") != 0) {
                printf("%s\n", pwd);
                return 0;
            }
        }
        printf("%s\n", cwd);
        return 0;
    }
    if (strcmp(n, "exit") == 0) {
        int i = 1;
        if (i < argc && strcmp(argv[i], "--") == 0) i++;
        if (argc - i > 1) {
            fprintf(stderr, "crush: exit: too many arguments\n");
            return 1;
        }
        if (i < argc) {
            char *end = NULL;
            long code = strtol(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0') {
                fprintf(stderr,
                        "crush: exit: '%s': numeric argument required\n",
                        argv[i]);
                g_should_exit = 1;
                g_exit_code = 2;
                return 2;
            }
            g_exit_code = (int)(code & 0xFF); /* like a process exit */
        } else {
            int trap_status;
            g_exit_code = trap_default_status(&trap_status)
                              ? trap_status
                              : g_last_status;
        }
        g_should_exit = 1;
        return g_exit_code;
    }
    if (strcmp(n, "export") == 0) return bi_export(argv, argc);
    if (strcmp(n, "unset") == 0) return bi_unset(argv, argc);
    if (strcmp(n, "env") == 0) return bi_env(argv, argc);
    if (strcmp(n, "jobs") == 0 || strcmp(n, "reap") == 0) {
        int long_format = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "-l") == 0)
                long_format = 1;
            else {
                fprintf(stderr, "usage: %s [-l]\n", n);
                return 1;
            }
        }
        if (long_format)
            jobs_print_long(stdout);
        else
            jobs_print(stdout);
        return 0;
    }
    if (strcmp(n, "disown") == 0) {
        if (argc == 1)
            return jobs_disown(-1) == 0 ? 0 : 1;
        int rc = 0;
        for (int i = 1; i < argc; i++) {
            const char *a = argv[i];
            int id = -1;
            if (a[0] == '%') {
                if (a[1] == '\0' || strcmp(a, "%%") == 0 ||
                    strcmp(a, "%+") == 0)
                    id = -1;
                else {
                    char *end = NULL;
                    long v = strtol(a + 1, &end, 10);
                    id = (*end == '\0' && v > 0 && v <= 1000000)
                             ? (int)v : 0;
                }
            } else {
                char *end = NULL;
                long v = strtol(a, &end, 10);
                if (end == a || *end != '\0' || v <= 0 ||
                    v > 1000000) {
                    fprintf(stderr, "crush: disown: %s: no such job\n",
                            a);
                    rc = 1;
                    continue;
                }
                id = (int)v;
            }
            if (jobs_disown(id) != 0) {
                fprintf(stderr, "crush: disown: %s: no such job\n", a);
                rc = 1;
            }
        }
        return rc;
    }
    if (strcmp(n, "fg") == 0) return bi_fg(argv, argc);
    if (strcmp(n, "bg") == 0) return bi_bg(argv, argc);
    if (strcmp(n, "kill") == 0) return bi_kill(argv, argc);
    if (strcmp(n, "wait") == 0) return bi_wait(argv, argc);
    if (strcmp(n, "alias") == 0) return bi_alias(argv, argc);
    if (strcmp(n, "unalias") == 0) return bi_unalias(argv, argc);
    if (strcmp(n, "source") == 0 || strcmp(n, ".") == 0)
        return bi_source(argv, argc);
    if (strcmp(n, "history") == 0) {
        if (argc == 1) {
            history_print();
            return 0;
        }
        if (argc == 2 && strcmp(argv[1], "clear") == 0) {
            history_clear();
            return 0;
        }
        /* history <text>: numbered entries containing the text
         * (case-insensitive), keeping their original numbers. */
        StrBuf needle = {0};
        for (int i = 1; i < argc; i++) {
            if (i > 1) sb_putc(&needle, ' ');
            sb_puts(&needle, argv[i]);
        }
        char *text = sb_steal(&needle);
        for (int i = 0; i < history_count(); i++) {
            const char *entry = history_get(i);
            if (entry && strcasestr(entry, text))
                printf("%5d  %s\n", i + 1, entry);
        }
        free(text);
        return 0;
    }
    if (strcmp(n, "trace") == 0) return bi_trace(argv, argc);
    if (strcmp(n, "set") == 0) return bi_set(argv, argc);
    if (strcmp(n, "crush") == 0) return bi_crush(argv, argc);
    if (strcmp(n, "ls") == 0) return listing_run(argv, argc);
    if (strcmp(n, "z") == 0) return bi_z(argv, argc);
    if (strcmp(n, "prevd") == 0) return bi_prevd_nextd(-1);
    if (strcmp(n, "nextd") == 0) return bi_prevd_nextd(1);
    if (strcmp(n, "dirh") == 0) return bi_dirh();
    if (strcmp(n, "abbr") == 0) return bi_abbr(argv, argc);
    if (strcmp(n, "type") == 0) return bi_type(argv, argc);
    if (strcmp(n, "help") == 0) {
        printf("crush %s — %s\nbuiltins:", CRUSH_VERSION, CRUSH_TAGLINE);
        for (int i = 0; builtin_names[i]; i++) printf(" %s", builtin_names[i]);
        printf("\n");
        printf("prefix: timeout N cmd...   "
               "jobs: cmd &  fg  bg  kill %%n  wait [%%n|pid]\n");
        printf("crush config|reload|doctor   ls (pretty builtin)   "
               "z/prevd/nextd/dirh   abbr   set pipefail on|off\n");
        printf("language: if/for/while/case  name() { ...; }  "
               "$(...)  $((...))  <<EOF\n");
        printf("set -e/-u/-x/-o pipefail   trap 'cmd' EXIT   "
               "local/return/break/continue\n");
        return 0;
    }
    if (strcmp(n, "true") == 0 || strcmp(n, ":") == 0) return 0;
    if (strcmp(n, "false") == 0) return 1;
    if (strcmp(n, "break") == 0)
        return bi_break_continue(argv, argc, 1);
    if (strcmp(n, "continue") == 0)
        return bi_break_continue(argv, argc, 0);
    if (strcmp(n, "return") == 0) return bi_return(argv, argc);
    if (strcmp(n, "shift") == 0) return bi_shift(argv, argc);
    if (strcmp(n, "trap") == 0) return bi_trap(argv, argc);
    if (strcmp(n, "eval") == 0) return bi_eval(argv, argc);
    if (strcmp(n, "exec") == 0) return bi_exec(argv, argc);
    if (strcmp(n, "getopts") == 0) return bi_getopts(argv, argc);
    if (strcmp(n, "local") == 0) return bi_local(argv, argc);
    if (strcmp(n, "readonly") == 0) return bi_readonly(argv, argc);
    if (strcmp(n, "command") == 0) return bi_command(argv, argc);
    if (strcmp(n, "read") == 0) return bi_read(argv, argc);
    if (strcmp(n, "test") == 0 || strcmp(n, "[") == 0)
        return bi_test(argv, argc);
    if (strcmp(n, "umask") == 0) return bi_umask(argv, argc);
    if (strcmp(n, "hash") == 0) return bi_hash(argv, argc);
    if (strcmp(n, "ulimit") == 0) return bi_ulimit(argv, argc);
    if (strcmp(n, "times") == 0) return bi_times(argv, argc);
    return 1;
}
