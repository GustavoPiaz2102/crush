/**
 * @file highlight.c
 * @brief Syntax highlighting spans for the edited line
 *        (see highlight.h for the contract).
 *
 * Built on the lexer's token spans: tokens decide command
 * position, operators and redirections; a small scanner inside
 * each word carves out string/variable/escape sub-spans. Command
 * existence uses a $PATH executable-name cache keyed by the $PATH
 * string, so per-keystroke work is O(line) plus hash-free linear
 * lookups in a usually small set. Display only: nothing here can
 * change the buffer, history or execution.
 */
#include "crush.h"
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

/* ------------------------------------------------------------------ */
/* Span list                                                           */
/* ------------------------------------------------------------------ */

static void span_add(Highlight *out, int start, int end,
                     HighlightClass cls)
{
    if (end <= start || cls == HIGHLIGHT_PLAIN)
        return;
    /* Merge with the previous span when adjacent and same class. */
    if (out->len > 0) {
        HighlightSpan *last = &out->spans[out->len - 1];
        if (last->cls == cls && last->end == start) {
            last->end = end;
            return;
        }
    }
    if (out->len + 1 > out->cap) {
        out->cap = out->cap ? out->cap * 2 : 16;
        out->spans = xrealloc(out->spans,
                              sizeof(HighlightSpan) * (size_t)out->cap);
    }
    out->spans[out->len].start = start;
    out->spans[out->len].end = end;
    out->spans[out->len].cls = cls;
    out->len++;
}

void highlight_free(Highlight *h)
{
    if (!h)
        return;
    free(h->spans);
    h->spans = NULL;
    h->len = h->cap = 0;
}

/* ------------------------------------------------------------------ */
/* $PATH executable cache (keyed by the $PATH string)                  */
/* ------------------------------------------------------------------ */

static char *path_cache_key = NULL;
static StrVec path_cache_names = {0};

static void path_cache_rebuild(const char *path)
{
    sv_free(&path_cache_names);
    free(path_cache_key);
    path_cache_key = xstrdup(path ? path : "");
    if (!path)
        return;
    char *copy = xstrdup(path);
    for (char *dir = copy; dir;) {
        char *colon = strchr(dir, ':');
        if (colon)
            *colon = '\0';
        const char *d = *dir ? dir : ".";
        DIR *dp = opendir(d);
        if (dp) {
            struct dirent *de;
            while ((de = readdir(dp)) != NULL) {
                if (de->d_name[0] == '.' &&
                    (de->d_name[1] == '\0' ||
                     (de->d_name[1] == '.' && de->d_name[2] == '\0')))
                    continue;
                char *full = path_join(d, de->d_name);
                struct stat st;
                if (stat(full, &st) == 0 && S_ISREG(st.st_mode) &&
                    access(full, X_OK) == 0)
                    sv_push_dup(&path_cache_names, de->d_name);
                free(full);
            }
            closedir(dp);
        }
        dir = colon ? colon + 1 : NULL;
    }
    free(copy);
}

static int path_has_command(const char *name)
{
    const char *path = getenv("PATH");
    if (!path_cache_key ||
        strcmp(path_cache_key, path ? path : "") != 0)
        path_cache_rebuild(path);
    for (int i = 0; i < path_cache_names.len; i++)
        if (strcmp(path_cache_names.items[i], name) == 0)
            return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Word classification helpers                                         */
/* ------------------------------------------------------------------ */

static int is_assignment_word(const char *w)
{
    if (!(isalpha((unsigned char)w[0]) || w[0] == '_'))
        return 0;
    int i = 1;
    while (isalnum((unsigned char)w[i]) || w[i] == '_')
        i++;
    return w[i] == '=';
}

/* A word that can be judged statically: no quotes, $, globs,
 * escapes or braces. */
static int is_literal_word(const char *w)
{
    return strpbrk(w, "'\"$*?[]\\{}") == NULL;
}

static int is_existing_path_word(const char *w)
{
    /* Only stat words that look like paths (bounded cost). */
    if (!strchr(w, '/') && w[0] != '.' && w[0] != '~')
        return 0;
    if (!is_literal_word(w))
        return 0;
    char *path = expand_tilde(w);
    struct stat st;
    int ok = stat(path, &st) == 0;
    free(path);
    return ok;
}

static HighlightClass classify_command(const char *w, int flags)
{
    if (!is_literal_word(w))
        return HIGHLIGHT_COMMAND; /* cannot judge statically */
    if (alias_get(w))
        return HIGHLIGHT_ALIAS;
    if (is_builtin(w))
        return HIGHLIGHT_BUILTIN;
    if (!(flags & HIGHLIGHT_CHECK_COMMANDS))
        return HIGHLIGHT_COMMAND;
    if (strchr(w, '/') || w[0] == '~') {
        char *path = expand_tilde(w);
        struct stat st;
        int ok = stat(path, &st) == 0 &&
                 ((S_ISREG(st.st_mode) && access(path, X_OK) == 0) ||
                  S_ISDIR(st.st_mode)); /* autocd target */
        free(path);
        return ok ? HIGHLIGHT_COMMAND : HIGHLIGHT_INVALID;
    }
    if (strcmp(w, "..") == 0 || strcmp(w, "...") == 0)
        return HIGHLIGHT_COMMAND; /* autocd */
    return path_has_command(w) ? HIGHLIGHT_COMMAND : HIGHLIGHT_INVALID;
}

/* ------------------------------------------------------------------ */
/* Inside-word sub-spans: strings, variables, escapes                  */
/* ------------------------------------------------------------------ */

/* Length of the $ expansion starting at w[i]=='$', or 0. */
static int variable_len(const char *w, int i, int end)
{
    if (i + 1 >= end)
        return 0;
    char c = w[i + 1];
    if (c == '{') {
        int j = i + 2;
        while (j < end && w[j] != '}')
            j++;
        return (j < end ? j + 1 : end) - i;
    }
    if (isalpha((unsigned char)c) || c == '_') {
        int j = i + 1;
        while (j < end && (isalnum((unsigned char)w[j]) || w[j] == '_'))
            j++;
        return j - i;
    }
    if (strchr("?$!#@*0123456789-", c))
        return 2;
    return 0;
}

/* Emit spans for one word [start,end) of line, with base class for
 * the parts no sub-span claims. */
static void highlight_word(Highlight *out, const char *line,
                           int start, int end, HighlightClass base)
{
    int i = start;
    int plain_from = start;
    while (i < end) {
        char c = line[i];
        if (c == '\'' || c == '"') {
            /* Quoted region, quotes included; unterminated runs
             * to the end of the word. Variables inside double
             * quotes still get their own span. */
            span_add(out, plain_from, i, base);
            int j = i + 1;
            int seg = i;
            while (j < end && line[j] != c) {
                if (c == '"' && line[j] == '\\' && j + 1 < end &&
                    strchr("\"$\\`", line[j + 1])) {
                    j += 2;
                    continue;
                }
                if (c == '"' && line[j] == '$') {
                    int vl = variable_len(line, j, end);
                    if (vl > 0) {
                        span_add(out, seg, j, HIGHLIGHT_STRING);
                        span_add(out, j, j + vl, HIGHLIGHT_VARIABLE);
                        j += vl;
                        seg = j;
                        continue;
                    }
                }
                j++;
            }
            if (j < end)
                j++; /* closing quote */
            span_add(out, seg, j, HIGHLIGHT_STRING);
            i = plain_from = j;
        } else if (c == '$') {
            int vl = variable_len(line, i, end);
            if (vl > 0) {
                span_add(out, plain_from, i, base);
                span_add(out, i, i + vl, HIGHLIGHT_VARIABLE);
                i += vl;
                plain_from = i;
            } else {
                i++;
            }
        } else if (c == '\\' && i + 1 < end) {
            span_add(out, plain_from, i, base);
            span_add(out, i, i + 2, HIGHLIGHT_ESCAPE);
            i += 2;
            plain_from = i;
        } else {
            i++;
        }
    }
    span_add(out, plain_from, end, base);
}

/* ------------------------------------------------------------------ */
/* The line                                                            */
/* ------------------------------------------------------------------ */

int highlight_line(const char *line, int flags, Highlight *out)
{
    if (!out)
        return 0;
    out->len = 0;
    if (!line || !*line)
        return 0;

    int ntok = 0;
    Token *toks = lex_line(line, &ntok);
    int comment = lex_last_comment_start();

    int at_cmd = 1;        /* next word is a command word */
    int after_redir = 0;   /* next word is a redirection target */
    int prefix = 0;        /* after sudo/command/env: still seeking */
    int timeout_arg = 0;   /* next word is timeout's duration */
    int end_of_options = 0;
    int prev_end = 0;

    for (int t = 0; t < ntok; t++) {
        Token *tok = &toks[t];
        if (tok->type == T_END)
            break;
        /* A newline in the gap resets command position. */
        for (int k = prev_end; k < tok->start; k++)
            if (line[k] == '\n') {
                at_cmd = 1;
                after_redir = prefix = timeout_arg = 0;
                end_of_options = 0;
            }
        prev_end = tok->end;

        switch (tok->type) {
        case T_PIPE:
        case T_AND:
        case T_OR:
        case T_SEMI:
        case T_AMP:
            span_add(out, tok->start, tok->end, HIGHLIGHT_OPERATOR);
            at_cmd = 1;
            after_redir = prefix = timeout_arg = 0;
            end_of_options = 0;
            break;
        case T_REDIR_FILE:
            span_add(out, tok->start, tok->end, HIGHLIGHT_REDIRECTION);
            after_redir = 1;
            break;
        case T_REDIR_DUP:
        case T_REDIR_CLOSE:
            span_add(out, tok->start, tok->end, HIGHLIGHT_REDIRECTION);
            break;
        case T_BAD_REDIR:
            span_add(out, tok->start, tok->end, HIGHLIGHT_INVALID);
            after_redir = 1;
            break;
        case T_WORD: {
            const char *w = tok->text;
            if (after_redir) {
                HighlightClass base = HIGHLIGHT_PLAIN;
                if ((flags & HIGHLIGHT_CHECK_PATHS) &&
                    is_existing_path_word(w))
                    base = HIGHLIGHT_PATH;
                highlight_word(out, line, tok->start, tok->end, base);
                after_redir = 0;
                break;
            }
            if (timeout_arg) {
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_OPTION);
                timeout_arg = 0;
                prefix = 1; /* the real command follows */
                break;
            }
            if (at_cmd || prefix) {
                if (is_assignment_word(w)) {
                    highlight_word(out, line, tok->start, tok->end,
                                   HIGHLIGHT_ASSIGNMENT);
                    break; /* still seeking the command */
                }
                if (prefix && w[0] == '-' && w[1]) {
                    highlight_word(out, line, tok->start, tok->end,
                                   HIGHLIGHT_OPTION);
                    break; /* sudo -E cmd */
                }
                HighlightClass cls = classify_command(w, flags);
                highlight_word(out, line, tok->start, tok->end, cls);
                at_cmd = 0;
                prefix = 0;
                end_of_options = 0;
                if (strcmp(w, "sudo") == 0 ||
                    strcmp(w, "command") == 0 ||
                    strcmp(w, "env") == 0)
                    prefix = 1;
                else if (strcmp(w, "timeout") == 0)
                    timeout_arg = 1;
                break;
            }
            /* Ordinary argument. */
            HighlightClass base = HIGHLIGHT_PLAIN;
            if (!end_of_options && w[0] == '-' && w[1]) {
                base = HIGHLIGHT_OPTION;
                if (strcmp(w, "--") == 0)
                    end_of_options = 1;
            } else if ((flags & HIGHLIGHT_CHECK_PATHS) &&
                       is_existing_path_word(w)) {
                base = HIGHLIGHT_PATH;
            }
            highlight_word(out, line, tok->start, tok->end, base);
            break;
        }
        case T_END:
            break;
        }
    }
    free_tokens(toks, ntok);

    if (comment >= 0)
        span_add(out, comment, (int)strlen(line), HIGHLIGHT_COMMENT);
    return out->len;
}

void highlight_class_escape(HighlightClass cls, char *buf, size_t bufsz)
{
    if (bufsz > 0)
        buf[0] = '\0';
    const char *spec = NULL;
    char composed[96];
    switch (cls) {
    case HIGHLIGHT_PLAIN: return;
    case HIGHLIGHT_COMMAND: spec = g_cfg.color_ok; break;
    case HIGHLIGHT_BUILTIN:
        snprintf(composed, sizeof(composed), "bold %s",
                 g_cfg.color_ok ? g_cfg.color_ok : "none");
        spec = composed;
        break;
    case HIGHLIGHT_ALIAS: spec = g_cfg.color_git; break;
    case HIGHLIGHT_INVALID:
        snprintf(composed, sizeof(composed), "%s underline",
                 g_cfg.color_err ? g_cfg.color_err : "red");
        spec = composed;
        break;
    case HIGHLIGHT_OPTION: spec = "dim"; break;
    case HIGHLIGHT_STRING: spec = g_cfg.color_time; break;
    case HIGHLIGHT_VARIABLE: spec = g_cfg.color_user; break;
    case HIGHLIGHT_ESCAPE: spec = "dim"; break;
    case HIGHLIGHT_OPERATOR: spec = g_cfg.color_cwd; break;
    case HIGHLIGHT_REDIRECTION:
        snprintf(composed, sizeof(composed), "bold %s",
                 g_cfg.color_cwd ? g_cfg.color_cwd : "none");
        spec = composed;
        break;
    case HIGHLIGHT_ASSIGNMENT: spec = g_cfg.color_host; break;
    case HIGHLIGHT_PATH: spec = "underline"; break;
    case HIGHLIGHT_COMMENT: spec = "dim"; break;
    }
    if (spec)
        config_color_escape(spec, buf, bufsz);
}

char *highlight_render(const char *line, int flags, int use_color)
{
    if (!line)
        return xstrdup("");
    if (!use_color || !config_colors_enabled())
        return xstrdup(line);
    Highlight h = {0};
    highlight_line(line, flags, &h);
    StrBuf b = {0};
    int pos = 0;
    int len = (int)strlen(line);
    for (int i = 0; i < h.len; i++) {
        HighlightSpan *sp = &h.spans[i];
        if (sp->start > pos)
            sb_putn(&b, line + pos, (size_t)(sp->start - pos));
        char esc[64];
        highlight_class_escape(sp->cls, esc, sizeof(esc));
        if (esc[0]) {
            sb_puts(&b, esc);
            sb_putn(&b, line + sp->start, (size_t)(sp->end - sp->start));
            sb_puts(&b, "\033[0m");
        } else {
            sb_putn(&b, line + sp->start, (size_t)(sp->end - sp->start));
        }
        pos = sp->end;
    }
    if (pos < len)
        sb_putn(&b, line + pos, (size_t)(len - pos));
    highlight_free(&h);
    return sb_steal(&b);
}
