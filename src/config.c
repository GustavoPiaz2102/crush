/**
 * @file config.c
 * @brief config.json + startup.crush loading (see config.h).
 *
 * startup.crush is the canonical startup script: it is created
 * from a commented template on the first interactive start, and a
 * legacy config.crush is migrated (copied) into it when
 * startup.crush is absent. When both files exist independently,
 * config.crush runs first and startup.crush second (later wins);
 * a startup.crush that is the migrated copy of config.crush runs
 * alone, so migrated content never executes twice.
 *
 * The JSON reader is deliberately a tolerant flat-key extractor, not a
 * full parser: grouping objects are organisation only, each key is
 * looked up by name at any nesting level and the first occurrence
 * wins (documented in docs/CUSTOMIZATION.md). Unknown keys are
 * ignored; a file that is not a JSON object at all warns once and
 * leaves the defaults in place.
 *
 * config_load() always starts from config_defaults(), so a reload
 * (`crush reload`, which only calls config_load()) truly resets:
 * deleting a key from config.json undoes its previous value.
 *
 * The theme catalogue (crush_themes()) and the colour-spec
 * translator (config_color_escape()) also live here, as the single
 * source shared by the prompt builder and the configurator.
 */
#include "crush.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

Config g_cfg;

/* ------------------------------------------------------------------ */
/* Themes: built-in colour sets (docs/CUSTOMIZATION.md)                */
/* ------------------------------------------------------------------ */

/* Colour order: cwd, git, ok, error, user, host, time. */
static const CrushTheme themes[] = {
    { "default", { "cyan",    "magenta", "green",   "red",
                   "blue",    "white",   "yellow" } },
    { "dracula", { "#bd93f9", "#ff79c6", "#50fa7b", "#ff5555",
                   "#8be9fd", "#6272a4", "#f1fa8c" } },
    { "nord",    { "#88c0d0", "#b48ead", "#a3be8c", "#bf616a",
                   "#81a1c1", "#4c566a", "#ebcb8b" } },
    { "gruvbox", { "#83a598", "#d3869b", "#b8bb26", "#fb4934",
                   "#fabd2f", "#928374", "#fe8019" } },
    { "mono",    { "none",    "none",    "none",    "red",
                   "none",    "none",    "none" } },
    { "paper",   { "#1d4ed8", "#be185d", "#15803d", "#b91c1c",
                   "#0e7490", "#6b7280", "#b45309" } },
    { "okabe",   { "#0072b2", "#cc79a7", "#009e73", "#d55e00",
                   "#56b4e9", "#999999", "#e69f00" } },
};

int config_no_config_env(void)
{
    const char *v = getenv("CRUSH_NO_CONFIG");
    return v && *v && strcmp(v, "0") != 0;
}

static int config_disabled(void)
{
    /* Invoked as sh: no crush config at all. */
    return g_invoked_as_sh || config_no_config_env();
}

const CrushTheme *crush_themes(int *count)
{
    if (count)
        *count = (int)(sizeof(themes) / sizeof(themes[0]));
    return themes;
}

static void set_owned(char **dst, const char *val)
{
    free(*dst);
    *dst = xstrdup(val ? val : "");
}

/** The Config colour fields, in theme order. */
static char ***color_fields(void)
{
    static char **fields[7];
    fields[0] = &g_cfg.color_cwd;
    fields[1] = &g_cfg.color_git;
    fields[2] = &g_cfg.color_ok;
    fields[3] = &g_cfg.color_err;
    fields[4] = &g_cfg.color_user;
    fields[5] = &g_cfg.color_host;
    fields[6] = &g_cfg.color_time;
    return fields;
}

/** Apply a theme's colours; unknown name warns and applies default. */
static void apply_theme(const char *name)
{
    int nthemes = 0;
    const CrushTheme *all = crush_themes(&nthemes);
    const CrushTheme *t = &all[0];
    int found = 0;
    for (int i = 0; i < nthemes; i++) {
        if (strcmp(all[i].name, name) == 0) {
            t = &all[i];
            found = 1;
            break;
        }
    }
    if (!found)
        fprintf(stderr, "crush: unknown theme '%s', using default\n", name);
    char ***fields = color_fields();
    for (int i = 0; i < 7; i++)
        set_owned(fields[i], t->colors[i]);
    set_owned(&g_cfg.theme, t->name);
}

/* ------------------------------------------------------------------ */
/* Colour specs -> ANSI escapes                                        */
/* ------------------------------------------------------------------ */

static const char *const basic_names[] = {
    "black", "red", "green", "yellow", "blue", "magenta", "cyan", "white"
};

int config_colors_enabled(void)
{
    /* NO_COLOR: presence disables colour, whatever the value. */
    if (getenv("NO_COLOR") != NULL)
        return 0;
    const char *term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0)
        return 0;
    return 1;
}

void config_color_escape(const char *name, char *buf, size_t bufsz)
{
    if (bufsz > 0)
        buf[0] = '\0';
    if (!name || !*name)
        return;
    if (!config_colors_enabled())
        return;

    /* Work on a copy: tokens are split on spaces and '+'. */
    char spec[128];
    snprintf(spec, sizeof(spec), "%s", name);

    char params[96] = "";
    int bright_next = 0;
    for (char *tok = strtok(spec, " \t+"); tok; tok = strtok(NULL, " \t+")) {
        char piece[48] = "";
        if (strcmp(tok, "bold") == 0)
            snprintf(piece, sizeof(piece), "1");
        else if (strcmp(tok, "dim") == 0)
            snprintf(piece, sizeof(piece), "2");
        else if (strcmp(tok, "italic") == 0)
            snprintf(piece, sizeof(piece), "3");
        else if (strcmp(tok, "reverse") == 0)
            snprintf(piece, sizeof(piece), "7");
        else if (strcmp(tok, "underline") == 0)
            snprintf(piece, sizeof(piece), "4");
        else if (strcmp(tok, "bright") == 0) {
            bright_next = 1;
            continue;
        } else if (strcmp(tok, "none") == 0) {
            continue;
        } else if (strncmp(tok, "bg:", 3) == 0) {
            const char *base = tok + 3;
            int bright = 0;
            if (strncmp(base, "bright-", 7) == 0) {
                base += 7;
                bright = 1;
            }
            if (base[0] == '#' && strlen(base) == 7) {
                unsigned r, g, b;
                char tail;
                if (sscanf(base + 1, "%2x%2x%2x%c", &r, &g, &b, &tail) == 3)
                    snprintf(piece, sizeof(piece), "48;2;%u;%u;%u", r, g, b);
            } else {
                for (int i = 0; i < 8; i++)
                    if (strcmp(base, basic_names[i]) == 0) {
                        snprintf(piece, sizeof(piece), "%d",
                                 (bright ? 100 : 40) + i);
                        break;
                    }
            }
        } else if (tok[0] == '#' && strlen(tok) == 7) {
            unsigned r, g, b;
            char tail;
            if (sscanf(tok + 1, "%2x%2x%2x%c", &r, &g, &b, &tail) == 3)
                snprintf(piece, sizeof(piece), "38;2;%u;%u;%u", r, g, b);
        } else {
            const char *base = tok;
            int bright = bright_next;
            if (strncmp(tok, "bright-", 7) == 0) {
                base = tok + 7;
                bright = 1;
            }
            for (int i = 0; i < 8; i++) {
                if (strcmp(base, basic_names[i]) == 0) {
                    snprintf(piece, sizeof(piece), "%d",
                             (bright ? 90 : 30) + i);
                    break;
                }
            }
        }
        bright_next = 0;
        if (piece[0]) {
            if (params[0])
                strncat(params, ";", sizeof(params) - strlen(params) - 1);
            strncat(params, piece, sizeof(params) - strlen(params) - 1);
        }
    }
    if (params[0])
        snprintf(buf, bufsz, "\033[%sm", params);
}

/* ------------------------------------------------------------------ */
/* Defaults / teardown                                                 */
/* ------------------------------------------------------------------ */

static void free_config_strings(void)
{
    free(g_cfg.theme);
    free(g_cfg.prompt_format);
    free(g_cfg.symbol);
    free(g_cfg.color_cwd);
    free(g_cfg.color_git);
    free(g_cfg.color_ok);
    free(g_cfg.color_err);
    free(g_cfg.color_user);
    free(g_cfg.color_host);
    free(g_cfg.color_time);
    free(g_cfg.color_ghost);
    free(g_cfg.history_file);
    free(g_cfg.distro);
    free(g_cfg.font_family);
    free(g_cfg.listing_color_dir);
    free(g_cfg.listing_color_exec);
    free(g_cfg.listing_color_link);
    free(g_cfg.listing_color_broken);
    free(g_cfg.listing_color_code);
    free(g_cfg.listing_color_image);
    free(g_cfg.listing_color_archive);
    free(g_cfg.listing_color_doc);
    /* The g_cfg fields are zeroed by the memset in both callers
     * (config_defaults() and config_free()). */
}

void config_defaults(void)
{
    free_config_strings(); /* safe on zeroed/first call: free(NULL) */
    memset(&g_cfg, 0, sizeof(g_cfg));

    /* {status} in the format: the arrow appears exactly once. */
    g_cfg.prompt_format = xstrdup("{cwd} {git} {status}");
    g_cfg.show_exit_code = 1;
    g_cfg.show_git = 1;
    g_cfg.duration_over_ms = 2000;
    g_cfg.history_file = NULL; /* default path, see history.c */
    g_cfg.history_max = 5000;
    g_cfg.history_ignore_dups = 1;
    g_cfg.report_deaths = 1;
    g_cfg.completion = 1;
    g_cfg.case_insensitive_completion = 1;
    g_cfg.autosuggestions = 1;
    g_cfg.syntax_highlighting = 1;
    g_cfg.listing_icons = CRUSH_ICONS_AUTO;
    g_cfg.listing_colors = 1;
    g_cfg.trace = 0;
    g_cfg.listing_icons_ascii = 0;
    g_cfg.builtin_ls = 1;
    g_cfg.dirs_first = 1;
    g_cfg.navigation_z = 1;
    g_cfg.export_ls_colors = 1;
    g_cfg.listing_color_dir = xstrdup("");
    g_cfg.listing_color_exec = xstrdup("");
    g_cfg.listing_color_link = xstrdup("");
    g_cfg.listing_color_broken = xstrdup("");
    g_cfg.listing_color_code = xstrdup("");
    g_cfg.listing_color_image = xstrdup("");
    g_cfg.listing_color_archive = xstrdup("");
    g_cfg.listing_color_doc = xstrdup("");
    g_cfg.distro = xstrdup("auto");
    g_cfg.font_family = xstrdup("");
    g_cfg.terminal_integration = 1;
    g_cfg.terminal_title = 1;
    g_cfg.greeting_enabled = 0;
    set_owned(&g_cfg.color_ghost, "bright-black");

    set_owned(&g_cfg.symbol, "❯");
    apply_theme("default"); /* fills every colour + g_cfg.theme */
}

void config_free(void)
{
    free_config_strings();
    memset(&g_cfg, 0, sizeof(g_cfg));
}

char *config_dir(void)
{
    const char *override = getenv("CRUSH_CONFIG_DIR");
    if (override && *override)
        return xstrdup(override);
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        return path_join(xdg, "crush");
    const char *home = home_dir();
    if (home) {
        char *dot = path_join(home, ".config");
        char *dir = path_join(dot, "crush");
        free(dot);
        return dir;
    }
    return xstrdup(".config/crush");
}

/* ------------------------------------------------------------------ */
/* Minimal flat-key JSON extraction                                    */
/* ------------------------------------------------------------------ */

/**
 * Find `"key" :` and return a pointer to the value, or NULL.
 * The scan is string-aware: it walks JSON string literals one by
 * one, so a key name appearing inside a string value (e.g. a prompt
 * format containing the text "theme":) never false-matches, and
 * only a string immediately followed by ':' counts as a key. The
 * first occurrence wins, at any nesting level (see the file brief).
 */
static const char *json_value(const char *json, const char *key)
{
    size_t keylen = strlen(key);
    const char *p = json;
    while (*p) {
        if (*p != '"') {
            p++;
            continue;
        }
        const char *str_start = p + 1;
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1])
                p++;
            p++;
        }
        if (!*p)
            return NULL; /* unterminated string: nothing more to find */
        size_t slen = (size_t)(p - str_start);
        p++; /* past the closing quote */
        if (slen != keylen || strncmp(str_start, key, keylen) != 0)
            continue;
        const char *q = p;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        if (*q != ':')
            continue;
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        return q;
    }
    return NULL;
}

static void sb_put_utf8(StrBuf *b, unsigned cp)
{
    if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
        cp = 0xFFFD; /* NUL / lone surrogate: replacement char */
    if (cp < 0x80) {
        sb_putc(b, (char)cp);
    } else if (cp < 0x800) {
        sb_putc(b, (char)(0xC0 | (cp >> 6)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_putc(b, (char)(0xE0 | (cp >> 12)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(b, (char)(0xF0 | (cp >> 18)));
        sb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

static int hex4(const char *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        if (!c)
            return 0; /* truncated \u escape at end of input */
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

/** String value for key (unescaped), or NULL if absent/not a string. */
static char *json_string(const char *json, const char *key)
{
    const char *p = json_value(json, key);
    if (!p || *p != '"')
        return NULL;
    p++;
    StrBuf b = {0};
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': sb_putc(&b, '\n'); p++; break;
            case 't': sb_putc(&b, '\t'); p++; break;
            case 'r': sb_putc(&b, '\r'); p++; break;
            case 'b': sb_putc(&b, '\b'); p++; break;
            case 'f': sb_putc(&b, '\f'); p++; break;
            case 'u': {
                unsigned cp;
                if (hex4(p + 1, &cp)) {
                    p += 5;
                    /* Combine a surrogate pair when present. */
                    if (cp >= 0xD800 && cp <= 0xDBFF &&
                        p[0] == '\\' && p[1] == 'u') {
                        unsigned lo;
                        if (hex4(p + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            p += 6;
                        }
                    }
                    sb_put_utf8(&b, cp);
                } else {
                    sb_putc(&b, 'u');
                    p++;
                }
                break;
            }
            default: sb_putc(&b, *p); p++; break; /* \" \\ \/ ... */
            }
        } else {
            sb_putc(&b, *p);
            p++;
        }
    }
    if (*p != '"') { /* unterminated string: treat as absent */
        sb_free(&b);
        return NULL;
    }
    return sb_steal(&b);
}

static int json_bool(const char *json, const char *key, int fallback)
{
    const char *p = json_value(json, key);
    if (!p)
        return fallback;
    /* The literal must end at a JSON delimiter: "truex" is a
     * malformed value, not true. */
    if (strncmp(p, "true", 4) == 0 &&
        strchr(" \t\n\r,}]", p[4]) != NULL)
        return 1;
    if (strncmp(p, "false", 5) == 0 &&
        strchr(" \t\n\r,}]", p[5]) != NULL)
        return 0;
    return fallback;
}

/* Scoped lookup for the dotted acceptance keys whose leaf name is
 * not unique in the flat file (listing.enabled vs
 * completion.enabled, navigation.z, icons.mode, font.name,
 * terminal.integration/title, greeting.enabled): find the named
 * object's braces (string-aware) and look the leaf up inside that
 * span only. Returns a newly allocated copy of the object span, or
 * NULL when the object is absent or not an object. */
static char *json_object_span(const char *json, const char *object)
{
    const char *p = json_value(json, object);
    if (!p || *p != '{')
        return NULL;
    int depth = 0;
    const char *q = p;
    while (*q) {
        if (*q == '"') {
            q++;
            while (*q && *q != '"') {
                if (*q == '\\' && q[1])
                    q++;
                q++;
            }
            if (!*q)
                return NULL;
        } else if (*q == '{') {
            depth++;
        } else if (*q == '}') {
            depth--;
            if (depth == 0) {
                size_t n = (size_t)(q - p) + 1;
                char *span = xmalloc(n + 1);
                memcpy(span, p, n);
                span[n] = '\0';
                return span;
            }
        }
        q++;
    }
    return NULL;
}

/** Boolean leaf inside a named object; fallback when absent. */
static int json_scoped_bool(const char *json, const char *object,
                            const char *key, int fallback)
{
    char *span = json_object_span(json, object);
    if (!span)
        return fallback;
    int v = json_bool(span, key, fallback);
    free(span);
    return v;
}

/** String leaf inside a named object; NULL when absent. */
static char *json_scoped_string(const char *json, const char *object,
                                const char *key)
{
    char *span = json_object_span(json, object);
    if (!span)
        return NULL;
    char *v = json_string(span, key);
    free(span);
    return v;
}

static int json_int(const char *json, const char *key, int fallback)
{
    const char *p = json_value(json, key);
    if (!p)
        return fallback;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p || (*end && !strchr(" \t\n\r,}]", *end)))
        return fallback; /* 1.5 / 12abc: wrong type, keep default */
    if (v > 1000000000L) v = 1000000000L;
    if (v < -1000000000L) v = -1000000000L;
    return (int)v;
}

/** Replace *dst with the JSON string for key, if present. */
static void json_apply_string(const char *json, const char *key, char **dst)
{
    char *val = json_string(json, key);
    if (val) {
        free(*dst);
        *dst = val;
    }
}

/* A config.json is a few KiB of settings. The cap keeps a hostile
 * or accidental huge file (or a FIFO, which would block fopen)
 * from stalling or bloating every shell start. */
#define CONFIG_JSON_MAX (4u * 1024u * 1024u)

static void load_json(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno != ENOENT && errno != ENOTDIR)
            fprintf(stderr, "crush: %s: %s, using defaults\n", path,
                    strerror(errno));
        return; /* no config: defaults, silently */
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "crush: %s: not a regular file, using "
                        "defaults\n", path);
        return;
    }
    if (st.st_size > (off_t)CONFIG_JSON_MAX) {
        fprintf(stderr, "crush: %s: too large, using defaults\n",
                path);
        return;
    }
    FILE *f = fopen(path, "re");
    if (!f) {
        fprintf(stderr, "crush: %s: %s, using defaults\n", path,
                strerror(errno));
        return;
    }

    StrBuf b = {0};
    char chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        sb_putn(&b, chunk, got);
        if (b.len > CONFIG_JSON_MAX)
            break; /* grew past the cap while reading */
    }
    int read_failed = ferror(f);
    fclose(f);
    if (read_failed || b.len > CONFIG_JSON_MAX) {
        fprintf(stderr, "crush: %s: cannot read, using defaults\n",
                path);
        sb_free(&b);
        return;
    }
    char *json = sb_steal(&b);

    const char *p = json;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    if (*p == '\0') { /* empty file: defaults, silently */
        free(json);
        return;
    }
    if (*p != '{') {
        fprintf(stderr, "crush: %s: invalid JSON, using defaults\n", path);
        free(json);
        return;
    }

    /* Precedence: defaults < theme < explicit colours. */
    char *theme = json_string(json, "theme");
    if (theme) {
        apply_theme(theme);
        free(theme);
    }

    json_apply_string(json, "format", &g_cfg.prompt_format);
    json_apply_string(json, "symbol", &g_cfg.symbol);
    json_apply_string(json, "cwd", &g_cfg.color_cwd);
    json_apply_string(json, "git", &g_cfg.color_git);
    json_apply_string(json, "ok", &g_cfg.color_ok);
    json_apply_string(json, "error", &g_cfg.color_err);
    json_apply_string(json, "user", &g_cfg.color_user);
    json_apply_string(json, "host", &g_cfg.color_host);
    json_apply_string(json, "time", &g_cfg.color_time);
    json_apply_string(json, "ghost", &g_cfg.color_ghost);

    g_cfg.show_exit_code = json_bool(json, "show_exit_code", g_cfg.show_exit_code);
    g_cfg.show_git = json_bool(json, "show_git", g_cfg.show_git);
    g_cfg.duration_over_ms = json_int(json, "duration_over_ms", g_cfg.duration_over_ms);
    if (g_cfg.duration_over_ms < 0)
        g_cfg.duration_over_ms = 0;
    if (g_cfg.duration_over_ms > 3600000)
        g_cfg.duration_over_ms = 3600000;

    char *hist = json_string(json, "file");
    if (hist) {
        free(g_cfg.history_file);
        g_cfg.history_file = expand_tilde(hist); /* "~/..." works */
        free(hist);
    }
    g_cfg.history_max = json_int(json, "max_entries", g_cfg.history_max);
    if (g_cfg.history_max > 1000000)
        g_cfg.history_max = 1000000; /* keep a typo from eating RAM */
    g_cfg.history_ignore_dups = json_bool(json, "ignore_dups", g_cfg.history_ignore_dups);

    g_cfg.report_deaths = json_bool(json, "report_deaths", g_cfg.report_deaths);
    /* completion.enabled, scoped so a listing.enabled elsewhere in
     * the file cannot be mistaken for it (flat "enabled" is only
     * the fallback for a bare top-level key). */
    g_cfg.completion = json_scoped_bool(json, "completion", "enabled",
                                        json_bool(json, "enabled",
                                                  g_cfg.completion));
    /* completion.case_insensitive, with the flat alias
     * case_insensitive_completion; the scoped form wins when both
     * are present, like terminal.integration above. */
    g_cfg.case_insensitive_completion = json_bool(
        json, "case_insensitive_completion",
        g_cfg.case_insensitive_completion);
    g_cfg.case_insensitive_completion = json_scoped_bool(
        json, "completion", "case_insensitive",
        g_cfg.case_insensitive_completion);
    g_cfg.autosuggestions = json_bool(json, "autosuggestions",
                                      g_cfg.autosuggestions);
    g_cfg.syntax_highlighting = json_bool(json, "syntax_highlighting",
                                          g_cfg.syntax_highlighting);
    g_cfg.listing_colors = json_bool(json, "listing_colors",
                                     g_cfg.listing_colors);
    json_apply_string(json, "color_dir", &g_cfg.listing_color_dir);
    json_apply_string(json, "color_exec", &g_cfg.listing_color_exec);
    json_apply_string(json, "color_link", &g_cfg.listing_color_link);
    json_apply_string(json, "color_broken",
                      &g_cfg.listing_color_broken);
    json_apply_string(json, "color_code", &g_cfg.listing_color_code);
    json_apply_string(json, "color_image",
                      &g_cfg.listing_color_image);
    json_apply_string(json, "color_archive",
                      &g_cfg.listing_color_archive);
    json_apply_string(json, "color_doc", &g_cfg.listing_color_doc);
    g_cfg.builtin_ls = json_bool(json, "builtin_ls",
                                         g_cfg.builtin_ls);
    g_cfg.builtin_ls = json_bool(json, "listing_enabled",
                                         g_cfg.builtin_ls);
    g_cfg.dirs_first = json_bool(json, "dirs_first",
                                         g_cfg.dirs_first);
    g_cfg.navigation_z = json_bool(json, "navigation_z",
                                   g_cfg.navigation_z);
    g_cfg.export_ls_colors = json_bool(json, "export_ls_colors",
                                       g_cfg.export_ls_colors);
    /* Dotted acceptance keys (scoped; they win over the flat
     * aliases above): listing.enabled, navigation.z. */
    g_cfg.builtin_ls = json_scoped_bool(
        json, "listing", "enabled", g_cfg.builtin_ls);
    g_cfg.navigation_z = json_scoped_bool(json, "navigation", "z",
                                          g_cfg.navigation_z);
    /* prompt.distro, font.name / font_family, terminal.*,
     * greeting.enabled: the Config fields prompt.c and the
     * configurator read (no parallel JSON readers). */
    json_apply_string(json, "distro", &g_cfg.distro);
    json_apply_string(json, "font_name", &g_cfg.font_family);
    json_apply_string(json, "font_family", &g_cfg.font_family);
    {
        char *font_name = json_scoped_string(json, "font", "name");
        if (font_name) {
            free(g_cfg.font_family);
            g_cfg.font_family = font_name;
        }
    }
    g_cfg.terminal_integration = json_bool(
        json, "terminal_integration", g_cfg.terminal_integration);
    g_cfg.terminal_integration = json_scoped_bool(
        json, "terminal", "integration", g_cfg.terminal_integration);
    g_cfg.terminal_title = json_bool(json, "terminal_title",
                                     g_cfg.terminal_title);
    g_cfg.terminal_title = json_scoped_bool(json, "terminal", "title",
                                            g_cfg.terminal_title);
    g_cfg.greeting_enabled = json_bool(json, "greeting",
                                       g_cfg.greeting_enabled);
    g_cfg.greeting_enabled = json_bool(json, "greeting_enabled",
                                       g_cfg.greeting_enabled);
    g_cfg.greeting_enabled = json_scoped_bool(
        json, "greeting", "enabled", g_cfg.greeting_enabled);
    /* icons: flat "icons": "nerd" (listing object) or the dotted
     * "icons": { "mode": "ascii" } form. */
    char *icons = json_string(json, "icons");
    if (!icons)
        icons = json_scoped_string(json, "icons", "mode");
    if (icons) {
        if (strcmp(icons, "auto") == 0)
            g_cfg.listing_icons = CRUSH_ICONS_AUTO;
        else if (strcmp(icons, "nerd") == 0)
            g_cfg.listing_icons = CRUSH_ICONS_NERD;
        else if (strcmp(icons, "unicode") == 0)
            g_cfg.listing_icons = CRUSH_ICONS_UNICODE;
        else if (strcmp(icons, "ascii") == 0) {
            g_cfg.listing_icons = CRUSH_ICONS_UNICODE;
            g_cfg.listing_icons_ascii = 1; /* ascii glyph column */
        }
        else if (strcmp(icons, "none") == 0)
            g_cfg.listing_icons = CRUSH_ICONS_NONE;
        else
            fprintf(stderr,
                    "crush: unknown icons mode '%s', using auto\n", icons);
        free(icons);
    }
    g_cfg.trace = json_bool(json, "trace", g_cfg.trace);

    free(json);
}

/* ------------------------------------------------------------------ */
/* startup.crush: template, migration, execution                       */
/* ------------------------------------------------------------------ */

char *config_startup_path(void)
{
    char *dir = config_dir();
    char *path = path_join(dir, "startup.crush");
    free(dir);
    return path;
}

char *config_legacy_startup_path(void)
{
    char *dir = config_dir();
    char *path = path_join(dir, "config.crush");
    free(dir);
    return path;
}

const char *config_startup_template(void)
{
    return
        "# startup.crush - crush startup script\n"
        "#\n"
        "# This file runs automatically when an interactive crush\n"
        "# starts, and again on `crush reload`. Put aliases,\n"
        "# exports and commands here. It is the main startup file;\n"
        "# a legacy config.crush next to it runs first, then this\n"
        "# file (later definitions win).\n"
        "#\n"
        "# Examples (uncomment to use):\n"
        "# export EDITOR=vim\n"
        "# alias ll='ls -la'\n"
        "# alias la='ls -A'\n"
        "# alias ..='cd ..'\n"
        "# alias gs='git status'\n"
        "# alias gd='git diff'\n"
        "# abbr gs 'git status'\n"
        "# set pipefail on\n";
}

/* A startup script must be a regular file: a FIFO or device at
 * that path would block the shell forever on open/read. */
static int is_regular_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

ConfigStartupState config_startup_state(void)
{
    if (config_disabled())
        return CONFIG_STARTUP_DISABLED;
    char *startup = config_startup_path();
    char *legacy = config_legacy_startup_path();
    int have_startup = access(startup, F_OK) == 0;
    int have_legacy = access(legacy, F_OK) == 0;
    free(startup);
    free(legacy);
    if (have_startup)
        return have_legacy ? CONFIG_STARTUP_LEGACY_IGNORED
                           : CONFIG_STARTUP_EXISTING;
    return have_legacy ? CONFIG_STARTUP_LEGACY_ONLY
                       : CONFIG_STARTUP_MISSING;
}

/* mkdir -p for the config directory (0755 before umask). */
static int mkdir_parents(const char *path)
{
    char *copy = xstrdup(path);
    size_t len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/')
        copy[--len] = '\0';
    for (char *p = copy + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(copy, 0755) != 0 && errno != EEXIST) {
            free(copy);
            return -1;
        }
        *p = '/';
    }
    int rc = 0;
    if (mkdir(copy, 0755) != 0 && errno != EEXIST)
        rc = -1;
    free(copy);
    return rc;
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t w = write(fd, buf, len);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += (size_t)w;
        len -= (size_t)w;
    }
    return 0;
}

int config_ensure_startup(ConfigStartupState *state_out)
{
    ConfigStartupState state = CONFIG_STARTUP_FAILED;
    int rc = -1;
    if (config_disabled()) {
        if (state_out)
            *state_out = CONFIG_STARTUP_DISABLED;
        return 0;
    }
    char *dir = config_dir();
    char *startup = path_join(dir, "startup.crush");
    char *legacy = path_join(dir, "config.crush");

    if (access(startup, F_OK) == 0) {
        if (!is_regular_file(startup)) {
            fprintf(stderr, "crush: %s: not a regular file\n",
                    startup);
            goto done; /* FAILED: never overwrite or run it */
        }
        state = access(legacy, F_OK) == 0
                    ? CONFIG_STARTUP_LEGACY_IGNORED
                    : CONFIG_STARTUP_EXISTING;
        rc = 0;
        goto done;
    }
    if (mkdir_parents(dir) != 0) {
        fprintf(stderr, "crush: cannot create %s: %s\n", dir,
                strerror(errno));
        goto done;
    }
    if (access(legacy, F_OK) == 0) {
        /* Migrate: copy config.crush verbatim behind a header,
         * through a temp file in the same directory, linked into
         * place only while startup.crush is still absent. The
         * legacy file is left untouched; the migrated copy runs
         * alone (config_run_startup()). */
        if (!is_regular_file(legacy)) {
            fprintf(stderr, "crush: %s: not a regular file, not "
                            "migrating\n", legacy);
            goto done;
        }
        FILE *in = fopen(legacy, "re");
        if (!in) {
            fprintf(stderr, "crush: cannot read %s: %s\n", legacy,
                    strerror(errno));
            goto done;
        }
        char *tmp = path_join(dir, ".startup.crush.tmpXXXXXX");
        int fd = mkstemp(tmp);
        if (fd < 0) {
            fprintf(stderr, "crush: cannot create %s: %s\n", tmp,
                    strerror(errno));
            fclose(in);
            free(tmp);
            goto done;
        }
        fchmod(fd, 0644);
        const char *header =
            "# startup.crush - migrated from config.crush by crush.\n"
            "# This is now the main startup file; config.crush is\n"
            "# kept as a backup and no longer runs.\n\n";
        int bad = write_all(fd, header, strlen(header)) != 0;
        char chunk[4096];
        size_t got;
        while (!bad && (got = fread(chunk, 1, sizeof(chunk), in)) > 0)
            bad = write_all(fd, chunk, got) != 0;
        if (ferror(in))
            bad = 1;
        fclose(in);
        if (!bad && fsync(fd) != 0)
            bad = 1;
        if (close(fd) != 0)
            bad = 1;
        if (bad) {
            fprintf(stderr, "crush: cannot write %s: %s\n", startup,
                    strerror(errno));
            unlink(tmp);
            free(tmp);
            goto done;
        }
        if (link(tmp, startup) == 0) {
            state = CONFIG_STARTUP_MIGRATED;
            rc = 0;
        } else if (errno == EEXIST) {
            state = CONFIG_STARTUP_EXISTING; /* lost a race: fine */
            rc = 0;
        } else if (access(startup, F_OK) != 0 &&
                   rename(tmp, startup) == 0) {
            state = CONFIG_STARTUP_MIGRATED;
            rc = 0;
            free(tmp);
            goto done;
        } else {
            fprintf(stderr, "crush: cannot create %s: %s\n", startup,
                    strerror(errno));
        }
        unlink(tmp);
        free(tmp);
        goto done;
    }
    /* Fresh start: commented template, never overwriting. */
    {
        int fd = open(startup, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                      0644);
        if (fd < 0) {
            if (errno == EEXIST) {
                state = CONFIG_STARTUP_EXISTING;
                rc = 0;
            } else {
                fprintf(stderr, "crush: cannot create %s: %s\n",
                        startup, strerror(errno));
            }
            goto done;
        }
        const char *tpl = config_startup_template();
        int bad = write_all(fd, tpl, strlen(tpl)) != 0;
        if (close(fd) != 0)
            bad = 1;
        if (bad) {
            fprintf(stderr, "crush: cannot write %s: %s\n", startup,
                    strerror(errno));
            unlink(startup);
            goto done;
        }
        state = CONFIG_STARTUP_CREATED;
        rc = 0;
    }
done:
    if (state_out)
        *state_out = state;
    free(dir);
    free(startup);
    free(legacy);
    return rc;
}

/* True when startup.crush begins with the migration header written
 * by config_ensure_startup(), i.e. it already contains a verbatim
 * copy of config.crush and the legacy file must not run again. */
static int startup_is_migrated_copy(const char *startup)
{
    if (!is_regular_file(startup))
        return 0;
    FILE *f = fopen(startup, "re");
    if (!f)
        return 0;
    char head[64];
    size_t n = fread(head, 1, sizeof(head) - 1, f);
    fclose(f);
    head[n] = '\0';
    return strncmp(head, "# startup.crush - migrated from config.crush",
                   44) == 0;
}

int config_run_startup(void)
{
    if (config_disabled())
        return 0;
    if (config_ensure_startup(NULL) != 0)
        return 0; /* warning already printed; shell still opens */
    char *startup = config_startup_path();
    char *legacy = config_legacy_startup_path();
    int rc = 0;
    /* Order: legacy config.crush first, then startup.crush, so the
     * newer file wins on conflicts. The one exception is a
     * migrated startup.crush, which already embeds the legacy
     * content; running both would execute it twice. */
    if (is_regular_file(legacy) && access(legacy, R_OK) == 0 &&
        is_regular_file(startup) && access(startup, R_OK) == 0 &&
        !startup_is_migrated_copy(startup))
        rc = run_script_file(legacy);
    if (is_regular_file(startup) && access(startup, R_OK) == 0)
        rc = run_script_file(startup);
    else if (access(startup, F_OK) == 0 && !is_regular_file(startup))
        fprintf(stderr, "crush: %s: not a regular file, not "
                        "running it\n", startup);
    free(legacy);
    free(startup);
    return rc;
}

/* Export a generated LS_COLORS when the user has none, so external
 * tools agree with the builtin listing. A value crush generated
 * itself may be refreshed on reload; a user's own never is. */
static char *generated_ls_colors = NULL;

/* Translate a colour spec to an LS_COLORS SGR value via the same
 * escape config_color_escape() emits; "00" for none/unknown. */
static void spec_to_sgr(const char *spec, char *buf, size_t bufsz)
{
    char esc[128];
    config_color_escape(spec, esc, sizeof(esc));
    /* esc is "\033[<params>m" or "" (none / colours disabled). */
    size_t n = strlen(esc);
    if (n >= 4 && esc[0] == '\033' && esc[1] == '[' &&
        esc[n - 1] == 'm')
        snprintf(buf, bufsz, "%.*s", (int)(n - 3), esc + 2);
    else
        snprintf(buf, bufsz, "00");
}

static void export_ls_colors(void)
{
    if (!g_cfg.export_ls_colors || !config_colors_enabled())
        return;
    const char *current = var_get("LS_COLORS");
    if (!current) current = getenv("LS_COLORS");
    if (current && !(generated_ls_colors &&
                     strcmp(current, generated_ls_colors) == 0))
        return; /* the user's own LS_COLORS wins */
    /* Per-category overrides ride along, so a delegated/external
     * ls agrees with the builtin one. */
    char di[64], ln[64], or_[64], ex[64], code[64], image[64],
        archive[64], doc[64];
    spec_to_sgr(g_cfg.listing_color_dir[0]
                    ? g_cfg.listing_color_dir : "bold blue",
                di, sizeof(di));
    spec_to_sgr(g_cfg.listing_color_link[0]
                    ? g_cfg.listing_color_link : "italic cyan",
                ln, sizeof(ln));
    spec_to_sgr(g_cfg.listing_color_broken[0]
                    ? g_cfg.listing_color_broken
                    : "bold red underline",
                or_, sizeof(or_));
    spec_to_sgr(g_cfg.listing_color_exec[0]
                    ? g_cfg.listing_color_exec : "bold green",
                ex, sizeof(ex));
    spec_to_sgr(g_cfg.listing_color_code[0]
                    ? g_cfg.listing_color_code : "yellow",
                code, sizeof(code));
    spec_to_sgr(g_cfg.listing_color_image[0]
                    ? g_cfg.listing_color_image : "magenta",
                image, sizeof(image));
    spec_to_sgr(g_cfg.listing_color_archive[0]
                    ? g_cfg.listing_color_archive : "red",
                archive, sizeof(archive));
    spec_to_sgr(g_cfg.listing_color_doc[0]
                    ? g_cfg.listing_color_doc : "white",
                doc, sizeof(doc));
    const char *pdf = g_cfg.listing_color_doc[0] ? doc : "91";
    StrBuf b = {0};
    sb_printf(&b,
        "di=%s:ln=%s:or=%s:mi=%s:ex=%s:"
        "pi=33:so=35:bd=01;33:cd=01;33:su=01;37;41:sg=01;37;41:"
        "tw=30;42:ow=34;42:st=37;44:"
        "*.tar=%s:*.gz=%s:*.bz2=%s:*.xz=%s:*.zst=%s:*.zip=%s:"
        "*.7z=%s:*.rar=%s:*.png=%s:*.jpg=%s:*.jpeg=%s:*.gif=%s:"
        "*.webp=%s:*.svg=%s:*.mp3=96:*.flac=96:*.ogg=96:*.wav=96:"
        "*.mp4=95:*.mkv=95:*.webm=95:*.mov=95:*.pdf=%s:*.md=%s:"
        "*.txt=%s:*.c=%s:*.h=%s:*.rs=%s:*.go=%s:*.py=%s:*.js=%s:"
        "*.ts=%s:*.sh=%s:*.json=32:*.toml=32:*.yaml=32:"
        "*.yml=32:*.csv=32:*.db=32:*.log=32",
        di, ln, or_, or_, ex,
        archive, archive, archive, archive, archive, archive,
        archive, archive, image, image, image, image, image, image,
        pdf, doc, doc, code, code, code, code, code, code, code,
        code);
    char *value = sb_steal(&b);
    var_export("LS_COLORS", value);
    free(generated_ls_colors);
    generated_ls_colors = value;
}

void config_load(void)
{
    /* Reset first: this is what makes `crush reload` undo deleted
     * keys instead of only overwriting changed ones. */
    config_defaults();

    if (config_disabled()) {
        g_trace = g_cfg.trace;
        return;
    }

    char *dir = config_dir();
    char *json_path = path_join(dir, "config.json");
    load_json(json_path);
    free(json_path);
    free(dir);

    /* Before startup.crush, so `set trace on` there wins. The CLI
     * --trace flag is re-applied by crush_main() after this call. */
    g_trace = g_cfg.trace;

    if (g_interactive && isatty(STDIN_FILENO) && !g_invoked_as_sh)
        export_ls_colors();

    /* startup.crush: created/migrated and run, interactive only.
     * A legacy config.crush runs before it (see
     * config_run_startup() for the migrated-copy exception). */
    if (g_interactive && isatty(STDIN_FILENO) && !g_invoked_as_sh)
        config_run_startup();
}
