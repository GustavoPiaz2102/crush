/**
 * @file listing.c
 * @brief Pretty directory listings: the `ls` builtin and the shared
 *        icon/colour vocabulary (see listing.h for the contract).
 *
 * One classifier and one style table serve the `ls` builtin, the
 * editor's Tab-candidate listing and the configurator preview.
 *
 * Delegation rule (the safety valve that keeps scripts working):
 * the builtin renders itself on a terminal, or when pretty output
 * is explicitly forced (--color=always / --icons=nerd|unicode|
 * always). Unknown flags, pipes/redirections without forcing,
 * CRUSH_LS=external and a disabled builtin delegate to the
 * external `ls` on $PATH with argv byte-for-byte intact, so
 * scripts and pipelines see exactly the system ls. When no
 * external ls exists, the builtin renders plainly itself (and an
 * unknown flag is a clear usage error instead of being ignored).
 */
#include "crush.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <signal.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

extern int crush_in_script; /* exec.c */

/* Per-call --icons=ascii state (the CrushIconMode enum has no
 * ASCII value, so ascii rides on UNICODE plus this flag):
 * 1 = --icons=ascii, -1 = an explicit non-ascii --icons= value
 * (which beats a configured ascii), 0 = no explicit flag.
 * listing_run() resets it on every exit path so one `ls
 * --icons=ascii` cannot leak into the completion menu. */
static int icons_ascii_requested = 0;

/* ------------------------------------------------------------------ */
/* Classification                                                      */
/* ------------------------------------------------------------------ */

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int name_has_prefix_ci(const char *name, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*name) !=
            tolower((unsigned char)*prefix))
            return 0;
        name++;
        prefix++;
    }
    return 1;
}

static int ext_in(const char *ext, const char *const *list)
{
    for (int i = 0; list[i]; i++)
        if (strcasecmp(ext, list[i]) == 0)
            return 1;
    return 0;
}

/* Well-known names beat extensions (listing.h). Returns a kind, or
 * LISTING_UNKNOWN when the name is not well-known. */
static ListingKind classify_well_known(const char *name)
{
    if (name_has_prefix_ci(name, "README") ||
        name_has_prefix_ci(name, "LICENSE") ||
        name_has_prefix_ci(name, "LICENCE") ||
        name_has_prefix_ci(name, "COPYING") ||
        name_has_prefix_ci(name, "CHANGELOG"))
        return LISTING_DOCUMENT;
    if (strcmp(name, "Makefile") == 0 || strcmp(name, "makefile") == 0 ||
        strcmp(name, "GNUmakefile") == 0 ||
        name_has_prefix_ci(name, "Dockerfile") ||
        strcmp(name, "CMakeLists.txt") == 0 ||
        strcmp(name, "justfile") == 0 ||
        strcmp(name, "meson.build") == 0)
        return LISTING_CODE;
    if (strcmp(name, ".gitignore") == 0 ||
        strcmp(name, ".gitmodules") == 0 ||
        strcmp(name, ".gitattributes") == 0 ||
        strcmp(name, ".dockerignore") == 0 ||
        strncmp(name, ".env", 4) == 0)
        return LISTING_CONFIG;
    if (strcmp(name, "package.json") == 0 ||
        strcmp(name, "Cargo.toml") == 0 ||
        strcmp(name, "go.mod") == 0 ||
        strcmp(name, "pyproject.toml") == 0)
        return LISTING_CONFIG;
    size_t len = strlen(name);
    if (len > 5 && strcasecmp(name + len - 5, ".lock") == 0)
        return LISTING_DATA;
    return LISTING_UNKNOWN;
}

static ListingKind classify_extension(const char *name)
{
    static const char *const archive[] = {
        "tar", "gz", "bz2", "xz", "zst", "7z", "zip", "rar", "lz4",
        "tgz", "iso", "img", "dmg", NULL
    };
    static const char *const image[] = {
        "png", "jpg", "jpeg", "gif", "webp", "svg", "ico", "bmp",
        "tif", "tiff", "avif", "heic", NULL
    };
    static const char *const audio[] = {
        "mp3", "flac", "ogg", "wav", "m4a", "opus", "aac", NULL
    };
    static const char *const video[] = {
        "mp4", "mkv", "webm", "mov", "avi", "m4v", NULL
    };
    static const char *const document[] = {
        "pdf", "md", "txt", "rst", "doc", "docx", "odt", "epub",
        "tex", "ppt", "pptx", "odp", "mobi", NULL
    };
    static const char *const code[] = {
        "c", "h", "cc", "cpp", "cxx", "hpp", "rs", "go", "py", "js",
        "ts", "jsx", "tsx", "java", "rb", "php", "lua", "sh", "bash",
        "zsh", "fish", "crush", "html", "htm", "css", "scss", "sql",
        "pl", "swift", "kt", "scala", "hs", "ml", "ex", "erl", "clj",
        NULL
    };
    static const char *const config[] = {
        "json", "toml", "yaml", "yml", "ini", "cfg", "conf", "env",
        "properties", "xml", "pem", "key", "gpg", NULL
    };
    static const char *const data[] = {
        "csv", "tsv", "db", "sqlite", "sqlite3", "log", "bin", "dat",
        "xls", "xlsx", "ods", "ttf", "otf", "woff", "woff2", NULL
    };
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1])
        return LISTING_UNKNOWN;
    const char *ext = dot + 1;
    if (ext_in(ext, archive)) return LISTING_ARCHIVE;
    if (ext_in(ext, image)) return LISTING_IMAGE;
    if (ext_in(ext, audio)) return LISTING_AUDIO;
    if (ext_in(ext, video)) return LISTING_VIDEO;
    if (ext_in(ext, document)) return LISTING_DOCUMENT;
    if (ext_in(ext, code)) return LISTING_CODE;
    if (ext_in(ext, config)) return LISTING_CONFIG;
    if (ext_in(ext, data)) return LISTING_DATA;
    return LISTING_UNKNOWN;
}

ListingKind listing_classify(const char *name, mode_t lmode,
                             mode_t target_mode)
{
    const char *base = base_name(name ? name : "");
    if (lmode != 0) {
        if (S_ISLNK(lmode))
            return target_mode == 0 ? LISTING_BROKEN_SYMLINK
                                    : LISTING_SYMLINK;
        if (S_ISDIR(lmode))
            return LISTING_DIRECTORY;
        if (S_ISFIFO(lmode))
            return LISTING_FIFO;
        if (S_ISSOCK(lmode))
            return LISTING_SOCKET;
        if (S_ISBLK(lmode) || S_ISCHR(lmode))
            return LISTING_DEVICE;
        if (!S_ISREG(lmode))
            return LISTING_UNKNOWN;
    }
    ListingKind known = classify_well_known(base);
    if (known != LISTING_UNKNOWN)
        return known;
    ListingKind by_ext = classify_extension(base);
    int executable = lmode != 0 && (lmode & 0111) != 0;
    if (by_ext != LISTING_UNKNOWN) {
        /* Media/archive/code claim an executable file first; a
         * plain +x document/config/data file reads as executable. */
        if (executable && by_ext != LISTING_ARCHIVE &&
            by_ext != LISTING_IMAGE && by_ext != LISTING_AUDIO &&
            by_ext != LISTING_VIDEO && by_ext != LISTING_CODE)
            return LISTING_EXECUTABLE;
        return by_ext;
    }
    if (lmode != 0 && S_ISREG(lmode))
        return executable ? LISTING_EXECUTABLE : LISTING_FILE;
    if (lmode == 0)
        return LISTING_FILE; /* name-only classification */
    return LISTING_UNKNOWN;
}

/* ------------------------------------------------------------------ */
/* Icons and colours                                                   */
/* ------------------------------------------------------------------ */

/* Is a Nerd Font installed where fontconfig would find it?
 * Filename scan of the usual font directories (depth-limited,
 * cached for the process; no fork, no fc-list on the hot path).
 * This backs the acceptance rule that a fresh user with no Nerd
 * Font sees unicode fallbacks, never tofu boxes: "auto" resolves
 * to nerd only when a Nerd Font is actually present (or the user
 * chose nerd explicitly / passed the configurator glyph test,
 * which stores the explicit choice). $CRUSH_NERD_FONT=1/0 forces
 * the answer for SSH/container setups where the terminal's font
 * lives on another machine. */
static int name_looks_like_nerd_font(const char *name)
{
    /* "JetBrainsMonoNerdFont-Regular.ttf", "MesloLGS NF",
     * "SymbolsNerdFontMono", "HackNerdFont" ... */
    for (const char *p = name; *p; p++) {
        if (strncasecmp(p, "nerd", 4) == 0)
            return 1;
        if ((p == name || p[-1] == ' ' || p[-1] == '-' ||
             p[-1] == '_') &&
            (p[0] == 'N' && p[1] == 'F') &&
            (p[2] == '\0' || p[2] == '.' || p[2] == ' ' ||
             p[2] == '-' || p[2] == '_'))
            return 1;
    }
    return 0;
}

static int scan_font_dir(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    int found = 0;
    struct dirent *ent;
    while (!found && (ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.')
            continue;
        if (name_looks_like_nerd_font(ent->d_name)) {
            found = 1;
            break;
        }
        if (depth > 0 && ent->d_type == DT_DIR) {
            char *sub = path_join(dir, ent->d_name);
            found = scan_font_dir(sub, depth - 1);
            free(sub);
        }
    }
    closedir(d);
    return found;
}

static int nerd_font_installed(void)
{
    static int cached = -1;
    if (cached >= 0)
        return cached;
    const char *force = getenv("CRUSH_NERD_FONT");
    if (force && *force) {
        cached = !(strcmp(force, "0") == 0 ||
                   strcmp(force, "false") == 0 ||
                   strcmp(force, "no") == 0);
        return cached;
    }
    cached = 0;
    const char *home = home_dir();
    const char *xdg_data = getenv("XDG_DATA_HOME");
    char *dirs[4] = { NULL, NULL, NULL, NULL };
    int n = 0;
    if (xdg_data && *xdg_data)
        dirs[n++] = path_join(xdg_data, "fonts");
    if (home) {
        char *a = path_join(home, ".local/share/fonts");
        dirs[n++] = a;
        dirs[n++] = path_join(home, ".fonts");
    }
    for (int i = 0; i < n && !cached; i++)
        cached = scan_font_dir(dirs[i], 2);
    for (int i = 0; i < n; i++)
        free(dirs[i]);
    if (!cached)
        cached = scan_font_dir("/usr/local/share/fonts", 2) ||
                 scan_font_dir("/usr/share/fonts", 2);
    return cached;
}

CrushIconMode listing_resolve_icons(CrushIconMode configured)
{
    const char *env = getenv("CRUSH_ICONS");
    if (env && *env) {
        if (strcmp(env, "nerd") == 0) return CRUSH_ICONS_NERD;
        if (strcmp(env, "unicode") == 0 || strcmp(env, "ascii") == 0)
            return CRUSH_ICONS_UNICODE;
        if (strcmp(env, "none") == 0) return CRUSH_ICONS_NONE;
        if (strcmp(env, "auto") != 0)
            return configured == CRUSH_ICONS_AUTO ? CRUSH_ICONS_NERD
                                                  : configured;
        /* "auto": fall through to the auto rule */
    } else {
        if (getenv("CRUSH_NO_ICONS") != NULL)
            return CRUSH_ICONS_NONE;
        if (configured != CRUSH_ICONS_AUTO)
            return configured;
    }
    const char *term = getenv("TERM");
    if (!term || !*term || strcmp(term, "dumb") == 0)
        return CRUSH_ICONS_NONE;
    if (strcmp(term, "linux") == 0)
        return CRUSH_ICONS_UNICODE;
    const char *locale = getenv("LC_ALL");
    if (!locale || !*locale)
        locale = getenv("LC_CTYPE");
    if (!locale || !*locale)
        locale = getenv("LANG");
    if (locale && *locale && !strcasestr(locale, "utf-8") &&
        !strcasestr(locale, "utf8"))
        return CRUSH_ICONS_NONE;
    /* Auto: nerd glyphs only with a Nerd Font actually installed;
     * otherwise the unicode set, so a fresh user never sees tofu.
     * An explicit icons.mode (or the configurator glyph test,
     * which stores one) bypasses this entirely. */
    return nerd_font_installed() ? CRUSH_ICONS_NERD
                                 : CRUSH_ICONS_UNICODE;
}

static int ascii_icons_active(CrushIconMode resolved)
{
    if (resolved != CRUSH_ICONS_UNICODE)
        return 0;
    if (icons_ascii_requested > 0)
        return 1;
    if (icons_ascii_requested < 0)
        return 0; /* explicit --icons=unicode/nerd/none wins */
    const char *env = getenv("CRUSH_ICONS");
    if (env && *env)
        return strcmp(env, "ascii") == 0;
    return g_cfg.listing_icons_ascii;
}

typedef struct {
    const char *nerd;
    const char *unicode;
    const char *ascii;
    const char *color;
} StyleRow;

/* Default palette (docs/DESIGN.md section 2.1/3.4). Nerd glyphs
 * are private-use codepoints; unicode fallbacks are one cell. */
static const StyleRow kind_styles[] = {
    [LISTING_UNKNOWN]        = { "\uf15b", "?", "?", "none" },
    [LISTING_DIRECTORY]      = { "\uf07b", "\u25b8", "/", "bold blue" },
    [LISTING_FILE]           = { "\uf15b", "\u00b7", "-", "none" },
    [LISTING_EXECUTABLE]     = { "\uf120", "\u2699", "*", "bold green" },
    [LISTING_SYMLINK]        = { "\uf0c1", "\u21aa", "@", "italic cyan" },
    [LISTING_BROKEN_SYMLINK] = { "\uf127", "\u2717", "x",
                                 "bold red underline" },
    [LISTING_FIFO]           = { "\uf0c1", "|", "|", "yellow" },
    [LISTING_SOCKET]         = { "\uf1e6", "=", "=", "magenta" },
    [LISTING_DEVICE]         = { "\uf0a0", "!", "!", "bold yellow" },
    [LISTING_ARCHIVE]        = { "\uf1c6", "\u25a9", "#", "red" },
    [LISTING_IMAGE]          = { "\uf03e", "\u25a6", "o", "magenta" },
    [LISTING_AUDIO]          = { "\uf001", "\u266a", "~", "bright-cyan" },
    [LISTING_VIDEO]          = { "\uf008", "\u25b6", ">", "bright-magenta" },
    [LISTING_DOCUMENT]       = { "\uf15c", "\u25a4", "=", "white" },
    [LISTING_CODE]           = { "\uf1c9", "\u270e", "<", "yellow" },
    [LISTING_CONFIG]         = { "\uf085", "\u25a6", "%", "dim yellow" },
    [LISTING_DATA]           = { "\uf1c0", "\u25a6", "+", "green" },
};

typedef struct {
    const char *name;       /* basename, case-sensitive unless xdg */
    const char *lower;      /* lowercase XDG alias, or NULL */
    StyleRow row;
} FolderRow;

static const FolderRow folder_styles[] = {
    { "Desktop",   "desktop",   { "\uf108", "\u25ad", "/", "bold cyan" } },
    { "Documents", "documents", { "\uf02d", "\u25a4", "/", "bold yellow" } },
    { "Downloads", "downloads", { "\uf019", "\u2193", "/", "bold green" } },
    { "Pictures",  "pictures",  { "\uf03e", "\u25a6", "/", "bold magenta" } },
    { "Music",     "music",     { "\uf001", "\u266a", "/", "bold bright-red" } },
    { "Videos",    "videos",    { "\uf008", "\u25b6", "/", "bold bright-magenta" } },
    { ".git",      NULL, { "\ue702", "\u2387", "/", "bold #f05033" } },
    { ".github",   NULL, { "\uf09b", "\u2387", "/", "bold #f05033" } },
    { ".config",   NULL, { "\ue615", "\u2699", "/", "bold bright-black" } },
    { ".ssh",      NULL, { "\uf023", "\u26bf", "/", "bold red" } },
    { ".cache",    NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { ".local",    NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { "src",       NULL, { "\uf121", "\u270e", "/", "bold bright-cyan" } },
    { "include",   NULL, { "\uf121", "\u270e", "/", "bold bright-cyan" } },
    { "docs",      NULL, { "\uf02d", "\u25a4", "/", "bold yellow" } },
    { "doc",       NULL, { "\uf02d", "\u25a4", "/", "bold yellow" } },
    { "tests",     NULL, { "\uf0c3", "\u2713", "/", "bold green" } },
    { "test",      NULL, { "\uf0c3", "\u2713", "/", "bold green" } },
    { "build",     NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { "target",    NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { "dist",      NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { "node_modules", NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { "__pycache__", NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { ".venv",     NULL, { "\uf115", "\u25b8", "/", "dim blue" } },
    { "bin",       NULL, { "\uf120", "\u2699", "/", "bold green" } },
    { "lib",       NULL, { "\uf02d", "\u25a4", "/", "bold blue" } },
    { NULL, NULL, { NULL, NULL, NULL, NULL } },
};

static const StyleRow home_row =
    { "\uf015", "\u2302", "~", "bold bright-blue" };
static const StyleRow repo_row =
    { "\ue5fb", "\u2387", "/", "bold #f05033" };
static const StyleRow readme_row =
    { "\uf02d", "\u25a4", "=", "bold white underline" };
static const StyleRow build_row =
    { "\uf0ad", "\u2699", "<", "bold magenta" };
static const StyleRow secret_row =
    { "\uf023", "\u26bf", "!", "bold red" };
static const StyleRow gitfile_row =
    { "\ue702", "\u2387", "%", "#f05033" };
static const StyleRow shell_row =
    { "\uf120", "$", "$", "bold yellow" };
static const StyleRow manifest_row =
    { "\uf085", "\u25a6", "%", "bold green" };
static const StyleRow lock_row =
    { "\uf023", "\u26bf", "!", "dim" };

static const StyleRow *style_row_for(ListingKind kind,
                                     const char *path_or_name)
{
    const char *base = path_or_name ? base_name(path_or_name) : "";
    if (kind == LISTING_DIRECTORY) {
        const char *home = home_dir();
        if (path_or_name && home && strcmp(path_or_name, home) == 0)
            return &home_row;
        for (int i = 0; folder_styles[i].name; i++)
            if (strcmp(base, folder_styles[i].name) == 0 ||
                (folder_styles[i].lower &&
                 strcmp(base, folder_styles[i].lower) == 0))
                return &folder_styles[i].row;
        /* A directory containing .git is a repository landmark.
         * One lstat probe, only for real paths. */
        if (path_or_name && strchr(path_or_name, '/')) {
            char *probe = path_join(path_or_name, ".git");
            struct stat st;
            int is_repo = lstat(probe, &st) == 0;
            free(probe);
            if (is_repo)
                return &repo_row;
        }
        return &kind_styles[LISTING_DIRECTORY];
    }
    if (name_has_prefix_ci(base, "README") ||
        name_has_prefix_ci(base, "LICENSE") ||
        name_has_prefix_ci(base, "LICENCE") ||
        name_has_prefix_ci(base, "COPYING") ||
        name_has_prefix_ci(base, "CHANGELOG"))
        return &readme_row;
    if (strcmp(base, "Makefile") == 0 || strcmp(base, "makefile") == 0 ||
        strcmp(base, "GNUmakefile") == 0 ||
        name_has_prefix_ci(base, "Dockerfile") ||
        strcmp(base, "CMakeLists.txt") == 0 ||
        strcmp(base, "justfile") == 0 ||
        strcmp(base, "meson.build") == 0)
        return &build_row;
    if (strncmp(base, ".env", 4) == 0 ||
        strncmp(base, "id_rsa", 6) == 0 ||
        strncmp(base, "id_ed25519", 10) == 0)
        return &secret_row;
    {
        const char *dot = strrchr(base, '.');
        if (dot && (strcasecmp(dot + 1, "pem") == 0 ||
                    strcasecmp(dot + 1, "key") == 0 ||
                    strcasecmp(dot + 1, "gpg") == 0))
            return &secret_row;
        if (dot && strcasecmp(dot + 1, "lock") == 0)
            return &lock_row;
        if (dot && (strcasecmp(dot + 1, "sh") == 0 ||
                    strcasecmp(dot + 1, "bash") == 0 ||
                    strcasecmp(dot + 1, "zsh") == 0 ||
                    strcasecmp(dot + 1, "fish") == 0 ||
                    strcasecmp(dot + 1, "crush") == 0))
            return &shell_row;
    }
    if (strcmp(base, ".gitignore") == 0 ||
        strcmp(base, ".gitmodules") == 0 ||
        strcmp(base, ".gitattributes") == 0)
        return &gitfile_row;
    if (strcmp(base, "package.json") == 0 ||
        strcmp(base, "Cargo.toml") == 0 ||
        strcmp(base, "go.mod") == 0 ||
        strcmp(base, "pyproject.toml") == 0)
        return &manifest_row;
    if (kind < LISTING_UNKNOWN || kind > LISTING_DATA)
        kind = LISTING_UNKNOWN;
    return &kind_styles[kind];
}

/* ------------------------------------------------------------------ */
/* LS_COLORS subset (di ln or mi ex pi so bd cd fi and *.ext)          */
/* ------------------------------------------------------------------ */

static void palette_hex(int n, char *buf, size_t bufsz)
{
    static const int basic[16][3] = {
        {0,0,0},{170,0,0},{0,170,0},{170,85,0},{0,0,170},{170,0,170},
        {0,170,170},{170,170,170},{85,85,85},{255,85,85},{85,255,85},
        {255,255,85},{85,85,255},{255,85,255},{85,255,255},{255,255,255}
    };
    int r, g, b;
    if (n < 16) {
        r = basic[n][0]; g = basic[n][1]; b = basic[n][2];
    } else if (n < 232) {
        static const int levels[6] = { 0, 95, 135, 175, 215, 255 };
        n -= 16;
        r = levels[n / 36];
        g = levels[(n / 6) % 6];
        b = levels[n % 6];
    } else {
        r = g = b = 8 + 10 * (n - 232);
    }
    snprintf(buf, bufsz, "#%02x%02x%02x", r, g, b);
}

/* Translate an SGR parameter list ("01;34", "38;5;196") into a
 * config colour spec ("bold blue", "#ff0000"). Returns 1 when the
 * value carried something usable. */
static int sgr_to_spec(const char *value, char *out, size_t outsz)
{
    static const char *const names[8] = {
        "black", "red", "green", "yellow",
        "blue", "magenta", "cyan", "white"
    };
    out[0] = '\0';
    int usable = 0;
    char *copy = xstrdup(value);
    int codes[32];
    int ncodes = 0;
    for (char *tok = strtok(copy, ";"); tok && ncodes < 32;
         tok = strtok(NULL, ";")) {
        char *end = NULL;
        long v = strtol(tok, &end, 10);
        if (end != tok && *end == '\0' && v >= 0 && v < 1000)
            codes[ncodes++] = (int)v;
    }
    free(copy);
    for (int i = 0; i < ncodes; i++) {
        int c = codes[i];
        char piece[48] = "";
        if (c == 0) {
            out[0] = '\0';
            usable = 1;
            continue;
        } else if (c == 1) snprintf(piece, sizeof(piece), "bold");
        else if (c == 2) snprintf(piece, sizeof(piece), "dim");
        else if (c == 3) snprintf(piece, sizeof(piece), "italic");
        else if (c == 4) snprintf(piece, sizeof(piece), "underline");
        else if (c == 7) snprintf(piece, sizeof(piece), "reverse");
        else if (c >= 30 && c <= 37)
            snprintf(piece, sizeof(piece), "%s", names[c - 30]);
        else if (c >= 90 && c <= 97)
            snprintf(piece, sizeof(piece), "bright-%s", names[c - 90]);
        else if (c >= 40 && c <= 47)
            snprintf(piece, sizeof(piece), "bg:%s", names[c - 40]);
        else if (c >= 100 && c <= 107)
            snprintf(piece, sizeof(piece), "bg:bright-%s",
                     names[c - 100]);
        else if ((c == 38 || c == 48) && i + 2 < ncodes &&
                 codes[i + 1] == 5) {
            char hex[16];
            palette_hex(codes[i + 2] & 0xFF, hex, sizeof(hex));
            snprintf(piece, sizeof(piece), "%s%s",
                     c == 48 ? "bg:" : "", hex);
            i += 2;
        } else if ((c == 38 || c == 48) && i + 4 < ncodes &&
                   codes[i + 1] == 2) {
            snprintf(piece, sizeof(piece), "%s#%02x%02x%02x",
                     c == 48 ? "bg:" : "", codes[i + 2] & 0xFF,
                     codes[i + 3] & 0xFF, codes[i + 4] & 0xFF);
            i += 4;
        }
        if (piece[0]) {
            usable = 1;
            if (out[0])
                strncat(out, " ", outsz - strlen(out) - 1);
            strncat(out, piece, outsz - strlen(out) - 1);
        }
    }
    if (usable && !out[0])
        snprintf(out, outsz, "none");
    return usable;
}

/* Look up LS_COLORS for this kind/name; on a hit, spec_out holds
 * the translated colour spec. */
/* Parsed $LS_COLORS, cached across entries (a listing styles
 * every name; re-copying and re-splitting the environment value
 * per file was O(files x entries)). Invalidated whenever the
 * environment value changes. */
static char *ls_colors_cached_env = NULL;
static char **ls_colors_keys = NULL;
static char **ls_colors_values = NULL;
static int ls_colors_count = 0;

static void ls_colors_refresh(const char *env)
{
    if (ls_colors_cached_env && strcmp(ls_colors_cached_env, env) == 0)
        return;
    for (int i = 0; i < ls_colors_count; i++) {
        free(ls_colors_keys[i]);
        free(ls_colors_values[i]);
    }
    free(ls_colors_keys);
    free(ls_colors_values);
    free(ls_colors_cached_env);
    ls_colors_keys = NULL;
    ls_colors_values = NULL;
    ls_colors_count = 0;
    ls_colors_cached_env = xstrdup(env);
    char *copy = xstrdup(env);
    char *save = NULL;
    int cap = 0;
    for (char *entry = strtok_r(copy, ":", &save); entry;
         entry = strtok_r(NULL, ":", &save)) {
        char *eq = strchr(entry, '=');
        if (!eq)
            continue;
        *eq = '\0';
        if (ls_colors_count == cap) {
            cap = cap ? cap * 2 : 32;
            ls_colors_keys = xrealloc(ls_colors_keys,
                                      sizeof(char *) * (size_t)cap);
            ls_colors_values = xrealloc(ls_colors_values,
                                        sizeof(char *) * (size_t)cap);
        }
        ls_colors_keys[ls_colors_count] = xstrdup(entry);
        ls_colors_values[ls_colors_count] = xstrdup(eq + 1);
        ls_colors_count++;
    }
    free(copy);
}

static int ls_colors_spec(ListingKind kind, const char *base,
                          char *spec_out, size_t spec_sz)
{
    const char *env = getenv("LS_COLORS");
    if (!env || !*env)
        return 0;
    const char *key = NULL;
    switch (kind) {
    case LISTING_DIRECTORY: key = "di"; break;
    case LISTING_SYMLINK: key = "ln"; break;
    case LISTING_BROKEN_SYMLINK: key = "or"; break;
    case LISTING_EXECUTABLE: key = "ex"; break;
    case LISTING_FIFO: key = "pi"; break;
    case LISTING_SOCKET: key = "so"; break;
    case LISTING_DEVICE: key = "bd"; break;
    case LISTING_FILE: key = "fi"; break;
    default: break;
    }
    const char *dot = base ? strrchr(base, '.') : NULL;
    ls_colors_refresh(env);
    /* Two passes: *.ext beats the type key, as in GNU ls. Within a
     * pass the last matching entry wins, as before. */
    int found = 0;
    for (int pass = 0; pass < 2 && !found; pass++) {
        for (int i = 0; i < ls_colors_count; i++) {
            const char *entry = ls_colors_keys[i];
            const char *value = ls_colors_values[i];
            int match = 0;
            if (pass == 0) {
                if (dot && entry[0] == '*' && entry[1] == '.' &&
                    strcasecmp(entry + 2, dot + 1) == 0)
                    match = 1;
            } else if (key && strcmp(entry, key) == 0) {
                match = 1;
            } else if (kind == LISTING_BROKEN_SYMLINK &&
                       strcmp(entry, "mi") == 0) {
                match = 1;
            } else if (kind == LISTING_DEVICE &&
                       strcmp(entry, "cd") == 0) {
                match = 1;
            }
            if (match && strcmp(value, "target") != 0 &&
                sgr_to_spec(value, spec_out, spec_sz))
                found = 1;
        }
    }
    return found;
}

const ListingStyle *listing_style(ListingKind kind,
                                  const char *path_or_name,
                                  CrushIconMode icons)
{
    /* Ring of result slots: callers may hold a few styles at once
     * (e.g. a preview row) without them overwriting each other. */
    static ListingStyle slots[8];
    static char colors[8][160];
    static int next_slot = 0;
    int slot = next_slot;
    next_slot = (next_slot + 1) % 8;

    CrushIconMode resolved = icons == CRUSH_ICONS_AUTO
                                 ? listing_resolve_icons(icons)
                                 : icons;
    const StyleRow *row = style_row_for(kind, path_or_name);
    const char *icon = "";
    if (resolved == CRUSH_ICONS_NERD)
        icon = row->nerd;
    else if (resolved == CRUSH_ICONS_UNICODE)
        icon = ascii_icons_active(resolved) ? row->ascii : row->unicode;

    const char *base = path_or_name ? base_name(path_or_name) : "";
    char spec[160];
    const char *color = row->color;
    /* Per-category config overrides (color_dir & friends, set in
     * the configurator or by hand) win over $LS_COLORS -- including
     * the LS_COLORS crush generated itself -- and over the
     * well-known-name rows, exactly as the configurator preview
     * shows them. */
    const char *override = NULL;
    switch (kind) {
    case LISTING_DIRECTORY: override = g_cfg.listing_color_dir; break;
    case LISTING_EXECUTABLE: override = g_cfg.listing_color_exec; break;
    case LISTING_SYMLINK: override = g_cfg.listing_color_link; break;
    case LISTING_BROKEN_SYMLINK:
        override = g_cfg.listing_color_broken;
        break;
    case LISTING_CODE: override = g_cfg.listing_color_code; break;
    case LISTING_IMAGE: override = g_cfg.listing_color_image; break;
    case LISTING_ARCHIVE: override = g_cfg.listing_color_archive; break;
    case LISTING_DOCUMENT: override = g_cfg.listing_color_doc; break;
    default: break;
    }
    if (override && *override) {
        color = override;
    } else if (ls_colors_spec(kind, base, spec, sizeof(spec))) {
        snprintf(colors[slot], sizeof(colors[slot]), "%s", spec);
        color = colors[slot];
    } else if (g_cfg.theme && strcmp(g_cfg.theme, "mono") == 0 &&
               kind != LISTING_BROKEN_SYMLINK) {
        /* Mono keeps weight/style only (broken links stay red). */
        color = kind == LISTING_DIRECTORY || kind == LISTING_EXECUTABLE
                    ? "bold"
                : kind == LISTING_SYMLINK ? "italic"
                                          : "none";
    }
    slots[slot].icon = icon;
    slots[slot].color = color;
    slots[slot].icon_width = icon[0] ? utf8_width(icon, strlen(icon)) : 0;
    return &slots[slot];
}

/* ------------------------------------------------------------------ */
/* Formatting one name                                                 */
/* ------------------------------------------------------------------ */

static int is_landmark_dot(const char *name)
{
    return strcmp(name, ".config") == 0 || strcmp(name, ".git") == 0 ||
           strcmp(name, ".ssh") == 0 || strcmp(name, ".local") == 0;
}

char *listing_format_name(const char *name, const char *path,
                          ListingKind kind, CrushIconMode icons,
                          int use_color, int indicator,
                          int *display_width)
{
    const ListingStyle *style =
        listing_style(kind, path ? path : name, icons);
    int pretty = use_color || style->icon[0] != '\0';

    /* Sanitise control bytes in the pretty form: a filename is
     * hostile input and must not inject escapes into the terminal.
     * The plain form prints the name raw, byte for byte. */
    StrBuf shown = {0};
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        sb_putc(&shown, pretty && (*p < 0x20 || *p == 0x7F)
                            ? '?'
                            : (char)*p);
    char *shown_name = sb_steal(&shown);

    StrBuf b = {0};
    char esc[64] = "";
    if (use_color) {
        char spec[192];
        int hidden = name[0] == '.' && name[1] && !is_landmark_dot(name);
        snprintf(spec, sizeof(spec), "%s%s", style->color,
                 hidden ? " dim" : "");
        config_color_escape(spec, esc, sizeof(esc));
    }
    if (esc[0])
        sb_puts(&b, esc);
    if (style->icon[0]) {
        sb_puts(&b, style->icon);
        sb_putc(&b, ' ');
    }
    sb_puts(&b, shown_name);
    if (indicator)
        sb_putc(&b, (char)indicator);
    if (esc[0])
        sb_puts(&b, "\033[0m");
    if (display_width)
        *display_width = style->icon_width +
                         (style->icon[0] ? 1 : 0) +
                         utf8_width(shown_name, strlen(shown_name)) +
                         (indicator ? 1 : 0);
    free(shown_name);
    return sb_steal(&b);
}

char *listing_format_candidate(const char *candidate,
                               const char *display,
                               CompletionKind kind,
                               CrushIconMode icons, int use_color,
                               int *display_width)
{
    const char *shown = display ? display : candidate;
    /* Fixed rows for non-path candidates. */
    static const StyleRow builtin_row =
        { "\uf120", "\u2699", "*", "bold cyan" };
    static const StyleRow command_row =
        { "\uf120", "\u25b6", "*", "green" };
    static const StyleRow alias_row =
        { "\uf0c1", "\u21aa", "@", "italic cyan" };
    static const StyleRow subcommand_row =
        { "\uf085", "\u25a6", "%", "bold magenta" };
    static const StyleRow variable_row =
        { "\uf155", "$", "$", "yellow" };
    static const StyleRow job_row =
        { "\uf111", "\u25cf", "o", "magenta" };
    static const StyleRow keyword_row =
        { "\uf121", "\u25c6", "#", "bold blue" };
    const StyleRow *fixed = NULL;
    switch (kind) {
    case COMPLETION_BUILTIN: fixed = &builtin_row; break;
    case COMPLETION_COMMAND: fixed = &command_row; break;
    case COMPLETION_ALIAS: fixed = &alias_row; break;
    case COMPLETION_SUBCOMMAND: fixed = &subcommand_row; break;
    case COMPLETION_VARIABLE: fixed = &variable_row; break;
    case COMPLETION_JOB: fixed = &job_row; break;
    case COMPLETION_KEYWORD: fixed = &keyword_row; break;
    default: break;
    }
    if (fixed) {
        CrushIconMode resolved = icons == CRUSH_ICONS_AUTO
                                     ? listing_resolve_icons(icons)
                                     : icons;
        const char *icon = "";
        if (resolved == CRUSH_ICONS_NERD)
            icon = fixed->nerd;
        else if (resolved == CRUSH_ICONS_UNICODE)
            icon = ascii_icons_active(resolved) ? fixed->ascii
                                                : fixed->unicode;
        StrBuf b = {0};
        char esc[64] = "";
        if (use_color)
            config_color_escape(fixed->color, esc, sizeof(esc));
        if (esc[0])
            sb_puts(&b, esc);
        if (icon[0]) {
            sb_puts(&b, icon);
            sb_putc(&b, ' ');
        }
        sb_puts(&b, shown);
        if (esc[0])
            sb_puts(&b, "\033[0m");
        if (display_width)
            *display_width = (icon[0] ? utf8_width(icon, strlen(icon)) + 1
                                      : 0) +
                             utf8_width(shown, strlen(shown));
        return sb_steal(&b);
    }

    /* Path candidates: unescape for stat/classification; the
     * display text is never modified. */
    StrBuf un = {0};
    for (const char *p = candidate; *p; p++) {
        if (*p == '\\' && p[1])
            p++;
        sb_putc(&un, *p);
    }
    char *path = sb_steal(&un);
    size_t plen = strlen(path);
    int trailing_slash = plen > 1 && path[plen - 1] == '/';
    char *stat_path = xstrdup(path);
    if (trailing_slash)
        stat_path[plen - 1] = '\0';
    struct stat lst, st;
    mode_t lmode = 0, tmode = 0;
    if (lstat(stat_path, &lst) == 0) {
        lmode = lst.st_mode;
        if (S_ISLNK(lmode) && stat(stat_path, &st) == 0)
            tmode = st.st_mode;
    }
    ListingKind lk;
    if (kind == COMPLETION_DIRECTORY || trailing_slash)
        lk = lmode && S_ISLNK(lmode)
                 ? listing_classify(path, lmode, tmode)
                 : LISTING_DIRECTORY;
    else
        lk = listing_classify(path, lmode, tmode);
    int indicator = 0;
    const char *shown_clean = shown;
    char *shown_copy = NULL;
    size_t slen = strlen(shown);
    if (lk == LISTING_DIRECTORY && slen > 0 && shown[slen - 1] == '/') {
        /* Keep the trailing slash, but as the indicator so it is
         * coloured with the name and counted once. */
        shown_copy = xstrndup(shown, slen - 1);
        shown_clean = shown_copy;
        indicator = '/';
    }
    char *result = listing_format_name(shown_clean, stat_path, lk, icons,
                                       use_color, indicator,
                                       display_width);
    free(shown_copy);
    free(stat_path);
    free(path);
    return result;
}

/* ------------------------------------------------------------------ */
/* Argument parsing                                                    */
/* ------------------------------------------------------------------ */

static const char ls_usage[] =
    "usage: ls [-aAlFph1rtSd] [--color=auto|always|never]\n"
    "          [--icons=auto|always|never|nerd|unicode|ascii|none]\n"
    "          [--group-directories-first] [--] [file ...]\n"
    "Pretty builtin listing; unknown flags delegate to the system ls.\n";

int listing_parse_args(char **argv, int argc, ListingOptions *opts,
                       StrVec *operands)
{
    memset(opts, 0, sizeof(*opts));
    opts->color = LISTING_COLOR_AUTO;
    opts->icons = g_cfg.listing_icons;
    opts->dirs_first = g_cfg.dirs_first;
    icons_ascii_requested = 0;
    sv_free(operands);

    int end_of_flags = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (end_of_flags || a[0] != '-' || a[1] == '\0') {
            sv_push_dup(operands, a);
            continue;
        }
        if (strcmp(a, "--") == 0) {
            end_of_flags = 1;
            continue;
        }
        if (a[1] == '-') {
            const char *name = a + 2;
            const char *eq = strchr(name, '=');
            size_t nlen = eq ? (size_t)(eq - name) : strlen(name);
            const char *value = eq ? eq + 1 : NULL;
            if (nlen == 5 && strncmp(name, "color", 5) == 0) {
                if (!value || strcmp(value, "always") == 0)
                    opts->color = LISTING_COLOR_ALWAYS;
                else if (strcmp(value, "auto") == 0)
                    opts->color = LISTING_COLOR_AUTO;
                else if (strcmp(value, "never") == 0)
                    opts->color = LISTING_COLOR_NEVER;
                else
                    goto usage;
            } else if (nlen == 5 && strncmp(name, "icons", 5) == 0) {
                opts->icons_explicit = 1;
                icons_ascii_requested = -1; /* ascii re-sets it below */
                if (!value || strcmp(value, "always") == 0 ||
                    strcmp(value, "nerd") == 0)
                    opts->icons = CRUSH_ICONS_NERD;
                else if (strcmp(value, "auto") == 0) {
                    opts->icons = CRUSH_ICONS_AUTO;
                    icons_ascii_requested = 0; /* config decides */
                }
                else if (strcmp(value, "never") == 0 ||
                         strcmp(value, "none") == 0)
                    opts->icons = CRUSH_ICONS_NONE;
                else if (strcmp(value, "unicode") == 0)
                    opts->icons = CRUSH_ICONS_UNICODE;
                else if (strcmp(value, "ascii") == 0) {
                    opts->icons = CRUSH_ICONS_UNICODE;
                    icons_ascii_requested = 1;
                } else
                    goto usage;
            } else if (strcmp(name, "group-directories-first") == 0) {
                opts->dirs_first = 1;
            } else if (strcmp(name, "no-group-directories-first") == 0) {
                opts->dirs_first = 0;
            } else if (strcmp(name, "help") == 0) {
                opts->help = 1;
            } else {
                goto usage;
            }
            continue;
        }
        for (int k = 1; a[k]; k++) {
            switch (a[k]) {
            case 'a': opts->all = 1; break;
            case 'A': opts->almost_all = 1; break;
            case 'l': opts->long_format = 1; break;
            case '1': opts->one_per_line = 1; break;
            case 'F': opts->classify = 1; break;
            case 'p': opts->slash_dirs = 1; break;
            case 'h': opts->human = 1; break;
            case 'r': opts->reverse = 1; break;
            case 't': opts->sort_time = 1; opts->sort_size = 0; break;
            case 'S': opts->sort_size = 1; opts->sort_time = 0; break;
            case 'd': opts->directory = 1; break;
            default: goto usage;
            }
        }
    }
    return 0;
usage:
    fprintf(stderr, "crush: ls: unsupported option\n%s", ls_usage);
    return -1;
}

/* Would listing_parse_args() reject this argv? (Unknown flags are
 * delegated, never silently ignored.) */
static int has_unknown_flag(char **argv, int argc)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0)
            return 0;
        if (a[0] != '-' || a[1] == '\0')
            continue;
        if (a[1] == '-') {
            if (strcmp(a, "--group-directories-first") == 0 ||
                strcmp(a, "--no-group-directories-first") == 0)
                continue;
            if (strncmp(a, "--color", 7) == 0 &&
                (a[7] == '\0' || strcmp(a + 7, "=auto") == 0 ||
                 strcmp(a + 7, "=always") == 0 ||
                 strcmp(a + 7, "=never") == 0))
                continue;
            if (strncmp(a, "--icons", 7) == 0 &&
                (a[7] == '\0' || strcmp(a + 7, "=auto") == 0 ||
                 strcmp(a + 7, "=always") == 0 ||
                 strcmp(a + 7, "=never") == 0 ||
                 strcmp(a + 7, "=nerd") == 0 ||
                 strcmp(a + 7, "=unicode") == 0 ||
                 strcmp(a + 7, "=ascii") == 0 ||
                 strcmp(a + 7, "=none") == 0))
                continue;
            return 1; /* --help/--version included: GNU's job */
        }
        for (int k = 1; a[k]; k++)
            if (!strchr("aAlFph1rtSd", a[k]))
                return 1;
    }
    return 0;
}

static int has_icons_flag(char **argv, int argc)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0)
            return 0;
        if (strncmp(argv[i], "--icons", 7) == 0 &&
            (argv[i][7] == '\0' || argv[i][7] == '='))
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Delegation to the external ls                                       */
/* ------------------------------------------------------------------ */

static char *find_external_ls(void)
{
    const char *path = getenv("PATH");
    if (!path)
        return NULL;
    struct stat self;
    int have_self = stat("/proc/self/exe", &self) == 0;
    char *copy = xstrdup(path);
    char *result = NULL;
    for (char *dir = copy; dir && !result;) {
        char *colon = strchr(dir, ':');
        if (colon)
            *colon = '\0';
        char *candidate = path_join(*dir ? dir : ".", "ls");
        struct stat st;
        if (stat(candidate, &st) == 0 && S_ISREG(st.st_mode) &&
            access(candidate, X_OK) == 0 &&
            !(have_self && st.st_dev == self.st_dev &&
              st.st_ino == self.st_ino))
            result = candidate;
        else
            free(candidate);
        dir = colon ? colon + 1 : NULL;
    }
    free(copy);
    return result;
}

/* Run the external ls with argv intact and return its status. */
static int delegate_ls(char **argv, int argc)
{
    (void)argc;
    char *external = find_external_ls();
    if (!external)
        return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "crush: ls: fork: %s\n", strerror(errno));
        free(external);
        return 1;
    }
    if (pid == 0) {
        /* The external ls must not inherit the shell's ignored /
         * handled dispositions (SIGINT ignore, SIGTERM handler). */
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGWINCH, SIG_DFL);
        execv(external, argv);
        fprintf(stderr, "crush: ls: %s: %s\n", external,
                strerror(errno));
        _exit(127);
    }
    free(external);
    return crush_wait_pid(pid, NULL);
}

/* ------------------------------------------------------------------ */
/* Entries                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name;        /* display name */
    char *path;        /* path for stat/style */
    struct stat lst;
    int have_lstat;
    struct stat st;    /* followed, for symlinks */
    int have_stat;
    ListingKind kind;
    char *link_target; /* readlink result, or NULL */
} Entry;

typedef struct {
    Entry *items;
    int len;
    int cap;
} EntryVec;

static void entry_push(EntryVec *v, const char *name, const char *path)
{
    if (v->len + 1 > v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->items = xrealloc(v->items, sizeof(Entry) * (size_t)v->cap);
    }
    Entry *e = &v->items[v->len++];
    memset(e, 0, sizeof(*e));
    e->name = xstrdup(name);
    e->path = xstrdup(path);
    e->have_lstat = lstat(path, &e->lst) == 0;
    if (e->have_lstat && S_ISLNK(e->lst.st_mode)) {
        e->have_stat = stat(path, &e->st) == 0;
        size_t cap = e->lst.st_size > 0
                         ? (size_t)e->lst.st_size + 1 : 256;
        for (;;) {
            char *buf = xmalloc(cap);
            ssize_t n = readlink(path, buf, cap - 1);
            if (n < 0) {
                free(buf);
                break;
            }
            if ((size_t)n < cap - 1) {
                buf[n] = '\0';
                e->link_target = buf;
                break;
            }
            free(buf);
            cap *= 2; /* target grew / size lied: retry bigger */
            if (cap > 1024 * 1024)
                break;
        }
    }
    e->kind = listing_classify(name,
                               e->have_lstat ? e->lst.st_mode : 0,
                               e->have_stat ? e->st.st_mode : 0);
}

static void entries_free(EntryVec *v)
{
    for (int i = 0; i < v->len; i++) {
        free(v->items[i].name);
        free(v->items[i].path);
        free(v->items[i].link_target);
    }
    free(v->items);
    v->items = NULL;
    v->len = v->cap = 0;
}

static int entry_is_dir(const Entry *e)
{
    return e->kind == LISTING_DIRECTORY ||
           (e->kind == LISTING_SYMLINK && e->have_stat &&
            S_ISDIR(e->st.st_mode));
}

static const ListingOptions *sort_opts;

static int entry_cmp(const void *pa, const void *pb)
{
    const Entry *a = pa, *b = pb;
    int cmp = 0;
    if (sort_opts->dirs_first) {
        int da = entry_is_dir(a), db = entry_is_dir(b);
        if (da != db)
            return da ? -1 : 1; /* grouping is not reversed by -r */
    }
    if (cmp == 0 && sort_opts->sort_time && a->have_lstat &&
        b->have_lstat) {
        if (a->lst.st_mtime != b->lst.st_mtime)
            cmp = a->lst.st_mtime > b->lst.st_mtime ? -1 : 1;
    }
    if (cmp == 0 && sort_opts->sort_size && a->have_lstat &&
        b->have_lstat) {
        if (a->lst.st_size != b->lst.st_size)
            cmp = a->lst.st_size > b->lst.st_size ? -1 : 1;
    }
    if (cmp == 0) {
        cmp = strcasecmp(a->name, b->name);
        if (cmp == 0)
            cmp = strcmp(a->name, b->name);
    }
    return sort_opts->reverse ? -cmp : cmp;
}

static void entries_sort(EntryVec *v, const ListingOptions *opts)
{
    sort_opts = opts;
    if (v->len > 1)
        qsort(v->items, (size_t)v->len, sizeof(Entry), entry_cmp);
}

/* ------------------------------------------------------------------ */
/* Rendering                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    const ListingOptions *opts;
    CrushIconMode icons; /* resolved */
    int use_color;
    int pretty;          /* terminal or explicitly forced */
} Render;

static int entry_indicator(const Render *r, const Entry *e)
{
    if (r->opts->classify) {
        if (entry_is_dir(e)) return '/';
        if (e->kind == LISTING_SYMLINK ||
            e->kind == LISTING_BROKEN_SYMLINK) return '@';
        if (e->kind == LISTING_EXECUTABLE) return '*';
        if (e->kind == LISTING_FIFO) return '|';
        if (e->kind == LISTING_SOCKET) return '=';
        return 0;
    }
    if (r->opts->slash_dirs)
        return entry_is_dir(e) ? '/' : 0;
    if (!r->pretty)
        return 0; /* plain pipes: bare names */
    if (entry_is_dir(e))
        return '/';
    if (r->icons == CRUSH_ICONS_NONE) {
        if (e->kind == LISTING_SYMLINK ||
            e->kind == LISTING_BROKEN_SYMLINK) return '@';
        if (e->kind == LISTING_EXECUTABLE) return '*';
    }
    return 0;
}

static int terminal_width(void)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return ws.ws_col;
    const char *cols = getenv("COLUMNS");
    if (cols) {
        long v = strtol(cols, NULL, 10);
        if (v > 0)
            return v > 10000 ? 10000 : (int)v;
    }
    return 80;
}

static void render_names(const Render *r, EntryVec *v)
{
    if (v->len == 0)
        return;
    char **rendered = xmalloc(sizeof(char *) * (size_t)v->len);
    int *widths = xmalloc(sizeof(int) * (size_t)v->len);
    int widest = 0;
    for (int i = 0; i < v->len; i++) {
        rendered[i] = listing_format_name(
            v->items[i].name, v->items[i].path, v->items[i].kind,
            r->icons, r->use_color, entry_indicator(r, &v->items[i]),
            &widths[i]);
        if (widths[i] > widest)
            widest = widths[i];
    }
    int cols = 1;
    if (r->pretty && !r->opts->one_per_line && widest > 0) {
        cols = (terminal_width() + 2) / (widest + 2);
        if (cols < 1)
            cols = 1;
        if (cols > v->len)
            cols = v->len;
    }
    for (int i = 0; i < v->len; i++) {
        fputs(rendered[i], stdout);
        int last_in_row = (i % cols) == cols - 1 || i == v->len - 1;
        if (last_in_row) {
            putchar('\n');
        } else {
            for (int pad = widths[i]; pad < widest + 2; pad++)
                putchar(' ');
        }
        free(rendered[i]);
    }
    free(rendered);
    free(widths);
}

static void human_size(long long bytes, char *buf, size_t bufsz)
{
    static const char units[] = "KMGTPE";
    double v = (double)bytes;
    int u = -1;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        u++;
    }
    if (u < 0)
        snprintf(buf, bufsz, "%lld", bytes);
    else if (v >= 10.0)
        snprintf(buf, bufsz, "%.0f%c", v, units[u]);
    else
        snprintf(buf, bufsz, "%.1f%c", v, units[u]);
}

static void perm_string(mode_t mode, char out[11])
{
    out[0] = S_ISDIR(mode) ? 'd' : S_ISLNK(mode) ? 'l'
             : S_ISFIFO(mode) ? 'p' : S_ISSOCK(mode) ? 's'
             : S_ISBLK(mode) ? 'b' : S_ISCHR(mode) ? 'c' : '-';
    static const char rwx[] = "rwxrwxrwx";
    for (int i = 0; i < 9; i++)
        out[1 + i] = (mode & (0400 >> i)) ? rwx[i] : '-';
    if (mode & S_ISUID) out[3] = (mode & 0100) ? 's' : 'S';
    if (mode & S_ISGID) out[6] = (mode & 0010) ? 's' : 'S';
    if (mode & S_ISVTX) out[9] = (mode & 0001) ? 't' : 'T';
    out[10] = '\0';
}

/* Pretty output must not let a hostile name/target/header inject
 * terminal escapes: control bytes become '?'. Plain (piped)
 * output stays byte-exact for scripts. */
static char *sanitize_pretty(const char *text)
{
    char *copy = xstrdup(text);
    for (char *p = copy; *p; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7F)
            *p = '?';
    return copy;
}

static void render_long(const Render *r, EntryVec *v, int is_dir_section)
{
    if (is_dir_section) {
        long long total = 0;
        for (int i = 0; i < v->len; i++)
            if (v->items[i].have_lstat)
                total += (long long)v->items[i].lst.st_blocks * 512;
        char tbuf[32];
        human_size(total, tbuf, sizeof(tbuf));
        printf("total %s\n", tbuf);
    }
    /* Column widths. */
    int w_links = 1, w_owner = 1, w_group = 1, w_size = 1;
    char (*sizes)[32] = xmalloc(sizeof(char[32]) *
                                 (size_t)(v->len ? v->len : 1));
    /* Owned copies: getpwuid()/getgrgid() return static buffers
     * the next lookup overwrites, so borrowing pw_name would make
     * every row show the last owner looked up. */
    char **owners = xmalloc(sizeof(char *) *
                            (size_t)(v->len ? v->len : 1));
    char **groups = xmalloc(sizeof(char *) *
                            (size_t)(v->len ? v->len : 1));
    for (int i = 0; i < v->len; i++) {
        Entry *e = &v->items[i];
        if (!e->have_lstat) {
            sizes[i][0] = '\0';
            owners[i] = xstrdup("?");
            groups[i] = xstrdup("?");
            continue;
        }
        human_size((long long)e->lst.st_size, sizes[i], 32);
        struct passwd *pw = getpwuid(e->lst.st_uid);
        if (pw)
            owners[i] = xstrdup(pw->pw_name);
        else {
            char num[24];
            snprintf(num, sizeof(num), "%u", (unsigned)e->lst.st_uid);
            owners[i] = xstrdup(num);
        }
        struct group *gr = getgrgid(e->lst.st_gid);
        if (gr)
            groups[i] = xstrdup(gr->gr_name);
        else {
            char num[24];
            snprintf(num, sizeof(num), "%u", (unsigned)e->lst.st_gid);
            groups[i] = xstrdup(num);
        }
        int lw = snprintf(NULL, 0, "%lu",
                          (unsigned long)e->lst.st_nlink);
        if (lw > w_links) w_links = lw;
        if ((int)strlen(owners[i]) > w_owner)
            w_owner = (int)strlen(owners[i]);
        if ((int)strlen(groups[i]) > w_group)
            w_group = (int)strlen(groups[i]);
        if ((int)strlen(sizes[i]) > w_size)
            w_size = (int)strlen(sizes[i]);
    }

    time_t now = time(NULL);
    for (int i = 0; i < v->len; i++) {
        Entry *e = &v->items[i];
        if (!e->have_lstat) {
            printf("?????????? %*s %-*s %-*s %*s ? %s\n", w_links, "?",
                   w_owner, owners[i], w_group, groups[i], w_size, "?",
                   e->name);
            continue;
        }
        char perms[11];
        perm_string(e->lst.st_mode, perms);
        char date[32];
        struct tm tmv;
        localtime_r(&e->lst.st_mtime, &tmv);
        double age = difftime(now, e->lst.st_mtime);
        if (age >= 0 && age < 15778476.0) /* about six months */
            strftime(date, sizeof(date), "%b %e %H:%M", &tmv);
        else
            strftime(date, sizeof(date), "%b %e  %Y", &tmv);
        printf("%s %*lu %-*s %-*s %*s %s ", perms, w_links,
               (unsigned long)e->lst.st_nlink, w_owner, owners[i],
               w_group, groups[i], w_size, sizes[i], date);
        int indicator = r->opts->classify || r->opts->slash_dirs
                            ? entry_indicator(r, e)
                            : (entry_is_dir(e) && r->pretty ? '/' : 0);
        char *shown = listing_format_name(e->name, e->path, e->kind,
                                          r->icons, r->use_color,
                                          indicator, NULL);
        fputs(shown, stdout);
        free(shown);
        if (e->link_target) {
            char *target = r->pretty
                               ? sanitize_pretty(e->link_target)
                               : xstrdup(e->link_target);
            if (r->use_color) {
                char esc[64];
                config_color_escape(
                    e->kind == LISTING_BROKEN_SYMLINK ? "red" : "dim",
                    esc, sizeof(esc));
                printf(" -> %s%s%s", esc, target,
                       esc[0] ? "\033[0m" : "");
            } else {
                printf(" -> %s", target);
            }
            free(target);
        }
        putchar('\n');
    }
    free(sizes);
    for (int i = 0; i < v->len; i++) {
        free(owners[i]);
        free(groups[i]);
    }
    free(owners);
    free(groups);
}

static void render_section(const Render *r, EntryVec *v,
                           int is_dir_section)
{
    if (r->opts->long_format)
        render_long(r, v, is_dir_section);
    else
        render_names(r, v);
}

/* ------------------------------------------------------------------ */
/* The builtin                                                         */
/* ------------------------------------------------------------------ */

static int listing_run_inner(char **argv, int argc)
{
    int unknown = has_unknown_flag(argv, argc);
    const char *crush_ls = getenv("CRUSH_LS");
    int force_external = crush_ls && strcmp(crush_ls, "external") == 0;

    if (unknown) {
        int rc = delegate_ls(argv, argc);
        if (rc >= 0)
            return rc;
        fprintf(stderr,
                "crush: ls: unsupported option and no external ls "
                "found on PATH\n%s", ls_usage);
        return 2;
    }
    ListingOptions opts;
    StrVec operands = {0};
    int parsed = listing_parse_args(argv, argc, &opts, &operands);
    if (parsed != 0) { /* cannot happen: unknown handled above */
        sv_free(&operands);
        return 2;
    }
    if (opts.help) {
        fputs(ls_usage, stdout);
        sv_free(&operands);
        return 0;
    }

    int tty = isatty(STDOUT_FILENO);
    int forced_pretty = opts.color == LISTING_COLOR_ALWAYS ||
                        (opts.icons_explicit &&
                         opts.icons != CRUSH_ICONS_AUTO &&
                         opts.icons != CRUSH_ICONS_NONE);
    /* Hard delegation (the user turned the builtin off, here or
     * in config) always delegates -- an --icons= flag must not
     * resurrect the builtin. Soft delegation (pipe/script) keeps
     * the --icons= exception so crush's own flag never reaches
     * the external ls, which would reject it. */
    int hard_delegate = force_external || !g_cfg.builtin_ls;
    int soft_delegate = (!tty && !forced_pretty) ||
                        (crush_in_script > 0 && !forced_pretty);
    if (hard_delegate ||
        (soft_delegate && !has_icons_flag(argv, argc))) {
        /* Scripts and pipes get the system ls, argv intact. */
        int rc = delegate_ls(argv, argc);
        if (rc >= 0) {
            sv_free(&operands);
            return rc;
        }
        /* No external ls: fall through and render plainly. */
    }

    Render r;
    r.opts = &opts;
    r.pretty = tty || forced_pretty;
    r.use_color = config_colors_enabled() &&
                  (opts.color == LISTING_COLOR_ALWAYS ||
                   (opts.color == LISTING_COLOR_AUTO && tty &&
                    g_cfg.listing_colors));
    if (opts.icons_explicit && opts.icons != CRUSH_ICONS_AUTO)
        r.icons = opts.icons; /* explicit flag beats $CRUSH_ICONS */
    else
        r.icons = listing_resolve_icons(opts.icons);
    if (!r.pretty && !opts.icons_explicit)
        r.icons = CRUSH_ICONS_NONE; /* config alone never icons a pipe */
    if (!r.pretty && opts.icons_explicit &&
        opts.icons == CRUSH_ICONS_AUTO)
        r.icons = CRUSH_ICONS_NONE;

    if (operands.len == 0)
        sv_push_dup(&operands, ".");

    EntryVec files = {0};
    StrVec dirs = {0};
    int status = 0;
    for (int i = 0; i < operands.len; i++) {
        const char *op = operands.items[i];
        struct stat lst;
        if (lstat(op, &lst) != 0) {
            fprintf(stderr, "crush: ls: cannot access '%s': %s\n", op,
                    strerror(errno));
            status = 1;
            continue;
        }
        int is_dir = S_ISDIR(lst.st_mode);
        if (!is_dir && S_ISLNK(lst.st_mode) && !opts.long_format &&
            !opts.directory) {
            struct stat st;
            if (stat(op, &st) == 0 && S_ISDIR(st.st_mode))
                is_dir = 1;
        }
        if (is_dir && !opts.directory)
            sv_push_dup(&dirs, op);
        else
            entry_push(&files, op, op);
    }

    int multiple = operands.len > 1;
    int printed_section = 0;
    if (files.len > 0) {
        entries_sort(&files, &opts);
        render_section(&r, &files, 0);
        printed_section = 1;
    }
    entries_free(&files);

    /* Sort directory operands by name for a stable section order. */
    for (int i = 1; i < dirs.len; i++) {
        char *key = dirs.items[i];
        int j = i - 1;
        while (j >= 0 && strcasecmp(dirs.items[j], key) > 0) {
            dirs.items[j + 1] = dirs.items[j];
            j--;
        }
        dirs.items[j + 1] = key;
    }

    for (int d = 0; d < dirs.len; d++) {
        const char *dirpath = dirs.items[d];
        DIR *dp = opendir(dirpath);
        if (!dp) {
            fprintf(stderr, "crush: ls: cannot open directory '%s': %s\n",
                    dirpath, strerror(errno));
            status = 1;
            continue;
        }
        EntryVec entries = {0};
        if (opts.all) {
            char *dot = path_join(dirpath, ".");
            char *dotdot = path_join(dirpath, "..");
            entry_push(&entries, ".", dot);
            entry_push(&entries, "..", dotdot);
            free(dot);
            free(dotdot);
        }
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (de->d_name[0] == '.' && !opts.all && !opts.almost_all)
                continue;
            if (opts.almost_all &&
                (strcmp(de->d_name, ".") == 0 ||
                 strcmp(de->d_name, "..") == 0))
                continue;
            if (opts.all &&
                (strcmp(de->d_name, ".") == 0 ||
                 strcmp(de->d_name, "..") == 0))
                continue; /* already added above */
            char *path = path_join(dirpath, de->d_name);
            entry_push(&entries, de->d_name, path);
            free(path);
        }
        closedir(dp);
        entries_sort(&entries, &opts);
        if (multiple) {
            if (printed_section)
                putchar('\n');
            char *header = r.pretty ? sanitize_pretty(dirpath)
                                    : xstrdup(dirpath);
            if (r.use_color) {
                char esc[64];
                config_color_escape(
                    g_cfg.listing_color_dir[0]
                        ? g_cfg.listing_color_dir : "bold blue",
                    esc, sizeof(esc));
                printf("%s%s:%s\n", esc, header,
                       esc[0] ? "\033[0m" : "");
            } else {
                printf("%s:\n", header);
            }
            free(header);
        }
        render_section(&r, &entries, 1);
        printed_section = 1;
        entries_free(&entries);
    }
    sv_free(&dirs);
    sv_free(&operands);
    if (fflush(stdout) != 0 && status == 0)
        status = 1;
    return status;
}

int listing_run(char **argv, int argc)
{
    icons_ascii_requested = 0;
    int rc = listing_run_inner(argv, argc);
    icons_ascii_requested = 0; /* never leak into the menu/prompt */
    return rc;
}
