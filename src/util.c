#include "crush.h"
#include <ctype.h>
#include <limits.h>
#include <pwd.h>
#include <stdint.h>
#include <stdarg.h>
#include <sys/wait.h>

/* ------------------------------------------------------------------ */
/* Checked allocation                                                  */
/* ------------------------------------------------------------------ */

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { perror("crush: malloc"); exit(1); }
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { perror("crush: realloc"); exit(1); }
    return q;
}

char *xstrdup(const char *s) {
    char *p = strdup(s ? s : "");
    if (!p) { perror("crush: strdup"); exit(1); }
    return p;
}

char *xstrndup(const char *s, size_t n) {
    char *p = strndup(s, n);
    if (!p) { perror("crush: strndup"); exit(1); }
    return p;
}

/* ------------------------------------------------------------------ */
/* StrVec                                                              */
/* ------------------------------------------------------------------ */

void sv_push(StrVec *v, char *s) {
    if (v->len + 2 > v->cap) {
        if (v->cap > INT_MAX / 2) {
            fprintf(stderr, "crush: out of memory\n");
            exit(1);
        }
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, sizeof(char *) * (size_t)v->cap);
    }
    v->items[v->len++] = s;
    v->items[v->len] = NULL;
}

void sv_push_dup(StrVec *v, const char *s) {
    sv_push(v, xstrdup(s));
}

void sv_free(StrVec *v) {
    if (!v) return;
    for (int i = 0; i < v->len; i++) free(v->items[i]);
    free(v->items);
    v->items = NULL;
    v->len = v->cap = 0;
}

/* ------------------------------------------------------------------ */
/* StrBuf                                                              */
/* ------------------------------------------------------------------ */

static void sb_reserve(StrBuf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1) {
        fprintf(stderr, "crush: out of memory\n");
        exit(1);
    }
    if (b->len + extra + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 32;
        while (b->len + extra + 1 > cap) {
            if (cap > SIZE_MAX / 2) {
                cap = b->len + extra + 1;
                break;
            }
            cap *= 2;
        }
        b->buf = xrealloc(b->buf, cap);
        b->cap = cap;
    }
    b->buf[b->len] = '\0';
}

void sb_putc(StrBuf *b, char c) {
    sb_reserve(b, 1);
    b->buf[b->len++] = c;
    b->buf[b->len] = '\0';
}

void sb_putn(StrBuf *b, const char *s, size_t n) {
    if (!s) return;
    sb_reserve(b, n);
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

void sb_puts(StrBuf *b, const char *s) {
    if (!s) return;
    sb_putn(b, s, strlen(s));
}

void sb_printf(StrBuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return; }
    sb_reserve(b, (size_t)need);
    vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)need;
}

char *sb_steal(StrBuf *b) {
    if (!b->buf) return xstrdup("");
    char *r = b->buf;
    b->buf = NULL;
    b->len = b->cap = 0;
    return r;
}

void sb_free(StrBuf *b) {
    if (!b) return;
    free(b->buf);
    b->buf = NULL;
    b->len = b->cap = 0;
}

/* ------------------------------------------------------------------ */
/* Miscellaneous helpers                                               */
/* ------------------------------------------------------------------ */

/* The one place wait statuses are decoded (util.h). Stopped children
 * are not an exit status; jobs.c maps them to 128 + stop signal. */
int decode_wait_status(int wait_status) {
    if (WIFEXITED(wait_status)) return WEXITSTATUS(wait_status);
    if (WIFSIGNALED(wait_status)) return 128 + WTERMSIG(wait_status);
    return 1;
}

int str_starts_with(const char *s, const char *prefix) {
    size_t n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

int str_prefix_case_rank(const char *s, const char *prefix) {
    int exact = 1;
    for (size_t i = 0; prefix[i]; i++) {
        if (s[i] != prefix[i]) {
            exact = 0;
            /* tolower() in the "C" locale folds ASCII only, so
             * UTF-8 bytes must match exactly; a NUL in s (the
             * candidate is shorter than the prefix) never matches
             * a non-NUL prefix byte. */
            if (tolower((unsigned char)s[i]) !=
                tolower((unsigned char)prefix[i]))
                return 0;
        }
    }
    return exact ? 2 : 1;
}

char *path_join(const char *dir, const char *name) {
    size_t dl = strlen(dir), nl = strlen(name);
    int slash = dl > 0 && dir[dl - 1] != '/';
    char *r = xmalloc(dl + (size_t)slash + nl + 1);
    memcpy(r, dir, dl);
    if (slash) r[dl++] = '/';
    memcpy(r + dl, name, nl + 1);
    return r;
}

const char *home_dir(void) {
    const char *home = getenv("HOME");
    if (home && *home) return home;
    struct passwd *pw = getpwuid(getuid());
    return pw ? pw->pw_dir : NULL;
}

/* ------------------------------------------------------------------ */
/* UTF-8 display width                                                 */
/* ------------------------------------------------------------------ */

static int codepoint_width(unsigned cp) {
    if (cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F))
        return 0; /* ZWJ, variation selectors */
    if ((cp >= 0x0300 && cp <= 0x036F) ||  /* combining diacritics */
        (cp >= 0x0483 && cp <= 0x0489) ||
        (cp >= 0x0591 && cp <= 0x05BD) ||
        (cp >= 0x0610 && cp <= 0x061A) ||
        (cp >= 0x064B && cp <= 0x065F) ||
        (cp >= 0x20D0 && cp <= 0x20F0) ||  /* combining marks */
        (cp >= 0xFE20 && cp <= 0xFE2F))
        return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) ||  /* Hangul Jamo */
        (cp >= 0x2E80 && cp <= 0x303E) ||  /* CJK radicals, ideographs */
        (cp >= 0x3041 && cp <= 0x33FF) ||  /* Hiragana..CJK compat */
        (cp >= 0x3400 && cp <= 0x4DBF) ||  /* CJK ext A */
        (cp >= 0x4E00 && cp <= 0x9FFF) ||  /* CJK unified */
        (cp >= 0xA000 && cp <= 0xA4CF) ||  /* Yi */
        (cp >= 0xAC00 && cp <= 0xD7A3) ||  /* Hangul syllables */
        (cp >= 0xF900 && cp <= 0xFAFF) ||  /* CJK compat ideographs */
        (cp >= 0xFE30 && cp <= 0xFE6F) ||  /* CJK compat forms */
        (cp >= 0xFF00 && cp <= 0xFF60) ||  /* fullwidth forms */
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1F64F) || /* emoji */
        (cp >= 0x1F900 && cp <= 0x1F9FF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))   /* CJK ext B+ */
        return 2;
    return 1;
}

int utf8_width(const char *s, size_t n) {
    int width = 0;
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            width += (c >= 0x20 && c != 0x7F) ? 1 : 0;
            i++;
            continue;
        }
        int len = (c & 0xE0) == 0xC0 ? 2
                : (c & 0xF0) == 0xE0 ? 3
                : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (len == 0 || i + (size_t)len > n) {
            width += 1; /* invalid or truncated byte */
            i++;
            continue;
        }
        unsigned cp = c & (0x7F >> len);
        int valid = 1;
        for (int k = 1; k < len; k++) {
            unsigned char cc = (unsigned char)s[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) {
                valid = 0;
                break;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!valid) {
            width += 1;
            i++;
            continue;
        }
        width += codepoint_width(cp);
        i += (size_t)len;
    }
    return width;
}
