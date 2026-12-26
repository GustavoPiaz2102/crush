/**
 * @file parser.h
 * @brief Abstract syntax tree for a command line, and its parser.
 *
 * Grammar (informally):
 *
 *     list     := pipeline ((';' | '&&' | '||' | '&') pipeline)* [';' | '&']
 *     pipeline := command ('|' command)*
 *     command  := (word | redirection)*
 *     redirection := ('>' | '>>' | '<' | '2>' | '2>>' | '3>' | ...)
 *                    word
 *                  | ('&>' | '&>>' | '>&') word
 *                  | ('2>&1' | '>&2' | '<&0' | ...) | ('2>&-' | ...)
 *
 * Words and redirection targets stay RAW in the tree (quotes, `$VAR`,
 * `~`, globs untouched); expansion happens per command at execution
 * time (expand.h), so a list such as `false || echo $?` expands `$?`
 * after the left side has run.
 */
#ifndef CRUSH_PARSER_H
#define CRUSH_PARSER_H

#include "lexer.h"

/** @brief What one redirection does when applied (see Redir). */
typedef enum {
    REDIR_FILE,  /**< Open Redir.file onto Redir.fd. */
    REDIR_DUP,   /**< dup2(Redir.from_fd, Redir.fd). */
    REDIR_CLOSE  /**< close(Redir.fd). */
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
 */
typedef struct {
    RedirKind kind; /**< Operation to perform. */
    int fd;         /**< Descriptor being wired. */
    int from_fd;    /**< REDIR_DUP: descriptor to duplicate. */
    int append;     /**< REDIR_FILE: O_APPEND instead of O_TRUNC. */
    int input;      /**< REDIR_FILE: O_RDONLY instead of O_WRONLY. */
    char *file;     /**< REDIR_FILE: raw target word, owned. */
} Redir;

/**
 * @brief One simple command: raw words plus its redirections.
 *
 * All strings are owned by the Command and released by free_list().
 */
typedef struct {
    char **argv;    /**< Raw words, NULL-terminated; argv[0] is the program. */
    int argc;       /**< Number of words in @ref argv. */
    int cap;        /**< Allocated capacity of @ref argv. */
    Redir *redirs;  /**< Owned array of redirections, source order. */
    int nredirs;    /**< Number of entries in @ref redirs. */
    int redir_cap;  /**< Allocated capacity of @ref redirs. */
} Command;

/**
 * @brief A pipeline: commands connected by `|`, run concurrently.
 *
 * The pipeline's exit status is the status of its last command.
 * A background pipeline (`cmd &`) is registered in the job table
 * (jobs.h) instead of being waited for.
 */
typedef struct {
    Command *cmds;  /**< Owned array of commands, left to right. */
    int n;          /**< Number of commands. */
    int cap;        /**< Allocated capacity of @ref cmds. */
    int background; /**< 1 if terminated by `&`, 0 to run in foreground. */
} Pipeline;

/**
 * @brief How consecutive pipelines in a List are chained.
 *
 * `ops[i]` connects `pipes[i]` to `pipes[i + 1]`; a List of n
 * pipelines therefore uses ops[0..n-2]. The numeric values are kept
 * stable (they were plain ints in the original monolithic header).
 */
typedef enum {
    OP_SEMI = 0, /**< `;` or `&`: always run the next pipeline. */
    OP_AND = 1,  /**< `&&`: run next only if the previous succeeded. */
    OP_OR = 2    /**< `||`: run next only if the previous failed. */
} ListOp;

/**
 * @brief A whole parsed line: pipelines chained by ;, &&, || and &.
 *
 * Zero-initialise or let parse_list() fill it; release with
 * free_list(), which also resets it to the zero state.
 */
typedef struct {
    Pipeline *pipes; /**< Owned array of pipelines, in source order. */
    int n;           /**< Number of pipelines; 0 for an empty line. */
    int cap;         /**< Allocated capacity of @ref pipes and @ref ops. */
    ListOp *ops;     /**< Owned array; ops[i] chains pipes[i] to pipes[i+1]. */
} List;

/**
 * @brief Parse a token stream into a List.
 * @param toks Tokens from lex_line(), terminated by T_END.
 *             Borrowed: the parser copies every word it keeps, so the
 *             caller may free_tokens() immediately after parsing.
 * @param n Number of tokens, including T_END.
 * @param out Receives the parsed tree. On entry its previous contents
 *            are discarded (pass a zeroed or already-freed List).
 *            On success the caller owns it and must free_list() it.
 *            On error it is left in a state free_list() can release.
 * @return 0 on success (an empty/comment-only line yields n == 0),
 *         -1 on a syntax error (message already printed to stderr,
 *         e.g. a redirection with no target word).
 */
int parse_list(Token *toks, int n, List *out);

/**
 * @brief Free a parsed List and everything it owns.
 * @param l List to release; reset to the zero state, so freeing an
 *          already-freed or zeroed List is a safe no-op.
 */
void free_list(List *l);

#endif /* CRUSH_PARSER_H */
