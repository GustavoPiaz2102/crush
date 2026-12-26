/**
 * @file highlight.h
 * @brief Syntax highlighting for the line being edited.
 *
 * The architecture allows this cleanly: the editor already redraws
 * the whole buffer on every keystroke (editor.c ed_refresh()), the
 * lexer already knows where every token starts and ends
 * (Token.start/end, lexer.h), and colours already have one
 * vocabulary (config_color_escape(), config.h). This module turns
 * a raw line into a list of styled byte ranges ("spans"); the
 * editor renders buffer + spans + ghost text (suggest.h) in one
 * refresh, and cursor maths are untouched because escapes are
 * zero-width. The one inherited limitation is the editor's: a line
 * that wraps the terminal width redraws imperfectly, highlighted
 * or not.
 *
 * Span rules, mirroring the language the lexer/parser accept:
 *  - Command position (start of line, after `|`, `&&`, `||`, `;`,
 *    `&` or a newline, skipping `VAR=value` prefixes, redirections
 *    and the `timeout N` / `sudo` / `command` / `env` prefixes
 *    completion also skips): the word is COMMAND, BUILTIN (in
 *    builtin_names, so `ls` and `crush` included), ALIAS
 *    (alias_get()), or INVALID when command checking is on and a
 *    plain literal name is neither builtin, alias, an executable
 *    path (contains `/`, access(X_OK), not a directory) nor found
 *    executable on $PATH. A command word containing quotes, `$`,
 *    globs or escapes cannot be judged statically and is COMMAND,
 *    never INVALID.
 *  - POSIX reserved words in command position (`if`/`then`/`elif`/
 *    `else`/`fi`, `for`/`while`/`until`/`do`/`done`, `case`/`esac`,
 *    `function`, `{`, `}`, `!`, and `in` after `for NAME` /
 *    `case WORD`) are KEYWORD, never INVALID; the word after an
 *    opener (`if`, `then`, `do`, `{`, `!`, …) is again in command
 *    position. The same word in argument position (`echo if`) is
 *    plain, exactly as POSIX only reserves it in command position.
 *    `name()` in command position is a function definition and
 *    reads as COMMAND. Planned POSIX builtins (`return`, `break`,
 *    `continue`, `local`, `trap`, `eval`, `exec`, `shift`,
 *    `getopts`) read as BUILTIN even before the core registers
 *    them in builtin_names, so they never flash INVALID.
 *  - `VAR=value` before the command is ASSIGNMENT (the whole word;
 *    a `$` inside the value still gets a VARIABLE sub-span).
 *  - Argument words starting with `-` (length > 1) are OPTION;
 *    other arguments are plain, except an unquoted argument that
 *    names an existing file or directory (leading `~/` expanded,
 *    no globbing) is PATH — underlined, fish-style — when path
 *    checking is on. Only words containing `/` or starting with
 *    `.`/`~` are stat'ed, to bound the per-keystroke cost.
 *  - Inside any word: single/double-quoted regions (quotes
 *    included, unterminated runs to end of line) are STRING;
 *    `$VAR`, `${...}` (nesting honoured), `$(...)` command
 *    substitution and `$((...))` arithmetic (balanced parentheses),
 *    backtick substitution, `$?`, `$$`, `$!`, `$#`, `$@`, `$*`,
 *    `$0`..`$9`
 *    are VARIABLE, inside double quotes and unquoted but never
 *    inside single quotes; a backslash escape outside single
 *    quotes is ESCAPE. Sub-spans replace the enclosing word's
 *    class for their byte range only.
 *  - `|`, `&&`, `||`, `;`, `&` are OPERATOR; redirection operators
 *    (fd digits included, from the token span) are REDIRECTION and
 *    their target word is plain/PATH as above; a bad redirection
 *    (`2>&file`) is INVALID. A `#` comment (lex_last_comment_start())
 *    is COMMENT to the end of the line.
 *
 * Performance contract: highlight_line() runs per keystroke, so it
 * must not fork, must not scan $PATH directories on every call
 * (cache the executable-name set, keyed by the $PATH string; a
 * stale cache after installing a program mid-session is
 * acceptable and refreshes when $PATH changes), and must bound
 * stat() calls as described above. With both check flags off it
 * is a pure function of the line (plus the alias/builtin tables),
 * which is how tests pin the span rules deterministically.
 *
 * Colours derive from the live theme so highlighting follows the
 * prompt instead of fighting it (highlight_class_escape()):
 * COMMAND/BUILTIN use g_cfg.color_ok (builtin bold), KEYWORD is
 * bold g_cfg.color_cwd (structural, like OPERATOR but heavier),
 * ALIAS
 * g_cfg.color_git, INVALID g_cfg.color_err with underline, STRING
 * g_cfg.color_time, VARIABLE g_cfg.color_user, OPERATOR and
 * REDIRECTION g_cfg.color_cwd (redirection bold), OPTION dim,
 * ASSIGNMENT g_cfg.color_host, PATH underline only, COMMENT and
 * ESCAPE dim, PLAIN no escape. $NO_COLOR / TERM=dumb disable all
 * of it through config_color_escape().
 */
#ifndef CRUSH_HIGHLIGHT_H
#define CRUSH_HIGHLIGHT_H

#include <stddef.h>

/** @brief Style class of one highlighted byte range. */
typedef enum {
    HIGHLIGHT_PLAIN = 0, /**< Ordinary text; no escape emitted. */
    HIGHLIGHT_COMMAND,   /**< External command in command position. */
    HIGHLIGHT_BUILTIN,   /**< Builtin in command position. */
    HIGHLIGHT_ALIAS,     /**< Alias in command position. */
    HIGHLIGHT_INVALID,   /**< Unknown command / bad redirection. */
    HIGHLIGHT_OPTION,    /**< Argument starting with `-`. */
    HIGHLIGHT_STRING,    /**< Quoted region, quotes included. */
    HIGHLIGHT_VARIABLE,  /**< $VAR and friends. */
    HIGHLIGHT_ESCAPE,    /**< Backslash escape outside single quotes. */
    HIGHLIGHT_OPERATOR,  /**< | && || ; & */
    HIGHLIGHT_REDIRECTION, /**< >, >>, <, 2>&1, &>file, ... */
    HIGHLIGHT_ASSIGNMENT,  /**< VAR=value before the command. */
    HIGHLIGHT_PATH,      /**< Argument naming an existing path. */
    HIGHLIGHT_COMMENT,   /**< # comment to end of line. */
    HIGHLIGHT_KEYWORD    /**< POSIX reserved word in command
                              position: if/then/fi, for/do/done,
                              case/esac, {, }, !, in, function. */
} HighlightClass;

/** @brief Optional, filesystem-touching checks for highlight_line(). */
enum {
    HIGHLIGHT_CHECK_COMMANDS = 1 << 0, /**< Mark unknown commands
                                            HIGHLIGHT_INVALID
                                            (uses the $PATH cache). */
    HIGHLIGHT_CHECK_PATHS = 1 << 1     /**< Underline existing-path
                                            arguments (bounded
                                            stat() calls). */
};

/**
 * @brief One styled byte range of the input line.
 *
 * [start, end) are byte offsets into the line highlight_line()
 * was given. Spans are sorted by start, never overlap, and never
 * cover whitespace between tokens; bytes in no span are PLAIN.
 */
typedef struct {
    int start;           /**< First byte of the range. */
    int end;             /**< Byte just past the range. */
    HighlightClass cls;  /**< Style class for the range. */
} HighlightSpan;

/**
 * @brief Result of highlighting one line.
 *
 * Zero-initialise before first use; release with highlight_free(),
 * which resets it to the zero state so it can be reused per
 * keystroke without reallocating from scratch.
 */
typedef struct {
    HighlightSpan *spans; /**< Owned array of spans, sorted. */
    int len;              /**< Number of spans. */
    int cap;              /**< Allocated capacity of @ref spans. */
} Highlight;

/**
 * @brief Compute highlight spans for a line being edited.
 * @param line Raw line, NUL-terminated, no trailing newline
 *             (embedded newlines from a multiline buffer are
 *             handled: a newline resets command position).
 *             Borrowed; must not be NULL.
 * @param flags Bitwise OR of HIGHLIGHT_CHECK_*; 0 for the pure,
 *             filesystem-free rules. The editor passes both flags
 *             when g_cfg.syntax_highlighting is on.
 * @param out Receives the spans; previous contents are released
 *             first, so pass a zeroed or reused Highlight. Caller
 *             owns it and must highlight_free() it.
 * @return Number of spans (== out->len); 0 for an empty line.
 * @note Does not consult g_cfg.syntax_highlighting or the
 *       terminal: whether highlighting is shown at all is the
 *       editor's decision. Alias/builtin classification reads the
 *       live tables, so a just-defined alias highlights at once.
 */
int highlight_line(const char *line, int flags, Highlight *out);

/**
 * @brief ANSI escape for one highlight class, from the live theme.
 * @param cls Class to style; HIGHLIGHT_PLAIN yields "".
 * @param buf Destination buffer; receives "" when the class is
 *             plain or colours are disabled ($NO_COLOR/TERM=dumb).
 * @param bufsz Size of @p buf; 64 bytes is always enough.
 * @note The mapping is documented in the file brief. The reset
 *       sequence is the renderer's job ("\033[0m" after the span),
 *       exactly as the prompt builder does it.
 */
void highlight_class_escape(HighlightClass cls, char *buf,
                            size_t bufsz);

/**
 * @brief Render a line with highlight escapes, ready to print.
 * @param line Raw line; borrowed, must not be NULL.
 * @param flags As highlight_line().
 * @param use_color 1 to embed escapes, 0 to return a plain copy.
 *             The editor passes 0 (or skips the call) when
 *             highlighting is off or stdout is not a terminal.
 * @return Newly allocated string, owned by the caller. Stripping
 *         the ANSI escapes from it reproduces @p line byte for
 *         byte — highlighting never adds, removes or reorders
 *         visible text, which the tests assert.
 * @note Convenience wrapper over highlight_line() +
 *       highlight_class_escape() for the editor's refresh path;
 *       ghost text (suggest.h) is appended by the editor after
 *       this string, styled with g_cfg.color_ghost, and is not
 *       part of the highlighted line.
 */
char *highlight_render(const char *line, int flags, int use_color);

/**
 * @brief Release a Highlight and reset it to the zero state.
 * @param h Highlight to free; safe on a zeroed struct and on NULL.
 */
void highlight_free(Highlight *h);

#endif /* CRUSH_HIGHLIGHT_H */
