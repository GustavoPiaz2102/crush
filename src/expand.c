#include "crush.h"
#include <ctype.h>
#include <glob.h>
#include <pwd.h>

/*
 * Positional parameters (g_script_name / g_script_argv / g_script_argc,
 * declared in expand.h) are defined here weak, so the strong
 * definitions in repl.c win at link time and this module can also
 * link without the REPL. $! reads g_last_bg_pid (jobs.h).
 */

__attribute__((weak)) char **g_script_argv = NULL;
__attribute__((weak)) int g_script_argc = 0;
__attribute__((weak)) char *g_script_name = NULL;

/* ------------------------------------------------------------------ */
/* Expansion core                                                      */
/*                                                                     */
/* Builds the expanded text plus a parallel flag string marking      */
/* characters that came from quotes/escapes/expansions. Only         */
/* unquoted literal *, ? and [ trigger globbing, and quoted glob     */
/* characters are backslash-escaped in the pattern handed to glob(), */
/* so `echo \*.c *.h` globs only the second word's star.             */
/* ------------------------------------------------------------------ */

typedef struct {
    StrBuf text;
    StrBuf quoted;   /* one 'q' or '.' per byte of text */
    int depth;       /* ${...} nesting, capped in expand_braced */
} Exp;

static void exp_putc(Exp *e, char c, int quoted) {
    sb_putc(&e->text, c);
    sb_putc(&e->quoted, quoted ? 'q' : '.');
}

static void exp_puts(Exp *e, const char *s, int quoted) {
    for (; *s; s++) exp_putc(e, *s, quoted);
}

static void expand_special(Exp *e, char c) {
    char tmp[64];
    switch (c) {
    case '?':
        snprintf(tmp, sizeof(tmp), "%d", g_last_status);
        exp_puts(e, tmp, 1);
        break;
    case '$':
        snprintf(tmp, sizeof(tmp), "%ld",
                 (long)(g_shell_pid ? g_shell_pid : getpid()));
        exp_puts(e, tmp, 1);
        break;
    case '!':
        if (g_last_bg_pid > 0) {
            snprintf(tmp, sizeof(tmp), "%ld", (long)g_last_bg_pid);
            exp_puts(e, tmp, 1);
        }
        break;
    case '#':
        snprintf(tmp, sizeof(tmp), "%d", g_script_argc);
        exp_puts(e, tmp, 1);
        break;
    case '@': case '*':
        /* No word splitting in crush: $@/$* join with one space. */
        for (int i = 0; i < g_script_argc; i++) {
            if (i) exp_putc(e, ' ', 1);
            if (g_script_argv && g_script_argv[i])
                exp_puts(e, g_script_argv[i], 1);
        }
        break;
    case '0':
        exp_puts(e, g_script_name ? g_script_name : CRUSH_NAME, 1);
        break;
    default:
        if (c >= '1' && c <= '9') {
            int idx = c - '1';
            if (idx < g_script_argc && g_script_argv && g_script_argv[idx])
                exp_puts(e, g_script_argv[idx], 1);
        }
        break;
    }
}

static void expand_core(const char *raw, Exp *e);

/*
 * Expand a ${...} at p (points just past "${"), advancing *pp past
 * the closing brace. Supported forms:
 *   ${VAR} ${1} ${?} ...      plain (see expand_special)
 *   ${#VAR}                   length of the value
 *   ${VAR:-word} ${VAR-word}  default when unset (or null, with :)
 *   ${VAR:=word} ${VAR=word}  assign the default, then expand
 *   ${VAR:+word} ${VAR+word}  alternate when set (and non-null, :)
 * The word part is expanded recursively and may nest ${...}.
 * Anything else (e.g. ${VAR#pat}, ${VAR:?msg}) expands to empty.
 */
static void expand_braced(Exp *e, const char *p, const char **pp) {
    /* Find the matching '}', counting nested ${...}. */
    const char *end = p;
    int depth = 1;
    while (*end && depth > 0) {
        if (end[0] == '$' && end[1] == '{') {
            depth++;
            end += 2;
        } else if (*end == '}') {
            depth--;
            if (depth > 0)
                end++;
        } else {
            end++;
        }
    }
    if (depth > 0) { /* no closing brace: literal '$', rescan rest */
        exp_putc(e, '$', 1);
        *pp = p - 1; /* at the '{' */
        return;
    }
    *pp = end + 1;
    if (e->depth >= 64)
        return; /* pathological nesting: expands to empty */
    size_t len = (size_t)(end - p);

    if (len == 1 && strchr("?$!#@*", p[0])) {
        expand_special(e, p[0]);
        return;
    }
    /* ${#VAR}: length. (${#} alone is $#, handled above.) */
    int length_only = 0;
    const char *name = p;
    size_t name_len = len;
    if (len > 1 && p[0] == '#') {
        length_only = 1;
        name = p + 1;
        name_len = len - 1;
    }

    /* Split name from an optional :-/-/: =/=/ :+/+ operator. */
    size_t nlen = 0;
    while (nlen < name_len &&
           (isalnum((unsigned char)name[nlen]) || name[nlen] == '_'))
        nlen++;
    if (nlen == 0) {
        /* Not a name at all: look the whole thing up, like before
         * (an unset name expands to empty). */
        char *key = xstrndup(p, len);
        const char *v = getenv(key);
        if (v) exp_puts(e, v, 1);
        free(key);
        return;
    }
    const char *rest = name + nlen;
    size_t rest_len = name_len - nlen;

    /* Current value: positional parameter or environment. */
    char *key = xstrndup(name, nlen);
    const char *value = NULL;
    int is_positional = isdigit((unsigned char)name[0]) &&
                        nlen == strspn(key, "0123456789");
    if (is_positional) {
        long num = strtol(key, NULL, 10);
        if (num == 0)
            value = g_script_name ? g_script_name : CRUSH_NAME;
        else if (num >= 1 && num <= g_script_argc && g_script_argv)
            value = g_script_argv[num - 1];
    } else {
        value = getenv(key);
    }

    if (rest_len == 0) {
        if (length_only) {
            char tmp[32];
            snprintf(tmp, sizeof(tmp), "%zu", value ? strlen(value) : 0);
            exp_puts(e, tmp, 1);
        } else if (value) {
            exp_puts(e, value, 1);
        }
        free(key);
        return;
    }
    if (length_only) { /* ${#VAR:-x} is not a thing */
        free(key);
        return;
    }

    int colon = 0;
    char op = 0;
    const char *word = NULL;
    if (rest_len >= 2 && rest[0] == ':' &&
        (rest[1] == '-' || rest[1] == '=' || rest[1] == '+')) {
        colon = 1;
        op = rest[1];
        word = rest + 2;
    } else if (rest[0] == '-' || rest[0] == '=' || rest[0] == '+') {
        op = rest[0];
        word = rest + 1;
    } else {
        free(key); /* unsupported operator: expands to empty */
        return;
    }
    char *word_text = xstrndup(word, (size_t)(end - word));
    int unset_or_null = !value || (colon && !*value);

    e->depth++;
    if (op == '+') {
        if (!unset_or_null && value)
            expand_core(word_text, e);
    } else if (unset_or_null) {
        if (op == '=') {
            /* Assign the expanded word, then expand to it. The
             * expansion happens in a scratch buffer because the
             * value must be materialised for setenv(). */
            Exp scratch = {0};
            scratch.depth = e->depth;
            expand_core(word_text, &scratch);
            char *assigned = sb_steal(&scratch.text);
            sb_free(&scratch.quoted);
            if (!is_positional)
                setenv(key, assigned, 1);
            exp_puts(e, assigned, 1);
            free(assigned);
        } else {
            expand_core(word_text, e);
        }
    } else {
        exp_puts(e, value, 1);
    }
    e->depth--;
    free(word_text);
    free(key);
}

/* Expand a $... at *pp (points at '$'), advancing it. */
static void expand_dollar(Exp *e, const char **pp) {
    const char *p = *pp + 1;
    if (*p == '{') {
        expand_braced(e, p + 1, pp);
    } else if (strchr("?$!#@*", *p) && *p) {
        expand_special(e, *p);
        *pp = p + 1;
    } else if (isdigit((unsigned char)*p)) {
        expand_special(e, *p);
        *pp = p + 1;
    } else if (isalpha((unsigned char)*p) || *p == '_') {
        const char *start = p;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        char *name = xstrndup(start, (size_t)(p - start));
        const char *v = getenv(name);
        if (v) exp_puts(e, v, 1);
        free(name);
        *pp = p;
    } else {
        exp_putc(e, '$', 1);
        *pp = p;
    }
}

/* Leading ~, ~/ or ~user/ ; returns bytes consumed (0 = no tilde). */
static size_t expand_tilde_prefix(Exp *e, const char *raw) {
    if (raw[0] != '~') return 0;
    if (raw[1] == '/' || raw[1] == '\0') {
        const char *home = home_dir();
        if (!home) return 0;
        exp_puts(e, home, 1);
        return 1;
    }
    /* ~user or ~user/path */
    const char *slash = strchr(raw, '/');
    size_t ulen = slash ? (size_t)(slash - raw - 1) : strlen(raw + 1);
    if (ulen == 0) return 0;
    char *user = xstrndup(raw + 1, ulen);
    struct passwd *pw = getpwnam(user);
    free(user);
    if (!pw) return 0;               /* unknown user: keep literal */
    exp_puts(e, pw->pw_dir, 1);
    return 1 + ulen;
}

static void expand_core(const char *raw, Exp *e) {
    const char *p = raw + expand_tilde_prefix(e, raw);
    while (*p) {
        if (*p == '\'') {
            p++;
            while (*p && *p != '\'') exp_putc(e, *p++, 1);
            if (*p) p++;
        } else if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '$') {
                    expand_dollar(e, &p);
                } else if (*p == '\\' && p[1] == '\n') {
                    p += 2;      /* line continuation vanishes */
                } else if (*p == '\\' &&
                           (p[1] == '"' || p[1] == '$' || p[1] == '\\')) {
                    exp_putc(e, p[1], 1);
                    p += 2;
                } else {
                    exp_putc(e, *p++, 1);
                }
            }
            if (*p) p++;
        } else if (*p == '\\' && p[1] == '\n') {
            p += 2;              /* line continuation vanishes */
        } else if (*p == '\\' && p[1]) {
            exp_putc(e, p[1], 1);
            p += 2;
        } else if (*p == '$') {
            expand_dollar(e, &p);
        } else {
            exp_putc(e, *p++, 0);
        }
    }
}

StrVec expand_word(const char *raw) {
    Exp e = {0};
    expand_core(raw, &e);
    char *text = sb_steal(&e.text);
    char *quoted = sb_steal(&e.quoted);

    int has_glob = 0;
    for (size_t i = 0; text[i]; i++)
        if (quoted[i] == '.' && strchr("*?[", text[i])) has_glob = 1;

    StrVec out = {0};
    if (has_glob) {
        StrBuf pattern = {0};
        for (size_t i = 0; text[i]; i++) {
            if (quoted[i] == 'q' && strchr("*?[\\", text[i]))
                sb_putc(&pattern, '\\');
            sb_putc(&pattern, text[i]);
        }
        char *pat = sb_steal(&pattern);
        glob_t g;
        int rc = glob(pat, 0, NULL, &g);
        if (rc == 0 && g.gl_pathc > 0) {
            for (size_t i = 0; i < g.gl_pathc; i++)
                sv_push_dup(&out, g.gl_pathv[i]);
            globfree(&g);
            free(pat);
            free(text);
            free(quoted);
            return out;
        }
        if (rc == 0) globfree(&g);
        free(pat);
        /* no matches: keep the literal word */
    }
    free(quoted);
    sv_push(&out, text);
    return out;
}

char *expand_one(const char *raw) {
    StrVec v = expand_word(raw);
    char *r = v.len ? xstrdup(v.items[0]) : xstrdup("");
    sv_free(&v);
    return r;
}

char *expand_value(const char *raw) {
    Exp e = {0};
    expand_core(raw, &e);
    sb_free(&e.quoted);
    return sb_steal(&e.text);
}

void expand_words(char **raw, int n, StrVec *out) {
    for (int i = 0; i < n; i++) {
        StrVec w = expand_word(raw[i]);
        for (int k = 0; k < w.len; k++) sv_push(out, w.items[k]);
        free(w.items);          /* strings moved into out */
    }
}

char *expand_tilde(const char *path) {
    Exp e = {0};
    size_t used = expand_tilde_prefix(&e, path);
    if (!used) {
        sb_free(&e.text);
        sb_free(&e.quoted);
        return xstrdup(path);
    }
    exp_puts(&e, path + used, 1);
    sb_free(&e.quoted);
    return sb_steal(&e.text);
}

/* ------------------------------------------------------------------ */
/* Alias substitution on command words                                 */
/*                                                                     */
/* Every command word is considered: at the start of the line and    */
/* after |, ;, &, &&, || or a newline (after any VAR=value prefix    */
/* assignments and redirections). Argument words and redirection     */
/* targets are never expanded, and neither is quoted or commented    */
/* text. Chained aliases resolve recursively; a name already         */
/* expanded in the current command is never expanded again, so       */
/* `alias ls='ls -l'` terminates like in bash. An alias value        */
/* ending in a blank makes the following word eligible too           */
/* (`alias sudo='sudo '` then `sudo ll` expands ll).                 */
/* ------------------------------------------------------------------ */

static int is_assignment_start(const char *p, const char **after) {
    if (!(isalpha((unsigned char)*p) || *p == '_')) return 0;
    const char *q = p + 1;
    while (isalnum((unsigned char)*q) || *q == '_') q++;
    if (*q != '=') return 0;
    /* skip the value, honouring quotes */
    q++;
    while (*q && !strchr(" \t\n|;&<>", *q)) {
        if (*q == '\'' || *q == '"') {
            char quote = *q++;
            while (*q && *q != quote) q++;
            if (*q) q++;
        } else if (*q == '\\' && q[1]) {
            q += 2;
        } else {
            q++;
        }
    }
    *after = q;
    return 1;
}

typedef struct {
    StrBuf out;
    int at_cmd;      /* next word starts a command */
    int after_redir; /* next word is a redirection target */
    int check_next;  /* previous alias ended in a blank */
    StrVec used;     /* alias names expanded in this command */
    int expansions;  /* total, as a runaway guard */
} AliasScan;

/* End of the word starting at p (quotes/escapes honoured). */
static const char *scan_word_end(const char *p) {
    while (*p && !strchr(" \t\n|;&<>", *p)) {
        if (*p == '\'' || *p == '"') {
            char quote = *p++;
            while (*p && *p != quote) {
                if (quote == '"' && *p == '\\' && p[1]) p++;
                p++;
            }
            if (*p) p++;
        } else if (*p == '\\' && p[1]) {
            p += 2;
        } else {
            p++;
        }
    }
    return p;
}

/*
 * If p starts a redirection operator, return its length and set
 * *needs_target when a target word follows. Mirrors the lexer's
 * forms (lexer.c): [n]> [n]>> [n]< [n]>&m [n]>&- >&file &>file.
 */
static int scan_redir_op(const char *p, int *needs_target) {
    const char *q = p;
    *needs_target = 1;
    if (q[0] == '&' && q[1] == '>')
        return q[2] == '>' ? 3 : 2;
    if (isdigit((unsigned char)*q)) {
        while (isdigit((unsigned char)*q)) q++;
        if (*q != '<' && *q != '>')
            return 0;
    } else if (*q != '<' && *q != '>') {
        return 0;
    }
    q++; /* past < or > */
    if (*q == '>') q++;                    /* >> */
    if (*q == '&') {
        q++;
        if (isdigit((unsigned char)*q)) {
            while (isdigit((unsigned char)*q)) q++;
            *needs_target = 0;              /* n>&m */
        } else if (*q == '-') {
            q++;
            *needs_target = 0;              /* n>&- */
        }
        /* else >&file: target word follows */
    }
    return (int)(q - p);
}

static void alias_scan_text(AliasScan *st, const char *s);

/* Abbreviation table (builtins.c). An alias of the same name wins:
 * abbreviations are only consulted when no alias applies. */
extern const char *crush_abbr_get(const char *name);

static void alias_scan_word(AliasScan *st, const char *word, size_t len) {
    if (st->after_redir) {
        sb_putn(&st->out, word, len);
        st->after_redir = 0;
        return;
    }
    if (st->at_cmd || st->check_next) {
        char *name = xstrndup(word, len);
        int seen = 0;
        for (int i = 0; i < st->used.len; i++)
            if (strcmp(st->used.items[i], name) == 0)
                seen = 1;
        const char *val = (!seen && st->expansions < 64)
                              ? alias_get(name) : NULL;
        if (!val && !seen && st->expansions < 64)
            val = crush_abbr_get(name); /* alias wins over abbr */
        if (val) {
            char *value = xstrdup(val); /* alias table may not move,
                                           but stay safe anyway */
            sv_push(&st->used, name);
            st->expansions++;
            size_t vlen = strlen(value);
            int trailing_blank = vlen > 0 &&
                (value[vlen - 1] == ' ' || value[vlen - 1] == '\t');
            /* The value is command text: scan it in place so its
             * own first word can chain to another alias. */
            st->at_cmd = 1;
            st->check_next = 0;
            alias_scan_text(st, value);
            free(value);
            st->at_cmd = 0;
            st->check_next = trailing_blank;
            return;
        }
        /* sudo/command/env prefixes: the following word is again
         * in command position for alias/abbr expansion. */
        int prefix = (st->at_cmd || st->check_next) &&
                     (strcmp(name, "sudo") == 0 ||
                      strcmp(name, "command") == 0 ||
                      strcmp(name, "env") == 0);
        free(name);
        sb_putn(&st->out, word, len);
        st->at_cmd = 0;
        st->check_next = prefix;
        return;
    }
    sb_putn(&st->out, word, len);
    st->at_cmd = 0;
    st->check_next = 0;
}

static void alias_scan_text(AliasScan *st, const char *s) {
    const char *p = s;
    while (*p) {
        char c = *p;
        if (c == ' ' || c == '\t') {
            sb_putc(&st->out, c);
            p++;
            continue;
        }
        if (c == '\n' || c == ';' || c == '|' || c == '&') {
            /* Command separators (&&, || included): the next word
             * starts a fresh command. &> is a redirection, handled
             * by scan_redir_op below before this branch can see it
             * only when it does not start with &... so check first. */
            if (c == '&' && p[1] == '>') {
                int needs = 1;
                int n = scan_redir_op(p, &needs);
                sb_putn(&st->out, p, (size_t)n);
                p += n;
                st->after_redir = needs;
                continue;
            }
            int n = (p[1] == c && (c == '|' || c == '&')) ? 2 : 1;
            sb_putn(&st->out, p, (size_t)n);
            p += n;
            st->at_cmd = 1;
            st->after_redir = 0;
            st->check_next = 0;
            sv_free(&st->used);
            continue;
        }
        if (c == '#' && (p == s || strchr(" \t\n|;&<>", p[-1]))) {
            sb_puts(&st->out, p); /* comment: copy the rest verbatim */
            return;
        }
        int needs = 0;
        int redir_len = scan_redir_op(p, &needs);
        if (redir_len > 0) {
            sb_putn(&st->out, p, (size_t)redir_len);
            p += redir_len;
            st->after_redir = needs;
            continue;
        }
        if (st->at_cmd && !st->after_redir) {
            const char *after = NULL;
            if (is_assignment_start(p, &after)) {
                sb_putn(&st->out, p, (size_t)(after - p));
                p = after;
                continue; /* still expecting the command word */
            }
        }
        const char *end = scan_word_end(p);
        if (end == p) { /* stray character: copy it through */
            sb_putc(&st->out, *p);
            p++;
            continue;
        }
        alias_scan_word(st, p, (size_t)(end - p));
        p = end;
    }
}

char *alias_expand_line(const char *line) {
    AliasScan st = {0};
    st.at_cmd = 1;
    alias_scan_text(&st, line);
    sv_free(&st.used);
    return sb_steal(&st.out);
}
