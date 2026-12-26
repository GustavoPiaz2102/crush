/**
 * @file complete.h
 * @brief Tab-completion engine, independent of the line editor.
 *
 * Given the line being edited and the cursor position, produce the
 * candidates for the word under the cursor and the byte range a
 * chosen candidate should replace. The editor (editor.h) decides
 * how to present them (insert the common prefix, list on second
 * Tab); this module only computes them, which keeps it unit-testable
 * without a terminal. Each candidate also carries a CompletionKind
 * so the editor's pretty candidate listing (listing.h) can icon
 * and colour directories, files, commands, variables and jobs
 * differently without re-deriving the context.
 *
 * Context rules:
 *  - First word of a command (start of line, or after `|`, `;`,
 *    `&&`, `||`, `&`, skipping `VAR=value` prefixes and the
 *    `timeout`/`sudo`/`command`/`env`/`exec` prefixes, and after
 *    the POSIX openers `if`/`then`/`elif`/`else`/`while`/`until`/
 *    `do`/`{`/`!`): builtin names (including `ls` and `crush`),
 *    POSIX reserved words, alias names and executables
 *    found on $PATH — or filesystem paths when the word already
 *    contains a `/`. Inside `$(...)` and backticks the same
 *    command completion applies; inside `$((...))` bare variable
 *    names are offered instead.
 *  - Starter specs with descriptions: `git` subcommands and
 *    branch names after checkout/switch/merge/rebase (read from
 *    .git/refs, no fork), the `crush` subcommands
 *    `config`/`reload`/`doctor`, `kill` signals, `set` options
 *    and `history clear`, so the configurator and doctor are
 *    discoverable from inside the shell.
 *  - After `cd`/`z`: directories only (`z` also offers the known
 *    directories from the frecency store). After
 *    `export`/`unset`: environment variable names.
 *  - A word starting with `$`: environment variable names (plus
 *    the special parameters). A word starting with `%`: job ids.
 *  - Anything else: filesystem paths relative to the word's
 *    directory part; directories get a trailing `/`. Hidden files
 *    are offered only when the typed prefix starts with `.`.
 *
 * Candidates replace the whole word range, are sorted with
 * duplicates removed (kinds travel with their candidate through
 * the sort; on a duplicate the first kind wins, so a name that is
 * both a builtin and a $PATH executable reads as a builtin), and
 * shell-special characters in file names are backslash-escaped so
 * an inserted candidate stays one word.
 *
 * Completion honours `g_cfg.completion`: when disabled,
 * complete_line() always reports no candidates, so Tab can never
 * accept or be confused with autosuggestion ghost text
 * (suggest.h), which is never a completion input. Descriptions
 * for the menu are exposed through completion_descriptions().
 */
#ifndef CRUSH_COMPLETE_H
#define CRUSH_COMPLETE_H

#include "util.h"

/**
 * @brief What one completion candidate is, for presentation.
 *
 * Parallel to Completion.candidates: kinds[i] describes
 * candidates[i]. The editor maps these to icons/colours through
 * listing_format_candidate() (listing.h); nothing else may depend
 * on the numeric values.
 */
typedef enum {
    COMPLETION_UNKNOWN = 0, /**< Unclassified (legacy/zeroed). */
    COMPLETION_COMMAND,     /**< Executable found on $PATH. */
    COMPLETION_BUILTIN,     /**< Builtin name. */
    COMPLETION_ALIAS,       /**< Alias name. */
    COMPLETION_SUBCOMMAND,  /**< `crush config` / `crush reload`. */
    COMPLETION_DIRECTORY,   /**< Directory (trailing `/`). */
    COMPLETION_FILE,        /**< Non-directory filesystem path. */
    COMPLETION_VARIABLE,    /**< $VAR or export/unset name. */
    COMPLETION_JOB,         /**< %job id. */
    COMPLETION_KEYWORD      /**< POSIX reserved word: if/for/case… */
} CompletionKind;

/**
 * @brief Result of one completion attempt.
 *
 * Zero-initialise before first use; release with completion_free(),
 * which resets it to the zero state so it can be reused.
 */
typedef struct {
    StrVec candidates;  /**< Owned candidate replacements, sorted,
                             duplicates removed. Each replaces the
                             whole word range below, not just the
                             typed prefix. */
    int replace_start;  /**< Byte offset in the line where the word
                             being completed starts. */
    int replace_end;    /**< Byte offset just past the word (the
                             cursor, unless mid-word completion
                             extends it). */
    char *common_prefix; /**< Owned longest prefix shared by all
                              candidates, or NULL when there are
                              none. What a first Tab inserts. */
    CompletionKind *kinds; /**< Owned array parallel to candidates:
                              kinds[i] is candidates.items[i]'s
                              kind. NULL only when there are no
                              candidates. Freed by
                              completion_free(). */
} Completion;

/**
 * @brief Compute completions for the word at the cursor.
 * @param line Line being edited, NUL-terminated, no newline.
 * @param cursor Byte offset of the cursor within @p line
 *               (0..strlen(line)).
 * @param out Receives the result; previous contents are released
 *            first, so pass a zeroed or reused Completion. Caller
 *            owns it and must completion_free() it. On return,
 *            out->kinds has exactly out->candidates.len entries
 *            whenever that count is non-zero.
 * @return Number of candidates found (== out->candidates.len);
 *         0 when nothing matches or completion is disabled.
 */
int complete_line(const char *line, int cursor, Completion *out);

/**
 * @brief Longest common prefix of a set of candidates.
 * @param candidates Candidate strings; borrowed, not modified.
 * @return Newly allocated prefix, owned by the caller; "" when the
 *         vector is empty or the candidates share nothing. For a
 *         single candidate, a copy of that candidate.
 */
char *completion_common_prefix(const StrVec *candidates);

/**
 * @brief Descriptions parallel to the last complete_line() result.
 * @return Borrowed array of borrowed strings, parallel to the
 *         candidates of the most recent complete_line() call:
 *         entry i describes candidates[i], or is NULL when that
 *         candidate has no description. NULL when the last result
 *         was empty. Valid only until the next complete_line() or
 *         completion_free() call, so callers that keep a menu
 *         across keystrokes must copy what they need.
 * @note This is the single declaration of the accessor defined in
 *       complete.c; the editor includes it through crush.h
 *       instead of declaring its own extern.
 */
const char *const *completion_descriptions(void);

/**
 * @brief Release a Completion and reset it to the zero state.
 * @param c Completion to free; safe on a zeroed struct and on NULL.
 *          Frees the candidates, the common prefix and the kinds
 *          array.
 */
void completion_free(Completion *c);

#endif /* CRUSH_COMPLETE_H */
