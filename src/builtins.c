#include "crush.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>

extern char **environ;

/* Defined in exec.c / jobs.c / config.c; declared here because the
 * headers are the frozen contract and these are core-internal. */
extern int g_pipefail;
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
    "disown", "abbr", NULL
};

int is_builtin(const char *name) {
    for (int i = 0; builtin_names[i]; i++)
        if (strcmp(name, builtin_names[i]) == 0) return 1;
    return 0;
}

static int valid_name(const char *s, size_t len) {
    if (len == 0) return 0;
    if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
    for (size_t i = 1; i < len; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '_')) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Navigation / environment / output                                   */
/* ------------------------------------------------------------------ */

/* Navigation helpers, defined in the navigation section below. */
int crush_change_dir(const char *verb, const char *dir, int print_dir);
static int bi_z(char **argv, int argc);
static int bi_prevd_nextd(int delta);
static int bi_dirh(void);

static int bi_cd(char **argv, int argc) {
    if (argc > 2) {
        fprintf(stderr, "crush: cd: too many arguments\n");
        return 1;
    }
    const char *dir = argc > 1 ? argv[1] : getenv("HOME");
    if (!dir || !*dir) {
        fprintf(stderr, "crush: cd: HOME not set\n");
        return 1;
    }
    int print_dir = 0;
    if (strcmp(dir, "-") == 0) {
        dir = getenv("OLDPWD");
        if (!dir) {
            fprintf(stderr, "crush: cd: OLDPWD not set\n");
            return 1;
        }
        print_dir = 1;
    }
    return crush_change_dir("cd", dir, print_dir);
}

static int bi_echo(char **argv, int argc) {
    int newline = 1, start = 1;
    while (start < argc && strcmp(argv[start], "-n") == 0) {
        newline = 0;
        start++;
    }
    for (int i = start; i < argc; i++) {
        if (i > start) putchar(' ');
        fputs(argv[i], stdout);
    }
    if (newline) putchar('\n');
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "crush: echo: %s\n", strerror(errno));
        clearerr(stdout);
        return 1;
    }
    return 0;
}

static int bi_export(char **argv, int argc) {
    if (argc == 1) {
        for (char **e = environ; *e; e++) printf("export %s\n", *e);
        return 0;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        size_t nlen = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        if (!valid_name(argv[i], nlen)) {
            fprintf(stderr, "crush: export: '%s': not a valid name\n",
                    argv[i]);
            rc = 1;
            continue;
        }
        if (eq) {
            char *name = xstrndup(argv[i], nlen);
            setenv(name, eq + 1, 1);
            free(name);
        } else if (!getenv(argv[i])) {
            setenv(argv[i], "", 1);
        }
    }
    return rc;
}

static int bi_unset(char **argv, int argc) {
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (!valid_name(argv[i], strlen(argv[i]))) {
            fprintf(stderr, "crush: unset: '%s': not a valid name\n",
                    argv[i]);
            rc = 1;
            continue;
        }
        unsetenv(argv[i]);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Jobs: jobs / reap / fg / bg / kill / wait                           */
/* ------------------------------------------------------------------ */

/* Resolve fg/bg's optional job argument: %n, %%, %+, bare n, or
 * the current job. Caller must have reaped. */
static Job *default_job(void) {
    Job *cur = jobs_current();
    /* fg with only a finished job left returns its status. */
    if (!cur && g_njobs > 0) cur = &g_jobs[g_njobs - 1];
    return cur;
}

static Job *resolve_job(char **argv, int argc) {
    if (argc <= 1) return default_job();
    const char *a = argv[1];
    if (a[0] == '%') {
        if (a[1] == '\0' || strcmp(a, "%%") == 0 || strcmp(a, "%+") == 0)
            return default_job();
        a++;
    }
    char *end = NULL;
    long id = strtol(a, &end, 10);
    if (end == a || *end != '\0' || id <= 0 || id > 1000000)
        return NULL;
    return jobs_find((int)id);
}

static int bi_fg(char **argv, int argc) {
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
    int rc = jobs_wait(j);      /* SIGCONT + terminal + WUNTRACED wait */
    jobs_remove_done();
    return rc;
}

static int bi_bg(char **argv, int argc) {
    jobs_reap(0);
    Job *j = resolve_job(argv, argc);
    if (!j || j->done) {
        fprintf(stderr, "crush: bg: no such job\n");
        return 1;
    }
    if (!jobs_is_stopped(j)) {
        fprintf(stderr, "crush: bg: job %d already in background\n",
                j->id);
        return 1;
    }
    jobs_bg(j);
    printf("[%d] %d %s &\n", j->id, (int)j->pid, j->cmdline);
    fflush(stdout);
    return 0;
}

static int bi_kill(char **argv, int argc) {
    int sig = SIGTERM, start = 1;
    if (argc > 1 && argv[1][0] == '-' && argv[1][1]) {
        if (strcmp(argv[1], "-l") == 0) {
            for (int s = 1; s < 32; s++)
                printf("%d %s\n", s, crush_signal_name(s));
            return 0;
        }
        sig = crush_signal_number(argv[1] + 1);
        if (sig < 0) {
            fprintf(stderr, "crush: kill: unknown signal '%s'\n",
                    argv[1] + 1);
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
            Job *j = NULL;
            if (argv[i][1] == '\0' || strcmp(argv[i], "%%") == 0 ||
                strcmp(argv[i], "%+") == 0)
                j = jobs_current();
            else {
                char *end = NULL;
                long id = strtol(argv[i] + 1, &end, 10);
                if (end != argv[i] + 1 && *end == '\0' && id > 0 &&
                    id <= 1000000)
                    j = jobs_find((int)id);
            }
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
            if (end == argv[i] || *end != '\0' || pid <= 0 ||
                pid > 4194304 ||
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
    if (argc == 1) return jobs_wait_all();
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        int st = jobs_wait_spec(argv[i]);
        if (st < 0) {
            fprintf(stderr, "crush: wait: %s: no such job\n", argv[i]);
            rc = 127;
        } else {
            rc = st;
        }
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Scripts, aliases, history, trace, misc                              */
/* ------------------------------------------------------------------ */

/* Find `name` on $PATH; mode is X_OK (type) or R_OK (source).
 * Returns a malloc'd path or NULL. Names with '/' are not searched. */
static char *search_path(const char *name, int mode) {
    if (strchr(name, '/')) return NULL;
    const char *path = getenv("PATH");
    if (!path) return NULL;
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

static int bi_source(char **argv, int argc) {
    if (argc < 2) {
        fprintf(stderr, "usage: source file [args...]\n");
        return 1;
    }
    const char *path = argv[1];
    char *found = NULL;
    if (access(path, R_OK) != 0) {
        found = search_path(path, R_OK);
        if (found) path = found;
    }
    /* Positional parameters for the sourced file, restored after. */
    char **saved_argv = g_script_argv;
    int saved_argc = g_script_argc;
    char *saved_name = g_script_name;
    g_script_name = argv[1];
    g_script_argv = argc > 2 ? argv + 2 : NULL;
    g_script_argc = argc > 2 ? argc - 2 : 0;
    int rc = run_script_file(path);
    g_script_argv = saved_argv;
    g_script_argc = saved_argc;
    g_script_name = saved_name;
    free(found);
    return rc;
}

static int bi_alias(char **argv, int argc) {
    if (argc == 1) {
        for (Alias *a = g_aliases; a; a = a->next)
            printf("alias %s='%s'\n", a->name, a->value);
        return 0;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq && eq != argv[i]) {
            char *name = xstrndup(argv[i], (size_t)(eq - argv[i]));
            alias_set(name, eq + 1);
            free(name);
        } else {
            const char *v = alias_get(argv[i]);
            if (v) printf("alias %s='%s'\n", argv[i], v);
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
    int rc = 0;
    for (int i = 1; i < argc; i++) {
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

static int bi_type(char **argv, int argc) {
    if (argc < 2) {
        fprintf(stderr, "usage: type name...\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        const char *name = argv[i];
        const char *alias = alias_get(name);
        const char *abbr = crush_abbr_get(name);
        if (alias) {
            printf("%s is aliased to '%s'\n", name, alias);
        } else if (abbr) {
            printf("%s is an abbreviation for '%s'\n", name, abbr);
        } else if (strcmp(name, "ls") == 0 &&
                   !g_cfg.builtin_ls) {
            char *found = search_path(name, X_OK);
            if (found) {
                printf("%s is %s\n", name, found);
                free(found);
            } else {
                fprintf(stderr, "crush: type: %s: not found\n", name);
                rc = 1;
            }
        } else if (is_builtin(name)) {
            printf("%s is a shell builtin\n", name);
        } else if (strchr(name, '/')) {
            if (access(name, X_OK) == 0) printf("%s is %s\n", name, name);
            else {
                fprintf(stderr, "crush: type: %s: not found\n", name);
                rc = 1;
            }
        } else {
            char *found = search_path(name, X_OK);
            if (found) {
                printf("%s is %s\n", name, found);
                free(found);
            } else {
                fprintf(stderr, "crush: type: %s: not found\n", name);
                rc = 1;
            }
        }
    }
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
int crush_change_dir(const char *verb, const char *dir, int print_dir) {
    char before[PATH_MAX];
    int have_before = getcwd(before, sizeof(before)) != NULL;
    if (chdir(dir) != 0) {
        fprintf(stderr, "crush: %s: %s: %s\n", verb, dir,
                strerror(errno));
        return 1;
    }
    if (have_before) setenv("OLDPWD", before, 1);
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        setenv("PWD", cwd, 1);
        if (print_dir) printf("%s\n", cwd);
        dirs_record(cwd);
        dir_history_push(cwd);
    } else if (print_dir) {
        printf("%s\n", dir);
    }
    return 0;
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
        const char *home = getenv("HOME");
        if (!home) {
            fprintf(stderr, "crush: z: HOME not set\n");
            return 1;
        }
        return crush_change_dir("z", home, 0);
    }
    if (argc == 2 && strcmp(argv[1], "-") == 0) {
        const char *old = getenv("OLDPWD");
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
    if (have_before) setenv("OLDPWD", before, 1);
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        setenv("PWD", cwd, 1);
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
    "completion", "enabled", "editor", "autosuggestions",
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
    "enabled", "autosuggestions", "syntax_highlighting",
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
           "completion %s\n",
           g_cfg.autosuggestions ? "on" : "off",
           g_cfg.syntax_highlighting ? "on" : "off",
           g_cfg.completion ? "on" : "off");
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
/* Dispatch                                                            */
/* ------------------------------------------------------------------ */

int run_builtin(char **argv, int argc) {
    const char *n = argv[0];
    if (strcmp(n, "cd") == 0) return bi_cd(argv, argc);
    if (strcmp(n, "echo") == 0) return bi_echo(argv, argc);
    if (strcmp(n, "pwd") == 0) {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) {
            fprintf(stderr, "crush: pwd: %s\n", strerror(errno));
            return 1;
        }
        printf("%s\n", cwd);
        return 0;
    }
    if (strcmp(n, "exit") == 0) {
        if (argc > 2) {
            fprintf(stderr, "crush: exit: too many arguments\n");
            return 1;
        }
        if (argc == 2) {
            char *end = NULL;
            long code = strtol(argv[1], &end, 10);
            if (end == argv[1] || *end != '\0') {
                fprintf(stderr,
                        "crush: exit: '%s': numeric argument required\n",
                        argv[1]);
                g_should_exit = 1;
                g_exit_code = 2;
                return 2;
            }
            g_exit_code = (int)(code & 0xFF); /* like a process exit */
        } else {
            g_exit_code = g_last_status;
        }
        g_should_exit = 1;
        return g_exit_code;
    }
    if (strcmp(n, "export") == 0) return bi_export(argv, argc);
    if (strcmp(n, "unset") == 0) return bi_unset(argv, argc);
    if (strcmp(n, "env") == 0) {
        for (char **e = environ; *e; e++) printf("%s\n", *e);
        return 0;
    }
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
    if (strcmp(n, "set") == 0) {
        if (argc == 1) {
            printf("trace %s\n", g_trace ? "on" : "off");
            printf("pipefail %s\n", g_pipefail ? "on" : "off");
            return 0;
        }
        if (argc == 2 && strcmp(argv[1], "trace") == 0) {
            printf("trace %s\n", g_trace ? "on" : "off");
            return 0;
        }
        if (argc == 2 && strcmp(argv[1], "pipefail") == 0) {
            printf("pipefail %s\n", g_pipefail ? "on" : "off");
            return 0;
        }
        if (argc == 3 && strcmp(argv[1], "trace") == 0 &&
            (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
            g_trace = strcmp(argv[2], "on") == 0;
            return 0;
        }
        if (argc == 3 && strcmp(argv[1], "pipefail") == 0 &&
            (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
            g_pipefail = strcmp(argv[2], "on") == 0;
            return 0;
        }
        if (argc == 3 && strcmp(argv[2], "pipefail") == 0 &&
            (strcmp(argv[1], "-o") == 0 || strcmp(argv[1], "+o") == 0)) {
            g_pipefail = argv[1][0] == '-';
            return 0;
        }
        fprintf(stderr, "usage: set [trace|pipefail] [on|off]\n");
        return 1;
    }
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
        return 0;
    }
    if (strcmp(n, "true") == 0 || strcmp(n, ":") == 0) return 0;
    if (strcmp(n, "false") == 0) return 1;
    return 1;
}
