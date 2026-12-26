/**
 * @file parser.h
 * @brief Abstract syntax tree for a crush program, and its parser.
 *
 * Grammar (POSIX shell grammar, informally):
 *
 *     program   := list
 *     list      := and_or ((';' | '&' | '\n') and_or)* [';' | '&' | '\n']
 *     and_or    := pipeline (('&&' | '||') pipeline)*
 *     pipeline  := ['!' ...] command ('|' command)*
 *                  (repeated `!` toggles, as in bash)
 *     command   := simple | compound [redirections] | funcdef
 *     simple    := (word | redirection)+
 *     compound  := '{' list ';' '}' | '(' list ')'
 *                | 'if' list 'then' list
 *                  ('elif' list 'then' list)* ['else' list] 'fi'
 *                | 'while' list 'do' list 'done'
 *                | 'until' list 'do' list 'done'
 *                | 'for' name ['in' word*] (';' | '\n') 'do' list 'done'
 *                | 'case' word ['in'] arm* 'esac'
 *     arm       := ['('] pattern ('|' pattern)* ')' [list]
 *                  (';;' | ';&' | ';;&')
 *     funcdef   := name '(' ')' [redirections] compound [redirections]
 *                | 'function' name ['(' ')'] compound [redirections]
 *                  (bash form, accepted as a courtesy)
 *     redirection := ('>' | '>>' | '<' | '<>' | '>|' | '2>' | ...)
 *                    word
 *                  | ('&>' | '&>>' | '>&') word
 *                  | ('2>&1' | '>&2' | '<&0' | ...) | ('2>&-' | ...)
 *                  | ('<<' | '<<-' | '3<<') delimiter   (body in token)
 *                  | '<<<' word                          (here-string)
 *
 * This replaces the old flat List/Pipeline/Command tree: a
 * pipeline stage is now any Node, so `if ...; fi | cat`,
 * `{ a; b; } >log`, `while ...; done <file`, a function call and
 * `! cmd` all compose. The old List and Pipeline structs are
 * gone; Command survives as the payload of a NODE_SIMPLE.
 * Nothing outside lexer.c/parser.c/exec.c used the old types.
 *
 * Reserved words are recognised by the parser, only in command
 * position and only with their exact raw spelling: `echo if`,
 * `x=1`, `if=1` and `'if' arg` are ordinary words, while a bare
 * `if` where a command is expected starts a conditional. The
 * same applies to `{`, `}` and `!` (`echo {` prints `{`;
 * `{ echo; }` is a group; `{echo;}` is one word, as in POSIX).
 * A newline may follow `|`, `&&`, `||`, `then`, `do`, `else`,
 * `{`, `(` and a function definition's `()` without ending the
 * command.
 *
 * Words, patterns, here-doc bodies and redirection targets stay
 * RAW in the tree (quotes, `$VAR`, `$(...)`, `~`, globs
 * untouched); expansion happens per command at execution time
 * (expand.h), so `false || echo $?`, a loop body and a function
 * body re-expand on every execution with current values.
 */
#ifndef CRUSH_PARSER_H
#define CRUSH_PARSER_H

#include "lexer.h"

/** @brief What one redirection does when applied (see Redir). */
typedef enum {
    REDIR_FILE,   /**< Open Redir.file onto Redir.fd. */
    REDIR_DUP,    /**< dup2(Redir.from_fd, Redir.fd). */
    REDIR_CLOSE,  /**< close(Redir.fd). */
    REDIR_HEREDOC /**< Feed Redir.body (or the here-string word in
                       Redir.file) to Redir.fd; see Redir. */
} RedirKind;

/**
 * @brief One redirection, in source order.
 *
 * Redirections are applied strictly left to right, exactly as
 * written, which is what makes `cmd >f 2>&1` (both streams into f)
 * differ from `cmd 2>&1 >f` (stderr keeps the original stdout), and
 * makes an overridden target (`>a >b`) still create `a`. The
 * `&>f` / `>&f` forms are stored as two entries: REDIR_FILE on fd 1
 * followed by REDIR_DUP 2<-1.
 *
 * For REDIR_HEREDOC, `body` is the raw here-doc text collected by
 * the lexer (tab stripping for `<<-` already done, expansion not
 * yet: it happens when the redirection is applied, so a body in a
 * loop or function sees current values). `expand_body` is 0 for a
 * quoted delimiter (`<<'EOF'`), in which case the body is fed
 * literally. A here-string (`<<<word`) is stored with
 * `herestring` = 1, the raw word in `file` and `body` NULL; the
 * executor expands the word, appends one newline and feeds that.
 * Exactly one of `file`/`body` is non-NULL for REDIR_HEREDOC.
 */
typedef struct {
    RedirKind kind; /**< Operation to perform. */
    int fd;         /**< Descriptor being wired. */
    int from_fd;    /**< REDIR_DUP: descriptor to duplicate. */
    int append;     /**< REDIR_FILE: O_APPEND instead of O_TRUNC. */
    int input;      /**< REDIR_FILE: O_RDONLY instead of O_WRONLY. */
    int read_write; /**< REDIR_FILE: O_RDWR (`<>`); overrides
                         input/append. */
    int clobber;    /**< REDIR_FILE: `>|`, ignore `set -C`. */
    int dup_word;   /**< REDIR_FILE: `[n]>&word` / `[n]<&word` whose
                         target must expand before classification
                         (`>&$x`): digits/`-` dup or close fd,
                         otherwise `both` sends both streams to
                         the named file and any other form is an
                         ambiguous redirect at run time. */
    int both;       /**< REDIR_FILE with dup_word: `>&word` (no fd
                         written), so a non-digit target is a file
                         receiving both streams. Plain `&>file` /
                         `>&file` do not set this: the parser
                         stores them as REDIR_FILE + REDIR_DUP. */
    int expand_body; /**< REDIR_HEREDOC: expand the body at apply
                         time (0 for `<<'EOF'`). */
    int herestring; /**< REDIR_HEREDOC: `<<<word`; see struct brief. */
    char *file;     /**< REDIR_FILE: raw target word, owned.
                         REDIR_HEREDOC here-string: raw word, owned.
                         Otherwise NULL. */
    char *body;     /**< REDIR_HEREDOC: raw body text, owned.
                         Otherwise NULL. */
} Redir;

/**
 * @brief One simple command's raw words.
 *
 * Leading `VAR=value` words are kept in argv like any other word;
 * the executor recognises assignment prefixes at run time (they
 * must be recognised after expansion of nothing — the raw spelling
 * decides, exactly as POSIX requires). All strings are owned by
 * the enclosing Node and released by free_node().
 */
typedef struct {
    char **argv;    /**< Raw words, NULL-terminated; argv[0] is the
                         first word (an assignment or the program). */
    int argc;       /**< Number of words in @ref argv. */
    int cap;        /**< Allocated capacity of @ref argv. */
} Command;

/**
 * @brief How consecutive pipelines in an and-or list are chained.
 *
 * `ops[i]` connects `kids[i]` to `kids[i + 1]` in a NODE_ANDOR;
 * a node with n pipelines therefore uses ops[0..n-2]. The numeric
 * values are kept stable (they were plain ints in the original
 * monolithic header).
 */
typedef enum {
    OP_SEMI = 0, /**< Reserved; list items are separate NODE_LIST
                      children, so this no longer occurs in ops. */
    OP_AND = 1,  /**< `&&`: run next only if the previous succeeded. */
    OP_OR = 2    /**< `||`: run next only if the previous failed. */
} ListOp;

/** @brief How a case arm ends (see CaseArm). */
typedef enum {
    CASE_BREAK,       /**< `;;` (or the final arm before `esac`):
                           stop after this arm. */
    CASE_FALLTHROUGH, /**< `;&`: run the next arm's body too,
                           without testing its patterns (bash). */
    CASE_RETEST       /**< `;;&`: keep testing later arms' patterns
                           (bash). */
} CaseTerm;

struct Node;

/**
 * @brief One `pattern|pattern) body ;;` arm of a case command.
 *
 * Patterns stay raw; they are expanded (expand_pattern(), expand.h)
 * and matched with fnmatch() semantics at execution time, so
 * `case $x in $pat)` and quoted literal parts behave as in POSIX.
 * `body` is a NODE_LIST, or NULL for an empty arm (`a) ;;`).
 */
typedef struct {
    char **patterns;  /**< Owned array of raw pattern words. */
    int npatterns;    /**< Number of entries in @ref patterns. */
    int cap;          /**< Allocated capacity of @ref patterns. */
    struct Node *body; /**< Owned arm body, or NULL when empty. */
    CaseTerm term;    /**< How the arm ended in the source. */
} CaseArm;

/** @brief Kinds of AST node (see Node for the payload of each). */
typedef enum {
    NODE_LIST,     /**< kids: NODE_ANDOR items, run in sequence;
                        a kid with background=1 is not waited for. */
    NODE_ANDOR,    /**< kids: NODE_PIPELINEs chained by ops[];
                        background: the whole list ends with `&`
                        (`a && b &` backgrounds both, per POSIX). */
    NODE_PIPELINE, /**< kids: command Nodes wired by pipes;
                        negate: leading `!`. */
    NODE_SIMPLE,   /**< u.cmd: raw words; redirs on the Node. */
    NODE_IF,       /**< kids[0]: condition list, kids[1]: then list,
                        kids[2]: else list or NULL. `elif` is a
                        nested NODE_IF in kids[2]. */
    NODE_FOR,      /**< name: loop variable; words: raw word list,
                        or NULL with has_words=0 for `for i; do`
                        (iterate over "$@"); has_words=1 with
                        nwords=0 for `for i in; do` (zero trips);
                        kids[0]: body list. */
    NODE_WHILE,    /**< kids[0]: condition list, kids[1]: body list;
                        until: 1 for `until`, 0 for `while`. */
    NODE_CASE,     /**< subject: raw word; arms: CaseArm array. */
    NODE_GROUP,    /**< kids[0]: body list; subshell: 1 for
                        `( ... )`, 0 for `{ ...; }`. */
    NODE_FUNCDEF   /**< name: function name; kids[0]: body compound
                        Node; redirs on the Node are the definition
                        redirections, applied on every call. */
} NodeKind;

/**
 * @brief One AST node: a command, compound command or list.
 *
 * Children are held generically in kids[] so free_node() and
 * node_clone() are one recursive walk; the NodeKind documentation
 * above says what kids[] means for each kind. Every node carries
 * its own redirections (redirs[]), applied when the node runs:
 * for NODE_SIMPLE they wire the command, for a compound they wire
 * the whole compound (`while ...; done <file` reads the file for
 * the loop's duration), for NODE_FUNCDEF they are stored with the
 * function and applied on each call. NODE_LIST / NODE_ANDOR /
 * NODE_PIPELINE never carry redirections (nredirs is 0).
 *
 * `text` is an owned copy of the node's source slice (when the
 * parser was given the source), used as the job-table label and
 * for `set -x`/trace narration of compound commands; it may
 * contain newlines, which display code collapses. `line` is the
 * 1-based physical line the node starts on (for `$LINENO` and
 * error messages); start/end are its byte span in the source.
 *
 * Ownership: a Node owns its kids, words, arms, redirs, name,
 * subject and text. Release a whole tree with free_node().
 * Executing a tree never consumes it: loops and function bodies
 * re-execute the same nodes, so the executor must not free or
 * mutate anything reachable from a Node it was handed.
 */
typedef struct Node {
    NodeKind kind;  /**< Node kind; selects the payload meaning. */
    int line;       /**< 1-based source line where the node starts. */
    int start;      /**< Byte offset of the node in the source. */
    int end;        /**< Byte offset just past the node. */
    char *text;     /**< Owned source slice, or NULL. Job label. */

    Redir *redirs;  /**< Owned array of redirections, source order. */
    int nredirs;    /**< Number of entries in @ref redirs. */
    int redir_cap;  /**< Allocated capacity of @ref redirs. */

    struct Node **kids; /**< Owned child nodes (see NodeKind). */
    int nkids;      /**< Number of entries in @ref kids. */
    int kid_cap;    /**< Allocated capacity of @ref kids. */
    ListOp *ops;    /**< NODE_ANDOR: ops[i] chains kids[i] to
                         kids[i+1]; owned, nkids-1 entries used. */

    int background; /**< NODE_ANDOR: terminated by `&`. */
    int negate;     /**< NODE_PIPELINE: leading `!`. */
    int until;      /**< NODE_WHILE: `until` instead of `while`. */
    int subshell;   /**< NODE_GROUP: `( ... )` instead of `{ ...; }`. */
    int has_words;  /**< NODE_FOR: an `in` word list was written. */

    char *name;     /**< NODE_FUNCDEF / NODE_FOR: owned name. */
    char *subject;  /**< NODE_CASE: owned raw subject word. */
    char **words;   /**< NODE_FOR: owned raw words (NULL when
                         has_words is 0). */
    int nwords;     /**< Number of entries in @ref words. */
    int word_cap;   /**< Allocated capacity of @ref words. */
    CaseArm *arms;  /**< NODE_CASE: owned arm array. */
    int narms;      /**< Number of entries in @ref arms. */
    int arm_cap;    /**< Allocated capacity of @ref arms. */

    union {
        Command cmd; /**< NODE_SIMPLE payload. */
    } u;
} Node;

/**
 * @brief Why parsing failed, when it did.
 *
 * `incomplete` distinguishes "more input could fix this" (the
 * REPL shows a continuation prompt, the script reader joins the
 * next physical line) from a definite syntax error. `message`
 * is a complete diagnostic without the `crush:` prefix or
 * trailing newline, e.g. `syntax error near unexpected token
 * 'fi'`; the caller decides whether and where to print it, which
 * is what lets lex_line_incomplete() probe silently.
 */
typedef struct {
    int incomplete;    /**< 1: end of input reached mid-construct. */
    int line;          /**< 1-based line of the offending token. */
    int col;           /**< 1-based column within that line, or 0. */
    char message[160]; /**< Diagnostic text, NUL-terminated. */
} ParseError;

/**
 * @brief Deepest compound nesting the parser accepts.
 *
 * Beyond this, parsing fails with a syntax error instead of
 * recursing until the C stack gives out. The executor applies
 * the same spirit to function-call depth (posix.h).
 */
#define CRUSH_MAX_PARSE_DEPTH 256

/**
 * @brief Parse a token stream into an AST.
 * @param toks Tokens from lex_program(), terminated by T_END.
 *             Borrowed: the parser copies every word, body and
 *             pattern it keeps, so the caller may free_tokens()
 *             immediately after parsing.
 * @param n Number of tokens, including T_END.
 * @param source The exact text @p toks came from, used for node
 *             text slices and error columns; borrowed, may be
 *             NULL (nodes then have text == NULL).
 * @param out Receives the tree root (a NODE_LIST, possibly with
 *            zero kids for an empty/comment-only program). On
 *            success the caller owns it and must free_node() it.
 *            On failure *out is NULL and any partial tree has
 *            already been freed.
 * @param err When non-NULL, receives the failure diagnostic
 *            (including the incomplete flag) on error; untouched
 *            on success. Nothing is printed by the parser itself.
 * @return 0 on success, -1 on a syntax error or incomplete input
 *         (distinguish via err->incomplete).
 * @note A here-doc token whose body never arrived (text == NULL)
 *       makes the program incomplete, as does end of input
 *       anywhere a construct is still open. A definite error
 *       (`fi` with no `if`, `;;` outside case, a redirection with
 *       no target, an empty compound body) is never reported as
 *       incomplete, so the REPL does not hang waiting for input
 *       that cannot help.
 */
int parse_program(Token *toks, int n, const char *source,
                  Node **out, ParseError *err);

/**
 * @brief Free an AST and everything it owns.
 * @param node Tree root from parse_program() or node_clone();
 *             NULL is a safe no-op. The pointer is dangling
 *             afterwards; freeing twice is a bug, unlike the old
 *             free_list() reset semantics.
 */
void free_node(Node *node);

/**
 * @brief Deep-copy an AST.
 * @param node Tree to copy; borrowed, not modified. NULL yields NULL.
 * @return A fully independent tree owned by the caller (release
 *         with free_node()), or NULL when @p node is NULL.
 * @note This is how a function definition registers its body:
 *       the definition node stays in the program tree and may be
 *       executed again (a definition inside a loop or another
 *       function), so the function table clones the body and the
 *       definition redirections on every definition instead of
 *       stealing them.
 */
Node *node_clone(const Node *node);

/**
 * @brief Deep-copy a redirection array.
 * @param redirs Array to copy; borrowed. May be NULL when @p n is 0.
 * @param n Number of entries.
 * @return Owned copy of @p n entries (release with
 *         redirs_free()), or NULL when @p n is 0.
 */
Redir *redirs_clone(const Redir *redirs, int n);

/**
 * @brief Free a redirection array from redirs_clone().
 * @param redirs Array to release; NULL is a safe no-op.
 * @param n Number of entries.
 */
void redirs_free(Redir *redirs, int n);

/**
 * @brief Human-readable name of a node kind, for --trace and tests.
 * @param kind Node kind to name.
 * @return Borrowed static string such as "NODE_IF"; never NULL.
 */
const char *node_kind_name(NodeKind kind);

#endif /* CRUSH_PARSER_H */
