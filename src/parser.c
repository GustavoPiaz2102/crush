/**
 * @file parser.c
 * @brief Recursive-descent parser for the crush AST; see parser.h.
 *
 * Reserved words are recognised only in command position and only
 * with their exact raw spelling, so `echo if`, `if=1` and `'if' x`
 * are ordinary words. Nothing is printed here: failures fill in a
 * ParseError, with `incomplete` set when more input could fix the
 * program (end of input inside a construct, an unterminated quote
 * or substitution, a here-doc body that never arrived) and clear
 * for a definite syntax error.
 */
#include "crush.h"
#include <ctype.h>
#include <stdarg.h>

typedef struct {
    Token *toks;
    int n;
    int pos;
    const char *source;
    ParseError *err;
    int failed;
    int depth; /* compound nesting, capped by CRUSH_MAX_PARSE_DEPTH */
} Parser;

static Node *parse_list(Parser *p, const char *const *stop_words,
                        int stop_case_terms);
static Node *parse_command(Parser *p);
static Node *parse_compound(Parser *p, int trailing_redirs);

/* ------------------------------------------------------------------ */
/* Errors                                                              */
/* ------------------------------------------------------------------ */

static const Token *cur(Parser *p) {
    return &p->toks[p->pos < p->n ? p->pos : p->n - 1];
}

static const Token *peek(Parser *p, int ahead) {
    int i = p->pos + ahead;
    if (i >= p->n)
        i = p->n - 1;
    return &p->toks[i];
}

static int token_col(Parser *p, int idx) {
    if (!p->source)
        return lex_token_column(idx);
    int start = p->toks[idx].start;
    int col = 1;
    while (start > 0 && p->source[start - 1] != '\n') {
        start--;
        col++;
    }
    return col;
}

static const char *tok_spelling(Parser *p, const Token *t, char *buf,
                                size_t bufsz) {
    switch (t->type) {
    case T_WORD:             return t->text;
    case T_PIPE:             return "|";
    case T_AND:              return "&&";
    case T_OR:               return "||";
    case T_SEMI:             return ";";
    case T_DSEMI:            return ";;";
    case T_SEMI_AND:         return ";&";
    case T_DSEMI_AND:        return ";;&";
    case T_AMP:              return "&";
    case T_NEWLINE:          return "newline";
    case T_LPAREN:           return "(";
    case T_RPAREN:           return ")";
    case T_REDIR_FILE:
    case T_REDIR_DUP:
    case T_REDIR_CLOSE:
    case T_REDIR_HEREDOC:
    case T_REDIR_HERESTRING:
    case T_BAD_REDIR:
        if (p->source && t->end > t->start) {
            snprintf(buf, bufsz, "%.*s", t->end - t->start,
                     p->source + t->start);
            return buf;
        }
        return "redirection";
    case T_END:              return "end of input";
    }
    return "?";
}

/* Record the first failure; later ones are cascade noise. */
static void parse_error(Parser *p, int idx, int incomplete,
                        const char *fmt, ...) {
    if (p->failed)
        return;
    p->failed = 1;
    if (!p->err)
        return;
    p->err->incomplete = incomplete;
    p->err->line = p->toks[idx].line;
    p->err->col = token_col(p, idx);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err->message, sizeof(p->err->message), fmt, ap);
    va_end(ap);
}

static void error_unexpected(Parser *p, const char *expected) {
    const Token *t = cur(p);
    char buf[32];
    const char *spelling = tok_spelling(p, t, buf, sizeof(buf));
    if (t->type == T_END) {
        if (expected)
            parse_error(p, p->pos, 1,
                        "syntax error: unexpected end of input, "
                        "expected %s", expected);
        else
            parse_error(p, p->pos, 1,
                        "syntax error: unexpected end of input");
    } else if (expected) {
        parse_error(p, p->pos, 0,
                    "syntax error near unexpected token '%.40s', "
                    "expected %s", spelling, expected);
    } else {
        parse_error(p, p->pos, 0,
                    "syntax error near unexpected token '%.40s'",
                    spelling);
    }
}

/* Expect a reserved word closing a construct opened earlier. */
static int expect_word(Parser *p, const char *word, const char *opener,
                       int opener_line) {
    const Token *t = cur(p);
    if (t->type == T_WORD && strcmp(t->text, word) == 0) {
        p->pos++;
        return 0;
    }
    if (t->type == T_END) {
        parse_error(p, p->pos, 1,
                    "syntax error: unterminated '%s' opened at "
                    "line %d, expected '%s'", opener, opener_line,
                    word);
        return -1;
    }
    char expected[48];
    snprintf(expected, sizeof(expected), "'%s'", word);
    error_unexpected(p, expected);
    return -1;
}

/* A consumed word must have all its constructs closed; otherwise
 * the input simply has not finished arriving. */
static int check_word(Parser *p, int idx) {
    const Token *t = &p->toks[idx];
    if (t->type == T_WORD && !lex_word_complete(t->text)) {
        parse_error(p, idx, 1,
                    "syntax error: unterminated quote or "
                    "substitution in '%.40s'", t->text);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Node construction                                                   */
/* ------------------------------------------------------------------ */

static Node *node_new(Parser *p, NodeKind kind, int start_idx) {
    Node *node = xmalloc(sizeof(Node));
    memset(node, 0, sizeof(*node));
    node->kind = kind;
    node->line = p->toks[start_idx].line;
    node->start = p->toks[start_idx].start;
    node->end = node->start;
    return node;
}

static void node_finish(Parser *p, Node *node) {
    if (p->pos > 0)
        node->end = p->toks[p->pos - 1].end;
    if (node->end < node->start)
        node->end = node->start;
    free(node->text);
    node->text = NULL;
    if (p->source)
        node->text = xstrndup(p->source + node->start,
                              (size_t)(node->end - node->start));
}

static void node_add_kid(Node *node, Node *kid) {
    if (node->nkids + 1 > node->kid_cap) {
        node->kid_cap = node->kid_cap ? node->kid_cap * 2 : 4;
        node->kids = xrealloc(node->kids,
                              sizeof(Node *) * (size_t)node->kid_cap);
    }
    node->kids[node->nkids++] = kid;
}

static Redir *node_new_redir(Node *node) {
    if (node->nredirs + 1 > node->redir_cap) {
        node->redir_cap = node->redir_cap ? node->redir_cap * 2 : 4;
        node->redirs = xrealloc(node->redirs,
                                sizeof(Redir) *
                                    (size_t)node->redir_cap);
    }
    Redir *r = &node->redirs[node->nredirs++];
    memset(r, 0, sizeof(*r));
    return r;
}

static void node_add_word(Node *node, const char *word) {
    if (node->nwords + 1 > node->word_cap) {
        node->word_cap = node->word_cap ? node->word_cap * 2 : 8;
        node->words = xrealloc(node->words,
                               sizeof(char *) * (size_t)node->word_cap);
    }
    node->words[node->nwords++] = xstrdup(word);
}

static void cmd_add_arg(Node *node, const char *arg) {
    Command *c = &node->u.cmd;
    if (c->argc + 2 > c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->argv = xrealloc(c->argv, sizeof(char *) * (size_t)c->cap);
    }
    c->argv[c->argc++] = xstrdup(arg);
    c->argv[c->argc] = NULL;
}

static int is_word(const Token *t, const char *word) {
    return t->type == T_WORD && strcmp(t->text, word) == 0;
}

static int is_stop_word(const Token *t, const char *const *stop_words) {
    if (!stop_words || t->type != T_WORD)
        return 0;
    for (int i = 0; stop_words[i]; i++)
        if (strcmp(t->text, stop_words[i]) == 0)
            return 1;
    return 0;
}

static void skip_newlines(Parser *p) {
    while (cur(p)->type == T_NEWLINE)
        p->pos++;
}

/* ------------------------------------------------------------------ */
/* Redirections                                                        */
/* ------------------------------------------------------------------ */

static int is_redir_token(TokType type) {
    return type == T_REDIR_FILE || type == T_REDIR_DUP ||
           type == T_REDIR_CLOSE || type == T_REDIR_HEREDOC ||
           type == T_REDIR_HERESTRING || type == T_BAD_REDIR;
}

/* Parse one redirection at the current token into node's list. */
static int parse_redir(Parser *p, Node *node) {
    const Token *t = cur(p);
    int idx = p->pos;
    switch (t->type) {
    case T_REDIR_FILE:
    case T_REDIR_HERESTRING: {
        const Token *target = peek(p, 1);
        if (target->type != T_WORD) {
            if (target->type == T_END)
                parse_error(p, idx, 1,
                            "syntax error: redirection without a "
                            "target");
            else
                error_unexpected(p, "a redirection target");
            return -1;
        }
        if (check_word(p, idx + 1) < 0)
            return -1;
        Redir *r = node_new_redir(node);
        r->fd = t->fd;
        r->file = xstrdup(target->text);
        if (t->type == T_REDIR_HERESTRING) {
            r->kind = REDIR_HEREDOC;
            r->herestring = 1;
            r->expand_body = 1;
        } else {
            r->kind = REDIR_FILE;
            r->append = t->append;
            r->input = t->input;
            r->read_write = t->read_write;
            r->clobber = t->clobber;
            r->dup_word = t->dup_word;
            r->both = t->both;
            if (t->both && !t->dup_word) {
                /* &>file / >&file: stderr follows stdout. */
                Redir *dup = node_new_redir(node);
                dup->kind = REDIR_DUP;
                dup->fd = 2;
                dup->from_fd = 1;
            }
        }
        p->pos += 2;
        return 0;
    }
    case T_REDIR_DUP: {
        Redir *r = node_new_redir(node);
        r->kind = REDIR_DUP;
        r->fd = t->fd;
        r->input = t->input;
        r->from_fd = t->from_fd;
        p->pos++;
        return 0;
    }
    case T_REDIR_CLOSE: {
        Redir *r = node_new_redir(node);
        r->kind = REDIR_CLOSE;
        r->fd = t->fd;
        p->pos++;
        return 0;
    }
    case T_REDIR_HEREDOC: {
        if (!t->text) {
            parse_error(p, idx, 1,
                        "syntax error: unterminated here-doc, "
                        "expected delimiter '%.40s' on its own line",
                        t->delim ? t->delim : "");
            return -1;
        }
        Redir *r = node_new_redir(node);
        r->kind = REDIR_HEREDOC;
        r->fd = t->fd;
        r->expand_body = t->expand_body;
        r->body = xstrdup(t->text);
        p->pos++;
        return 0;
    }
    case T_BAD_REDIR:
        parse_error(p, idx, 0,
                    "syntax error: ambiguous redirect (bad fd "
                    "number; use &>file for both streams)");
        return -1;
    default:
        error_unexpected(p, "a redirection");
        return -1;
    }
}

static int parse_trailing_redirs(Parser *p, Node *node) {
    while (is_redir_token(cur(p)->type))
        if (parse_redir(p, node) < 0)
            return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Simple commands                                                     */
/* ------------------------------------------------------------------ */

static Node *parse_simple(Parser *p) {
    Node *node = node_new(p, NODE_SIMPLE, p->pos);
    for (;;) {
        const Token *t = cur(p);
        if (t->type == T_WORD) {
            if (check_word(p, p->pos) < 0) {
                free_node(node);
                return NULL;
            }
            cmd_add_arg(node, t->text);
            p->pos++;
        } else if (is_redir_token(t->type)) {
            if (parse_redir(p, node) < 0) {
                free_node(node);
                return NULL;
            }
        } else {
            break;
        }
    }
    if (node->u.cmd.argc == 0 && node->nredirs == 0) {
        error_unexpected(p, "a command");
        free_node(node);
        return NULL;
    }
    node_finish(p, node);
    return node;
}

/* ------------------------------------------------------------------ */
/* Compound commands                                                   */
/* ------------------------------------------------------------------ */

/* A compound body list must not be empty: `if true; then fi` is a
 * definite error, `if true; then` at end of input is incomplete. */
static int require_nonempty(Parser *p, Node *list, const char *what) {
    if (list->nkids > 0)
        return 0;
    if (cur(p)->type == T_END)
        parse_error(p, p->pos, 1,
                    "syntax error: unexpected end of input, "
                    "expected %s", what);
    else
        error_unexpected(p, what);
    return -1;
}

static const char *const STOP_THEN[] = {"then", NULL};
static const char *const STOP_ELIF_ELSE_FI[] = {"elif", "else", "fi",
                                                NULL};
static const char *const STOP_FI[] = {"fi", NULL};
static const char *const STOP_DO[] = {"do", NULL};
static const char *const STOP_DONE[] = {"done", NULL};
static const char *const STOP_ESAC[] = {"esac", NULL};
static const char *const STOP_RBRACE[] = {"}", NULL};

static Node *parse_if(Parser *p, int trailing_redirs) {
    int start = p->pos;
    int opener_line = cur(p)->line;
    const char *opener = cur(p)->text; /* "if" or "elif" */
    Node *node = node_new(p, NODE_IF, start);
    p->pos++; /* if / elif */

    Node *cond = parse_list(p, STOP_THEN, 0);
    if (!cond)
        goto fail;
    node_add_kid(node, cond);
    if (require_nonempty(p, cond, "a condition before 'then'") < 0)
        goto fail;
    if (expect_word(p, "then", opener, opener_line) < 0)
        goto fail;

    Node *then_list = parse_list(p, STOP_ELIF_ELSE_FI, 0);
    if (!then_list)
        goto fail;
    node_add_kid(node, then_list);
    if (require_nonempty(p, then_list, "a command after 'then'") < 0)
        goto fail;

    if (is_word(cur(p), "elif")) {
        if (p->depth >= CRUSH_MAX_PARSE_DEPTH) {
            parse_error(p, p->pos, 0,
                        "syntax error: compound commands nested "
                        "too deeply (limit %d)",
                        CRUSH_MAX_PARSE_DEPTH);
            goto fail;
        }
        p->depth++;
        Node *nested = parse_if(p, 0);
        p->depth--;
        if (!nested)
            goto fail;
        node_add_kid(node, nested);
    } else if (is_word(cur(p), "else")) {
        p->pos++;
        Node *else_list = parse_list(p, STOP_FI, 0);
        if (!else_list)
            goto fail;
        node_add_kid(node, else_list);
        if (require_nonempty(p, else_list,
                             "a command after 'else'") < 0)
            goto fail;
        if (expect_word(p, "fi", opener, opener_line) < 0)
            goto fail;
    } else {
        node_add_kid(node, NULL);
        if (expect_word(p, "fi", opener, opener_line) < 0)
            goto fail;
    }
    if (trailing_redirs && parse_trailing_redirs(p, node) < 0)
        goto fail;
    node_finish(p, node);
    return node;
fail:
    free_node(node);
    return NULL;
}

static Node *parse_while(Parser *p, int trailing_redirs) {
    int start = p->pos;
    int opener_line = cur(p)->line;
    const char *opener = cur(p)->text; /* "while" or "until" */
    Node *node = node_new(p, NODE_WHILE, start);
    node->until = strcmp(opener, "until") == 0;
    p->pos++;

    Node *cond = parse_list(p, STOP_DO, 0);
    if (!cond)
        goto fail;
    node_add_kid(node, cond);
    if (require_nonempty(p, cond, "a condition before 'do'") < 0)
        goto fail;
    if (expect_word(p, "do", opener, opener_line) < 0)
        goto fail;

    Node *body = parse_list(p, STOP_DONE, 0);
    if (!body)
        goto fail;
    node_add_kid(node, body);
    if (require_nonempty(p, body, "a command after 'do'") < 0)
        goto fail;
    if (expect_word(p, "done", opener, opener_line) < 0)
        goto fail;
    if (trailing_redirs && parse_trailing_redirs(p, node) < 0)
        goto fail;
    node_finish(p, node);
    return node;
fail:
    free_node(node);
    return NULL;
}

/* Shape check for a for-loop variable, which (unlike a function
 * name) may be a reserved word in POSIX shells: `for if in a`. */
static int is_name_shape(const char *s) {
    if (!isalpha((unsigned char)s[0]) && s[0] != '_')
        return 0;
    for (int i = 1; s[i]; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_')
            return 0;
    return 1;
}

static Node *parse_for(Parser *p, int trailing_redirs) {
    int start = p->pos;
    int opener_line = cur(p)->line;
    Node *node = node_new(p, NODE_FOR, start);
    p->pos++; /* for */

    const Token *name = cur(p);
    if (name->type == T_END) {
        parse_error(p, p->pos, 1,
                    "syntax error: unexpected end of input, "
                    "expected a for-loop variable");
        goto fail;
    }
    if (name->type != T_WORD || !is_name_shape(name->text)) {
        char buf[32];
        parse_error(p, p->pos, 0,
                    "syntax error: bad for-loop variable '%.40s'",
                    tok_spelling(p, name, buf, sizeof(buf)));
        goto fail;
    }
    node->name = xstrdup(name->text);
    p->pos++;

    if (is_word(cur(p), "in")) {
        node->has_words = 1;
        p->pos++;
        /* Word list until ';' or a newline. Reserved words are
         * ordinary list items here (`for i in do done`). */
        for (;;) {
            const Token *t = cur(p);
            if (t->type == T_WORD) {
                if (check_word(p, p->pos) < 0)
                    goto fail;
                node_add_word(node, t->text);
                p->pos++;
            } else if (t->type == T_SEMI || t->type == T_NEWLINE) {
                p->pos++;
                break;
            } else if (t->type == T_END) {
                parse_error(p, p->pos, 1,
                            "syntax error: unterminated 'for' "
                            "opened at line %d, expected 'do'",
                            opener_line);
                goto fail;
            } else {
                error_unexpected(p, "a word, ';' or a newline in "
                                    "the for-loop list");
                goto fail;
            }
        }
        skip_newlines(p);
    } else if (cur(p)->type == T_SEMI ||
               cur(p)->type == T_NEWLINE) {
        p->pos++;
        skip_newlines(p);
        if (is_word(cur(p), "in")) {
            /* for v #comment \n in words; do ... */
            node->has_words = 1;
            p->pos++;
            for (;;) {
                const Token *t = cur(p);
                if (t->type == T_WORD) {
                    if (check_word(p, p->pos) < 0)
                        goto fail;
                    node_add_word(node, t->text);
                    p->pos++;
                } else if (t->type == T_SEMI ||
                           t->type == T_NEWLINE) {
                    p->pos++;
                    break;
                } else {
                    error_unexpected(p, "a word, ';' or a newline "
                                        "in the for-loop list");
                    goto fail;
                }
            }
            skip_newlines(p);
        }
    } else if (!is_word(cur(p), "do")) {
        if (cur(p)->type == T_END)
            parse_error(p, p->pos, 1,
                        "syntax error: unterminated 'for' opened "
                        "at line %d, expected 'do'", opener_line);
        else
            error_unexpected(p, "'in', ';', a newline or 'do' "
                                "after the for-loop variable");
        goto fail;
    }
    /* `for i do ...` (no separator) also reaches here. */
    if (expect_word(p, "do", "for", opener_line) < 0)
        goto fail;

    Node *body = parse_list(p, STOP_DONE, 0);
    if (!body)
        goto fail;
    node_add_kid(node, body);
    if (require_nonempty(p, body, "a command after 'do'") < 0)
        goto fail;
    if (expect_word(p, "done", "for", opener_line) < 0)
        goto fail;
    if (trailing_redirs && parse_trailing_redirs(p, node) < 0)
        goto fail;
    node_finish(p, node);
    return node;
fail:
    free_node(node);
    return NULL;
}

static CaseArm *node_new_arm(Node *node) {
    if (node->narms + 1 > node->arm_cap) {
        node->arm_cap = node->arm_cap ? node->arm_cap * 2 : 4;
        node->arms = xrealloc(node->arms,
                              sizeof(CaseArm) * (size_t)node->arm_cap);
    }
    CaseArm *arm = &node->arms[node->narms++];
    memset(arm, 0, sizeof(*arm));
    arm->term = CASE_BREAK;
    return arm;
}

static void arm_add_pattern(CaseArm *arm, const char *pattern) {
    if (arm->npatterns + 1 > arm->cap) {
        arm->cap = arm->cap ? arm->cap * 2 : 4;
        arm->patterns = xrealloc(arm->patterns,
                                 sizeof(char *) * (size_t)arm->cap);
    }
    arm->patterns[arm->npatterns++] = xstrdup(pattern);
}

static Node *parse_case(Parser *p, int trailing_redirs) {
    int start = p->pos;
    int opener_line = cur(p)->line;
    Node *node = node_new(p, NODE_CASE, start);
    p->pos++; /* case */

    const Token *subject = cur(p);
    if (subject->type == T_END) {
        parse_error(p, p->pos, 1,
                    "syntax error: unexpected end of input, "
                    "expected a case subject word");
        goto fail;
    }
    if (subject->type != T_WORD) {
        error_unexpected(p, "a case subject word");
        goto fail;
    }
    if (check_word(p, p->pos) < 0)
        goto fail;
    node->subject = xstrdup(subject->text);
    p->pos++;

    skip_newlines(p);
    if (is_word(cur(p), "in"))
        p->pos++;

    for (;;) {
        skip_newlines(p);
        const Token *t = cur(p);
        if (t->type == T_END) {
            parse_error(p, p->pos, 1,
                        "syntax error: unterminated 'case' opened "
                        "at line %d, expected 'esac'", opener_line);
            goto fail;
        }
        /* `esac` ends the case; as a pattern it needs the
         * parenthesised form `(esac)`, as in dash. */
        if (is_word(t, "esac")) {
            p->pos++;
            break;
        }

        CaseArm *arm = node_new_arm(node);
        if (cur(p)->type == T_LPAREN)
            p->pos++;
        for (;;) {
            const Token *pat = cur(p);
            if (pat->type == T_END) {
                parse_error(p, p->pos, 1,
                            "syntax error: unterminated 'case' "
                            "opened at line %d, expected a pattern",
                            opener_line);
                goto fail;
            }
            if (pat->type != T_WORD) {
                error_unexpected(p, "a case pattern");
                goto fail;
            }
            if (check_word(p, p->pos) < 0)
                goto fail;
            arm_add_pattern(arm, pat->text);
            p->pos++;
            if (cur(p)->type == T_PIPE) {
                p->pos++;
                continue;
            }
            break;
        }
        if (cur(p)->type != T_RPAREN) {
            if (cur(p)->type == T_END)
                parse_error(p, p->pos, 1,
                            "syntax error: unterminated 'case' "
                            "opened at line %d, expected ')'",
                            opener_line);
            else
                error_unexpected(p, "')' after the case pattern");
            goto fail;
        }
        p->pos++; /* ) */

        Node *body = parse_list(p, STOP_ESAC, 1);
        if (!body)
            goto fail;
        if (body->nkids == 0) {
            free_node(body);
            arm->body = NULL;
        } else {
            arm->body = body;
        }

        const Token *term = cur(p);
        if (term->type == T_DSEMI) {
            arm->term = CASE_BREAK;
            p->pos++;
        } else if (term->type == T_SEMI_AND) {
            arm->term = CASE_FALLTHROUGH;
            p->pos++;
        } else if (term->type == T_DSEMI_AND) {
            arm->term = CASE_RETEST;
            p->pos++;
        } else if (is_word(term, "esac")) {
            arm->term = CASE_BREAK; /* final arm, no terminator */
        } else if (term->type == T_END) {
            parse_error(p, p->pos, 1,
                        "syntax error: unterminated 'case' opened "
                        "at line %d, expected 'esac'", opener_line);
            goto fail;
        } else {
            error_unexpected(p, "';;' or 'esac' after the case arm");
            goto fail;
        }
    }
    if (trailing_redirs && parse_trailing_redirs(p, node) < 0)
        goto fail;
    node_finish(p, node);
    return node;
fail:
    free_node(node);
    return NULL;
}

static Node *parse_group(Parser *p, int trailing_redirs) {
    int start = p->pos;
    int opener_line = cur(p)->line;
    Node *node = node_new(p, NODE_GROUP, start);
    node->subshell = cur(p)->type == T_LPAREN;
    p->pos++; /* { or ( */

    Node *body = parse_list(p, node->subshell ? NULL : STOP_RBRACE, 0);
    if (!body)
        goto fail;
    node_add_kid(node, body);
    if (require_nonempty(p, body,
                         node->subshell ? "a command after '('"
                                        : "a command after '{'") < 0)
        goto fail;
    if (node->subshell) {
        if (cur(p)->type != T_RPAREN) {
            if (cur(p)->type == T_END)
                parse_error(p, p->pos, 1,
                            "syntax error: unterminated '(' opened "
                            "at line %d, expected ')'", opener_line);
            else
                error_unexpected(p, "')'");
            goto fail;
        }
        p->pos++;
    } else {
        if (expect_word(p, "}", "{", opener_line) < 0)
            goto fail;
    }
    if (trailing_redirs && parse_trailing_redirs(p, node) < 0)
        goto fail;
    node_finish(p, node);
    return node;
fail:
    free_node(node);
    return NULL;
}

/* Does the current token start a compound command? */
static int starts_compound(Parser *p) {
    const Token *t = cur(p);
    if (t->type == T_LPAREN)
        return 1;
    if (t->type != T_WORD)
        return 0;
    return strcmp(t->text, "{") == 0 || strcmp(t->text, "if") == 0 ||
           strcmp(t->text, "for") == 0 ||
           strcmp(t->text, "while") == 0 ||
           strcmp(t->text, "until") == 0 ||
           strcmp(t->text, "case") == 0;
}

static Node *parse_compound(Parser *p, int trailing_redirs) {
    if (p->depth >= CRUSH_MAX_PARSE_DEPTH) {
        parse_error(p, p->pos, 0,
                    "syntax error: compound commands nested too "
                    "deeply (limit %d)", CRUSH_MAX_PARSE_DEPTH);
        return NULL;
    }
    const Token *t = cur(p);
    p->depth++;
    Node *node;
    if (t->type == T_LPAREN || is_word(t, "{"))
        node = parse_group(p, trailing_redirs);
    else if (is_word(t, "if"))
        node = parse_if(p, trailing_redirs);
    else if (is_word(t, "while") || is_word(t, "until"))
        node = parse_while(p, trailing_redirs);
    else if (is_word(t, "for"))
        node = parse_for(p, trailing_redirs);
    else if (is_word(t, "case"))
        node = parse_case(p, trailing_redirs);
    else {
        error_unexpected(p, "a compound command");
        node = NULL;
    }
    p->depth--;
    return node;
}

/* No newline may intervene in `name ( )` (dash and bash agree);
 * without the source we cannot tell, and accept. */
static int gap_has_newline(Parser *p, int idx) {
    if (!p->source)
        return 0;
    for (int i = p->toks[idx].end; i < p->toks[idx + 1].start; i++)
        if (p->source[i] == '\n')
            return 1;
    return 0;
}

static Node *parse_funcdef_body(Parser *p, Node *node,
                                const char *name, int opener_line) {
    skip_newlines(p);
    if (!starts_compound(p)) {
        if (cur(p)->type == T_END)
            parse_error(p, p->pos, 1,
                        "syntax error: unexpected end of input, "
                        "expected a function body for '%s'", name);
        else
            error_unexpected(p, "a compound command as the "
                                "function body");
        (void)opener_line;
        return NULL;
    }
    Node *body = parse_compound(p, 0);
    if (!body)
        return NULL;
    node_add_kid(node, body);
    if (parse_trailing_redirs(p, node) < 0)
        return NULL;
    node_finish(p, node);
    return node;
}

static Node *parse_funcdef(Parser *p) {
    int start = p->pos;
    int opener_line = cur(p)->line;
    Node *node = node_new(p, NODE_FUNCDEF, start);
    node->name = xstrdup(cur(p)->text);
    p->pos += 3; /* name ( ) */
    skip_newlines(p);
    /* Redirections between `()` and the body (parser.h grammar;
     * dash and bash reject these) join the definition redirs. */
    if (parse_trailing_redirs(p, node) < 0) {
        free_node(node);
        return NULL;
    }
    if (!parse_funcdef_body(p, node, node->name, opener_line)) {
        free_node(node);
        return NULL;
    }
    return node;
}

static Node *parse_function_keyword(Parser *p) {
    int start = p->pos;
    int opener_line = cur(p)->line;
    Node *node = node_new(p, NODE_FUNCDEF, start);
    p->pos++; /* function */

    const Token *name = cur(p);
    if (name->type == T_END) {
        parse_error(p, p->pos, 1,
                    "syntax error: unexpected end of input, "
                    "expected a function name after 'function'");
        goto fail;
    }
    if (name->type != T_WORD ||
        !lex_is_name(name->text, (size_t)-1)) {
        error_unexpected(p, "a function name after 'function'");
        goto fail;
    }
    node->name = xstrdup(name->text);
    p->pos++;
    if (cur(p)->type == T_LPAREN) {
        if (peek(p, 1)->type != T_RPAREN ||
            gap_has_newline(p, p->pos - 1) ||
            gap_has_newline(p, p->pos)) {
            error_unexpected(p, "'()' after the function name");
            goto fail;
        }
        p->pos += 2;
    }
    if (!parse_funcdef_body(p, node, node->name, opener_line))
        goto fail;
    return node;
fail:
    free_node(node);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Command / pipeline / and-or / list                                  */
/* ------------------------------------------------------------------ */

static Node *parse_command(Parser *p) {
    const Token *t = cur(p);
    if (starts_compound(p))
        return parse_compound(p, 1);
    if (t->type == T_WORD) {
        if (is_word(t, "function"))
            return parse_function_keyword(p);
        if (lex_is_name(t->text, (size_t)-1) &&
            peek(p, 1)->type == T_LPAREN &&
            peek(p, 2)->type == T_RPAREN &&
            !gap_has_newline(p, p->pos) &&
            !gap_has_newline(p, p->pos + 1))
            return parse_funcdef(p);
        /* Reserved words that cannot start a command. (`in` is
         * only special after for/case, but dash and bash both
         * reject it in command position.) */
        static const char *const bad[] = {
            "then", "else", "elif", "fi", "do", "done", "esac",
            "in", "}", "!", NULL
        };
        for (int i = 0; bad[i]; i++) {
            if (strcmp(t->text, bad[i]) == 0) {
                parse_error(p, p->pos, 0,
                            "syntax error near unexpected token "
                            "'%s'", t->text);
                return NULL;
            }
        }
    }
    return parse_simple(p);
}

static Node *parse_pipeline(Parser *p) {
    int start = p->pos;
    Node *node = node_new(p, NODE_PIPELINE, start);
    while (is_word(cur(p), "!")) {
        node->negate = !node->negate;
        p->pos++;
    }
    Node *stage = parse_command(p);
    if (!stage) {
        free_node(node);
        return NULL;
    }
    node_add_kid(node, stage);
    while (cur(p)->type == T_PIPE) {
        p->pos++;
        skip_newlines(p);
        stage = parse_command(p);
        if (!stage) {
            free_node(node);
            return NULL;
        }
        node_add_kid(node, stage);
    }
    node_finish(p, node);
    return node;
}

static Node *parse_andor(Parser *p) {
    int start = p->pos;
    Node *node = node_new(p, NODE_ANDOR, start);
    Node *pipe = parse_pipeline(p);
    if (!pipe) {
        free_node(node);
        return NULL;
    }
    node_add_kid(node, pipe);
    while (cur(p)->type == T_AND || cur(p)->type == T_OR) {
        ListOp op = cur(p)->type == T_AND ? OP_AND : OP_OR;
        p->pos++;
        skip_newlines(p);
        pipe = parse_pipeline(p);
        if (!pipe) {
            free_node(node);
            return NULL;
        }
        node->ops = xrealloc(node->ops,
                             sizeof(ListOp) * (size_t)node->nkids);
        node->ops[node->nkids - 1] = op;
        node_add_kid(node, pipe);
    }
    node_finish(p, node);
    return node;
}

static Node *parse_list(Parser *p, const char *const *stop_words,
                        int stop_case_terms) {
    skip_newlines(p);
    Node *node = node_new(p, NODE_LIST, p->pos);
    for (;;) {
        skip_newlines(p);
        const Token *t = cur(p);
        if (t->type == T_END || t->type == T_RPAREN ||
            is_stop_word(t, stop_words))
            break;
        if (stop_case_terms &&
            (t->type == T_DSEMI || t->type == T_SEMI_AND ||
             t->type == T_DSEMI_AND))
            break;

        Node *item = parse_andor(p);
        if (!item) {
            free_node(node);
            return NULL;
        }
        node_add_kid(node, item);

        t = cur(p);
        if (t->type == T_SEMI || t->type == T_NEWLINE) {
            p->pos++;
        } else if (t->type == T_AMP) {
            item->background = 1;
            p->pos++;
        } else {
            break;
        }
    }
    node_finish(p, node);
    return node;
}

int parse_program(Token *toks, int n, const char *source, Node **out,
                  ParseError *err) {
    Parser p;
    memset(&p, 0, sizeof(p));
    p.toks = toks;
    p.n = n;
    p.source = source;
    p.err = err;
    *out = NULL;

    Node *root = parse_list(&p, NULL, 0);
    if (!root)
        return -1;
    if (cur(&p)->type != T_END) {
        error_unexpected(&p, NULL);
        free_node(root);
        return -1;
    }
    *out = root;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Freeing and cloning                                                 */
/* ------------------------------------------------------------------ */

void redirs_free(Redir *redirs, int n) {
    if (!redirs)
        return;
    for (int i = 0; i < n; i++) {
        free(redirs[i].file);
        free(redirs[i].body);
    }
    free(redirs);
}

Redir *redirs_clone(const Redir *redirs, int n) {
    if (n <= 0)
        return NULL;
    Redir *copy = xmalloc(sizeof(Redir) * (size_t)n);
    for (int i = 0; i < n; i++) {
        copy[i] = redirs[i];
        copy[i].file = redirs[i].file ? xstrdup(redirs[i].file) : NULL;
        copy[i].body = redirs[i].body ? xstrdup(redirs[i].body) : NULL;
    }
    return copy;
}

void free_node(Node *node) {
    if (!node)
        return;
    for (int i = 0; i < node->nkids; i++)
        free_node(node->kids[i]);
    free(node->kids);
    free(node->ops);
    redirs_free(node->redirs, node->nredirs);
    free(node->name);
    free(node->subject);
    free(node->text);
    for (int i = 0; i < node->nwords; i++)
        free(node->words[i]);
    free(node->words);
    for (int i = 0; i < node->narms; i++) {
        CaseArm *arm = &node->arms[i];
        for (int j = 0; j < arm->npatterns; j++)
            free(arm->patterns[j]);
        free(arm->patterns);
        free_node(arm->body);
    }
    free(node->arms);
    if (node->kind == NODE_SIMPLE) {
        for (int i = 0; i < node->u.cmd.argc; i++)
            free(node->u.cmd.argv[i]);
        free(node->u.cmd.argv);
    }
    free(node);
}

Node *node_clone(const Node *node) {
    if (!node)
        return NULL;
    Node *copy = xmalloc(sizeof(Node));
    *copy = *node;
    copy->text = node->text ? xstrdup(node->text) : NULL;
    copy->name = node->name ? xstrdup(node->name) : NULL;
    copy->subject = node->subject ? xstrdup(node->subject) : NULL;
    copy->redirs = redirs_clone(node->redirs, node->nredirs);
    copy->redir_cap = node->nredirs;

    copy->kids = NULL;
    copy->nkids = 0;
    copy->kid_cap = 0;
    for (int i = 0; i < node->nkids; i++)
        node_add_kid(copy, node_clone(node->kids[i]));

    copy->ops = NULL;
    if (node->kind == NODE_ANDOR && node->nkids > 1) {
        copy->ops = xmalloc(sizeof(ListOp) *
                            (size_t)(node->nkids - 1));
        memcpy(copy->ops, node->ops,
               sizeof(ListOp) * (size_t)(node->nkids - 1));
    }

    copy->words = NULL;
    copy->nwords = 0;
    copy->word_cap = 0;
    for (int i = 0; i < node->nwords; i++)
        node_add_word(copy, node->words[i]);

    copy->arms = NULL;
    copy->narms = 0;
    copy->arm_cap = 0;
    for (int i = 0; i < node->narms; i++) {
        const CaseArm *arm = &node->arms[i];
        CaseArm *arm_copy = node_new_arm(copy);
        arm_copy->term = arm->term;
        for (int j = 0; j < arm->npatterns; j++)
            arm_add_pattern(arm_copy, arm->patterns[j]);
        arm_copy->body = node_clone(arm->body);
    }

    if (node->kind == NODE_SIMPLE) {
        copy->u.cmd.argv = NULL;
        copy->u.cmd.argc = 0;
        copy->u.cmd.cap = 0;
        for (int i = 0; i < node->u.cmd.argc; i++)
            cmd_add_arg(copy, node->u.cmd.argv[i]);
    }
    return copy;
}

const char *node_kind_name(NodeKind kind) {
    switch (kind) {
    case NODE_LIST:     return "NODE_LIST";
    case NODE_ANDOR:    return "NODE_ANDOR";
    case NODE_PIPELINE: return "NODE_PIPELINE";
    case NODE_SIMPLE:   return "NODE_SIMPLE";
    case NODE_IF:       return "NODE_IF";
    case NODE_FOR:      return "NODE_FOR";
    case NODE_WHILE:    return "NODE_WHILE";
    case NODE_CASE:     return "NODE_CASE";
    case NODE_GROUP:    return "NODE_GROUP";
    case NODE_FUNCDEF:  return "NODE_FUNCDEF";
    }
    return "NODE_?";
}
