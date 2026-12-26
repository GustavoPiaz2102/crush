/**
 * @file exec.h
 * @brief Execution: run programs, compound commands and scripts.
 *
 * run_line() is the single entry point every input source funnels
 * through — the REPL, `source`, startup.crush, `-c`, script files,
 * `eval` and command substitution — so alias expansion, parsing,
 * short-circuiting and `g_last_status` bookkeeping behave
 * identically everywhere. It now takes a whole program text of
 * any number of lines and parses it as one grammar unit; the old
 * split-on-newline behaviour is gone because `if`, here-docs and
 * function definitions span lines. Callers that read physical
 * lines (REPL editor, script stream) accumulate until
 * lex_line_incomplete() says the text is complete, then hand the
 * whole text over.
 *
 * Executor semantics:
 *  - A lone foreground pipeline runs in the shell process, so a
 *    builtin, function, `{ group; }`, `if`, `for`, `while` or
 *    `case` can change shell state (`cd`, variables, traps).
 *    Compound redirections are applied under fd save/restore for
 *    exactly the compound's duration. A `( subshell )` forks.
 *  - Pipeline stages run concurrently, wired with pipe()/dup2();
 *    every stage forks (a simple stage execs directly, a
 *    compound/function/builtin stage runs the interpreter in the
 *    child and _exit()s with its status). The pipeline status is
 *    the last stage's, or the last failing stage's under
 *    pipefail, inverted afterwards by a leading `!`.
 *  - `&` backgrounds the whole preceding and-or list
 *    (`a && b &` is one job). A background compound or and-or
 *    list forks one child shell process to run it; a background
 *    simple pipeline registers its stage pids directly, as
 *    before. Either way the job table (jobs.h) owns waiting,
 *    Ctrl-Z stopping and `fg`/`bg`/`wait`.
 *  - Command resolution order for a simple command, per POSIX:
 *    special builtin, then function, then regular builtin, then
 *    $PATH. `command name` skips the function step. Prefix
 *    assignments persist after a special builtin or function
 *    call and are temporary for regular builtins and external
 *    commands. The `timeout N cmd...` prefix still arms alarm(N)
 *    in the child, now also around builtins and functions.
 *  - Redirections apply in source order (apply_redirs()), in the
 *    child after pipe wiring, or in-process under save/restore
 *    for a lone foreground command. Here-doc bodies expand when
 *    applied and are fed through an unlinked temporary file, so
 *    a body larger than a pipe buffer cannot deadlock.
 *  - `set -e` (errexit): when a pipeline fails in a context that
 *    is not exempt, the shell exits with that status (running
 *    the EXIT trap), or the enclosing subshell/function context
 *    unwinds as POSIX requires. Exempt contexts, tracked by
 *    ExecCtx: `if`/`elif`/`while`/`until` conditions, every
 *    pipeline of an `&&`/`||` list except the last, and a
 *    pipeline negated with `!`. A function called in an exempt
 *    context runs its whole body exempt, as in POSIX shells.
 *  - `set -x` (xtrace): each simple command is printed to stderr
 *    after expansion, prefixed with the expanded $PS4, before it
 *    runs. Compound commands themselves are not traced; the
 *    simple commands inside them are.
 *  - Trap actions run between list items (trap_run_pending()),
 *    never inside a signal handler and never mid-pipeline.
 *  - Children get default dispositions for SIGINT/SIGQUIT/
 *    SIGTSTP/SIGCHLD and friends, which the shell itself ignores
 *    or handles; trapped signals reset in subshells and command
 *    substitutions, ignored traps stay ignored (posix.h).
 *  - Unknown commands report "command not found" with status
 *    127; a found but non-executable file reports 126; syntax
 *    and expansion errors report 2 and 1 respectively.
 */
#ifndef CRUSH_EXEC_H
#define CRUSH_EXEC_H

#include "parser.h"
#include "posix.h"

#include <stdio.h>

/**
 * @brief Execution context threaded through exec_node().
 *
 * Currently one flag; a struct so later context (for example
 * "inside a condition" for diagnostics) does not change every
 * signature again. Pass by value; compound executors derive
 * child contexts from the one they were handed.
 */
typedef struct {
    int errexit_exempt; /**< Failures here do not trigger
                             `set -e` (see file brief). */
} ExecCtx;

/**
 * @brief Execute one AST node.
 * @param node Tree to run; borrowed, never modified or freed, so
 *             loops and function bodies can re-execute it.
 * @param ctx Execution context (errexit exemption).
 * @return The node's exit status, also stored in g_last_status
 *         (list items and pipelines update it as they complete,
 *         so `$?` inside a compound sees the last thing that
 *         ran). Status conventions: `if` with no branch taken
 *         and `while`/`for` with no iteration report 0; `case`
 *         with no matching arm reports 0; a function reports its
 *         last command or `return` argument; a definition
 *         reports 0; assignment-only and redirection-only
 *         commands report the last command substitution's
 *         status, else 0; background lists report 0 immediately.
 * @note Honours and propagates g_flow (break/continue/return)
 *       and g_should_exit (exit/errexit): after each list item
 *       it stops and returns the flow/exit status when either is
 *       set, leaving consumption to the loop/function/source
 *       that owns it. Runs pending trap actions between list
 *       items. Sets g_current_line from node->line while running.
 */
int exec_node(const Node *node, ExecCtx ctx);

/**
 * @brief Execute a whole program text end to end.
 * @param text Raw program text, any number of lines, without
 *             requiring a trailing newline; borrowed. Empty and
 *             comment-only text is a no-op that keeps the
 *             previous status.
 * @return The program's exit status: the last list item actually
 *         run (honouring &&/|| short-circuit, flow unwinding and
 *         backgrounding), or 2 on a syntax error (diagnostic
 *         printed to stderr, with line/column). Also stored in
 *         `g_last_status` before returning.
 * @note Performs alias expansion, then lexes, parses and
 *       executes. Still-incomplete text at end of input (an
 *       unclosed `if`, here-doc or quote) is a syntax error
 *       here; accumulating more input first is the caller's job
 *       (editor/script stream via lex_line_incomplete()). Does
 *       not run the EXIT trap and does not touch history or the
 *       prompt; those belong to the REPL/script runner. `eval`
 *       is exactly this function on its joined arguments, in the
 *       current context, so `eval 'return 3'` inside a function
 *       returns from the function.
 */
int run_line(const char *text);

/**
 * @brief Run a program text in a subshell, capturing its stdout.
 * @param text Program text (the inside of `$(...)` or backquotes,
 *             backquote unescaping already done by the expander);
 *             borrowed.
 * @param out Receives the captured output with trailing newlines
 *            stripped, owned by the caller. On fork/pipe failure
 *            *out is a copy of "" and the status is 1.
 * @return The program's exit status (128 + signal when killed).
 * @note The child inherits stdin and stderr, the current
 *       variables, functions, options and positional parameters,
 *       and the shell's process group (no job control); traps
 *       reset per trap_reset_for_subshell(), `$$` still reports
 *       the parent shell's pid, and `exit`/`return`/`break`
 *       inside affect only the child. Output is read fully
 *       before waiting, so large output cannot deadlock. This
 *       is the expander's command-substitution engine; it is
 *       declared here, not in expand.h, because it forks and
 *       executes — expand.c includes crush.h and sees both.
 */
int exec_capture(const char *text, char **out);

/**
 * @brief Apply a redirection array, in source order.
 * @param redirs Redirections to apply; borrowed. May be NULL
 *               when @p n is 0.
 * @param n Number of entries.
 * @return 0 on success, -1 on the first failure (target
 *         expansion error, ambiguous target, noclobber refusal,
 *         open/dup2 failure; diagnostic already printed to the
 *         original stderr). Entries after the failure are not
 *         applied; entries before it stay applied.
 * @warning This rewires the CALLING process's fds. Call it in a
 *          forked child, or bracket it with
 *          save_redir_fds()/restore_redir_fds() when running a
 *          command in-process. Targets expand with
 *          expand_one_ex() at apply time; here-doc bodies expand
 *          with expand_heredoc() and are fed via a temporary
 *          file rewound to offset 0. `<>` opens O_RDWR without
 *          truncation; `>|` and `>>` bypass `set -C`, plain `>`
 *          onto an existing regular file is refused under it.
 */
int apply_redirs(const Redir *redirs, int n);

/**
 * @brief Opaque record of fds saved before in-process redirections.
 *
 * Created by save_redir_fds(), consumed by restore_redir_fds().
 * Saved copies live at high fds with FD_CLOEXEC so they neither
 * collide with redirection targets nor leak into children the
 * command spawns.
 */
typedef struct SavedFds SavedFds;

/**
 * @brief Save every fd a redirection array touches.
 * @param redirs Redirections about to be applied; borrowed.
 * @param n Number of entries.
 * @return Opaque record owned by the caller, to be passed to
 *         restore_redir_fds() exactly once. Never NULL, even
 *         when @p n is 0.
 */
SavedFds *save_redir_fds(const Redir *redirs, int n);

/**
 * @brief Restore fds saved by save_redir_fds() and free the record.
 * @param saved Record to consume; NULL is a safe no-op. Fds that
 *              were closed before saving are closed again.
 * @note Flush stdio before saving and before restoring, as the
 *       executor does, so buffered output lands on the right side
 *       of the redirection.
 */
void restore_redir_fds(SavedFds *saved);

/**
 * @brief Replace the shell process with an external command.
 * @param argv Expanded, NULL-terminated argument vector;
 *             argv[0] is the program. Borrowed.
 * @param argc Number of arguments, including argv[0]; >= 1.
 * @return Only returns on failure: 127 when the command is not
 *         found, 126 when found but not executable (diagnostic
 *         printed). On success it never returns.
 * @note The `exec` builtin's core. The executor special-cases a
 *       simple command named `exec` before redirection
 *       save/restore, so `exec >file` (no command) makes the
 *       redirection permanent and returns 0, and `exec cmd`
 *       runs with its redirections already applied. Flushes
 *       stdio, resets caught signal dispositions to defaults
 *       (ignored traps stay ignored across execve, per POSIX),
 *       and does not run the EXIT trap. In a pipeline or
 *       background child it replaces only that child.
 */
int crush_exec_replace(char **argv, int argc);

/**
 * @brief Print one xtrace line for a simple command (`set -x`).
 * @param argv Expanded argument vector; borrowed.
 * @param argc Number of arguments, including argv[0].
 * @param redirs The command's redirections, printed in raw
 *               spelling after the arguments; borrowed, may be
 *               NULL when @p nredirs is 0.
 * @param nredirs Number of redirections.
 * @note Prefix is $PS4 expanded with expand_dquoted() (default
 *       "+ "), output goes to stderr, and arguments are
 *       shell-quoted when they contain characters that would
 *       change their meaning, so the trace can be pasted back.
 *       Called by the executor after expansion, before running,
 *       only when OPT_XTRACE is on.
 */
void xtrace_simple(char **argv, int argc,
                   const Redir *redirs, int nredirs);

/**
 * @brief Execute a script file (`source`, startup.crush,
 *        `crush script.crush`).
 * @param path File to run; borrowed. Opened read-only. A leading
 *             `#!` line is a comment, so crush scripts with a
 *             crush shebang run directly.
 * @return Status of the last program executed, or 1 if the file
 *         could not be opened (error printed to stderr).
 * @note Physical lines are accumulated until each program is
 *       complete (lex_line_incomplete()), then executed before
 *       reading further, so output interleaves and a script may
 *       read its own stdin after a here-doc. Stops early on
 *       `exit` (g_should_exit) or an errexit abort. Lines are
 *       not added to history. Equivalent to
 *       run_script_file_ex(path, 0).
 */
int run_script_file(const char *path);

/**
 * @brief run_script_file() with sourced-file semantics.
 * @param path File to run; borrowed.
 * @param sourced 1 when called from the `source`/`.` builtin:
 *        `return` stops the file and reports its argument as
 *        the source command's status, and the caller has already
 *        pushed positional parameters when arguments were given.
 *        0 for a main script: `return` at top level is an error
 *        (status 1, script continues), as in POSIX shells.
 * @return Status of the last program executed, the `return`
 *         argument for a sourced file, or 1 on open failure.
 */
int run_script_file_ex(const char *path, int sourced);

/**
 * @brief Execute programs from an open stream, with continuation
 *        joining.
 * @param f Stream to read; borrowed, not closed here.
 * @param sourced As in run_script_file_ex().
 * @return Status of the last program executed.
 * @note Shared by run_script_file_ex() and the `crush -` stdin
 *       mode, so both honour exactly the same completeness rules:
 *       unclosed quotes, compounds, substitutions and here-doc
 *       bodies pull in further physical lines verbatim (here-doc
 *       body lines are never stripped or joined), and a program
 *       still incomplete at EOF is reported as a syntax error
 *       with status 2. Nesting (source cycles) is depth-capped
 *       and fails with a diagnostic instead of recursing forever.
 */
int run_script_stream_ex(FILE *f, int sourced);

/**
 * @brief Execute programs from an open stream (main-script mode).
 * @param f Stream to read; borrowed, not closed here.
 * @return Status of the last program executed.
 * @note Equivalent to run_script_stream_ex(f, 0); kept under its
 *       historical name for the stdin-script caller.
 */
int run_script_stream(FILE *f);

#endif /* CRUSH_EXEC_H */
