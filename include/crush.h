/**
 * @file crush.h
 * @brief crush — C-based · Userland Shell. Umbrella header.
 *
 * Including this one header pulls in every module, which is what the
 * .c files do. The modules can also be included individually; each
 * is self-contained and only depends on the headers named in its own
 * includes (lexer <- parser <- posix <- expand/exec), so there
 * are no circular dependencies:
 *
 *     util.h      checked allocation, StrVec/StrBuf, small helpers
 *     lexer.h     program -> tokens (words kept raw, spans kept,
 *                 here-doc bodies collected)
 *     parser.h    tokens -> AST (Node tree: lists, pipelines,
 *                 compound commands, function definitions)
 *     posix.h     shell options, variable/positional/function/
 *                 trap tables, break/continue/return unwinding
 *     expand.h    quotes, $VAR, $(...), $((...)), ~, splitting,
 *                 glob, alias substitution
 *     jobs.h      background job table, SIGCHLD reaping, no zombies
 *     builtins.h  builtin dispatch and the alias table
 *     config.h    config.json + startup.crush, the Config struct
 *     prompt.h    dynamic prompt (cwd, git branch, status, duration)
 *     history.h   in-memory history + file persistence
 *     complete.h  Tab-completion engine (builtins/aliases/PATH/files)
 *     listing.h   pretty listings: `ls` builtin, icons/colours by type
 *     suggest.h   autosuggestion ghost text from history
 *     highlight.h syntax highlighting spans for the edited line
 *     editor.h    raw-mode line editor (arrows, history, Tab, ghost)
 *     exec.h      run_line / exec_node / scripts, redirections,
 *                 command-substitution capture
 *     repl.h      CLI (--help/--version/-c/script/--trace), REPL loop
 *     configurator.h  interactive personalisation manager (crush config)
 *
 * IMPORTANT: include crush.h before any libc header in a .c file.
 * The feature-test macros below must be defined before the first
 * libc header is seen, or POSIX declarations such as strdup(),
 * getline() and sig_atomic_t may be hidden.
 *
 * Ownership rule of thumb for the whole project: a returned
 * `char *`/vector is the caller's to free, unless the function's
 * documentation says the pointer is borrowed.
 */
#ifndef CRUSH_H
#define CRUSH_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* pipe2(), F_DUPFD_CLOEXEC under -std=c11 */
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>

/* ------------------------------------------------------------------ */
/* Identity                                                            */
/* ------------------------------------------------------------------ */

#define CRUSH_NAME "crush"
#define CRUSH_TAGLINE "C-based · Userland Shell"
#define CRUSH_VERSION "0.2.1"
#define CRUSH_VERSION_MAJOR 0
#define CRUSH_VERSION_MINOR 2
#define CRUSH_VERSION_PATCH 1

/**
 * @brief Conventional exit statuses used across the shell.
 *
 * 126/127 follow the POSIX shell convention so scripts can tell
 * "not executable" apart from "not found"; 2 is a syntax error.
 */
enum {
    CRUSH_EXIT_OK = 0,             /**< Success. */
    CRUSH_EXIT_ERROR = 1,          /**< Generic failure. */
    CRUSH_EXIT_SYNTAX = 2,         /**< Parse error in the input line. */
    CRUSH_EXIT_NOT_EXECUTABLE = 126, /**< Found, but exec failed. */
    CRUSH_EXIT_NOT_FOUND = 127     /**< Command not found. */
};

/* ------------------------------------------------------------------ */
/* Global shell state (defined once, in src/main.c)                    */
/* ------------------------------------------------------------------ */

/**
 * @brief Exit status of the last pipeline run; what `$?` expands to.
 *        Updated by run_line() after every pipeline.
 */
extern int g_last_status;

/**
 * @brief --trace diagnostics on/off; toggled by `set trace` / `trace`.
 *        When on, the executor narrates fork/pipe/dup2/execvp.
 */
extern int g_trace;

/**
 * @brief Set by the `exit` builtin; the REPL and script runner stop
 *        at the next line boundary and return `g_exit_code`.
 */
extern int g_should_exit;

/** @brief Exit code requested by the `exit` builtin. */
extern int g_exit_code;

/**
 * @brief 1 in an interactive session (terminal stdin, no -c/script).
 *        Gates startup.crush creation/execution, history and the
 *        line editor (with its ghost text and highlighting).
 */
extern int g_interactive;

/** @brief 1 when invoked as `sh`/`-sh` (basename of argv[0]):
 *        POSIX mode, no crush config/startup/history/greeting. */
extern int g_invoked_as_sh;

/** @brief 1 for a login shell (argv[0] starts with '-'). */
extern int g_login_shell;

/**
 * @brief The shell process's own pid; what `$$` expands to.
 *        Recorded at startup so subshell children still report the
 *        shell's pid, not their own.
 */
extern pid_t g_shell_pid;

/**
 * @brief Signal (SIGHUP/SIGTERM) asking an interactive shell to
 *        exit, or 0. Set by the repl.c handler (and by the
 *        configurator's, when it runs inside the shell); the REPL
 *        notices between lines, saves history and exits with
 *        128 + signal. The editor checks it so a terminate signal
 *        arriving mid-edit never accepts/runs the typed line.
 */
extern volatile sig_atomic_t g_terminate_sig;

/* ------------------------------------------------------------------ */
/* Modules                                                             */
/* ------------------------------------------------------------------ */

#include "util.h"
#include "lexer.h"
#include "parser.h"
#include "posix.h"
#include "expand.h"
#include "jobs.h"
#include "builtins.h"
#include "config.h"
#include "prompt.h"
#include "history.h"
#include "complete.h"
#include "listing.h"
#include "suggest.h"
#include "highlight.h"
#include "editor.h"
#include "exec.h"
#include "repl.h"
#include "configurator.h"

#endif /* CRUSH_H */
