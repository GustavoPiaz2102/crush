/**
 * @file expand.h
 * @brief Word expansion: quotes, variables, substitution,
 *        arithmetic, tilde, field splitting and glob.
 *
 * Expansion runs at execution time, once per command, on the raw
 * words the parser preserved. For a command word the POSIX order
 * is:
 *
 *  1. A leading `~` or `~/...` (or `~user`) becomes a home
 *     directory. In an assignment value, `~` after the `=` and
 *     after each unquoted `:` expands too (`PATH=~/bin:$PATH`).
 *  2. Parameter expansion: `$VAR`, `${VAR}`, the `${VAR:-word}`
 *     family (`-`, `:-`, `=`, `:=`, `+`, `:+`, `?`, `:?`),
 *     `${#VAR}` (length), and the pattern-removal / replacement
 *     / substring forms `${VAR#pat}`, `${VAR##pat}`,
 *     `${VAR%pat}`, `${VAR%%pat}`, `${VAR/pat/repl}`,
 *     `${VAR//pat/repl}`, `${VAR:offset[:length]}`. Special
 *     parameters: `$?` last status, `$$` shell pid, `$!` last
 *     background pid, `$#` parameter count, `$0`..`$n` positional
 *     parameters (posix.h), `$@`/`$*`, `$-` option flags.
 *     Variables read the table in posix.h, not bare getenv(), so
 *     unexported variables expand and `local` shadowing works.
 *     With `set -u`, expanding an unset variable (or an unset
 *     $1..$9 written literally) is an error, except inside the
 *     `${VAR-word}` family and for `$@`/`$*` with no parameters.
 *  3. Command substitution: `$(...)` and backquotes run the
 *     enclosed program in a subshell (exec_capture(), exec.h),
 *     capture its stdout and strip trailing newlines. Nesting,
 *     quotes and here-docs inside work because the lexer scanner
 *     (lex_scan_dollar_paren()) finds the true end. Inside
 *     backquotes, `\$`, \` and `\\` lose the backslash before
 *     the enclosed text is parsed; other backslashes stay.
 *  4. Arithmetic expansion: `$((expr))` (expand_arith()).
 *  5. Field splitting, ONLY when the wordsplit option is on
 *     (`set -o wordsplit`, posix.h): unquoted expansion results
 *     split on $IFS. The default remains crush's historical
 *     no-splitting: one raw word yields one word, an unquoted
 *     empty expansion yields one empty word, and existing
 *     scripts do not change meaning. Two POSIX behaviours apply
 *     in both modes because they are about quoting, not
 *     splitting: `"$@"` yields one field per positional
 *     parameter (zero fields when there are none), and `"$*"`
 *     joins them with the first character of $IFS.
 *  6. Pathname expansion: unquoted `*`, `?` and `[...]` glob
 *     against the filesystem (suppressed by `set -f`). A pattern
 *     with no matches is left as-is, literally. Glob characters
 *     that came from quotes or expansions never glob.
 *  7. Quote removal: single quotes are literal; double quotes
 *     allow `$`/backquote expansion and `\"`, `\$`, `\\`, \` and
 *     backslash-newline escapes; a backslash outside quotes
 *     quotes the next character.
 *
 * Which steps apply depends on context, selected with
 * ExpandFlags: command words and `for` word lists get tilde,
 * splitting (when enabled) and glob; assignment values get
 * tilde only; redirection targets get tilde and must yield
 * exactly one field; case subjects get tilde only; case patterns
 * and `${VAR#pat}` pattern parts go through expand_pattern();
 * here-doc bodies go through expand_heredoc().
 *
 * Expansion can fail: `set -u` violation, `${VAR:?msg}`,
 * arithmetic error (division by zero, bad constant, syntax),
 * bad substitution. The failing function prints one
 * `crush: ...` diagnostic and returns -1; the executor then
 * does not run the command and reports status 1 (and, for a
 * special builtin in a non-interactive shell, exits, per POSIX).
 * Command substitution failure is not an expansion failure: the
 * captured text is used and the substitution's status is
 * reported through ExpandResult, becoming the command's status
 * only when the command has no command name (assignment-only or
 * redirection-only), as in `x=$(false); echo $?` printing 1.
 */
#ifndef CRUSH_EXPAND_H
#define CRUSH_EXPAND_H

#include "posix.h"
#include "util.h"

/**
 * @brief Which expansion steps a context applies (see file brief).
 *
 * Tilde, parameter, command and arithmetic expansion and quote
 * removal always happen; these flags gate the steps that differ
 * by context. EXPAND_SPLIT is a request, honoured only when the
 * wordsplit option is on — callers pass it for command words
 * unconditionally and the option decides, so the default
 * no-splitting behaviour cannot be broken by a caller forgetting
 * to check. EXPAND_GLOB is likewise suppressed by `set -f`.
 */
typedef enum {
    EXPAND_GLOB = 1,  /**< Pathname expansion on unquoted patterns. */
    EXPAND_SPLIT = 2  /**< Field splitting on $IFS (option-gated). */
} ExpandFlags;

/**
 * @brief Result of expanding one or more raw words.
 *
 * Zero-initialise or let the expand_*_ex() functions fill it;
 * release with expand_result_free(). `fields` holds the final
 * words in order. `had_subst`/`subst_status` report the last
 * command substitution performed anywhere in the expansion,
 * which the executor needs for assignment-only status.
 */
typedef struct {
    StrVec fields;    /**< Expanded fields, owned. */
    int had_subst;    /**< A $(...)/backquote ran. */
    int subst_status; /**< Its exit status, when had_subst. */
} ExpandResult;

/**
 * @brief Free an ExpandResult and reset it to the zero state.
 * @param r Result to release; NULL is a safe no-op, and freeing
 *          an already-freed result is a safe no-op.
 */
void expand_result_free(ExpandResult *r);

/**
 * @brief Expand one raw word into zero or more fields.
 * @param raw Raw word as stored in the AST; must not be NULL.
 * @param flags ExpandFlags for this context.
 * @param out Receives the fields; previous contents are
 *            discarded (pass a zeroed or freed ExpandResult).
 *            On error it is left freed/zeroed.
 * @return 0 on success, -1 on an expansion error (diagnostic
 *         already printed; see file brief).
 * @note Zero fields is a normal outcome: `"$@"` with no
 *       parameters, or an unquoted empty expansion with word
 *       splitting on. Callers must handle fields.len == 0.
 */
int expand_word_ex(const char *raw, int flags, ExpandResult *out);

/**
 * @brief Expand an array of raw words, appending fields in order.
 * @param raw Raw words, e.g. Command.argv; borrowed, not modified.
 * @param n Number of raw words.
 * @param flags ExpandFlags applied to every word.
 * @param out Result to append to (zero-initialised or previously
 *            used); subst_status/had_subst are updated to the
 *            last substitution in any word.
 * @return 0 on success, -1 on the first expansion error
 *         (diagnostic printed; fields appended so far stay in
 *         @p out for the caller to free, but must not be run).
 * @note This is how a Command's argv becomes an exec-ready argv:
 *       glob and `"$@"` results splice in place, preserving order.
 */
int expand_words_ex(char **raw, int n, int flags, ExpandResult *out);

/**
 * @brief Expand a raw word where exactly one field is required.
 * @param raw Raw word, typically a redirection target or case
 *            subject; tilde expansion applies, splitting and
 *            glob do not, per POSIX — a glob pattern in a
 *            redirection target stays literal (`> *.txt` creates
 *            a file named `*.txt`). This replaces the historical
 *            expand_one() behaviour of globbing and taking the
 *            first match.
 * @param out Receives the single field as a newly allocated
 *            string, owned by the caller. On error *out is NULL.
 * @param subst_status When non-NULL, receives the last command
 *            substitution's status, or -1 when none ran.
 * @return 0 on success, -1 on an expansion error or when the
 *         expansion yields zero or several fields (only
 *         possible via `"$@"`); diagnostic already printed.
 */
int expand_one_ex(const char *raw, char **out, int *subst_status);

/**
 * @brief Expand a raw word as an assignment value: never split
 *        or glob.
 * @param raw Raw value text (the part after `VAR=`); must not be
 *            NULL.
 * @param out Receives the expanded value, owned by the caller.
 *            On error *out is NULL.
 * @param subst_status When non-NULL, receives the last command
 *            substitution's status, or -1 when none ran. This is
 *            what makes `x=$(false)` report status 1.
 * @return 0 on success, -1 on an expansion error.
 * @note Tilde expands at the start and after each unquoted `:`,
 *       so `PATH=~/bin:$PATH` and `x=a:~/b` work. `"$@"` in a
 *       value joins with spaces (there is one field by
 *       definition).
 */
int expand_value_ex(const char *raw, char **out, int *subst_status);

/**
 * @brief Expand a raw word into a shell pattern.
 * @param raw Raw pattern: a case arm pattern or the pattern part
 *            of `${VAR#pat}` and friends. Must not be NULL.
 * @param out Receives the pattern, owned by the caller, ready
 *            for pattern_match(): tilde, parameter, command and
 *            arithmetic expansion and quote removal have run,
 *            and characters that were quoted (or came from an
 *            expansion) are backslash-escaped so they match
 *            literally, while unquoted `*`, `?` and `[...]`
 *            stay active. No splitting or globbing.
 * @return 0 on success, -1 on an expansion error.
 */
int expand_pattern(const char *raw, char **out);

/**
 * @brief Match a string against a shell pattern.
 * @param pattern Pattern as produced by expand_pattern()
 *                (backslash escapes the next character).
 * @param string String to test; must not be NULL.
 * @return 1 when the whole string matches, 0 otherwise.
 *         fnmatch() semantics without FNM_PATHNAME: `*` and `?`
 *         match `/` and leading dots, `[...]` supports ranges,
 *         negation as `[!...]` and POSIX character classes
 *         such as `[[:alpha:]]`. Used by `case` and the
 *         `${VAR#pat}` family; the pattern-removal forms try
 *         prefixes/suffixes shortest-first or longest-first
 *         according to the operator, using this matcher.
 */
int pattern_match(const char *pattern, const char *string);

/**
 * @brief Expand a here-doc body.
 * @param body Raw body text from the Redir; must not be NULL.
 * @param expand_body 1 to perform parameter, command and
 *            arithmetic expansion (unquoted delimiter), 0 to
 *            return the body literally (quoted delimiter).
 * @param out Receives the text to feed the command, owned by
 *            the caller. On error *out is NULL.
 * @return 0 on success, -1 on an expansion error.
 * @note In an expanding body there is no quote removal, tilde
 *       expansion, splitting or globbing; a backslash keeps its
 *       special meaning only before `$`, backquote, `\` and
 *       newline (line continuation), and is literal otherwise.
 *       Newlines in the body are preserved exactly.
 */
int expand_heredoc(const char *body, int expand_body, char **out);

/**
 * @brief Expand text as if it were inside double quotes.
 * @param raw Raw text; must not be NULL.
 * @param out Receives the expanded text, owned by the caller.
 *            On error *out is NULL.
 * @return 0 on success, -1 on an expansion error.
 * @note Backs the PS4 xtrace prefix and the message word of
 *       `${VAR:?msg}`: parameter, command and arithmetic
 *       expansion run, `\"`/`\$`/`\\`/backquote escapes are
 *       honoured, everything else (including spaces and glob
 *       characters) is literal, and the result is one string.
 */
int expand_dquoted(const char *raw, char **out);

/**
 * @brief Evaluate an arithmetic expression (`$((expr))` core).
 * @param expr Raw expression text (the part inside `$(( ))`);
 *             must not be NULL. Parameter, command and nested
 *             arithmetic expansion run on it first, as POSIX
 *             requires, so `$(( $x + $(echo 1) ))` works.
 * @param out Receives the value on success.
 * @return 0 on success, -1 on an error (diagnostic printed):
 *         syntax error, division or remainder by zero, invalid
 *         octal constant (`08`), assignment to a readonly or
 *         non-name, or — under `set -u` — a bare unset variable.
 * @note Signed 64-bit arithmetic (long long); overflow wraps
 *       (two's complement) rather than invoking UB, which the
 *       implementation must arrange with unsigned arithmetic
 *       internally. Operators, tightest last: postfix `++`/`--`
 *       and prefix `++`/`--` (bash; harmless to accept),
 *       unary `+ - ! ~`, `* / %`, `+ -`, `<< >>`,
 *       `< <= > >=`, `== !=`, `&`, `^`, `|`, `&&`, `||`,
 *       `cond ? a : b`, assignments `= += -= *= /= %= <<= >>=
 *       &= ^= |=`, and comma. Bare names dereference variables
 *       recursively (a variable whose value is itself an
 *       expression is re-evaluated, depth-capped); an unset or
 *       empty variable is 0 (unless `set -u`). Constants are
 *       decimal, `0x` hex, leading-`0` octal, and `base#digits`
 *       (bash). Assignments and `++`/`--` write through
 *       var_set(), so they persist (and respect readonly/local)
 *       except inside a subshell or command substitution, where
 *       the fork confines them naturally. Short-circuiting
 *       `&&`, `||` and `?:` do not evaluate the untaken side,
 *       including its assignments and divisions.
 */
int expand_arith(const char *expr, long long *out);

/* ------------------------------------------------------------------ */
/* Compatibility wrappers (pre-POSIX signatures)                       */
/*                                                                     */
/* Kept for callers that cannot report expansion errors. New code    */
/* uses the _ex forms so `set -u` and arithmetic errors abort the    */
/* command instead of silently expanding to something.               */
/* ------------------------------------------------------------------ */

/**
 * @brief Expand one raw word into zero or more final words.
 * @param raw Raw word as stored in the AST; must not be NULL.
 * @return Vector of expanded words, owned by the caller; release
 *         with sv_free(). Globbing applies; field splitting
 *         applies only when the wordsplit option is on. On an
 *         expansion error, an empty vector (diagnostic printed).
 */
StrVec expand_word(const char *raw);

/**
 * @brief Expand a raw word where exactly one result is required.
 * @param raw Raw word, typically a redirection target.
 * @return First expanded word as a newly allocated string, owned
 *         by the caller; "" on error or empty expansion.
 */
char *expand_one(const char *raw);

/**
 * @brief Expand a raw word as an assignment value: never glob.
 * @param raw Raw value text (the part after `VAR=`); must not be NULL.
 * @return Expanded value as a newly allocated string, owned by
 *         the caller; "" on an expansion error.
 */
char *expand_value(const char *raw);

/**
 * @brief Expand an array of raw words, appending to a vector.
 * @param raw Raw words, e.g. Command.argv; borrowed, not modified.
 * @param n Number of raw words.
 * @param out Vector to append expanded words to (zero-initialised
 *            or previously used); owns everything appended.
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
 * @brief Perform alias substitution on every command word of a program.
 * @param line Raw program text (any number of lines); must not
 *             be NULL.
 * @return Newly allocated text with each command word replaced
 *         by its alias value (see builtins.h), owned by the
 *         caller. When no alias applies, a copy of @p line.
 * @note Runs before lexing, on raw text, like POSIX shells. An
 *       alias defined earlier in the same program does not apply
 *       to that program, matching bash. Command positions are:
 *       the start of the program and after `|`, `;`, `&`, `&&`,
 *       `||`, a newline, `then`, `do`, `else`, `elif`, `{`,
 *       `(`, `!` and a case arm's `)` — skipping `VAR=value`
 *       prefixes and redirections, and honouring the
 *       trailing-blank rule. Never expanded: arguments,
 *       redirection targets and here-doc delimiters, here-doc
 *       bodies (copied byte-for-byte), case subjects and
 *       patterns, `for` variables and word lists, function
 *       names, reserved words themselves, and quoted or
 *       commented text. Command positions inside `$(...)` and
 *       backquotes DO expand, as in bash; arithmetic `$((...))`
 *       contents do not. Substitution chains recursively; a
 *       name already expanded in the current command is not
 *       expanded again, so `alias ls='ls -l'` terminates.
 */
char *alias_expand_line(const char *line);

#endif /* CRUSH_EXPAND_H */
