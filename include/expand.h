/**
 * @file expand.h
 * @brief Word expansion: quotes, escapes, variables, tilde and glob.
 *
 * Expansion runs at execution time, once per command, on the raw
 * words the parser preserved. Rules, in order:
 *
 *  1. A leading `~` or `~/...` becomes the home directory.
 *  2. Single quotes are literal; double quotes allow `$` expansion
 *     and `\"`, `\$`, `\\` escapes; a backslash outside quotes
 *     quotes the next character. Quote characters are removed.
 *  3. `$VAR` and `${VAR}` expand from the environment (unset means
 *     empty), as do `${VAR:-default}`, `${VAR-default}`,
 *     `${VAR:=default}`, `${VAR=default}`, `${VAR:+alt}`,
 *     `${VAR+alt}` and `${#VAR}` (length); `$?` is the last exit
 *     status (`g_last_status`), `$$`
 *     is the shell's own pid (`g_shell_pid`), `$!` is the last
 *     background job's pid (`g_last_bg_pid`, jobs.h), and the
 *     positional parameters `$0`..`$n`, `$#`, `$@` and `$*` come
 *     from g_script_name / g_script_argv / g_script_argc below.
 *  4. Unquoted `*`, `?` and `[...]` glob against the filesystem.
 *     A pattern with no matches is left as-is, literally.
 *
 * There is deliberately NO word splitting after expansion and no
 * command substitution: one raw word yields one word, except that
 * globbing may yield several.
 */
#ifndef CRUSH_EXPAND_H
#define CRUSH_EXPAND_H

#include "util.h"

/**
 * @brief Script positional parameters: `$0`, `$1`..`$n`, `$#`, `$@`.
 *
 * Assigned by the REPL before running a script or a `-c` command
 * (borrowed pointers into argv; the REPL keeps ownership) and saved
 * and restored around `source file args...` by that builtin.
 * `g_script_argv[0]` is `$1`; `g_script_name` is `$0` (NULL means
 * the shell name). Defined in repl.c, with weak fallbacks in
 * expand.c so the expander can link without the REPL.
 */
extern char *g_script_name;  /**< `$0`: script path or `-c` name. */
extern char **g_script_argv; /**< `$1`..`$n`, borrowed from argv. */
extern int g_script_argc;    /**< `$#`: number of positional args. */

/**
 * @brief Expand one raw word into zero or more final words.
 * @param raw Raw word as stored in the AST; must not be NULL.
 * @return Vector of expanded words, owned by the caller; release
 *         with sv_free(). Normally exactly one word; several when a
 *         glob matches multiple paths (sorted by glob()).
 * @note An empty result is possible only in theory (glob with
 *       matches always yields at least one); callers should still
 *       handle len == 0, as exec_pipeline() does.
 */
StrVec expand_word(const char *raw);

/**
 * @brief Expand a raw word where exactly one result is required.
 * @param raw Raw word, typically a redirection target.
 * @return First expanded word as a newly allocated string, owned by
 *         the caller; "" if expansion produced nothing. Extra glob
 *         matches are discarded.
 */
char *expand_one(const char *raw);

/**
 * @brief Expand a raw word as an assignment value: never glob.
 * @param raw Raw value text (the part after `VAR=`); must not be NULL.
 * @return Expanded value as a newly allocated string, owned by the
 *         caller. Quotes, `$` expansion and a leading `~` work as in
 *         expand_one(), but glob characters stay literal, so
 *         `VAR=*.c` assigns the pattern, not the matches.
 */
char *expand_value(const char *raw);

/**
 * @brief Expand an array of raw words, appending to a vector.
 * @param raw Raw words, e.g. Command.argv; borrowed, not modified.
 * @param n Number of raw words.
 * @param out Vector to append expanded words to (zero-initialised
 *            or previously used); owns everything appended.
 * @note This is how a Command's argv becomes an exec-ready argv:
 *       glob results splice in place, preserving order.
 */
void expand_words(char **raw, int n, StrVec *out);

/**
 * @brief Expand a leading `~` / `~/` in a path to the home directory.
 * @param path Path to expand; must not be NULL.
 * @return Newly allocated path, owned by the caller; a copy of
 *         @p path unchanged when it does not start with `~` or when
 *         no home directory can be determined.
 * @note For config/history paths read from files, where full word
 *       expansion (quotes, glob) would be wrong.
 */
char *expand_tilde(const char *path);

/**
 * @brief Perform alias substitution on every command word of a line.
 * @param line Raw input line; must not be NULL.
 * @return Newly allocated line with each command word replaced by
 *         its alias value (see builtins.h), owned by the caller.
 *         When no alias applies, a copy of @p line. Command words
 *         are those at the start of the line and after |, ;, &,
 *         &&, || or a newline (skipping VAR=value prefixes and
 *         redirections); arguments, redirection targets and quoted
 *         or commented text are never expanded. Substitution chains
 *         recursively, a name already expanded in the current
 *         command is not expanded again (so `alias ls='ls -l'`
 *         terminates), and an alias value ending in a blank makes
 *         the following word eligible too.
 * @note Runs before lexing, on raw text, like POSIX shells. An
 *       alias defined earlier in the same line does not apply to
 *       that line, matching bash.
 */
char *alias_expand_line(const char *line);

#endif /* CRUSH_EXPAND_H */
