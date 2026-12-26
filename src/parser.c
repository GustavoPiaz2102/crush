#include "crush.h"

/* Token columns come from lex_token_column() (lexer.h): the Token
 * struct has no position field, so they travel via a side channel. */

/*
 * Redirections are stored as an ordered list (parser.h) and applied
 * left to right by apply_redirects() in exec.c, so every ordering
 * of >, >>, <, 2>, 2>&1, >&2, &>file and friends behaves exactly as
 * written -- including creating a file that a later redirection
 * overrides, and reporting the first failing redirection first.
 */

static const char *tok_spelling(const Token *t) {
    static char buf[32];
    switch (t->type) {
    case T_WORD: return t->text;
    case T_PIPE: return "|";
    case T_AND:  return "&&";
    case T_OR:   return "||";
    case T_SEMI: return ";";
    case T_AMP:  return "&";
    case T_REDIR_FILE:
        if (t->both)
            snprintf(buf, sizeof(buf), "&>%s", t->append ? ">" : "");
        else if (t->input)
            snprintf(buf, sizeof(buf), "%d<", t->fd);
        else
            snprintf(buf, sizeof(buf), "%d>%s", t->fd,
                     t->append ? ">" : "");
        return buf;
    case T_REDIR_DUP:
        snprintf(buf, sizeof(buf), "%d>&%d", t->fd, t->from_fd);
        return buf;
    case T_REDIR_CLOSE:
        snprintf(buf, sizeof(buf), "%d>&-", t->fd);
        return buf;
    case T_BAD_REDIR: return ">&";
    case T_END: return "end of line";
    }
    return "?";
}

static int syntax_error(Token *toks, int idx, const char *what) {
    int col = lex_token_column(idx);
    if (col > 0)
        fprintf(stderr, "crush: syntax error at column %d: %s '%s'\n",
                col, what, tok_spelling(&toks[idx]));
    else
        fprintf(stderr, "crush: syntax error: %s '%s'\n",
                what, tok_spelling(&toks[idx]));
    return -1;
}

static void cmd_add_arg(Command *c, char *arg) {
    if (c->argc + 2 > c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->argv = xrealloc(c->argv, sizeof(char *) * (size_t)c->cap);
    }
    c->argv[c->argc++] = arg;
    c->argv[c->argc] = NULL;
}

static Command *pipe_new_cmd(Pipeline *p) {
    if (p->n + 1 > p->cap) {
        p->cap = p->cap ? p->cap * 2 : 4;
        p->cmds = xrealloc(p->cmds, sizeof(Command) * (size_t)p->cap);
    }
    Command *c = &p->cmds[p->n++];
    memset(c, 0, sizeof(*c));
    return c;
}

static Pipeline *list_new_pipe(List *l) {
    if (l->n + 1 > l->cap) {
        l->cap = l->cap ? l->cap * 2 : 4;
        l->pipes = xrealloc(l->pipes, sizeof(Pipeline) * (size_t)l->cap);
        l->ops = xrealloc(l->ops, sizeof(ListOp) * (size_t)l->cap);
    }
    Pipeline *p = &l->pipes[l->n++];
    memset(p, 0, sizeof(*p));
    return p;
}

static int cmd_is_empty(const Command *c) {
    return c->argc == 0 && c->nredirs == 0;
}

static Redir *cmd_new_redir(Command *c) {
    if (c->nredirs + 1 > c->redir_cap) {
        c->redir_cap = c->redir_cap ? c->redir_cap * 2 : 4;
        c->redirs = xrealloc(c->redirs,
                             sizeof(Redir) * (size_t)c->redir_cap);
    }
    Redir *r = &c->redirs[c->nredirs++];
    memset(r, 0, sizeof(*r));
    return r;
}

/* Parse one simple command starting at *pi; stops at an operator.
 * The command is appended to the pipeline before filling, so a
 * partial tree stays free_list()-able on error. Returns 0 or -1. */
static int parse_command(Token *toks, int *pi, Pipeline *pipe) {
    Command *cmd = pipe_new_cmd(pipe);
    int i = *pi;

    for (;;) {
        Token *t = &toks[i];
        switch (t->type) {
        case T_WORD:
            cmd_add_arg(cmd, xstrdup(t->text));
            i++;
            break;
        case T_REDIR_FILE: {
            if (toks[i + 1].type != T_WORD) {
                fprintf(stderr,
                        "crush: syntax error at column %d: "
                        "redirection '%s' without a target file\n",
                        lex_token_column(i) ? lex_token_column(i) : 1,
                        tok_spelling(t));
                return -1;
            }
            Redir *r = cmd_new_redir(cmd);
            r->kind = REDIR_FILE;
            r->fd = t->fd;
            r->append = t->append;
            r->input = t->input;
            r->file = xstrdup(toks[i + 1].text);
            if (t->both) {
                /* &>file / >&file: stderr follows stdout. */
                Redir *dup = cmd_new_redir(cmd);
                dup->kind = REDIR_DUP;
                dup->fd = 2;
                dup->from_fd = 1;
            }
            i += 2;
            break;
        }
        case T_REDIR_DUP: {
            Redir *r = cmd_new_redir(cmd);
            r->kind = REDIR_DUP;
            r->fd = t->fd;
            r->from_fd = t->from_fd;
            i++;
            break;
        }
        case T_REDIR_CLOSE: {
            Redir *r = cmd_new_redir(cmd);
            r->kind = REDIR_CLOSE;
            r->fd = t->fd;
            i++;
            break;
        }
        case T_BAD_REDIR:
            fprintf(stderr,
                    "crush: syntax error at column %d: "
                    "ambiguous redirect (use &>file for both streams)\n",
                    lex_token_column(i) ? lex_token_column(i) : 1);
            return -1;
        default:
            *pi = i;
            return 0;
        }
    }
}

int parse_list(Token *toks, int n, List *out) {
    (void)n;
    memset(out, 0, sizeof(*out));
    int i = 0;
    if (toks[i].type == T_END) return 0;

    for (;;) {
        Pipeline *pipe = list_new_pipe(out);

        if (parse_command(toks, &i, pipe) < 0) return -1;
        if (cmd_is_empty(&pipe->cmds[0]))
            return syntax_error(toks, i, "unexpected");

        while (toks[i].type == T_PIPE) {
            i++;
            if (parse_command(toks, &i, pipe) < 0) return -1;
            if (cmd_is_empty(&pipe->cmds[pipe->n - 1]))
                return syntax_error(toks, i,
                                    "unexpected (empty command after '|')");
        }

        Token *t = &toks[i];
        if (t->type == T_END) return 0;

        if (t->type == T_AMP) {
            pipe->background = 1;
            i++;
            if (toks[i].type == T_END) return 0;
            out->ops[out->n - 1] = OP_SEMI;
            continue;
        }
        if (t->type == T_SEMI) {
            i++;
            if (toks[i].type == T_END) return 0;
            out->ops[out->n - 1] = OP_SEMI;
            continue;
        }
        if (t->type == T_AND || t->type == T_OR) {
            ListOp op = t->type == T_AND ? OP_AND : OP_OR;
            i++;
            if (toks[i].type == T_END)
                return syntax_error(toks, i - 1,
                                    "unexpected end of line after");
            out->ops[out->n - 1] = op;
            continue;
        }
        return syntax_error(toks, i, "unexpected");
    }
}

void free_list(List *l) {
    if (!l) return;
    for (int i = 0; i < l->n; i++) {
        Pipeline *p = &l->pipes[i];
        for (int j = 0; j < p->n; j++) {
            Command *c = &p->cmds[j];
            for (int k = 0; k < c->argc; k++) free(c->argv[k]);
            free(c->argv);
            for (int k = 0; k < c->nredirs; k++) free(c->redirs[k].file);
            free(c->redirs);
        }
        free(p->cmds);
    }
    free(l->pipes);
    free(l->ops);
    memset(l, 0, sizeof(*l));
}
