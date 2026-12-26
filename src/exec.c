#include "crush.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <dirent.h>
#include <sys/stat.h>

extern char **environ;

/* >0 while a script file (or stdin script) is executing, so the
 * ls builtin can delegate to the system ls in scripts even when
 * stdout is a terminal: scripts see plain, stable output. Also
 * the source-nesting depth guard. */
int crush_in_script = 0;

/* >0 inside a sourced file, where `return` is meaningful. */
int crush_source_depth = 0;

/* Errexit exemption of the command currently running a builtin,
 * so eval/source/trap actions inherit the context they were
 * invoked from (run_line has no ExecCtx parameter). */
int crush_errexit_exempt = 0;

/* >0 while running a special builtin via `command`, which
 * strips its fatality (POSIX). */
int crush_no_special_fatal = 0;

/* Defined in builtins.c: the shared directory-change path. */
int crush_change_dir(const char *verb, const char *dir, int print_dir);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void errexit_check(int status, ExecCtx ctx) {
    if (status != 0 && !ctx.errexit_exempt && !g_should_exit &&
        shell_option_get(OPT_ERREXIT)) {
        g_should_exit = 1;
        g_exit_code = status;
    }
}

/* Expansion/redirection error on a special builtin (or a
 * readonly assignment) exits a non-interactive shell. */
static void fatal_special_error(int status) {
    if (crush_no_special_fatal > 0)
        return;
    if ((!g_interactive || g_subshell_depth > 0) && !g_should_exit) {
        g_should_exit = 1;
        g_exit_code = status;
    }
}

/* Leave a forked subshell child: an EXIT trap set inside the
 * subshell runs now (the inherited one was reset on entry, so
 * it does not), and an `exit n` in that trap replaces the
 * status, exactly as at shell exit. Never returns. */
static _Noreturn void subshell_exit(int status) {
    status = trap_run_exit(status);
    fflush(NULL);
    _exit(status & 0xFF);
}

/* Job-table label for a node: its source text, newlines folded. */
static char *node_label(const Node *node) {
    if (!node->text || !*node->text)
        return xstrdup(CRUSH_NAME);
    char *label = xstrdup(node->text);
    for (char *p = label; *p; p++)
        if (*p == '\n' || *p == '\t') *p = ' ';
    return label;
}

/* Reset signal dispositions in a forked child. Signals the
 * user trapped to ignore stay ignored, per POSIX; everything
 * the shell ignores or handles for itself goes back to the
 * default so children die on Ctrl-C like normal programs. */
static void child_reset_signals(void) {
    static const int sigs[] = {
        SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGCHLD,
        SIGPIPE, SIGALRM, SIGWINCH, SIGTERM, SIGHUP
    };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        const Trap *t = trap_get(sigs[i]);
        if (t && t->state == TRAP_IGNORE)
            signal(sigs[i], SIG_IGN);
        else
            signal(sigs[i], SIG_DFL);
    }
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
}

/* Without job control, an asynchronous list ignores SIGINT
 * and SIGQUIT (POSIX), in the subshell and execed children. */
static void async_ignore_int_quit(void) {
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    if (g_traps[SIGINT].state != TRAP_ACTION)
        g_traps[SIGINT].state = TRAP_IGNORE;
    if (g_traps[SIGQUIT].state != TRAP_ACTION)
        g_traps[SIGQUIT].state = TRAP_IGNORE;
}

/* ------------------------------------------------------------------ */
/* Did-you-mean for command-not-found                                  */
/* ------------------------------------------------------------------ */

static int edit_distance(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > 64 || lb > 64) return 99;
    static int d[65][65];
    for (size_t i = 0; i <= la; i++) d[i][0] = (int)i;
    for (size_t j = 0; j <= lb; j++) d[0][j] = (int)j;
    for (size_t i = 1; i <= la; i++) {
        for (size_t j = 1; j <= lb; j++) {
            int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            int best = d[i - 1][j] + 1;
            if (d[i][j - 1] + 1 < best) best = d[i][j - 1] + 1;
            if (d[i - 1][j - 1] + cost < best)
                best = d[i - 1][j - 1] + cost;
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] &&
                a[i - 2] == b[j - 1] && d[i - 2][j - 2] + 1 < best)
                best = d[i - 2][j - 2] + 1;
            d[i][j] = best;
        }
    }
    return d[la][lb];
}

static void consider_candidate(const char *name, const char *candidate,
                               char **best, int *best_dist) {
    if (!candidate || !*candidate || strcmp(name, candidate) == 0)
        return;
    int d = edit_distance(name, candidate);
    if (d > 2) return;
    if (!*best || d < *best_dist ||
        (d == *best_dist && strcmp(candidate, *best) < 0)) {
        free(*best);
        *best = xstrdup(candidate);
        *best_dist = d;
    }
}

static char *did_you_mean(const char *name) {
    char *best = NULL;
    int best_dist = 99;
    for (int i = 0; builtin_names[i]; i++)
        consider_candidate(name, builtin_names[i], &best, &best_dist);
    for (Alias *a = g_aliases; a; a = a->next)
        consider_candidate(name, a->name, &best, &best_dist);
    for (ShellFunction *f = g_functions; f; f = f->next)
        consider_candidate(name, f->name, &best, &best_dist);
    const char *path = var_get("PATH");
    if (!path) path = getenv("PATH");
    if (path) {
        char *copy = xstrdup(path);
        for (char *dir = copy; dir;) {
            char *colon = strchr(dir, ':');
            if (colon) *colon = '\0';
            const char *d = *dir ? dir : ".";
            DIR *dp = opendir(d);
            if (dp) {
                struct dirent *de;
                while ((de = readdir(dp)) != NULL) {
                    if (de->d_name[0] == '.') continue;
                    long diff = (long)strlen(de->d_name) -
                                (long)strlen(name);
                    if (diff < -2 || diff > 2) continue;
                    char *full = path_join(d, de->d_name);
                    struct stat st;
                    if (stat(full, &st) == 0 && S_ISREG(st.st_mode) &&
                        access(full, X_OK) == 0)
                        consider_candidate(name, de->d_name, &best,
                                           &best_dist);
                    free(full);
                }
                closedir(dp);
            }
            dir = colon ? colon + 1 : NULL;
        }
        free(copy);
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* xtrace                                                              */
/* ------------------------------------------------------------------ */

static int needs_quoting(const char *s) {
    if (!*s) return 1;
    for (; *s; s++)
        if (strchr(" \t\n'\"\\$`!#&|;<>(){}[]*?~", *s))
            return 1;
    return 0;
}

void xtrace_simple(char **argv, int argc,
                   const Redir *redirs, int nredirs) {
    char *ps4 = NULL;
    const char *raw_ps4 = var_get("PS4");
    if (!raw_ps4 || expand_dquoted(raw_ps4, &ps4) < 0) {
        free(ps4);
        ps4 = xstrdup("+ ");
    }
    fputs(ps4, stderr);
    free(ps4);
    for (int i = 0; i < argc; i++) {
        if (i) fputc(' ', stderr);
        if (needs_quoting(argv[i])) {
            fputc('\'', stderr);
            for (const char *p = argv[i]; *p; p++) {
                if (*p == '\'') fputs("'\\''", stderr);
                else fputc(*p, stderr);
            }
            fputc('\'', stderr);
        } else {
            fputs(argv[i], stderr);
        }
    }
    for (int i = 0; i < nredirs; i++) {
        const Redir *r = &redirs[i];
        switch (r->kind) {
        case REDIR_FILE:
            fprintf(stderr, " %d%s%s", r->fd,
                    r->dup_word ? (r->input ? "<&" : ">&") :
                    r->read_write ? "<>" :
                    r->input ? "<" : r->append ? ">>" :
                    r->clobber ? ">|" : ">",
                    r->file ? r->file : "");
            break;
        case REDIR_DUP:
            fprintf(stderr, " %d>&%d", r->fd, r->from_fd);
            break;
        case REDIR_CLOSE:
            fprintf(stderr, " %d>&-", r->fd);
            break;
        case REDIR_HEREDOC:
            if (r->herestring)
                fprintf(stderr, " %d<<<%s", r->fd,
                        r->file ? r->file : "");
            else
                fprintf(stderr, " %d<<EOF", r->fd);
            break;
        }
    }
    fputc('\n', stderr);
    fflush(stderr);
}

/* ------------------------------------------------------------------ */
/* Redirections                                                        */
/*                                                                     */
/* Applied strictly in source order, so `cmd >f 2>&1` merges         */
/* stderr into f while `cmd 2>&1 >f` keeps stderr on the original    */
/* stdout, and an overridden target (`>a >b`) still creates a.       */
/* Here-doc bodies expand at apply time and are fed through an       */
/* unlinked temporary file, so a body larger than a pipe buffer      */
/* cannot deadlock and the reader can seek.                          */
/* ------------------------------------------------------------------ */

struct SavedFds {
    struct { int fd; int saved; } *list;
    int n;
};

SavedFds *save_redir_fds(const Redir *redirs, int n) {
    SavedFds *s = xmalloc(sizeof(SavedFds));
    s->list = NULL;
    s->n = 0;
    int cap = 0;
    /* Saved copies must not land on a descriptor that is itself
     * a redirection target yet to be saved. */
    int min_saved = 10;
    for (int i = 0; i < n; i++)
        if (redirs[i].fd >= min_saved)
            min_saved = redirs[i].fd + 1;
    for (int i = 0; i < n; i++) {
        /* `>&$x` may turn out to wire stderr too (both streams
         * to a file), so save fd 2 alongside fd 1 for it. */
        int fds[2] = { redirs[i].fd, -1 };
        if (redirs[i].dup_word && redirs[i].both)
            fds[1] = STDERR_FILENO;
        for (int j = 0; j < 2 && fds[j] >= 0; j++) {
            int fd = fds[j];
            int seen = 0;
            for (int k = 0; k < s->n; k++)
                if (s->list[k].fd == fd) seen = 1;
            if (seen) continue;
            if (s->n + 1 > cap) {
                cap = cap ? cap * 2 : 4;
                s->list = xrealloc(s->list,
                                   sizeof(*s->list) * (size_t)cap);
            }
            s->list[s->n].fd = fd;
            s->list[s->n].saved =
                fcntl(fd, F_DUPFD_CLOEXEC, min_saved);
            s->n++;
        }
    }
    return s;
}

void restore_redir_fds(SavedFds *s) {
    if (!s) return;
    for (int i = 0; i < s->n; i++) {
        if (s->list[i].saved >= 0) {
            dup2(s->list[i].saved, s->list[i].fd);
            close(s->list[i].saved);
        } else {
            close(s->list[i].fd); /* was closed before */
        }
    }
    free(s->list);
    free(s);
}

/* Check a dup source is open in the right direction:
 * `>&3` needs fd 3 writable, `<&3` readable. */
static int redir_dup_mode_ok(int from, int input, const char *what) {
    int flags = fcntl(from, F_GETFL);
    if (flags < 0) {
        fprintf(stderr, "crush: %s: %s\n", what, strerror(errno));
        return 0;
    }
    int acc = flags & O_ACCMODE;
    if (input ? (acc == O_WRONLY) : (acc == O_RDONLY)) {
        fprintf(stderr, "crush: %s: %s\n", what,
                strerror(EBADF));
        return 0;
    }
    return 1;
}

static int redir_dup_to(int from, int to, const char *what) {
    if (from == to) {
        fcntl(from, F_SETFD, 0); /* drop CLOEXEC */
        return 0;
    }
    if (dup2(from, to) < 0) {
        fprintf(stderr, "crush: %s: %s\n", what, strerror(errno));
        return -1;
    }
    return 0;
}

static int apply_redir_file(const Redir *r, int *subst_status,
                            int *had_subst) {
    char *f = NULL;
    int ss = -1;
    if (expand_one_ex(r->file, &f, &ss) < 0)
        return -1;
    if (ss >= 0) {
        *had_subst = 1;
        *subst_status = ss;
    }
    if (!*f) {
        fprintf(stderr, "crush: %s: ambiguous redirect\n", r->file);
        free(f);
        return -1;
    }
    if (r->dup_word) {
        /* `[n]>&$x`: the expanded word decides — digits dup,
         * `-` closes, anything else is a file for `>&word`
         * (both streams) and ambiguous for other fds. */
        if (strcmp(f, "-") == 0) {
            if (shell_option_get(OPT_TRACE))
                fprintf(stderr, "[trace] close(%d) %d>&-\n",
                        r->fd, r->fd);
            close(r->fd);
            free(f);
            return 0;
        }
        long target = 0;
        int digits = 1;
        for (const char *p = f; *p; p++) {
            if (*p < '0' || *p > '9') {
                digits = 0;
                break;
            }
            target = target * 10 + (*p - '0');
            if (target > 1024) {
                digits = 0;
                break;
            }
        }
        if (digits) {
            if (shell_option_get(OPT_TRACE))
                fprintf(stderr, "[trace] dup2(%ld, %d) %d>&%ld\n",
                        target, r->fd, r->fd, target);
            if (!redir_dup_mode_ok((int)target, r->input, f)) {
                free(f);
                return -1;
            }
            int rc = redir_dup_to((int)target, r->fd, f);
            free(f);
            return rc;
        }
        if (!r->both) {
            fprintf(stderr, "crush: %s: ambiguous redirect\n", f);
            free(f);
            return -1;
        }
        /* Both streams to the file named below. */
    }
    int writing = !r->input && !r->read_write;
    if (writing && !r->append && !r->clobber &&
        shell_option_get(OPT_NOCLOBBER)) {
        struct stat st;
        if (stat(f, &st) == 0 && S_ISREG(st.st_mode)) {
            fprintf(stderr,
                    "crush: %s: cannot overwrite existing file\n", f);
            free(f);
            return -1;
        }
    }
    int flags;
    if (r->read_write)
        flags = O_RDWR | O_CREAT;
    else if (r->input)
        flags = O_RDONLY;
    else
        flags = O_WRONLY | O_CREAT | (r->append ? O_APPEND : O_TRUNC);
    int fd = open(f, flags, 0666);
    if (fd < 0) {
        fprintf(stderr, "crush: %s: %s\n", f, strerror(errno));
        free(f);
        return -1;
    }
    if (shell_option_get(OPT_TRACE))
        fprintf(stderr, "[trace] dup2(%d, %d) %d%s %s\n", fd, r->fd,
                r->fd, r->input ? "<" : r->append ? ">>" : ">", f);
    free(f);
    int rc = redir_dup_to(fd, r->fd, "dup2");
    if (rc == 0 && r->dup_word && r->both)
        rc = redir_dup_to(r->fd, STDERR_FILENO, "dup2");
    if (fd != r->fd) close(fd);
    return rc;
}

static int apply_redir_heredoc(const Redir *r) {
    char *text = NULL;
    if (r->herestring) {
        char *word = NULL;
        if (expand_one_ex(r->file, &word, NULL) < 0)
            return -1;
        StrBuf b = {0};
        sb_puts(&b, word);
        sb_putc(&b, '\n');
        free(word);
        text = sb_steal(&b);
    } else {
        if (expand_heredoc(r->body ? r->body : "", r->expand_body,
                           &text) < 0)
            return -1;
    }
    /* Unlinked temporary file: no pipe-buffer deadlock, and
     * the command can seek or re-read its stdin. */
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    char *tmpl = path_join(tmpdir, "crush-heredoc-XXXXXX");
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        fprintf(stderr, "crush: here-doc: %s\n", strerror(errno));
        free(tmpl);
        free(text);
        return -1;
    }
    unlink(tmpl);
    free(tmpl);
    size_t len = strlen(text);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "crush: here-doc: %s\n",
                    strerror(errno));
            close(fd);
            free(text);
            return -1;
        }
        off += (size_t)w;
    }
    free(text);
    if (lseek(fd, 0, SEEK_SET) < 0) {
        fprintf(stderr, "crush: here-doc: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    if (shell_option_get(OPT_TRACE))
        fprintf(stderr, "[trace] dup2(%d, %d) %d<<EOF\n", fd, r->fd,
                r->fd);
    int rc = redir_dup_to(fd, r->fd, "dup2");
    if (fd != r->fd) close(fd);
    return rc;
}

static int apply_redirs_ex(const Redir *redirs, int n,
                           int *subst_status, int *had_subst) {
    int dummy_ss = 0, dummy_hs = 0;
    if (!subst_status) subst_status = &dummy_ss;
    if (!had_subst) had_subst = &dummy_hs;
    for (int i = 0; i < n; i++) {
        const Redir *r = &redirs[i];
        int rc = 0;
        switch (r->kind) {
        case REDIR_FILE:
            rc = apply_redir_file(r, subst_status, had_subst);
            break;
        case REDIR_DUP:
            if (shell_option_get(OPT_TRACE))
                fprintf(stderr, "[trace] dup2(%d, %d) %d>&%d\n",
                        r->from_fd, r->fd, r->fd, r->from_fd);
            if (!redir_dup_mode_ok(r->from_fd, r->input, "dup")) {
                rc = -1;
            } else if (r->from_fd != r->fd &&
                dup2(r->from_fd, r->fd) < 0) {
                fprintf(stderr, "crush: %d>&%d: %s\n", r->fd,
                        r->from_fd, strerror(errno));
                rc = -1;
            }
            break;
        case REDIR_CLOSE:
            if (shell_option_get(OPT_TRACE))
                fprintf(stderr, "[trace] close(%d) %d>&-\n",
                        r->fd, r->fd);
            close(r->fd);
            break;
        case REDIR_HEREDOC:
            rc = apply_redir_heredoc(r);
            break;
        }
        if (rc < 0) return -1;
    }
    return 0;
}

int apply_redirs(const Redir *redirs, int n) {
    return apply_redirs_ex(redirs, n, NULL, NULL);
}

/* Apply redirections under save/restore around a body of work
 * is open-coded at each call site (the work differs); these
 * two helpers cover the common bracket. */
static SavedFds *redir_begin(const Node *node, int *ok) {
    fflush(NULL);
    SavedFds *saved = save_redir_fds(node->redirs, node->nredirs);
    *ok = apply_redirs(node->redirs, node->nredirs) == 0;
    return saved;
}

static int redir_end(SavedFds *saved, int status) {
    if (fflush(NULL) != 0 && status == 0)
        status = 1;
    clearerr(stdout);
    clearerr(stderr);
    restore_redir_fds(saved);
    return status;
}

/* ------------------------------------------------------------------ */
/* External command replacement (exec)                                 */
/* ------------------------------------------------------------------ */

/* A file execve() rejects with ENOEXEC is run as a crush
 * script in this process, which then exits with its status:
 * the process was being replaced either way. Never returns. */
static void exec_enoexec_script(const char *path, char **argv,
                                int argc) {
    trap_reset_for_subshell();
    jobs_clear_for_subshell();
    pos_push(path, argc > 1 ? argv + 1 : NULL, argc - 1);
    int status = run_script_file(path);
    if (g_should_exit) status = g_exit_code;
    subshell_exit(status);
}

int crush_exec_replace(char **argv, int argc) {
    const char *name = argv[0];
    fflush(NULL);
    if (shell_option_get(OPT_TRACE))
        fprintf(stderr, "[trace] execvp(\"%s\")\n", name);
    if (!*name) {
        fprintf(stderr, "crush: : command not found\n");
        return CRUSH_EXIT_NOT_FOUND;
    }
    if (strchr(name, '/')) {
        execve(name, argv, environ);
        int e = errno;
        if (e == ENOEXEC && access(name, R_OK) == 0)
            exec_enoexec_script(name, argv, argc);
        fprintf(stderr, "crush: %s: %s\n", name,
                e == ENOENT ? "command not found" : strerror(e));
        return e == ENOENT ? CRUSH_EXIT_NOT_FOUND
                           : CRUSH_EXIT_NOT_EXECUTABLE;
    }
    /* Search $PATH from the variable table, so an unexported
     * PATH assignment still steers command lookup. */
    const char *path = var_get("PATH");
    if (!path) path = "/bin:/usr/bin";
    char *copy = xstrdup(path);
    int saw_eacces = 0;
    for (char *dir = copy; dir;) {
        char *colon = strchr(dir, ':');
        if (colon) *colon = '\0';
        char *candidate = path_join(*dir ? dir : ".", name);
        execve(candidate, argv, environ);
        int e = errno;
        if (e == ENOEXEC && access(candidate, R_OK) == 0) {
            free(copy);
            exec_enoexec_script(candidate, argv, argc);
        }
        if (e != ENOENT && e != ENOTDIR)
            saw_eacces = 1;
        free(candidate);
        dir = colon ? colon + 1 : NULL;
    }
    free(copy);
    if (saw_eacces) {
        fprintf(stderr, "crush: %s: permission denied\n", name);
        return CRUSH_EXIT_NOT_EXECUTABLE;
    }
    char *suggestion = did_you_mean(name);
    if (suggestion) {
        fprintf(stderr,
                "crush: %s: command not found \u2014 did "
                "you mean '%s'?\n",
                name, suggestion);
        free(suggestion);
    } else {
        fprintf(stderr, "crush: %s: command not found\n", name);
    }
    return CRUSH_EXIT_NOT_FOUND;
}

/* ------------------------------------------------------------------ */
/* Simple commands                                                     */
/*                                                                     */
/* Preparation expands command words first (against the variables    */
/* as they were), then assignment values left to right, each         */
/* seeing the previous assignments through a temporary var_set()      */
/* that is restored afterwards. The caller then applies the          */
/* assignments where they belong: persistently for a special         */
/* builtin, a function call or an assignment-only command,           */
/* temporarily around a regular builtin, and exported into the        */
/* child environment for an external command.                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name;
    char *value;      /* expanded value, once expanded */
    const char *raw;  /* unexpanded value text (borrowed) */
    VarState saved;
    int saved_valid;
} Assign;

typedef struct {
    StrVec argv;
    Assign *assigns;
    int nassigns;
    int cap;
    int had_subst;
    int subst_status;
    int error;
    int readonly_error;
    int assigns_expanded;
} Prepared;

static int assignment_name_len(const char *raw) {
    if (!(raw[0] == '_' || (raw[0] >= 'A' && raw[0] <= 'Z') ||
          (raw[0] >= 'a' && raw[0] <= 'z')))
        return 0;
    int i = 1;
    while (raw[i] == '_' || (raw[i] >= 'A' && raw[i] <= 'Z') ||
           (raw[i] >= 'a' && raw[i] <= 'z') ||
           (raw[i] >= '0' && raw[i] <= '9'))
        i++;
    return raw[i] == '=' ? i : 0;
}

static void prepared_free(Prepared *pr) {
    sv_free(&pr->argv);
    for (int i = 0; i < pr->nassigns; i++) {
        free(pr->assigns[i].name);
        free(pr->assigns[i].value);
        if (pr->assigns[i].saved_valid)
            var_state_free(&pr->assigns[i].saved);
    }
    free(pr->assigns);
    memset(pr, 0, sizeof(*pr));
}

/* Index of the first declaration-utility argument in raw
 * words, or -1. Declaration utilities (export/readonly/local)
 * expand assignment-like arguments as assignments: no field
 * splitting or pathname expansion, tilde after ':' too.
 * `command command export ...` counts. */
static int decl_arg_start(const Command *cmd, int first) {
    int i = first;
    while (i < cmd->argc && strcmp(cmd->argv[i], "command") == 0) {
        i++;
        int describe = 0;
        while (i < cmd->argc && cmd->argv[i][0] == '-' &&
               cmd->argv[i][1] &&
               strspn(cmd->argv[i] + 1, "pvV") ==
                   strlen(cmd->argv[i] + 1)) {
            if (strchr(cmd->argv[i], 'v') ||
                strchr(cmd->argv[i], 'V'))
                describe = 1;
            i++;
        }
        if (describe)
            return -1;
        if (i < cmd->argc && strcmp(cmd->argv[i], "--") == 0)
            i++;
    }
    if (i < cmd->argc &&
        (strcmp(cmd->argv[i], "export") == 0 ||
         strcmp(cmd->argv[i], "readonly") == 0 ||
         strcmp(cmd->argv[i], "local") == 0))
        return i + 1;
    return -1;
}

static void prepare_simple(const Node *node, Prepared *pr) {
    memset(pr, 0, sizeof(*pr));
    const Command *cmd = &node->u.cmd;
    int first = 0;
    while (first < cmd->argc &&
           assignment_name_len(cmd->argv[first]) > 0)
        first++;
    int decl = decl_arg_start(cmd, first);
    ExpandResult result = {0};
    for (int i = first; i < cmd->argc && !pr->error; i++) {
        const char *raw = cmd->argv[i];
        int nlen = decl >= 0 && i >= decl
                       ? assignment_name_len(raw)
                       : 0;
        if (nlen > 0) {
            char *value = NULL;
            int ss = -1;
            if (expand_value_ex(raw + nlen + 1, &value, &ss) < 0) {
                pr->error = 1;
                break;
            }
            StrBuf sb = {0};
            sb_putn(&sb, raw, (size_t)nlen + 1);
            sb_puts(&sb, value);
            free(value);
            sv_push(&result.fields, sb_steal(&sb));
            if (ss >= 0) {
                result.had_subst = 1;
                result.subst_status = ss;
            }
        } else {
            ExpandResult one = {0};
            if (expand_word_ex(raw, EXPAND_GLOB | EXPAND_SPLIT,
                               &one) < 0) {
                expand_result_free(&one);
                pr->error = 1;
                break;
            }
            for (int k = 0; k < one.fields.len; k++)
                sv_push(&result.fields, one.fields.items[k]);
            free(one.fields.items);
            if (one.had_subst) {
                result.had_subst = 1;
                result.subst_status = one.subst_status;
            }
        }
    }
    if (pr->error) {
        expand_result_free(&result);
        return;
    }
    pr->argv = result.fields;
    pr->had_subst = result.had_subst;
    pr->subst_status = result.subst_status;

    /* Assignment values are expanded later, at apply time:
     * redirections precede assignments for non-special
     * commands, so a redirection may create the file an
     * assignment's command substitution reads. */
    for (int i = 0; i < first; i++) {
        int nlen = assignment_name_len(cmd->argv[i]);
        if (pr->nassigns + 1 > pr->cap) {
            pr->cap = pr->cap ? pr->cap * 2 : 4;
            pr->assigns = xrealloc(pr->assigns,
                                   sizeof(Assign) * (size_t)pr->cap);
        }
        Assign *a = &pr->assigns[pr->nassigns++];
        memset(a, 0, sizeof(*a));
        a->name = xstrndup(cmd->argv[i], (size_t)nlen);
        a->raw = cmd->argv[i] + nlen + 1;
    }
}

/* Expand assignment values left to right, each seeing the
 * previous ones through a temporary var_set() restored after.
 * Returns 0, or -1 with pr->error (and readonly_error) set. */
static int expand_assignments(Prepared *pr) {
    if (pr->assigns_expanded)
        return pr->error ? -1 : 0;
    pr->assigns_expanded = 1;
    for (int i = 0; i < pr->nassigns && !pr->error; i++) {
        Assign *a = &pr->assigns[i];
        int ss = -1;
        if (expand_value_ex(a->raw, &a->value, &ss) < 0) {
            pr->error = 1;
            break;
        }
        if (ss >= 0) {
            pr->had_subst = 1;
            pr->subst_status = ss;
        }
        var_save(a->name, &a->saved);
        a->saved_valid = 1;
        if (var_set(a->name, a->value) < 0) {
            fprintf(stderr, "crush: %s: readonly variable\n",
                    a->name);
            pr->error = 1;
            pr->readonly_error = 1;
        }
    }
    for (int i = pr->nassigns - 1; i >= 0; i--) {
        if (pr->assigns[i].saved_valid) {
            var_restore(pr->assigns[i].name,
                        &pr->assigns[i].saved);
            pr->assigns[i].saved_valid = 0;
        }
    }
    return pr->error ? -1 : 0;
}

/* Apply prefix assignments. persist: leave them in effect.
 * exported: put them in the environment (external child).
 * Temporary application saves state for restore_assigns(). */
static void apply_assigns(Prepared *pr, int persist, int exported) {
    if (expand_assignments(pr) < 0)
        return;
    for (int i = 0; i < pr->nassigns; i++) {
        Assign *a = &pr->assigns[i];
        if (!persist) {
            var_save(a->name, &a->saved);
            a->saved_valid = 1;
        }
        if (exported)
            var_export(a->name, a->value);
        else
            var_set(a->name, a->value);
    }
}

static void restore_assigns(Prepared *pr) {
    for (int i = pr->nassigns - 1; i >= 0; i--) {
        if (pr->assigns[i].saved_valid) {
            var_restore(pr->assigns[i].name,
                        &pr->assigns[i].saved);
            pr->assigns[i].saved_valid = 0;
        }
    }
}

/* The literal command name as written, when the first
 * non-assignment word is a plain word (for special-builtin
 * error handling before expansion succeeds). Borrowed. */
static const char *raw_command_name(const Node *node) {
    const Command *cmd = &node->u.cmd;
    int i = 0;
    while (i < cmd->argc && assignment_name_len(cmd->argv[i]) > 0)
        i++;
    if (i >= cmd->argc) return NULL;
    const char *raw = cmd->argv[i];
    if (strpbrk(raw, "$'\"\\`~*?["))
        return NULL;
    return raw;
}

/* ------------------------------------------------------------------ */
/* Function calls                                                      */
/* ------------------------------------------------------------------ */

static int call_function(const char *name, char **argv, int argc,
                         ExecCtx ctx) {
    ShellFunction *fn = function_get(name);
    if (!fn) return 127;
    if (g_function_depth >= CRUSH_MAX_FUNCTION_DEPTH) {
        fprintf(stderr,
                "crush: %s: function call nesting too deep\n", name);
        return 1;
    }
    /* Clone body and definition redirections: the function may
     * redefine or unset itself while running. */
    Node *body = node_clone(fn->body);
    Redir *redirs = redirs_clone(fn->redirs, fn->nredirs);
    int nredirs = fn->nredirs;
    int fn_line_offset = fn->line_offset;

    pos_push(NULL, argc > 1 ? argv + 1 : NULL, argc - 1);
    int frame = var_local_frame_begin();
    /* A function body is not inside the caller's loops:
     * break/continue there must not unwind a caller loop
     * (dash/bash), though loops inside the body work normally. */
    int saved_loop_depth = g_loop_depth;
    g_loop_depth = 0;
    g_function_depth++;
    int status;
    fflush(NULL);
    SavedFds *saved = save_redir_fds(redirs, nredirs);
    if (apply_redirs(redirs, nredirs) < 0) {
        status = 1;
    } else {
        int saved_offset = g_line_offset;
        g_line_offset = fn_line_offset;
        status = exec_node(body, ctx);
        g_line_offset = saved_offset;
    }
    status = redir_end(saved, status);
    if (g_flow == FLOW_RETURN) {
        status = g_flow_status;
        flow_clear();
    }
    g_function_depth--;
    g_loop_depth = saved_loop_depth;
    var_local_frame_end(frame);
    pos_pop();
    redirs_free(redirs, nredirs);
    free_node(body);
    return status;
}

/* ------------------------------------------------------------------ */
/* Forking one foreground child and waiting for it                     */
/* ------------------------------------------------------------------ */

/* Wait for a lone foreground child, giving it the terminal
 * under job control and registering it as a stopped job when
 * Ctrl-Z stops it. */
static int wait_foreground(pid_t pid, pid_t pgid, const char *label) {
    int jobctl = crush_job_control_enabled();
    if (jobctl && pgid > 0) crush_terminal_give(pgid);
    int raw = -1, stop_sig = 0;
    int status = crush_wait_pid_raw(pid, &raw, &stop_sig);
    if (jobctl) crush_terminal_reclaim();
    if (stop_sig) {
        int id = jobs_add_pipeline_ex(&pid, 1, pgid, label, 0, &raw);
        Job *job = jobs_find(id);
        if (job) jobs_notify_stopped(job);
        status = 128 + stop_sig;
    }
    return status;
}

/* Run an external command (or the timeout prefix target) by
 * forking from the shell process. The child applies the
 * redirections and exported prefix assignments, then either
 * execs argv or, when timeout_secs >= 0, arms the alarm and
 * runs the resolved target in the child. */
static int exec_simple(const Node *node, ExecCtx ctx, int in_child);
static int builtin_found_in_path(Prepared *pr, const char *name,
                                 int default_path);
static int run_resolved_in_child(Prepared *pr, char **argv, int argc,
                                 ExecCtx ctx, int skip_function);

static int fork_and_run(const Node *node, Prepared *pr,
                        char **argv, int argc, ExecCtx ctx,
                        long timeout_secs) {
    char *label = node_label(node);
    int jobctl = crush_job_control_enabled();
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("crush: fork");
        free(label);
        return 1;
    }
    if (pid == 0) {
        child_reset_signals();
        if (jobctl) setpgid(0, 0);
        if (apply_redirs(node->redirs, node->nredirs) < 0)
            _exit(1);
        if (timeout_secs >= 0) {
            trap_reset_for_subshell();
            jobs_clear_for_subshell();
            g_subshell_depth++;
            apply_assigns(pr, 1, 0);
            if (timeout_secs > 0)
                alarm(timeout_secs > 86400
                          ? 86400u
                          : (unsigned)timeout_secs);
            int status = run_resolved_in_child(pr, argv, argc, ctx, 0);
            if (g_flow != FLOW_NONE) status = g_flow_status;
            if (g_should_exit) status = g_exit_code;
            subshell_exit(status);
        }
        apply_assigns(pr, 1, 1); /* into the child environment */
        int status = crush_exec_replace(argv, argc);
        fflush(NULL);
        _exit(status & 0xFF);
    }
    if (shell_option_get(OPT_TRACE)) fprintf(stderr, "[trace] fork() -> %d\n", (int)pid);
    pid_t pgid = 0;
    if (jobctl) {
        pgid = pid;
        setpgid(pid, pgid);
    }
    int status = wait_foreground(pid, pgid, label);
    free(label);
    return status;
}

/* Resolve and run a command inside an already-forked child
 * (pipeline stage, timeout target): special builtin, function
 * (unless skipped), regular builtin, external. Prefix
 * assignments and redirections are the caller's job, except
 * that external execution exports the assignments first. */
static int run_resolved_in_child(Prepared *pr, char **argv, int argc,
                                 ExecCtx ctx, int skip_function) {
    const char *name = argv[0];
    if (strcmp(name, "exec") == 0) {
        int i = 1;
        if (i < argc && strcmp(argv[i], "--") == 0) i++;
        if (i >= argc) return 0;
        apply_assigns(pr, 1, 1);
        return crush_exec_replace(argv + i, argc - i);
    }
    if (is_special_builtin(name) ||
        (is_builtin(name) &&
         !(shell_option_get(OPT_POSIX) &&
           is_crush_only_builtin(name)))) {
        if (!skip_function && !is_special_builtin(name) &&
            function_get(name))
            return call_function(name, argv, argc, ctx);
        if (!builtin_found_in_path(pr, name, 0)) {
            fprintf(stderr, "crush: %s: command not found\n", name);
            return 127;
        }
        if (strcmp(name, "env") == 0)
            apply_assigns(pr, 1, 1);
        int saved_exempt = crush_errexit_exempt;
        crush_errexit_exempt = ctx.errexit_exempt;
        int status = run_builtin(argv, argc);
        crush_errexit_exempt = saved_exempt;
        return status;
    }
    if (!skip_function && function_get(name))
        return call_function(name, argv, argc, ctx);
    apply_assigns(pr, 1, 1);
    return crush_exec_replace(argv, argc);
}

/* Run a builtin with the errexit context visible to
 * eval/source/trap actions it may run. */
static int run_builtin_ctx(char **argv, int argc, ExecCtx ctx) {
    int saved = crush_errexit_exempt;
    crush_errexit_exempt = ctx.errexit_exempt;
    int status = run_builtin(argv, argc);
    crush_errexit_exempt = saved;
    return status;
}

/* Snapshot/restore the variable table around a
 * redirection-only command: expansions there run as if in a
 * subshell, so ${x=foo} does not persist. */
typedef struct VarSnap {
    char *name;
    char *value;
    int exported;
    struct VarSnap *next;
} VarSnap;

static VarSnap *vars_snapshot(void) {
    VarSnap *head = NULL;
    for (Var *v = g_vars; v; v = v->next) {
        VarSnap *s = xmalloc(sizeof(VarSnap));
        s->name = xstrdup(v->name);
        s->value = xstrdup(v->value);
        s->exported = v->exported;
        s->next = head;
        head = s;
    }
    return head;
}

static void vars_restore(VarSnap *snap) {
    /* Remove variables created during the expansions. */
    for (Var *v = g_vars; v;) {
        Var *next = v->next;
        int existed = 0;
        for (VarSnap *s = snap; s; s = s->next)
            if (strcmp(s->name, v->name) == 0)
                existed = 1;
        if (!existed && !v->readonly)
            var_unset(v->name);
        v = next;
    }
    for (VarSnap *s = snap; s;) {
        VarSnap *next = s->next;
        const char *cur = var_get(s->name);
        if (!cur || strcmp(cur, s->value) != 0) {
            if (s->exported)
                var_export(s->name, s->value);
            else
                var_set(s->name, s->value);
        }
        free(s->name);
        free(s->value);
        free(s);
        s = next;
    }
}

/* Effective PATH for command lookup: prefix assignments are
 * searched after (PATH=./dir ls), `command -p` uses the
 * default. Expands assignments when a PATH assignment is
 * present. Borrowed. */
static const char *effective_path(Prepared *pr, int default_path) {
    if (default_path)
        return crush_default_path();
    const char *path = NULL;
    for (int i = 0; i < pr->nassigns; i++)
        if (strcmp(pr->assigns[i].name, "PATH") == 0)
            path = pr->assigns[i].raw;
    if (!path)
        return var_get("PATH");
    if (expand_assignments(pr) < 0)
        return var_get("PATH");
    for (int i = pr->nassigns - 1; i >= 0; i--)
        if (strcmp(pr->assigns[i].name, "PATH") == 0)
            return pr->assigns[i].value;
    return var_get("PATH");
}

/* In POSIX mode a substitutive builtin (echo, pwd, test, ls,
 * env, true, false, [) runs only when found in PATH; intrinsic
 * and special builtins always run. */
static int builtin_found_in_path(Prepared *pr, const char *name,
                                 int default_path) {
    if (!shell_option_get(OPT_POSIX) || is_intrinsic_builtin(name) ||
        strchr(name, '/'))
        return 1;
    char *found = crush_search_path(name,
                                    effective_path(pr, default_path));
    if (found) {
        free(found);
        return 1;
    }
    return 0;
}

static int exec_simple(const Node *node, ExecCtx ctx, int in_child) {
    Prepared pr;
    prepare_simple(node, &pr);
    if (pr.error) {
        const char *raw = raw_command_name(node);
        /* A readonly prefix assignment is fatal to a
         * non-interactive shell whatever the command (POSIX
         * assignment error), as is an expansion error on a
         * special builtin. */
        if (pr.readonly_error || (raw && is_special_builtin(raw)))
            fatal_special_error(2);
        prepared_free(&pr);
        return 1;
    }

    /* xtrace: after expansion, before redirections. The `set`
     * command that turns tracing on is not itself traced, and
     * the one that turns it off is, because the option is read
     * here, before the command runs. */
    if (shell_option_get(OPT_XTRACE)) {
        expand_assignments(&pr);
        StrVec trace_argv = {0};
        for (int i = 0; i < pr.nassigns; i++) {
            StrBuf b = {0};
            sb_printf(&b, "%s=%s", pr.assigns[i].name,
                      pr.assigns[i].value ? pr.assigns[i].value : "");
            sv_push(&trace_argv, sb_steal(&b));
        }
        for (int i = 0; i < pr.argv.len; i++)
            sv_push_dup(&trace_argv, pr.argv.items[i]);
        xtrace_simple(trace_argv.items, trace_argv.len,
                      node->redirs, node->nredirs);
        sv_free(&trace_argv);
    }

    int status;
    char **argv = pr.argv.items;
    int argc = pr.argv.len;

    if (argc == 0) {
        /* Assignment-only / redirection-only. Redirections
         * apply first: on failure the assignments do not
         * persist (dash). Status is the last substitution's. */
        int ss = 0, hs = 0;
        int ok;
        fflush(NULL);
        VarSnap *snap = pr.nassigns == 0 && node->nredirs > 0
                            ? vars_snapshot()
                            : NULL;
        SavedFds *saved = save_redir_fds(node->redirs,
                                         node->nredirs);
        ok = apply_redirs_ex(node->redirs, node->nredirs,
                             &ss, &hs) == 0;
        if (snap)
            vars_restore(snap);
        if (!ok) {
            status = 1;
        } else if (expand_assignments(&pr) < 0) {
            fatal_special_error(2);
            status = 1;
        } else {
            apply_assigns(&pr, 1, 0);
            status = hs ? ss : pr.had_subst ? pr.subst_status : 0;
        }
        status = redir_end(saved, status);
        prepared_free(&pr);
        return status;
    }

    const char *name = argv[0];

    /* A function overrides every non-special builtin,
     * including `command` and `timeout`. */
    if (!is_special_builtin(name) && function_get(name)) {
        int ok;
        SavedFds *saved = redir_begin(node, &ok);
        if (!ok) {
            status = 1;
        } else if (expand_assignments(&pr) < 0) {
            if (pr.readonly_error) fatal_special_error(2);
            status = 1;
        } else {
            apply_assigns(&pr, 0, 0); /* temporary */
            status = call_function(name, argv, argc, ctx);
            restore_assigns(&pr);
        }
        status = redir_end(saved, status);
        prepared_free(&pr);
        return status;
    }

    /* Autocd: a lone path-like word naming a directory. */
    if (!in_child && argc == 1 && pr.nassigns == 0 &&
        node->nredirs == 0 && node->u.cmd.argc == 1) {
        const char *raw = node->u.cmd.argv[0];
        int path_like = strncmp(raw, "./", 2) == 0 ||
                        strncmp(raw, "../", 3) == 0 ||
                        raw[0] == '/' || raw[0] == '~' ||
                        strcmp(raw, "..") == 0 ||
                        strcmp(raw, "...") == 0;
        if (path_like && !is_builtin(name) && !function_get(name)) {
            const char *target = strcmp(raw, "...") == 0
                                     ? "../.."
                                     : name;
            struct stat st;
            if (stat(target, &st) == 0 && S_ISDIR(st.st_mode)) {
                status = crush_change_dir("cd", target, 0);
                prepared_free(&pr);
                return status;
            }
        }
    }

    /* timeout N cmd... prefix: always in a child, so the alarm
     * can kill builtins and functions too. */
    if (strcmp(name, "timeout") == 0 && !function_get(name)) {
        if (argc < 3) {
            /* Redirections still apply (the file is created). */
            int ok;
            SavedFds *saved = redir_begin(node, &ok);
            fprintf(stderr, "usage: timeout N cmd...\n");
            status = redir_end(saved, 1);
            prepared_free(&pr);
            return status;
        }
        char *end = NULL;
        long secs = strtol(argv[1], &end, 10);
        if (end == argv[1] || secs < 0 ||
            (*end != '\0' && strcmp(end, "s") != 0)) {
            int ok;
            SavedFds *saved = redir_begin(node, &ok);
            fprintf(stderr,
                    "crush: timeout: invalid duration '%s'\n",
                    argv[1]);
            status = redir_end(saved, 1);
            prepared_free(&pr);
            return status;
        }
        if (in_child) {
            if (apply_redirs(node->redirs, node->nredirs) < 0) {
                prepared_free(&pr);
                return 1;
            }
            apply_assigns(&pr, 1, 0);
            if (secs > 0)
                alarm(secs > 86400 ? 86400u : (unsigned)secs);
            status = run_resolved_in_child(&pr, argv + 2, argc - 2,
                                           ctx, 0);
        } else {
            status = fork_and_run(node, &pr, argv + 2, argc - 2,
                                  ctx, secs);
        }
        prepared_free(&pr);
        return status;
    }

    /* exec, including `command exec`: redirections are
     * permanent, assignments persist, and a command replaces
     * this process. Special-cased before save/restore. */
    int exec_at = -1;
    int exec_via_command = 0;
    if (strcmp(name, "exec") == 0)
        exec_at = 1;
    else if (strcmp(name, "command") == 0) {
        int j = 1;
        while (j < argc && argv[j][0] == '-' && argv[j][1] &&
               strspn(argv[j] + 1, "p") == strlen(argv[j] + 1))
            j++;
        if (j < argc && strcmp(argv[j], "--") == 0) j++;
        if (j < argc && strcmp(argv[j], "exec") == 0) {
            exec_at = j + 1;
            exec_via_command = 1;
        }
    }
    if (exec_at >= 0) {
        int i = exec_at;
        const char *argv0_override = NULL;
        int clear_env = 0;
        while (i < argc) {
            if (strcmp(argv[i], "--") == 0) { i++; break; }
            if (strcmp(argv[i], "-c") == 0) { clear_env = 1; i++; }
            else if (strcmp(argv[i], "-a") == 0 && i + 1 < argc) {
                argv0_override = argv[i + 1];
                i += 2;
            } else if (strcmp(argv[i], "-l") == 0) {
                i++; /* login shell dash: accepted, argv0 kept */
            } else break;
        }
        if (expand_assignments(&pr) < 0) {
            if (pr.readonly_error && !exec_via_command)
                fatal_special_error(2);
            prepared_free(&pr);
            return 1;
        }
        apply_assigns(&pr, exec_via_command ? 0 : 1, 1);
        fflush(NULL);
        if (apply_redirs(node->redirs, node->nredirs) < 0) {
            if (!exec_via_command)
                fatal_special_error(2);
            if (exec_via_command)
                restore_assigns(&pr);
            prepared_free(&pr);
            return 1;
        }
        if (i >= argc) {
            prepared_free(&pr);
            return 0;
        }
        if (clear_env) {
            /* Keep the variable table; only the process
             * environment handed to the new program is empty. */
            extern char **environ;
            static char *empty_env[] = {NULL};
            environ = empty_env;
        }
        if (argv0_override) {
            char *saved0 = argv[i];
            argv[i] = (char *)argv0_override;
            status = crush_exec_replace(argv + i, argc - i);
            argv[i] = saved0;
        } else {
            status = crush_exec_replace(argv + i, argc - i);
        }
        /* Only reached when the replacement failed. */
        if (!in_child && !exec_via_command)
            fatal_special_error(status);
        if (exec_via_command)
            restore_assigns(&pr);
        prepared_free(&pr);
        return status;
    }

    /* command [-v|-V|-p] name...: skip function lookup. The
     * -v/-V forms are the builtin's; execution is resolved
     * here so job control and prefix assignments behave.
     * Nested `command command ...` peels one layer at a time.
     * A special builtin via command loses its fatality and
     * prefix assignments become temporary. */
    if (strcmp(name, "command") == 0 && argc > 1) {
        int i = 1;
        int default_path = 0;
        int describe = 0;
        for (;;) {
            int layer_describe = 0;
            while (i < argc && argv[i][0] == '-' && argv[i][1] &&
                   strspn(argv[i] + 1, "pvV") ==
                       strlen(argv[i] + 1)) {
                if (strchr(argv[i], 'p')) default_path = 1;
                if (strchr(argv[i], 'v') || strchr(argv[i], 'V'))
                    layer_describe = 1;
                i++;
            }
            if (i < argc && strcmp(argv[i], "--") == 0) i++;
            if (layer_describe) {
                describe = 1;
                break;
            }
            if (i < argc && strcmp(argv[i], "command") == 0 &&
                i + 1 < argc) {
                i++;
                continue;
            }
            break;
        }
        if (!describe && i < argc) {
            char **targv = argv + i;
            int targc = argc - i;
            const char *tname = targv[0];
            int posix = shell_option_get(OPT_POSIX);
            if (is_builtin(tname) &&
                !(posix && is_crush_only_builtin(tname))) {
                int ok;
                SavedFds *saved = redir_begin(node, &ok);
                if (!ok) {
                    status = 1;
                } else if (expand_assignments(&pr) < 0) {
                    status = 1; /* via command: not fatal */
                } else if (!builtin_found_in_path(&pr, tname,
                                                  default_path)) {
                    fprintf(stderr,
                            "crush: %s: command not found\n", tname);
                    status = 127;
                } else {
                    apply_assigns(&pr, 0,
                                  strcmp(tname, "env") == 0);
                    crush_no_special_fatal++;
                    status = run_builtin_ctx(targv, targc, ctx);
                    crush_no_special_fatal--;
                    restore_assigns(&pr);
                }
                status = redir_end(saved, status);
            } else if (in_child) {
                if (apply_redirs(node->redirs, node->nredirs) < 0) {
                    prepared_free(&pr);
                    return 1;
                }
                if (default_path)
                    var_export("PATH", crush_default_path());
                apply_assigns(&pr, 1, 1);
                if (pr.error) {
                    prepared_free(&pr);
                    return 1;
                }
                status = crush_exec_replace(targv, targc);
            } else {
                if (default_path) {
                    VarState saved_path;
                    var_save("PATH", &saved_path);
                    var_set("PATH", crush_default_path());
                    status = fork_and_run(node, &pr, targv, targc,
                                          ctx, -1);
                    var_restore("PATH", &saved_path);
                } else {
                    status = fork_and_run(node, &pr, targv, targc,
                                          ctx, -1);
                }
            }
            prepared_free(&pr);
            return status;
        }
        /* Bare/describe `command`: falls through to builtin. */
    }

    if (is_special_builtin(name)) {
        int ok;
        SavedFds *saved = redir_begin(node, &ok);
        if (!ok) {
            status = 1;
            fatal_special_error(2);
        } else if (expand_assignments(&pr) < 0) {
            status = 1;
            fatal_special_error(2);
        } else {
            apply_assigns(&pr, 1, 0); /* persist */
            status = run_builtin_ctx(argv, argc, ctx);
        }
        status = redir_end(saved, status);
        prepared_free(&pr);
        return status;
    }

    if (is_builtin(name) &&
        !(shell_option_get(OPT_POSIX) &&
          is_crush_only_builtin(name))) {
        int ok;
        SavedFds *saved = redir_begin(node, &ok);
        if (!ok) {
            status = 1;
        } else if (expand_assignments(&pr) < 0) {
            if (pr.readonly_error) fatal_special_error(2);
            status = 1;
        } else if (!builtin_found_in_path(&pr, name, 0)) {
            fprintf(stderr, "crush: %s: command not found\n", name);
            status = 127;
        } else {
            /* Temporary; exported only for `env`, which is an
             * external program in POSIX and must see prefix
             * assignments in its environment. */
            apply_assigns(&pr, 0, strcmp(name, "env") == 0);
            status = run_builtin_ctx(argv, argc, ctx);
            restore_assigns(&pr);
        }
        status = redir_end(saved, status);
        prepared_free(&pr);
        return status;
    }

    /* External command. A readonly prefix assignment is
     * fatal in the parent shell, not just the child. */
    if (!in_child) {
        for (int i = 0; i < pr.nassigns; i++) {
            if (var_is_readonly(pr.assigns[i].name)) {
                expand_assignments(&pr);
                fatal_special_error(2);
                prepared_free(&pr);
                return 1;
            }
        }
    }
    if (in_child) {
        if (apply_redirs(node->redirs, node->nredirs) < 0) {
            prepared_free(&pr);
            return 1;
        }
        apply_assigns(&pr, 1, 1);
        if (pr.error) {
            prepared_free(&pr);
            return 1;
        }
        status = crush_exec_replace(argv, argc);
        prepared_free(&pr);
        return status;
    }
    status = fork_and_run(node, &pr, argv, argc, ctx, -1);
    prepared_free(&pr);
    return status;
}

/* ------------------------------------------------------------------ */
/* Compound commands                                                   */
/* ------------------------------------------------------------------ */

static int exec_pipeline_node(const Node *node, ExecCtx ctx,
                              int background);
static int exec_andor(const Node *node, ExecCtx ctx);

/* Run a compound body under its redirections (save/restore). */
typedef int (*CompoundBody)(const Node *node, ExecCtx ctx);

static int exec_compound_redirs(const Node *node, ExecCtx ctx,
                                CompoundBody body) {
    if (node->nredirs == 0)
        return body(node, ctx);
    int ok;
    SavedFds *saved = redir_begin(node, &ok);
    int status = ok ? body(node, ctx) : 1;
    return redir_end(saved, status);
}

static int body_if(const Node *node, ExecCtx ctx) {
    ExecCtx cond_ctx = ctx;
    cond_ctx.errexit_exempt = 1;
    int status = exec_node(node->kids[0], cond_ctx);
    if (g_flow != FLOW_NONE || g_should_exit)
        return status;
    if (status == 0)
        return exec_node(node->kids[1], ctx);
    if (node->nkids > 2 && node->kids[2])
        return exec_node(node->kids[2], ctx);
    return 0;
}

static int body_while(const Node *node, ExecCtx ctx) {
    ExecCtx cond_ctx = ctx;
    cond_ctx.errexit_exempt = 1;
    int status = 0;
    g_loop_depth++;
    for (;;) {
        int cond = exec_node(node->kids[0], cond_ctx);
        if (g_flow != FLOW_NONE || g_should_exit) {
            status = cond;
            break;
        }
        int run = node->until ? cond != 0 : cond == 0;
        if (!run) break;
        status = exec_node(node->kids[1], ctx);
        if (g_should_exit) break;
        if (g_flow == FLOW_BREAK) {
            status = g_flow_status;
            if (g_flow_count > 1) {
                g_flow_count--;
                break;
            }
            flow_clear();
            break;
        }
        if (g_flow == FLOW_CONTINUE) {
            status = g_flow_status;
            if (g_flow_count > 1) {
                g_flow_count--;
                break;
            }
            flow_clear();
            continue;
        }
        if (g_flow != FLOW_NONE) break; /* return */
    }
    g_loop_depth--;
    return status;
}

static int body_for(const Node *node, ExecCtx ctx) {
    StrVec words = {0};
    if (node->has_words) {
        ExpandResult result = {0};
        if (expand_words_ex(node->words, node->nwords,
                            EXPAND_GLOB | EXPAND_SPLIT,
                            &result) < 0) {
            expand_result_free(&result);
            return 1;
        }
        words = result.fields;
    } else {
        for (int i = 0; i < pos_count(); i++)
            sv_push_dup(&words, pos_get(i + 1));
    }
    int status = 0;
    g_loop_depth++;
    for (int i = 0; i < words.len; i++) {
        if (var_set(node->name, words.items[i]) < 0) {
            fprintf(stderr, "crush: %s: readonly variable\n",
                    node->name);
            status = 1;
            fatal_special_error(2);
            break;
        }
        status = exec_node(node->kids[0], ctx);
        if (g_should_exit) break;
        if (g_flow == FLOW_BREAK) {
            status = g_flow_status;
            if (g_flow_count > 1) g_flow_count--;
            else flow_clear();
            break;
        }
        if (g_flow == FLOW_CONTINUE) {
            status = g_flow_status;
            if (g_flow_count > 1) {
                g_flow_count--;
                break;
            }
            flow_clear();
            continue;
        }
        if (g_flow != FLOW_NONE) break;
    }
    g_loop_depth--;
    sv_free(&words);
    return status;
}

static int body_case(const Node *node, ExecCtx ctx) {
    char *subject = NULL;
    if (expand_one_ex(node->subject, &subject, NULL) < 0)
        return 1;
    int status = 0;
    int searching = 1;
    int fallthrough = 0;
    for (int i = 0; i < node->narms; i++) {
        const CaseArm *arm = &node->arms[i];
        int run = fallthrough;
        fallthrough = 0;
        if (!run && searching) {
            for (int k = 0; k < arm->npatterns && !run; k++) {
                char *pat = NULL;
                if (expand_pattern(arm->patterns[k], &pat) < 0) {
                    free(subject);
                    return 1;
                }
                run = pattern_match(pat, subject);
                free(pat);
            }
        }
        if (!run) continue;
        searching = 0;
        status = arm->body ? exec_node(arm->body, ctx) : 0;
        if (g_flow != FLOW_NONE || g_should_exit)
            break;
        if (arm->term == CASE_BREAK)
            break;
        if (arm->term == CASE_FALLTHROUGH)
            fallthrough = 1;
        else /* CASE_RETEST */
            searching = 1;
    }
    free(subject);
    return status;
}

static int body_group(const Node *node, ExecCtx ctx) {
    return exec_node(node->kids[0], ctx);
}

/* ( ... ): fork a subshell. Traps reset (ignored ones stay),
 * $$ still reports the parent shell, exit/flow stay inside. */
static int exec_subshell(const Node *node, ExecCtx ctx) {
    char *label = node_label(node);
    int jobctl = crush_job_control_enabled();
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("crush: fork");
        free(label);
        return 1;
    }
    if (pid == 0) {
        child_reset_signals();
        if (jobctl) setpgid(0, 0);
        trap_reset_for_subshell();
            jobs_clear_for_subshell();
        g_subshell_depth++;
        if (apply_redirs(node->redirs, node->nredirs) < 0)
            _exit(1);
        int status = exec_node(node->kids[0], ctx);
        if (g_flow != FLOW_NONE) status = g_flow_status;
        if (g_should_exit) status = g_exit_code;
        subshell_exit(status);
    }
    if (shell_option_get(OPT_TRACE)) fprintf(stderr, "[trace] fork() -> %d\n", (int)pid);
    pid_t pgid = 0;
    if (jobctl) {
        pgid = pid;
        setpgid(pid, pgid);
    }
    int status = wait_foreground(pid, pgid, label);
    free(label);
    return status;
}

/* ------------------------------------------------------------------ */
/* Pipelines                                                           */
/* ------------------------------------------------------------------ */

/* Multi-stage or background pipeline: fork per stage. A simple
 * stage prepares and resolves in its child, so expansion side
 * effects stay in the stage's subshell; a compound stage runs
 * the interpreter there. */
static int exec_pipeline_forked(const Node *node, ExecCtx ctx,
                                int background) {
    int n = node->nkids;
    char *label = node_label(node);
    int jobctl = crush_job_control_enabled();
    pid_t *pids = xmalloc(sizeof(pid_t) * (size_t)n);
    int npids = 0;
    pid_t pgid = 0;
    int prev_read = -1;
    int spawn_failed = 0;

    fflush(NULL);
    for (int i = 0; i < n; i++) {
        int pipefd[2] = {-1, -1};
        if (i < n - 1) {
            if (pipe2(pipefd, O_CLOEXEC) < 0) {
                perror("crush: pipe");
                spawn_failed = 1;
                break;
            }
            if (shell_option_get(OPT_TRACE))
                fprintf(stderr, "[trace] pipe() -> [%d, %d]\n",
                        pipefd[0], pipefd[1]);
        }
        pid_t pid = fork();
        if (pid < 0) {
            perror("crush: fork");
            if (pipefd[0] >= 0) {
                close(pipefd[0]);
                close(pipefd[1]);
            }
            spawn_failed = 1;
            break;
        }
        if (pid == 0) {
            child_reset_signals();
            if (jobctl) setpgid(0, pgid);
            trap_reset_for_subshell();
            jobs_clear_for_subshell();
            g_subshell_depth++;
            if (background && !jobctl)
                async_ignore_int_quit();
            if (pipefd[0] != -1) close(pipefd[0]);
            if (prev_read != -1) {
                if (shell_option_get(OPT_TRACE))
                    fprintf(stderr, "[trace] dup2(%d, 0) pipe\n",
                            prev_read);
                if (prev_read == STDIN_FILENO)
                    fcntl(prev_read, F_SETFD, 0);
                else {
                    dup2(prev_read, STDIN_FILENO);
                    close(prev_read);
                }
            }
            if (pipefd[1] != -1) {
                if (shell_option_get(OPT_TRACE))
                    fprintf(stderr, "[trace] dup2(%d, 1) pipe\n",
                            pipefd[1]);
                if (pipefd[1] == STDOUT_FILENO)
                    fcntl(pipefd[1], F_SETFD, 0);
                else {
                    dup2(pipefd[1], STDOUT_FILENO);
                    close(pipefd[1]);
                }
            }
            if (background && i == 0 && !jobctl) {
                int nullfd = open("/dev/null", O_RDONLY);
                if (nullfd >= 0) {
                    if (nullfd != STDIN_FILENO) {
                        dup2(nullfd, STDIN_FILENO);
                        close(nullfd);
                    }
                }
            }
            const Node *stage = node->kids[i];
            int status;
            if (stage->kind == NODE_SIMPLE)
                status = exec_simple(stage, ctx, 1);
            else
                status = exec_node(stage, ctx);
            if (g_flow != FLOW_NONE) status = g_flow_status;
            if (g_should_exit) status = g_exit_code;
            subshell_exit(status);
        }
        if (shell_option_get(OPT_TRACE))
            fprintf(stderr, "[trace] fork() -> %d\n", (int)pid);
        pids[npids++] = pid;
        if (jobctl) {
            if (npids == 1) pgid = pid;
            setpgid(pid, pgid);
            if (shell_option_get(OPT_TRACE))
                fprintf(stderr, "[trace] setpgid(%d, %d)\n",
                        (int)pid, (int)pgid);
        }
        if (prev_read != -1) close(prev_read);
        if (pipefd[1] != -1) close(pipefd[1]);
        prev_read = pipefd[0];
    }
    if (prev_read != -1) close(prev_read);

    int status;
    if (spawn_failed) {
        for (int i = 0; i < npids; i++) {
            kill(pids[i], SIGKILL);
            kill(pids[i], SIGCONT);
        }
        for (int i = 0; i < npids; i++) {
            int ss = 0;
            do {
                ss = 0;
                crush_wait_pid_raw(pids[i], NULL, &ss);
                if (ss) {
                    kill(pids[i], SIGKILL);
                    kill(pids[i], SIGCONT);
                }
            } while (ss);
        }
        status = 1;
    } else if (background) {
        int id = jobs_add_pipeline_ex(pids, npids, pgid, label,
                                      1, NULL);
        if (g_interactive)
            fprintf(stderr, "[%d] %d\n", id,
                    (int)pids[npids - 1]);
        status = 0;
    } else {
        if (jobctl) crush_terminal_give(pgid);
        int *raws = xmalloc(sizeof(int) * (size_t)npids);
        int last_status = g_last_status;
        int pipefail_status = 0;
        int stop_sig = 0, any_stopped = 0;
        for (int i = 0; i < npids; i++) {
            int ss = 0;
            raws[i] = -1;
            int st = crush_wait_pid_raw(pids[i], &raws[i], &ss);
            if (ss) {
                any_stopped = 1;
                if (i == npids - 1 || !stop_sig) stop_sig = ss;
            }
            if (st != 0) pipefail_status = st;
            if (i == npids - 1) last_status = st;
        }
        if (shell_option_get(OPT_PIPEFAIL) && !any_stopped)
            last_status = pipefail_status;
        if (jobctl) crush_terminal_reclaim();
        if (any_stopped) {
            int id = jobs_add_pipeline_ex(pids, npids, pgid,
                                          label, 0, raws);
            Job *job = jobs_find(id);
            if (job) jobs_notify_stopped(job);
            status = 128 + (stop_sig ? stop_sig : SIGTSTP);
        } else {
            status = last_status;
        }
        free(raws);
    }
    free(label);
    free(pids);
    return status;
}

static int exec_pipeline_node(const Node *node, ExecCtx ctx,
                              int background) {
    ExecCtx stage_ctx = ctx;
    if (node->negate)
        stage_ctx.errexit_exempt = 1;
    int status;
    if (node->nkids == 1 && !background) {
        /* Lone foreground pipeline runs in the shell process,
         * so builtins, functions and compounds change state.
         * A lone external command forks inside exec_simple. */
        status = exec_node(node->kids[0], stage_ctx);
    } else {
        status = exec_pipeline_forked(node, stage_ctx, background);
    }
    if (node->negate && !background)
        status = status == 0;
    g_last_status = status;
    if (!background) {
        trap_run_pending();
        /* The trap action preserved $?; restore ours. */
        g_last_status = status;
        if (!g_should_exit && g_flow == FLOW_NONE &&
            !(node->nkids == 1 &&
              node->kids[0]->kind != NODE_SIMPLE &&
              !(node->kids[0]->kind == NODE_GROUP &&
                node->kids[0]->subshell)))
            errexit_check(status, stage_ctx);
    }
    return status;
}

/* ------------------------------------------------------------------ */
/* And-or lists and lists                                              */
/* ------------------------------------------------------------------ */

static int exec_andor_foreground(const Node *node, ExecCtx ctx) {
    int status = g_last_status;
    for (int i = 0; i < node->nkids; i++) {
        if (i > 0) {
            ListOp op = node->ops[i - 1];
            if (op == OP_AND && status != 0) continue;
            if (op == OP_OR && status == 0) continue;
            trap_run_pending();
            g_last_status = status;
            if (g_should_exit || g_flow != FLOW_NONE)
                break;
        }
        ExecCtx pctx = ctx;
        if (i < node->nkids - 1)
            pctx.errexit_exempt = 1; /* non-final pipeline */
        status = exec_pipeline_node(node->kids[i], pctx, 0);
        if (g_should_exit || g_flow != FLOW_NONE)
            break;
    }
    return status;
}

static int exec_andor(const Node *node, ExecCtx ctx) {
    if (!node->background)
        return exec_andor_foreground(node, ctx);
    if (node->nkids == 1) {
        /* Background simple pipeline: stage pids register
         * directly with the job table. */
        return exec_pipeline_node(node->kids[0], ctx, 1);
    }
    /* a && b & : one child shell runs the whole list. */
    char *label = node_label(node);
    int jobctl = crush_job_control_enabled();
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("crush: fork");
        free(label);
        g_last_status = 1;
        return 1;
    }
    if (pid == 0) {
        child_reset_signals();
        if (jobctl) setpgid(0, 0);
        trap_reset_for_subshell();
        jobs_clear_for_subshell();
        g_subshell_depth++;
        if (!jobctl) {
            async_ignore_int_quit();
            int nullfd = open("/dev/null", O_RDONLY);
            if (nullfd >= 0 && nullfd != STDIN_FILENO) {
                dup2(nullfd, STDIN_FILENO);
                close(nullfd);
            }
        }
        int status = exec_andor_foreground(node, ctx);
        if (g_flow != FLOW_NONE) status = g_flow_status;
        if (g_should_exit) status = g_exit_code;
        subshell_exit(status);
    }
    if (shell_option_get(OPT_TRACE)) fprintf(stderr, "[trace] fork() -> %d\n", (int)pid);
    pid_t pgid = 0;
    if (jobctl) {
        pgid = pid;
        setpgid(pid, pgid);
    }
    int id = jobs_add_pipeline_ex(&pid, 1, pgid, label, 1, NULL);
    if (g_interactive)
        fprintf(stderr, "[%d] %d\n", id, (int)pid);
    free(label);
    g_last_status = 0;
    return 0;
}

static int exec_list(const Node *node, ExecCtx ctx) {
    int status = g_last_status;
    for (int i = 0; i < node->nkids; i++) {
        trap_run_pending();
        g_last_status = status;
        if (g_should_exit || g_flow != FLOW_NONE)
            break;
        status = exec_node(node->kids[i], ctx);
        g_last_status = status;
        if (g_should_exit || g_flow != FLOW_NONE)
            break;
    }
    return status;
}

/* ------------------------------------------------------------------ */
/* exec_node                                                           */
/* ------------------------------------------------------------------ */

int exec_node(const Node *node, ExecCtx ctx) {
    if (!node) return g_last_status;
    /* set -n / crush -n: commands are read and parsed (syntax
     * errors still report) but not executed. Interactive
     * shells ignore it, as in bash, so it cannot brick a REPL. */
    if (!g_interactive && shell_option_get(OPT_NOEXEC))
        return g_last_status;
    int saved_line = g_current_line;
    int saved_exempt = crush_errexit_exempt;
    if (node->line > 0) g_current_line = node->line + g_line_offset;
    crush_errexit_exempt = ctx.errexit_exempt;
    int status;
    switch (node->kind) {
    case NODE_LIST:
        status = exec_list(node, ctx);
        break;
    case NODE_ANDOR:
        status = exec_andor(node, ctx);
        break;
    case NODE_PIPELINE:
        status = exec_pipeline_node(node, ctx, 0);
        break;
    case NODE_SIMPLE:
        status = exec_simple(node, ctx, 0);
        g_last_status = status;
        break;
    case NODE_IF:
        status = exec_compound_redirs(node, ctx, body_if);
        g_last_status = status;
        break;
    case NODE_WHILE:
        status = exec_compound_redirs(node, ctx, body_while);
        g_last_status = status;
        break;
    case NODE_FOR:
        status = exec_compound_redirs(node, ctx, body_for);
        g_last_status = status;
        break;
    case NODE_CASE:
        status = exec_compound_redirs(node, ctx, body_case);
        g_last_status = status;
        break;
    case NODE_GROUP:
        if (node->subshell)
            status = exec_subshell(node, ctx);
        else
            status = exec_compound_redirs(node, ctx, body_group);
        g_last_status = status;
        break;
    case NODE_FUNCDEF:
        if (shell_option_get(OPT_XTRACE)) {
            StrBuf b = {0};
            sb_printf(&b, "%s()", node->name);
            char *label = sb_steal(&b);
            char *trace_argv[] = {label, NULL};
            xtrace_simple(trace_argv, 1, node->redirs,
                          node->nredirs);
            free(label);
        }
        status = function_define(node->name, node->kids[0],
                                 node->redirs, node->nredirs);
        g_last_status = status;
        break;
    default:
        status = 1;
        break;
    }
    crush_errexit_exempt = saved_exempt;
    g_current_line = saved_line;
    return status;
}

/* ------------------------------------------------------------------ */
/* Whole programs, command substitution, scripts                       */
/* ------------------------------------------------------------------ */

static int run_line_chunk(const char *text) {
    char *work = alias_expand_line(text);
    int ntok = 0;
    Token *toks = lex_program(work, &ntok);
    Node *root = NULL;
    ParseError err;
    memset(&err, 0, sizeof(err));
    if (parse_program(toks, ntok, work, &root, &err) < 0) {
        free_tokens(toks, ntok);
        free(work);
        if (err.line > 1 || g_line_offset > 0)
            fprintf(stderr, "crush: line %d: %s\n",
                    err.line + g_line_offset, err.message);
        else if (err.col > 0)
            fprintf(stderr, "crush: %s (column %d)\n",
                    err.message, err.col);
        else
            fprintf(stderr, "crush: %s\n", err.message);
        g_last_status = CRUSH_EXIT_SYNTAX;
        /* Syntax error kills a non-interactive shell (and a
         * subshell of an interactive one); interactive spares. */
        fatal_special_error(CRUSH_EXIT_SYNTAX);
        return CRUSH_EXIT_SYNTAX;
    }
    free_tokens(toks, ntok);
    ExecCtx ctx;
    ctx.errexit_exempt = crush_errexit_exempt;
    int status = exec_node(root, ctx);
    free_node(root);
    free(work);
    g_last_status = status;
    return status;
}

/* Run a program text one complete command at a time, as a
 * shell reading input line-wise does: an alias defined by an
 * earlier line affects later lines (-c, eval, command
 * substitution), and $LINENO counts physical lines. */
int run_line(const char *text) {
    if (!strchr(text, '\n'))
        return run_line_chunk(text);
    int saved_offset = g_line_offset;
    int status = g_last_status;
    StrBuf program = {0};
    int have = 0;
    int chunk_start = 0;
    int line_no = 0;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (!have)
            chunk_start = line_no;
        sb_putn(&program, p, len);
        if (nl)
            sb_putc(&program, '\n');
        have = 1;
        line_no++;
        p = nl ? nl + 1 : p + len;
        if (lex_program_incomplete(program.buf ? program.buf : ""))
            continue;
        g_line_offset = saved_offset + chunk_start;
        status = run_line_chunk(program.buf ? program.buf : "");
        g_line_offset = saved_offset;
        sb_free(&program);
        have = 0;
        if (g_should_exit || g_flow != FLOW_NONE)
            break;
    }
    if (have && !g_should_exit && g_flow == FLOW_NONE) {
        g_line_offset = saved_offset + chunk_start;
        status = run_line_chunk(program.buf ? program.buf : "");
        g_line_offset = saved_offset;
    }
    sb_free(&program);
    return status;
}

int exec_capture(const char *text, char **out) {
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) < 0) {
        *out = xstrdup("");
        return 1;
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        *out = xstrdup("");
        return 1;
    }
    if (pid == 0) {
        child_reset_signals();
        trap_reset_for_subshell();
            jobs_clear_for_subshell();
        g_subshell_depth++;
        close(pipefd[0]);
        if (pipefd[1] != STDOUT_FILENO) {
            dup2(pipefd[1], STDOUT_FILENO);
            close(pipefd[1]);
        } else {
            fcntl(pipefd[1], F_SETFD, 0);
        }
        int status = run_line(text);
        if (g_flow != FLOW_NONE) status = g_flow_status;
        if (g_should_exit) status = g_exit_code;
        subshell_exit(status);
    }
    close(pipefd[1]);
    StrBuf b = {0};
    char buf[4096];
    for (;;) {
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        sb_putn(&b, buf, (size_t)n);
    }
    close(pipefd[0]);
    int status = crush_wait_pid(pid, NULL);
    /* Strip trailing newlines only. */
    while (b.len > 0 && b.buf[b.len - 1] == '\n')
        b.buf[--b.len] = '\0';
    *out = sb_steal(&b);
    return status;
}

/* Execute programs from a stream, accumulating physical lines
 * until lex_line_incomplete() says each program is complete,
 * then running it before reading further -- so output
 * interleaves and a script may read its own stdin. */
/* Read one physical line. When the stream is stdin, read
 * byte-wise from fd 0 so no input is buffered away from
 * commands the script runs (`read` must see the next line).
 * Returns a malloc'd line including the newline, or NULL. */
static char *read_script_line(FILE *f) {
    if (fileno(f) != STDIN_FILENO) {
        char *line = NULL;
        size_t cap = 0;
        if (getline(&line, &cap, f) < 0) {
            free(line);
            return NULL;
        }
        return line;
    }
    StrBuf sb = {0};
    for (;;) {
        char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n < 0) {
            if (errno == EINTR && !g_terminate_sig)
                continue;
            break;
        }
        if (n == 0)
            break;
        sb_putc(&sb, c);
        if (c == '\n')
            break;
    }
    if (sb.len == 0) {
        sb_free(&sb);
        return NULL;
    }
    return sb_steal(&sb);
}

static int run_script_stream_inner(FILE *f, int sourced) {
    StrBuf program = {0};
    int have = 0;
    int status = 0;
    int ran_any = 0;
    int line_no = 0;
    int chunk_start = 0;
    int saved_offset = g_line_offset;
    char *line;
    (void)sourced;

    while ((line = read_script_line(f)) != NULL) {
        size_t len = strlen(line);
        if (shell_option_get(OPT_VERBOSE)) {
            fputs(line, stderr);
            if (len == 0 || line[len - 1] != '\n')
                fputc('\n', stderr);
            fflush(stderr);
        }
        while (len > 0 &&
               (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (!have)
            chunk_start = line_no;
        if (have)
            sb_putc(&program, '\n');
        sb_puts(&program, line);
        free(line);
        have = 1;
        line_no++;
        if (lex_program_incomplete(program.buf ? program.buf : ""))
            continue;
        g_line_offset = chunk_start;
        status = run_line(program.buf ? program.buf : "");
        g_line_offset = saved_offset;
        ran_any = 1;
        sb_free(&program);
        have = 0;
        if (g_should_exit)
            break;
        if (g_flow == FLOW_RETURN) {
            if (sourced) {
                status = g_flow_status;
                flow_clear();
            }
            break;
        }
        if (g_flow != FLOW_NONE)
            break;
    }
    if (have && !g_should_exit && g_flow == FLOW_NONE) {
        g_line_offset = chunk_start;
        status = run_line(program.buf ? program.buf : "");
        g_line_offset = saved_offset;
        ran_any = 1;
        if (g_flow == FLOW_RETURN && sourced) {
            status = g_flow_status;
            flow_clear();
        }
    }
    sb_free(&program);
    g_line_offset = saved_offset;
    /* An empty (or comment-only) script succeeds, even when
     * sourced after a failing command. */
    if (!ran_any)
        return 0;
    return status;
}

int run_script_stream_ex(FILE *f, int sourced) {
    if (crush_in_script >= 32) {
        fprintf(stderr, "crush: script nesting too deep "
                        "(source cycle?)\n");
        return 1;
    }
    crush_in_script++;
    if (sourced) crush_source_depth++;
    int status = run_script_stream_inner(f, sourced);
    if (sourced) crush_source_depth--;
    crush_in_script--;
    return status;
}

int run_script_stream(FILE *f) {
    return run_script_stream_ex(f, 0);
}

int run_script_file_ex(const char *path, int sourced) {
    /* "e" = O_CLOEXEC: commands the script runs must not
     * inherit the script's own descriptor. */
    FILE *f = fopen(path, "re");
    if (!f) {
        fprintf(stderr, "crush: %s: %s\n", path, strerror(errno));
        if (sourced)
            return 1;
        return errno == EACCES ? CRUSH_EXIT_NOT_EXECUTABLE
                               : CRUSH_EXIT_NOT_FOUND;
    }
    int status = run_script_stream_ex(f, sourced);
    fclose(f);
    return status;
}

int run_script_file(const char *path) {
    return run_script_file_ex(path, 0);
}
