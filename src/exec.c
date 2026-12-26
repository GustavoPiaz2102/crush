#include "crush.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <dirent.h>
#include <sys/stat.h>

/* `set pipefail on|off` (builtins.c): when on, a pipeline's status
 * is the last stage that failed instead of the last stage. */
int g_pipefail = 0;

/* >0 while a script file (or stdin script) is executing, so the
 * ls builtin can delegate to the system ls in scripts even when
 * stdout is a terminal: scripts see plain, stable output. */
int crush_in_script = 0;

/* Defined in builtins.c: the shared directory-change path. */
int crush_change_dir(const char *verb, const char *dir, int print_dir);

/* ------------------------------------------------------------------ */
/* Did-you-mean for command-not-found                                  */
/* ------------------------------------------------------------------ */

static int edit_distance(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > 64 || lb > 64) return 99;
    /* Damerau-Levenshtein (optimal string alignment): a swapped
     * pair (gti -> git) costs 1, not 2. */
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

/* Closest builtin/alias/$PATH executable within edit distance 2
 * (ties: shortest distance, then alphabetical), or NULL. */
static char *did_you_mean(const char *name) {
    char *best = NULL;
    int best_dist = 99;
    for (int i = 0; builtin_names[i]; i++)
        consider_candidate(name, builtin_names[i], &best, &best_dist);
    for (Alias *a = g_aliases; a; a = a->next)
        consider_candidate(name, a->name, &best, &best_dist);
    const char *path = getenv("PATH");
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
                    /* Cheap length filter before stat. */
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
/* Redirections                                                        */
/*                                                                     */
/* Applied strictly in source order (the parser's ordered Redir       */
/* list), so `cmd >f 2>&1` merges stderr into f while                */
/* `cmd 2>&1 >f` keeps stderr on the original stdout, and an         */
/* overridden target (`>a >b`) still creates a. The first failing    */
/* redirection stops the rest, as in POSIX shells.                    */
/* ------------------------------------------------------------------ */

static int open_redirect(const Redir *r) {
    char *f = expand_one(r->file);
    if (!*f) {
        fprintf(stderr, "crush: %s: ambiguous redirect\n", r->file);
        free(f);
        return -1;
    }
    int flags = r->input ? O_RDONLY
                         : O_WRONLY | O_CREAT |
                               (r->append ? O_APPEND : O_TRUNC);
    int fd = open(f, flags, 0644);
    if (fd < 0) {
        fprintf(stderr, "crush: %s: %s\n", f, strerror(errno));
        free(f);
        return -1;
    }
    if (g_trace)
        fprintf(stderr, "[trace] dup2(%d, %d) %d%s %s\n", fd, r->fd,
                r->fd, r->input ? "<" : r->append ? ">>" : ">", f);
    free(f);
    /* When a standard fd was closed, open() lands directly on the
     * target: dup2 would be a no-op and close() would undo it. */
    if (fd != r->fd) {
        if (dup2(fd, r->fd) < 0) {
            fprintf(stderr, "crush: dup2(%d, %d): %s\n", fd, r->fd,
                    strerror(errno));
            close(fd);
            return -1;
        }
        close(fd);
    }
    return 0;
}

int apply_redirects(const Command *cmd) {
    for (int i = 0; i < cmd->nredirs; i++) {
        const Redir *r = &cmd->redirs[i];
        switch (r->kind) {
        case REDIR_FILE:
            if (open_redirect(r) < 0)
                return -1;
            break;
        case REDIR_DUP:
            if (g_trace)
                fprintf(stderr, "[trace] dup2(%d, %d) %d>&%d\n",
                        r->from_fd, r->fd, r->fd, r->from_fd);
            if (r->from_fd != r->fd && dup2(r->from_fd, r->fd) < 0) {
                fprintf(stderr, "crush: %d>&%d: %s\n", r->fd, r->from_fd,
                        strerror(errno));
                return -1;
            }
            break;
        case REDIR_CLOSE:
            if (g_trace)
                fprintf(stderr, "[trace] close(%d) %d>&-\n", r->fd, r->fd);
            close(r->fd);
            break;
        }
    }
    return 0;
}

static int has_redirects(const Command *c) {
    return c->nredirs > 0;
}

/*
 * Save/restore every fd a command's redirections touch, for running
 * a lone builtin (or a redirect-only command) in the shell process.
 * Saved copies live at fds >= 10 (F_DUPFD_CLOEXEC): plain dup()
 * would land on a closed standard fd and corrupt the restore, and
 * CLOEXEC keeps the copies out of any child the builtin spawns.
 */
typedef struct {
    int fd;     /* descriptor being saved */
    int saved;  /* copy at >= 10, or -1 when fd was closed */
} SavedFd;

static SavedFd *save_redir_fds(const Command *cmd, int *out_n) {
    SavedFd *list = NULL;
    int n = 0, cap = 0;
    /* Saved copies must not land on a descriptor that is itself a
     * redirection target yet to be saved. */
    int min_saved = 10;
    for (int i = 0; i < cmd->nredirs; i++)
        if (cmd->redirs[i].fd >= min_saved)
            min_saved = cmd->redirs[i].fd + 1;
    for (int i = 0; i < cmd->nredirs; i++) {
        int fd = cmd->redirs[i].fd;
        int seen = 0;
        for (int k = 0; k < n; k++)
            if (list[k].fd == fd)
                seen = 1;
        if (seen)
            continue;
        if (n + 1 > cap) {
            cap = cap ? cap * 2 : 4;
            list = xrealloc(list, sizeof(SavedFd) * (size_t)cap);
        }
        list[n].fd = fd;
        list[n].saved = fcntl(fd, F_DUPFD_CLOEXEC, min_saved);
        n++;
    }
    *out_n = n;
    return list;
}

static void restore_redir_fds(SavedFd *list, int n) {
    for (int i = 0; i < n; i++) {
        if (list[i].saved >= 0) {
            dup2(list[i].saved, list[i].fd);
            close(list[i].saved);
        } else {
            close(list[i].fd); /* was closed before: close it again */
        }
    }
    free(list);
}

/* ------------------------------------------------------------------ */
/* Assignments: VAR=value [VAR=value ...] [command ...]                */
/*                                                                     */
/* Values are expanded left to right, each seeing the previous       */
/* assignments (bash semantics), but command words and redirection   */
/* targets expand against the environment as it was before the       */
/* assignments. So preparation expands argv first, then expands      */
/* assignment values with temporary setenv()s, then restores the     */
/* environment; the caller re-applies the assignments where they     */
/* belong (persistently, around a builtin, or in the child).         */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name;
    char *value;
    char *old;      /* previous value, when had_old */
    int had_old;
} Assign;

typedef struct {
    StrVec argv;    /* expanded command words (assignments removed) */
    Assign *assigns;
    int nassigns;
    int cap;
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

static void apply_assign_env(const Prepared *pr) {
    for (int i = 0; i < pr->nassigns; i++)
        setenv(pr->assigns[i].name, pr->assigns[i].value, 1);
}

static void restore_assign_env(const Prepared *pr) {
    for (int i = pr->nassigns - 1; i >= 0; i--) {
        if (pr->assigns[i].had_old)
            setenv(pr->assigns[i].name, pr->assigns[i].old, 1);
        else
            unsetenv(pr->assigns[i].name);
    }
}

static void prepare_command(const Command *cmd, Prepared *pr) {
    memset(pr, 0, sizeof(*pr));
    int first = 0;
    while (first < cmd->argc && assignment_name_len(cmd->argv[first]) > 0)
        first++;
    expand_words(cmd->argv + first, cmd->argc - first, &pr->argv);

    for (int i = 0; i < first; i++) {
        int nlen = assignment_name_len(cmd->argv[i]);
        if (pr->nassigns + 1 > pr->cap) {
            pr->cap = pr->cap ? pr->cap * 2 : 4;
            pr->assigns = xrealloc(pr->assigns,
                                   sizeof(Assign) * (size_t)pr->cap);
        }
        Assign *a = &pr->assigns[pr->nassigns++];
        a->name = xstrndup(cmd->argv[i], (size_t)nlen);
        a->value = expand_value(cmd->argv[i] + nlen + 1);
        const char *old = getenv(a->name);
        a->had_old = old != NULL;
        a->old = old ? xstrdup(old) : NULL;
        setenv(a->name, a->value, 1);   /* visible to the next value */
    }
    restore_assign_env(pr);
}

static void free_prepared(Prepared *prep, int n) {
    for (int i = 0; i < n; i++) {
        sv_free(&prep[i].argv);
        for (int k = 0; k < prep[i].nassigns; k++) {
            free(prep[i].assigns[k].name);
            free(prep[i].assigns[k].value);
            free(prep[i].assigns[k].old);
        }
        free(prep[i].assigns);
    }
    free(prep);
}

/* Reconstruct the pipeline's own text for the job table, so a
 * background job is labelled with its pipeline, not the whole line
 * it happened to share with `;` neighbours. Raw words keep their
 * original quoting. */
static char *pipeline_label(Pipeline *p, const char *fallback) {
    StrBuf b = {0};
    for (int i = 0; i < p->n; i++) {
        Command *c = &p->cmds[i];
        if (i) sb_puts(&b, " | ");
        for (int k = 0; k < c->argc; k++) {
            if (k) sb_putc(&b, ' ');
            sb_puts(&b, c->argv[k]);
        }
        for (int k = 0; k < c->nredirs; k++) {
            const Redir *r = &c->redirs[k];
            if (r->kind == REDIR_FILE)
                sb_printf(&b, " %d%s %s", r->fd,
                          r->input ? "<" : r->append ? ">>" : ">",
                          r->file);
            else if (r->kind == REDIR_DUP)
                sb_printf(&b, " %d>&%d", r->fd, r->from_fd);
            else
                sb_printf(&b, " %d>&-", r->fd);
        }
    }
    if (b.len == 0) {
        sb_free(&b);
        return xstrdup(fallback ? fallback : "");
    }
    return sb_steal(&b);
}

/* ------------------------------------------------------------------ */
/* Pipeline execution                                                  */
/* ------------------------------------------------------------------ */

static void child_reset_signals(void) {
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    /* SIGPIPE/SIGALRM may be ignored in the parent environment;
     * pipelines and the timeout prefix need the defaults. */
    signal(SIGPIPE, SIG_DFL);
    signal(SIGALRM, SIG_DFL);
    signal(SIGWINCH, SIG_DFL); /* the editor's handler is ours alone */
    /* The interactive shell handles SIGTERM/SIGHUP itself (save
     * history, then exit); children must get the defaults, or a
     * TERM aimed at them would run the shell's handler in the
     * child and be swallowed. */
    signal(SIGTERM, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
}

int exec_pipeline(Pipeline *p, const char *cmdline) {
    if (p->n == 0) return g_last_status;

    Prepared *prep = xmalloc(sizeof(Prepared) * (size_t)p->n);
    for (int i = 0; i < p->n; i++) prepare_command(&p->cmds[i], &prep[i]);

    /* Lone foreground command that must run in the shell process:
     * assignments only (persist), redirect-only, or a builtin —
     * with redirections applied under save/restore of the touched
     * fds so `cd /tmp >log` still changes the shell's directory. */
    if (p->n == 1 && !p->background) {
        Command *c = &p->cmds[0];
        Prepared *pr = &prep[0];
        if (pr->argv.len == 0) {
            int rc = 0;
            if (has_redirects(c)) {
                int nsaved = 0;
                fflush(NULL);
                SavedFd *saved = save_redir_fds(c, &nsaved);
                if (apply_redirects(c) < 0) rc = 1;
                fflush(NULL);
                restore_redir_fds(saved, nsaved);
            }
            apply_assign_env(pr);   /* persists even if redirect failed */
            free_prepared(prep, p->n);
            return rc;
        }
        /* Autocd: a lone path-like word naming an existing
         * directory changes into it. A bare name that is also a
         * command always runs the command (it is not path-like),
         * and redirections/pipelines/background never autocd. */
        if (pr->argv.len == 1 && pr->nassigns == 0 &&
            !has_redirects(c) && c->argc == 1) {
            const char *raw = c->argv[0];
            int path_like = strncmp(raw, "./", 2) == 0 ||
                            strncmp(raw, "../", 3) == 0 ||
                            raw[0] == '/' || raw[0] == '~' ||
                            strcmp(raw, "..") == 0 ||
                            strcmp(raw, "...") == 0;
            if (path_like && !is_builtin(pr->argv.items[0])) {
                const char *target = strcmp(raw, "...") == 0
                                         ? "../.."
                                         : pr->argv.items[0];
                struct stat st;
                if (stat(target, &st) == 0 && S_ISDIR(st.st_mode)) {
                    int rc = crush_change_dir("cd", target, 0);
                    free_prepared(prep, p->n);
                    return rc;
                }
            }
        }
        if (is_builtin(pr->argv.items[0])) {
            int rc;
            int nsaved = 0;
            SavedFd *saved = NULL;
            int redir = has_redirects(c);
            fflush(NULL);
            if (redir) saved = save_redir_fds(c, &nsaved);
            if (redir && apply_redirects(c) < 0) {
                rc = 1;
            } else {
                apply_assign_env(pr);
                rc = run_builtin(pr->argv.items, pr->argv.len);
                /* A builtin whose output could not be written
                 * (echo > /dev/full) has not succeeded. */
                if (fflush(NULL) != 0 && rc == 0)
                    rc = 1;
                restore_assign_env(pr);
            }
            if (redir) restore_redir_fds(saved, nsaved);
            free_prepared(prep, p->n);
            return rc;
        }
    }

    char *label = pipeline_label(p, cmdline);
    int jobctl = crush_job_control_enabled();
    pid_t *pids = xmalloc(sizeof(pid_t) * (size_t)p->n);
    int npids = 0;
    pid_t pgid = 0;
    int prev_read = -1;
    int spawn_failed = 0;

    fflush(NULL);   /* no duplicated stdio buffers in children */
    for (int i = 0; i < p->n; i++) {
        int pipefd[2] = { -1, -1 };
        if (i < p->n - 1) {
            /* CLOEXEC: stages must not inherit each other's pipe
             * ends across exec (dup2 to 0/1 clears it there). */
            if (pipe2(pipefd, O_CLOEXEC) < 0) {
                perror("crush: pipe");
                spawn_failed = 1;
                break;
            }
            if (g_trace)
                fprintf(stderr, "[trace] pipe() -> [%d, %d]\n",
                        pipefd[0], pipefd[1]);
        }
        pid_t pid = fork();
        if (pid < 0) {
            perror("crush: fork");
            if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
            spawn_failed = 1;
            break;
        }
        if (pid == 0) {
            /* ---- child ---- */
            child_reset_signals();
            if (jobctl) setpgid(0, pgid);   /* pgid 0: new group */
            /* Close the read end we do not use first: with a
             * standard fd closed it may sit on 0 or 1, and closing
             * it after wiring would undo the wiring. */
            if (pipefd[0] != -1) close(pipefd[0]);
            if (prev_read != -1) {
                if (g_trace)
                    fprintf(stderr, "[trace] dup2(%d, 0) pipe\n",
                            prev_read);
                if (prev_read == STDIN_FILENO)
                    fcntl(prev_read, F_SETFD, 0); /* drop CLOEXEC */
                else {
                    dup2(prev_read, STDIN_FILENO);
                    close(prev_read);
                }
            }
            if (pipefd[1] != -1) {
                if (g_trace)
                    fprintf(stderr, "[trace] dup2(%d, 1) pipe\n",
                            pipefd[1]);
                if (pipefd[1] == STDOUT_FILENO)
                    fcntl(pipefd[1], F_SETFD, 0); /* drop CLOEXEC */
                else {
                    dup2(pipefd[1], STDOUT_FILENO);
                    close(pipefd[1]);
                }
            }
            if (apply_redirects(&p->cmds[i]) < 0) _exit(1);
            apply_assign_env(&prep[i]);
            if (prep[i].argv.len == 0) _exit(0);

            char **argv = prep[i].argv.items;
            int argc = prep[i].argv.len;

            /* timeout N[s] cmd... prefix */
            if (strcmp(argv[0], "timeout") == 0) {
                if (argc < 3) {
                    fprintf(stderr, "usage: timeout N cmd...\n");
                    _exit(1);
                }
                char *end = NULL;
                long secs = strtol(argv[1], &end, 10);
                if (end == argv[1] || secs < 0 ||
                    (*end != '\0' && strcmp(end, "s") != 0)) {
                    fprintf(stderr,
                            "crush: timeout: invalid duration '%s'\n",
                            argv[1]);
                    _exit(1);
                }
                if (secs > 0)
                    alarm(secs > 86400 ? 86400u : (unsigned)secs);
                argv += 2;
                argc -= 2;
            }
            if (is_builtin(argv[0])) {
                int rc = run_builtin(argv, argc);
                if (fflush(NULL) != 0 && rc == 0)
                    rc = 1; /* output could not be written */
                _exit(rc);
            }
            if (g_trace)
                fprintf(stderr, "[trace] execvp(\"%s\")\n", argv[0]);
            execvp(argv[0], argv);
            int e = errno;
            if (e == ENOENT && !strchr(argv[0], '/')) {
                char *suggestion = did_you_mean(argv[0]);
                if (suggestion) {
                    fprintf(stderr,
                            "crush: %s: command not found \u2014 did "
                            "you mean '%s'?\n",
                            argv[0], suggestion);
                    free(suggestion);
                } else {
                    fprintf(stderr, "crush: %s: command not found\n",
                            argv[0]);
                }
            } else {
                fprintf(stderr, "crush: %s: %s\n", argv[0],
                        e == ENOENT ? "command not found"
                                    : strerror(e));
            }
            _exit(e == ENOENT ? CRUSH_EXIT_NOT_FOUND
                              : CRUSH_EXIT_NOT_EXECUTABLE);
        }
        /* ---- parent ---- */
        if (g_trace) fprintf(stderr, "[trace] fork() -> %d\n", (int)pid);
        pids[npids++] = pid;
        if (jobctl) {
            if (npids == 1) pgid = pid;
            setpgid(pid, pgid);   /* race with child's own setpgid is ok */
            if (g_trace)
                fprintf(stderr, "[trace] setpgid(%d, %d)\n",
                        (int)pid, (int)pgid);
        }
        if (prev_read != -1) close(prev_read);
        if (pipefd[1] != -1) close(pipefd[1]);
        prev_read = pipefd[0];
    }
    if (prev_read != -1) close(prev_read);

    int rc;
    if (spawn_failed) {
        /* Do not leave half a pipeline running (or stopped and
         * untracked): kill what was spawned and wait for it all. */
        for (int i = 0; i < npids; i++) {
            kill(pids[i], SIGKILL);
            kill(pids[i], SIGCONT);
        }
        for (int i = 0; i < npids; i++) {
            int ss = 0;
            do {
                ss = 0;
                crush_wait_pid_raw(pids[i], NULL, &ss);
                if (ss) { /* stopped despite SIGKILL+SIGCONT: retry */
                    kill(pids[i], SIGKILL);
                    kill(pids[i], SIGCONT);
                }
            } while (ss);
        }
        rc = 1;
    } else if (p->background) {
        int id = jobs_add_pipeline_ex(pids, npids, pgid, label, 1, NULL);
        printf("[%d] %d\n", id, (int)pids[npids - 1]);
        fflush(stdout);
        rc = 0;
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
        if (g_pipefail && !any_stopped)
            last_status = pipefail_status;
        if (jobctl) crush_terminal_reclaim();
        if (any_stopped) {
            /* Ctrl-Z (or SIGSTOP): the pipeline becomes a stopped
             * job instead of hanging the shell. */
            int id = jobs_add_pipeline_ex(pids, npids, pgid, label, 0,
                                          raws);
            Job *job = jobs_find(id);
            if (job) jobs_notify_stopped(job);
            rc = 128 + (stop_sig ? stop_sig : SIGTSTP);
        } else {
            rc = last_status;
        }
        free(raws);
    }

    free(label);
    free(pids);
    free_prepared(prep, p->n);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Whole lines and script files                                        */
/* ------------------------------------------------------------------ */

static int run_one_line(const char *line) {
    int bad = lex_line_incomplete(line);
    if (bad) {
        char c = line[bad - 1];
        if (c == '\'' || c == '"')
            fprintf(stderr,
                    "crush: syntax error at column %d: unterminated quote\n",
                    bad);
        else if (c == '\\')
            fprintf(stderr,
                    "crush: syntax error at column %d: trailing backslash\n",
                    bad);
        else
            fprintf(stderr,
                    "crush: syntax error at column %d: incomplete command "
                    "(operator needs a right-hand side)\n", bad);
        g_last_status = CRUSH_EXIT_SYNTAX;
        return CRUSH_EXIT_SYNTAX;
    }

    char *work = alias_expand_line(line);
    int ntok = 0;
    Token *toks = lex_line(work, &ntok);
    List list;
    if (parse_list(toks, ntok, &list) < 0) {
        free_list(&list);      /* partial tree, per parser.h contract */
        free_tokens(toks, ntok);
        free(work);
        g_last_status = CRUSH_EXIT_SYNTAX;
        return CRUSH_EXIT_SYNTAX;
    }
    free_tokens(toks, ntok);

    int rc = g_last_status;
    for (int i = 0; i < list.n; i++) {
        if (i > 0) {
            if (list.ops[i - 1] == OP_AND && rc != 0) continue;
            if (list.ops[i - 1] == OP_OR && rc == 0) continue;
        }
        rc = exec_pipeline(&list.pipes[i], work);
        g_last_status = rc;
        if (g_should_exit) break;
    }
    free_list(&list);
    free(work);
    return rc;
}

int run_line(const char *line) {
    if (!strchr(line, '\n')) return run_one_line(line);

    /* Embedded newlines (a multi-line -c string): run each logical
     * line in turn. Newlines inside quotes stay in the segment, and
     * a backslash-newline does not split. */
    int rc = g_last_status;
    const char *seg = line;
    char quote = 0;
    for (const char *p = line; ; p++) {
        char c = *p;
        if (quote) {
            if (quote == '"' && c == '\\' && p[1]) { p++; continue; }
            if (c == quote) quote = 0;
            if (c == '\0') break;
            continue;
        }
        if (c == '\'' || c == '"') { quote = c; continue; }
        if (c == '\\' && p[1]) { p++; continue; }
        if (c == '\n') {
            /* Do not split after a pending operator: "false &&\n
             * echo x" is one logical line, not two. */
            char *so_far = xstrndup(seg, (size_t)(p - seg));
            int incomplete = lex_line_incomplete(so_far);
            free(so_far);
            if (incomplete) continue;
        }
        if (c == '\n' || c == '\0') {
            char *segment = xstrndup(seg, (size_t)(p - seg));
            rc = run_one_line(segment);
            free(segment);
            if (g_should_exit || c == '\0') break;
            seg = p + 1;
        }
    }
    return rc;
}

static int run_script_stream_inner(FILE *f) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    StrBuf logical = {0};
    int have = 0;
    int rc = g_last_status;

    while ((len = getline(&line, &cap, f)) > 0) {
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (!have) {
            sb_puts(&logical, line);
            have = 1;
        } else if (logical.len > 0 &&
                   logical.buf[logical.len - 1] == '\\' &&
                   lex_line_incomplete(logical.buf) == (int)logical.len) {
            logical.buf[--logical.len] = '\0';   /* line continuation */
            sb_puts(&logical, line);
        } else {
            sb_putc(&logical, '\n');
            sb_puts(&logical, line);
        }
        if (lex_line_incomplete(logical.buf)) continue;
        rc = run_line(logical.buf);
        sb_free(&logical);
        have = 0;
        if (g_should_exit) break;
    }
    if (have) {
        /* Incomplete at EOF: run_line reports the syntax error. */
        rc = run_line(logical.buf);
        sb_free(&logical);
    }
    free(line);
    return rc;
}

int run_script_stream(FILE *f) {
    /* A script that sources itself (directly or in a cycle) must
     * fail with a message, not recurse until the stack gives out.
     * crush_in_script doubles as the nesting depth. */
    if (crush_in_script >= 32) {
        fprintf(stderr, "crush: script nesting too deep "
                        "(source cycle?)\n");
        return 1;
    }
    crush_in_script++;
    int rc = run_script_stream_inner(f);
    crush_in_script--;
    return rc;
}

int run_script_file(const char *path) {
    /* "e" = O_CLOEXEC: commands the script runs must not inherit
     * the script's own descriptor. */
    FILE *f = fopen(path, "re");
    if (!f) {
        fprintf(stderr, "crush: %s: %s\n", path, strerror(errno));
        return 1;
    }
    int rc = run_script_stream(f);
    fclose(f);
    return rc;
}
