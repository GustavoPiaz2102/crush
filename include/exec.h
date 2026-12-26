/**
 * @file exec.h
 * @brief Execution: run lines, pipelines and scripts.
 *
 * run_line() is the single entry point every input source funnels
 * through — the REPL, `source`, startup.crush, `-c` and script files
 * — so alias expansion, parsing, `&&`/`||` short-circuiting and
 * `g_last_status` bookkeeping behave identically everywhere. Two
 * builtins care which side of the fork they land on: `ls`
 * (listing.h) prints its plain form when a pipeline/redirection
 * makes stdout a non-terminal, and `crush config`
 * (configurator.h) refuses to open from a pipeline, background
 * job or redirection instead of fighting for the terminal.
 *
 * Executor semantics:
 *  - A lone foreground builtin without redirections runs in the
 *    shell process, so cd/export/alias/exit affect the shell.
 *    Builtins in pipelines or the background run in a child.
 *  - Pipeline stages run concurrently, wired with pipe()/dup2();
 *    the pipeline status is the last stage's status.
 *  - Redirections are applied in the child after pipe wiring, in
 *    source order, so `cmd > file 2>&1` merges stderr into the
 *    file while `cmd 2>&1 > file` keeps stderr on the terminal.
 *    `>&2`, `&>file`, `&>>file`, `>&file`, `3>file`, `<&0` and
 *    `2>&-` are all supported.
 *  - Children get default dispositions for SIGINT/SIGQUIT/SIGTSTP/
 *    SIGCHLD, which the shell itself ignores or handles.
 *  - `timeout N cmd...` as a command prefix arms alarm(N) in the
 *    child before exec; the command dies with SIGALRM (status 142)
 *    if it overruns.
 *  - Unknown commands report "command not found" with status 127;
 *    a found but non-executable file reports the error with 126.
 *  - With `g_trace` on, fork/pipe/dup2/execvp steps are narrated
 *    to stderr as `[trace] ...` lines.
 */
#ifndef CRUSH_EXEC_H
#define CRUSH_EXEC_H

#include "parser.h"

#include <stdio.h>

/**
 * @brief Execute one command line end to end.
 * @param line Raw line, without the trailing newline; borrowed.
 *             Empty and comment-only lines are a no-op that keeps
 *             the previous status.
 * @return The line's exit status: the last pipeline actually run
 *         (honouring &&/|| short-circuit), or 2 on a syntax error.
 *         Also stored in `g_last_status` before returning.
 * @note Performs alias expansion on the first word, then lexes,
 *       parses and executes. Does not touch history or the prompt;
 *       that is the REPL's job (repl.h).
 */
int run_line(const char *line);

/**
 * @brief Execute one parsed pipeline.
 * @param p Pipeline to run; borrowed, not modified. Its raw words
 *          are expanded here, at the last moment, so `$?` sees the
 *          status of whatever ran before.
 * @param cmdline Original line text, used as the job's label when
 *                the pipeline runs in the background; borrowed.
 * @return Foreground: decoded status of the last stage.
 *         Background: 0 immediately, after registering the job and
 *         printing `[id] pid`. An empty pipeline returns the
 *         current `g_last_status` unchanged.
 */
int exec_pipeline(Pipeline *p, const char *cmdline);

/**
 * @brief Apply a command's redirections, in source order.
 * @param cmd Command whose in/out/err targets to apply; targets
 *            are expanded (expand_one()) before opening.
 * @return 0 on success, -1 if a file could not be opened (error
 *         already printed to the original stderr).
 * @warning This rewires the CALLING process's fds. Call it in a
 *          forked child, or save/restore the touched fds around it
 *          when running a builtin in-process with redirections.
 *          Redirections apply in source order; the first failure
 *          stops the rest.
 */
int apply_redirects(const Command *cmd);

/**
 * @brief Execute a script file line by line (`source`, startup.crush,
 *        `crush script.crush`).
 * @param path File to run; borrowed. Opened read-only.
 * @return Status of the last line executed, or 1 if the file could
 *         not be opened (error printed to stderr).
 * @note Stops early when a line sets `g_should_exit` (the `exit`
 *       builtin), propagating `g_exit_code` through the return
 *       value's caller. Lines are not added to history.
 */
int run_script_file(const char *path);

/**
 * @brief Execute commands from an open stream, line by line, with
 *        continuation joining (unclosed quotes, trailing operators
 *        and backslashes pull in the next physical line).
 * @param f Stream to read; borrowed, not closed here.
 * @return Status of the last line executed.
 * @note Shared by run_script_file() and the `crush -` stdin mode,
 *       so both honour exactly the same continuation rules.
 */
int run_script_stream(FILE *f);

#endif /* CRUSH_EXEC_H */
