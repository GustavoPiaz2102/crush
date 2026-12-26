#include "crush.h"
#include <ctype.h>

/*
 * Token columns for parser error messages travel through the
 * lex_token_column() side channel below (the Token struct has no
 * position field); lex_line_incomplete() is declared in lexer.h.
 */

static int g_comment_start = -1;

int lex_last_comment_start(void) {
    return g_comment_start;
}

static int *g_tok_cols = NULL;
static int g_tok_cols_cap = 0;
static int g_tok_cols_n = 0;

int lex_token_column(int index) {
    if (index < 0 || index >= g_tok_cols_n) return 0;
    return g_tok_cols[index];
}

const char *token_type_name(TokType type) {
    switch (type) {
    case T_WORD:        return "T_WORD";
    case T_PIPE:        return "T_PIPE";
    case T_AND:         return "T_AND";
    case T_OR:          return "T_OR";
    case T_SEMI:        return "T_SEMI";
    case T_AMP:         return "T_AMP";
    case T_REDIR_FILE:  return "T_REDIR_FILE";
    case T_REDIR_DUP:   return "T_REDIR_DUP";
    case T_REDIR_CLOSE: return "T_REDIR_CLOSE";
    case T_BAD_REDIR:   return "T_BAD_REDIR";
    case T_END:         return "T_END";
    }
    return "T_?";
}

static Token *push_tok(Token **arr, int *n, int *cap,
                       TokType t, char *text, int col) {
    if (*n + 1 > *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *arr = xrealloc(*arr, sizeof(Token) * (size_t)*cap);
    }
    if (*n + 1 > g_tok_cols_cap) {
        g_tok_cols_cap = g_tok_cols_cap ? g_tok_cols_cap * 2 : 16;
        g_tok_cols = xrealloc(g_tok_cols, sizeof(int) * (size_t)g_tok_cols_cap);
    }
    Token *tok = &(*arr)[*n];
    memset(tok, 0, sizeof(*tok));
    tok->type = t;
    tok->text = text;
    tok->start = col - 1;
    tok->end = col - 1; /* caller widens to the token's full span */
    g_tok_cols[*n] = col;
    (*n)++;
    return tok;
}

/*
 * Try to lex a redirection operator at p (token start). On success
 * push the token and return the number of bytes consumed; return 0
 * when p does not start a redirection (it is a word or another
 * operator). Forms, with an optional fd number prefix:
 *
 *   [n]>  [n]>>  [n]<  [n]<> is NOT supported (word chars)
 *   [n]>&m  [n]<&m  [n]>&-  [n]<&-     (fd dup / close)
 *   >&m  >&-  >&file                    (fd defaults to 1; a non-digit
 *                                        target means &>file)
 *   <&m  <&-                            (fd defaults to 0)
 *   &>file  &>>file                     (both streams to one file)
 *
 * A digit run only counts as an fd prefix when immediately followed
 * by '<' or '>', so `echo 2 >f` keeps "2" as an argument while
 * `echo 2>f` redirects stderr, as in POSIX shells.
 */
static int lex_redirection(Token **arr, int *n, int *cap,
                           const char *p, int col) {
    const char *q = p;
    int fd = -1;
    if (isdigit((unsigned char)*q)) {
        long v = 0;
        while (isdigit((unsigned char)*q)) {
            v = v * 10 + (*q - '0');
            if (v > 1024)
                return 0; /* absurd fd: treat the digits as a word */
            q++;
        }
        if (*q != '<' && *q != '>')
            return 0;
        fd = (int)v;
    } else if (q[0] == '&' && q[1] == '>') {
        /* &>file / &>>file: both streams, truncating or appending. */
        int append = q[2] == '>';
        Token *tok = push_tok(arr, n, cap, T_REDIR_FILE, NULL, col);
        tok->fd = 1;
        tok->append = append;
        tok->both = 1;
        return append ? 3 : 2;
    } else if (*q != '<' && *q != '>') {
        return 0;
    }

    int input = *q == '<';
    if (fd < 0)
        fd = input ? 0 : 1;
    q++; /* past '<' or '>' */

    if (!input && *q == '>') {           /* >> */
        Token *tok = push_tok(arr, n, cap, T_REDIR_FILE, NULL, col);
        tok->fd = fd;
        tok->append = 1;
        return (int)(q + 1 - p);
    }
    if (*q == '&') {
        q++;
        if (isdigit((unsigned char)*q)) { /* n>&m / n<&m */
            long v = 0;
            while (isdigit((unsigned char)*q)) {
                v = v * 10 + (*q - '0');
                if (v > 1024)
                    break;
                q++;
            }
            Token *tok = push_tok(arr, n, cap, T_REDIR_DUP, NULL, col);
            tok->fd = fd;
            tok->from_fd = (int)v;
            return (int)(q - p);
        }
        if (*q == '-') {                  /* n>&- / n<&- */
            Token *tok = push_tok(arr, n, cap, T_REDIR_CLOSE, NULL, col);
            tok->fd = fd;
            return (int)(q + 1 - p);
        }
        if (!input && fd == 1) {
            /* >&file / 1>&file (no digit target): both streams to
             * the file. The target word itself is lexed next. */
            Token *tok = push_tok(arr, n, cap, T_REDIR_FILE, NULL, col);
            tok->fd = 1;
            tok->both = 1;
            return (int)(q - p);
        }
        /* 2>&file, <&file, ...: ambiguous, as in bash. Consume the
         * operator; the parser turns the token into a syntax error. */
        push_tok(arr, n, cap, T_BAD_REDIR, NULL, col);
        return (int)(q - p);
    }
    Token *tok = push_tok(arr, n, cap, T_REDIR_FILE, NULL, col);
    tok->fd = fd;
    tok->input = input;
    return (int)(q - p);
}

Token *lex_line(const char *line, int *out_n) {
    Token *arr = NULL;
    int n = 0, cap = 0;
    const char *p = line;
    g_tok_cols_n = 0;
    g_comment_start = -1;

    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '#') { g_comment_start = (int)(p - line); break; }
        int col = (int)(p - line) + 1;

        if (p[0] == '&' && p[1] == '&') { Token *t = push_tok(&arr, &n, &cap, T_AND, NULL, col); t->end = t->start + 2; p += 2; continue; }
        if (p[0] == '|' && p[1] == '|') { Token *t = push_tok(&arr, &n, &cap, T_OR, NULL, col); t->end = t->start + 2; p += 2; continue; }

        int redir_len = lex_redirection(&arr, &n, &cap, p, col);
        if (redir_len > 0) { arr[n - 1].end = arr[n - 1].start + redir_len; p += redir_len; continue; }

        switch (*p) {
        case '|': { Token *t = push_tok(&arr, &n, &cap, T_PIPE, NULL, col); t->end = t->start + 1; p++; continue; }
        case ';': { Token *t = push_tok(&arr, &n, &cap, T_SEMI, NULL, col); t->end = t->start + 1; p++; continue; }
        case '&': { Token *t = push_tok(&arr, &n, &cap, T_AMP, NULL, col); t->end = t->start + 1; p++; continue; }
        default: break;
        }

        /* a word: keep quotes/escapes raw for the expander */
        const char *start = p;
        while (*p && !isspace((unsigned char)*p)) {
            if (*p == '\'') {
                p++;
                while (*p && *p != '\'') p++;
                if (*p) p++;
            } else if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) p++;
                    p++;
                }
                if (*p) p++;
            } else if (*p == '\\' && p[1]) {
                p += 2;
            } else if (strchr("|;&<>", *p)) {
                break;
            } else {
                p++;
            }
        }
        Token *t = push_tok(&arr, &n, &cap, T_WORD,
                            xstrndup(start, (size_t)(p - start)), col);
        t->end = (int)(p - line);
    }
    {
        Token *t = push_tok(&arr, &n, &cap, T_END, NULL,
                            (int)strlen(line) + 1);
        t->start = t->end = (int)strlen(line);
    }
    g_tok_cols_n = n;
    *out_n = n;
    return arr;
}

void free_tokens(Token *toks, int n) {
    if (!toks) return;
    for (int i = 0; i < n; i++) free(toks[i].text);
    free(toks);
}

/*
 * Scan for incompleteness: unterminated quote, trailing backslash, or
 * a trailing operator that needs a right-hand side (|, &&, ||, and
 * redirections without a target yet). Comments and quoted text are
 * honoured, so `echo '#'` and `echo hi # |` are complete.
 */
int lex_line_incomplete(const char *line) {
    int pending_col = 0;   /* column of operator awaiting its operand */
    int i = 0;
    int word_start = 1;    /* next char begins a word (for # comments) */

    while (line[i]) {
        char c = line[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            i++;
            word_start = 1;
            continue;
        }
        if (c == '#' && word_start) break;       /* comment to end */
        if (c == '\'' || c == '"') {
            int quote_col = i + 1;
            char q = c;
            i++;
            int closed = 0;
            while (line[i]) {
                if (q == '"' && line[i] == '\\' &&
                    (line[i + 1] == '"' || line[i + 1] == '$' ||
                     line[i + 1] == '\\' || line[i + 1] == '`')) {
                    i += 2;
                    continue;
                }
                if (line[i] == q) { closed = 1; i++; break; }
                i++;
            }
            if (!closed) return quote_col;
            pending_col = 0;
            word_start = 0;
            continue;
        }
        if (c == '\\') {
            if (!line[i + 1]) return i + 1;      /* trailing backslash */
            i += 2;
            pending_col = 0;
            word_start = 0;
            continue;
        }
        if (c == '&' && line[i + 1] == '>') {
            /* &>file / &>>file: needs its target word. */
            pending_col = i + 1;
            i += line[i + 2] == '>' ? 3 : 2;
            word_start = 1;
            continue;
        }
        if (c == '|' || c == '&') {
            if (line[i + 1] == c) {              /* && or || */
                pending_col = i + 1;
                i += 2;
            } else if (c == '|') {               /* pipe */
                pending_col = i + 1;
                i++;
            } else {                             /* single & ends a job */
                pending_col = 0;
                i++;
            }
            word_start = 1;
            continue;
        }
        if (c == ';') {
            pending_col = 0;
            i++;
            word_start = 1;
            continue;
        }
        if (c == '>' || c == '<') {
            if (line[i + 1] == '&' &&
                (isdigit((unsigned char)line[i + 2]) ||
                 line[i + 2] == '-')) {
                /* 2>&1, >&2, <&0, 2>&-: complete by itself. */
                pending_col = 0;
                i += 2;
                while (isdigit((unsigned char)line[i]) || line[i] == '-')
                    i++;
            } else if (line[i + 1] == '&') {
                /* >&file: the target word still has to come (its
                 * characters clear the pending flag below). */
                pending_col = i + 1;
                i += 2;
            } else {
                pending_col = i + 1;
                i++;
                if (line[i] == c) i++;           /* >> */
            }
            word_start = 1;
            continue;
        }
        /* ordinary word character */
        pending_col = 0;
        word_start = 0;
        i++;
    }
    return pending_col;
}
