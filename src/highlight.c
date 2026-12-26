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

/* POSIX reserved words. Only special in command position (plus
 * `in` in the two spots the state machine below tracks); as
 * arguments they are ordinary words, so `echo if` stays plain. */
static const char *const keyword_words[] = {
    "if", "then", "elif", "else", "fi",
    "for", "while", "until", "do", "done",
    "case", "esac", "function", "{", "}", "!",
    NULL
};

/* Openers after which the next word is again a command word:
 * the condition of if/while/until, the body after then/else/do,
 * a brace group, and `!` negation. */
static int keyword_opens_command(const char *w)
{
    static const char *const openers[] = {
        "if", "elif", "while", "until", "then", "else", "do",
        "{", "!", NULL
    };
    for (int i = 0; openers[i]; i++)
        if (strcmp(w, openers[i]) == 0)
            return 1;
    return 0;
}

static int is_keyword(const char *w)
{
    for (int i = 0; keyword_words[i]; i++)
        if (strcmp(w, keyword_words[i]) == 0)
            return 1;
    return 0;
}

/* POSIX builtins the core is adding. They read as BUILTIN here
 * even before builtin_names registers them (display only), so a
 * half-landed core never flashes them INVALID; once registered,
 * is_builtin() covers them and this list is just belt and braces.
 * `set` is already a builtin and needs no entry. */
static int is_planned_builtin(const char *w)
{
    static const char *const planned[] = {
        "return", "break", "continue", "local", "trap", "eval",
        "exec", "shift", "getopts", "read", "readonly",
        "command", NULL
    };
    for (int i = 0; planned[i]; i++)
        if (strcmp(w, planned[i]) == 0)
            return 1;
    return 0;
}

/* `name()` — a function definition header in command position. */
static int is_function_def(const char *w)
{
    size_t n = strlen(w);
    if (n < 3 || w[n - 2] != '(' || w[n - 1] != ')')
        return 0;
    if (!(isalpha((unsigned char)w[0]) || w[0] == '_'))
        return 0;
    for (size_t i = 1; i + 2 < n; i++)
        if (!(isalnum((unsigned char)w[i]) || w[i] == '_'))
            return 0;
    return 1;
}

static HighlightClass classify_command(const char *w, int flags)
{
    if (is_keyword(w)) /* "{" / "}" are not "literal" words */
        return HIGHLIGHT_KEYWORD;
    if (!is_literal_word(w))
        return HIGHLIGHT_COMMAND; /* cannot judge statically */
    if (is_function_def(w))
        return HIGHLIGHT_COMMAND;
    if (alias_get(w))
        return HIGHLIGHT_ALIAS;
    if ((is_builtin(w) &&
         !(shell_option_get(OPT_POSIX) &&
           is_crush_only_builtin(w))) ||
        is_planned_builtin(w))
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
        /* ${...} with nesting: ${A:-${B}} is one span. */
        int depth = 1;
        int j = i + 2;
        while (j < end && depth > 0) {
            if (w[j] == '{' && j > i && w[j - 1] == '$')
                depth++;
            else if (w[j] == '}')
                depth--;
            j++;
        }
        return j - i;
    }
    if (c == '(') {
        /* $(...) command substitution and $((...)) arithmetic:
         * balanced parentheses, quotes inside honoured so a ')'
         * in a string does not end the span early. Unterminated
         * (still typing) runs to the end of the word. */
        int depth = 0;
        int j = i + 1;
        char quote = 0;
        while (j < end) {
            char d = w[j];
            if (quote) {
                if (d == quote)
                    quote = 0;
                else if (d == '\\' && quote == '"' && j + 1 < end)
                    j++;
            } else if (d == '\'' || d == '"') {
                quote = d;
            } else if (d == '\\' && j + 1 < end) {
                j++;
            } else if (d == '(') {
                depth++;
            } else if (d == ')') {
                depth--;
                if (depth == 0) {
                    j++;
                    break;
                }
            }
            j++;
        }
        return j - i;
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
        } else if (c == '`') {
            /* Backtick command substitution, like $(...). */
            int j = i + 1;
            while (j < end && line[j] != '`') {
                if (line[j] == '\\' && j + 1 < end)
                    j++;
                j++;
            }
            if (j < end)
                j++; /* closing backtick */
            span_add(out, plain_from, i, base);
            span_add(out, i, j, HIGHLIGHT_VARIABLE);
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
    /* POSIX structure tracking (display only, deliberately shallow:
     * one case level, no attempt to validate). for_state:
     * 1 = want the loop variable, 2 = want `in`/`do`,
     * 3 = in the word list. case_state: 1 = want the subject,
     * 2 = want `in`, 3 = want a pattern, 4 = in a clause. */
    int for_state = 0;
    int case_state = 0;
    int func_name = 0;     /* next word names a function */
    int expect_brace = 0;  /* function header seen; `{` follows */
    int prev_semi_end = -1; /* end of previous ';', for `;;` */

    for (int t = 0; t < ntok; t++) {
        Token *tok = &toks[t];
        if (tok->type == T_END)
            break;
        /* A newline in the gap resets command position, but not
         * for/case structure: `for x in a b` <newline> `do ...`
         * and a case pattern on the next line are still inside
         * their construct. A newline does end a for word list. */
        for (int k = prev_end; k < tok->start; k++)
            if (line[k] == '\n') {
                if (case_state != 3)
                    at_cmd = 1;
                if (for_state == 3)
                    for_state = 2;
                after_redir = prefix = timeout_arg = 0;
                end_of_options = 0;
            }
        prev_end = tok->end;

        switch (tok->type) {
        case T_DSEMI:
        case T_DSEMI_AND:
            /* Case arm terminators: a pattern comes next. */
            span_add(out, tok->start, tok->end, HIGHLIGHT_OPERATOR);
            case_state = 3;
            at_cmd = 0;
            after_redir = prefix = timeout_arg = 0;
            end_of_options = 0;
            prev_semi_end = -1;
            break;
        case T_SEMI_AND:
            /* Fall through into the next arm's body. */
            span_add(out, tok->start, tok->end, HIGHLIGHT_OPERATOR);
            case_state = 4;
            at_cmd = 1;
            after_redir = prefix = timeout_arg = 0;
            end_of_options = 0;
            prev_semi_end = -1;
            break;
        case T_NEWLINE:
            if (case_state != 3)
                at_cmd = 1;
            if (for_state == 3)
                for_state = 2;
            after_redir = prefix = timeout_arg = 0;
            end_of_options = 0;
            prev_semi_end = -1;
            break;
        case T_LPAREN:
            span_add(out, tok->start, tok->end, HIGHLIGHT_OPERATOR);
            if (case_state != 3)
                at_cmd = 1; /* subshell body; case pattern: not */
            prev_semi_end = -1;
            break;
        case T_RPAREN:
            span_add(out, tok->start, tok->end, HIGHLIGHT_OPERATOR);
            if (case_state == 3) {
                case_state = 4; /* pattern done, clause follows */
                at_cmd = 1;
            } else {
                /* Subshell done (redirs may follow), unless this
                 * closed a function header: `{` is next. */
                at_cmd = expect_brace;
            }
            prev_semi_end = -1;
            break;
        case T_REDIR_HEREDOC: {
            span_add(out, tok->start, tok->end, HIGHLIGHT_REDIRECTION);
            /* The delimiter word sits in the gap after the
             * operator span (lexer.h): style it like a string so
             * the eye pairs it with the body. The body itself is
             * on later lines and gets no spans yet. */
            int j = tok->end;
            int len = (int)strlen(line);
            while (j < len && !isspace((unsigned char)line[j]) &&
                   !strchr("|&;<>", line[j]))
                j++;
            span_add(out, tok->end, j, HIGHLIGHT_STRING);
            prev_semi_end = -1;
            break;
        }
        case T_REDIR_HERESTRING:
            span_add(out, tok->start, tok->end, HIGHLIGHT_REDIRECTION);
            after_redir = 2; /* target word reads as a string */
            prev_semi_end = -1;
            break;
        case T_PIPE:
        case T_AND:
        case T_OR:
        case T_SEMI:
        case T_AMP:
            span_add(out, tok->start, tok->end, HIGHLIGHT_OPERATOR);
            at_cmd = 1;
            after_redir = prefix = timeout_arg = 0;
            end_of_options = 0;
            if (for_state == 3)
                for_state = 2; /* list ended; `do` comes next */
            /* `;;` ends a case clause: a pattern comes next,
             * not a command. Two adjacent ';' tokens. */
            if (tok->type == T_SEMI && case_state == 4 &&
                prev_semi_end == tok->start) {
                case_state = 3;
                at_cmd = 0;
            }
            prev_semi_end = tok->type == T_SEMI ? tok->end : -1;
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
            prev_semi_end = -1;
            if (after_redir) {
                HighlightClass base = after_redir == 2
                                          ? HIGHLIGHT_STRING
                                          : HIGHLIGHT_PLAIN;
                if (after_redir == 1 &&
                    (flags & HIGHLIGHT_CHECK_PATHS) &&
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
            /* POSIX structure words, before generic command /
             * argument handling. None of these is ever INVALID:
             * highlighting describes, the parser judges. */
            if (func_name) {
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_COMMAND);
                func_name = 0;
                expect_brace = 1;
                at_cmd = 1; /* the `{` body opener follows */
                break;
            }
            if (for_state == 1) {
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_ASSIGNMENT);
                for_state = 2;
                at_cmd = 0;
                break;
            }
            if (for_state == 2 &&
                (strcmp(w, "in") == 0 || strcmp(w, "do") == 0)) {
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_KEYWORD);
                for_state = strcmp(w, "in") == 0 ? 3 : 0;
                at_cmd = for_state == 0;
                break;
            }
            if (for_state == 3) {
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_PLAIN);
                break; /* list item, even if spelled `do` */
            }
            if (case_state == 1) {
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_PLAIN);
                case_state = 2;
                at_cmd = 0;
                break;
            }
            if (case_state == 2 && strcmp(w, "in") == 0) {
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_KEYWORD);
                case_state = 3;
                at_cmd = 0;
                break;
            }
            if (case_state == 3) {
                if (strcmp(w, "esac") == 0) {
                    highlight_word(out, line, tok->start, tok->end,
                                   HIGHLIGHT_KEYWORD);
                    case_state = 0;
                    at_cmd = 0;
                    break;
                }
                /* A pattern, possibly `a|b)` in one word or with
                 * the `)` as its own word. Patterns are globs:
                 * plain, never a command, never INVALID. */
                highlight_word(out, line, tok->start, tok->end,
                               HIGHLIGHT_PLAIN);
                if (strchr(w, ')')) {
                    case_state = 4;
                    at_cmd = 1;
                }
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
                /* name ( ) { ...; } — a definition, not a call:
                 * the name is never INVALID, `{` follows. */
                if (t + 1 < ntok && toks[t + 1].type == T_LPAREN &&
                    cls != HIGHLIGHT_KEYWORD) {
                    cls = HIGHLIGHT_COMMAND;
                    expect_brace = 1;
                }
                highlight_word(out, line, tok->start, tok->end, cls);
                at_cmd = 0;
                prefix = 0;
                end_of_options = 0;
                if (strcmp(w, "sudo") == 0 ||
                    strcmp(w, "command") == 0 ||
                    strcmp(w, "env") == 0 ||
                    strcmp(w, "exec") == 0)
                    prefix = 1; /* exec cmd: cmd is a command */
                else if (strcmp(w, "timeout") == 0)
                    timeout_arg = 1;
                else if (keyword_opens_command(w)) {
                    if (strcmp(w, "{") == 0)
                        expect_brace = 0;
                    at_cmd = 1; /* if/then/do/{/!: body follows */
                }
                else if (strcmp(w, "for") == 0)
                    for_state = 1;
                else if (strcmp(w, "case") == 0 && case_state == 0)
                    case_state = 1;
                else if (strcmp(w, "esac") == 0)
                    case_state = 0;
                else if (strcmp(w, "function") == 0)
                    func_name = 1;
                else if (is_function_def(w)) {
                    expect_brace = 1;
                    at_cmd = 1; /* the `{` body opener follows */
                }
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
        default:
            /* A token kind this module predates (core POSIX work
             * may add some): leave it plain rather than guess. */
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
    case HIGHLIGHT_KEYWORD:
        snprintf(composed, sizeof(composed), "bold %s",
                 g_cfg.color_cwd ? g_cfg.color_cwd : "none");
        spec = composed;
        break;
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
