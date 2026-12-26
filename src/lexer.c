/**
 * @file lexer.c
 * @brief Tokeniser for a crush program; see lexer.h for the contract.
 *
 * Words stay raw. The construct scanners below are the single
 * implementation of "where does this $(...) / ${...} / `...` end"
 * shared by word scanning, the expander and the alias pass, so all
 * four callers agree byte for byte.
 */
#include "crush.h"
#include <ctype.h>

/* ------------------------------------------------------------------ */
/* Small character helpers                                             */
/* ------------------------------------------------------------------ */

static int is_name_start(int c) {
    return isalpha((unsigned char)c) || c == '_';
}

static int is_name_char(int c) {
    return isalnum((unsigned char)c) || c == '_';
}

static int is_blank(int c) {
    return c == ' ' || c == '\t' || c == '\r';
}

/* Characters that end a word and start an operator. */
static int is_operator_char(int c) {
    return c == '|' || c == '&' || c == ';' || c == '(' || c == ')' ||
           c == '<' || c == '>';
}

int lex_is_reserved(const char *s) {
    static const char *const words[] = {
        "if", "then", "else", "elif", "fi", "for", "in", "do", "done",
        "while", "until", "case", "esac", "{", "}", "!", "function",
        NULL
    };
    if (!s)
        return 0;
    for (int i = 0; words[i]; i++)
        if (strcmp(s, words[i]) == 0)
            return 1;
    return 0;
}

int lex_is_name(const char *s, size_t len) {
    if (!s)
        return 0;
    if (len == (size_t)-1)
        len = strlen(s);
    if (len == 0 || !is_name_start((unsigned char)s[0]))
        return 0;
    for (size_t i = 1; i < len; i++)
        if (!is_name_char((unsigned char)s[i]))
            return 0;
    /* Reserved words are not usable names (function names,
     * assignment targets). The for-loop variable is the one
     * exception POSIX shells allow (`for if in a`), and the
     * parser checks its shape itself. */
    char *copy = xstrndup(s, len);
    int reserved = lex_is_reserved(copy);
    free(copy);
    return !reserved;
}

const char *token_type_name(TokType type) {
    switch (type) {
    case T_WORD:             return "T_WORD";
    case T_PIPE:             return "T_PIPE";
    case T_AND:              return "T_AND";
    case T_OR:               return "T_OR";
    case T_SEMI:             return "T_SEMI";
    case T_DSEMI:            return "T_DSEMI";
    case T_SEMI_AND:         return "T_SEMI_AND";
    case T_DSEMI_AND:        return "T_DSEMI_AND";
    case T_AMP:              return "T_AMP";
    case T_NEWLINE:          return "T_NEWLINE";
    case T_LPAREN:           return "T_LPAREN";
    case T_RPAREN:           return "T_RPAREN";
    case T_REDIR_FILE:       return "T_REDIR_FILE";
    case T_REDIR_DUP:        return "T_REDIR_DUP";
    case T_REDIR_CLOSE:      return "T_REDIR_CLOSE";
    case T_REDIR_HEREDOC:    return "T_REDIR_HEREDOC";
    case T_REDIR_HERESTRING: return "T_REDIR_HERESTRING";
    case T_BAD_REDIR:        return "T_BAD_REDIR";
    case T_END:              return "T_END";
    }
    return "T_?";
}

/* ------------------------------------------------------------------ */
/* Construct scanners                                                  */
/*                                                                     */
/* Each scanner takes a NUL-terminated string pointing at the start  */
/* of the construct and returns its byte length. The _ex forms also  */
/* report whether the construct actually closed: an unterminated     */
/* construct returns the length to the terminating NUL, which is     */
/* indistinguishable from one closing exactly at the end without     */
/* the flag.                                                         */
/* ------------------------------------------------------------------ */

static size_t scan_backquote_ex(const char *s, int *closed);
static size_t scan_dollar_brace_ex(const char *s, int *closed);
static size_t scan_dollar_brace_ctx(const char *s, int *closed, int in_dquote);
static size_t scan_dollar_squote_ex(const char *s, int *closed);
static size_t scan_dollar_paren_ex(const char *s, int *is_arith,
                                   int *closed);
static size_t scan_dquote_ex(const char *s, int *closed);
static size_t scan_dollar_paren_inner(const char *s, int *is_arith,
                                      int *closed);
static size_t scan_dquote_inner(const char *s, int *closed);

/* Skip blanks and backslash-newline continuations. */
static const char *skip_blanks(const char *p) {
    for (;;) {
        while (is_blank((unsigned char)*p))
            p++;
        if (p[0] == '\\' && p[1] == '\n') {
            p += 2;
            continue;
        }
        if (p[0] == '\\' && p[1] == '\r' && p[2] == '\n') {
            p += 3;
            continue;
        }
        return p;
    }
}

/*
 * Parse a here-doc delimiter word at p (just past `<<` or `<<-`).
 * On success returns the number of bytes consumed from p (leading
 * blanks included), stores the quote-removed delimiter in
 * *delim_out (owned) and whether the body expands in *expand_out.
 * Returns 0 when there is no delimiter word: end of input, a
 * newline, an operator or a comment comes first.
 */
static size_t parse_heredoc_delim(const char *p, char **delim_out,
                                  int *expand_out) {
    const char *q = skip_blanks(p);
    if (*q == '\0' || *q == '\n' || *q == '#' ||
        is_operator_char((unsigned char)*q))
        return 0;

    StrBuf delim = {0};
    int expand = 1;
    const char *r = q;
    while (*r && !is_blank((unsigned char)*r) && *r != '\n' &&
           !is_operator_char((unsigned char)*r)) {
        if (*r == '\'') {
            expand = 0;
            r++;
            while (*r && *r != '\'') {
                sb_putc(&delim, *r);
                r++;
            }
            if (*r == '\'')
                r++;
        } else if (*r == '"') {
            expand = 0;
            r++;
            while (*r && *r != '"') {
                if (*r == '\\' &&
                    (r[1] == '$' || r[1] == '`' || r[1] == '"' ||
                     r[1] == '\\')) {
                    sb_putc(&delim, r[1]);
                    r += 2;
                } else if (*r == '\\' && r[1] == '\n') {
                    r += 2;
                } else {
                    sb_putc(&delim, *r);
                    r++;
                }
            }
            if (*r == '"')
                r++;
        } else if (*r == '\\') {
            expand = 0;
            if (r[1] == '\n') {
                r += 2; /* continuation: contributes nothing */
            } else if (r[1]) {
                sb_putc(&delim, r[1]);
                r += 2;
            } else {
                r++;
            }
        } else if (r[0] == '$' && r[1] == '(') {
            /* The delimiter is literal text (no expansion), but
             * the construct must be balanced so a `)` or blank
             * inside it does not end the word early. */
            size_t len = scan_dollar_paren_ex(r, NULL, NULL);
            sb_putn(&delim, r, len);
            r += len;
        } else if (r[0] == '$' && r[1] == '{') {
            size_t len = scan_dollar_brace_ex(r, NULL);
            sb_putn(&delim, r, len);
            r += len;
        } else if (*r == '`') {
            size_t len = scan_backquote_ex(r, NULL);
            sb_putn(&delim, r, len);
            r += len;
        } else {
            sb_putc(&delim, *r);
            r++;
        }
    }
    if (r == q) {
        sb_free(&delim);
        return 0;
    }
    *delim_out = sb_steal(&delim);
    *expand_out = expand;
    return (size_t)(r - p);
}

/* One pending here-doc inside a $(...) scan. */
typedef struct {
    char *delim;
    int strip_tabs;
} ScanHeredoc;

/*
 * Collect here-doc bodies at a newline inside a substitution scan.
 * p points just past the newline. Returns the position after the
 * last body (and its delimiter line), or NULL when the input ends
 * before a delimiter line (the substitution is unterminated).
 * The queue is emptied either way.
 */
static const char *scan_collect_heredocs(const char *p,
                                         ScanHeredoc **queue,
                                         int *nqueue, int *queue_cap) {
    for (int i = 0; i < *nqueue; i++) {
        const char *delim = (*queue)[i].delim;
        int strip = (*queue)[i].strip_tabs;
        for (;;) {
            if (*p == '\0') {
                for (int j = 0; j < *nqueue; j++)
                    free((*queue)[j].delim);
                free(*queue);
                *queue = NULL;
                *nqueue = 0;
                *queue_cap = 0;
                return NULL;
            }
            const char *line_end = strchr(p, '\n');
            size_t line_len = line_end ? (size_t)(line_end - p)
                                       : strlen(p);
            const char *cmp = p;
            size_t cmp_len = line_len;
            if (strip)
                while (cmp_len > 0 && *cmp == '\t') {
                    cmp++;
                    cmp_len--;
                }
            if (cmp_len > 0 && cmp[cmp_len - 1] == '\r')
                cmp_len--;
            int is_delim = cmp_len == strlen(delim) &&
                           memcmp(cmp, delim, cmp_len) == 0;
            p = line_end ? line_end + 1 : p + line_len;
            if (is_delim)
                break;
        }
    }
    for (int i = 0; i < *nqueue; i++)
        free((*queue)[i].delim);
    free(*queue);
    *queue = NULL;
    *nqueue = 0;
    *queue_cap = 0;
    return p;
}

/* Case-command tracking inside a substitution scan: a pattern's
 * closing `)` (the `a)` form) must not decrement the paren depth. */
typedef enum {
    CASE_SUBJECT,  /* next word is the subject */
    CASE_WANT_IN,  /* subject read; `in` or first pattern next */
    CASE_PATTERN,  /* reading patterns; `)` ends them */
    CASE_BODY      /* in an arm body; `;;` returns to patterns */
} CaseState;

typedef struct {
    CaseState state;
    int depth; /* paren depth at which `case` appeared */
    int paren; /* pattern opened with `(`: `(esac)` is a pattern,
                  bare `esac` in pattern position ends the case */
} ScanCase;

/*
 * Scan a command substitution body. s points at the `$` of `$(`;
 * the scan starts just past it with paren depth 1.
 */
static size_t scan_subst_body(const char *s, int *closed) {
    const char *p = s + 2;
    int depth = 1;
    int cmd_pos = 1;       /* next word is in command position */
    int expect_target = 0; /* next word is a redirection target */
    int for_var = 0;       /* next word is a for-loop variable */
    ScanHeredoc *queue = NULL;
    int nqueue = 0, queue_cap = 0;
    ScanCase *cases = NULL;
    int ncases = 0, case_cap = 0;

    *closed = 0;
    for (;;) {
        /* Blanks and continuations separate tokens. */
        p = skip_blanks(p);
        if (*p == '\0')
            goto unterminated;

        if (*p == '#') {
            /* Comment at a word start: to end of line. The
             * newline itself is handled next iteration so
             * here-doc bodies still collect. */
            while (*p && *p != '\n')
                p++;
            continue;
        }

        if (*p == '\n') {
            p++;
            if (nqueue > 0) {
                p = scan_collect_heredocs(p, &queue, &nqueue, &queue_cap);
                if (!p)
                    goto unterminated;
            }
            if (!(ncases > 0 && cases[ncases - 1].state == CASE_PATTERN))
                cmd_pos = 1;
            expect_target = 0;
            continue;
        }

        /* Here-doc operator (but not the here-string <<<). */
        if (p[0] == '<' && p[1] == '<' && p[2] != '<') {
            int strip = p[2] == '-';
            char *delim = NULL;
            int expand = 1;
            size_t used = parse_heredoc_delim(p + (strip ? 3 : 2),
                                              &delim, &expand);
            if (used > 0) {
                if (nqueue + 1 > queue_cap) {
                    queue_cap = queue_cap ? queue_cap * 2 : 4;
                    queue = xrealloc(queue,
                                     sizeof(ScanHeredoc) *
                                         (size_t)queue_cap);
                }
                queue[nqueue].delim = delim;
                queue[nqueue].strip_tabs = strip;
                nqueue++;
                p += (strip ? 3 : 2) + used;
            } else {
                p += strip ? 3 : 2; /* malformed; parser will judge */
            }
            expect_target = 0;
            continue;
        }

        /* Multi-character operators. */
        if ((p[0] == '&' && p[1] == '&') ||
            (p[0] == '|' && p[1] == '|')) {
            p += 2;
            cmd_pos = 1;
            expect_target = 0;
            continue;
        }
        if (p[0] == ';' && p[1] == ';' && p[2] == '&') {
            p += 3;
            if (ncases > 0 && cases[ncases - 1].depth == depth) {
                cases[ncases - 1].state = CASE_PATTERN;
                cases[ncases - 1].paren = 0;
            }
            cmd_pos = 0;
            expect_target = 0;
            continue;
        }
        if (p[0] == ';' && (p[1] == ';' || p[1] == '&')) {
            int fallthrough = p[1] == '&';
            p += 2;
            if (ncases > 0 && cases[ncases - 1].depth == depth) {
                cases[ncases - 1].state =
                    fallthrough ? CASE_BODY : CASE_PATTERN;
                cases[ncases - 1].paren = 0;
            }
            cmd_pos = fallthrough;
            expect_target = 0;
            continue;
        }

        char c = *p;
        if (c == ';' || c == '&' || c == '|') {
            /* A `|` between case patterns is not a pipeline. */
            int in_pattern = ncases > 0 &&
                             cases[ncases - 1].state == CASE_PATTERN &&
                             cases[ncases - 1].depth == depth;
            p++;
            if (!in_pattern)
                cmd_pos = 1;
            expect_target = 0;
            continue;
        }
        if (c == '(') {
            int in_pattern = ncases > 0 &&
                             cases[ncases - 1].state == CASE_PATTERN &&
                             cases[ncases - 1].depth == depth;
            p++;
            if (!in_pattern) {
                depth++;
                cmd_pos = 1;
            } else {
                cases[ncases - 1].paren = 1;
            }
            expect_target = 0;
            continue;
        }
        if (c == ')') {
            p++;
            if (ncases > 0 && cases[ncases - 1].state == CASE_PATTERN &&
                cases[ncases - 1].depth == depth) {
                cases[ncases - 1].state = CASE_BODY;
                cases[ncases - 1].paren = 0;
                cmd_pos = 1;
                expect_target = 0;
                continue;
            }
            depth--;
            if (depth == 0) {
                *closed = 1;
                goto done;
            }
            while (ncases > 0 && cases[ncases - 1].depth > depth)
                ncases--;
            cmd_pos = 0;
            expect_target = 0;
            continue;
        }
        if (c == '<' || c == '>') {
            /* Redirection operator (<<<, <>, >|, >>, >&m, ...):
             * consume the operator spelling; the target word is
             * scanned next and must not disturb command position. */
            p++;
            if (*p == c || *p == '|' || *p == '&')
                p++;
            if (p[-1] == '&') {
                while (isdigit((unsigned char)*p) || *p == '-')
                    p++;
                expect_target = 0; /* dup/close: complete */
            } else {
                expect_target = 1;
            }
            continue;
        }
        if (c == '&') { /* unreachable, handled above */
            p++;
            continue;
        }

        /* A word: consume it whole, honouring quotes and nested
         * constructs, then classify it for case/for tracking. */
        const char *word_start = p;
        while (*p && !is_blank((unsigned char)*p) && *p != '\n' &&
               !is_operator_char((unsigned char)*p)) {
            if (p[0] == '$' && p[1] == '\'') {
                p += scan_dollar_squote_ex(p, NULL);
            } else if (*p == '\'') {
                p++;
                while (*p && *p != '\'')
                    p++;
                if (*p)
                    p++;
            } else if (*p == '"') {
                p += scan_dquote_ex(p, NULL);
            } else if (*p == '\\') {
                p += p[1] ? 2 : 1;
            } else if (p[0] == '$' && p[1] == '(') {
                p += scan_dollar_paren_ex(p, NULL, NULL);
            } else if (p[0] == '$' && p[1] == '{') {
                p += scan_dollar_brace_ex(p, NULL);
            } else if (*p == '`') {
                p += scan_backquote_ex(p, NULL);
            } else {
                p++;
            }
        }
        size_t word_len = (size_t)(p - word_start);

        if (expect_target) {
            expect_target = 0;
            continue;
        }
        /* An fd number glued to a redirection (`2>file`) is not
         * a command word. */
        int all_digits = word_len > 0;
        for (size_t i = 0; i < word_len; i++)
            if (!isdigit((unsigned char)word_start[i]))
                all_digits = 0;
        if (all_digits && (*p == '<' || *p == '>'))
            continue;

        if (ncases > 0 && cases[ncases - 1].depth == depth) {
            ScanCase *top = &cases[ncases - 1];
            if (top->state == CASE_SUBJECT) {
                top->state = CASE_WANT_IN;
                cmd_pos = 0;
                continue;
            }
            if (top->state == CASE_WANT_IN) {
                if (word_len == 2 && memcmp(word_start, "in", 2) == 0) {
                    top->state = CASE_PATTERN;
                } else if (word_len == 4 &&
                           memcmp(word_start, "esac", 4) == 0) {
                    ncases--;
                    cmd_pos = 0;
                } else {
                    top->state = CASE_PATTERN; /* `in` omitted */
                }
                continue;
            }
            if (top->state == CASE_PATTERN) {
                if (word_len == 4 &&
                    memcmp(word_start, "esac", 4) == 0 &&
                    !top->paren) {
                    ncases--;
                    cmd_pos = 0;
                }
                continue; /* a pattern word */
            }
            /* CASE_BODY falls through to command handling, where
             * `esac` in command position pops the frame. */
            if (cmd_pos && word_len == 4 &&
                memcmp(word_start, "esac", 4) == 0) {
                ncases--;
                cmd_pos = 0;
                continue;
            }
        }

        if (for_var) {
            for_var = 0;
            cmd_pos = 0;
            continue;
        }
        if (!cmd_pos)
            continue;

        /* Command position: structural words keep it, an
         * assignment prefix keeps it, anything else ends it. */
        if (word_len == 4 && memcmp(word_start, "case", 4) == 0) {
            if (ncases + 1 > case_cap) {
                case_cap = case_cap ? case_cap * 2 : 4;
                cases = xrealloc(cases,
                                 sizeof(ScanCase) * (size_t)case_cap);
            }
            cases[ncases].state = CASE_SUBJECT;
            cases[ncases].depth = depth;
            ncases++;
            cmd_pos = 0;
        } else if (word_len == 3 && memcmp(word_start, "for", 3) == 0) {
            for_var = 1;
            cmd_pos = 0;
        } else if ((word_len == 2 &&
                    (memcmp(word_start, "if", 2) == 0 ||
                     memcmp(word_start, "do", 2) == 0)) ||
                   (word_len == 4 &&
                    (memcmp(word_start, "then", 4) == 0 ||
                     memcmp(word_start, "else", 4) == 0 ||
                     memcmp(word_start, "elif", 4) == 0)) ||
                   (word_len == 5 &&
                    (memcmp(word_start, "while", 5) == 0 ||
                     memcmp(word_start, "until", 5) == 0)) ||
                   (word_len == 1 &&
                    (word_start[0] == '{' || word_start[0] == '!'))) {
            cmd_pos = 1; /* a command follows */
        } else {
            /* Assignment prefix? NAME=... keeps command position. */
            size_t i = 0;
            if (word_len > 0 && is_name_start((unsigned char)word_start[0])) {
                i = 1;
                while (i < word_len &&
                       is_name_char((unsigned char)word_start[i]))
                    i++;
            }
            if (!(i > 0 && i < word_len && word_start[i] == '='))
                cmd_pos = 0;
        }
    }

unterminated:
    p = s + strlen(s);
done:
    for (int i = 0; i < nqueue; i++)
        free(queue[i].delim);
    free(queue);
    free(cases);
    return (size_t)(p - s);
}

/*
 * Try to scan $((...)) as arithmetic. Returns 1 and the length in
 * *len_out when the matching close is `))`; returns 0 when the
 * text only parses as a command substitution containing a
 * subshell (the inner `)` is followed by something else); returns
 * -1 when the input ends first (length to the NUL in *len_out).
 */
static int scan_arith_candidate(const char *s, size_t *len_out) {
    const char *p = s + 3; /* past $(( */
    int depth = 2;
    while (*p) {
        if (*p == '\'') {
            p++;
            while (*p && *p != '\'')
                p++;
            if (*p)
                p++;
        } else if (*p == '"') {
            p += scan_dquote_ex(p, NULL);
        } else if (*p == '\\') {
            p += p[1] ? 2 : 1;
        } else if (p[0] == '$' && p[1] == '(') {
            p += scan_dollar_paren_ex(p, NULL, NULL);
        } else if (p[0] == '$' && p[1] == '{') {
            p += scan_dollar_brace_ex(p, NULL);
        } else if (*p == '`') {
            p += scan_backquote_ex(p, NULL);
        } else if (p[0] == '<' && p[1] == '<' && p[2] != '<') {
            /* `<<` is a shift in arithmetic but a here-doc in a
             * substitution. If a delimiter line for the word
             * after << exists later, skip the here-doc body
             * (its parentheses do not count) and keep scanning:
             * the closing form then decides. Adjacent `))` is
             * arithmetic (and the content will fail to parse
             * as arithmetic, a syntax error); `) )` is a
             * substitution containing a subshell. */
            char *delim = NULL;
            int expand = 1;
            int strip = p[2] == '-';
            size_t used = parse_heredoc_delim(
                p + (strip ? 3 : 2), &delim, &expand);
            const char *after = NULL;
            if (used > 0 && delim && *delim) {
                const char *nl = strchr(p, '\n');
                if (nl) {
                    const char *line = nl + 1;
                    size_t dlen = strlen(delim);
                    while (*line) {
                        const char *eol = strchr(line, '\n');
                        size_t llen = eol ? (size_t)(eol - line)
                                          : strlen(line);
                        const char *cmp = line;
                        size_t clen = llen;
                        if (strip)
                            while (clen > 0 && *cmp == '\t') {
                                cmp++;
                                clen--;
                            }
                        if (clen == dlen &&
                            memcmp(cmp, delim, dlen) == 0) {
                            after = eol ? eol + 1 : line + llen;
                            break;
                        }
                        if (!eol)
                            break;
                        line = eol + 1;
                    }
                }
            }
            free(delim);
            if (after) {
                p = after;
                continue;
            }
            p += 2;
        } else if (*p == '(') {
            depth++;
            p++;
        } else if (*p == ')') {
            depth--;
            if (depth == 0) {
                /* Adjacent `))` closing the candidate is
                 * arithmetic, even when the content contains
                 * `) && (` that could parse as a substitution:
                 * POSIX resolves $(( by finding the matching
                 * `))`. A spaced final `)` is a substitution
                 * containing a subshell: $((echo) ). */
                if (p > s && p[-1] == ')') {
                    *len_out = (size_t)(p + 1 - s);
                    return 1;
                }
                return 0;
            }
            p++;
        } else {
            p++;
        }
    }
    *len_out = strlen(s);
    return -1;
}

static size_t scan_dollar_paren_inner(const char *s, int *is_arith,
                                      int *closed) {
    int arith = 0;
    int done = 0;
    size_t len;
    if (s[0] != '$' || s[1] != '(') {
        if (is_arith)
            *is_arith = 0;
        if (closed)
            *closed = 0;
        return 0;
    }
    if (s[2] == '(') {
        int verdict = scan_arith_candidate(s, &len);
        if (verdict == 1) {
            arith = 1;
            done = 1;
        } else if (verdict == -1) {
            /* Ran out of input: report arithmetic, unterminated.
             * More input may still turn it into a substitution,
             * and the rescan then decides afresh. */
            arith = 1;
            done = 0;
        } else {
            len = scan_subst_body(s, &done);
        }
    } else {
        len = scan_subst_body(s, &done);
    }
    if (is_arith)
        *is_arith = arith;
    if (closed)
        *closed = done;
    return len;
}

size_t lex_scan_dollar_paren(const char *s, int *is_arith) {
    if (!s)
        return 0;
    return scan_dollar_paren_ex(s, is_arith, NULL);
}

static size_t scan_dollar_brace_inner_ctx(const char *s, int *closed,
                                          int in_dquote) {
    if (s[0] != '$' || s[1] != '{') {
        if (closed)
            *closed = 0;
        return 0;
    }
    const char *p = s + 2;
    if (closed)
        *closed = 0;
    while (*p) {
        if (*p == '}') {
            if (closed)
                *closed = 1;
            return (size_t)(p + 1 - s);
        } else if (*p == '\'' && !in_dquote) {
            p++;
            while (*p && *p != '\'')
                p++;
            if (*p)
                p++;
        } else if (*p == '"') {
            p += scan_dquote_ex(p, NULL);
        } else if (*p == '\\') {
            p += p[1] ? 2 : 1;
        } else if (p[0] == '$' && p[1] == '(') {
            p += scan_dollar_paren_ex(p, NULL, NULL);
        } else if (p[0] == '$' && p[1] == '{') {
            p += scan_dollar_brace_ctx(p, NULL, in_dquote);
        } else if (p[0] == '$' && p[1] == '\'' && !in_dquote) {
            p += scan_dollar_squote_ex(p, NULL);
        } else if (*p == '`') {
            p += scan_backquote_ex(p, NULL);
        } else {
            p++;
        }
    }
    return strlen(s);
}

size_t lex_scan_dollar_brace(const char *s) {
    if (!s)
        return 0;
    int closed = 0;
    return scan_dollar_brace_ex(s, &closed);
}

size_t lex_scan_dollar_brace_dquote(const char *s) {
    if (!s)
        return 0;
    return scan_dollar_brace_ctx(s, NULL, 1);
}

static size_t scan_dollar_squote_ex(const char *s, int *closed) {
    if (s[0] != '$' || s[1] != '\'') {
        if (closed) *closed = 0;
        return 0;
    }
    const char *p = s + 2;
    if (closed) *closed = 0;
    while (*p) {
        if (*p == '\\' && p[1]) {
            p += 2;
        } else if (*p == '\'') {
            if (closed) *closed = 1;
            return (size_t)(p + 1 - s);
        } else {
            p++;
        }
    }
    return strlen(s);
}

size_t lex_scan_dollar_squote(const char *s) {
    if (!s)
        return 0;
    return scan_dollar_squote_ex(s, NULL);
}

static size_t scan_backquote_ex(const char *s, int *closed) {
    if (s[0] != '`') {
        if (closed)
            *closed = 0;
        return 0;
    }
    const char *p = s + 1;
    if (closed)
        *closed = 0;
    while (*p) {
        if (*p == '\\' &&
            (p[1] == '$' || p[1] == '`' || p[1] == '\\' ||
             p[1] == '\n')) {
            p += 2;
        } else if (*p == '`') {
            if (closed)
                *closed = 1;
            return (size_t)(p + 1 - s);
        } else {
            p++;
        }
    }
    return strlen(s);
}

size_t lex_scan_backquote(const char *s) {
    if (!s)
        return 0;
    int closed = 0;
    return scan_backquote_ex(s, &closed);
}

static size_t scan_dquote_inner(const char *s, int *closed) {
    /* s points at the opening double quote. */
    const char *p = s + 1;
    int done = 0;
    while (*p) {
        if (*p == '"') {
            done = 1;
            p++;
            break;
        } else if (*p == '\\' &&
                   (p[1] == '$' || p[1] == '`' || p[1] == '"' ||
                    p[1] == '\\' || p[1] == '\n')) {
            p += 2;
        } else if (p[0] == '$' && p[1] == '(') {
            p += scan_dollar_paren_ex(p, NULL, NULL);
        } else if (p[0] == '$' && p[1] == '{') {
            p += scan_dollar_brace_ctx(p, NULL, 1);
        } else if (*p == '`') {
            p += scan_backquote_ex(p, NULL);
        } else {
            p++;
        }
    }
    if (closed)
        *closed = done;
    return (size_t)(p - s);
}

int lex_word_complete(const char *s) {
    const char *p = s;
    while (*p) {
        int closed = 1;
        if (p[0] == '$' && p[1] == '\'') {
            p += scan_dollar_squote_ex(p, &closed);
            if (!closed)
                return 0;
        } else if (*p == '\'') {
            p++;
            while (*p && *p != '\'')
                p++;
            if (!*p)
                return 0;
            p++;
        } else if (*p == '"') {
            p += scan_dquote_ex(p, &closed);
            if (!closed)
                return 0;
        } else if (*p == '\\') {
            if (!p[1])
                return 0; /* trailing backslash */
            p += 2;
        } else if (p[0] == '$' && p[1] == '(') {
            p += scan_dollar_paren_ex(p, NULL, &closed);
            if (!closed)
                return 0;
        } else if (p[0] == '$' && p[1] == '{') {
            p += scan_dollar_brace_ex(p, &closed);
            if (!closed)
                return 0;
        } else if (*p == '`') {
            p += scan_backquote_ex(p, &closed);
            if (!closed)
                return 0;
        } else {
            p++;
        }
    }
    return 1;
}

/*
 * Recursion guard for the scanners: a word nesting $(...) tens of
 * thousands deep must report unterminated, not overflow the stack.
 * The shell is single-threaded, so a plain counter suffices.
 */
static int g_scan_depth = 0;
#define CRUSH_MAX_SCAN_DEPTH 512

static size_t scan_dollar_paren_ex(const char *s, int *is_arith,
                                   int *closed) {
    if (++g_scan_depth > CRUSH_MAX_SCAN_DEPTH) {
        g_scan_depth--;
        if (is_arith)
            *is_arith = 0;
        if (closed)
            *closed = 0;
        return strlen(s);
    }
    size_t len = scan_dollar_paren_inner(s, is_arith, closed);
    g_scan_depth--;
    return len;
}

static size_t scan_dollar_brace_ctx(const char *s, int *closed,
                                    int in_dquote) {
    if (++g_scan_depth > CRUSH_MAX_SCAN_DEPTH) {
        g_scan_depth--;
        if (closed)
            *closed = 0;
        return strlen(s);
    }
    size_t len = scan_dollar_brace_inner_ctx(s, closed, in_dquote);
    g_scan_depth--;
    return len;
}

static size_t scan_dollar_brace_ex(const char *s, int *closed) {
    return scan_dollar_brace_ctx(s, closed, 0);
}

static size_t scan_dquote_ex(const char *s, int *closed) {
    if (++g_scan_depth > CRUSH_MAX_SCAN_DEPTH) {
        g_scan_depth--;
        if (closed)
            *closed = 0;
        return strlen(s);
    }
    size_t len = scan_dquote_inner(s, closed);
    g_scan_depth--;
    return len;
}

/* ------------------------------------------------------------------ */
/* Tokeniser                                                           */
/* ------------------------------------------------------------------ */

/* Side channels from the most recent lexing (see lexer.h). */
static int g_comment_start = -1;
static int *g_tok_cols = NULL;
static int g_tok_cols_cap = 0;
static int g_tok_cols_n = 0;

int lex_last_comment_start(void) {
    return g_comment_start;
}

int lex_token_column(int index) {
    if (index < 0 || index >= g_tok_cols_n)
        return 0;
    return g_tok_cols[index];
}

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
    int line;        /* 1-based line of pos */
    size_t line_start; /* offset of the current line's first byte */
    Token *toks;
    int n;
    int cap;
    int *heredocs; /* token indices awaiting bodies, in order */
    int nheredocs;
    int heredoc_cap;
} Lexer;

/* Move pos forward, keeping line/line_start exact. */
static void lex_advance(Lexer *lx, size_t new_pos) {
    while (lx->pos < new_pos) {
        if (lx->src[lx->pos] == '\n') {
            lx->line++;
            lx->line_start = lx->pos + 1;
        }
        lx->pos++;
    }
}

static Token *lex_push(Lexer *lx, TokType type, size_t start, size_t end) {
    if (lx->n + 1 > lx->cap) {
        lx->cap = lx->cap ? lx->cap * 2 : 16;
        lx->toks = xrealloc(lx->toks, sizeof(Token) * (size_t)lx->cap);
    }
    if (lx->n + 1 > g_tok_cols_cap) {
        g_tok_cols_cap = g_tok_cols_cap ? g_tok_cols_cap * 2 : 16;
        g_tok_cols = xrealloc(g_tok_cols,
                              sizeof(int) * (size_t)g_tok_cols_cap);
    }
    Token *tok = &lx->toks[lx->n];
    memset(tok, 0, sizeof(*tok));
    tok->type = type;
    tok->start = (int)start;
    tok->end = (int)end;
    tok->line = lx->line;
    /* Column of the token start within its physical line. Every
     * caller pushes before advancing past the token, so line_start
     * still describes the line the token starts on. */
    g_tok_cols[lx->n] = (int)(start - lx->line_start) + 1;
    lx->n++;
    return tok;
}

/* End of the raw word starting at p (p is inside the source). */
static const char *scan_word_end(const char *p) {
    while (*p && !is_blank((unsigned char)*p) && *p != '\n' &&
           !is_operator_char((unsigned char)*p)) {
        if (p[0] == '$' && p[1] == '\'') {
            p += scan_dollar_squote_ex(p, NULL);
        } else if (*p == '\'') {
            p++;
            while (*p && *p != '\'')
                p++;
            if (*p)
                p++;
        } else if (*p == '"') {
            p += scan_dquote_ex(p, NULL);
        } else if (*p == '\\') {
            p += p[1] ? 2 : 1;
        } else if (p[0] == '$' && p[1] == '(') {
            p += scan_dollar_paren_ex(p, NULL, NULL);
        } else if (p[0] == '$' && p[1] == '{') {
            p += scan_dollar_brace_ex(p, NULL);
        } else if (*p == '`') {
            p += scan_backquote_ex(p, NULL);
        } else {
            p++;
        }
    }
    return p;
}

/*
 * Collect pending here-doc bodies. Called just after the newline
 * token ending the command line has been consumed. Bodies are read
 * in operator order; a body whose delimiter line never arrives
 * leaves its token's text NULL (incomplete input) and consumes the
 * rest of the source.
 */
static void lex_collect_heredocs(Lexer *lx) {
    for (int i = 0; i < lx->nheredocs; i++) {
        Token *tok = &lx->toks[lx->heredocs[i]];
        StrBuf body = {0};
        int found = 0;
        while (lx->pos < lx->len) {
            size_t line_start = lx->pos;
            const char *nl = strchr(lx->src + lx->pos, '\n');
            size_t line_end = nl ? (size_t)(nl - lx->src) : lx->len;
            size_t cmp = line_start;
            if (tok->strip_tabs)
                while (cmp < line_end && lx->src[cmp] == '\t')
                    cmp++;
            size_t cmp_len = line_end - cmp;
            if (cmp_len > 0 && lx->src[cmp + cmp_len - 1] == '\r')
                cmp_len--;
            int is_delim = cmp_len == strlen(tok->delim) &&
                           memcmp(lx->src + cmp, tok->delim,
                                  cmp_len) == 0;
            size_t next = nl ? line_end + 1 : line_end;
            if (is_delim) {
                lex_advance(lx, next);
                found = 1;
                break;
            }
            size_t body_start = line_start;
            if (tok->strip_tabs)
                while (body_start < line_end &&
                       lx->src[body_start] == '\t')
                    body_start++;
            sb_putn(&body, lx->src + body_start, line_end - body_start);
            if (nl)
                sb_putc(&body, '\n');
            lex_advance(lx, next);
        }
        if (found)
            tok->text = sb_steal(&body);
        else
            sb_free(&body); /* text stays NULL: incomplete */
    }
    lx->nheredocs = 0;
}

/* Is this raw word exactly digits or `-`, optionally quoted?
 * (`>& 2`, `>&'2'`, `>& -`.) On a match stores the fd, or -1 for
 * the close form, in *fd_out. */
static int word_is_fd(const char *word, size_t len, int *fd_out) {
    size_t i = 0;
    if (len >= 2 && (word[0] == '\'' || word[0] == '"') &&
        word[len - 1] == word[0]) {
        i = 1;
        len--;
    }
    if (len - i == 1 && word[i] == '-') {
        *fd_out = -1;
        return 1;
    }
    if (len - i == 0)
        return 0;
    long v = 0;
    for (size_t j = i; j < len; j++) {
        if (!isdigit((unsigned char)word[j]))
            return 0;
        v = v * 10 + (word[j] - '0');
        if (v > 1024)
            return 0;
    }
    *fd_out = (int)v;
    return 1;
}

/* Does this raw target word need expansion before it can be
 * classified as an fd number, `-` or a file name? (`>&$x`,
 * `2>&"$fd"`, `>&'2'`.) Plain words are classified here, once. */
static int word_needs_expansion(const char *word, size_t len) {
    for (size_t i = 0; i < len; i++)
        if (word[i] == '$' || word[i] == '`' ||
            word[i] == '\'' || word[i] == '"')
            return 1;
    return 0;
}

/*
 * Try to lex a redirection operator at lx->pos. Returns 1 when one
 * was lexed (lx->pos advanced past it, and past the delimiter word
 * for a here-doc), 0 when the text here is a word or another
 * operator. A digit run only counts as an fd prefix when directly
 * followed by `<` or `>`, so `echo 2 >f` keeps `2` an argument
 * while `echo 2>f` redirects stderr.
 */
static int lex_redirection(Lexer *lx) {
    const char *src = lx->src;
    size_t start = lx->pos;
    const char *p = src + start;
    int fd = -1;

    if (isdigit((unsigned char)*p)) {
        const char *q = p;
        long v = 0;
        while (isdigit((unsigned char)*q)) {
            v = v * 10 + (*q - '0');
            q++;
        }
        if ((*q != '<' && *q != '>') || v > 1024)
            return 0; /* a word (or an absurd fd: also a word) */
        fd = (int)v;
        p = q;
    } else if (p[0] == '&' && p[1] == '>') {
        int append = p[2] == '>';
        Token *tok = lex_push(lx, T_REDIR_FILE, start,
                              start + (append ? 3 : 2));
        tok->fd = 1;
        tok->append = append;
        tok->both = 1;
        lex_advance(lx, start + (append ? 3 : 2));
        return 1;
    } else if (*p != '<' && *p != '>') {
        return 0;
    }

    int input = *p == '<';
    if (fd < 0)
        fd = input ? 0 : 1;
    p++; /* past '<' or '>' */

    if (input && p[0] == '<' && p[1] == '<') {
        Token *tok = lex_push(lx, T_REDIR_HERESTRING, start,
                              (size_t)(p + 2 - src));
        tok->fd = fd;
        lex_advance(lx, (size_t)(p + 2 - src));
        return 1;
    }
    if (input && p[0] == '<') {
        /* Here-doc: <<EOF / <<-EOF. The delimiter word is consumed
         * here; the body is collected at the newline. */
        int strip = p[1] == '-';
        const char *after_op = p + (strip ? 2 : 1);
        char *delim = NULL;
        int expand = 1;
        size_t used = parse_heredoc_delim(after_op, &delim, &expand);
        if (used == 0) {
            const char *rest = skip_blanks(after_op);
            if (*rest == '\0') {
                /* `cat <<` at end of input: more input could
                 * supply the delimiter and body. */
                Token *tok = lex_push(lx, T_REDIR_HEREDOC, start,
                                      (size_t)(after_op - src));
                tok->fd = fd;
                tok->delim = xstrdup("");
                tok->expand_body = 1;
                tok->strip_tabs = strip;
                lex_advance(lx, lx->len);
                return 1;
            }
            /* `cat <<` then a newline/operator/comment: a definite
             * syntax error, reported via T_BAD_REDIR. */
            lex_push(lx, T_BAD_REDIR, start, (size_t)(after_op - src));
            lex_advance(lx, (size_t)(after_op - src));
            return 1;
        }
        Token *tok = lex_push(lx, T_REDIR_HEREDOC, start,
                              (size_t)(after_op - src));
        tok->fd = fd;
        tok->delim = delim;
        tok->expand_body = expand;
        tok->strip_tabs = strip;
        if (lx->nheredocs + 1 > lx->heredoc_cap) {
            lx->heredoc_cap = lx->heredoc_cap ? lx->heredoc_cap * 2 : 4;
            lx->heredocs = xrealloc(lx->heredocs,
                                    sizeof(int) *
                                        (size_t)lx->heredoc_cap);
        }
        lx->heredocs[lx->nheredocs++] = lx->n - 1;
        lex_advance(lx, (size_t)(after_op + used - src));
        return 1;
    }
    if (!input && *p == '>') { /* >> */
        Token *tok = lex_push(lx, T_REDIR_FILE, start,
                              (size_t)(p + 1 - src));
        tok->fd = fd;
        tok->append = 1;
        lex_advance(lx, (size_t)(p + 1 - src));
        return 1;
    }
    if (!input && *p == '|') { /* >| */
        Token *tok = lex_push(lx, T_REDIR_FILE, start,
                              (size_t)(p + 1 - src));
        tok->fd = fd;
        tok->clobber = 1;
        lex_advance(lx, (size_t)(p + 1 - src));
        return 1;
    }
    if (input && *p == '>') { /* <> */
        Token *tok = lex_push(lx, T_REDIR_FILE, start,
                              (size_t)(p + 1 - src));
        tok->fd = fd;
        tok->read_write = 1;
        lex_advance(lx, (size_t)(p + 1 - src));
        return 1;
    }
    if (*p == '&') {
        p++; /* past '&': p is the would-be fd word */
        if (isdigit((unsigned char)*p)) {
            const char *q = p;
            long v = 0;
            while (isdigit((unsigned char)*q)) {
                v = v * 10 + (*q - '0');
                q++;
            }
            int continuation = *q && !is_blank((unsigned char)*q) &&
                               *q != '\n' &&
                               !is_operator_char((unsigned char)*q) &&
                               *q != '#';
            if (!continuation && v <= 1024) {
                Token *tok = lex_push(lx, T_REDIR_DUP, start,
                                      (size_t)(q - src));
                tok->fd = fd;
                tok->input = input;
                tok->from_fd = (int)v;
                lex_advance(lx, (size_t)(q - src));
                return 1;
            }
            if (!input && fd == 1 && *q != '-') {
                /* `>&2x`: both streams to the file named 2x (bash).
                 * The target word is lexed next, digits included. */
                Token *tok = lex_push(lx, T_REDIR_FILE, start,
                                      (size_t)(p - src));
                tok->fd = 1;
                tok->both = 1;
                lex_advance(lx, (size_t)(p - src));
                return 1;
            }
            /* `2>&1x`, `<&0x`, `>&2-`: bad fd number (dash). */
            lex_push(lx, T_BAD_REDIR, start, (size_t)(p - src));
            lex_advance(lx, (size_t)(p - src));
            return 1;
        }
        if (*p == '-') { /* n>&- / n<&- */
            Token *tok = lex_push(lx, T_REDIR_CLOSE, start,
                                  (size_t)(p + 1 - src));
            tok->fd = fd;
            lex_advance(lx, (size_t)(p + 1 - src));
            return 1;
        }
        /* The target is the next word, attached or after blanks.
         * `>& 2` and `2>& 1` are still fd dups and `>& -` a
         * close, in dash and bash alike, so look at that word
         * before deciding. A word that needs expansion first
         * (`>&$x`) cannot be classified yet: mark it dup_word
         * and let the executor decide once it has expanded. */
        const char *word = skip_blanks(p);
        if (*word && *word != '\n' && *word != '#') {
            const char *word_end = scan_word_end(word);
            int target_fd = 0;
            if (word_end > word &&
                word_is_fd(word, (size_t)(word_end - word),
                           &target_fd)) {
                Token *tok = lex_push(
                    lx, target_fd < 0 ? T_REDIR_CLOSE : T_REDIR_DUP,
                    start, (size_t)(word_end - src));
                tok->fd = fd;
                tok->input = input;
                tok->from_fd = target_fd < 0 ? 0 : target_fd;
                lex_advance(lx, (size_t)(word_end - src));
                return 1;
            }
            if (word_end > word &&
                word_needs_expansion(word,
                                     (size_t)(word_end - word))) {
                Token *tok = lex_push(lx, T_REDIR_FILE, start,
                                      (size_t)(p - src));
                tok->fd = fd;
                tok->input = input;
                tok->dup_word = 1;
                tok->both = !input && fd == 1;
                lex_advance(lx, (size_t)(p - src));
                return 1;
            }
        }
        if (!input && fd == 1) {
            /* `>&file` / `>& file`: both streams to the file
             * the next word names. */
            Token *tok = lex_push(lx, T_REDIR_FILE, start,
                                  (size_t)(p - src));
            tok->fd = 1;
            tok->both = 1;
            lex_advance(lx, (size_t)(p - src));
            return 1;
        }
        /* `2>&file`, `<&file`: ambiguous redirect. */
        lex_push(lx, T_BAD_REDIR, start, (size_t)(p - src));
        lex_advance(lx, (size_t)(p - src));
        return 1;
    }

    Token *tok = lex_push(lx, T_REDIR_FILE, start, (size_t)(p - src));
    tok->fd = fd;
    tok->input = input;
    lex_advance(lx, (size_t)(p - src));
    return 1;
}

Token *lex_program(const char *source, int *out_n) {
    Lexer lx;
    memset(&lx, 0, sizeof(lx));
    lx.src = source;
    lx.len = strlen(source);
    lx.line = 1;
    g_tok_cols_n = 0;
    g_comment_start = -1;

    for (;;) {
        /* Blanks and line continuations between tokens. */
        const char *p = skip_blanks(lx.src + lx.pos);
        lex_advance(&lx, (size_t)(p - lx.src));
        if (lx.pos >= lx.len)
            break;
        size_t start = lx.pos;
        p = lx.src + start;

        if (*p == '#') {
            /* Comment to end of line; the newline token (and any
             * here-doc collection) follows next iteration. */
            if (g_comment_start < 0)
                g_comment_start = (int)start;
            const char *nl = strchr(p, '\n');
            lex_advance(&lx, nl ? (size_t)(nl - lx.src) : lx.len);
            continue;
        }
        if (*p == '\n') {
            lex_push(&lx, T_NEWLINE, start, start + 1);
            lex_advance(&lx, start + 1);
            if (lx.nheredocs > 0)
                lex_collect_heredocs(&lx);
            continue;
        }
        /* Longest operators first. */
        static const struct {
            const char *spelling;
            TokType type;
        } ops[] = {
            {";;&", T_DSEMI_AND}, {";;", T_DSEMI}, {";&", T_SEMI_AND},
            {"&&", T_AND},        {"||", T_OR},    {";", T_SEMI},
            {"|", T_PIPE},        {"(", T_LPAREN}, {")", T_RPAREN},
            {NULL, T_END}
        };
        int matched = 0;
        for (int i = 0; ops[i].spelling; i++) {
            size_t olen = strlen(ops[i].spelling);
            if (strncmp(p, ops[i].spelling, olen) == 0) {
                lex_push(&lx, ops[i].type, start, start + olen);
                lex_advance(&lx, start + olen);
                matched = 1;
                break;
            }
        }
        if (matched)
            continue;
        if (lex_redirection(&lx))
            continue;
        if (*p == '&') {
            lex_push(&lx, T_AMP, start, start + 1);
            lex_advance(&lx, start + 1);
            continue;
        }
        /* A word, kept raw for the expander. */
        const char *end = scan_word_end(p);
        int word_line = lx.line;
        Token *tok = lex_push(&lx, T_WORD, start,
                              (size_t)(end - lx.src));
        tok->line = word_line;
        tok->text = xstrndup(p, (size_t)(end - p));
        lex_advance(&lx, (size_t)(end - lx.src));
    }

    Token *end_tok = lex_push(&lx, T_END, lx.len, lx.len);
    end_tok->line = lx.line;
    free(lx.heredocs);
    g_tok_cols_n = lx.n;
    *out_n = lx.n;
    return lx.toks;
}

Token *lex_line(const char *line, int *out_n) {
    return lex_program(line, out_n);
}

void free_tokens(Token *toks, int n) {
    if (!toks)
        return;
    for (int i = 0; i < n; i++) {
        free(toks[i].text);
        free(toks[i].delim);
    }
    free(toks);
}

/*
 * Incompleteness probe: lex and parse with diagnostics suppressed,
 * so the answer can never disagree with the real parser. The side
 * channels of the caller's last lexing are preserved.
 */
int lex_line_incomplete(const char *source) {
    int saved_comment = g_comment_start;
    int saved_n = g_tok_cols_n;
    int *saved_cols = NULL;
    if (saved_n > 0) {
        saved_cols = xmalloc(sizeof(int) * (size_t)saved_n);
        memcpy(saved_cols, g_tok_cols, sizeof(int) * (size_t)saved_n);
    }

    int ntok = 0;
    Token *toks = lex_program(source, &ntok);
    Node *root = NULL;
    ParseError err;
    memset(&err, 0, sizeof(err));
    int rc = parse_program(toks, ntok, source, &root, &err);
    int result = 0;
    if (rc != 0 && err.incomplete) {
        /* Convert the error's line/column to a 1-based byte
         * offset, the historical return convention. */
        size_t offset = 0;
        int line = 1;
        while (line < err.line && source[offset]) {
            if (source[offset] == '\n')
                line++;
            offset++;
        }
        offset += err.col > 0 ? (size_t)(err.col - 1) : 0;
        result = (int)offset + 1;
        if (result < 1)
            result = 1;
    }
    free_node(root);
    free_tokens(toks, ntok);

    g_comment_start = saved_comment;
    free(g_tok_cols);
    g_tok_cols = saved_cols;
    g_tok_cols_cap = saved_n;
    g_tok_cols_n = saved_n;
    return result;
}
