/**
 * @file lexer.h
 * @brief Tokeniser for a crush program (one line or many).
 *
 * The lexer splits raw program text into words and operators.
 * Words are kept RAW: quotes, backslash escapes, `$VAR`, `$(...)`,
 * `$((...))`, backquotes, `~` and glob characters are preserved
 * verbatim for the expander (see expand.h), which runs at
 * execution time so that `$?` and friends see up-to-date values.
 * A `#` at the start of a word begins a comment that runs to the
 * end of the physical line.
 *
 * Newlines are significant in the POSIX grammar (they terminate
 * commands, separate `then`/`do` bodies and trigger here-doc body
 * collection), so lex_program() emits T_NEWLINE tokens instead of
 * treating `\n` as blank space. The old single-line entry point,
 * lex_line(), is kept for the line editor and highlighting, which
 * only ever hold one physical line (possibly with embedded
 * newlines from continuation joining).
 *
 * Reserved words (`if`, `then`, `fi`, `for`, `do`, `done`,
 * `while`, `until`, `case`, `esac`, `in`, `{`, `}`, `!`) are NOT
 * distinct tokens: POSIX recognises them only in command
 * position, so `echo if` and `echo {` keep them as plain
 * arguments. They arrive as T_WORD and the parser (parser.h)
 * interprets them contextually. `(` and `)` ARE operators
 * everywhere outside quotes/expansions (subshells, function
 * definitions, case patterns), so `echo a(b)` is a syntax error,
 * as in POSIX shells.
 *
 * Here-documents: `<<EOF`, `<<-EOF`, `<<'EOF'`, `3<<EOF` and the
 * here-string `<<<word` produce T_REDIR_HEREDOC / T_REDIR_HERESTRING
 * tokens. For a here-doc the delimiter word is consumed by the
 * lexer itself (it is not a separate T_WORD): the token records
 * the delimiter with quotes removed, whether the body expands,
 * and whether leading tabs are stripped. Bodies are collected
 * when the newline ending the command line is reached, in the
 * order the operators appeared, so
 * `cat <<A; cat <<B` reads body A first, then body B. Body lines
 * are stored raw (tab stripping for `<<-` already applied,
 * expansion NOT yet done: `$VAR` in a body must see the values
 * current when the command runs, e.g. inside a loop or function).
 *
 * Every token also carries its exact byte span in the source
 * (Token.start/end) and its 1-based physical line (Token.line),
 * which syntax highlighting (highlight.h), parser error messages
 * and `$LINENO` are built on. The comment, which produces no
 * token, is reported through lex_last_comment_start().
 */
#ifndef CRUSH_LEXER_H
#define CRUSH_LEXER_H

#include <stddef.h>

/**
 * @brief Kinds of token produced by lex_program() / lex_line().
 *
 * Redirection operators are distinct tokens (not words) so the
 * parser never has to re-inspect spelling. Every redirection form —
 * `>`, `>>`, `<`, `<>`, `>|`, `2>`, `1>&2`, `>&2`, `<&0`, `3>file`,
 * `2>&-`, `&>file`, `&>>file`, `>&file`, `<<EOF`, `<<-EOF`,
 * `<<'EOF'`, `<<<word` — is decided here, once, and described by
 * the fd/append/input/from_fd/both/read_write/clobber fields of
 * Token (plus delim/expand_body/strip_tabs for here-docs).
 */
typedef enum {
    T_WORD,       /**< A raw word; Token.text holds it. Reserved
                       words arrive as T_WORD too (see file brief). */
    T_PIPE,       /**< `|`  pipeline separator. */
    T_AND,        /**< `&&` run next pipeline only on success. */
    T_OR,         /**< `||` run next pipeline only on failure. */
    T_SEMI,       /**< `;`  unconditional separator. */
    T_DSEMI,      /**< `;;` end of a case arm. */
    T_SEMI_AND,   /**< `;&` case arm: fall through to the next arm
                       body without testing its patterns (bash). */
    T_DSEMI_AND,  /**< `;;&` case arm: keep testing later patterns
                       (bash). */
    T_AMP,        /**< `&`  run the preceding and-or list in the
                       background. */
    T_NEWLINE,    /**< `\n` command terminator; also the point at
                       which pending here-doc bodies are read. */
    T_LPAREN,     /**< `(` subshell / function definition / case
                       pattern opener. */
    T_RPAREN,     /**< `)` subshell closer / case pattern end. */
    T_REDIR_FILE, /**< `>f`, `>>f`, `<f`, `<>f`, `>|f`, `2>f`,
                       `3>f`, `&>f`, `>&f`: the next T_WORD is the
                       target file. Token.fd is the descriptor to
                       wire (1 for `&>`/`>&`, which also merge
                       stderr; see Token.both), Token.append
                       selects `>>`, Token.input selects `<`,
                       Token.read_write selects `<>` (O_RDWR),
                       Token.clobber selects `>|` (override
                       `set -C` noclobber for this one file). */
    T_REDIR_DUP,  /**< `2>&1`, `>&2`, `<&0`: dup Token.from_fd onto
                       Token.fd. Complete by itself, no target word. */
    T_REDIR_CLOSE,/**< `2>&-`, `>&-`, `<&-`: close Token.fd. */
    T_REDIR_HEREDOC,
                  /**< `<<EOF`, `<<-EOF`, `<<'EOF'`, `3<<EOF`:
                       complete by itself (the delimiter word is
                       consumed by the lexer). Token.fd is the
                       descriptor fed (default 0), Token.delim the
                       delimiter with quotes removed,
                       Token.expand_body is 0 when any part of the
                       delimiter was quoted, Token.strip_tabs is 1
                       for `<<-`, and Token.text is the raw body
                       (NULL when the input ended before the body
                       was complete; the parser then reports the
                       program as incomplete, not as an error). */
    T_REDIR_HERESTRING,
                  /**< `<<<word`: the next T_WORD is the text; the
                       parser stores it as a one-line here-doc
                       body with a trailing newline appended at
                       execution time (bash). Token.fd defaults
                       to 0. */
    T_BAD_REDIR,  /**< `2>&file`, `<&file`: ambiguous redirect; the
                       parser reports a syntax error. */
    T_END         /**< End of input; always the last token. */
} TokType;

/**
 * @brief One lexical token.
 *
 * `text` is owned by the token array: the raw word for T_WORD,
 * the raw body for T_REDIR_HEREDOC, NULL otherwise. `delim` is
 * owned likewise and non-NULL only for T_REDIR_HEREDOC. Release
 * the whole array with free_tokens(), never piecemeal.
 * The fd/append/input/from_fd/both/read_write/clobber fields are
 * only meaningful for the T_REDIR_* kinds and are zero otherwise;
 * expand_body/strip_tabs only for T_REDIR_HEREDOC.
 *
 * `start`/`end` are the token's exact byte span [start, end) in
 * the source passed to lex_program(): for a word, its raw bytes
 * (quotes and escapes included, so end - start == strlen(text));
 * for an operator or redirection, the operator's own spelling
 * including any fd digits (`2>>` spans three bytes; a here-doc
 * operator spans `<<-` but not its delimiter word, and never its
 * body, which lives on later lines); for T_END,
 * start == end == strlen(source). `line` is the 1-based physical
 * line the token starts on. Spans are in increasing order and
 * never overlap; bytes between spans are whitespace, comments,
 * here-doc delimiter words or here-doc bodies. Highlighting
 * (highlight.h) is built on this.
 */
typedef struct {
    TokType type; /**< Token kind. */
    char *text;   /**< Raw word (T_WORD) or raw here-doc body
                       (T_REDIR_HEREDOC); otherwise NULL. */
    char *delim;  /**< T_REDIR_HEREDOC: delimiter, quotes removed. */
    int fd;       /**< T_REDIR_*: descriptor being redirected. */
    int from_fd;  /**< T_REDIR_DUP: descriptor to duplicate. */
    int append;   /**< T_REDIR_FILE: 1 for `>>` (append). */
    int input;    /**< T_REDIR_FILE: 1 for `<` (read), 0 for write. */
    int both;     /**< T_REDIR_FILE: 1 for `&>`/`>&` (stderr follows
                       stdout into the same file). */
    int dup_word; /**< T_REDIR_FILE: 1 for `[n]>&word` / `[n]<&word`
                       where the target word needs expansion before
                       it can be classified (`>&$x`, `2>&"$fd"`):
                       if it expands to digits or `-` it is an fd
                       dup/close, else `>&word` sends both streams
                       to the file it names and any other fd form
                       is an ambiguous redirect. Decided by the
                       executor; see Redir.dup_word (parser.h). */
    int read_write; /**< T_REDIR_FILE: 1 for `<>` (O_RDWR). */
    int clobber;  /**< T_REDIR_FILE: 1 for `>|` (beat noclobber). */
    int expand_body; /**< T_REDIR_HEREDOC: expand $/backquote in the
                       body (0 when the delimiter was quoted). */
    int strip_tabs;  /**< T_REDIR_HEREDOC: 1 for `<<-`. */
    int start;    /**< Byte offset of the token in the source. */
    int end;      /**< Byte offset just past the token. */
    int line;     /**< 1-based physical line the token starts on. */
} Token;

/**
 * @brief Tokenise a whole program (any number of physical lines).
 * @param source Raw program text; embedded newlines are command
 *             terminators and here-doc body triggers, exactly as
 *             in a script file. Must not be NULL; may be empty or
 *             comment-only. A trailing newline is optional.
 * @param out_n Receives the number of tokens, including the final
 *              T_END. Must not be NULL.
 * @return Heap array of @p *out_n tokens, always terminated by a
 *         T_END token, owned by the caller. Release with
 *         free_tokens(). Never NULL (empty input yields just
 *         T_END).
 * @note Unterminated quotes, `$(...)`, backquotes and here-doc
 *       bodies are tolerated: the construct runs to the end of
 *       the input and the parser reports the program as
 *       incomplete (see ParseError in parser.h), which is how the
 *       REPL and script reader know to ask for more input rather
 *       than failing. Word scanning balances nested `$(...)`,
 *       `$((...))`, `${...}`, backquotes and quotes, and honours
 *       here-docs inside `$(...)`, so a `)` inside a here-doc
 *       body does not close the substitution.
 */
Token *lex_program(const char *source, int *out_n);

/**
 * @brief Tokenise one command line (compatibility entry point).
 * @param line Raw input line, without the trailing newline.
 *             Must not be NULL; may be empty or comment-only.
 * @param out_n Receives the number of tokens, including T_END.
 * @return As lex_program(). Embedded newlines (from continuation
 *         joining in the editor) yield T_NEWLINE tokens; callers
 *         that only style a single line (highlight.h) may simply
 *         skip token kinds they do not know.
 */
Token *lex_line(const char *line, int *out_n);

/**
 * @brief Free a token array returned by lex_program()/lex_line().
 * @param toks Array to free (may be NULL if @p n is 0).
 * @param n Number of tokens, as reported through out_n.
 */
void free_tokens(Token *toks, int n);

/**
 * @brief Test whether a program text is syntactically incomplete.
 * @param source Raw program text so far; must not be NULL.
 * @return 0 when the text is a complete program (or a definite
 *         syntax error, which more input cannot fix); otherwise
 *         the 1-based byte column where the incompleteness
 *         starts: an unterminated quote, backquote, `$(...)`,
 *         `${...}` or here-doc body, a trailing backslash, a
 *         trailing `|`, `&&`, `||` or redirection operator, or an
 *         unclosed compound command (`if` without `fi`, `for` /
 *         `while` / `until` without `done`, `case` without
 *         `esac`, `{` without `}`, `(` without `)`, a function
 *         definition awaiting its body). Comments, quoted text
 *         and here-doc bodies are honoured, so `echo '#'` and a
 *         body containing `fi` are complete.
 * @note The line editor uses this to show a continuation prompt
 *       and the script reader to join physical lines; run_line()
 *       itself reports a still-incomplete program at end of
 *       input as a syntax error (status 2). Implemented by
 *       lexing and parsing with diagnostics suppressed, so it can
 *       never disagree with the real parser about what is
 *       incomplete; it must stay cheap enough for per-keystroke
 *       use on editor-sized input and must not execute anything.
 */
int lex_line_incomplete(const char *source);

/** @brief Like lex_line_incomplete(), but after alias
 *        substitution, so an alias expanding to `f()`, `;;`
 *        or a here-doc operator still reads a complete
 *        command before running it. */
int lex_program_incomplete(const char *source);

/**
 * @brief Source column of a token from the most recent lexing.
 * @param index Token index in the array lex_program() returned.
 * @return 1-based column where that token starts, relative to its
 *         physical line, or 0 when unknown (index out of range).
 *         Kept for parser error messages; new code should read
 *         Token.start/end/line directly. The underlying array is
 *         replaced by every lex_program()/lex_line() call
 *         (single-threaded shell).
 */
int lex_token_column(int index);

/**
 * @brief Byte offset where the comment starts, if the last
 *        lexing found one.
 * @return 0-based offset of the `#` that began the comment in the
 *         text most recently passed to lex_program()/lex_line(),
 *         or -1 when it had no comment (a `#` inside quotes,
 *         mid-word or in a here-doc body is not a comment). The
 *         comment runs to the end of its physical line and
 *         produces no token, so this side channel is how
 *         highlighting (highlight.h) finds it. Reset by every
 *         lexing call; read it before lexing anything else
 *         (single-threaded shell). With several comments, the
 *         first one wins (highlighting only styles one line).
 */
int lex_last_comment_start(void);

/**
 * @brief Human-readable name of a token type, for --trace and tests.
 * @param type Token kind to name.
 * @return Borrowed static string such as "T_PIPE"; never NULL.
 */
const char *token_type_name(TokType type);

/* ------------------------------------------------------------------ */
/* Construct scanners (shared by lexer, expander and alias pass)       */
/*                                                                     */
/* Finding the end of a $(...), ${...} or `...` construct is needed   */
/* in four places that must agree exactly: word scanning here,       */
/* expansion (expand.c), alias substitution (expand.c) and           */
/* incompleteness probing. They live here, once. All scanners are    */
/* pure: they never execute, expand or modify anything.              */
/* ------------------------------------------------------------------ */

/**
 * @brief Scan a `$(...)` or `$((...))` construct.
 * @param s Points at the `$` of `$(`; must not be NULL.
 * @param is_arith When non-NULL, receives 1 for `$((...))`
 *                 arithmetic, 0 for `$(...)` command substitution.
 *                 The POSIX disambiguation rule applies: `$((`
 *                 is arithmetic unless the text only parses as a
 *                 command substitution containing a subshell,
 *                 i.e. the matching close is `)` followed by
 *                 something other than `)` (so `$((echo) )` is a
 *                 substitution and `$((1+2))` is arithmetic).
 * @return Number of bytes the whole construct spans, including
 *         the leading `$(` and the closing `)` (or `))`), or 0
 *         when @p s does not start a substitution. When the
 *         construct is unterminated, returns the length to the
 *         terminating NUL (callers treat "ran to end of input"
 *         as incomplete). Nesting, quotes, backslash escapes,
 *         backquotes, comments and here-docs inside the
 *         substitution are all honoured, so parentheses inside
 *         them do not affect the balance. Case patterns inside
 *         (`case x in (a) ...`) balance as ordinary parentheses.
 */
size_t lex_scan_dollar_paren(const char *s, int *is_arith);

/**
 * @brief Scan a `${...}` parameter expansion.
 * @param s Points at the `$` of `${`; must not be NULL.
 * @return Number of bytes the whole construct spans, including
 *         `${` and the closing `}`, or 0 when @p s does not start
 *         one. Nested `${...}`, `$(...)`, backquotes and quotes
 *         in the word part are honoured. Unterminated input
 *         returns the length to the terminating NUL.
 */
size_t lex_scan_dollar_brace(const char *s);

/** @brief lex_scan_dollar_brace() for a ${...} inside double
 *        quotes, where single quotes are literal. */
size_t lex_scan_dollar_brace_dquote(const char *s);

/** @brief Scan a $'...' ANSI-C quoted string at @p s. */
size_t lex_scan_dollar_squote(const char *s);

/**
 * @brief Scan a backquote command substitution.
 * @param s Points at the opening backquote; must not be NULL.
 * @return Number of bytes the whole construct spans, including
 *         both backquotes, or 0 when @p s does not start with a
 *         backquote. Inside backquotes a backslash keeps its
 *         special meaning only before `$`, backquote and `\`
 *         (POSIX), and the scanner follows exactly that rule, so
 *         `\`` does not close the construct but `\\` followed by
 *         a backquote does. Unterminated input returns the
 *         length to the terminating NUL.
 */
size_t lex_scan_backquote(const char *s);

/**
 * @brief Test whether a word is a valid shell name.
 * @param s Candidate text; must not be NULL.
 * @param len Number of bytes to consider (the whole string when
 *            @p len is (size_t)-1).
 * @return 1 when the bytes form `[A-Za-z_][A-Za-z0-9_]*` and are
 *         not a reserved word (`if`, `then`, `else`, `elif`,
 *         `fi`, `for`, `in`, `do`, `done`, `while`, `until`,
 *         `case`, `esac`, `{`, `}`, `!`), 0 otherwise. Used for
 *         function names, `for` variables, assignment targets
 *         and `export`/`unset`/`local` arguments so every module
 *         agrees on what a name is.
 */
int lex_is_name(const char *s, size_t len);

/**
 * @brief Test whether a word is a reserved word.
 * @param s Candidate word (raw, exactly as typed); must not be NULL.
 * @return 1 for `if then else elif fi for in do done while until
 *         case esac { } ! function`, 0 otherwise (`function` is
 *         the bash definition keyword the parser also accepts).
 *         Quoting defeats it:
 *         `'if'` is not reserved, and this function correctly
 *         says so because it compares the raw spelling.
 */
int lex_is_reserved(const char *s);

/**
 * @brief Test whether a raw word's constructs are all closed.
 * @param s Raw word as it appears in Token.text; must not be NULL.
 * @return 1 when every quote, `$(...)`, `${...}` and backquote
 *         construct in the word is terminated and the word does
 *         not end in a lone backslash; 0 when the word ran into
 *         the end of the input mid-construct. The parser uses
 *         this to report such a word as incomplete input rather
 *         than a complete program (a token alone cannot say so:
 *         the scanners return the length to the terminating NUL
 *         for both a construct that closes exactly at the end
 *         and one that never closes).
 */
int lex_word_complete(const char *s);

#endif /* CRUSH_LEXER_H */
