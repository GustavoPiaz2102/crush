#include "crush.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

/*
 * jobs.c is the ONLY caller of waitpid() in the shell (idea A1).
 * Every child state change — foreground, background, stopped,
 * continued — is recorded here, in a per-pid cache plus per-job
 * metadata, so jobs_reap() can never steal a status that the
 * foreground waiter or `fg` is blocked on, and no wait status is
 * ever read uninitialised. Foreground waits block in
 * crush_wait_pid(), which records unrelated children's deaths into
 * the cache while it waits for its own pid.
 *
 * The public Job struct (jobs.h) only carries id/pid/cmdline/done/
 * status, so everything job control needs — all pipeline pids,
 * pgid, Running/Stopped state, start time, killing signal — lives
 * in a parallel JobMeta array kept in lockstep with g_jobs.
 *
 * The full interface is declared in jobs.h.
 *
 * g_last_status and g_trace are owned by main.c (crush.h); they are
 * deliberately NOT defined here.
 */

__attribute__((weak)) pid_t g_last_bg_pid = 0;

Job *g_jobs = NULL;
int g_njobs = 0;
volatile sig_atomic_t g_child_died = 0;

static int jobs_cap = 0;
static int next_id = 1;

enum PidState { PS_RUNNING = 0, PS_STOPPED = 1, PS_DONE = 2 };

typedef struct {
    pid_t pgid;          /* process group, 0 when no job control */
    pid_t *pids;         /* every stage of the pipeline */
    int npids;
    int *pid_state;      /* enum PidState per pid */
    int *pid_raw;        /* raw wait status per pid */
    int stopped;         /* all stages done-or-stopped, some stopped */
    int stop_sig;        /* signal that stopped it */
    int stop_reported;   /* stopped notice already printed */
    int reported;        /* death report already printed */
    int signal;          /* last stage killed by this signal, or 0 */
    double start;        /* monotonic seconds at registration */
    double duration;     /* seconds until done, valid when done */
} JobMeta;

static JobMeta *g_meta = NULL;   /* parallel to g_jobs */

/* Cache of child state changes not (or not yet) tied to a job:
 * foreground stages, and the record crush_wait_pid() consults. */
typedef struct {
    pid_t pid;
    int state;           /* enum PidState */
    int raw_status;
} ChildRec;

static ChildRec *g_cache = NULL;
static int g_ncache = 0;
static int cache_cap = 0;

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ */
/* Signal names                                                        */
/* ------------------------------------------------------------------ */

static const struct { int sig; const char *name; } sig_names[] = {
    { SIGHUP, "HUP" },   { SIGINT, "INT" },   { SIGQUIT, "QUIT" },
    { SIGILL, "ILL" },   { SIGTRAP, "TRAP" }, { SIGABRT, "ABRT" },
    { SIGBUS, "BUS" },   { SIGFPE, "FPE" },   { SIGKILL, "KILL" },
    { SIGUSR1, "USR1" }, { SIGSEGV, "SEGV" }, { SIGUSR2, "USR2" },
    { SIGPIPE, "PIPE" }, { SIGALRM, "ALRM" }, { SIGTERM, "TERM" },
    { SIGCHLD, "CHLD" }, { SIGCONT, "CONT" }, { SIGSTOP, "STOP" },
    { SIGTSTP, "TSTP" }, { SIGTTIN, "TTIN" }, { SIGTTOU, "TTOU" },
    { SIGURG, "URG" },   { SIGXCPU, "XCPU" }, { SIGXFSZ, "XFSZ" },
    { SIGVTALRM, "VTALRM" }, { SIGPROF, "PROF" },
    { SIGWINCH, "WINCH" }, { SIGIO, "IO" },  { SIGPWR, "PWR" },
    { SIGSYS, "SYS" },
#ifdef SIGSTKFLT
    { SIGSTKFLT, "STKFLT" },
#endif
    { SIGIO, "POLL" }, { SIGIO, "LOST" },
    { SIGABRT, "IOT" }, { SIGCHLD, "CLD" },
    { 0, NULL }
};

const char *crush_signal_name(int sig) {
    static char buf[16];
    for (int i = 0; sig_names[i].name; i++)
        if (sig_names[i].sig == sig) {
            snprintf(buf, sizeof(buf), "SIG%s", sig_names[i].name);
            return buf;
        }
    snprintf(buf, sizeof(buf), "SIG%d", sig);
    return buf;
}

const char *crush_signal_name_bare(int sig) {
    static char buf[16];
    for (int i = 0; sig_names[i].name; i++)
        if (sig_names[i].sig == sig)
            return sig_names[i].name;
    snprintf(buf, sizeof(buf), "%d", sig);
    return buf;
}

int crush_signal_number(const char *name) {
    if (!name || !*name) return -1;
    if (name[0] >= '0' && name[0] <= '9') {
        char *end = NULL;
        long v = strtol(name, &end, 10);
        return (*end == '\0' && v >= 0 && v < 65) ? (int)v : -1;
    }
    if (str_starts_with(name, "SIG")) name += 3;
    for (int i = 0; sig_names[i].name; i++)
        if (strcmp(name, sig_names[i].name) == 0) return sig_names[i].sig;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Terminal / job control plumbing                                     */
/* ------------------------------------------------------------------ */

static pid_t shell_pgid = 0;

/* Job control needs a controlling terminal, not necessarily
 * a tty on stdin: `sh -m` reading a script from a file still
 * puts jobs in their own process groups. Find a fd for the
 * terminal: stdin/stderr/stdout when they are ttys, else
 * /dev/tty. Cached; -1 when there is no terminal. */
static int job_control_tty_fd(void) {
    static int fd = -2;
    if (fd != -2)
        return fd;
    fd = -1;
    const int candidates[] = { STDIN_FILENO, STDERR_FILENO,
                               STDOUT_FILENO };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]);
         i++) {
        if (isatty(candidates[i]) &&
            tcgetpgrp(candidates[i]) >= 0) {
            fd = candidates[i];
            return fd;
        }
    }
    int opened = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (opened >= 0 && tcgetpgrp(opened) >= 0)
        fd = opened;
    else if (opened >= 0)
        close(opened);
    return fd;
}

int crush_job_control_enabled(void) {
    return shell_option_get(OPT_MONITOR) &&
           job_control_tty_fd() >= 0;
}

void crush_terminal_give(pid_t pgid) {
    if (!crush_job_control_enabled() || pgid <= 0) return;
    if (!shell_pgid) shell_pgid = getpgrp();
    if (shell_option_get(OPT_TRACE)) fprintf(stderr, "[trace] tcsetpgrp(0, %d)\n", (int)pgid);
    /* tcsetpgrp from a background group raises SIGTTOU; the shell
     * must survive reclaiming its own terminal. */
    void (*old)(int) = signal(SIGTTOU, SIG_IGN);
    tcsetpgrp(job_control_tty_fd(), pgid);
    signal(SIGTTOU, old);
}

void crush_terminal_reclaim(void) {
    crush_terminal_give(shell_pgid ? shell_pgid : getpgrp());
}

/* ------------------------------------------------------------------ */
/* Status cache + recording                                            */
/* ------------------------------------------------------------------ */

static ChildRec *cache_find(pid_t pid) {
    for (int i = 0; i < g_ncache; i++)
        if (g_cache[i].pid == pid) return &g_cache[i];
    return NULL;
}

static void cache_put(pid_t pid, int state, int raw_status) {
    ChildRec *r = cache_find(pid);
    if (!r) {
        if (g_ncache + 1 > cache_cap) {
            cache_cap = cache_cap ? cache_cap * 2 : 16;
            g_cache = xrealloc(g_cache, sizeof(ChildRec) * (size_t)cache_cap);
        }
        r = &g_cache[g_ncache++];
        r->pid = pid;
    }
    r->state = state;
    r->raw_status = raw_status;
}

static void cache_remove(pid_t pid) {
    for (int i = 0; i < g_ncache; i++) {
        if (g_cache[i].pid == pid) {
            g_cache[i] = g_cache[--g_ncache];
            return;
        }
    }
}

static void job_recompute(int idx) {
    Job *job = &g_jobs[idx];
    JobMeta *m = &g_meta[idx];
    int all_done = 1, any_running = 0, any_stopped = 0;
    int last_stop_sig = 0;
    for (int i = 0; i < m->npids; i++) {
        if (m->pid_state[i] == PS_RUNNING) { all_done = 0; any_running = 1; }
        if (m->pid_state[i] == PS_STOPPED) {
            all_done = 0;
            any_stopped = 1;
            if (WIFSTOPPED(m->pid_raw[i]))
                last_stop_sig = WSTOPSIG(m->pid_raw[i]);
        }
    }
    if (all_done && !job->done) {
        int raw = m->npids ? m->pid_raw[m->npids - 1] : 0;
        job->done = 1;
        job->status = decode_wait_status(raw);
        m->signal = WIFSIGNALED(raw) ? WTERMSIG(raw) : 0;
        m->duration = now_s() - m->start;
        if (m->duration < 0) m->duration = 0;
    }
    m->stopped = !all_done && !any_running && any_stopped;
    if (m->stopped && last_stop_sig) m->stop_sig = last_stop_sig;
    if (!m->stopped) m->stop_reported = 0;
}

/* Record one waitpid() result. The single funnel for child state. */
static void record_child(pid_t pid, int raw_status) {
    int state;
    if (WIFEXITED(raw_status) || WIFSIGNALED(raw_status))
        state = PS_DONE;
    else if (WIFSTOPPED(raw_status))
        state = PS_STOPPED;
    else if (WIFCONTINUED(raw_status))
        state = PS_RUNNING;
    else
        return;
    cache_put(pid, state, raw_status);
    for (int i = 0; i < g_njobs; i++) {
        JobMeta *m = &g_meta[i];
        for (int k = 0; k < m->npids; k++) {
            if (m->pids[k] == pid) {
                m->pid_state[k] = state;
                m->pid_raw[k] = raw_status;
                job_recompute(i);
                return;
            }
        }
    }
}

static void fmt_duration(double d, char *buf, size_t n) {
    if (d < 1.0) snprintf(buf, n, "%.2fs", d);
    else if (d < 60.0) snprintf(buf, n, "%.1fs", d);
    else snprintf(buf, n, "%dm%02ds", (int)d / 60, (int)d % 60);
}

static void print_death_report(int idx) {
    Job *job = &g_jobs[idx];
    JobMeta *m = &g_meta[idx];
    char dur[32];
    fmt_duration(m->duration, dur, sizeof(dur));
    if (m->signal)
        fprintf(stderr, "[crush: job %d (pid %d) killed by %s (%d) in %s -- %s]\n",
                job->id, (int)job->pid, crush_signal_name(m->signal),
                m->signal, dur, job->cmdline);
    else
        fprintf(stderr, "[crush: job %d (pid %d) exited %d in %s -- %s]\n",
                job->id, (int)job->pid, job->status, dur, job->cmdline);
}

void jobs_notify_stopped(const Job *job) {
    fprintf(stderr, "[%d] Stopped %s\n", job->id, job->cmdline);
    /* Mark it reported so jobs_reap(1) does not announce it again. */
    for (int i = 0; i < g_njobs; i++)
        if (g_jobs[i].id == job->id) g_meta[i].stop_reported = 1;
}

/* ------------------------------------------------------------------ */
/* Table management                                                    */
/* ------------------------------------------------------------------ */

static void job_remove_at(int idx) {
    JobMeta *m = &g_meta[idx];
    for (int k = 0; k < m->npids; k++) cache_remove(m->pids[k]);
    free(g_jobs[idx].cmdline);
    free(m->pids);
    free(m->pid_state);
    free(m->pid_raw);
    for (int i = idx + 1; i < g_njobs; i++) {
        g_jobs[i - 1] = g_jobs[i];
        g_meta[i - 1] = g_meta[i];
    }
    g_njobs--;
}

/* raw_statuses, when given, holds each stage's raw wait status
 * (-1 = still running): how a foreground pipeline stopped by
 * Ctrl-Z is registered without losing the stages that finished. */
int jobs_add_pipeline_ex(const pid_t *pids, int npids, pid_t pgid,
                         const char *cmdline, int background,
                         const int *raw_statuses) {
    if (g_njobs + 1 > jobs_cap) {
        jobs_cap = jobs_cap ? jobs_cap * 2 : 8;
        g_jobs = xrealloc(g_jobs, sizeof(Job) * (size_t)jobs_cap);
        g_meta = xrealloc(g_meta, sizeof(JobMeta) * (size_t)jobs_cap);
    }
    int idx = g_njobs++;
    Job *job = &g_jobs[idx];
    JobMeta *m = &g_meta[idx];
    memset(job, 0, sizeof(*job));
    memset(m, 0, sizeof(*m));
    job->id = next_id++;
    job->pid = npids ? pids[npids - 1] : 0;
    job->cmdline = xstrdup(cmdline ? cmdline : "");
    m->pgid = pgid;
    m->npids = npids;
    m->pids = xmalloc(sizeof(pid_t) * (size_t)(npids ? npids : 1));
    m->pid_state = xmalloc(sizeof(int) * (size_t)(npids ? npids : 1));
    m->pid_raw = xmalloc(sizeof(int) * (size_t)(npids ? npids : 1));
    m->start = now_s();
    for (int k = 0; k < npids; k++) {
        m->pids[k] = pids[k];
        if (raw_statuses && raw_statuses[k] >= 0) {
            int raw = raw_statuses[k];
            m->pid_raw[k] = raw;
            m->pid_state[k] = WIFSTOPPED(raw) ? PS_STOPPED
                            : WIFCONTINUED(raw) ? PS_RUNNING : PS_DONE;
        } else {
            /* A stage may already have been recorded (fast exit). */
            ChildRec *r = cache_find(pids[k]);
            m->pid_state[k] = r ? r->state : PS_RUNNING;
            m->pid_raw[k] = r ? r->raw_status : 0;
        }
    }
    job_recompute(idx);
    if (background && npids) g_last_bg_pid = pids[npids - 1];
    return job->id;
}

int jobs_add_pipeline(const pid_t *pids, int npids, pid_t pgid,
                      const char *cmdline, int background) {
    return jobs_add_pipeline_ex(pids, npids, pgid, cmdline, background,
                                NULL);
}

int jobs_add(pid_t pid, const char *cmdline) {
    return jobs_add_pipeline(&pid, 1, 0, cmdline, 1);
}

Job *jobs_find(int id) {
    for (int i = 0; i < g_njobs; i++)
        if (g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

Job *jobs_current(void) {
    /* Most recent unfinished job: fg/bg default, stopped included. */
    for (int i = g_njobs - 1; i >= 0; i--)
        if (!g_jobs[i].done) return &g_jobs[i];
    return NULL;
}

Job *jobs_default(void) {
    for (int i = g_njobs - 1; i >= 0; i--)
        if (!g_jobs[i].done && g_meta[i].stopped)
            return &g_jobs[i];
    return jobs_current();
}

static Job *jobs_previous(void) {
    Job *cur = jobs_default();
    for (int i = g_njobs - 1; i >= 0; i--)
        if (!g_jobs[i].done && &g_jobs[i] != cur)
            return &g_jobs[i];
    return NULL;
}

Job *jobs_find_spec(const char *spec) {
    if (!spec || spec[0] != '%')
        return NULL;
    const char *rest = spec + 1;
    if (*rest == '\0' || strcmp(rest, "%") == 0 ||
        strcmp(rest, "+") == 0)
        return jobs_default();
    if (strcmp(rest, "-") == 0)
        return jobs_previous();
    char *end = NULL;
    long id = strtol(rest, &end, 10);
    if (end != rest && *end == '\0' && id > 0 && id <= 1000000)
        return jobs_find((int)id);
    int substring = rest[0] == '?';
    const char *pat = substring ? rest + 1 : rest;
    if (!*pat)
        return NULL;
    Job *found = NULL;
    for (int i = 0; i < g_njobs; i++) {
        int match = substring
                        ? strstr(g_jobs[i].cmdline, pat) != NULL
                        : strncmp(g_jobs[i].cmdline, pat,
                                  strlen(pat)) == 0;
        if (match) {
            if (found)
                return NULL; /* ambiguous */
            found = &g_jobs[i];
        }
    }
    return found;
}

void jobs_clear_for_subshell(void) {
    jobs_free_all();
    next_id = 1;
    g_child_died = 0;
}

int jobs_active_count(void) {
    int n = 0;
    for (int i = 0; i < g_njobs; i++)
        if (!g_jobs[i].done) n++;
    return n;
}

static int job_index(const Job *job) {
    if (!job || !g_jobs) return -1;
    long idx = job - g_jobs;
    return (idx >= 0 && idx < g_njobs) ? (int)idx : -1;
}

int jobs_is_stopped(const Job *job) {
    int idx = job_index(job);
    return idx >= 0 ? g_meta[idx].stopped : 0;
}

pid_t jobs_pgid(const Job *job) {
    int idx = job_index(job);
    return idx >= 0 ? g_meta[idx].pgid : 0;
}

void jobs_remove_done(void) {
    for (int i = g_njobs - 1; i >= 0; i--)
        if (g_jobs[i].done) job_remove_at(i);
}

void jobs_free_all(void) {
    while (g_njobs > 0) job_remove_at(g_njobs - 1);
    free(g_jobs);
    free(g_meta);
    free(g_cache);
    g_jobs = NULL;
    g_meta = NULL;
    g_cache = NULL;
    jobs_cap = 0;
    g_ncache = cache_cap = 0;
}

/* ------------------------------------------------------------------ */
/* Reaping and waiting                                                 */
/* ------------------------------------------------------------------ */

void jobs_reap(int report) {
    for (;;) {
        int st = 0;
        pid_t pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid <= 0) break;
        record_child(pid, st);
    }
    g_child_died = 0;
    /* Death/stop reports are interactive-only: a script must
     * not have its stderr polluted, and reported jobs must
     * stay in the table for a later `wait`. */
    if (!report || !g_interactive) return;

    for (int i = 0; i < g_njobs; i++) {
        JobMeta *m = &g_meta[i];
        if (m->stopped && !m->stop_reported) {
            jobs_notify_stopped(&g_jobs[i]);
            m->stop_reported = 1;
        }
        if (g_jobs[i].done && !m->reported && g_cfg.report_deaths) {
            print_death_report(i);
            m->reported = 1;
        }
    }
    /* Reported done jobs stay in the table so a later `wait`
     * still returns their status; jobs_print()/wait remove
     * them. The reported flag prevents re-announcing. */
}

/* Interruptible waits (the `wait` builtin only): a trapped signal
 * arriving mid-wait ends the wait with 128 + signal instead of
 * being retried past. See jobs_wait_set_interruptible(). */
static int wait_interruptible = 0;
static int wait_interrupted_sig = 0;

void jobs_wait_set_interruptible(int on) {
    wait_interruptible = on;
    if (on)
        wait_interrupted_sig = 0;
}

int jobs_wait_interrupted(void) {
    int sig = wait_interrupted_sig;
    wait_interrupted_sig = 0;
    return sig;
}

/* The trapped signal that should end this wait, or 0. Checked
 * before blocking (the signal may have arrived just before the
 * wait started, when no waitpid() was there to interrupt) and
 * after EINTR. */
static int wait_trap_signal(void) {
    if (!wait_interruptible)
        return 0;
    return trap_pending_action_signal();
}

int crush_wait_pid_raw(pid_t pid, int *raw_out, int *stop_sig) {
    if (stop_sig) *stop_sig = 0;
    if (raw_out) *raw_out = -1;
    for (;;) {
        ChildRec *r = cache_find(pid);
        if (r && r->state == PS_DONE) {
            int status = decode_wait_status(r->raw_status);
            if (raw_out) *raw_out = r->raw_status;
            cache_remove(pid);
            return status;
        }
        if (r && r->state == PS_STOPPED) {
            int sig = WIFSTOPPED(r->raw_status) ? WSTOPSIG(r->raw_status)
                                                : SIGTSTP;
            if (stop_sig) *stop_sig = sig;
            if (raw_out) *raw_out = r->raw_status;
            return 128 + sig;
        }
        int trap_sig = wait_trap_signal();
        if (trap_sig) {
            wait_interrupted_sig = trap_sig;
            return 128 + trap_sig;
        }
        int st = 0;
        pid_t got = waitpid(-1, &st, WUNTRACED | WCONTINUED);
        if (got < 0) {
            if (errno == EINTR) {
                /* A trapped signal's handler has no SA_RESTART,
                 * so it lands here; foreground waits retry and
                 * run the action after the command finishes. */
                trap_sig = wait_trap_signal();
                if (trap_sig) {
                    wait_interrupted_sig = trap_sig;
                    return 128 + trap_sig;
                }
                continue;
            }
            /* ECHILD: not our child, or already consumed. Never
             * loop forever and never decode an unset status. */
            return 1;
        }
        record_child(got, st);
    }
}

int crush_wait_pid(pid_t pid, int *stop_sig) {
    return crush_wait_pid_raw(pid, NULL, stop_sig);
}

/* Wait until job idx is done or fully stopped. No terminal games,
 * no SIGCONT: that is fg's job (jobs_wait). */
static int wait_job_idx(int idx) {
    for (;;) {
        job_recompute(idx);
        if (g_jobs[idx].done) return g_jobs[idx].status;
        if (g_meta[idx].stopped)
            return 128 + (g_meta[idx].stop_sig ? g_meta[idx].stop_sig
                                               : SIGTSTP);
        pid_t target = 0;
        for (int k = 0; k < g_meta[idx].npids; k++)
            if (g_meta[idx].pid_state[k] == PS_RUNNING)
                target = g_meta[idx].pids[k];
        if (!target) return g_jobs[idx].status;  /* cannot happen */
        crush_wait_pid(target, NULL);
        if (wait_interrupted_sig)
            return 128 + wait_interrupted_sig; /* job stays put */
        /* Safeguard: if the pid vanished without a record (ECHILD),
         * mark it done instead of spinning. */
        int progressed = 0;
        for (int k = 0; k < g_meta[idx].npids; k++)
            if (g_meta[idx].pids[k] == target &&
                g_meta[idx].pid_state[k] != PS_RUNNING)
                progressed = 1;
        if (!progressed) {
            for (int k = 0; k < g_meta[idx].npids; k++)
                if (g_meta[idx].pids[k] == target) {
                    g_meta[idx].pid_state[k] = PS_DONE;
                    g_meta[idx].pid_raw[k] = 1 << 8;  /* exit 1 */
                }
        }
    }
}

static void job_mark_running(int idx) {
    JobMeta *m = &g_meta[idx];
    for (int k = 0; k < m->npids; k++) {
        if (m->pid_state[k] == PS_STOPPED) {
            m->pid_state[k] = PS_RUNNING;
            ChildRec *r = cache_find(m->pids[k]);
            if (r && r->state == PS_STOPPED) r->state = PS_RUNNING;
        }
    }
    m->stopped = 0;
    m->stop_reported = 0;
}

static void job_send(int idx, int sig) {
    JobMeta *m = &g_meta[idx];
    if (m->pgid > 0 && m->pgid != getpgrp()) {
        if (kill(-m->pgid, sig) == 0) return;
        if (errno != ESRCH) return;
        /* group gone: fall through to individual pids */
    }
    for (int k = 0; k < m->npids; k++)
        if (m->pid_state[k] != PS_DONE) kill(m->pids[k], sig);
}

int jobs_wait(Job *job) {
    int idx = job_index(job);
    if (idx < 0) return 1;
    if (g_jobs[idx].done) return g_jobs[idx].status;

    crush_terminal_give(g_meta[idx].pgid);
    job_send(idx, SIGCONT);
    job_mark_running(idx);
    int rc = wait_job_idx(idx);
    crush_terminal_reclaim();
    if (g_meta[idx].stopped) {
        jobs_notify_stopped(&g_jobs[idx]);
        g_meta[idx].stop_reported = 1;
    }
    return rc;
}

int jobs_bg(Job *job) {
    int idx = job_index(job);
    if (idx < 0 || g_jobs[idx].done) return -1;
    job_send(idx, SIGCONT);
    job_mark_running(idx);
    return 0;
}

int jobs_signal(Job *job, int sig) {
    int idx = job_index(job);
    if (idx < 0) return -1;
    JobMeta *m = &g_meta[idx];
    int any = 0;
    if (m->pgid > 0 && m->pgid != getpgrp()) {
        if (kill(-m->pgid, sig) == 0) any = 1;
    }
    if (!any) {
        for (int k = 0; k < m->npids; k++) {
            if (m->pid_state[k] == PS_DONE) continue;
            if (kill(m->pids[k], sig) == 0) any = 1;
        }
    }
    /* A stopped job cannot act on a fatal signal until continued. */
    if (any && m->stopped &&
        (sig == SIGTERM || sig == SIGKILL || sig == SIGINT ||
         sig == SIGHUP || sig == SIGQUIT)) {
        job_send(idx, SIGCONT);
        job_mark_running(idx);
    }
    return any ? 0 : -1;
}

int jobs_wait_spec(const char *spec) {
    jobs_reap(0);
    int idx = -1;

    if (spec[0] == '%') {
        idx = job_index(jobs_find_spec(spec));
    } else {
        char *end = NULL;
        long pid = strtol(spec, &end, 10);
        if (end != spec && *end == '\0' && pid > 0 &&
            pid <= 4194304) {
            for (int i = 0; i < g_njobs && idx < 0; i++)
                for (int k = 0; k < g_meta[i].npids; k++)
                    if (g_meta[i].pids[k] == (pid_t)pid) idx = i;
            if (idx < 0) {
                ChildRec *r = cache_find((pid_t)pid);
                if (r && r->state == PS_DONE) {
                    int status = decode_wait_status(r->raw_status);
                    cache_remove((pid_t)pid);
                    return status;
                }
            }
        }
    }
    if (idx < 0) return -1;
    if (g_jobs[idx].done) {
        int status = g_jobs[idx].status;
        job_remove_at(idx);
        return status;
    }
    if (g_meta[idx].stopped)
        return 128 + (g_meta[idx].stop_sig ? g_meta[idx].stop_sig
                                           : SIGTSTP);
    int rc = wait_job_idx(idx);
    if (g_jobs[idx].done) job_remove_at(idx);
    return rc;
}

int jobs_wait_all(void) {
    jobs_reap(0);
    for (int i = 0; i < g_njobs; i++) {
        if (g_jobs[i].done || g_meta[i].stopped) continue;
        wait_job_idx(i);
        if (wait_interrupted_sig)
            return 128 + wait_interrupted_sig;
    }
    jobs_remove_done();
    return 0;
}

void jobs_print(FILE *out) {
    jobs_reap(0);
    for (int i = 0; i < g_njobs; i++) {
        Job *j = &g_jobs[i];
        const char *state = j->done ? "Done"
                          : g_meta[i].stopped ? "Stopped" : "Running";
        fprintf(out, "[%d] %d %s %s\n", j->id, (int)j->pid, state,
                j->cmdline);
    }
    fflush(out);
    jobs_remove_done();
}

/* ------------------------------------------------------------------ */
/* jobs -l and disown (small essentials bundle)                        */
/*                                                                    */
/* Declared by the builtins through extern declarations: jobs.h is   */
/* the frozen contract for the table itself, these two are the       */
/* presentation/removal helpers the `jobs -l` and `disown`           */
/* builtins need from the metadata only jobs.c can see.              */
/* ------------------------------------------------------------------ */

/** Print `[id] pid pgid State runtime cmdline` per job (`jobs -l`).
 *  Like jobs_print(): silent reap first, done jobs shown once. */
void jobs_print_long(FILE *out) {
    jobs_reap(0);
    double now = now_s();
    for (int i = 0; i < g_njobs; i++) {
        Job *j = &g_jobs[i];
        JobMeta *m = &g_meta[i];
        const char *state = j->done ? "Done"
                          : m->stopped ? "Stopped" : "Running";
        double runtime = j->done ? m->duration : now - m->start;
        if (runtime < 0) runtime = 0;
        char dur[32];
        fmt_duration(runtime, dur, sizeof(dur));
        fprintf(out, "[%d] %d %d %s %s %s\n", j->id, (int)j->pid,
                (int)m->pgid, state, dur, j->cmdline);
    }
    fflush(out);
    jobs_remove_done();
}

/** Remove a job from the table without signalling it (`disown`).
 *  id < 0 means the current job. The process keeps running and is
 *  no longer reported; when it eventually exits, jobs_reap()
 *  collects it silently because it is not in the table.
 *  Returns 0 on success, -1 when there is no such job. */
int jobs_disown(int id) {
    jobs_reap(0);
    int idx = -1;
    if (id < 0) {
        idx = job_index(jobs_current());
        if (idx < 0 && g_njobs > 0) idx = g_njobs - 1;
    } else {
        idx = job_index(jobs_find(id));
    }
    if (idx < 0) return -1;
    job_remove_at(idx);
    return 0;
}
