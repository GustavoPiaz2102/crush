/**
 * @file lexer.h
 * @brief Tokeniser for one crush command line.
 *
 * The lexer splits a raw line into words and operators. Words are kept
 * RAW: quotes, backslash escapes, `$VAR`, `~` and glob characters are
 * preserved verbatim for the expander (see expand.h), which runs at
 * execution time so that `$?` and friends see up-to-date values.
 * A `#` at the start of a word begins a comment that ends the line.
 *
 * Every token also carries its exact byte span in the line
 * (Token.start/end), which is what syntax highlighting (highlight.h)
 * styles without re-lexing by hand; the comment, which produces no
 * token, is reported through lex_last_comment_start().
 */
#ifndef CRUSH_LEXER_H
#define CRUSH_LEXER_H

/**
 * @brief Kinds of token produced by lex_line().
 *
 * Redirection operators are distinct tokens (not words) so the
 * parser never has to re-inspect spelling. Every redirection form —
 * `>`, `>>`, `<`, `2>`, `1>&2`, `>&2`, `<&0`, `3>file`, `2>&-`,
 * `&>file`, `&>>file`, `>&file` — is decided here, once, and
 * described by the fd/append/input/from_fd fields of Token.
 */
typedef enum {
    T_WORD,       /**< A raw word; Token.text holds it. */
    T_PIPE,       /**< `|`  pipeline separator. */
    T_AND,        /**< `&&` run next pipeline only on success. */
    T_OR,         /**< `||` run next pipeline only on failure. */
    T_SEMI,       /**< `;`  unconditional separator. */
    T_AMP,        /**< `&`  run the pipeline in the background. */
    T_REDIR_FILE, /**< `>f`, `>>f`, `<f`, `2>f`, `3>f`, `&>f`, `>&f`:
                       the next T_WORD is the target file. Token.fd
                       is the descriptor to wire (1 for `&>`/`>&`,
                       which also merge stderr; see Token.both),
                       Token.append selects `>>`, Token.input
                       selects `<`. */
    T_REDIR_DUP,  /**< `2>&1`, `>&2`, `<&0`: dup Token.from_fd onto
                       Token.fd. Complete by itself, no target word. */
    T_REDIR_CLOSE,/**< `2>&-`, `>&-`, `<&-`: close Token.fd. */
    T_BAD_REDIR,  /**< `2>&file`, `<&file`: ambiguous redirect; the
                       parser reports a syntax error. */
    T_END         /**< End of input; always the last token. */
} TokType;

/**
 * @brief One lexical token.
 *
 * `text` is non-NULL only for T_WORD and is owned by the token array;
 * release the whole array with free_tokens(), never piecemeal.
 * The fd/append/input/from_fd/both fields are only meaningful for
 * the T_REDIR_* kinds and are zero otherwise.
 *
 * `start`/`end` are the token's exact byte span [start, end) in the
 * line passed to lex_line(): for a word, its raw bytes (quotes and
 * escapes included, so end - start == strlen(text)); for an
 * operator or redirection, the operator's own spelling including
 * any fd digits (`2>>` spans three bytes); for T_END,
 * start == end == strlen(line). Spans are in increasing order and
 * never overlap; bytes between spans are whitespace (or the
 * comment). Highlighting (highlight.h) is built on this.
 */
typedef struct {
    TokType type; /**< Token kind. */
    char *text;   /**< Raw word text for T_WORD, otherwise NULL. */
    int fd;       /**< T_REDIR_*: descriptor being redirected. */
    int from_fd;  /**< T_REDIR_DUP: descriptor to duplicate. */
    int append;   /**< T_REDIR_FILE: 1 for `>>` (append). */
    int input;    /**< T_REDIR_FILE: 1 for `<` (read), 0 for write. */
    int both;     /**< T_REDIR_FILE: 1 for `&>`/`>&` (stderr follows
                       stdout into the same file). */
    int start;    /**< Byte offset of the token in the line. */
    int end;      /**< Byte offset just past the token. */
} Token;

/**
 * @brief Tokenise one command line.
 * @param line Raw input line, without the trailing newline.
 *             Must not be NULL; may be empty or comment-only.
 * @param out_n Receives the number of tokens, including the final
 *              T_END. Must not be NULL.
 * @return Heap array of @p *out_n tokens, always terminated by a
 *         T_END token, owned by the caller. Release with
 *         free_tokens(). Never NULL (empty input yields just T_END).
 * @note Unterminated quotes are tolerated: the word simply runs to
 *       the end of the line and the expander treats it leniently.
 */
Token *lex_line(const char *line, int *out_n);

/**
 * @brief Free a token array returned by lex_line().
 * @param toks Array to free (may be NULL if @p n is 0).
 * @param n Number of tokens, as reported through lex_line()'s out_n.
 */
void free_tokens(Token *toks, int n);

/**
 * @brief Test whether a line is syntactically incomplete.
 * @param line Raw input line; must not be NULL.
 * @return 0 when the line is complete; otherwise the 1-based column
 *         where the incompleteness starts: an unterminated quote, a
 *         trailing backslash, or a trailing `|`, `&&`, `||` or
 *         redirection operator still waiting for its right-hand
 *         side. Comments and quoted text are honoured, so
 *         `echo '#'` and `echo hi # |` are complete.
 * @note The line editor uses this to show a continuation prompt;
 *       run_line() itself reports an incomplete line as a syntax
 *       error (status 2).
 */
int lex_line_incomplete(const char *line);

/**
 * @brief Source column of a token from the most recent lex_line().
 * @param index Token index in the array lex_line() returned.
 * @return 1-based column where that token starts
 *         (Token.start + 1), or 0 when unknown (index out of
 *         range). Kept for parser error messages; new code should
 *         read Token.start/end directly. The underlying array is
 *         replaced by every lex_line() call (single-threaded shell).
 */
int lex_token_column(int index);

/**
 * @brief Byte offset where the comment starts, if the last
 *        lex_line() call found one.
 * @return 0-based offset of the `#` that began the comment in the
 *         line most recently passed to lex_line(), or -1 when that
 *         line had no comment (a `#` inside quotes or mid-word is
 *         not a comment and does not count). The comment runs to
 *         the end of the line and produces no token, so this side
 *         channel is how highlighting (highlight.h) finds it.
 *         Reset by every lex_line() call; read it before lexing
 *         anything else (single-threaded shell).
 */
int lex_last_comment_start(void);

/**
 * @brief Human-readable name of a token type, for --trace and tests.
 * @param type Token kind to name.
 * @return Borrowed static string such as "T_PIPE"; never NULL.
 */
const char *token_type_name(TokType type);

#endif /* CRUSH_LEXER_H */
