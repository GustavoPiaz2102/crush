/**
 * @file builtins.h
 * @brief Shell builtins and the alias table.
 *
 * Builtins run inside the shell process when they form a whole
 * foreground pipeline without redirections, so `cd`, `export` and
 * friends can change shell state; inside a pipeline or in the
 * background they run in a forked child like external commands
 * (see exec_pipeline()).
 *
 * The builtin set:
 *  - navigation/environment: cd, pwd, export, unset, env
 *  - listing: ls (the pretty listing of listing.h; it shadows
 *    /usr/bin/ls in command position, as `timeout` shadows its
 *    coreutils namesake — /usr/bin/ls by path, or an `ls` alias,
 *    still reaches the external program)
 *  - output/control: echo, true, false, :, exit, help, type
 *  - jobs: jobs, fg, bg, kill, reap
 *  - aliases/history: alias, unalias, history
 *  - scripts/config: source (and `.`), crush, set, trace
 *
 * `timeout N cmd...` is not a builtin; it is a prefix recognised by
 * the executor (see exec.h). `set trace on|off` and `trace [on|off]`
 * both toggle the --trace diagnostics (`g_trace`).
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
 * apart. Includes "ls" and "crush"; `type ls` therefore reports a
 * shell builtin, and syntax highlighting (highlight.h) colours
 * both as builtins. Borrowed; do not modify or free.
 */
extern const char *const builtin_names[];

/**
 * @brief Test whether a command name is a builtin.
 * @param name Command word after expansion; must not be NULL.
 * @return 1 if @p name is in @ref builtin_names, 0 otherwise.
 */
int is_builtin(const char *name);

/**
 * @brief Run a builtin by name.
 * @param argv Expanded, NULL-terminated argument vector;
 *             argv[0] is the builtin name. Borrowed: the builtin
 *             must not free or modify the strings.
 * @param argc Number of arguments, including argv[0].
 * @return The builtin's exit status (0 on success). Becomes
 *         `g_last_status`; `exit` additionally sets `g_should_exit`
 *         and `g_exit_code` for the main loop to act on. `ls`
 *         delegates to listing_run() and returns its status
 *         (0/1/2, listing.h); `crush config` delegates to
 *         configurator_run_ex() and returns its status (see the
 *         file brief for the reload-after-save rule).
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
