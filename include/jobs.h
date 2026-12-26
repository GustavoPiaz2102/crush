/**
 * @file jobs.h
 * @brief Background job table and child reaping (no zombies).
 *
 * A background pipeline is registered here with the pid of its last
 * command. The SIGCHLD handler does the minimum async-signal-safe
 * work — it sets `g_child_died` — and the main loop (plus the
 * `jobs`/`fg`/`reap` builtins) calls jobs_reap() from normal context
 * to waitpid() finished children, mark them done and optionally
 * report their death. Done jobs stay in the table until reported
 * and removed, so `jobs` can show them exactly once.
 */
#ifndef CRUSH_JOBS_H
#define CRUSH_JOBS_H

#include <signal.h>
#include <stdio.h>
#include <sys/types.h>

/**
 * @brief One background job.
 *
 * `cmdline` is owned by the table and freed when the job is removed.
 * Pointers to Job obtained from jobs_find()/jobs_current() point
 * into the table array and are invalidated by the next jobs_add()
 * (which may realloc) or jobs_remove_done() (which compacts).
 */
typedef struct {
    int id;        /**< Job number shown as [id]; never reused in a session. */
    pid_t pid;     /**< Pid of the pipeline's last command. */
    char *cmdline; /**< Owned copy of the originating command line. */
    int done;      /**< 1 once reaped, 0 while still running. */
    int status;    /**< Decoded exit status (see decode_wait_status()),
                        valid only when @ref done is 1. */
} Job;

/** @brief The job table array; prefer the accessors below. */
extern Job *g_jobs;
/** @brief Number of entries currently in @ref g_jobs. */
extern int g_njobs;

/**
 * @brief Set to 1 by the SIGCHLD handler; cleared by jobs_reap().
 *
 * `volatile sig_atomic_t` is the only type that may be written from
 * a signal handler and read from normal code without a data race.
 */
extern volatile sig_atomic_t g_child_died;

/**
 * @brief Pid of the most recently started background job; what `$!`
 *        expands to. 0 until the first background job runs.
 */
extern pid_t g_last_bg_pid;

/**
 * @brief Register a background pipeline in the job table.
 * @param pid Pid of the pipeline's last command.
 * @param cmdline Command line as typed; copied, caller keeps its own.
 * @return The new job's id (the number shown in `[id] pid`).
 */
int jobs_add(pid_t pid, const char *cmdline);

/**
 * @brief Non-blocking sweep: reap every child that has exited.
 * @param report When non-zero and `g_cfg.report_deaths` is enabled,
 *               print `[crush: pid exited (code) (cmdline)]` or the
 *               killed-by-signal variant to stderr for each job that
 *               finished. Pass 0 for a silent sweep (builtins do).
 * @note Also clears `g_child_died`. Foreground children waited on
 *       directly by exec_node()/jobs_wait() are not in the
 *       table and are unaffected. Safe to call at any time from
 *       normal (non-signal) context; never blocks.
 */
void jobs_reap(int report);

/**
 * @brief Look a job up by its [id] number.
 * @param id Job id as shown by the `jobs` builtin.
 * @return Borrowed pointer into the table (see Job for invalidation
 *         rules), or NULL if no such job exists.
 */
Job *jobs_find(int id);

/**
 * @brief The most recent still-running job (the default for fg/bg).
 * @return Borrowed pointer into the table, or NULL if none is running.
 * @note Call jobs_reap(0) first if the answer must be current.
 */
Job *jobs_current(void);

/** Most recent stopped job, else most recent unfinished. */
Job *jobs_default(void);
/** Resolve %n, %%, %+, %-, %string, %?string; NULL if none/ambiguous. */
Job *jobs_find_spec(const char *spec);
/** Clear table/cache in a forked subshell (jobs not inherited). */
void jobs_clear_for_subshell(void);

/**
 * @brief Wait in the foreground for a job to finish (`fg`).
 * @param job Job to wait for; must be a live table entry.
 * @return The job's decoded exit status. If the job was already
 *         done, its recorded status is returned immediately.
 * @note Marks the job done; the caller typically follows with
 *       jobs_remove_done(). Retries waitpid() on EINTR.
 */
int jobs_wait(Job *job);

/**
 * @brief Print the job table, one `[id] pid Running|Done cmdline` per line.
 * @param out Stream to print to (stdout for the `jobs` builtin).
 * @note Performs a silent jobs_reap(0) first and removes done jobs
 *       after printing, so each finished job is shown exactly once.
 *       This is the shared implementation of `jobs` and `reap`.
 */
void jobs_print(FILE *out);

/**
 * @brief Drop every done job from the table, freeing its cmdline.
 * @note Running jobs keep their ids; the array is compacted in place.
 */
void jobs_remove_done(void);

/**
 * @brief Count jobs that are still running.
 * @return Number of table entries with done == 0.
 * @note Call jobs_reap(0) first if the answer must be current.
 */
int jobs_active_count(void);

/**
 * @brief Free the whole job table (shell shutdown).
 * @note Does not signal running jobs; it only releases memory.
 */
void jobs_free_all(void);

/* ------------------------------------------------------------------ */
/* Pipeline registration and waiting (executor-facing)                 */
/*                                                                    */
/* jobs.c is the only caller of waitpid() in the shell: every child   */
/* state change is recorded there, so jobs_reap() can never steal a   */
/* status a foreground waiter is blocked on.                          */
/* ------------------------------------------------------------------ */

/**
 * @brief Register a whole pipeline in the job table.
 * @param pids Pids of every pipeline stage, left to right; copied.
 * @param npids Number of entries in @p pids.
 * @param pgid Process group of the pipeline, or 0 when job control
 *             is off (non-interactive).
 * @param cmdline Command line as typed; copied.
 * @param background 1 for a `&` job (also sets g_last_bg_pid to the
 *                   last stage's pid), 0 for a foreground pipeline
 *                   being registered after it stopped (Ctrl-Z).
 * @return The new job's id (the number shown in `[id] pid`).
 */
int jobs_add_pipeline(const pid_t *pids, int npids, pid_t pgid,
                      const char *cmdline, int background);

/**
 * @brief jobs_add_pipeline() with per-stage raw wait statuses.
 * @param raw_statuses Optional array of @p npids raw waitpid()
 *        statuses, -1 for a stage still running; NULL when no stage
 *        has reported yet. This is how a foreground pipeline stopped
 *        by Ctrl-Z is registered without losing finished stages.
 * @note Remaining parameters and the return value are as in
 *       jobs_add_pipeline().
 */
int jobs_add_pipeline_ex(const pid_t *pids, int npids, pid_t pgid,
                         const char *cmdline, int background,
                         const int *raw_statuses);

/**
 * @brief Block until one child finishes or stops.
 * @param pid Child to wait for.
 * @param stop_sig When non-NULL, receives the stopping signal
 *                 (SIGTSTP and friends) if the child stopped
 *                 instead of exiting, else 0.
 * @return Decoded exit status (see decode_wait_status()), or
 *         128 + signal when the child stopped. Unrelated children's
 *         deaths observed while waiting are recorded for
 *         jobs_reap(), never lost. Retries on EINTR; a pid that is
 *         not (or no longer) a child yields 1 instead of hanging.
 */
int crush_wait_pid(pid_t pid, int *stop_sig);

/**
 * @brief crush_wait_pid() that also reports the raw wait status.
 * @param raw_out When non-NULL, receives the raw waitpid() status
 *                (-1 when none was recorded, e.g. ECHILD).
 * @note Remaining parameters and the return value are as in
 *       crush_wait_pid(). The executor uses the raw statuses to
 *       register a stopped pipeline via jobs_add_pipeline_ex().
 */
int crush_wait_pid_raw(pid_t pid, int *raw_out, int *stop_sig);

/**
 * @brief Test whether a job is stopped (Ctrl-Z) rather than running.
 * @param job A live table entry; NULL yields 0.
 * @return 1 when every unfinished stage is stopped, 0 otherwise.
 */
int jobs_is_stopped(const Job *job);

/**
 * @brief Process group recorded for a job.
 * @param job A live table entry; NULL yields 0.
 * @return The pgid given to jobs_add_pipeline(), 0 when job control
 *         was off or @p job is not in the table.
 */
pid_t jobs_pgid(const Job *job);

/**
 * @brief Resume a stopped job in the background (`bg`): SIGCONT to
 *        the whole pipeline and mark it Running.
 * @param job Job to resume; must be a live table entry.
 * @return 0 on success, -1 when the job is unknown or already done.
 * @note Does not touch the terminal; the job stays in the background.
 */
int jobs_bg(Job *job);

/**
 * @brief Send a signal to every unfinished stage of a job (`kill %n`).
 * @param job Job to signal; must be a live table entry.
 * @param sig Signal number (see crush_signal_number()).
 * @return 0 when at least one stage (or the process group) was
 *         signalled, -1 otherwise. A stopped job sent a fatal signal
 *         is also continued, so the signal can take effect.
 */
int jobs_signal(Job *job, int sig);

/**
 * @brief Wait for one job named by a `wait` argument.
 * @param spec `"%n"`, `"%%"`/`"%+"`/`"%"` for the current job, or a
 *             bare pid belonging to a job. Must not be NULL.
 * @return The job's decoded exit status (the job is removed from the
 *         table), 128 + signal when it is stopped, or -1 when no
 *         such job exists (the `wait` builtin reports 127).
 */
int jobs_wait_spec(const char *spec);

/**
 * @brief Wait for every running background job (`wait` with no args).
 * @return Always 0, per POSIX. Stopped jobs are left alone; done
 *         jobs are removed from the table.
 */
int jobs_wait_all(void);

/**
 * @brief Make job waits interruptible by a trapped signal.
 * @param on 1 while the `wait` builtin is waiting, 0 otherwise.
 * @note POSIX: `wait` returns at once with status 128 + signal
 *       when a signal with a trap action arrives, leaving the
 *       job in the table for a later `wait`; the trap action
 *       then runs at the next command boundary. Foreground
 *       pipelines and `fg` are not interruptible this way: their
 *       trap actions run after the command finishes. SIGCHLD
 *       never interrupts (see trap_pending_action_signal()).
 */
void jobs_wait_set_interruptible(int on);

/**
 * @brief The signal that interrupted the last job wait, if any.
 * @return Signal number, or 0 when the wait finished normally.
 *         Reading it clears it, so each interruption is
 *         reported exactly once, by the `wait` builtin.
 */
int jobs_wait_interrupted(void);

/**
 * @brief Print `[id] Stopped cmdline` to stderr and mark it reported,
 *        so jobs_reap() does not announce the same stop twice.
 * @param job The stopped job; must be a live table entry.
 */
void jobs_notify_stopped(const Job *job);

/* ------------------------------------------------------------------ */
/* Signals and terminal job control                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief Name of a signal, for `kill -l` and death reports.
 * @param sig Signal number.
 * @return Borrowed static string such as "SIGTERM" ("SIG<n>" for
 *         numbers with no known name). The buffer is reused by the
 *         next call; copy it if it must outlive that.
 */
const char *crush_signal_name(int sig);

/** @brief Bare signal name without SIG prefix (kill -l, trap). */
const char *crush_signal_name_bare(int sig);

/**
 * @brief Parse a signal name or number, for `kill -TERM` and friends.
 * @param name "TERM", "SIGTERM" or a decimal number; may be NULL.
 * @return The signal number (0 is accepted, as in `kill -0`), or -1
 *         when @p name is empty, unknown or out of range.
 */
int crush_signal_number(const char *name);

/**
 * @brief Whether terminal job control is active: interactive session
 *        with a terminal on stdin. Gates process groups and
 *        tcsetpgrp() calls in the executor and in `fg`.
 * @return 1 when job control is on, 0 otherwise.
 */
int crush_job_control_enabled(void);

/**
 * @brief Hand the terminal to a process group (tcsetpgrp on stdin).
 * @param pgid Group to make foreground; ignored when job control is
 *             off or @p pgid is not positive.
 * @note SIGTTOU is ignored around the call so the shell survives
 *       reclaiming its own terminal from a background group.
 */
void crush_terminal_give(pid_t pgid);

/**
 * @brief Take the terminal back for the shell's own process group.
 * @note The counterpart of crush_terminal_give() after a foreground
 *       pipeline finishes or stops; a no-op without job control.
 */
void crush_terminal_reclaim(void);

#endif /* CRUSH_JOBS_H */
