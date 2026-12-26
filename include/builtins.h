/**
 * @file builtins.h
 * @brief Shell builtins and the alias table.
 *
 * Builtins run inside the shell process when they form a lone
 * foreground pipeline, so `cd`, `export`, `set`, `trap` and
 * friends can change shell state; inside a multi-stage pipeline
 * or in the background they run in a forked child like external
 * commands (see exec.h). Redirections on a lone builtin are
 * applied under fd save/restore, except for `exec`, which the
 * executor special-cases so its redirections are permanent.
 *
 * Command resolution order (exec.h): special builtin, function,
 * regular builtin, $PATH. The special builtins are
 * `: . break continue eval exec exit export readonly return set
 * shift trap unset` (is_special_builtin()); a function cannot
 * shadow them, prefix assignments before them persist, and an
 * expansion or redirection error on one exits a non-interactive
 * shell, per POSIX. Every other builtin can be shadowed by a
 * function of the same name (`command name` bypasses the
 * function), including crush's own `ls` and `crush`.
 *
 * The builtin set:
 *  - navigation/environment: cd, pwd, export, unset, env,
 *    readonly, local (function-local variables, bash-style)
 *  - output/control: echo, true, false, :, exit, help, type,
 *    command, test and [ (best effort), umask (best effort)
 *  - POSIX control: break, continue, return, shift, set, trap,
 *    eval, exec, getopts, read (best effort; the canonical
 *    `while read -r line; do ...; done <file` loop)
 *  - jobs: jobs, fg, bg, kill, reap, wait, disown
 *  - aliases/history: alias, unalias, abbr, history
 *  - scripts/config: source (and `.`), crush, trace
 *  - crush extras: ls (pretty listing, listing.h), z, prevd,
 *    nextd, dirh
 *
 * `timeout N cmd...` is not a builtin; it is a prefix recognised
 * by the executor (see exec.h). `set trace on|off` and
 * `trace [on|off]` both toggle the --trace diagnostics
 * (`g_trace`), as before.
 *
 * The `set` builtin speaks both dialects:
 *  - Historical crush forms, unchanged: bare `set` prints the
 *    trace/pipefail summary lines, `set trace [on|off]` and
 *    `set pipefail [on|off]` report or toggle those two.
 *  - POSIX forms: `set -e`, `set +e`, combined flags (`set -eu`),
 *    `set -o name` / `set +o name` for every ShellOption
 *    (posix.h, including `-o wordsplit` and `-o pipefail`),
 *    `set -o` listing all options with on/off, `set +o` listing
 *    them as re-readable `set -o name` / `set +o name` commands,
 *    `set -- args...` replacing the positional parameters
 *    (pos_set()), `set -` ending option parsing, and bare
 *    `set args...` also replacing the positional parameters
 *    when the first argument is not a recognised crush form.
 *    An unknown option letter or name is an error, status 1
 *    (2 for a special-builtin usage error is also acceptable;
 *    pick one and keep it consistent).
 *
 * Other POSIX builtin contracts:
 *  - `shift [n]`: pos_shift(); shifting more than $# is an
 *    error, status 1, parameters unchanged.
 *  - `return [n]`: inside a function or sourced file, unwinds
 *    with status n (default $?); elsewhere an error, status 1.
 *    A non-numeric argument is an error, status 1, no unwind.
 *  - `break [n]` / `continue [n]`: unwind n loops (default 1);
 *    outside a loop, or n < 1 or non-numeric, an error,
 *    status 1, no unwind. `break` past the outermost loop
 *    simply leaves it.
 *  - `trap`: no arguments lists traps (trap_print());
 *    `trap action sig...` installs, `trap '' sig...` ignores,
 *    `trap - sig...` resets. Signals may be numbers, names with
 *    or without the SIG prefix, or EXIT/0. ERR/DEBUG/RETURN are
 *    not supported and are an error. See posix.h for when
 *    actions run.
 *  - `eval [args...]`: joins arguments with spaces and runs the
 *    result with run_line() in the current context; status is
 *    the evaluated program's, 0 for no arguments. Flow
 *    (return/break/continue) and `exit` inside propagate.
 *  - `exec [cmd [args...]]`: with a command, replaces the shell
 *    (crush_exec_replace(), exec.h); without, applies its
 *    redirections permanently and returns 0. Handled by the
 *    executor before redirection save/restore; run_builtin()
 *    still accepts it for direct callers.
 *  - `getopts optstring name [args...]`: one parsing step via
 *    crush_getopts() (posix.h); stores the option character in
 *    the named variable, status 0, or stores `?` and returns
 *    status 1 when options are exhausted. Without explicit
 *    args it parses the current positional parameters.
 *  - `export`/`readonly`/`local` accept `NAME` and `NAME=value`
 *    arguments; `export` alone lists exported variables,
 *    `readonly` alone lists readonly ones. `unset [-v] name...`
 *    removes variables, `unset -f name...` removes functions;
 *    unsetting a readonly variable is an error. `local` is
 *    only valid inside a function.
 *  - `source file [args...]` / `. file [args...]`: with args,
 *    pushes them as the file's positional parameters (pos_push())
 *    and restores the caller's afterwards; without args the
 *    file sees the caller's parameters unchanged (POSIX).
 *    `return` inside stops the file (run_script_file_ex()).
 *  - `type name...` reports, in resolution order: alias,
 *    abbreviation, special/regular builtin, function
 *    (function_print()), or $PATH location.
 *  - `command [-v|-V] name [args...]`: runs name skipping
 *    function lookup; `-v` prints how name would resolve
 *    (path, builtin or function name) with status 0, or prints
 *    nothing with status 1 when unresolvable; `-V` is the
 *    verbose form, like `type`.
 *  - `read [-r] [-p prompt] [name...]`: reads one line from
 *    stdin, splits it on $IFS into the named variables (last
 *    variable keeps the remainder), or into REPLY when no name
 *    is given. `-r` keeps backslashes literal; without it,
 *    backslash escapes the next character and backslash-newline
 *    continues the line. Status 0 on a line read, 1 on EOF
 *    before any input (variables still assigned what was read).
 *
 * The `crush` builtin has three forms:
 *  - `crush` — status summary (version, jobs, last status, trace).
 *  - `crush reload` — config_load(): config.json re-applied and
 *    startup.crush re-executed (interactive sessions; in a script
 *    it reloads the declarative layer only, as config_load() gates
 *    the script on g_interactive).
 *  - `crush config` — the interactive configurator
 *    (configurator.h), from inside the shell, exactly as
 *    `crush config` on the command line opens it. It only works
 *    as a lone foreground builtin on a terminal: in a pipeline,
 *    in the background or with redirections it runs in a child
 *    whose stdin/stdout are not the foreground terminal, and
 *    configurator_run_ex() refuses with status 1 instead of
 *    fighting the shell for the terminal. When the configurator
 *    saved anything (declarative settings or startup.crush
 *    extras), the builtin reloads through config_load() before
 *    returning, so the live shell — prompt, colours, icons,
 *    aliases from extras — reflects the change immediately,
 *    without a restart; the builtin's status is the
 *    configurator's status, not the reload script's. Quitting
 *    without saving reloads nothing. Anything else is a usage
 *    error: `usage: crush [config|reload]`, status 1.
 */
#ifndef CRUSH_BUILTINS_H
#define CRUSH_BUILTINS_H

/**
 * @brief One alias definition, in a singly linked list.
 *
 * `name` and `value` are owned by the list node. The list is kept
 * most-recent-first; redefining a name replaces its value in place.
 */
typedef struct Alias {
    char *name;         /**< Owned alias name (the word typed). */
    char *value;        /**< Owned replacement text. */
    struct Alias *next; /**< Next alias, or NULL at the tail. */
} Alias;

/** @brief Head of the alias list; prefer alias_get()/alias_set(). */
extern Alias *g_aliases;

/**
 * @brief NULL-terminated names of every builtin.
 *
 * Single source of truth shared by is_builtin(), the `help` builtin
 * and command completion (complete.h), so the three can never drift
 * apart. Includes the POSIX additions (break, continue, return,
 * shift, trap, eval, exec, getopts, local, readonly, command,
 * read, test, [, umask) alongside "ls" and "crush"; `type ls`
 * therefore reports a shell builtin, and syntax highlighting
 * (highlight.h) colours them all as builtins. Borrowed; do not
 * modify or free.
 */
extern const char *const builtin_names[];

/**
 * @brief Test whether a command name is a builtin.
 * @param name Command word after expansion; must not be NULL.
 * @return 1 if @p name is in @ref builtin_names, 0 otherwise.
 * @note This says nothing about shadowing: a function of the
 *       same name wins over a regular builtin at execution time.
 *       Use is_special_builtin() for the unshadowable set.
 */
int is_builtin(const char *name);

/**
 * @brief Test whether a command name is a POSIX special builtin.
 * @param name Command word after expansion; must not be NULL.
 * @return 1 for `: . break continue eval exec exit export
 *         readonly return set shift trap unset`, 0 otherwise.
 * @note Special builtins outrank functions, keep prefix
 *       assignments after they run, and abort a non-interactive
 *       shell on expansion/redirection errors. `source` is the
 *       crush spelling of `.` and is treated as special too.
 */
int is_special_builtin(const char *name);

/** @brief 1 for special + intrinsic regular builtins, which
 *         run without a PATH lookup even in POSIX mode. */
int is_intrinsic_builtin(const char *name);

/** @brief 1 for crush-only builtins (z, ls is not one, abbr,
 *         history, ...), which must not shadow PATH in POSIX
 *         mode. */
int is_crush_only_builtin(const char *name);

/** @brief Search @p path (or $PATH when NULL) for @p name.
 *         Caller frees; NULL when not found/executable. */
char *crush_search_path(const char *name, const char *path);

/** @brief Default PATH for `command -p` (confstr _CS_PATH). */
const char *crush_default_path(void);

/**
 * @brief Run a builtin by name.
 * @param argv Expanded, NULL-terminated argument vector;
 *             argv[0] is the builtin name. Borrowed: the builtin
 *             must not free or modify the strings.
 * @param argc Number of arguments, including argv[0].
 * @return The builtin's exit status (0 on success). Becomes
 *         `g_last_status`; `exit` additionally sets `g_should_exit`
 *         and `g_exit_code` for the main loop to act on;
 *         `break`/`continue`/`return` set g_flow (posix.h) for
 *         the executor to unwind. `ls` delegates to
 *         listing_run() and returns its status (0/1/2,
 *         listing.h); `crush config` delegates to
 *         configurator_run_ex() and returns its status (see the
 *         file brief for the reload-after-save rule). `exec`
 *         with a command only returns on failure (126/127).
 * @note Precondition: is_builtin(argv[0]) is true. Output goes to
 *       the current stdout/stderr, which the executor has already
 *       wired to pipes/redirections when running in a child. The
 *       line editor is never in raw mode while a builtin runs (it
 *       restores the terminal before returning each line), so
 *       `crush config` needs no editor save/restore around it; the
 *       configurator owns the terminal for its whole run and
 *       restores it on every exit path.
 */
int run_builtin(char **argv, int argc);

/**
 * @brief Look up an alias.
 * @param name Word to look up; must not be NULL.
 * @return Borrowed replacement text, or NULL if @p name is not an
 *         alias. The pointer is invalidated by alias_set() or
 *         alias_unset() on the same name.
 */
const char *alias_get(const char *name);

/**
 * @brief Define or redefine an alias.
 * @param name Alias name; copied.
 * @param value Replacement text; copied. May itself start with
 *              another alias name (chaining is resolved by
 *              alias_expand_line()).
 */
void alias_set(const char *name, const char *value);

/**
 * @brief Remove an alias.
 * @param name Alias name to remove.
 * @return 1 if an alias was removed, 0 if none existed.
 */
int alias_unset(const char *name);

/**
 * @brief Free the whole alias list (shell shutdown).
 */
void alias_free_all(void);

#endif /* CRUSH_BUILTINS_H */
