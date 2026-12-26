/**
 * @file posix.h
 * @brief POSIX shell state: options, variables, positional
 *        parameters, functions, traps and control-flow unwinding.
 *
 * This module is the state the POSIX language features share.
 * It is implemented in src/posix.c (new; the Makefile wildcard
 * picks it up) and depends only on parser.h (function bodies are
 * ASTs) and util.h. The executor (exec.h) drives it, the
 * expander (expand.h) reads it, and the POSIX builtins
 * (builtins.h: set, shift, return, break, continue, trap, eval,
 * exec, getopts, local, readonly, command, read) are thin
 * wrappers over it plus exec_node().
 *
 * The big change from pre-POSIX crush: variables are no longer
 * just the process environment. There is a variable table with
 * an exported flag, as POSIX requires (`x=1` alone does not put
 * x in a child's environment; `export x` does). Exported
 * variables are mirrored into environ with setenv()/unsetenv()
 * on every change, so external commands, `env` and existing
 * getenv() readers keep working. The rule for all new and
 * migrated code: any write to a shell-visible variable goes
 * through var_set()/var_export()/var_unset() below, never bare
 * setenv() — a bare setenv() would leave `$VAR` expansion (which
 * reads the table) stale. Known migration sites: cd's PWD/OLDPWD,
 * export/unset, prefix assignments in exec.c, `${VAR:=...}` in
 * expand.c, and config.c's LS_COLORS. Pure process-environment
 * reads (CRUSH_* configuration knobs, TERM, NO_COLOR) stay
 * getenv() and are not shell variables unless imported.
 */
#ifndef CRUSH_POSIX_H
#define CRUSH_POSIX_H

#include "parser.h"
#include "util.h"

#include <signal.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/* Shell options (`set -e/-u/-x/...`, `$-`)                           */
/* ------------------------------------------------------------------ */

/**
 * @brief Every boolean shell option, POSIX and crush-specific.
 *
 * OPT_TRACE is the pre-existing --trace diagnostics (g_trace,
 * crush.h) and OPT_PIPEFAIL the pre-existing pipefail (g_pipefail
 * below); they are listed here so `set` has one vocabulary, and
 * shell_option_get()/set() map them onto those globals. The rest
 * live in g_shell_opts. OPT_WORD_SPLIT is the crush extension
 * that turns on POSIX field splitting after expansion; it is OFF
 * by default and must stay off by default — existing crush
 * scripts rely on one raw word yielding one word (expand.h).
 */
typedef enum {
    OPT_ERREXIT,    /**< `set -e`: exit on untested failure. */
    OPT_NOUNSET,    /**< `set -u`: unset variable is an error. */
    OPT_XTRACE,     /**< `set -x`: trace commands to stderr (PS4). */
    OPT_NOCLOBBER,  /**< `set -C`: `>` refuses to overwrite. */
    OPT_NOGLOB,     /**< `set -f`: no pathname expansion. */
    OPT_ALLEXPORT,  /**< `set -a`: export every assignment. */
    OPT_NOTIFY,     /**< `set -b`: notify job completion at once. */
    OPT_HASHALL,    /**< `set -h`: hash commands on definition. */
    OPT_MONITOR,    /**< `set -m`: job control. */
    OPT_NOEXEC,     /**< `set -n`: read commands, do not run them
                         (non-interactive only). */
    OPT_VERBOSE,    /**< `set -v`: print input lines as read. */
    OPT_WORD_SPLIT, /**< `set -o wordsplit`: POSIX field splitting
                         after unquoted expansion. Default off. */
    OPT_PIPEFAIL,   /**< `set -o pipefail` / `set pipefail on`. */
    OPT_TRACE,      /**< `set trace on` / --trace (g_trace). */
    OPT_IGNOREEOF,  /**< `set -o ignoreeof`: interactive EOF
                         does not exit (accepted, editor-side). */
    OPT_POSIX       /**< `set -o posix`: POSIX overlay (field
                         splitting effective on, pipefail/trace
                         effective off, POSIX builtin rules). */
} ShellOption;

/**
 * @brief Storage for the options that have no older global.
 *
 * Zero-initialised: every option starts off, including word
 * splitting. Defined in src/posix.c. Prefer
 * shell_option_get()/shell_option_set() over touching fields, so
 * OPT_PIPEFAIL/OPT_TRACE stay in sync with their globals.
 */
typedef struct {
    int errexit;    /**< OPT_ERREXIT. */
    int nounset;    /**< OPT_NOUNSET. */
    int xtrace;     /**< OPT_XTRACE. */
    int noclobber;  /**< OPT_NOCLOBBER. */
    int noglob;     /**< OPT_NOGLOB. */
    int allexport;  /**< OPT_ALLEXPORT. */
    int notify;     /**< OPT_NOTIFY. */
    int hashall;    /**< OPT_HASHALL. */
    int monitor;    /**< OPT_MONITOR. */
    int noexec;     /**< OPT_NOEXEC. */
    int verbose;    /**< OPT_VERBOSE. */
    int word_split; /**< OPT_WORD_SPLIT. */
    int ignoreeof;  /**< OPT_IGNOREEOF. */
    int posix;      /**< OPT_POSIX. */
} ShellOptions;

/** @brief The shell options; see ShellOptions. */
extern ShellOptions g_shell_opts;

/**
 * @brief `set pipefail`: pipeline status is the last stage that
 *        failed instead of the last stage. Defined in
 *        src/posix.c (moved from exec.c); g_trace stays in
 *        main.c with the other original globals.
 */
extern int g_pipefail;

/**
 * @brief Read one shell option.
 * @param opt Option to read.
 * @return 1 when the option is on, 0 when off.
 */
int shell_option_get(ShellOption opt);

/**
 * @brief Set one shell option.
 * @param opt Option to set.
 * @param on 1 to enable, 0 to disable.
 * @note Enabling OPT_XTRACE does not trace the `set` command
 *       itself; disabling it does trace that command (bash
 *       behaviour, arranged by the executor checking the option
 *       before running each simple command).
 */
void shell_option_set(ShellOption opt, int on);

/**
 * @brief Long name of an option, for `set -o` output.
 * @param opt Option to name.
 * @return Borrowed static string such as "errexit", "nounset",
 *         "xtrace", "noclobber", "noglob", "allexport",
 *         "wordsplit", "pipefail" or "trace"; never NULL.
 */
const char *shell_option_name(ShellOption opt);

/**
 * @brief Look an option up by long name (`set -o name`).
 * @param name Long name as returned by shell_option_name().
 * @param out Receives the option on success; may be NULL to
 *            merely test validity.
 * @return 0 on success, -1 when @p name is not an option name.
 */
int shell_option_from_name(const char *name, ShellOption *out);

/**
 * @brief The `$-` flag string for the current options.
 * @return Newly allocated string of option letters (subset of
 *         "euxCfa", plus "i" when interactive), owned by the
 *         caller. Crush-specific options (wordsplit, pipefail,
 *         trace) have no letter and do not appear.
 */
char *shell_option_flags(void);

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief One shell variable, in a singly linked list.
 *
 * `value` is never NULL for a listed variable: set-but-empty is
 * a listed variable with value "", which is exactly the
 * distinction `${VAR-default}` vs `${VAR:-default}` and
 * `set -u` need. Unset means absent from the list.
 * `exported` variables are mirrored into environ (see file
 * brief). The list is kept most-recent-first; prefer the
 * accessors below over walking it (completion may walk it).
 */
typedef struct Var {
    char *name;       /**< Owned variable name. */
    char *value;      /**< Owned value; never NULL. */
    int exported;     /**< Mirrored into environ for children. */
    int readonly;     /**< Assignment/unset is an error. */
    struct Var *next; /**< Next variable, or NULL at the tail. */
} Var;

/** @brief Head of the variable list; prefer var_get()/var_set(). */
extern Var *g_vars;

/**
 * @brief Import the process environment as exported variables.
 * @note Called once by crush_main() before config loading.
 *       Also seeds the variables POSIX scripts expect but the
 *       environment may not carry, unexported unless already
 *       present: IFS (default " \t\n"), PS4 (default "+ "),
 *       OPTIND ("1"), OPTERR ("1"), PPID, UID, EUID and
 *       HOSTNAME. PWD is taken from the environment when it
 *       names the current directory, else recomputed. LINENO is
 *       not stored; var_get() computes it from g_current_line.
 */
void var_init_from_environ(void);

/**
 * @brief Look a variable up.
 * @param name Variable name; must not be NULL.
 * @return Borrowed value, or NULL when the variable is unset.
 *         The pointer is invalidated by var_set()/var_unset()
 *         on the same name. `LINENO` yields the line currently
 *         executing (g_current_line) and `RANDOM` a fresh
 *         0..32767 value on each read (bash); neither is stored
 *         unless explicitly assigned, after which the stored
 *         value wins for RANDOM. Special parameters ($?, $$,
 *         $#, $@, ...) are not variables and are not found here.
 */
const char *var_get(const char *name);

/**
 * @brief Test whether a variable is set (possibly to "").
 * @param name Variable name; must not be NULL.
 * @return 1 when set, 0 when unset. This, not var_get() == NULL
 *         on a computed name, is what `set -u` and the
 *         `${VAR-word}` family consult.
 */
int var_is_set(const char *name);

/** @brief 1 when @p name is set and readonly. */
int var_is_readonly(const char *name);

/**
 * @brief Assign a variable, preserving its exported attribute.
 * @param name Variable name; copied. Must be a valid name
 *             (lex_is_name()).
 * @param value New value; copied. Must not be NULL (use "" for
 *              empty, var_unset() to unset).
 * @return 0 on success, -1 when the variable is readonly
 *         (nothing changed; the caller reports the error and
 *         the command does not run). A newly created variable
 *         is unexported unless OPT_ALLEXPORT is on; an existing
 *         exported variable stays exported and its environ
 *         mirror is updated.
 */
int var_set(const char *name, const char *value);

/**
 * @brief Assign and export a variable (`export NAME=value`).
 * @param name Variable name; copied.
 * @param value New value; copied, or NULL to export the current
 *              value (creating the variable empty when unset,
 *              matching crush's historical `export NAME`).
 * @return 0 on success, -1 when readonly.
 */
int var_export(const char *name, const char *value);

/**
 * @brief Mark a variable readonly (`readonly NAME[=value]`).
 * @param name Variable name; copied.
 * @param value Value to assign first, or NULL to keep the
 *              current value (creating it empty when unset).
 * @return 0 on success, -1 when already readonly and @p value
 *         would change it.
 */
int var_readonly(const char *name, const char *value);

/**
 * @brief Unset a variable (`unset NAME`, `unset -v NAME`).
 * @param name Variable name; must not be NULL.
 * @return 0 when the variable was removed or was not set,
 *         -1 when it is readonly (nothing changed). Removing
 *         an exported variable also removes its environ mirror.
 */
int var_unset(const char *name);

/**
 * @brief Snapshot of one variable, for save/restore around a
 *        command with prefix assignments.
 */
typedef struct {
    char *value;  /**< Owned saved value, or NULL when unset. */
    int existed;  /**< The variable was set when saved. */
    int exported; /**< Its exported flag when saved. */
    int readonly; /**< Its readonly flag when saved. */
} VarState;

/**
 * @brief Save a variable's state before temporarily changing it.
 * @param name Variable name; must not be NULL.
 * @param out Receives the snapshot; release with var_state_free()
 *            or consume it with var_restore().
 */
void var_save(const char *name, VarState *out);

/**
 * @brief Restore a variable saved with var_save().
 * @param name Variable name; must not be NULL.
 * @param state Snapshot to restore; consumed (its value is
 *              freed) and reset to the zero state. Restoring
 *              bypasses the readonly check: it undoes the
 *              shell's own temporary assignment, it is not a
 *              user assignment.
 * @note This is how prefix assignments on a regular builtin or
 *       external command are made temporary, and how the
 *       executor expands assignment values left-to-right with
 *       each seeing the previous ones. Assignments before a
 *       special builtin or a function call are NOT restored:
 *       POSIX leaves them in effect afterwards.
 */
void var_restore(const char *name, VarState *state);

/**
 * @brief Free a VarState without restoring it.
 * @param state Snapshot to release; reset to the zero state, so
 *              freeing twice is a safe no-op.
 */
void var_state_free(VarState *state);

/**
 * @brief Begin a `local` variable frame (function entry).
 * @return An opaque mark to pass to var_local_frame_end().
 * @note Frames nest with function calls. `local` outside a
 *       function is an error reported by the builtin, which
 *       checks g_function_depth before calling var_set_local().
 */
int var_local_frame_begin(void);

/**
 * @brief Assign a variable local to the current function frame.
 * @param name Variable name; copied.
 * @param value New value; copied, or NULL for "".
 * @return 0 on success, -1 when readonly. The previous value
 *         (or unset-ness, exported and readonly flags) is
 *         shadowed and restored by var_local_frame_end(), even
 *         when the function leaves via `return`, `exit` in a
 *         subshell copy, or an errexit abort. A local variable
 *         starts unexported unless OPT_ALLEXPORT is on; the
 *         environ mirror follows the shadowing, so a child run
 *         inside the function sees the local exported value and
 *         the caller sees its own again afterwards.
 */
int var_set_local(const char *name, const char *value);

/**
 * @brief End a `local` frame, restoring shadowed variables.
 * @param mark Value returned by the matching
 *             var_local_frame_begin().
 */
void var_local_frame_end(int mark);

/** @brief Which variables var_print() lists, and in what form. */
typedef enum {
    VAR_PRINT_ALL,      /**< All variables, `NAME='value'`. */
    VAR_PRINT_EXPORTED, /**< Exported only, `export NAME='value'`
                             (`export` with no arguments). */
    VAR_PRINT_READONLY  /**< Readonly only, `readonly NAME='value'`
                             (`readonly` with no arguments). */
} VarPrintMode;

/**
 * @brief Print variables for `set`/`export`/`readonly` listings.
 * @param out Stream to print to.
 * @param mode Which variables to list (see VarPrintMode).
 *        Values are single-quoted with embedded quotes escaped
 *        so the output can be re-read as shell input.
 * @return Always 0.
 * @note Bare `set` keeps its historical crush output (trace /
 *       pipefail lines) for compatibility; VAR_PRINT_ALL backs
 *       any future full listing.
 */
int var_print(FILE *out, VarPrintMode mode);

/**
 * @brief Free the whole variable table (shell shutdown).
 * @note Does not touch environ; the process is exiting anyway.
 */
void var_free_all(void);

/* ------------------------------------------------------------------ */
/* Positional parameters ($0, $1..$n, $#, $@, $*)                      */
/* ------------------------------------------------------------------ */

/**
 * @brief Current positional parameters, mirrored for older code.
 *
 * The authoritative storage is a stack of frames in src/posix.c:
 * the script/-c frame at the bottom, one frame per function call
 * and per `source file args...`. These globals mirror the top
 * frame (g_script_name is $0, g_script_argv[0] is $1,
 * g_script_argc is $#) so completion and any other existing
 * reader keeps working. They are borrowed views: never free or
 * write them directly; use the pos_* functions, which keep the
 * mirror in sync. (Declarations moved here from expand.h, which
 * includes this header, so existing includers still see them.)
 * Defined in src/posix.c; the weak fallbacks in expand.c and the
 * strong definitions in repl.c go away.
 */
extern char *g_script_name;  /**< `$0`: script path or `-c` name. */
extern char **g_script_argv; /**< `$1`..`$n`, borrowed view. */
extern int g_script_argc;    /**< `$#`: number of positional args. */

/**
 * @brief Replace the current frame's positional parameters.
 * @param name0 New $0, or NULL to keep the current $0 (`set --`
 *              does not change $0; a function call does not
 *              either, per POSIX).
 * @param argv New $1..$n; copied. May be NULL when @p argc is 0.
 * @param argc Number of positional parameters.
 * @note Backs `set -- args...`, script/-c startup and the
 *       argument half of a function call.
 */
void pos_set(const char *name0, char **argv, int argc);

/**
 * @brief Push a new positional frame (function call, `source`).
 * @param name0 $0 for the new frame, or NULL to inherit the
 *              caller's $0 (function calls). `source file args`
 *              passes the file name; `source file` with no args
 *              does not push at all, so the sourced file sees
 *              the caller's parameters (POSIX; a change from
 *              historical crush, which always replaced them).
 * @param argv $1..$n for the new frame; copied.
 * @param argc Number of positional parameters.
 */
void pos_push(const char *name0, char **argv, int argc);

/**
 * @brief Pop the top positional frame, restoring the caller's.
 * @note Popping the bottom (script) frame is a no-op; the
 *       executor pairs every pos_push() with a pos_pop() on
 *       every exit path, including `return` and errexit.
 */
void pos_pop(void);

/**
 * @brief Discard leading positional parameters (`shift [n]`).
 * @param n How many to discard; must be >= 0.
 * @return 0 on success, -1 when @p n exceeds $# (parameters
 *         unchanged; the `shift` builtin reports the error and
 *         returns status 1). `shift 0` always succeeds.
 */
int pos_shift(int n);

/**
 * @brief Number of positional parameters ($#).
 * @return The current frame's parameter count, >= 0.
 */
int pos_count(void);

/**
 * @brief One positional parameter by 1-based index.
 * @param index 1 for $1, 2 for $2, ...; 0 yields $0.
 * @return Borrowed value, or NULL when @p index is out of range
 *         (expansion treats that as unset, subject to `set -u`
 *         for $1..$9 written literally).
 */
const char *pos_get(int index);

/* ------------------------------------------------------------------ */
/* Functions                                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief One shell function definition, in a singly linked list.
 *
 * `body` is a cloned compound Node owned by the table (see
 * node_clone(), parser.h): the definition node in the program
 * tree is never stolen, so defining the same function again —
 * in a loop, or an inner definition on every outer call — works.
 * `redirs` are the definition redirections (`f() { ...; } >log`),
 * cloned likewise and applied, under fd save/restore, on every
 * call. Redefining a name replaces body and redirs in place.
 */
typedef struct ShellFunction {
    char *name;              /**< Owned function name. */
    Node *body;              /**< Owned body compound node. */
    int line_offset;         /**< g_line_offset at definition. */
    Redir *redirs;           /**< Owned definition redirections. */
    int nredirs;             /**< Number of entries in @ref redirs. */
    struct ShellFunction *next; /**< Next function, or NULL. */
} ShellFunction;

/** @brief Head of the function list; prefer function_get(). */
extern ShellFunction *g_functions;

/**
 * @brief Define or redefine a function (executing NODE_FUNCDEF).
 * @param name Function name; copied. Must be a valid name and
 *             not a reserved word (the parser guarantees this).
 * @param body Body compound node; borrowed, cloned internally.
 * @param redirs Definition redirections; borrowed, cloned
 *               internally. May be NULL when @p nredirs is 0.
 * @param nredirs Number of definition redirections.
 * @return Always 0 (defining a function succeeds; its status is
 *         0 and it does not run the body or apply the redirs).
 */
int function_define(const char *name, const Node *body,
                    const Redir *redirs, int nredirs);

/**
 * @brief Look a function up by name.
 * @param name Command word after expansion; must not be NULL.
 * @return Borrowed table entry, or NULL when no such function
 *         exists. Invalidated by function_define() or
 *         function_unset() on the same name — in particular a
 *         function that redefines itself while running must be
 *         executing a body the executor has already entered;
 *         the executor therefore clones or pins the body before
 *         running it if redefinition mid-call must not free the
 *         running tree. (Simplest correct rule: the executor
 *         node_clone()s the body for each call when the call is
 *         nested inside another function, or function_define()
 *         defers freeing a replaced body until g_function_depth
 *         returns to the depth at definition. Either is fine;
 *         pick one and document it in posix.c.)
 */
ShellFunction *function_get(const char *name);

/**
 * @brief Remove a function (`unset -f name`).
 * @param name Function name; must not be NULL.
 * @return 1 when a function was removed, 0 when none existed.
 */
int function_unset(const char *name);

/**
 * @brief Print a function definition (`type name`, `set` listing).
 * @param fn Function to print; borrowed, must not be NULL.
 * @param out Stream to print to.
 * @return Always 0.
 * @note Prints `name() ` followed by the body's source text
 *       (Node.text) when available, else `name is a function`.
 *       Exact reproduction of the definition is not promised.
 */
int function_print(const ShellFunction *fn, FILE *out);

/**
 * @brief Free the whole function table (shell shutdown).
 */
void function_free_all(void);

/* ------------------------------------------------------------------ */
/* Traps                                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief Highest trappable signal number; trap table size - 1.
 *
 * Index 0 is the EXIT pseudo-trap. Signals above this (real-time
 * signals) cannot be trapped; `trap ... 65` is an error.
 * SIGKILL and SIGSTOP are in range but untrappable, as always.
 */
#define CRUSH_TRAP_MAX 64

/** @brief What a trap entry does when its signal arrives. */
typedef enum {
    TRAP_DEFAULT, /**< No trap: the shell's normal disposition. */
    TRAP_IGNORE,  /**< `trap '' SIG`: ignore the signal. Ignored
                       traps stay ignored in subshells and across
                       `exec`, per POSIX. */
    TRAP_ACTION   /**< `trap 'cmds' SIG`: run the command string. */
} TrapState;

/**
 * @brief One trap table entry; g_traps[0] is the EXIT trap.
 */
typedef struct {
    TrapState state; /**< Default / ignore / run action. */
    int initially_ignored; /**< Ignored on shell entry: POSIX
                              says it cannot be trapped/reset. */
    char *action;    /**< Owned command string for TRAP_ACTION,
                          else NULL. Parsed afresh on each firing,
                          in the current shell context, so it sees
                          current variables and positional
                          parameters and may `return`/`break` only
                          in the sense the interrupted context
                          allows — in practice trap actions should
                          not rely on either. */
} Trap;

/** @brief The trap table, CRUSH_TRAP_MAX + 1 entries. */
extern Trap g_traps[CRUSH_TRAP_MAX + 1];

/**
 * @brief Set, ignore or reset one trap (`trap` builtin core).
 * @param sig Signal number 1..CRUSH_TRAP_MAX, or 0 for EXIT.
 * @param action Command string to run (copied), "" to ignore,
 *               or NULL to reset to the default disposition
 *               (`trap - SIG`).
 * @return 0 on success, -1 for an out-of-range or untrappable
 *         signal (SIGKILL/SIGSTOP; nothing changed).
 * @note Installing an action installs a handler that only sets
 *       a pending flag; the action itself runs from normal
 *       context at the next command boundary (trap_run_pending()),
 *       never inside the handler. This overrides the REPL's
 *       built-in dispositions for that signal (SIGINT/SIGQUIT/
 *       SIGTSTP ignored, interactive SIGTERM/SIGHUP terminate);
 *       resetting restores them. SIGCHLD is special: the job
 *       reaper's handler stays installed and a CHLD trap action
 *       runs in addition, at command boundaries. There are no
 *       ERR/DEBUG/RETURN pseudo-traps.
 */
int trap_set(int sig, const char *action);

/** Record signals ignored on entry (call once at startup). */
void trap_init_ignored(void);

/**
 * @brief Read one trap entry.
 * @param sig Signal number 0..CRUSH_TRAP_MAX.
 * @return Borrowed entry, or NULL when @p sig is out of range.
 */
const Trap *trap_get(int sig);

/**
 * @brief Note that a signal arrived (jobs.c SIGCHLD reaper hook).
 * @param sig Signal number 1..CRUSH_TRAP_MAX.
 * @note Async-signal-safe: only sets the pending flag that
 *       trap_run_pending() consumes. The SIGCHLD reaper keeps
 *       its own handler (see trap_set()) and calls this so a
 *       CHLD trap action still runs at the next command
 *       boundary; other signals use the handler trap_set()
 *       installs, which does exactly this.
 */
void trap_note_signal(int sig);

/**
 * @brief Run any trap actions whose signals have arrived.
 * @return Status of the last trap action run, or -1 when none
 *         was pending. The executor calls this between list
 *         items and after waiting for a foreground pipeline;
 *         the REPL calls it before each prompt. A trap action's
 *         status does not become $? unless the action itself is
 *         the last thing the shell runs before exiting: the
 *         interrupted command's status is preserved across the
 *         action (POSIX), so callers ignore the return value
 *         except to know a trap ran. If the action calls
 *         `exit`, g_should_exit is set as usual.
 * @note While a foreground external command runs, a trapped
 *       signal does not interrupt the wait: the action runs
 *       after the command finishes, as in POSIX shells. The
 *       `wait` builtin is the exception: a trapped signal makes
 *       it return immediately with status 128 + signal, then
 *       the action runs.
 */
int trap_run_pending(void);

/**
 * @brief A trapped signal whose action is waiting to run.
 * @return The lowest such signal number, or 0 when none is
 *         pending. SIGCHLD is never reported: child deaths are
 *         routine while waiting, and a CHLD trap runs at the
 *         next command boundary without interrupting `wait`
 *         (bash/dash behaviour). The pending flag is not
 *         cleared; trap_run_pending() still runs the action.
 * @note This is how the `wait` builtin (via jobs.c) learns that
 *       a trapped signal arrived mid-wait and it should return
 *       128 + signal at once, leaving the job in the table.
 */
int trap_pending_action_signal(void);

/**
 * @brief Run the EXIT trap, if any, exactly once.
 * @param status The exit status the shell is about to return.
 * @return The status to actually exit with: @p status unchanged,
 *         unless the trap action called `exit n`, in which case
 *         n. Called on every shell-exit path: `exit` builtin,
 *         errexit abort, EOF at the REPL, end of script/-c, and
 *         a fatal trapped signal's default action. NOT called
 *         for `exec` (the process image is replaced) and not in
 *         subshells or command substitutions (their EXIT trap
 *         is reset, see trap_reset_for_subshell()).
 */
int trap_run_exit(int status);

/** @brief Default exit/return status inside a trap action:
 *         $? as it was immediately before the trap action.
 *         Returns 1 and sets *@p out when applicable. */
int trap_default_status(int *out);

/**
 * @brief Reset traps for a subshell or command substitution.
 * @note Called in the forked child before running the body:
 *       TRAP_ACTION entries become TRAP_DEFAULT (including
 *       EXIT, which therefore does not fire when the subshell
 *       ends), TRAP_IGNORE entries stay ignored, and pending
 *       flags are cleared. The parent's table is unaffected
 *       (the child has its own copy after fork()).
 */
void trap_reset_for_subshell(void);

/**
 * @brief Print the trap table (`trap` with no arguments).
 * @param out Stream to print to.
 * @return Always 0. One `trap -- 'action' SIG` / `trap -- ''
 *         SIG` line per non-default entry, re-readable as input.
 */
int trap_print(FILE *out);

/** @brief Print every trap incl. default (`trap -p`). */
int trap_print_all(FILE *out);

/** @brief Print one trap incl. default (`trap -p SIG`). */
int trap_print_one(FILE *out, int sig);

/**
 * @brief Free all trap actions (shell shutdown).
 */
void trap_free_all(void);

/* ------------------------------------------------------------------ */
/* Control-flow unwinding and execution depth                          */
/* ------------------------------------------------------------------ */

/**
 * @brief A pending `break` / `continue` / `return` unwind.
 *
 * Set by those builtins (and only by them), consumed by the
 * innermost construct that handles it: loops consume BREAK and
 * CONTINUE (decrementing the count for `break 2`), a function
 * call or `source` consumes RETURN. Every executor loop that
 * runs list items checks g_flow after each item and propagates
 * it untouched when it is not theirs to consume. `exit` is not
 * a flow: it keeps using g_should_exit/g_exit_code (crush.h),
 * which a subshell fork naturally confines to the subshell.
 */
typedef enum {
    FLOW_NONE = 0, /**< Normal execution. */
    FLOW_BREAK,    /**< `break [n]`: leave n enclosing loops. */
    FLOW_CONTINUE, /**< `continue [n]`: next iteration of the
                        n-th enclosing loop. */
    FLOW_RETURN    /**< `return [n]`: leave the function/source. */
} FlowKind;

/** @brief Pending unwind, or FLOW_NONE. */
extern FlowKind g_flow;
/** @brief Remaining loop count for FLOW_BREAK/FLOW_CONTINUE. */
extern int g_flow_count;
/** @brief Status the unwinding construct should report. */
extern int g_flow_status;

/**
 * @brief Begin unwinding (break/continue/return builtins).
 * @param kind FLOW_BREAK, FLOW_CONTINUE or FLOW_RETURN.
 * @param count Loop count for break/continue (1 when omitted);
 *              ignored for return.
 * @param status Status the target construct reports: the
 *               builtin's argument, or g_last_status when the
 *               argument was omitted.
 */
void flow_set(FlowKind kind, int count, int status);

/**
 * @brief Clear any pending unwind (after consuming it).
 */
void flow_clear(void);

/**
 * @brief Nesting depths the executor maintains.
 *
 * g_loop_depth gates `break`/`continue` (outside a loop they are
 * an error, status 1, and set no flow), g_function_depth gates
 * `return` and `local` and enforces CRUSH_MAX_FUNCTION_DEPTH,
 * g_subshell_depth tells trap/option handling and `$$`-adjacent
 * code that this process is a subshell copy. All are plain
 * counters incremented around the construct and decremented on
 * every exit path, including flow unwinds.
 */
extern int g_loop_depth;     /**< Enclosing for/while/until loops. */
extern int g_function_depth; /**< Enclosing function calls. */
extern int g_subshell_depth; /**< Enclosing ( ... ) / $(...) forks. */

/**
 * @brief Deepest function-call nesting allowed.
 *
 * Beyond this, a call fails with status 1 and a diagnostic
 * instead of recursing until the C stack gives out. Direct
 * recursion below the limit is fully supported.
 */
#define CRUSH_MAX_FUNCTION_DEPTH 256

/**
 * @brief Source line currently executing, for $LINENO.
 *
 * Set by exec_node() from Node.line before running each node
 * and restored afterwards, so a function body reports its own
 * definition lines and a trap action reports its own text's
 * lines. 0 when nothing is executing.
 */
extern int g_current_line;
/** @brief Added to Node.line for $LINENO (script position). */
extern int g_line_offset;

/* ------------------------------------------------------------------ */
/* getopts                                                             */
/* ------------------------------------------------------------------ */

/**
 * @brief One step of POSIX `getopts` option parsing.
 * @param optstring Option letters; a letter followed by ':' takes
 *                  an argument. A leading ':' selects silent error
 *                  reporting (OPTARG set to the offending letter,
 *                  no diagnostic printed).
 * @param argv Arguments to parse (the function's or script's
 *             positional parameters, as passed by the builtin);
 *             borrowed.
 * @param argc Number of entries in @p argv.
 * @return The option character found (as an unsigned char value),
 *         '?' for an unknown option or a missing argument (with
 *         a diagnostic unless silent mode), or -1 when parsing
 *         is finished (first non-option argument, `--`, or end
 *         of arguments). On a found option the caller assigns
 *         the character to the getopts variable; OPTARG is set
 *         here to the option's argument or "" and OPTIND is
 *         advanced to the next argument index (1-based, POSIX
 *         convention). State between calls is OPTIND plus an
 *         internal character index; assigning OPTIND=1 (the
 *         documented reset, e.g. at function entry) restarts
 *         parsing, which var_set() arranges by clearing the
 *         internal index when OPTIND is set to 1.
 * @note The `getopts` builtin is a thin wrapper: it validates
 *       its own arguments, calls this, and stores the returned
 *       character into the named variable (status 0), or stores
 *       '?' and returns status 1 at end of options (POSIX).
 */
int crush_getopts(const char *optstring, char **argv, int argc);

#endif /* CRUSH_POSIX_H */
