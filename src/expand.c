#include "crush.h"
#include <ctype.h>
#include <glob.h>
#include <pwd.h>

/*
 * Word expansion with provenance flags.
 *
 * Every expanded field carries a parallel flag byte per character:
 *   F_LITERAL (1): came from quotes, an escape, tilde or an
 *                  expansion result -- never glob-active, and
 *                  backslash-escaped when a pattern is built.
 *   F_SPLIT   (2): may act as an IFS field-splitting delimiter
 *                  (unquoted expansion results, and the literal
 *                  text of a ${VAR:-word} word part).
 *   F_ANCHOR  (4): a zero-width marker (stored as a NUL byte) for
 *                  a quoted empty expansion or empty quotes, so
 *                  splitting keeps the empty field it anchors.
 * Unquoted literal text has flags 0: glob-active, never a
 * splitting delimiter. Field splitting itself only runs when
 * the wordsplit option is on (posix.h); the default keeps
 * crush's historical one-raw-word-one-field behaviour, with
 * "$@" the one quoting-driven exception in both modes.
 */

#define F_LITERAL 1
#define F_SPLIT 2
#define F_ANCHOR 4

typedef struct {
    StrBuf text;  /* bytes; F_ANCHOR positions hold '\0' */
    StrBuf flags; /* one flag byte per byte of text */
} Field;

typedef struct {
    Field *v;
    int len;
    int cap;
} FieldVec;

typedef enum {
    MODE_WORD,    /* normal word: quotes processed */
    MODE_DQUOTE,  /* inside double quotes (PS4, ${VAR:?msg}) */
    MODE_HEREDOC  /* here-doc body: no quote removal */
} ExpMode;

typedef struct Exp Exp;
struct Exp {
    FieldVec fields;
    ExpMode mode;
    int in_dquote;      /* scanning a "..." section of a word */
    int literal_flags;  /* flags for unquoted literal text */
    int pattern_mode;   /* building a pattern: expansions literal */
    int value_mode;     /* assignment value: tilde after ':' too */
    int split_maybe;    /* field splitting may run afterwards */
    int error;
    int had_subst;
    int subst_status;
    int depth;          /* ${...} nesting */
    int at_star_zero;   /* quoted $@ expanded with no parameters */
};

#define EXP_MAX_DEPTH 512

/* ------------------------------------------------------------------ */
/* Field plumbing                                                      */
/* ------------------------------------------------------------------ */

static Field *field_current(Exp *e) {
    if (e->fields.len == 0) {
        e->fields.cap = 4;
        e->fields.v = xmalloc(sizeof(Field) * (size_t)e->fields.cap);
        memset(e->fields.v, 0, sizeof(Field) * (size_t)e->fields.cap);
        e->fields.len = 1;
    }
    return &e->fields.v[e->fields.len - 1];
}

static void field_new(Exp *e) {
    if (e->fields.len + 1 > e->fields.cap) {
        int old = e->fields.cap;
        e->fields.cap = e->fields.cap ? e->fields.cap * 2 : 4;
        e->fields.v = xrealloc(e->fields.v,
                               sizeof(Field) * (size_t)e->fields.cap);
        memset(e->fields.v + old, 0,
               sizeof(Field) * (size_t)(e->fields.cap - old));
    }
    e->fields.len++;
}

static void field_putc(Exp *e, char c, int flags) {
    Field *f = field_current(e);
    sb_putc(&f->text, c);
    sb_putc(&f->flags, (char)flags);
}

static void field_puts(Exp *e, const char *s, int flags) {
    for (; *s; s++) field_putc(e, *s, flags);
}

static void field_anchor(Exp *e) { field_putc(e, '\0', F_ANCHOR); }

static void fields_free(FieldVec *fv) {
    for (int i = 0; i < fv->len; i++) {
        sb_free(&fv->v[i].text);
        sb_free(&fv->v[i].flags);
    }
    free(fv->v);
    fv->v = NULL;
    fv->len = fv->cap = 0;
}

static void exp_free(Exp *e) { fields_free(&e->fields); }

/* Drop fields with no bytes at all (no content, no anchor): the
 * residue of "$@" with no parameters or, when splitting, of an
 * unquoted empty expansion. */
static void fields_normalize(FieldVec *fv) {
    int out = 0;
    for (int i = 0; i < fv->len; i++) {
        if (fv->v[i].text.len == 0) {
            sb_free(&fv->v[i].text);
            sb_free(&fv->v[i].flags);
            continue;
        }
        if (out != i) fv->v[out] = fv->v[i];
        out++;
    }
    fv->len = out;
}

/* Splice a scratch expansion into e: its first field joins the
 * current field, later fields (from "$@" inside) become new
 * fields, and following text joins the last of them. */
static void exp_splice(Exp *e, Exp *scratch) {
    fields_normalize(&scratch->fields);
    for (int i = 0; i < scratch->fields.len; i++) {
        Field *sf = &scratch->fields.v[i];
        if (i > 0) field_new(e);
        Field *df = field_current(e);
        for (size_t k = 0; k < sf->text.len; k++) {
            sb_putc(&df->text, sf->text.buf[k]);
            sb_putc(&df->flags, sf->flags.buf[k]);
        }
    }
    if (scratch->had_subst) {
        e->had_subst = 1;
        e->subst_status = scratch->subst_status;
    }
    if (scratch->error) e->error = 1;
    exp_free(scratch);
}

/* The field's visible text, anchors stripped. Owned. */
static char *field_text(const Field *f) {
    StrBuf b = {0};
    for (size_t i = 0; i < f->text.len; i++)
        if (!(f->flags.buf[i] & F_ANCHOR))
            sb_putc(&b, f->text.buf[i]);
    return sb_steal(&b);
}

/* All fields joined with single spaces (assignment values,
 * here-doc bodies, ${VAR:=word} materialisation). Owned. */
static char *exp_join(Exp *e) {
    fields_normalize(&e->fields);
    StrBuf b = {0};
    for (int i = 0; i < e->fields.len; i++) {
        if (i) sb_putc(&b, ' ');
        char *t = field_text(&e->fields.v[i]);
        sb_puts(&b, t);
        free(t);
    }
    return sb_steal(&b);
}

/* ------------------------------------------------------------------ */
/* Expansion context helpers                                           */
/* ------------------------------------------------------------------ */

static int exp_quoted(const Exp *e) {
    return e->in_dquote || e->mode != MODE_WORD;
}

static int exp_literal_flags(const Exp *e) {
    if (exp_quoted(e)) return F_LITERAL;
    return e->literal_flags;
}

static int exp_result_flags(const Exp *e) {
    if (exp_quoted(e) || e->value_mode)
        return F_LITERAL;
    if (e->pattern_mode)
        /* An unquoted expansion in a pattern is pattern-active
         * (case $pat, ${var#$pat}); only quoted parts of the
         * pattern match literally. */
        return 0;
    if (e->split_maybe)
        /* Splitting is on: an unquoted expansion result is
         * field-split and then pathname-expanded, as in POSIX
         * shells, so its glob characters stay active. */
        return F_SPLIT;
    return F_LITERAL | F_SPLIT;
}

/* Append an expansion result ($VAR, $(...), $((...)), ...).
 * An empty result anchors a field when quoted, or whenever
 * field splitting will not run (historical no-split mode). */
static void exp_put_result(Exp *e, const char *s) {
    if (!*s) {
        if (exp_quoted(e) || !e->split_maybe)
            field_anchor(e);
        return;
    }
    field_puts(e, s, exp_result_flags(e));
}

static void exp_error(Exp *e, const char *fmt, const char *arg) {
    if (!e->error) {
        fprintf(stderr, "crush: ");
        fprintf(stderr, fmt, arg);
        fputc('\n', stderr);
    }
    e->error = 1;
}

/* A nounset failure or ${var:?msg} is fatal to a non-interactive
 * shell (POSIX): the command fails and the shell exits instead of
 * running the next one. A subshell or command substitution is a
 * shell of its own for this, even inside an interactive session,
 * so only it exits. Interactive shells report and carry on. */
static void expansion_fatal(void) {
    if ((!g_interactive || g_subshell_depth > 0) && !g_should_exit) {
        g_should_exit = 1;
        g_exit_code = 1;
    }
}

static void exp_fatal_error(Exp *e, const char *fmt, const char *arg) {
    exp_error(e, fmt, arg);
    expansion_fatal();
}

static int nounset_on(void) { return shell_option_get(OPT_NOUNSET); }

/* ------------------------------------------------------------------ */
/* Tilde                                                               */
/* ------------------------------------------------------------------ */

/* If raw starts with a tilde prefix (~, ~/..., ~user[/...]),
 * append the home directory and return bytes consumed; else 0.
 * The prefix must end at '/', ':' or end of text. */
static size_t exp_tilde_prefix(Exp *e, const char *raw) {
    if (raw[0] != '~') return 0;
    if (raw[1] == '/' || raw[1] == ':' || raw[1] == '\0') {
        /* Unnamed tilde is $HOME (the shell variable, exported
         * or not); unset HOME leaves the tilde literal, empty
         * HOME expands to nothing. */
        const char *home = var_get("HOME");
        if (!home) return 0;
        size_t hlen = strlen(home);
        if (raw[1] == '/' && hlen > 0 && home[hlen - 1] == '/')
            hlen--; /* ~/x with HOME=/foo/ is /foo/x, not /foo//x */
        for (size_t k = 0; k < hlen; k++)
            field_putc(e, home[k], F_LITERAL);
        if (!*home) field_anchor(e);
        return 1;
    }
    size_t ulen = 0;
    while (raw[1 + ulen] && raw[1 + ulen] != '/' &&
           raw[1 + ulen] != ':') {
        char c = raw[1 + ulen];
        if (!(isalnum((unsigned char)c) || c == '_' || c == '-' ||
              c == '.'))
            return 0;
        ulen++;
    }
    if (ulen == 0) return 0;
    char *user = xstrndup(raw + 1, ulen);
    struct passwd *pw = getpwnam(user);
    free(user);
    if (!pw || !pw->pw_dir) return 0; /* unknown user: literal */
    {
        size_t hlen = strlen(pw->pw_dir);
        if (raw[1 + ulen] == '/' && hlen > 0 &&
            pw->pw_dir[hlen - 1] == '/')
            hlen--;
        for (size_t k = 0; k < hlen; k++)
            field_putc(e, pw->pw_dir[k], F_LITERAL);
    }
    return 1 + ulen;
}

char *expand_tilde(const char *path) {
    Exp e = {0};
    e.mode = MODE_WORD;
    size_t used = exp_tilde_prefix(&e, path);
    if (!used) {
        exp_free(&e);
        return xstrdup(path);
    }
    field_puts(&e, path + used, F_LITERAL);
    char *r = exp_join(&e);
    exp_free(&e);
    return r;
}

/* ------------------------------------------------------------------ */
/* Special parameters and $@ / $*                                      */
/* ------------------------------------------------------------------ */

static const char *ifs_value(void) {
    const char *ifs = var_get("IFS");
    return ifs ? ifs : " \t\n";
}

/* Expand $@ (is_at) or $* honouring the quoting context. */
static void expand_at_star(Exp *e, int is_at) {
    int n = pos_count();
    if (is_at && exp_quoted(e)) {
        /* One field per parameter; zero parameters, zero fields
         * (the current field keeps whatever surrounds it). */
        if (n == 0) e->at_star_zero++;
        for (int i = 0; i < n; i++) {
            if (i > 0) field_new(e);
            const char *v = pos_get(i + 1);
            if (v && *v)
                field_puts(e, v, F_LITERAL);
            else
                field_anchor(e);
        }
        return;
    }
    if (e->split_maybe && !e->value_mode &&
        e->mode == MODE_WORD && !exp_quoted(e)) {
        /* Unquoted $@ and $* with splitting: separate fields,
         * each still subject to IFS splitting; empty ones
         * vanish. With IFS empty each parameter is one field. */
        for (int i = 0; i < n; i++) {
            if (i > 0) field_new(e);
            const char *v = pos_get(i + 1);
            if (v && *v)
                field_puts(e, v, F_SPLIT);
        }
        return;
    }
    /* $* quoted joins with the first IFS character (space when
     * IFS is unset, nothing when IFS is empty); every other
     * case joins with a space. In single-string contexts and
     * in no-split mode the result is one field even when empty. */
    char sep = ' ';
    if (!is_at && exp_quoted(e)) {
        const char *ifs = var_get("IFS");
        sep = ifs ? ifs[0] : ' ';
    }
    int flags = exp_result_flags(e);
    if (n == 0) {
        if (exp_quoted(e) || !e->split_maybe)
            field_anchor(e);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (i > 0 && sep) field_putc(e, sep, flags);
        const char *v = pos_get(i + 1);
        if (v) field_puts(e, v, flags);
    }
    /* A join of only empty parameters is still a field when
     * quoted or when splitting is off. */
    if (exp_quoted(e) || !e->split_maybe) {
        Field *f = field_current(e);
        if (f->text.len == 0) field_anchor(e);
    }
}

/* Value of a special parameter as a fresh string, or NULL for
 * $@/$* (handled field-wise). *is_set reports set-ness. */
static char *special_value(char c, int *is_set) {
    char tmp[64];
    *is_set = 1;
    switch (c) {
    case '?':
        snprintf(tmp, sizeof(tmp), "%d", g_last_status);
        return xstrdup(tmp);
    case '$':
        snprintf(tmp, sizeof(tmp), "%ld",
                 (long)(g_shell_pid ? g_shell_pid : getpid()));
        return xstrdup(tmp);
    case '!':
        if (g_last_bg_pid > 0)
            snprintf(tmp, sizeof(tmp), "%ld", (long)g_last_bg_pid);
        else {
            tmp[0] = '\0';
            *is_set = 0; /* no background job yet: ${!-word} */
        }
        return xstrdup(tmp);
    case '#':
        snprintf(tmp, sizeof(tmp), "%d", pos_count());
        return xstrdup(tmp);
    case '-':
        return shell_option_flags();
    default:
        *is_set = 0;
        return xstrdup("");
    }
}

static void expand_special(Exp *e, char c) {
    if (c == '@' || c == '*') {
        expand_at_star(e, c == '@');
        return;
    }
    if (c >= '0' && c <= '9') {
        int idx = c - '0';
        const char *v = pos_get(idx);
        if (!v) {
            if (idx > 0 && nounset_on()) {
                char name[2] = {c, '\0'};
                exp_fatal_error(e, "%s: parameter not set", name);
                return;
            }
            exp_put_result(e, "");
            return;
        }
        exp_put_result(e, v);
        return;
    }
    int is_set;
    char *v = special_value(c, &is_set);
    exp_put_result(e, v);
    free(v);
}

/* ------------------------------------------------------------------ */
/* Pattern matching (case, ${VAR#pat}, glob components)                */
/*                                                                     */
/* fnmatch() semantics without FNM_PATHNAME, implemented here so     */
/* backslash escapes work uniformly, including inside [...] where   */
/* quoted ']', '!' and '-' must stay literal.                        */
/* ------------------------------------------------------------------ */

static int class_match(const char *name, size_t len, unsigned char c) {
    struct { const char *name; int (*fn)(int); } classes[] = {
        {"alnum", isalnum}, {"alpha", isalpha}, {"blank", isblank},
        {"cntrl", iscntrl}, {"digit", isdigit}, {"graph", isgraph},
        {"lower", islower}, {"print", isprint}, {"punct", ispunct},
        {"space", isspace}, {"upper", isupper}, {"xdigit", isxdigit},
    };
    if (len == 4 && strncmp(name, "word", 4) == 0)
        return isalnum(c) || c == '_';
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
        if (strlen(classes[i].name) == len &&
            strncmp(name, classes[i].name, len) == 0)
            return classes[i].fn(c) != 0;
    return 0;
}

/* Match one [...] bracket expression at p (points at '[')
 * against c. Returns bytes consumed including ']', or 0 when
 * the bracket is unterminated (then '[' is a literal).
 * *matched receives the result. */
/* Parse one bracket atom at *sp: a character, an escaped
 * character, or a collating symbol / equivalence class
 * ([.a.] / [=a=], single character in the C locale).
 * Returns the character, or -1 for a character class
 * (handled by the caller via *class_found). */
static int bracket_atom(const char **sp, unsigned char c,
                        int *class_found) {
    const char *s = *sp;
    *class_found = 0;
    if (s[0] == '[' && s[1] == ':') {
        const char *end = strstr(s + 2, ":]");
        if (end) {
            if (class_match(s + 2, (size_t)(end - (s + 2)), c))
                *class_found = 1;
            *sp = end + 2;
            return -1;
        }
    }
    if (s[0] == '[' && (s[1] == '.' || s[1] == '=')) {
        char close[3] = {s[1], ']', '\0'};
        const char *end = strstr(s + 2, close);
        if (end && end == s + 3) {
            *sp = end + 2;
            return (unsigned char)s[2];
        }
        if (end) {
            *sp = end + 2;
            return -2; /* multi-char collating symbol: no match */
        }
    }
    if (*s == '\\' && s[1]) {
        *sp = s + 2;
        return (unsigned char)s[1];
    }
    *sp = s + 1;
    return (unsigned char)*s;
}

static size_t bracket_match(const char *p, unsigned char c,
                            int *matched) {
    const char *s = p + 1;
    int negate = 0;
    if (*s == '!') {
        negate = 1;
        s++;
    }
    int found = 0;
    int first = 1;
    while (*s && (*s != ']' || first)) {
        first = 0;
        int class_found = 0;
        int lo = bracket_atom(&s, c, &class_found);
        if (lo == -1) {
            if (class_found) found = 1;
            continue;
        }
        if (*s == '-' && s[1] && s[1] != ']') {
            s++; /* past '-' */
            int hi_class = 0;
            int hi = bracket_atom(&s, c, &hi_class);
            if (lo >= 0 && hi >= 0 && lo <= c && c <= hi)
                found = 1;
        } else if (lo >= 0 && c == lo) {
            found = 1;
        }
    }
    if (*s != ']') return 0;
    *matched = negate ? !found : found;
    return (size_t)(s + 1 - p);
}

int pattern_match(const char *pattern, const char *string) {
    const char *p = pattern;
    const char *s = string;
    while (*p) {
        if (*p == '*') {
            while (*p == '*') p++;
            if (!*p) return 1;
            for (const char *t = s;; t++) {
                if (pattern_match(p, t)) return 1;
                if (!*t) return 0;
            }
        }
        if (!*s) return 0;
        if (*p == '?') {
            p++;
            s++;
        } else if (*p == '[') {
            int matched = 0;
            size_t used = bracket_match(p, (unsigned char)*s, &matched);
            if (used == 0) {
                if (*s != '[') return 0;
                p++;
                s++;
            } else {
                if (!matched) return 0;
                p += used;
                s++;
            }
        } else if (*p == '\\' && p[1]) {
            if (*s != p[1]) return 0;
            p += 2;
            s++;
        } else {
            if (*s != *p) return 0;
            p++;
            s++;
        }
    }
    return *s == '\0';
}

/* Remove the shortest (longest=0) or longest matching prefix
 * (suffix=0) or suffix (suffix=1). Owned result. */
static char *pattern_strip(const char *value, const char *pat,
                           int suffix, int longest) {
    size_t len = strlen(value);
    if (!suffix) {
        size_t best = (size_t)-1;
        for (size_t i = 0; i <= len; i++) {
            char *prefix = xstrndup(value, i);
            int m = pattern_match(pat, prefix);
            free(prefix);
            if (m) {
                best = i;
                if (!longest) break;
            }
        }
        if (best == (size_t)-1) return xstrdup(value);
        return xstrdup(value + best);
    }
    size_t best = (size_t)-1;
    for (size_t i = len + 1; i-- > 0;) {
        if (pattern_match(pat, value + i)) {
            best = i;
            if (!longest) break;
        }
    }
    if (best == (size_t)-1) return xstrdup(value);
    return xstrndup(value, best);
}

/* ${VAR/pat/repl}: replace the first (all=0) or every
 * non-overlapping match. anchor: 0 none, 1 start, 2 end.
 * In repl, byte \x01 stands for the matched text (an unquoted
 * '&' in the raw replacement, rewritten by the caller). */
static char *pattern_replace(const char *value, const char *pat,
                             const char *repl, int all, int anchor) {
    size_t len = strlen(value);
    StrBuf out = {0};
    size_t pos = 0;
    int done = 0;
    while (pos <= len) {
        /* Find the earliest match at or after pos; at that
         * start, the longest match wins. */
        size_t mstart = (size_t)-1, mend = 0;
        for (size_t i = pos; i <= len && mstart == (size_t)-1; i++) {
            if (anchor == 1 && i != 0) break;
            for (size_t j = len + 1; j-- > i;) {
                if (anchor == 2 && j != len) continue;
                char *piece = xstrndup(value + i, j - i);
                int m = pattern_match(pat, piece);
                free(piece);
                if (m) {
                    mstart = i;
                    mend = j;
                    break;
                }
            }
        }
        if (mstart == (size_t)-1 || done) {
            sb_puts(&out, value + pos);
            break;
        }
        sb_putn(&out, value + pos, mstart - pos);
        for (const char *r = repl; *r; r++) {
            if (*r == '\x01')
                sb_putn(&out, value + mstart, mend - mstart);
            else
                sb_putc(&out, *r);
        }
        if (!all) done = 1;
        if (mend == mstart) {
            /* Empty match: copy one byte and move past it. */
            if (mend < len) sb_putc(&out, value[mend]);
            pos = mend + 1;
            if (mend >= len) break;
        } else {
            pos = mend;
        }
        if (anchor) {
            sb_puts(&out, value + pos);
            break;
        }
    }
    return sb_steal(&out);
}

/* ------------------------------------------------------------------ */
/* Core scanner                                                        */
/* ------------------------------------------------------------------ */

static void expand_text(Exp *e, const char *raw);
static int arith_eval(const char *expr, long long *out, Exp *parent);
static void expand_dollar(Exp *e, const char **pp);

/* Scratch expansion for a ${...} word/pattern/replacement part.
 * Inherits the quoting context; literal text of a word part is
 * splittable and glob-active when unquoted (${x:-a b} splits,
 * ${x:-*.txt} globs), exactly as dash does. */
static void exp_scratch(Exp *e, const char *raw, int pattern,
                        Exp *scratch) {
    memset(scratch, 0, sizeof(*scratch));
    scratch->mode = MODE_WORD;
    scratch->pattern_mode = pattern || e->pattern_mode;
    /* A pattern part is scanned unquoted even when the whole
     * expansion sits inside double quotes ("${var#$pat}" still
     * treats $pat as a pattern); quotes written inside the
     * pattern itself are what make parts of it literal. */
    scratch->in_dquote = scratch->pattern_mode
                             ? 0
                             : (e->in_dquote ||
                                (e->mode == MODE_DQUOTE));
    scratch->value_mode = e->value_mode;
    scratch->split_maybe = e->split_maybe;
    scratch->depth = e->depth;
    if (pattern || scratch->pattern_mode)
        scratch->literal_flags = 0;
    else if (scratch->in_dquote)
        scratch->literal_flags = F_LITERAL;
    else
        scratch->literal_flags = F_SPLIT;
    expand_text(scratch, raw);
}

/* Expand a word part and splice it into e. */
static void exp_word_part(Exp *e, const char *raw) {
    Exp scratch;
    exp_scratch(e, raw, 0, &scratch);
    exp_splice(e, &scratch);
}

/* Expand a word part to one string (for :=, replacement, :?). */
static char *exp_word_part_string(Exp *e, const char *raw) {
    Exp scratch;
    exp_scratch(e, raw, 0, &scratch);
    char *s = exp_join(&scratch);
    if (scratch.had_subst) {
        e->had_subst = 1;
        e->subst_status = scratch.subst_status;
    }
    if (scratch.error) e->error = 1;
    exp_free(&scratch);
    return s;
}

/* Expand a pattern part to a pattern string: quoted and
 * expansion characters are backslash-escaped so they match
 * literally; unquoted *, ? and [...] stay active. */
static char *exp_pattern_part(Exp *e, const char *raw) {
    Exp scratch;
    exp_scratch(e, raw, 1, &scratch);
    fields_normalize(&scratch.fields);
    StrBuf b = {0};
    for (int i = 0; i < scratch.fields.len; i++) {
        if (i) sb_putc(&b, ' ');
        Field *f = &scratch.fields.v[i];
        for (size_t k = 0; k < f->text.len; k++) {
            if (f->flags.buf[k] & F_ANCHOR) continue;
            if ((f->flags.buf[k] & F_LITERAL) &&
                strchr("*?[\\", f->text.buf[k]))
                sb_putc(&b, '\\');
            sb_putc(&b, f->text.buf[k]);
        }
    }
    if (scratch.had_subst) {
        e->had_subst = 1;
        e->subst_status = scratch.subst_status;
    }
    if (scratch.error) e->error = 1;
    exp_free(&scratch);
    return sb_steal(&b);
}

/* Split raw at the first top-level '/' (for ${VAR/pat/repl}),
 * honouring quotes, escapes and nested constructs. Returns a
 * malloc'd copy of the part before it and sets *rest to the
 * remainder of raw (borrowed), or NULL rest when no '/'. */
static char *split_top_slash(const char *raw, const char **rest) {
    const char *p = raw;
    *rest = NULL;
    while (*p) {
        if (*p == '\\' && p[1]) {
            p += 2;
        } else if (*p == '\'') {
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
        } else if (*p == '$' && p[1] == '(') {
            p += lex_scan_dollar_paren(p, NULL);
        } else if (*p == '$' && p[1] == '{') {
            p += lex_scan_dollar_brace(p);
        } else if (*p == '`') {
            p += lex_scan_backquote(p);
        } else if (*p == '/') {
            *rest = p + 1;
            return xstrndup(raw, (size_t)(p - raw));
        } else {
            p++;
        }
    }
    return xstrdup(raw);
}

/* Rewrite unquoted '&' in a replacement part to \x01, which
 * pattern_replace() turns into the matched text. */
static char *repl_mark_amp(const char *raw) {
    StrBuf b = {0};
    const char *p = raw;
    while (*p) {
        if (*p == '\\' && p[1]) {
            sb_putn(&b, p, 2);
            p += 2;
        } else if (*p == '\'' || *p == '"') {
            char q = *p;
            sb_putc(&b, *p++);
            while (*p && *p != q) {
                if (q == '"' && *p == '\\' && p[1])
                    sb_putc(&b, *p++);
                sb_putc(&b, *p++);
            }
            if (*p) sb_putc(&b, *p++);
        } else if (*p == '$' && p[1] == '(') {
            size_t n = lex_scan_dollar_paren(p, NULL);
            sb_putn(&b, p, n);
            p += n;
        } else if (*p == '$' && p[1] == '{') {
            size_t n = lex_scan_dollar_brace(p);
            sb_putn(&b, p, n);
            p += n;
        } else if (*p == '`') {
            size_t n = lex_scan_backquote(p);
            sb_putn(&b, p, n);
            p += n;
        } else if (*p == '&') {
            sb_putc(&b, '\x01');
            p++;
        } else {
            sb_putc(&b, *p++);
        }
    }
    return sb_steal(&b);
}

/* ------------------------------------------------------------------ */
/* ${...} parameter expansion                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char *value;   /* owned; joined text for @ / * */
    int is_set;
    int is_at;     /* name was @ */
    int is_star;   /* name was * */
    int assignable;/* plain variable name */
} Param;

static void param_load(Exp *e, const char *name, Param *pm) {
    memset(pm, 0, sizeof(*pm));
    if (strcmp(name, "@") == 0 || strcmp(name, "*") == 0) {
        pm->is_at = name[0] == '@';
        pm->is_star = name[0] == '*';
        pm->is_set = pos_count() > 0;
        StrBuf b = {0};
        for (int i = 0; i < pos_count(); i++) {
            if (i) sb_putc(&b, ' ');
            sb_puts(&b, pos_get(i + 1));
        }
        pm->value = sb_steal(&b);
        return;
    }
    if (isdigit((unsigned char)name[0])) {
        long idx = strtol(name, NULL, 10);
        const char *v = idx <= 1000000 ? pos_get((int)idx) : NULL;
        pm->is_set = v != NULL;
        pm->value = xstrdup(v ? v : "");
        return;
    }
    if (name[1] == '\0' && strchr("?$!#-", name[0])) {
        pm->value = special_value(name[0], &pm->is_set);
        return;
    }
    pm->assignable = 1;
    const char *v = var_get(name);
    pm->is_set = var_is_set(name) || v != NULL;
    pm->value = xstrdup(v ? v : "");
    (void)e;
}

/* Put a parameter's value, field-wise for $@. */
static void param_put(Exp *e, const Param *pm) {
    if (pm->is_at || pm->is_star) {
        expand_at_star(e, pm->is_at);
        return;
    }
    exp_put_result(e, pm->value);
}

static int param_null(const Param *pm, int colon) {
    if (!pm->is_set) return 1;
    if (!colon) return 0;
    if (pm->is_at || pm->is_star) {
        /* Null when there are no parameters, or every
         * parameter is empty (dash ${@:-def} with set -- ""). */
        for (int i = 0; i < pos_count(); i++) {
            const char *v = pos_get(i + 1);
            if (v && *v) return 0;
        }
        return 1;
    }
    return pm->value[0] == '\0';
}

/* Expand ${...}; p points just past "${", *pp is advanced past
 * the closing '}' (or left at '{' when unterminated). */
static void expand_braced(Exp *e, const char *p, const char **pp) {
    /* Find the matching '}' via the shared scanner: rewind to
     * the '$' so lex_scan_dollar_brace sees the construct. */
    const char *dollar = p - 2;
    size_t span = (e->in_dquote || e->mode == MODE_DQUOTE)
                      ? lex_scan_dollar_brace_dquote(dollar)
                      : lex_scan_dollar_brace(dollar);
    size_t total = strlen(dollar);
    if (span == 0 || span > total || dollar[span - 1] != '}') {
        field_putc(e, '$', F_LITERAL);
        *pp = p - 1; /* at the '{' */
        return;
    }
    *pp = dollar + span;
    char *content = xstrndup(p, span - 3); /* between ${ and } */

    if (e->depth >= EXP_MAX_DEPTH) {
        exp_error(e, "parameter expansion nested too deeply", "");
        free(content);
        return;
    }
    e->depth++;

    /* ${#} is $#; ${#name} is a length. */
    if (strcmp(content, "#") == 0) {
        expand_special(e, '#');
        goto done;
    }
    if (content[0] == '#' && content[1]) {
        const char *rest = content + 1;
        int plain = lex_is_name(rest, (size_t)-1) ||
                    (rest[1] == '\0' && strchr("@*?$!#-", rest[0])) ||
                    strspn(rest, "0123456789") == strlen(rest);
        if (plain) {
            char tmp[32];
            if (strcmp(rest, "@") == 0 || strcmp(rest, "*") == 0) {
                snprintf(tmp, sizeof(tmp), "%d", pos_count());
            } else {
                Param pm;
                param_load(e, rest, &pm);
                if (!pm.is_set && nounset_on() && !pm.is_at &&
                    !pm.is_star) {
                    exp_fatal_error(e, "%s: parameter not set", rest);
                    free(pm.value);
                    goto done;
                }
                snprintf(tmp, sizeof(tmp), "%zu", strlen(pm.value));
                free(pm.value);
            }
            exp_put_result(e, tmp);
            goto done;
        }
        /* Otherwise '#' is the parameter and what follows is an
         * operator (${##pat} strips a prefix from $#). */
    }

    /* Parse the name. */
    size_t nlen = 0;
    if (isdigit((unsigned char)content[0])) {
        while (isdigit((unsigned char)content[nlen])) nlen++;
    } else if (isalpha((unsigned char)content[0]) ||
               content[0] == '_') {
        while (isalnum((unsigned char)content[nlen]) ||
               content[nlen] == '_')
            nlen++;
    } else if (content[0] && strchr("?$!#@*-", content[0])) {
        nlen = 1;
    }
    if (nlen == 0) {
        exp_error(e, "${%s}: bad substitution", content);
        goto done;
    }
    char *name = xstrndup(content, nlen);
    const char *rest = content + nlen;
    Param pm;
    param_load(e, name, &pm);

    if (*rest == '\0') {
        if (!pm.is_set && nounset_on() && !pm.is_at && !pm.is_star &&
            strcmp(name, "!") != 0)
            exp_fatal_error(e, "%s: parameter not set", name);
        else
            param_put(e, &pm);
        free(pm.value);
        free(name);
        goto done;
    }

    /* Operators. */
    int colon = 0;
    char op = 0;
    const char *word = NULL;
    if (rest[0] == ':' && strchr("-=+?", rest[1])) {
        colon = 1;
        op = rest[1];
        word = rest + 2;
    } else if (strchr("-=+?", rest[0])) {
        op = rest[0];
        word = rest + 1;
    }

    if (op) {
        int null = param_null(&pm, colon);
        if (op == '-') {
            if (null) exp_word_part(e, word);
            else param_put(e, &pm);
        } else if (op == '+') {
            if (!null) exp_word_part(e, word);
            else exp_put_result(e, "");
        } else if (op == '=') {
            if (null) {
                if (!pm.assignable) {
                    exp_error(e, "%s: cannot assign in this way",
                              name);
                } else {
                    char *assigned = exp_word_part_string(e, word);
                    if (!e->error && var_set(name, assigned) < 0) {
                        exp_error(e, "%s: readonly variable", name);
                        expansion_fatal();
                    }
                    if (!e->error) exp_put_result(e, assigned);
                    free(assigned);
                }
            } else {
                param_put(e, &pm);
            }
        } else if (op == '?') {
            if (null) {
                char *msg = *word ? exp_word_part_string(e, word)
                                  : xstrdup(colon
                                                ? "parameter null or not set"
                                                : "parameter not set");
                if (!e->error) {
                    fprintf(stderr, "crush: %s: %s\n", name, msg);
                    e->error = 1;
                    expansion_fatal();
                }
                free(msg);
            } else {
                param_put(e, &pm);
            }
        }
        free(pm.value);
        free(name);
        goto done;
    }

    /* Everything below reads the value: nounset applies. */
    if (!pm.is_set && nounset_on() && !pm.is_at && !pm.is_star) {
        exp_fatal_error(e, "%s: parameter not set", name);
        free(pm.value);
        free(name);
        goto done;
    }

    if (rest[0] == '#' || rest[0] == '%') {
        int suffix = rest[0] == '%';
        int longest = rest[1] == rest[0];
        char *pat = exp_pattern_part(e, rest + (longest ? 2 : 1));
        if (!e->error) {
            if (pm.is_at || pm.is_star) {
                /* Per-parameter, like bash. */
                int n = pos_count();
                for (int i = 0; i < n; i++) {
                    if (i > 0 && exp_quoted(e)) field_new(e);
                    else if (i > 0) field_putc(e, ' ',
                                                exp_result_flags(e));
                    char *r = pattern_strip(pos_get(i + 1), pat,
                                            suffix, longest);
                    exp_put_result(e, r);
                    free(r);
                }
                if (n == 0) exp_put_result(e, "");
            } else {
                char *r = pattern_strip(pm.value, pat, suffix,
                                        longest);
                exp_put_result(e, r);
                free(r);
            }
        }
        free(pat);
    } else if (rest[0] == '/') {
        int all = rest[1] == '/';
        const char *body = rest + (all ? 2 : 1);
        int anchor = 0;
        if (body[0] == '#') { anchor = 1; body++; }
        else if (body[0] == '%') { anchor = 2; body++; }
        const char *repl_raw = NULL;
        char *pat_raw = split_top_slash(body, &repl_raw);
        char *pat = exp_pattern_part(e, pat_raw);
        char *marked = repl_mark_amp(repl_raw ? repl_raw : "");
        char *repl = exp_word_part_string(e, marked);
        free(marked);
        if (!e->error) {
            if (pm.is_at || pm.is_star) {
                int n = pos_count();
                for (int i = 0; i < n; i++) {
                    if (i > 0 && exp_quoted(e)) field_new(e);
                    else if (i > 0) field_putc(e, ' ',
                                                exp_result_flags(e));
                    char *r = pattern_replace(pos_get(i + 1), pat,
                                              repl, all, anchor);
                    exp_put_result(e, r);
                    free(r);
                }
                if (n == 0) exp_put_result(e, "");
            } else {
                char *r = pattern_replace(pm.value, pat, repl,
                                          all, anchor);
                exp_put_result(e, r);
                free(r);
            }
        }
        free(pat_raw);
        free(pat);
        free(repl);
    } else if (rest[0] == ':') {
        /* Substring ${VAR:offset[:length]} (bash). */
        const char *body = rest + 1;
        const char *colon2 = NULL;
        /* Find a top-level ':' separating offset and length. */
        int depth_paren = 0;
        for (const char *q = body; *q; q++) {
            if (*q == '(') depth_paren++;
            else if (*q == ')') depth_paren--;
            else if (*q == ':' && depth_paren == 0) {
                colon2 = q;
                break;
            }
        }
        char *off_text = colon2
                             ? xstrndup(body, (size_t)(colon2 - body))
                             : xstrdup(body);
        long long off = 0, length = -1;
        int ok = arith_eval(off_text, &off, e) == 0;
        if (ok && colon2)
            ok = arith_eval(colon2 + 1, &length, e) == 0;
        free(off_text);
        if (!ok) {
            e->error = 1;
        } else {
            size_t vlen = strlen(pm.value);
            long long start = off < 0 ? (long long)vlen + off : off;
            if (start < 0) start = 0;
            if (start > (long long)vlen) start = (long long)vlen;
            long long count;
            if (!colon2)
                count = (long long)vlen - start;
            else if (length < 0) {
                count = (long long)vlen + length - start;
                if (count < 0) count = 0;
            } else {
                count = length;
            }
            if (start + count > (long long)vlen)
                count = (long long)vlen - start;
            char *r = xstrndup(pm.value + start, (size_t)count);
            exp_put_result(e, r);
            free(r);
        }
    } else if (rest[0] == '^' || rest[0] == ',') {
        /* Case modification (bash): ^^ ,, ^ , */
        int upper = rest[0] == '^';
        int all = rest[1] == rest[0];
        char *r = xstrdup(pm.value);
        for (size_t i = 0; r[i] && (all || i == 0); i++)
            r[i] = (char)(upper ? toupper((unsigned char)r[i])
                                : tolower((unsigned char)r[i]));
        exp_put_result(e, r);
        free(r);
    } else {
        exp_error(e, "${%s}: bad substitution", content);
    }
    free(pm.value);
    free(name);
done:
    e->depth--;
    free(content);
}

/* ------------------------------------------------------------------ */
/* $... constructs                                                     */
/* ------------------------------------------------------------------ */

static void exp_cmd_subst(Exp *e, const char *text) {
    char *out = NULL;
    int status = exec_capture(text, &out);
    e->had_subst = 1;
    e->subst_status = status;
    exp_put_result(e, out ? out : "");
    free(out);
}

/* Expand a $... at *pp (points at '$'), advancing it. */
static void expand_dollar(Exp *e, const char **pp) {
    const char *p = *pp;
    char next = p[1];
    if (next == '\'' && e->mode == MODE_WORD && !e->in_dquote) {
        /* $'...' ANSI-C quoting. */
        const char *q = p + 2;
        int any = 0;
        while (*q && *q != '\'') {
            any = 1;
            if (*q != '\\' || !q[1]) {
                field_putc(e, *q++, F_LITERAL);
                continue;
            }
            q++;
            char esc = *q++;
            int value = -1;
            switch (esc) {
            case 'a': value = '\a'; break;
            case 'b': value = '\b'; break;
            case 'e': case 'E': value = 27; break;
            case 'f': value = '\f'; break;
            case 'n': value = '\n'; break;
            case 'r': value = '\r'; break;
            case 't': value = '\t'; break;
            case 'v': value = '\v'; break;
            case '\\': value = '\\'; break;
            case '\'': value = '\''; break;
            case '"': value = '"'; break;
            case '?': value = '?'; break;
            case 'x': {
                int v = 0, digits = 0;
                while (digits < 2 && isxdigit((unsigned char)*q)) {
                    v = v * 16 + (isdigit((unsigned char)*q)
                                       ? *q - '0'
                                       : tolower((unsigned char)*q) -
                                             'a' + 10);
                    q++;
                    digits++;
                }
                if (digits) value = v;
                break;
            }
            case 'u': case 'U': {
                int want = esc == 'u' ? 4 : 8;
                long v = 0;
                int digits = 0;
                while (digits < want &&
                       isxdigit((unsigned char)*q)) {
                    v = v * 16 + (isdigit((unsigned char)*q)
                                      ? *q - '0'
                                      : tolower((unsigned char)*q) -
                                            'a' + 10);
                    q++;
                    digits++;
                }
                if (digits) {
                    /* Encode as UTF-8. */
                    char utf[4];
                    int n = 0;
                    if (v < 0x80) utf[n++] = (char)v;
                    else if (v < 0x800) {
                        utf[n++] = (char)(0xC0 | (v >> 6));
                        utf[n++] = (char)(0x80 | (v & 0x3F));
                    } else if (v < 0x10000) {
                        utf[n++] = (char)(0xE0 | (v >> 12));
                        utf[n++] = (char)(0x80 | ((v >> 6) & 0x3F));
                        utf[n++] = (char)(0x80 | (v & 0x3F));
                    } else {
                        utf[n++] = (char)(0xF0 | (v >> 18));
                        utf[n++] = (char)(0x80 | ((v >> 12) & 0x3F));
                        utf[n++] = (char)(0x80 | ((v >> 6) & 0x3F));
                        utf[n++] = (char)(0x80 | (v & 0x3F));
                    }
                    for (int k = 0; k < n; k++)
                        field_putc(e, utf[k], F_LITERAL);
                    continue;
                }
                break;
            }
            case 'c':
                if (*q) {
                    if (*q == '\\' && q[1])
                        q++; /* \c\\ is control-backslash */
                    value = (*q == '?') ? 127
                                         : (toupper((unsigned char)*q) & 0x1F);
                    q++;
                }
                break;
            default:
                if (esc >= '0' && esc <= '7') {
                    int v = esc - '0';
                    int digits = 1;
                    while (digits < 3 && *q >= '0' && *q <= '7') {
                        v = v * 8 + (*q - '0');
                        q++;
                        digits++;
                    }
                    value = v & 0xFF;
                }
                break;
            }
            if (value >= 0) {
                if (value == 0)
                    field_anchor(e);
                else
                    field_putc(e, (char)value, F_LITERAL);
            } else {
                field_putc(e, '\\', F_LITERAL);
                field_putc(e, esc, F_LITERAL);
            }
        }
        if (*q) q++;
        if (!any) field_anchor(e);
        *pp = q;
        return;
    }
    if (next == '{') {
        expand_braced(e, p + 2, pp);
        return;
    }
    if (next == '(') {
        int is_arith = 0;
        size_t span = lex_scan_dollar_paren(p, &is_arith);
        size_t total = strlen(p);
        if (span == 0 || span > total || p[span - 1] != ')') {
            field_putc(e, '$', F_LITERAL);
            *pp = p + 1;
            return;
        }
        if (is_arith && span >= 5 && p[span - 2] == ')') {
            char *inner = xstrndup(p + 3, span - 5);
            long long value = 0;
            if (arith_eval(inner, &value, e) < 0) {
                e->error = 1;
            } else {
                char tmp[32];
                snprintf(tmp, sizeof(tmp), "%lld", value);
                exp_put_result(e, tmp);
            }
            free(inner);
        } else {
            char *inner = xstrndup(p + 2, span - 3);
            exp_cmd_subst(e, inner);
            free(inner);
        }
        *pp = p + span;
        return;
    }
    if (next && strchr("?$!#@*-", next)) {
        expand_special(e, next);
        *pp = p + 2;
        return;
    }
    if (isdigit((unsigned char)next)) {
        expand_special(e, next);
        *pp = p + 2;
        return;
    }
    if (isalpha((unsigned char)next) || next == '_') {
        const char *start = p + 1;
        const char *q = start;
        while (isalnum((unsigned char)*q) || *q == '_') q++;
        char *name = xstrndup(start, (size_t)(q - start));
        const char *v = var_get(name);
        if (!v && !var_is_set(name) && nounset_on()) {
            exp_fatal_error(e, "%s: parameter not set", name);
        } else {
            exp_put_result(e, v ? v : "");
        }
        free(name);
        *pp = q;
        return;
    }
    /* A lone '$' (before a quote, space, end, ...) is literal. */
    field_putc(e, '$', F_LITERAL);
    *pp = p + 1;
}

/* Expand a backquote substitution at *pp, advancing it.
 * Inside, \$ \` and \\ lose the backslash before parsing. */
static void expand_backquote(Exp *e, const char **pp) {
    const char *p = *pp;
    size_t span = lex_scan_backquote(p);
    size_t total = strlen(p);
    if (span < 2 || span > total || p[span - 1] != '`') {
        field_putc(e, '`', F_LITERAL);
        *pp = p + 1;
        return;
    }
    int in_dquote = e->mode == MODE_DQUOTE ||
                    e->mode == MODE_HEREDOC || e->in_dquote;
    StrBuf inner = {0};
    for (size_t i = 1; i + 1 < span; i++) {
        if (p[i] == '\\' && i + 2 < span &&
            (p[i + 1] == '$' || p[i + 1] == '`' ||
             p[i + 1] == '\\' ||
             (in_dquote && p[i + 1] == '"'))) {
            sb_putc(&inner, p[i + 1]);
            i++;
        } else {
            sb_putc(&inner, p[i]);
        }
    }
    char *text = sb_steal(&inner);
    exp_cmd_subst(e, text);
    free(text);
    *pp = p + span;
}

/* ------------------------------------------------------------------ */
/* Main text scanner                                                   */
/* ------------------------------------------------------------------ */

static void expand_text(Exp *e, const char *raw) {
    const char *p = raw;
    if (e->mode == MODE_WORD && !e->in_dquote) {
        size_t used = exp_tilde_prefix(e, p);
        p += used;
    }
    while (*p && !e->error) {
        char c = *p;
        if (e->mode == MODE_HEREDOC) {
            if (c == '\\' && p[1] == '\n') {
                p += 2; /* line continuation */
            } else if (c == '\\' &&
                       (p[1] == '$' || p[1] == '`' || p[1] == '\\')) {
                field_putc(e, p[1], F_LITERAL);
                p += 2;
            } else if (c == '$') {
                expand_dollar(e, &p);
            } else if (c == '`') {
                expand_backquote(e, &p);
            } else {
                field_putc(e, c, F_LITERAL);
                p++;
            }
            continue;
        }
        if (e->mode == MODE_DQUOTE) {
            if (c == '\\' && p[1] == '\n') {
                p += 2;
            } else if (c == '\\' && (p[1] == '"' || p[1] == '$' ||
                                     p[1] == '`' || p[1] == '\\')) {
                field_putc(e, p[1], F_LITERAL);
                p += 2;
            } else if (c == '$') {
                expand_dollar(e, &p);
            } else if (c == '`') {
                expand_backquote(e, &p);
            } else {
                field_putc(e, c, F_LITERAL);
                p++;
            }
            continue;
        }
        /* MODE_WORD */
        if (c == '\'' && e->in_dquote) {
            /* Single quotes are literal inside a double-quoted
             * ${...} word part: "${a+a'$b'c}" keeps the quotes
             * and still expands $b. */
            field_putc(e, c, F_LITERAL);
            p++;
        } else if (c == '\'') {
            p++;
            int any = 0;
            while (*p && *p != '\'') {
                field_putc(e, *p++, F_LITERAL);
                any = 1;
            }
            if (*p) p++;
            if (!any) field_anchor(e); /* '' is an empty field */
        } else if (c == '"') {
            p++;
            int saved = e->in_dquote;
            e->in_dquote = 1;
            int any = 0;
            size_t before = field_current(e)->text.len;
            int fields_before = e->fields.len;
            int at_zero_before = e->at_star_zero;
            while (*p && *p != '"') {
                if (*p == '$') {
                    expand_dollar(e, &p);
                } else if (*p == '`') {
                    expand_backquote(e, &p);
                } else if (*p == '\\' && p[1] == '\n') {
                    p += 2;
                } else if (*p == '\\' &&
                           (p[1] == '"' || p[1] == '$' ||
                            p[1] == '`' || p[1] == '\\')) {
                    field_putc(e, p[1], F_LITERAL);
                    p += 2;
                } else {
                    field_putc(e, *p++, F_LITERAL);
                }
                if (e->error) break;
            }
            if (*p) p++;
            e->in_dquote = saved;
            any = e->fields.len != fields_before ||
                  field_current(e)->text.len != before;
            /* "" anchors a field, but "$@" with no parameters
             * must not: it added nothing and bumped
             * at_star_zero, which is how the two are told apart.
             * (A $@ inside a ${...} word part does not bump the
             * counter here, so "${x:-$@}" still anchors.) */
            if (!any && e->at_star_zero == at_zero_before)
                field_anchor(e);
        } else if (c == '\\' && p[1] == '\n') {
            p += 2;
        } else if (c == '\\' && p[1] && e->in_dquote &&
                   !strchr("$`\"\\}", p[1])) {
            /* In a double-quoted ${...} word part a backslash
             * is only special before $ ` " \ } and newline;
             * otherwise it stays literal. */
            field_putc(e, '\\', F_LITERAL);
            p++;
        } else if (c == '\\' && p[1]) {
            field_putc(e, p[1], F_LITERAL);
            p += 2;
        } else if (c == '$') {
            expand_dollar(e, &p);
        } else if (c == '`') {
            expand_backquote(e, &p);
        } else if (c == ':' && e->value_mode && p[1] == '~') {
            field_putc(e, ':', exp_literal_flags(e));
            p++;
            size_t used = exp_tilde_prefix(e, p);
            if (used) p += used;
        } else {
            field_putc(e, c, exp_literal_flags(e));
            p++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Arithmetic expansion $((...))                                       */
/*                                                                     */
/* Signed 64-bit values, computed in unsigned arithmetic so          */
/* overflow wraps instead of invoking undefined behaviour.           */
/* Bare names dereference variables recursively: a value that is     */
/* itself an expression is re-evaluated (depth-capped).              */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *p;
    int error;
    char msg[160];
    int depth;      /* parenthesis/unary recursion */
    int deref_depth;
} Arith;

static void arith_fail(Arith *a, const char *msg) {
    if (!a->error) {
        a->error = 1;
        snprintf(a->msg, sizeof(a->msg), "%s", msg);
    }
}

static void arith_skip(Arith *a) {
    while (*a->p == ' ' || *a->p == '\t' || *a->p == '\n' ||
           *a->p == '\r')
        a->p++;
}

static long long u2s(unsigned long long u) {
    long long s;
    memcpy(&s, &u, sizeof(s));
    return s;
}

static long long parse_comma(Arith *a, int eval);

static long long arith_var_value(Arith *a, const char *name,
                                 int eval, int for_write);

/* Parse a numeric constant at a->p (already skipped spaces).
 * Decimal, 0x hex, leading-0 octal, base#digits. */
static long long arith_number(Arith *a, int eval) {
    const char *p = a->p;
    unsigned long long value = 0;
    /* base#digits */
    const char *hash = p;
    while (isdigit((unsigned char)*hash)) hash++;
    if (*hash == '#' && hash > p) {
        long base = strtol(p, NULL, 10);
        if (base < 2 || base > 64) {
            arith_fail(a, "invalid arithmetic base");
            a->p = hash + 1;
            return 0;
        }
        p = hash + 1;
        if (!isalnum((unsigned char)*p) && *p != '@' && *p != '_') {
            arith_fail(a, "missing digits after base#");
            a->p = p;
            return 0;
        }
        while (isalnum((unsigned char)*p) || *p == '@' || *p == '_') {
            int d;
            if (isdigit((unsigned char)*p)) d = *p - '0';
            else if (islower((unsigned char)*p)) d = *p - 'a' + 10;
            else if (isupper((unsigned char)*p))
                d = *p - 'A' + (base <= 36 ? 10 : 36);
            else if (*p == '@') d = 62;
            else d = 63;
            if (d >= base) {
                arith_fail(a, "digit too large for arithmetic base");
                break;
            }
            value = value * (unsigned long long)base +
                    (unsigned long long)d;
            p++;
        }
        a->p = p;
        return u2s(value);
    }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        if (!isxdigit((unsigned char)*p)) {
            arith_fail(a, "invalid hexadecimal constant");
            a->p = p;
            return 0;
        }
        while (isxdigit((unsigned char)*p)) {
            int d = isdigit((unsigned char)*p)
                        ? *p - '0'
                        : tolower((unsigned char)*p) - 'a' + 10;
            value = value * 16 + (unsigned long long)d;
            p++;
        }
    } else if (p[0] == '0' && isdigit((unsigned char)p[1])) {
        while (isdigit((unsigned char)*p)) {
            if (*p > '7') {
                arith_fail(a, "invalid octal constant");
                break;
            }
            value = value * 8 + (unsigned long long)(*p - '0');
            p++;
        }
        while (isdigit((unsigned char)*p)) p++;
    } else {
        while (isdigit((unsigned char)*p)) {
            value = value * 10 + (unsigned long long)(*p - '0');
            p++;
        }
    }
    if (isalpha((unsigned char)*p) || *p == '_') {
        arith_fail(a, "invalid arithmetic constant");
        while (isalnum((unsigned char)*p) || *p == '_') p++;
    }
    a->p = p;
    (void)eval;
    return u2s(value);
}

/* Dereference a variable: its value is itself an expression. */
static long long arith_var_value(Arith *a, const char *name,
                                 int eval, int for_write) {
    if (!eval) return 0;
    const char *v = var_get(name);
    if (!v && !var_is_set(name)) {
        if (nounset_on() && !for_write) {
            char buf[160];
            snprintf(buf, sizeof(buf), "%s: parameter not set", name);
            arith_fail(a, buf);
            expansion_fatal();
        }
        return 0;
    }
    if (!v || !*v) return 0;
    if (a->deref_depth >= 64) {
        arith_fail(a, "arithmetic variable recursion too deep");
        return 0;
    }
    char *copy = xstrdup(v);
    Arith sub = {0};
    sub.p = copy;
    sub.deref_depth = a->deref_depth + 1;
    long long result = parse_comma(&sub, 1);
    arith_skip(&sub);
    if (!sub.error && *sub.p)
        arith_fail(&sub, "invalid arithmetic value");
    if (sub.error) arith_fail(a, sub.msg);
    free(copy);
    return result;
}

static int arith_store(Arith *a, const char *name, long long value) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lld", value);
    if (var_set(name, tmp) < 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s: readonly variable", name);
        arith_fail(a, buf);
        expansion_fatal();
        return -1;
    }
    return 0;
}

/* Primary: number, name, or ( expression ). When the primary
 * is a bare name, *lvalue receives a copy of it (for ++/--). */
static long long parse_primary(Arith *a, int eval, char **lvalue) {
    *lvalue = NULL;
    arith_skip(a);
    if (a->depth > 256) {
        arith_fail(a, "arithmetic expression nested too deeply");
        return 0;
    }
    if (*a->p == '(') {
        a->p++;
        a->depth++;
        long long v = parse_comma(a, eval);
        a->depth--;
        arith_skip(a);
        if (*a->p == ')') a->p++;
        else arith_fail(a, "expected ')' in arithmetic expression");
        return v;
    }
    if (isdigit((unsigned char)*a->p))
        return arith_number(a, eval);
    if (isalpha((unsigned char)*a->p) || *a->p == '_') {
        const char *start = a->p;
        while (isalnum((unsigned char)*a->p) || *a->p == '_')
            a->p++;
        char *name = xstrndup(start, (size_t)(a->p - start));
        long long v = arith_var_value(a, name, eval, 0);
        *lvalue = name;
        return v;
    }
    arith_fail(a, "expected a number or variable in arithmetic");
    if (*a->p) a->p++;
    return 0;
}

static long long parse_unary(Arith *a, int eval) {
    arith_skip(a);
    if (a->depth > 256) {
        arith_fail(a, "arithmetic expression nested too deeply");
        return 0;
    }
    /* Prefix ++ / -- */
    if ((a->p[0] == '+' && a->p[1] == '+') ||
        (a->p[0] == '-' && a->p[1] == '-')) {
        int delta = a->p[0] == '+' ? 1 : -1;
        a->p += 2;
        arith_skip(a);
        if (!(isalpha((unsigned char)*a->p) || *a->p == '_')) {
            arith_fail(a, "++/-- needs a variable");
            return 0;
        }
        const char *start = a->p;
        while (isalnum((unsigned char)*a->p) || *a->p == '_')
            a->p++;
        char *name = xstrndup(start, (size_t)(a->p - start));
        long long old = arith_var_value(a, name, eval, 0);
        long long nv = u2s((unsigned long long)old +
                           (unsigned long long)(long long)delta);
        if (eval && !a->error) arith_store(a, name, nv);
        free(name);
        return nv;
    }
    char c = *a->p;
    if (c == '+' || c == '-' || c == '!' || c == '~') {
        a->p++;
        a->depth++;
        long long v = parse_unary(a, eval);
        a->depth--;
        switch (c) {
        case '+': return v;
        case '-': return u2s(0 - (unsigned long long)v);
        case '!': return v == 0;
        default: return u2s(~(unsigned long long)v);
        }
    }
    char *lvalue = NULL;
    long long v = parse_primary(a, eval, &lvalue);
    arith_skip(a);
    if ((a->p[0] == '+' && a->p[1] == '+') ||
        (a->p[0] == '-' && a->p[1] == '-')) {
        int delta = a->p[0] == '+' ? 1 : -1;
        a->p += 2;
        if (!lvalue) {
            arith_fail(a, "++/-- needs a variable");
            return v;
        }
        long long nv = u2s((unsigned long long)v +
                           (unsigned long long)(long long)delta);
        if (eval && !a->error) arith_store(a, lvalue, nv);
        free(lvalue);
        return v;
    }
    free(lvalue);
    return v;
}

typedef struct {
    const char *op;
    int prec;
} BinOp;

static const BinOp binops[] = {
    {"||", 1}, {"&&", 2}, {"|", 3},  {"^", 4},  {"&", 5},
    {"==", 6}, {"!=", 6}, {"<<", 8}, {">>", 8}, {"<=", 7},
    {">=", 7}, {"<", 7},  {">", 7},  {"+", 9},  {"-", 9},
    {"*", 10}, {"/", 10}, {"%", 10},
};

static const BinOp *match_binop(Arith *a) {
    arith_skip(a);
    /* Longest first so <= beats <, && beats &, etc. The table
     * order above already ensures that for equal prefixes. */
    for (size_t i = 0; i < sizeof(binops) / sizeof(binops[0]); i++) {
        size_t n = strlen(binops[i].op);
        if (strncmp(a->p, binops[i].op, n) == 0) {
            /* A single & or | must not be part of && / ||,
             * and + / - must not be ++ / -- here. */
            if (n == 1 && a->p[1] == a->p[0] &&
                strchr("&|+-", a->p[0]))
                continue;
            return &binops[i];
        }
    }
    return NULL;
}

static long long apply_binop(Arith *a, const char *op,
                             long long x, long long y) {
    unsigned long long ux = (unsigned long long)x;
    unsigned long long uy = (unsigned long long)y;
    if (strcmp(op, "||") == 0) return x != 0 || y != 0;
    if (strcmp(op, "&&") == 0) return x != 0 && y != 0;
    if (strcmp(op, "|") == 0) return u2s(ux | uy);
    if (strcmp(op, "^") == 0) return u2s(ux ^ uy);
    if (strcmp(op, "&") == 0) return u2s(ux & uy);
    if (strcmp(op, "==") == 0) return x == y;
    if (strcmp(op, "!=") == 0) return x != y;
    if (strcmp(op, "<=") == 0) return x <= y;
    if (strcmp(op, ">=") == 0) return x >= y;
    if (strcmp(op, "<") == 0) return x < y;
    if (strcmp(op, ">") == 0) return x > y;
    if (strcmp(op, "<<") == 0)
        return u2s(ux << (uy & 63)); /* dash masks the count */
    if (strcmp(op, ">>") == 0) {
        unsigned n = (unsigned)(uy & 63);
        if (x >= 0) return u2s(ux >> n);
        return u2s(~((~ux) >> n)); /* arithmetic shift */
    }
    if (strcmp(op, "+") == 0) return u2s(ux + uy);
    if (strcmp(op, "-") == 0) return u2s(ux - uy);
    if (strcmp(op, "*") == 0) return u2s(ux * uy);
    if (strcmp(op, "/") == 0 || strcmp(op, "%") == 0) {
        if (y == 0) {
            arith_fail(a, "division by zero");
            return 0;
        }
        if (x == (-9223372036854775807LL - 1) && y == -1)
            return op[0] == '/' ? x : 0; /* wraps, no UB */
        return op[0] == '/' ? x / y : x % y;
    }
    return 0;
}

static long long parse_binary(Arith *a, int min_prec, int eval) {
    long long left = parse_unary(a, eval);
    for (;;) {
        const BinOp *op = match_binop(a);
        if (!op || op->prec < min_prec) return left;
        a->p += strlen(op->op);
        int rhs_eval = eval;
        if (strcmp(op->op, "&&") == 0 && left == 0) rhs_eval = 0;
        if (strcmp(op->op, "||") == 0 && left != 0) rhs_eval = 0;
        long long right = parse_binary(a, op->prec + 1, rhs_eval);
        if (eval && !a->error)
            left = apply_binop(a, op->op, left, right);
        else if (eval)
            left = 0;
    }
}

static long long parse_assign(Arith *a, int eval);

static long long parse_ternary(Arith *a, int eval) {
    long long cond = parse_binary(a, 1, eval);
    arith_skip(a);
    if (*a->p != '?') return cond;
    a->p++;
    long long yes = parse_comma(a, eval && cond != 0);
    arith_skip(a);
    if (*a->p == ':') a->p++;
    else arith_fail(a, "expected ':' in arithmetic conditional");
    long long no = parse_assign(a, eval && cond == 0);
    return cond != 0 ? yes : no;
}

static const char *const assign_ops[] = {
    "<<=", ">>=", "+=", "-=", "*=", "/=", "%=",
    "&=", "^=", "|=", "=", NULL
};

static long long parse_assign(Arith *a, int eval) {
    arith_skip(a);
    /* Look ahead for NAME <assign-op>. */
    const char *save = a->p;
    if (isalpha((unsigned char)*a->p) || *a->p == '_') {
        const char *start = a->p;
        while (isalnum((unsigned char)*a->p) || *a->p == '_')
            a->p++;
        char *name = xstrndup(start, (size_t)(a->p - start));
        arith_skip(a);
        const char *op = NULL;
        for (int i = 0; assign_ops[i]; i++) {
            size_t n = strlen(assign_ops[i]);
            if (strncmp(a->p, assign_ops[i], n) == 0 &&
                !(assign_ops[i][0] == '=' && a->p[1] == '=')) {
                op = assign_ops[i];
                a->p += n;
                break;
            }
        }
        if (op) {
            long long rhs = parse_assign(a, eval);
            long long result = rhs;
            if (eval && !a->error) {
                if (strcmp(op, "=") != 0) {
                    /* Compound assignment reads the variable. */
                    long long old =
                        arith_var_value(a, name, 1, 0);
                    char base[3] = {op[0], '\0', '\0'};
                    if (op[1] == '<' || op[1] == '>') {
                        base[1] = op[1];
                    }
                    result = apply_binop(a, base, old, rhs);
                }
                if (!a->error) arith_store(a, name, result);
            }
            free(name);
            return result;
        }
        free(name);
        a->p = save;
    }
    return parse_ternary(a, eval);
}

static long long parse_comma(Arith *a, int eval) {
    long long v = parse_assign(a, eval);
    for (;;) {
        arith_skip(a);
        if (*a->p != ',') return v;
        a->p++;
        v = parse_assign(a, eval);
    }
}

static int arith_depth_guard;

/* expand_arith with substitution reporting into a parent Exp
 * (NULL for the public entry point). */
static int arith_eval(const char *expr, long long *out, Exp *parent) {
    if (arith_depth_guard >= 128) {
        fprintf(stderr,
                "crush: arithmetic: expression nested too deeply\n");
        return -1;
    }
    /* Parameter, command and nested arithmetic expansion run
     * on the expression text first, as POSIX requires. */
    Exp scratch = {0};
    scratch.mode = MODE_DQUOTE;
    expand_text(&scratch, expr);
    char *expanded = exp_join(&scratch);
    if (parent && scratch.had_subst) {
        parent->had_subst = 1;
        parent->subst_status = scratch.subst_status;
    }
    int failed = scratch.error;
    exp_free(&scratch);
    if (failed) {
        free(expanded);
        return -1;
    }
    Arith a = {0};
    a.p = expanded;
    arith_depth_guard++;
    long long value = parse_comma(&a, 1);
    arith_depth_guard--;
    arith_skip(&a);
    if (!a.error && *a.p)
        arith_fail(&a, "syntax error in arithmetic expression");
    if (a.error) {
        fprintf(stderr, "crush: arithmetic: %s\n", a.msg);
        free(expanded);
        return -1;
    }
    free(expanded);
    *out = value;
    return 0;
}

int expand_arith(const char *expr, long long *out) {
    return arith_eval(expr, out, NULL);
}

/* ------------------------------------------------------------------ */
/* Field splitting and glob                                            */
/* ------------------------------------------------------------------ */

static int is_ifs_ws(char c, const char *ifs) {
    return (c == ' ' || c == '\t' || c == '\n') &&
           strchr(ifs, c) != NULL;
}

/* Split one field on splittable IFS characters (POSIX rules:
 * IFS whitespace collapses and is trimmed; a non-whitespace
 * IFS character, with any adjacent IFS whitespace, delimits
 * one field, so consecutive ones yield empty fields). */
static void split_field(const Field *f, const char *ifs,
                        FieldVec *out) {
    size_t n = f->text.len;
    size_t i = 0;
    /* Skip leading IFS whitespace. */
    while (i < n && (f->flags.buf[i] & F_SPLIT) &&
           is_ifs_ws(f->text.buf[i], ifs))
        i++;
    Field cur = {0};
    int have = 0;
    while (i < n) {
        int splittable = (f->flags.buf[i] & F_SPLIT) &&
                         !(f->flags.buf[i] & F_ANCHOR) &&
                         strchr(ifs, f->text.buf[i]) != NULL;
        if (!splittable) {
            sb_putc(&cur.text, f->text.buf[i]);
            sb_putc(&cur.flags, f->flags.buf[i]);
            have = 1;
            i++;
            continue;
        }
        /* A delimiter sequence. */
        int nonws = !is_ifs_ws(f->text.buf[i], ifs);
        if (nonws) {
            i++;
        } else {
            while (i < n && (f->flags.buf[i] & F_SPLIT) &&
                   is_ifs_ws(f->text.buf[i], ifs))
                i++;
            if (i < n && (f->flags.buf[i] & F_SPLIT) &&
                !(f->flags.buf[i] & F_ANCHOR) &&
                strchr(ifs, f->text.buf[i]) &&
                !is_ifs_ws(f->text.buf[i], ifs)) {
                nonws = 1;
                i++;
            }
        }
        while (i < n && (f->flags.buf[i] & F_SPLIT) &&
               is_ifs_ws(f->text.buf[i], ifs))
            i++;
        if (have || nonws) {
            if (out->len + 1 > out->cap) {
                out->cap = out->cap ? out->cap * 2 : 4;
                out->v = xrealloc(out->v,
                                  sizeof(Field) * (size_t)out->cap);
            }
            out->v[out->len++] = cur;
            memset(&cur, 0, sizeof(cur));
            have = 0;
        }
    }
    if (have) {
        if (out->len + 1 > out->cap) {
            out->cap = out->cap ? out->cap * 2 : 4;
            out->v = xrealloc(out->v,
                              sizeof(Field) * (size_t)out->cap);
        }
        out->v[out->len++] = cur;
    } else {
        sb_free(&cur.text);
        sb_free(&cur.flags);
    }
}

/* Glob one field, appending matches (or the literal field when
 * there is no active pattern or no match) to out. */
static void glob_field(const Field *f, StrVec *out) {
    int active = 0;
    if (!shell_option_get(OPT_NOGLOB)) {
        for (size_t i = 0; i < f->text.len; i++) {
            if (!(f->flags.buf[i] & (F_LITERAL | F_ANCHOR)) &&
                (strchr("*?", f->text.buf[i]) ||
                (f->text.buf[i] == '[' &&
                memchr(f->text.buf + i + 1, ']', f->text.len - i - 1)))) {
                active = 1;
                break;
            }
        }
    }
    if (!active) {
        sv_push(out, field_text(f));
        return;
    }
    StrBuf pattern = {0};
    for (size_t i = 0; i < f->text.len; i++) {
        if (f->flags.buf[i] & F_ANCHOR) continue;
        if ((f->flags.buf[i] & F_LITERAL) &&
            strchr("*?[\\", f->text.buf[i]))
            sb_putc(&pattern, '\\');
        sb_putc(&pattern, f->text.buf[i]);
    }
    char *pat = sb_steal(&pattern);
    glob_t g;
    int rc = glob(pat, 0, NULL, &g);
    if (rc == 0 && g.gl_pathc > 0) {
        for (size_t i = 0; i < g.gl_pathc; i++)
            sv_push_dup(out, g.gl_pathv[i]);
        globfree(&g);
    } else {
        if (rc == 0) globfree(&g);
        sv_push(out, field_text(f)); /* no match: literal */
    }
    free(pat);
}

/* ------------------------------------------------------------------ */
/* Public entry points                                                 */
/* ------------------------------------------------------------------ */

void expand_result_free(ExpandResult *r) {
    if (!r) return;
    sv_free(&r->fields);
    r->had_subst = 0;
    r->subst_status = 0;
}

int expand_word_ex(const char *raw, int flags, ExpandResult *out) {
    expand_result_free(out);
    int splitting = (flags & EXPAND_SPLIT) &&
                    shell_option_get(OPT_WORD_SPLIT);
    Exp e = {0};
    e.mode = MODE_WORD;
    e.split_maybe = splitting;
    if (!*raw) field_anchor(&e);
    expand_text(&e, raw);
    if (e.had_subst) {
        out->had_subst = 1;
        out->subst_status = e.subst_status;
    }
    if (e.error) {
        exp_free(&e);
        expand_result_free(out);
        return -1;
    }
    fields_normalize(&e.fields);
    FieldVec fields = e.fields;
    e.fields.v = NULL;
    e.fields.len = e.fields.cap = 0;
    if (splitting) {
        const char *ifs = ifs_value();
        if (*ifs) {
            FieldVec split = {0};
            for (int i = 0; i < fields.len; i++)
                split_field(&fields.v[i], ifs, &split);
            fields_free(&fields);
            fields = split;
        }
    }
    for (int i = 0; i < fields.len; i++) {
        if (flags & EXPAND_GLOB)
            glob_field(&fields.v[i], &out->fields);
        else
            sv_push(&out->fields, field_text(&fields.v[i]));
    }
    fields_free(&fields);
    exp_free(&e);
    return 0;
}

int expand_words_ex(char **raw, int n, int flags, ExpandResult *out) {
    for (int i = 0; i < n; i++) {
        ExpandResult one = {0};
        if (expand_word_ex(raw[i], flags, &one) < 0) {
            expand_result_free(&one);
            return -1;
        }
        for (int k = 0; k < one.fields.len; k++)
            sv_push(&out->fields, one.fields.items[k]);
        free(one.fields.items); /* strings moved */
        if (one.had_subst) {
            out->had_subst = 1;
            out->subst_status = one.subst_status;
        }
    }
    return 0;
}

/* Shared core for the single-string contexts. */
static int expand_single(const char *raw, ExpMode mode,
                         int value_mode, int pattern_mode,
                         char **out, int *subst_status,
                         int require_one) {
    *out = NULL;
    if (subst_status) *subst_status = -1;
    Exp e = {0};
    e.mode = mode;
    e.value_mode = value_mode;
    e.pattern_mode = pattern_mode;
    e.split_maybe = 0;
    expand_text(&e, raw);
    if (subst_status && e.had_subst)
        *subst_status = e.subst_status;
    if (e.error) {
        exp_free(&e);
        return -1;
    }
    fields_normalize(&e.fields);
    if (require_one && e.fields.len != 1) {
        fprintf(stderr, "crush: %s: ambiguous redirect\n", raw);
        exp_free(&e);
        return -1;
    }
    if (pattern_mode) {
        StrBuf b = {0};
        for (int i = 0; i < e.fields.len; i++) {
            if (i) sb_putc(&b, ' ');
            Field *f = &e.fields.v[i];
            for (size_t k = 0; k < f->text.len; k++) {
                if (f->flags.buf[k] & F_ANCHOR) continue;
                if ((f->flags.buf[k] & F_LITERAL) &&
                    strchr("*?[\\", f->text.buf[k]))
                    sb_putc(&b, '\\');
                sb_putc(&b, f->text.buf[k]);
            }
        }
        *out = sb_steal(&b);
    } else {
        *out = exp_join(&e);
    }
    exp_free(&e);
    return 0;
}

int expand_one_ex(const char *raw, char **out, int *subst_status) {
    return expand_single(raw, MODE_WORD, 0, 0, out, subst_status, 1);
}

int expand_value_ex(const char *raw, char **out, int *subst_status) {
    return expand_single(raw, MODE_WORD, 1, 0, out, subst_status, 0);
}

int expand_pattern(const char *raw, char **out) {
    return expand_single(raw, MODE_WORD, 0, 1, out, NULL, 0);
}

int expand_heredoc(const char *body, int expand_body, char **out) {
    if (!expand_body) {
        *out = xstrdup(body);
        return 0;
    }
    return expand_single(body, MODE_HEREDOC, 0, 0, out, NULL, 0);
}

int expand_dquoted(const char *raw, char **out) {
    return expand_single(raw, MODE_DQUOTE, 0, 0, out, NULL, 0);
}

/* Compatibility wrappers. */

StrVec expand_word(const char *raw) {
    ExpandResult r = {0};
    StrVec out = {0};
    if (expand_word_ex(raw, EXPAND_GLOB | EXPAND_SPLIT, &r) == 0) {
        out = r.fields;
        r.fields.items = NULL;
        r.fields.len = r.fields.cap = 0;
    }
    expand_result_free(&r);
    return out;
}

char *expand_one(const char *raw) {
    char *out = NULL;
    if (expand_one_ex(raw, &out, NULL) < 0)
        return xstrdup("");
    return out;
}

char *expand_value(const char *raw) {
    char *out = NULL;
    if (expand_value_ex(raw, &out, NULL) < 0)
        return xstrdup("");
    return out;
}

void expand_words(char **raw, int n, StrVec *out) {
    ExpandResult r = {0};
    r.fields = *out;
    expand_words_ex(raw, n, EXPAND_GLOB | EXPAND_SPLIT, &r);
    *out = r.fields;
}

/* ------------------------------------------------------------------ */
/* Alias substitution on command words                                 */
/*                                                                     */
/* Runs on raw program text before lexing, like POSIX shells.        */
/* Command positions are tracked through separators, reserved        */
/* words, case arms, for lists, function definitions, $(...) and     */
/* backquotes; here-doc bodies, case subjects/patterns, for          */
/* variables/lists, redirection targets and quoted text are never    */
/* expanded. Chaining resolves recursively, a name already           */
/* expanded in the current command is not expanded again (so         */
/* alias ls='ls -l' terminates), and an alias value ending in a      */
/* blank makes the following word eligible too.                      */
/* ------------------------------------------------------------------ */

extern const char *crush_abbr_get(const char *name);

typedef enum {
    FR_CASE_SUBJECT,
    FR_CASE_IN,
    FR_CASE_PATTERN,
    FR_CASE_BODY,
    FR_FOR_VAR,
    FR_FOR_AFTER_VAR,
    FR_FOR_LIST,
    FR_FOR_DO,
    FR_FUNC_NAME,
    FR_FUNC_AFTER_NAME
} AliasFrame;

typedef struct {
    StrBuf out;
    int at_cmd;
    int after_redir;
    int redir_heredoc;
    int heredoc_strip;
    int check_next;
    int repl_first; /* next word is an alias replacement's first */
    StrVec used; /* stack of aliases currently expanding */
    int expansions;
    AliasFrame frames[64];
    int nframes;
    char **hd_delims;
    int *hd_strip;
    int hd_len;
    int hd_cap;
} AliasScan;

static void alias_scan_text(AliasScan *st, const char *s);

static AliasFrame *alias_top(AliasScan *st) {
    return st->nframes ? &st->frames[st->nframes - 1] : NULL;
}

static void alias_push(AliasScan *st, AliasFrame f) {
    if (st->nframes < 64) st->frames[st->nframes++] = f;
}

static void alias_pop(AliasScan *st) {
    if (st->nframes > 0) st->nframes--;
}

static void alias_queue_heredoc(AliasScan *st, const char *delim,
                                int strip) {
    if (st->hd_len + 1 > st->hd_cap) {
        st->hd_cap = st->hd_cap ? st->hd_cap * 2 : 4;
        st->hd_delims = xrealloc(st->hd_delims,
                                 sizeof(char *) * (size_t)st->hd_cap);
        st->hd_strip = xrealloc(st->hd_strip,
                                sizeof(int) * (size_t)st->hd_cap);
    }
    st->hd_delims[st->hd_len] = xstrdup(delim);
    st->hd_strip[st->hd_len] = strip;
    st->hd_len++;
}

/* Copy here-doc bodies verbatim after the newline that ends
 * the command line, in operator order. */
static const char *alias_copy_heredoc_bodies(AliasScan *st,
                                             const char *p) {
    for (int h = 0; h < st->hd_len; h++) {
        const char *delim = st->hd_delims[h];
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t linelen = eol ? (size_t)(eol - p) : strlen(p);
            const char *cmp = p;
            size_t cmplen = linelen;
            if (st->hd_strip[h]) {
                while (cmplen && *cmp == '\t') {
                    cmp++;
                    cmplen--;
                }
            }
            if (cmplen && cmp[cmplen - 1] == '\r') cmplen--;
            int is_delim = cmplen == strlen(delim) &&
                           strncmp(cmp, delim, cmplen) == 0;
            sb_putn(&st->out, p, linelen + (eol ? 1 : 0));
            p += linelen + (eol ? 1 : 0);
            if (is_delim) break;
        }
        free(st->hd_delims[h]);
    }
    st->hd_len = 0;
    return p;
}

/* End of the word starting at p. */
static const char *alias_word_end(const char *p, int in_pattern) {
    while (*p && !strchr(" \t\n|;&<>()", *p)) {
        if (p[0] == '$' && p[1] == '\'') {
            p += lex_scan_dollar_squote(p);
        } else if (*p == '\'') {
            p++;
            while (*p && *p != '\'') p++;
            if (*p) p++;
        } else if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p += 2;
                else if (p[0] == '$' && p[1] == '(')
                    p += lex_scan_dollar_paren(p, NULL);
                else if (p[0] == '$' && p[1] == '{')
                    p += lex_scan_dollar_brace_dquote(p);
                else if (*p == '`')
                    p += lex_scan_backquote(p);
                else p++;
            }
            if (*p) p++;
        } else if (*p == '\\' && p[1]) {
            p += 2;
        } else if (*p == '$' && p[1] == '(') {
            p += lex_scan_dollar_paren(p, NULL);
        } else if (*p == '$' && p[1] == '{') {
            p += lex_scan_dollar_brace(p);
        } else if (*p == '`') {
            p += lex_scan_backquote(p);
        } else if (*p == '[' && in_pattern) {
            /* A bracket expression may contain ')' or '|'. */
            p++;
            if (*p == '!') p++;
            if (*p == ']') p++;
            while (*p && *p != ']') {
                if (p[0] == '[' && p[1] == ':') {
                    const char *end = strstr(p + 2, ":]");
                    if (end) {
                        p = end + 2;
                        continue;
                    }
                }
                p++;
            }
            if (*p) p++;
        } else {
            p++;
        }
    }
    return p;
}

/* If p starts a redirection operator, return its length. */
static int alias_redir_op(const char *p, int *needs_target,
                          int *heredoc, int *strip) {
    const char *q = p;
    *needs_target = 1;
    *heredoc = 0;
    *strip = 0;
    if (q[0] == '&' && q[1] == '>')
        return q[2] == '>' ? 3 : 2;
    if (isdigit((unsigned char)*q)) {
        while (isdigit((unsigned char)*q)) q++;
        if (*q != '<' && *q != '>') return 0;
    } else if (*q != '<' && *q != '>') {
        return 0;
    }
    if (q[0] == '<' && q[1] == '<' && q[2] == '<')
        return (int)(q + 3 - p); /* here-string: target word */
    if (q[0] == '<' && q[1] == '<') {
        *heredoc = 1;
        if (q[2] == '-') {
            *strip = 1;
            return (int)(q + 3 - p);
        }
        return (int)(q + 2 - p);
    }
    q++; /* past < or > */
    if (*q == '>' || *q == '|' || *q == '<') q++; /* >> >| <> */
    if (*q == '&') {
        q++;
        if (isdigit((unsigned char)*q)) {
            while (isdigit((unsigned char)*q)) q++;
            *needs_target = 0;
        } else if (*q == '-') {
            q++;
            *needs_target = 0;
        }
        /* else >&file / <&file: a target word follows */
    }
    return (int)(q - p);
}

/* Delimiter word with quotes removed. Owned. */
static char *alias_unquote_delim(const char *word, size_t len) {
    StrBuf b = {0};
    for (size_t i = 0; i < len; i++) {
        char c = word[i];
        if (c == '\'' || c == '"') {
            i++;
            while (i < len && word[i] != c) sb_putc(&b, word[i++]);
        } else if (c == '\\' && i + 1 < len) {
            sb_putc(&b, word[++i]);
        } else {
            sb_putc(&b, c);
        }
    }
    return sb_steal(&b);
}

/* Copy a word verbatim, except that backslash-newline line
 * continuations outside single quotes are removed (they join
 * the word). Command substitutions and backquotes are copied
 * as-is: they are re-scanned by run_line() when they execute,
 * so aliases defined by then apply and aliases that only
 * existed at definition time do not. */
static void alias_copy_word(AliasScan *st, const char *word,
                            size_t len) {
    size_t i = 0;
    int in_dquote = 0;
    while (i < len) {
        char c = word[i];
        if (c == '"' && !in_dquote) {
            in_dquote = 1;
            sb_putc(&st->out, c);
            i++;
        } else if (c == '"' && in_dquote) {
            in_dquote = 0;
            sb_putc(&st->out, c);
            i++;
        } else if (c == '\'' && !in_dquote) {
            size_t start = i++;
            while (i < len && word[i] != '\'') i++;
            if (i < len) i++;
            sb_putn(&st->out, word + start, i - start);
        } else if (c == '\\' && i + 1 < len && word[i + 1] == '\n') {
            i += 2; /* line continuation: contributes nothing */
        } else if (c == '\\' && i + 2 < len && word[i + 1] == '\r' &&
                   word[i + 2] == '\n') {
            i += 3;
        } else if (c == '\\' && i + 1 < len) {
            sb_putn(&st->out, word + i, 2);
            i += 2;
        } else if (c == '$' && i + 1 < len && word[i + 1] == '(') {
            size_t span = lex_scan_dollar_paren(word + i, NULL);
            if (span > len - i) span = len - i;
            sb_putn(&st->out, word + i, span);
            i += span;
        } else if (c == '`') {
            size_t span = lex_scan_backquote(word + i);
            if (span > len - i) span = len - i;
            sb_putn(&st->out, word + i, span);
            i += span;
        } else if (c == '$' && i + 1 < len && word[i + 1] == '{') {
            size_t span = in_dquote
                              ? lex_scan_dollar_brace_dquote(word + i)
                              : lex_scan_dollar_brace(word + i);
            if (span > len - i) span = len - i;
            sb_puts(&st->out, "${");
            if (span >= 3)
                alias_copy_word(st, word + i + 2, span - 3);
            if (span >= 1 && word[i + span - 1] == '}')
                sb_putc(&st->out, '}');
            i += span;
        } else {
            sb_putc(&st->out, c);
            i++;
        }
    }
}

static int alias_is_assignment(const char *word, size_t len) {
    if (len == 0 || !(isalpha((unsigned char)word[0]) ||
                      word[0] == '_'))
        return 0;
    size_t i = 1;
    while (i < len && (isalnum((unsigned char)word[i]) ||
                       word[i] == '_'))
        i++;
    return i < len && word[i] == '=';
}

static int word_is(const char *word, size_t len, const char *s) {
    return strlen(s) == len && strncmp(word, s, len) == 0;
}

/* A word with line continuations removed, for name checks.
 * Owned. Single-quoted continuations stay literal, so such a
 * word never matches an alias/reserved name. */
static char *alias_clean_word(const char *word, size_t len) {
    StrBuf b = {0};
    int in_sq = 0;
    for (size_t i = 0; i < len; i++) {
        if (word[i] == '\'' && (i == 0 || word[i - 1] != '\\'))
            in_sq = !in_sq;
        if (!in_sq && word[i] == '\\' && i + 1 < len &&
            word[i + 1] == '\n') {
            i++;
            continue;
        }
        sb_putc(&b, word[i]);
    }
    return sb_steal(&b);
}

static int alias_expected_keyword(AliasScan *st, const char *name) {
    AliasFrame *top = alias_top(st);
    if (!top)
        return 0;
    switch (*top) {
    case FR_FOR_AFTER_VAR:
        return strcmp(name, "in") == 0 || strcmp(name, "do") == 0;
    case FR_FOR_DO:
        return strcmp(name, "do") == 0;
    case FR_CASE_IN:
        return strcmp(name, "in") == 0;
    case FR_CASE_PATTERN:
        return strcmp(name, "esac") == 0;
    default:
        return 0;
    }
}

/* Handle one word; returns nothing, state updated in st. */
static void alias_scan_word(AliasScan *st, const char *word,
                            size_t len) {
    AliasFrame *top = alias_top(st);
    char *clean = alias_clean_word(word, len);
    size_t clen = strlen(clean);
    int repl_first = st->repl_first;
    st->repl_first = 0;

    /* Alias eligibility: command position, a word after an
     * alias ending in a blank (check_next, whatever its
     * syntactic role), or the first word of a replacement.
     * Reserved words in command position and keywords the
     * grammar is expecting are not substituted. */
    int eligible = st->at_cmd || st->check_next || repl_first;
    if (eligible && !alias_expected_keyword(st, clean) &&
        !(st->at_cmd && lex_is_reserved(clean))) {
        int seen = 0;
        for (int i = 0; i < st->used.len; i++)
            if (strcmp(st->used.items[i], clean) == 0) seen = 1;
        const char *val = NULL;
        if (!seen && st->expansions < 64) {
            val = alias_get(clean);
            if (!val && !shell_option_get(OPT_POSIX))
                val = crush_abbr_get(clean);
        }
        if (val) {
            char *value = xstrdup(val);
            sv_push_dup(&st->used, clean);
            st->expansions++;
            size_t vlen = strlen(value);
            int trailing_blank = vlen > 0 &&
                (value[vlen - 1] == ' ' || value[vlen - 1] == '\t');
            /* Scan the replacement in the same state: it
             * occupies this word's syntactic position, and
             * whatever it ends with (operator, keyword,
             * redirection, blank) governs the next word. */
            st->check_next = 0;
            st->repl_first = 1;
            alias_scan_text(st, value);
            st->repl_first = 0;
            /* Pop this alias from the expanding stack. */
            if (st->used.len > 0) {
                free(st->used.items[--st->used.len]);
                st->used.items[st->used.len] = NULL;
            }
            free(value);
            free(clean);
            st->check_next = trailing_blank;
            return;
        }
    }

    if (st->after_redir) {
        alias_copy_word(st, word, len);
        if (st->redir_heredoc) {
            char *delim = alias_unquote_delim(clean, clen);
            alias_queue_heredoc(st, delim, st->heredoc_strip);
            free(delim);
        }
        st->after_redir = 0;
        st->redir_heredoc = 0;
        st->check_next = 0;
        free(clean);
        return; /* at_cmd preserved: >log ll still expands */
    }
    if (top) {
        switch (*top) {
        case FR_CASE_SUBJECT:
            alias_copy_word(st, word, len);
            *top = FR_CASE_IN;
            st->at_cmd = 0;
            st->check_next = 0;
            free(clean);
            return;
        case FR_CASE_IN:
            alias_copy_word(st, word, len);
            *top = FR_CASE_PATTERN;
            st->at_cmd = 0;
            st->check_next = 0;
            free(clean);
            return;
        case FR_CASE_PATTERN:
            alias_copy_word(st, word, len);
            st->at_cmd = 0;
            if (word_is(clean, clen, "esac")) {
                alias_pop(st);
                st->at_cmd = 0;
            }
            st->check_next = 0;
            free(clean);
            return;
        case FR_FOR_VAR:
            alias_copy_word(st, word, len);
            *top = FR_FOR_AFTER_VAR;
            st->at_cmd = 0;
            st->check_next = 0;
            free(clean);
            return;
        case FR_FOR_AFTER_VAR:
            alias_copy_word(st, word, len);
            st->at_cmd = 0;
            if (word_is(clean, clen, "in")) {
                *top = FR_FOR_LIST;
            } else if (word_is(clean, clen, "do")) {
                alias_pop(st);
                st->at_cmd = 1;
            }
            st->check_next = 0;
            free(clean);
            return;
        case FR_FOR_LIST:
            alias_copy_word(st, word, len);
            st->at_cmd = 0;
            st->check_next = 0;
            free(clean);
            return;
        case FR_FOR_DO:
            alias_copy_word(st, word, len);
            st->at_cmd = 0;
            if (word_is(clean, clen, "do")) {
                alias_pop(st);
                st->at_cmd = 1;
            }
            st->check_next = 0;
            free(clean);
            return;
        case FR_FUNC_NAME:
            alias_copy_word(st, word, len);
            *top = FR_FUNC_AFTER_NAME;
            st->at_cmd = 0;
            st->check_next = 0;
            free(clean);
            return;
        case FR_FUNC_AFTER_NAME:
            alias_pop(st);
            st->at_cmd = 1;
            break;
        case FR_CASE_BODY:
            break; /* normal command scanning */
        }
    }
    if (st->at_cmd && alias_is_assignment(clean, clen)) {
        alias_copy_word(st, word, len);
        st->check_next = 0;
        free(clean);
        return; /* still expecting the command word */
    }
    if (st->at_cmd && lex_is_reserved(clean)) {
        alias_copy_word(st, word, len);
        st->check_next = 0;
        if (word_is(clean, clen, "case")) {
            alias_push(st, FR_CASE_SUBJECT);
            st->at_cmd = 0;
        } else if (word_is(clean, clen, "for")) {
            alias_push(st, FR_FOR_VAR);
            st->at_cmd = 0;
        } else if (word_is(clean, clen, "function")) {
            alias_push(st, FR_FUNC_NAME);
            st->at_cmd = 0;
        } else if (word_is(clean, clen, "esac")) {
            if (top && *top == FR_CASE_BODY) alias_pop(st);
            st->at_cmd = 0;
        } else if (word_is(clean, clen, "fi") ||
                   word_is(clean, clen, "done") ||
                   word_is(clean, clen, "}") ||
                   word_is(clean, clen, "in")) {
            st->at_cmd = 0;
        } else {
            /* if elif while until then do else { ! */
            st->at_cmd = 1;
        }
        free(clean);
        return;
    }
    if (st->at_cmd || st->check_next || repl_first) {
        int prefix = strcmp(clean, "sudo") == 0 ||
                     strcmp(clean, "command") == 0 ||
                     strcmp(clean, "env") == 0 ||
                     strcmp(clean, "exec") == 0 ||
                     strcmp(clean, "time") == 0;
        alias_copy_word(st, word, len);
        if (st->at_cmd)
            st->at_cmd = 0;
        st->check_next = prefix;
        free(clean);
        return;
    }
    alias_copy_word(st, word, len);
    st->at_cmd = 0;
    st->check_next = 0;
    free(clean);
}

static void alias_separator(AliasScan *st) {
    st->at_cmd = 1;
    st->after_redir = 0;
    st->check_next = 0;
    st->repl_first = 0;
}

static void alias_scan_text(AliasScan *st, const char *s) {
    const char *p = s;
    while (*p) {
        char c = *p;
        AliasFrame *top = alias_top(st);
        if (c == ' ' || c == '\t' || c == '\r') {
            sb_putc(&st->out, c);
            p++;
            continue;
        }
        if (c == '\\' && p[1] == '\n') {
            p += 2; /* line continuation between tokens */
            continue;
        }
        if (c == '#') {
            st->repl_first = 0;
            /* Comment to end of line (only at a word boundary,
             * which is where this scanner always is). */
            while (*p && *p != '\n') sb_putc(&st->out, *p++);
            continue;
        }
        if (c == '\n') {
            sb_putc(&st->out, c);
            p++;
            st->repl_first = 0;
            if (st->hd_len > 0)
                p = alias_copy_heredoc_bodies(st, p);
            if (top && (*top == FR_FOR_LIST ||
                        *top == FR_FOR_AFTER_VAR)) {
                *top = FR_FOR_DO;
                st->at_cmd = 0;
                st->check_next = 0;
            } else if (top && *top != FR_CASE_BODY) {
                st->at_cmd = 0;
                st->check_next = 0;
            } else {
                alias_separator(st);
            }
            continue;
        }
        if (c == ';') {
            st->repl_first = 0;
            if (p[1] == ';' && p[2] == '&') {
                sb_putn(&st->out, p, 3);
                p += 3;
                if (top && *top == FR_CASE_BODY) {
                    *top = FR_CASE_PATTERN;
                    st->at_cmd = 0;
                    st->check_next = 0;
                } else {
                    alias_separator(st);
                }
            } else if (p[1] == ';' || p[1] == '&') {
                sb_putn(&st->out, p, 2);
                p += 2;
                if (top && *top == FR_CASE_BODY) {
                    if (p[-1] == ';')
                        *top = FR_CASE_PATTERN;
                    /* ;& falls through: still in the body */
                    st->at_cmd = p[-1] == '&';
                    st->check_next = 0;
                } else {
                    alias_separator(st);
                }
            } else {
                sb_putc(&st->out, c);
                p++;
                if (top && (*top == FR_FOR_LIST ||
                            *top == FR_FOR_AFTER_VAR)) {
                    *top = FR_FOR_DO;
                    st->at_cmd = 0;
                    st->check_next = 0;
                } else if (top && *top == FR_CASE_PATTERN) {
                    st->at_cmd = 0;
                } else {
                    alias_separator(st);
                }
            }
            continue;
        }
        if (c == '&' && p[1] != '>') {
            st->repl_first = 0;
            int n = p[1] == '&' ? 2 : 1;
            sb_putn(&st->out, p, (size_t)n);
            p += n;
            alias_separator(st);
            continue;
        }
        if (c == '|') {
            st->repl_first = 0;
            int n = p[1] == '|' ? 2 : 1;
            sb_putn(&st->out, p, (size_t)n);
            p += n;
            if (n == 1 && top && *top == FR_CASE_PATTERN) {
                st->at_cmd = 0; /* pattern separator */
            } else {
                alias_separator(st);
            }
            continue;
        }
        if (c == '(') {
            st->repl_first = 0;
            sb_putc(&st->out, c);
            p++;
            if (top && *top == FR_CASE_PATTERN) {
                st->at_cmd = 0;
            } else if (top && *top == FR_FUNC_AFTER_NAME) {
                st->at_cmd = 0; /* the () of a definition */
            } else {
                alias_separator(st); /* subshell */
            }
            continue;
        }
        if (c == ')') {
            st->repl_first = 0;
            sb_putc(&st->out, c);
            p++;
            if (top && *top == FR_CASE_PATTERN) {
                *top = FR_CASE_BODY;
                alias_separator(st);
            } else if (top && *top == FR_FUNC_AFTER_NAME) {
                alias_pop(st);
                alias_separator(st); /* body follows */
            } else {
                st->at_cmd = 0;
                st->check_next = 0;
            }
            continue;
        }
        int needs = 0, heredoc = 0, strip = 0;
        int redir_len = alias_redir_op(p, &needs, &heredoc, &strip);
        if (redir_len > 0) {
            st->repl_first = 0;
            sb_putn(&st->out, p, (size_t)redir_len);
            p += redir_len;
            st->after_redir = needs;
            st->redir_heredoc = heredoc;
            st->heredoc_strip = strip;
            continue;
        }
        int in_pattern = top && *top == FR_CASE_PATTERN;
        const char *end = alias_word_end(p, in_pattern);
        if (end == p) {
            sb_putc(&st->out, *p);
            p++;
            continue;
        }
        /* Function definition name() in command position: the
         * name is not an alias and the body follows the (). */
        int name_is_alias = 0;
        if (st->at_cmd && !st->after_redir) {
            char *nm = alias_clean_word(p, (size_t)(end - p));
            name_is_alias = alias_get(nm) != NULL;
            free(nm);
        }
        if (st->at_cmd && !st->after_redir && !name_is_alias &&
            lex_is_name(p, (size_t)(end - p))) {
            const char *q = end;
            while (*q == ' ' || *q == '\t') q++;
            if (q[0] == '(') {
                const char *r = q + 1;
                while (*r == ' ' || *r == '\t') r++;
                if (*r == ')') {
                    sb_putn(&st->out, p, (size_t)(r + 1 - p));
                    p = r + 1;
                    alias_separator(st);
                    continue;
                }
            }
        }
        alias_scan_word(st, p, (size_t)(end - p));
        p = end;
    }
}

int lex_program_incomplete(const char *source) {
    /* A trailing backslash-newline joins the next physical
     * line: not complete yet, even though alias expansion
     * removes the continuation and the rest parses. */
    size_t slen = strlen(source);
    if (slen >= 2 && source[slen - 1] == '\n') {
        size_t bs = 0;
        while (bs + 1 < slen && source[slen - 2 - bs] == '\\')
            bs++;
        if (bs % 2 == 1)
            return 1;
    }
    char *expanded = alias_expand_line(source);
    /* A trailing odd run of backslashes is a line
     * continuation whose newline the script reader has not
     * joined yet: the logical line is not finished, even if
     * what precedes it parses as a complete command
     * (`func \` then `( )` is one definition). */
    size_t len = strlen(expanded);
    if (len > 0 && expanded[len - 1] == '\n')
        len--; /* continuation may come from an alias value */
    size_t trailing = 0;
    while (trailing < len && expanded[len - 1 - trailing] == '\\')
        trailing++;
    int incomplete = (trailing % 2 == 1) ||
                     lex_line_incomplete(expanded);
    free(expanded);
    return incomplete;
}

char *alias_expand_line(const char *line) {
    AliasScan st = {0};
    st.at_cmd = 1;
    alias_scan_text(&st, line);
    sv_free(&st.used);
    for (int i = 0; i < st.hd_len; i++) free(st.hd_delims[i]);
    free(st.hd_delims);
    free(st.hd_strip);
    return sb_steal(&st.out);
}
