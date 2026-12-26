/**
 * @file configurator.c
 * @brief Interactive personalisation manager (see configurator.h).
 *
 * A friendly shop window for the shell, in the spirit of fisher's
 * catalogue but simplified until a beginner needs no manual:
 *
 *  - Seven sections, catalogue first: Look (identity presets,
 *    themes, prompt presets), Prompt, Files & icons, Font,
 *    Shortcuts (extras), Behaviour and Startup. Tab/Shift-Tab or
 *    1-7 switch sections; the layout adapts (navigation rail on
 *    wide terminals, tab row otherwise, single column when small).
 *  - A live preview postcard is always visible (or one `p` away):
 *    the prompt after success and after failure, a sample listing
 *    with colours/icons, and a sample edited line with ghost text,
 *    highlighting and completion candidates. Browsing the
 *    catalogue previews; Enter applies AND saves in one step;
 *    `r` removes back to the default; Esc reverts the preview.
 *  - Fine-tuning (format, symbol incl. distro logos, colours from
 *    a palette grid, icon set, distro, font family, toggles) edits
 *    a draft with live preview; `s` saves, `u` undoes, `/`
 *    searches every setting, `?` shows help. Quitting with
 *    unsaved changes asks first.
 *  - Extras are managed alias snippets in startup.crush (the
 *    principal startup file; legacy config.crush blocks are still
 *    detected and removable, but never written). Installing first
 *    ensures startup.crush exists (template or migration).
 *  - The Font section is honest: the terminal owns the font, so
 *    crush shows a glyph self-test, recommends Nerd Fonts, stores
 *    the preferred family name for snippets, and shows the exact
 *    setting for the detected terminal. It never installs fonts.
 *
 * Degradation: NO_COLOR drops colour but keeps bold/reverse and
 * every label; icons=none drops decorative glyphs for ASCII
 * borders/badges; TERM=dumb or a non-tty prints the summary;
 * tiny terminals get a plain message instead of a garbled layout.
 * The terminal (termios, alternate screen, cursor, signal
 * handlers) is restored on every exit path, including signals,
 * so returning into a live shell leaves it exactly as found.
 * Unsaved draft changes are rolled back into g_cfg before
 * returning; what was saved is reported via ConfiguratorResult.
 */
#include "crush.h"
#include "configurator.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>

/*
 * The listing renderer and the startup-file API live in the core
 * (listing.h / config.h). They are referenced weakly so this file
 * still links and works while those parts land: when the real
 * functions are present the preview uses them verbatim (what the
 * configurator previews is exactly what the shell shows); until
 * then a local fallback renders the same sample. Weak references
 * resolve to NULL when the defining object is absent.
 */
__attribute__((weak)) char *listing_format_name(const char *name,
                                                const char *path,
                                                ListingKind kind,
                                                CrushIconMode icons,
                                                int use_color,
                                                int indicator,
                                                int *display_width);
__attribute__((weak)) CrushIconMode listing_resolve_icons(
    CrushIconMode configured);
__attribute__((weak)) char *config_startup_path(void);
__attribute__((weak)) char *config_legacy_startup_path(void);
__attribute__((weak)) const char *config_startup_template(void);
__attribute__((weak)) int config_ensure_startup(
    ConfigStartupState *state_out);
__attribute__((weak)) ConfigStartupState config_startup_state(void);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void set_owned(char **dst, const char *val)
{
    free(*dst);
    *dst = xstrdup(val ? val : "");
}

static int colors_on(void)
{
    return config_colors_enabled();
}

/** ANSI style prefix, or "" when colour is disabled. Bold/reverse
 *  are kept under NO_COLOR (they carry selection, not hue); hue
 *  and dim are dropped. */
static const char *sty(const char *with_color, const char *no_color)
{
    return colors_on() ? with_color : no_color;
}
#define STY_BOLD    sty("\033[1m", "\033[1m")
#define STY_DIM     sty("\033[2m", "")
#define STY_ACCENT  sty("\033[36m", "\033[1m")
#define STY_GOOD    sty("\033[1;32m", "\033[1m")
#define STY_BAD     sty("\033[1;31m", "\033[1m")
#define STY_WARN    sty("\033[33m", "\033[1m")
#define STY_RESET   "\033[0m"

static void sb_put_colored(StrBuf *b, const char *color, const char *text)
{
    char code[128];
    config_color_escape(color, code, sizeof(code));
    if (!code[0]) {
        sb_puts(b, text);
        return;
    }
    sb_puts(b, code);
    sb_puts(b, text);
    sb_puts(b, STY_RESET);
}

/* ------------------------------------------------------------------ */
/* Catalogue data                                                      */
/* ------------------------------------------------------------------ */

/* Prompt colours: the seven theme colours plus the ghost colour. */
enum { COL_CWD, COL_GIT, COL_OK, COL_ERR, COL_USER, COL_HOST, COL_TIME,
       COL_GHOST, NCOLORS, NTHEME_COLORS = 7 };

static const char *const color_labels[NCOLORS] = {
    "cwd", "git", "ok", "error", "user", "host", "time", "ghost"
};
static const char *const color_names[NCOLORS] = {
    "Directory", "Git branch", "Arrow after success",
    "Arrow after failure", "User name", "Host name", "Clock",
    "Ghost suggestion"
};
static const char *const color_hints[NCOLORS] = {
    "{cwd}", "{git}", "last command ok", "last command failed",
    "{user}", "{host}", "{time}", "autosuggestion text"
};

/* Theme descriptions, parallel to crush_themes() in config.c (the
 * single source for names and colours). Extra themes the core may
 * add fall back to a generic description. */
static const char *const theme_descs[] = {
    "the crush default: cyan/magenta/green",
    "purple and pink, classic dark",
    "ice blue, calm",
    "warm, retro",
    "no colour (only errors in red)",
    "light terminal",
    "colourblind-safe palette",
};
#define NTHEME_DESCS (int)(sizeof(theme_descs) / sizeof(theme_descs[0]))

static int nthemes(void)
{
    int n = 0;
    crush_themes(&n);
    return n;
}

static const char *theme_desc(int idx)
{
    return idx < NTHEME_DESCS ? theme_descs[idx] : "built-in theme";
}

static int theme_index_of(const char *name)
{
    int n = 0;
    const CrushTheme *all = crush_themes(&n);
    for (int i = 0; i < n; i++)
        if (strcmp(all[i].name, name) == 0)
            return i;
    return -1;
}

/* Navigable palette: basic, bright, a few styles and hex colours. */
static const char *const palette[] = {
    "none",
    "black", "red", "green", "yellow", "blue", "magenta", "cyan", "white",
    "bright-black", "bright-red", "bright-green", "bright-yellow",
    "bright-blue", "bright-magenta", "bright-cyan", "bright-white",
    "bold cyan", "bold magenta", "bold green", "bold blue",
    "bold yellow", "bold red", "dim white", "italic cyan",
    "#bd93f9", "#ff79c6", "#50fa7b", "#ff5555", "#8be9fd", "#f1fa8c",
    "#88c0d0", "#b48ead", "#a3be8c", "#fabd2f", "#fe8019", "#83a598",
    "#6272a4", "#81a1c1", "#4c566a", "#ebcb8b", "#bf616a", "#d3869b",
    "#b8bb26", "#fb4934", "#1793d1", "#48b9c7", "#cba6f7", "#7aa2f7",
};
#define NPALETTE (int)(sizeof(palette) / sizeof(palette[0]))

typedef struct {
    const char *label;
    const char *format; /* NULL = manual edit entry */
} FormatPreset;

static const FormatPreset format_presets[] = {
    { "Default",            "{cwd} {git} {status}" },
    { "Default with distro logo", "{distro} {cwd} {git} {status}" },
    { "Classic",          "{user}@{host} {cwd} {git} {status}" },
    { "Minimal",       "{cwd_short} {git} {status}" },
    { "With clock",       "{time} {cwd} {git} {status}" },
    { "Two lines",       "{user}@{host} {cwd} {git}{newline}{status}" },
    { "With duration/error",  "{exit_code} {cwd} {git} {duration} {status}" },
    { "Edit manually...", NULL },
};
#define NFORMATS (int)(sizeof(format_presets) / sizeof(format_presets[0]))

/* Prompt presets shown in the Look catalogue. */
typedef struct {
    const char *id, *name, *desc, *format, *symbol;
} PromptPreset;

static const PromptPreset prompt_presets[] = {
    { "classic", "Prompt: classic",
      "{user}@{host} {cwd} {git} {status}",
      "{user}@{host} {cwd} {git} {status}", "❯" },
    { "minimal", "Prompt: minimal",
      "just the current folder, $ symbol",
      "{cwd_short} {git} {status}", "$" },
    { "two-lines", "Prompt: two lines",
      "context on top, arrow below",
      "{user}@{host} {cwd} {git}{newline}{status}", "❯" },
    { "clock", "Prompt: with clock",
      "{time} {cwd} {git} {status}",
      "{time} {cwd} {git} {status}", "➜" },
};
#define NPROMPT_PRESETS \
    (int)(sizeof(prompt_presets) / sizeof(prompt_presets[0]))

static const char *const symbol_presets[] = {
    "❯", "➜", "»", "$", "λ", ">", "✦", "🦀",
};
#define NSYMBOL_PRESETS \
    (int)(sizeof(symbol_presets) / sizeof(symbol_presets[0]))

/* ------------------------------------------------------------------ */
/* Distros: identity, detection, picker data                           */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *id;    /* os-release ID */
    const char *name;  /* display name */
    const char *glyph; /* Nerd Font nf-linux-* glyph (one cell) */
    const char *brand; /* brand colour spec */
    const char *badge; /* unicode fallback badge, e.g. "[A]" */
} Distro;

static const Distro distros[] = {
    { "arch",         "Arch Linux",       "\uf303", "#1793d1", "[A]" },
    { "pop",          "Pop!_OS",          "\uf32a", "#48b9c7", "[P!]" },
    { "ubuntu",       "Ubuntu",           "\uf31b", "#e95420", "[U]" },
    { "debian",       "Debian",           "\uf306", "#a80030", "[D]" },
    { "fedora",       "Fedora",           "\uf30a", "#51a2da", "[F]" },
    { "manjaro",      "Manjaro",          "\uf312", "#35bf5c", "[M]" },
    { "opensuse",     "openSUSE",         "\uf314", "#73ba25", "[S]" },
    { "linuxmint",    "Linux Mint",       "\uf30e", "#87cf3e", "[M]" },
    { "gentoo",       "Gentoo",           "\uf30d", "#54487a", "[G]" },
    { "nixos",        "NixOS",            "\uf313", "#5277c3", "[N]" },
    { "void",         "Void Linux",       "\uf32e", "#478061", "[V]" },
    { "alpine",       "Alpine",           "\uf300", "#0d597f", "[A]" },
    { "centos",       "CentOS",           "\uf304", "#932279", "[C]" },
    { "rhel",         "Red Hat",          "\uf316", "#ee0000", "[R]" },
    { "elementary",   "elementary OS",    "\uf309", "#3689e6", "[e]" },
    { "endeavouros",  "EndeavourOS",      "\uf322", "#7f3fbf", "[E]" },
    { "kali",         "Kali Linux",       "\uf327", "#557c94", "[K]" },
    { "raspbian",     "Raspberry Pi OS",  "\uf315", "#c51a4a", "[pi]" },
    { "linux",        "Linux",            "\uf17c", "none",    "[L]" },
};
#define NDISTROS (int)(sizeof(distros) / sizeof(distros[0]))

static const Distro *distro_by_id(const char *id)
{
    if (!id)
        return NULL;
    for (int i = 0; i < NDISTROS; i++)
        if (strcmp(distros[i].id, id) == 0)
            return &distros[i];
    if (strncmp(id, "opensuse", 8) == 0 || strcmp(id, "sles") == 0)
        return distro_by_id("opensuse");
    if (strcmp(id, "raspberrypi") == 0)
        return distro_by_id("raspbian");
    return NULL;
}

static char *read_whole_file(const char *path); /* below */

/** Value of KEY= in an os-release file, unquoted, or NULL. */
static char *os_release_value(const char *content, const char *key)
{
    size_t klen = strlen(key);
    for (const char *p = content; *p;) {
        const char *eol = strchr(p, '\n');
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t vlen = llen - klen - 1;
            while (vlen && (v[vlen - 1] == '\r' || v[vlen - 1] == ' '))
                vlen--;
            if (vlen >= 2 &&
                ((v[0] == '"' && v[vlen - 1] == '"') ||
                 (v[0] == '\'' && v[vlen - 1] == '\''))) {
                v++;
                vlen -= 2;
            }
            return xstrndup(v, vlen);
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return NULL;
}

/** Detect the distro: $CRUSH_DISTRO, then /etc/os-release ID,
 *  then ID_LIKE tokens. NULL when nothing is recognised. */
static const Distro *detect_distro(void)
{
    static const Distro *cached = NULL;
    static int done = 0;
    if (done)
        return cached;
    done = 1;
    const char *env = getenv("CRUSH_DISTRO");
    if (env && *env) {
        cached = distro_by_id(env);
        return cached;
    }
    char *content = read_whole_file("/etc/os-release");
    if (!content)
        content = read_whole_file("/usr/lib/os-release");
    if (!content)
        return NULL;
    char *id = os_release_value(content, "ID");
    cached = distro_by_id(id);
    if (!cached) {
        char *like = os_release_value(content, "ID_LIKE");
        if (like) {
            char *save = NULL;
            for (char *tok = strtok_r(like, " \t", &save); tok && !cached;
                 tok = strtok_r(NULL, " \t", &save))
                cached = distro_by_id(tok);
            free(like);
        }
    }
    free(id);
    free(content);
    return cached;
}

/* ------------------------------------------------------------------ */
/* Identity presets: one choice, whole look                            */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *id, *name, *desc;
    const char *theme;          /* theme name, or NULL to keep */
    const char *colors[NTHEME_COLORS]; /* explicit, or all NULL */
    const char *format, *symbol;
    int icons;                  /* CrushIconMode, or -1 to keep */
    const char *distro;         /* distro choice, or NULL to keep */
    int autosuggestions;        /* -1 keep, else 0/1 */
    int syntax_highlighting;
    int listing_colors;
} IdentityPreset;

#define KEEP3 -1, -1, -1
static const IdentityPreset identity_presets[] = {
    { "my-distro", "My distro",
      "your distro logo, default colours, nerd icons",
      "default", { NULL }, "{distro} {cwd} {git} {status}", "❯",
      CRUSH_ICONS_NERD, "auto", KEEP3 },
    { "arch-rice", "Arch rice",
      "Arch blue, logo as the prompt arrow",
      "default",
      { "#1793d1", "magenta", "#1793d1", "red", "blue", "white",
        "yellow" },
      "{cwd} {git} {status}", "\uf303",
      CRUSH_ICONS_NERD, "arch", KEEP3 },
    { "pop-clean", "Pop!_OS clean",
      "Pop teal on dark, minimal, logo first",
      "default",
      { "#48b9c7", "#ffa86a", "#48b9c7", "#ff6b6b", "#a9c6de",
        "#8a8f98", "#ffd166" },
      "{distro} {cwd_short} {git} {status}", "➜",
      CRUSH_ICONS_NERD, "pop", KEEP3 },
    { "dracula-lab", "Dracula lab",
      "dracula theme, classic user@host",
      "dracula", { NULL },
      "{user}@{host} {cwd} {git} {status}", "❯",
      CRUSH_ICONS_NERD, NULL, KEEP3 },
    { "nord-cabin", "Nord cabin",
      "nord theme, minimal, simple symbols (font-proof)",
      "nord", { NULL }, "{cwd_short} {git} {status}", "$",
      CRUSH_ICONS_UNICODE, NULL, KEEP3 },
    { "gruvbox-retro", "Gruvbox retro",
      "gruvbox theme with a clock",
      "gruvbox", { NULL }, "{time} {cwd} {git} {status}", "»",
      CRUSH_ICONS_NERD, NULL, KEEP3 },
    { "catppuccin", "Catppuccin",
      "pastel mauve and pink, logo first",
      "default",
      { "#cba6f7", "#f5c2e7", "#a6e3a1", "#f38ba8", "#89b4fa",
        "#6c7086", "#f9e2af" },
      "{distro} {cwd} {git} {status}", "❯",
      CRUSH_ICONS_NERD, "auto", KEEP3 },
    { "tokyo-night", "Tokyo Night",
      "deep blue night, logo first",
      "default",
      { "#7aa2f7", "#bb9af7", "#9ece6a", "#f7768e", "#7dcfff",
        "#565f89", "#e0af68" },
      "{distro} {cwd} {git} {status}", "❯",
      CRUSH_ICONS_NERD, "auto", KEEP3 },
    { "crab-shell", "Crab shell",
      "the crush crab as your prompt arrow",
      "default", { NULL }, "{cwd} {git} {status}", "🦀",
      CRUSH_ICONS_NERD, NULL, KEEP3 },
    { "colourblind-safe", "Colourblind-safe",
      "Okabe-Ito palette, hue is never the only signal",
      "default",
      { "#0072b2", "#cc79a7", "#009e73", "#d55e00", "#56b4e9",
        "none", "#e69f00" },
      "{user}@{host} {cwd} {git} {status}", "❯",
      CRUSH_ICONS_NERD, NULL, KEEP3 },
    { "mono-typewriter", "Mono typewriter",
      "no colour, no icons, $ arrow: the focus look",
      "mono", { NULL }, "{cwd_short} {git} {status}", "$",
      CRUSH_ICONS_NONE, "none", KEEP3 },
    { "plain-fast", "Plain & fast",
      "the reset button: mono, no icons, no extras",
      "mono", { NULL }, "{cwd_short} {git} {status}", "$",
      CRUSH_ICONS_NONE, "none", 0, 0, 0 },
};
#define NIDENTITY \
    (int)(sizeof(identity_presets) / sizeof(identity_presets[0]))

/* ------------------------------------------------------------------ */
/* Extras: managed snippets in startup.crush                           */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *id;      /* marker id; never changes once shipped */
    const char *name;
    const char *desc;
    const char *snippet; /* exact lines written to startup.crush */
} Extra;

static const Extra extras[] = {
    { "useful-aliases", "Extra: useful aliases",
      "ll, la, l, cls",
      "alias ll='ls -la'\nalias la='ls -A'\nalias l='ls -CF'\n"
      "alias cls='clear'\n" },
    /* The "atalhos-git" id is written into users' startup files;
     * renaming it would orphan installed blocks, so it stays. */
    { "atalhos-git", "Extra: git shortcuts",
      "gs, gd, gl, gp",
      "alias gs='git status'\nalias gd='git diff'\n"
      "alias gl='git log --oneline -10'\nalias gp='git pull'\n" },
    { "navigation", "Extra: fast navigation",
      ".., ..., home",
      "alias ..='cd ..'\nalias ...='cd ../..'\nalias home='cd ~'\n" },
    { "extract", "Extra: extract archives",
      "extract / x unpack tar archives",
      "alias extract='tar -xf'\nalias x='tar -xf'\n" },
    { "man-pages", "Extra: coloured man pages",
      "man pages through less with colour kept",
      "export MANPAGER='less -R'\nexport LESS='-R'\n" },
    { "copypath", "Extra: copypath",
      "print the current folder path, ready to copy",
      "alias copypath='pwd'\n" },
    { "sudo-note", "Extra: sudo reminder",
      "a note in startup.crush (no alias installed)",
      "# Tip: press Esc Esc in crush to re-run the last command\n"
      "# with sudo in front of it, if your editor supports it.\n" },
};
#define NEXTRAS (int)(sizeof(extras) / sizeof(extras[0]))

/* Listing fine-tuning categories (Files & icons). */
static const char *const listing_cat_labels[] = {
    "Directory", "Executable", "Symlink", "Code",
    "Image", "Archive", "Document",
};
static const char *const listing_cat_keys[] = {
    "color_dir", "color_exec", "color_link", "color_code",
    "color_image", "color_archive", "color_doc",
};
#define NLISTING_CATS 7

static const char *const font_recommendations[] = {
    "JetBrainsMono Nerd Font", "FiraCode Nerd Font",
    "Hack Nerd Font", "MesloLGS NF",
    "CaskaydiaCove Nerd Font", "IosevkaTerm Nerd Font",
};
#define NFONTS \
    (int)(sizeof(font_recommendations) / sizeof(font_recommendations[0]))

static const char *icons_name(int mode)
{
    switch (mode) {
    case CRUSH_ICONS_NERD: return "nerd";
    case CRUSH_ICONS_UNICODE: return "unicode";
    case CRUSH_ICONS_NONE: return "none";
    default: return "auto";
    }
}


/* ------------------------------------------------------------------ */
/* File helpers: mkdir -p, atomic write, read whole file               */
/* ------------------------------------------------------------------ */

static int mkdir_p(const char *dir)
{
    if (!dir || !*dir)
        return -1;
    char *tmp = xstrdup(dir);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/')
        tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                free(tmp);
                return -1;
            }
            *p = '/';
        }
    }
    int rc = (mkdir(tmp, 0755) == 0 || errno == EEXIST) ? 0 : -1;
    free(tmp);
    return rc;
}

/**
 * Write content to path via a temp file + rename (same directory).
 * The temp file is created O_EXCL with a pid+counter name (never
 * following a pre-planted symlink), fsynced before the rename so a
 * crash cannot leave an empty config behind, and given the mode of
 * the file it replaces (0644 for a new file).
 */
static int write_file_atomic_inner(const char *path,
                                   const char *content);

static int write_file_atomic(const char *path, const char *content)
{
    /* A symlinked config/startup file keeps its link: write the
     * target (resolved), like history saving does, instead of
     * replacing the symlink with a regular file. The inner call
     * does not resolve again (realpath of a plain file is itself,
     * which would recurse forever). */
    struct stat lst;
    if (lstat(path, &lst) == 0 && S_ISLNK(lst.st_mode)) {
        char *resolved = realpath(path, NULL);
        if (resolved) {
            int rc = write_file_atomic_inner(resolved, content);
            free(resolved);
            return rc;
        }
    }
    return write_file_atomic_inner(path, content);
}

static int write_file_atomic_inner(const char *path,
                                   const char *content)
{
    static int counter = 0;
    char *tmp_path = NULL;
    int fd = -1;
    for (int attempt = 0; attempt < 100 && fd < 0; attempt++) {
        StrBuf tmp = {0};
        sb_printf(&tmp, "%s.tmp%ld.%d", path, (long)getpid(), counter++);
        free(tmp_path);
        tmp_path = sb_steal(&tmp);
        fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST)
            break;
    }
    if (fd < 0) {
        free(tmp_path);
        return -1;
    }
    struct stat st;
    mode_t mode = stat(path, &st) == 0 ? (st.st_mode & 0777) : 0644;
    fchmod(fd, mode);

    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp_path);
        free(tmp_path);
        return -1;
    }
    int ok = fputs(content, f) >= 0;
    if (ok && fflush(f) != 0)
        ok = 0;
    if (ok && fsync(fileno(f)) != 0)
        ok = 0;
    if (fclose(f) != 0)   /* always closed, even after a write error */
        ok = 0;
    if (ok && rename(tmp_path, path) != 0)
        ok = 0;
    if (ok) {
        /* Durability: fsync the directory so the rename itself
         * survives a crash, not just the file contents. */
        char *dir = xstrdup(path);
        char *slash = strrchr(dir, '/');
        if (slash == dir)
            slash[1] = '\0';
        else if (slash)
            *slash = '\0';
        else
            snprintf(dir, strlen(path) + 1, ".");
        int dfd = open(dir, O_RDONLY | O_CLOEXEC);
        if (dfd >= 0) {
            if (fsync(dfd) != 0)
                ok = 0;
            close(dfd);
        }
        free(dir);
    }
    if (!ok)
        unlink(tmp_path);
    free(tmp_path);
    return ok ? 0 : -1;
}

/* NULL when the file is missing, unreadable, not a regular file
 * (a FIFO would block fopen forever) or absurdly large. Callers
 * that would overwrite the path must check existence separately:
 * NULL does not mean "safe to replace". */
#define READ_WHOLE_MAX (16u * 1024u * 1024u)
static char *read_whole_file(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size > (off_t)READ_WHOLE_MAX)
        return NULL;
    FILE *f = fopen(path, "re"); /* CLOEXEC */
    if (!f)
        return NULL;
    StrBuf b = {0};
    char chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        sb_putn(&b, chunk, got);
        if (b.len > READ_WHOLE_MAX)
            break;
    }
    int bad = ferror(f) || b.len > READ_WHOLE_MAX;
    fclose(f);
    if (bad) {
        sb_free(&b);
        return NULL;
    }
    return sb_steal(&b);
}

static int file_exists(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0;
}

static char *config_json_path(void)
{
    char *dir = config_dir();
    char *path = path_join(dir, "config.json");
    free(dir);
    return path;
}

/** startup.crush path, via the core API when it is linked in. */
static char *startup_path(void)
{
    if (config_startup_path)
        return config_startup_path();
    char *dir = config_dir();
    char *path = path_join(dir, "startup.crush");
    free(dir);
    return path;
}

static char *legacy_startup_path(void)
{
    if (config_legacy_startup_path)
        return config_legacy_startup_path();
    char *dir = config_dir();
    char *path = path_join(dir, "config.crush");
    free(dir);
    return path;
}

static int no_config_env(void)
{
    return config_no_config_env(); /* single definition, config.c */
}

/* ------------------------------------------------------------------ */
/* Minimal JSON reading (unknown-key preservation, managed keys)       */
/* ------------------------------------------------------------------ */

static void sb_put_json_string(StrBuf *b, const char *s)
{
    sb_putc(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': sb_puts(b, "\\\""); break;
        case '\\': sb_puts(b, "\\\\"); break;
        case '\n': sb_puts(b, "\\n"); break;
        case '\r': sb_puts(b, "\\r"); break;
        case '\t': sb_puts(b, "\\t"); break;
        default:
            if (*p < 0x20)
                sb_printf(b, "\\u%04x", *p);
            else
                sb_putc(b, (char)*p);
        }
    }
    sb_putc(b, '"');
}

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

/** Skip a JSON string at p (p[0] == '"'); NULL if unterminated. */
static const char *skip_json_string(const char *p)
{
    for (p++; *p; p++) {
        if (*p == '\\' && p[1])
            p++;
        else if (*p == '"')
            return p + 1;
    }
    return NULL;
}

/** Skip one JSON value; returns pointer past it or NULL on error. */
static const char *skip_json_value(const char *p)
{
    p = skip_ws(p);
    if (*p == '"')
        return skip_json_string(p);
    if (*p == '{' || *p == '[') {
        char open = *p, close = (*p == '{') ? '}' : ']';
        int depth = 0;
        for (; *p; p++) {
            if (*p == '"') {
                p = skip_json_string(p);
                if (!p)
                    return NULL;
                p--; /* loop increment moves past the quote */
            } else if (*p == open) {
                depth++;
            } else if (*p == close) {
                if (--depth == 0)
                    return p + 1;
            }
        }
        return NULL;
    }
    const char *start = p;
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
        p++;
    return p > start ? p : NULL;
}

static int is_known_key(const char *key, const char *const *known)
{
    for (int i = 0; known[i]; i++)
        if (strcmp(key, known[i]) == 0)
            return 1;
    return 0;
}

/* Keys the configurator rewrites, per object. Anything else found
 * in the existing file -- top level or nested inside one of these
 * objects -- is preserved verbatim on save. */
static const char *const known_top_keys[] = {
    "theme", "prompt", "colors", "history", "jobs", "completion",
    "editor", "listing", "font", "trace", NULL
};
static const char *const known_prompt_keys[] = {
    "format", "symbol", "show_exit_code", "show_git",
    "duration_over_ms", "distro", "colors", NULL
};
static const char *const known_color_keys[] = {
    "cwd", "git", "ok", "error", "user", "host", "time", "ghost", NULL
};
static const char *const known_history_keys[] = {
    "file", "max_entries", "ignore_dups", NULL
};
static const char *const known_jobs_keys[] = { "report_deaths", NULL };
static const char *const known_completion_keys[] = { "enabled", NULL };
static const char *const known_editor_keys[] = {
    "autosuggestions", "syntax_highlighting", NULL
};
static const char *const known_listing_keys[] = {
    "icons", "listing_colors", "builtin_ls", "dirs_first",
    "export_ls_colors", "color_dir", "color_exec",
    "color_link", "color_code", "color_image", "color_archive",
    "color_doc", NULL
};
static const char *const known_font_keys[] = { "font_family",
                                               "name", NULL };

/**
 * Collect unknown `"key": value` entries from the JSON object at
 * @p obj (pointing at '{'), verbatim, into @p out (each already
 * comma-prefixed for appending inside the rewritten object, at the
 * given indent). @return 1 if the object was parseable, 0 if not.
 */
static int collect_unknown_keys(const char *obj, StrBuf *out,
                                const char *const *known,
                                const char *indent)
{
    const char *p = skip_ws(obj);
    if (*p != '{')
        return 0;
    p = skip_ws(p + 1);
    if (*p == '}')
        return 1;
    for (;;) {
        if (*p != '"')
            return 0;
        const char *key_start = p;
        const char *key_end = skip_json_string(p);
        if (!key_end)
            return 0;
        char *key = xstrndup(key_start + 1,
                             (size_t)(key_end - key_start - 2));
        p = skip_ws(key_end);
        if (*p != ':') {
            free(key);
            return 0;
        }
        const char *value_end = skip_json_value(p + 1);
        if (!value_end) {
            free(key);
            return 0;
        }
        if (!is_known_key(key, known)) {
            sb_printf(out, ",\n%s", indent);
            sb_putn(out, key_start, (size_t)(value_end - key_start));
        }
        free(key);
        p = skip_ws(value_end);
        if (*p == ',') {
            p = skip_ws(p + 1);
            continue;
        }
        return *p == '}';
    }
}

/** Value start of top-level "key" in a JSON object, or NULL. */
static const char *find_top_value(const char *json, const char *want)
{
    const char *p = skip_ws(json);
    if (*p != '{')
        return NULL;
    p = skip_ws(p + 1);
    if (*p == '}')
        return NULL;
    for (;;) {
        if (*p != '"')
            return NULL;
        const char *key_start = p;
        const char *key_end = skip_json_string(p);
        if (!key_end)
            return NULL;
        char *key = xstrndup(key_start + 1,
                             (size_t)(key_end - key_start - 2));
        p = skip_ws(key_end);
        if (*p != ':') {
            free(key);
            return NULL;
        }
        const char *value = skip_ws(p + 1);
        const char *value_end = skip_json_value(value);
        if (!value_end) {
            free(key);
            return NULL;
        }
        int match = strcmp(key, want) == 0;
        free(key);
        if (match)
            return value;
        p = skip_ws(value_end);
        if (*p != ',')
            return NULL;
        p = skip_ws(p + 1);
    }
}

/** Preserved unknown sub-keys of one nested object ("" if none). */
static char *collect_nested_unknown(const char *json, const char *section,
                                    const char *const *known,
                                    int *malformed)
{
    const char *value = find_top_value(json, section);
    if (!value || *value != '{')
        return xstrdup("");
    StrBuf out = {0};
    if (!collect_unknown_keys(value, &out, known, "    ")) {
        *malformed = 1;
        sb_free(&out);
        return xstrdup("");
    }
    return sb_steal(&out);
}

/* ------------------------------------------------------------------ */
/* Draft state                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    char *theme;
    char *format;
    char *symbol;
    char *colors[NCOLORS];       /* 7 theme colours + ghost */
    char *distro;                /* "auto", "none", an id, or a glyph */
    char *font_family;           /* "" when unset */
    char *listing_spec[NLISTING_CATS]; /* "" = theme/default colour */
    int show_exit_code, show_git, report_deaths, completion;
    int autosuggestions, syntax_highlighting, listing_colors;
    int builtin_ls, dirs_first, export_ls_colors;
    int listing_icons;           /* CrushIconMode */
    int icons_ascii;             /* unicode mode, ascii glyphs */
    int duration_over_ms;
    int history_max;
} Draft;

/* Draft-aware name: unicode + the ascii flag is "ascii". */
static const char *draft_icons_name(const Draft *d)
{
    if (d->listing_icons == CRUSH_ICONS_UNICODE && d->icons_ascii)
        return "ascii";
    return icons_name(d->listing_icons);
}

static void draft_defaults(Draft *d)
{
    memset(d, 0, sizeof(*d));
    const CrushTheme *t = &crush_themes(NULL)[0];
    d->theme = xstrdup(t->name);
    d->format = xstrdup("{cwd} {git} {status}");
    d->symbol = xstrdup("❯");
    for (int i = 0; i < NTHEME_COLORS; i++)
        d->colors[i] = xstrdup(t->colors[i]);
    d->colors[COL_GHOST] = xstrdup("bright-black");
    d->distro = xstrdup("auto");
    d->font_family = xstrdup("");
    for (int i = 0; i < NLISTING_CATS; i++)
        d->listing_spec[i] = xstrdup("");
    d->show_exit_code = 1;
    d->show_git = 1;
    d->report_deaths = 1;
    d->completion = 1;
    d->autosuggestions = 1;
    d->syntax_highlighting = 1;
    d->listing_colors = 1;
    d->builtin_ls = 1;
    d->dirs_first = 1;
    d->export_ls_colors = 1;
    d->listing_icons = CRUSH_ICONS_AUTO;
    d->duration_over_ms = 2000;
    d->history_max = 5000;
}

/**
 * Starting draft: the live configuration (g_cfg) and nothing else.
 * config.c is the only reader of config.json; every key the draft
 * edits has a Config field, so the TUI can never disagree with
 * the shell about the current value (CRUSH_NO_CONFIG semantics,
 * scoped/flat aliases, defaults). The g_cfg.theme guard keeps a
 * hypothetical call before config_load() on the defaults instead
 * of zeroed toggles; every real entry path loads config first.
 */
static void draft_from_globals(Draft *d)
{
    draft_defaults(d);
    if (!g_cfg.theme)
        return;
    set_owned(&d->theme, g_cfg.theme);
    if (g_cfg.prompt_format)
        set_owned(&d->format, g_cfg.prompt_format);
    if (g_cfg.symbol)
        set_owned(&d->symbol, g_cfg.symbol);
    const char *cols[NCOLORS] = {
        g_cfg.color_cwd, g_cfg.color_git, g_cfg.color_ok,
        g_cfg.color_err, g_cfg.color_user, g_cfg.color_host,
        g_cfg.color_time, g_cfg.color_ghost,
    };
    for (int i = 0; i < NCOLORS; i++)
        if (cols[i])
            set_owned(&d->colors[i], cols[i]);
    if (g_cfg.distro)
        set_owned(&d->distro, g_cfg.distro);
    if (g_cfg.font_family)
        set_owned(&d->font_family, g_cfg.font_family);
    const char *specs[NLISTING_CATS] = {
        g_cfg.listing_color_dir, g_cfg.listing_color_exec,
        g_cfg.listing_color_link, g_cfg.listing_color_code,
        g_cfg.listing_color_image, g_cfg.listing_color_archive,
        g_cfg.listing_color_doc,
    };
    for (int i = 0; i < NLISTING_CATS; i++)
        if (specs[i])
            set_owned(&d->listing_spec[i], specs[i]);
    d->show_exit_code = g_cfg.show_exit_code;
    d->show_git = g_cfg.show_git;
    d->report_deaths = g_cfg.report_deaths;
    d->completion = g_cfg.completion;
    d->autosuggestions = g_cfg.autosuggestions;
    d->syntax_highlighting = g_cfg.syntax_highlighting;
    d->listing_colors = g_cfg.listing_colors;
    d->builtin_ls = g_cfg.builtin_ls;
    d->dirs_first = g_cfg.dirs_first;
    d->export_ls_colors = g_cfg.export_ls_colors;
    d->listing_icons = g_cfg.listing_icons;
    d->icons_ascii = g_cfg.listing_icons_ascii;
    d->duration_over_ms = g_cfg.duration_over_ms;
    if (g_cfg.history_max > 0)
        d->history_max = g_cfg.history_max;
}

static void draft_clone(Draft *dst, const Draft *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->theme = xstrdup(src->theme);
    dst->format = xstrdup(src->format);
    dst->symbol = xstrdup(src->symbol);
    for (int i = 0; i < NCOLORS; i++)
        dst->colors[i] = xstrdup(src->colors[i]);
    dst->distro = xstrdup(src->distro);
    dst->font_family = xstrdup(src->font_family);
    for (int i = 0; i < NLISTING_CATS; i++)
        dst->listing_spec[i] = xstrdup(src->listing_spec[i]);
    dst->show_exit_code = src->show_exit_code;
    dst->show_git = src->show_git;
    dst->report_deaths = src->report_deaths;
    dst->completion = src->completion;
    dst->autosuggestions = src->autosuggestions;
    dst->syntax_highlighting = src->syntax_highlighting;
    dst->listing_colors = src->listing_colors;
    dst->builtin_ls = src->builtin_ls;
    dst->dirs_first = src->dirs_first;
    dst->export_ls_colors = src->export_ls_colors;
    dst->listing_icons = src->listing_icons;
    dst->icons_ascii = src->icons_ascii;
    dst->duration_over_ms = src->duration_over_ms;
    dst->history_max = src->history_max;
}

static void draft_free(Draft *d)
{
    free(d->theme);
    free(d->format);
    free(d->symbol);
    for (int i = 0; i < NCOLORS; i++)
        free(d->colors[i]);
    free(d->distro);
    free(d->font_family);
    for (int i = 0; i < NLISTING_CATS; i++)
        free(d->listing_spec[i]);
    memset(d, 0, sizeof(*d));
}

/** Replace dst's contents with a copy of src. */
static void draft_assign(Draft *dst, const Draft *src)
{
    Draft tmp;
    draft_clone(&tmp, src);
    draft_free(dst);
    *dst = tmp;
}

static int draft_equal(const Draft *a, const Draft *b)
{
    if (strcmp(a->theme, b->theme) || strcmp(a->format, b->format) ||
        strcmp(a->symbol, b->symbol) || strcmp(a->distro, b->distro) ||
        strcmp(a->font_family, b->font_family))
        return 0;
    for (int i = 0; i < NCOLORS; i++)
        if (strcmp(a->colors[i], b->colors[i]))
            return 0;
    for (int i = 0; i < NLISTING_CATS; i++)
        if (strcmp(a->listing_spec[i], b->listing_spec[i]))
            return 0;
    return a->show_exit_code == b->show_exit_code &&
           a->show_git == b->show_git &&
           a->report_deaths == b->report_deaths &&
           a->completion == b->completion &&
           a->autosuggestions == b->autosuggestions &&
           a->syntax_highlighting == b->syntax_highlighting &&
           a->listing_colors == b->listing_colors &&
           a->builtin_ls == b->builtin_ls &&
           a->dirs_first == b->dirs_first &&
           a->export_ls_colors == b->export_ls_colors &&
           a->listing_icons == b->listing_icons &&
           a->icons_ascii == b->icons_ascii &&
           a->duration_over_ms == b->duration_over_ms &&
           a->history_max == b->history_max;
}

/** Push the draft into the live globals (prompt/config state). */
static void draft_apply(const Draft *d)
{
    set_owned(&g_cfg.theme, d->theme);
    set_owned(&g_cfg.prompt_format, d->format);
    set_owned(&g_cfg.symbol, d->symbol);
    set_owned(&g_cfg.color_cwd, d->colors[COL_CWD]);
    set_owned(&g_cfg.color_git, d->colors[COL_GIT]);
    set_owned(&g_cfg.color_ok, d->colors[COL_OK]);
    set_owned(&g_cfg.color_err, d->colors[COL_ERR]);
    set_owned(&g_cfg.color_user, d->colors[COL_USER]);
    set_owned(&g_cfg.color_host, d->colors[COL_HOST]);
    set_owned(&g_cfg.color_time, d->colors[COL_TIME]);
    set_owned(&g_cfg.color_ghost, d->colors[COL_GHOST]);
    g_cfg.show_exit_code = d->show_exit_code;
    g_cfg.show_git = d->show_git;
    g_cfg.report_deaths = d->report_deaths;
    g_cfg.completion = d->completion;
    g_cfg.autosuggestions = d->autosuggestions;
    g_cfg.syntax_highlighting = d->syntax_highlighting;
    g_cfg.listing_colors = d->listing_colors;
    g_cfg.listing_icons = (CrushIconMode)d->listing_icons;
    g_cfg.listing_icons_ascii = d->icons_ascii;
    g_cfg.builtin_ls = d->builtin_ls;
    g_cfg.dirs_first = d->dirs_first;
    g_cfg.export_ls_colors = d->export_ls_colors;
    set_owned(&g_cfg.distro, d->distro);
    set_owned(&g_cfg.font_family, d->font_family);
    set_owned(&g_cfg.listing_color_dir, d->listing_spec[0]);
    set_owned(&g_cfg.listing_color_exec, d->listing_spec[1]);
    set_owned(&g_cfg.listing_color_link, d->listing_spec[2]);
    set_owned(&g_cfg.listing_color_code, d->listing_spec[3]);
    set_owned(&g_cfg.listing_color_image, d->listing_spec[4]);
    set_owned(&g_cfg.listing_color_archive, d->listing_spec[5]);
    set_owned(&g_cfg.listing_color_doc, d->listing_spec[6]);
    g_cfg.duration_over_ms = d->duration_over_ms;
    g_cfg.history_max = d->history_max;
}

static void draft_apply_theme(Draft *d, int theme_idx)
{
    const CrushTheme *t = &crush_themes(NULL)[theme_idx];
    set_owned(&d->theme, t->name);
    for (int i = 0; i < NTHEME_COLORS; i++)
        set_owned(&d->colors[i], t->colors[i]);
}

static void draft_apply_identity(Draft *d, const IdentityPreset *p)
{
    if (p->theme) {
        int idx = theme_index_of(p->theme);
        if (idx >= 0)
            draft_apply_theme(d, idx);
        else
            set_owned(&d->theme, p->theme);
    }
    if (p->colors[0])
        for (int i = 0; i < NTHEME_COLORS; i++)
            set_owned(&d->colors[i], p->colors[i]);
    set_owned(&d->format, p->format);
    set_owned(&d->symbol, p->symbol);
    if (p->icons >= 0) {
        d->listing_icons = p->icons;
        d->icons_ascii = 0;
    }
    if (p->distro)
        set_owned(&d->distro, p->distro);
    if (p->autosuggestions >= 0)
        d->autosuggestions = p->autosuggestions;
    if (p->syntax_highlighting >= 0)
        d->syntax_highlighting = p->syntax_highlighting;
    if (p->listing_colors >= 0)
        d->listing_colors = p->listing_colors;
}

/** A preset is [applied] only when every key it sets still matches. */
static int identity_is_applied(const Draft *d, const IdentityPreset *p)
{
    Draft want;
    draft_clone(&want, d);
    draft_apply_identity(&want, p);
    int same = draft_equal(d, &want);
    draft_free(&want);
    return same;
}

static int theme_is_applied(const Draft *d, int theme_idx)
{
    const CrushTheme *t = &crush_themes(NULL)[theme_idx];
    if (strcmp(d->theme, t->name) != 0)
        return 0;
    for (int i = 0; i < NTHEME_COLORS; i++)
        if (strcmp(d->colors[i], t->colors[i]) != 0)
            return 0; /* theme chosen but a colour was tweaked */
    return 1;
}

/* ------------------------------------------------------------------ */
/* Saving config.json, preserving unknown keys                         */
/* ------------------------------------------------------------------ */

/**
 * Persist the draft as config.json. Known keys are written at
 * their current values (history file/ignore-dups and trace ride
 * along from g_cfg untouched); unknown keys of an existing file
 * are preserved verbatim, at the top level and nested inside the
 * known objects. A malformed existing file is copied to
 * config.json.bak first instead of being silently destroyed.
 * @return malloc'd path on success, NULL on failure (errno kept).
 */
static char *save_config_json(const Draft *d)
{
    char *dir = config_dir();
    if (mkdir_p(dir) != 0) {
        free(dir);
        return NULL;
    }
    free(dir);
    char *path = config_json_path();

    StrBuf preserved = {0};
    char *keep_prompt = xstrdup("");
    char *keep_colors = xstrdup("");
    char *keep_history = xstrdup("");
    char *keep_jobs = xstrdup("");
    char *keep_completion = xstrdup("");
    char *keep_editor = xstrdup("");
    char *keep_listing = xstrdup("");
    char *keep_font = xstrdup("");
    char *existing = read_whole_file(path);
    if (!existing && file_exists(path)) {
        /* Present but unreadable / not regular / too large:
         * refuse rather than silently replacing it. */
        free(preserved.buf);
        free(keep_prompt); free(keep_colors); free(keep_history);
        free(keep_jobs); free(keep_completion); free(keep_editor);
        free(keep_listing); free(keep_font);
        free(path);
        errno = EACCES;
        return NULL;
    }
    if (existing) {
        const char *p = skip_ws(existing);
        int malformed = 0;
        if (*p == '\0') {
            /* empty file: nothing to preserve */
        } else if (*p != '{' ||
                   !collect_unknown_keys(existing, &preserved,
                                         known_top_keys, "  ")) {
            malformed = 1;
        } else {
            free(keep_prompt);
            free(keep_colors);
            free(keep_history);
            free(keep_jobs);
            free(keep_completion);
            free(keep_editor);
            free(keep_listing);
            free(keep_font);
            keep_prompt = collect_nested_unknown(
                existing, "prompt", known_prompt_keys, &malformed);
            keep_colors = collect_nested_unknown(
                existing, "colors", known_color_keys, &malformed);
            keep_history = collect_nested_unknown(
                existing, "history", known_history_keys, &malformed);
            keep_jobs = collect_nested_unknown(
                existing, "jobs", known_jobs_keys, &malformed);
            keep_completion = collect_nested_unknown(
                existing, "completion", known_completion_keys, &malformed);
            keep_editor = collect_nested_unknown(
                existing, "editor", known_editor_keys, &malformed);
            keep_listing = collect_nested_unknown(
                existing, "listing", known_listing_keys, &malformed);
            keep_font = collect_nested_unknown(
                existing, "font", known_font_keys, &malformed);
        }
        if (malformed) {
            /* Never silently destroy a file we cannot parse: keep
             * a copy next to the new one. */
            StrBuf bak = {0};
            sb_printf(&bak, "%s.bak", path);
            char *bak_path = sb_steal(&bak);
            int bak_rc = write_file_atomic(bak_path, existing);
            free(bak_path);
            if (bak_rc != 0) {
                /* The backup is the only copy of the malformed
                 * original: if it cannot be kept, do not save. */
                sb_free(&preserved);
                free(keep_prompt); free(keep_colors);
                free(keep_history); free(keep_jobs);
                free(keep_completion); free(keep_editor);
                free(keep_listing); free(keep_font);
                free(existing);
                free(path);
                return NULL;
            }
            sb_free(&preserved);
            keep_prompt[0] = keep_colors[0] = keep_history[0] = '\0';
            keep_jobs[0] = keep_completion[0] = keep_editor[0] = '\0';
            keep_listing[0] = keep_font[0] = '\0';
        }
        free(existing);
    }
    char *extra = sb_steal(&preserved);

    StrBuf b = {0};
    sb_puts(&b, "{\n  \"theme\": ");
    sb_put_json_string(&b, d->theme);
    sb_puts(&b, ",\n  \"prompt\": {\n    \"format\": ");
    sb_put_json_string(&b, d->format);
    sb_puts(&b, ",\n    \"symbol\": ");
    sb_put_json_string(&b, d->symbol);
    sb_puts(&b, ",\n    \"distro\": ");
    sb_put_json_string(&b, d->distro);
    sb_printf(&b,
              ",\n    \"show_exit_code\": %s,\n    \"show_git\": %s,\n"
              "    \"duration_over_ms\": %d%s\n  },\n  \"colors\": {",
              d->show_exit_code ? "true" : "false",
              d->show_git ? "true" : "false",
              d->duration_over_ms, keep_prompt);
    for (int i = 0; i < NCOLORS; i++) {
        sb_printf(&b, "%s\n    \"%s\": ", i ? "," : "", color_labels[i]);
        sb_put_json_string(&b, d->colors[i]);
    }
    sb_printf(&b, "%s\n  },\n  \"editor\": {\n"
                  "    \"autosuggestions\": %s,\n"
                  "    \"syntax_highlighting\": %s%s\n  },",
              keep_colors,
              d->autosuggestions ? "true" : "false",
              d->syntax_highlighting ? "true" : "false", keep_editor);
    sb_puts(&b, "\n  \"listing\": {\n    \"icons\": ");
    sb_put_json_string(&b, draft_icons_name(d));
    sb_printf(&b, ",\n    \"listing_colors\": %s,"
                  "\n    \"builtin_ls\": %s,"
                  "\n    \"dirs_first\": %s,"
                  "\n    \"export_ls_colors\": %s",
              d->listing_colors ? "true" : "false",
              d->builtin_ls ? "true" : "false",
              d->dirs_first ? "true" : "false",
              d->export_ls_colors ? "true" : "false");
    for (int i = 0; i < NLISTING_CATS; i++) {
        if (!d->listing_spec[i][0])
            continue; /* theme/default colour: write no override */
        sb_printf(&b, ",\n    \"%s\": ", listing_cat_keys[i]);
        sb_put_json_string(&b, d->listing_spec[i]);
    }
    sb_printf(&b, "%s\n  },", keep_listing);
    if (d->font_family[0]) {
        sb_puts(&b, "\n  \"font\": {\n    \"font_family\": ");
        sb_put_json_string(&b, d->font_family);
        sb_printf(&b, "%s\n  },", keep_font);
    } else if (keep_font[0]) {
        /* keep_font entries are comma-prefixed; drop the first. */
        sb_printf(&b, "\n  \"font\": {%s\n  },",
                  keep_font[0] == ',' ? keep_font + 1 : keep_font);
    }
    sb_puts(&b, "\n  \"history\": {");
    int hist_first = 1;
    if (g_cfg.history_file) {
        sb_puts(&b, "\n    \"file\": ");
        sb_put_json_string(&b, g_cfg.history_file);
        hist_first = 0;
    }
    sb_printf(&b, "%s\n    \"max_entries\": %d,\n"
                  "    \"ignore_dups\": %s%s\n  },",
              hist_first ? "" : ",", d->history_max,
              g_cfg.history_ignore_dups ? "true" : "false",
              keep_history);
    sb_printf(&b,
              "\n  \"jobs\": { \"report_deaths\": %s%s },"
              "\n  \"completion\": { \"enabled\": %s%s },"
              "\n  \"trace\": %s",
              d->report_deaths ? "true" : "false", keep_jobs,
              d->completion ? "true" : "false", keep_completion,
              g_cfg.trace ? "true" : "false");
    sb_puts(&b, extra);
    sb_puts(&b, "\n}\n");
    free(extra);
    free(keep_prompt);
    free(keep_colors);
    free(keep_history);
    free(keep_jobs);
    free(keep_completion);
    free(keep_editor);
    free(keep_listing);
    free(keep_font);

    char *content = sb_steal(&b);
    int rc = write_file_atomic(path, content);
    free(content);
    if (rc != 0) {
        free(path);
        return NULL;
    }
    return path;
}

/** Is the existing config.json present but unparseable? */
static int config_json_malformed(void)
{
    char *path = config_json_path();
    char *existing = read_whole_file(path);
    free(path);
    if (!existing)
        return 0;
    const char *p = skip_ws(existing);
    int bad = 0;
    if (*p != '\0') {
        StrBuf sink = {0};
        bad = *p != '{' ||
              !collect_unknown_keys(existing, &sink, known_top_keys, "  ");
        sb_free(&sink);
    }
    free(existing);
    return bad;
}

/* ------------------------------------------------------------------ */
/* startup.crush: ensure (template/migration), state, extras           */
/* ------------------------------------------------------------------ */

static const char *fallback_template(void)
{
    return "# crush startup file: runs on every interactive start\n"
           "# and on `crush reload`. Aliases and exports live here.\n"
           "#\n"
           "# export EDITOR=nvim\n"
           "# alias ll='ls -la'\n"
           "# alias gs='git status'\n"
           "# alias ..='cd ..'\n";
}

/**
 * Make sure startup.crush exists, via the core API when linked,
 * else locally with the same rules: never overwrite, migrate a
 * legacy config.crush verbatim behind a header, honour
 * CRUSH_NO_CONFIG. Returns 0 when the file exists afterwards.
 */
static int ensure_startup(ConfigStartupState *state_out)
{
    if (config_ensure_startup)
        return config_ensure_startup(state_out);
    ConfigStartupState state = CONFIG_STARTUP_EXISTING;
    int rc = 0;
    char *path = startup_path();
    char *legacy = legacy_startup_path();
    if (no_config_env()) {
        state = CONFIG_STARTUP_DISABLED;
    } else if (file_exists(path)) {
        state = file_exists(legacy) ? CONFIG_STARTUP_LEGACY_IGNORED
                                     : CONFIG_STARTUP_EXISTING;
    } else {
        char *dir = config_dir();
        if (mkdir_p(dir) != 0) {
            state = CONFIG_STARTUP_FAILED;
            rc = -1;
        }
        free(dir);
        if (rc == 0) {
            char *old = read_whole_file(legacy);
            StrBuf content = {0};
            if (old) {
                sb_printf(&content,
                          "# Migrated by crush from %s (kept as a "
                          "backup).\n# startup.crush is the file crush "
                          "runs now.\n\n%s",
                          legacy, old);
                state = CONFIG_STARTUP_MIGRATED;
            } else {
                sb_puts(&content, fallback_template());
                state = CONFIG_STARTUP_CREATED;
            }
            char *text = sb_steal(&content);
            /* O_EXCL create: a racing crush wins, we just report
             * the file as existing. */
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                          0644);
            if (fd < 0 && errno == EEXIST) {
                state = CONFIG_STARTUP_EXISTING;
            } else if (fd < 0) {
                state = CONFIG_STARTUP_FAILED;
                rc = -1;
            } else {
                FILE *f = fdopen(fd, "w");
                if (!f || fputs(text, f) < 0) {
                    if (f)
                        fclose(f);
                    else
                        close(fd);
                    unlink(path);
                    state = CONFIG_STARTUP_FAILED;
                    rc = -1;
                } else if (fclose(f) != 0) {
                    unlink(path);
                    state = CONFIG_STARTUP_FAILED;
                    rc = -1;
                }
            }
            free(text);
            free(old);
        }
    }
    free(path);
    free(legacy);
    if (state_out)
        *state_out = state;
    return rc;
}

static ConfigStartupState startup_state(void)
{
    if (config_startup_state)
        return config_startup_state();
    if (no_config_env())
        return CONFIG_STARTUP_DISABLED;
    char *path = startup_path();
    char *legacy = legacy_startup_path();
    int has_new = file_exists(path);
    int has_old = file_exists(legacy);
    free(path);
    free(legacy);
    if (has_new)
        return has_old ? CONFIG_STARTUP_LEGACY_IGNORED
                       : CONFIG_STARTUP_EXISTING;
    return has_old ? CONFIG_STARTUP_LEGACY_ONLY : CONFIG_STARTUP_MISSING;
}

static const char *startup_state_text(ConfigStartupState s)
{
    switch (s) {
    case CONFIG_STARTUP_EXISTING: return "exists, runs at startup";
    case CONFIG_STARTUP_CREATED: return "created from the template";
    case CONFIG_STARTUP_MIGRATED:
        return "migrated from config.crush (legacy file kept)";
    case CONFIG_STARTUP_LEGACY_IGNORED:
        return "exists; legacy config.crush runs first, then this";
    case CONFIG_STARTUP_DISABLED:
        return "disabled by CRUSH_NO_CONFIG";
    case CONFIG_STARTUP_FAILED: return "could not be created";
    case CONFIG_STARTUP_MISSING:
        return "does not exist yet (Enter creates it)";
    case CONFIG_STARTUP_LEGACY_ONLY:
        return "only legacy config.crush exists (Enter migrates it)";
    }
    return "";
}

static void extra_markers(const char *id, char *start, size_t ssz,
                          char *end, size_t esz)
{
    snprintf(start, ssz, "# >>> crush config: %s >>>", id);
    snprintf(end, esz, "# <<< crush config: %s <<<", id);
}

static int extra_in_file(const Extra *e, const char *path)
{
    char *content = read_whole_file(path);
    if (!content)
        return 0;
    char start[128], end[128];
    extra_markers(e->id, start, sizeof(start), end, sizeof(end));
    int found = strstr(content, start) != NULL;
    free(content);
    return found;
}

/** Installed in startup.crush, or still in legacy config.crush. */
static int extra_is_installed(const Extra *e)
{
    char *path = startup_path();
    int found = extra_in_file(e, path);
    free(path);
    if (!found) {
        char *legacy = legacy_startup_path();
        found = extra_in_file(e, legacy);
        free(legacy);
    }
    return found;
}

/** Append the managed block to startup.crush (ensuring it first). */
static int extra_install(const Extra *e)
{
    if (ensure_startup(NULL) != 0)
        return -1;
    char *path = startup_path();
    if (extra_in_file(e, path)) {
        free(path);
        return 0;
    }
    char *content = read_whole_file(path);
    if (!content) {
        if (file_exists(path)) {
            free(path);
            errno = EACCES;
            return -1; /* never replace what we cannot read */
        }
        content = xstrdup("");
    }
    char start[128], end[128];
    extra_markers(e->id, start, sizeof(start), end, sizeof(end));
    StrBuf out = {0};
    sb_puts(&out, content);
    size_t len = strlen(content);
    if (len > 0 && content[len - 1] != '\n')
        sb_putc(&out, '\n');
    if (len > 0)
        sb_putc(&out, '\n'); /* blank line before our block */
    sb_printf(&out, "%s\n%s%s\n", start, e->snippet, end);
    char *new_content = sb_steal(&out);
    int rc = write_file_atomic(path, new_content);
    free(new_content);
    free(content);
    free(path);
    return rc;
}

/**
 * Undo an extra's live definitions in this session: aliases and
 * exports from its snippet that still hold exactly the snippet
 * value. A name the user redefined after installing is theirs and
 * stays; the config_load() that follows removal re-runs startup,
 * so the user's own lines elsewhere win again. Standalone
 * `crush config` has an empty alias table: a harmless no-op.
 */
static void extra_undo_live(const Extra *e)
{
    char *copy = xstrdup(e->snippet);
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        int is_alias = strncmp(line, "alias ", 6) == 0;
        int is_export = strncmp(line, "export ", 7) == 0;
        if (!is_alias && !is_export)
            continue;
        char *name = line + (is_alias ? 6 : 7);
        char *eq = strchr(name, '=');
        if (!eq || eq == name)
            continue;
        *eq = '\0';
        char *value = eq + 1;
        size_t vlen = strlen(value);
        if (vlen >= 2 && value[0] == '\'' && value[vlen - 1] == '\'') {
            value[vlen - 1] = '\0';
            value++;
        }
        if (is_alias) {
            const char *live = alias_get(name);
            if (live && strcmp(live, value) == 0)
                alias_unset(name);
        } else {
            const char *live = getenv(name);
            if (live && strcmp(live, value) == 0)
                unsetenv(name);
        }
    }
    free(copy);
}

/** Cut the managed block from every startup file that holds it
 *  (startup.crush and a legacy config.crush can both carry it --
 *  e.g. installed before a migration, then installed again).
 *  The user's own lines are never touched; removing never
 *  creates a file. On full removal the extra's live aliases /
 *  exports are undone in this session (extra_undo_live). */
static int extra_remove(const Extra *e)
{
    int removed_any = 0;
    for (int which = 0; which < 2; which++) {
        char *path = which == 0 ? startup_path()
                                : legacy_startup_path();
        char *content = read_whole_file(path);
        if (!content) {
            int exists = file_exists(path);
            free(path);
            if (exists)
                return -1; /* cannot verify/remove: do not claim */
            continue;
        }
        char start[128], end[128];
        extra_markers(e->id, start, sizeof(start), end, sizeof(end));
        char *block_start = strstr(content, start);
        if (!block_start) {
            free(content);
            free(path);
            continue;
        }
        char *block_end = strstr(block_start, end);
        if (!block_end) { /* broken block: leave the file alone */
            free(content);
            free(path);
            return -1;
        }
        block_end += strlen(end);
        if (*block_end == '\n')
            block_end++;
        char *cut = block_start;
        if (cut - content >= 2 && cut[-1] == '\n' && cut[-2] == '\n')
            cut--; /* also eat the blank line we added */
        StrBuf out = {0};
        sb_putn(&out, content, (size_t)(cut - content));
        sb_puts(&out, block_end);
        char *new_content = sb_steal(&out);
        int rc = write_file_atomic(path, new_content);
        free(new_content);
        free(content);
        free(path);
        if (rc != 0)
            return -1;
        removed_any = 1;
    }
    if (removed_any && !extra_is_installed(e))
        extra_undo_live(e);
    return 0; /* not installed anywhere: no-op */
}

/* ------------------------------------------------------------------ */
/* Icons resolution + preview rendering                                */
/* ------------------------------------------------------------------ */

/** Resolve the draft icon mode, via the core when linked. */
static CrushIconMode resolve_icons(const Draft *d)
{
    if (listing_resolve_icons)
        return listing_resolve_icons((CrushIconMode)d->listing_icons);
    const char *env = getenv("CRUSH_ICONS");
    if (env && *env) {
        if (strcmp(env, "nerd") == 0) return CRUSH_ICONS_NERD;
        if (strcmp(env, "unicode") == 0) return CRUSH_ICONS_UNICODE;
        if (strcmp(env, "none") == 0) return CRUSH_ICONS_NONE;
    }
    if (getenv("CRUSH_NO_ICONS"))
        return CRUSH_ICONS_NONE;
    if (d->listing_icons != CRUSH_ICONS_AUTO)
        return (CrushIconMode)d->listing_icons;
    const char *term = getenv("TERM");
    if (!term || strcmp(term, "dumb") == 0)
        return CRUSH_ICONS_NONE;
    const char *nerd = getenv("CRUSH_NERD_FONT");
    if (nerd && strcmp(nerd, "0") == 0)
        return CRUSH_ICONS_UNICODE;
    return CRUSH_ICONS_NERD;
}

/** The distro the draft selects: NULL for none/undetected. A
 *  custom glyph choice is reported through @p custom ("crab"
 *  renders as the crab, exactly as prompt.c does). */
static const Distro *draft_distro(const Draft *d, const char **custom)
{
    *custom = NULL;
    if (strcmp(d->distro, "none") == 0)
        return NULL;
    if (strcmp(d->distro, "auto") == 0)
        return detect_distro();
    if (strcmp(d->distro, "crab") == 0) {
        *custom = "\U0001F980"; /* crab */
        return NULL;
    }
    const Distro *dist = distro_by_id(d->distro);
    if (!dist)
        *custom = d->distro; /* literal glyph typed by hand */
    return dist;
}

/** Distro logo text for the preview, honouring the icon mode:
 *  nerd glyph, badge only when explicitly chosen, else empty. */
static char *distro_logo_text(const Draft *d)
{
    const char *custom;
    const Distro *dist = draft_distro(d, &custom);
    CrushIconMode icons = resolve_icons(d);
    StrBuf out = {0};
    if (custom) {
        /* A custom glyph / crab is text, not an icon: shown even
         * with icons=none, as in the real prompt. */
        sb_put_colored(&out, d->colors[COL_CWD], custom);
    } else if (dist) {
        int explicit_choice = strcmp(d->distro, "auto") != 0;
        if (icons == CRUSH_ICONS_NERD)
            sb_put_colored(&out, dist->brand, dist->glyph);
        else if (icons == CRUSH_ICONS_UNICODE && explicit_choice)
            sb_put_colored(&out, dist->brand, dist->badge);
        /* auto + unicode and icons=none show no badge. */
    }
    return sb_steal(&out);
}

static char *cwd_icon_text(const Draft *d)
{
    CrushIconMode icons = resolve_icons(d);
    if (icons == CRUSH_ICONS_NONE)
        return xstrdup("");
    /* The sample cwd is a git repository folder. */
    const char *glyph = icons == CRUSH_ICONS_NERD ? "\ue5fb"
                        : d->icons_ascii          ? "@"
                                                  : "⎇";
    StrBuf out = {0};
    sb_put_colored(&out, "#f05033", glyph);
    return sb_steal(&out);
}

/**
 * Render the draft prompt with example segments (~/projects/crush,
 * branch main, ...) so cwd/git/status always show, even outside a
 * repository. @p status is the fake last exit code (0 or 1).
 */
static char *render_preview_prompt(const Draft *d, int status)
{
    const char *user = getenv("USER");
    if (!user || !*user)
        user = "you";
    char host[64] = "machine";
    if (gethostname(host, sizeof(host)) == 0) {
        host[sizeof(host) - 1] = '\0';
        char *dot = strchr(host, '.');
        if (dot)
            *dot = '\0';
        if (!*host)
            snprintf(host, sizeof(host), "machine");
    }
    char timestr[16] = "20:16";
    time_t now = time(NULL);
    struct tm tmv;
    if (localtime_r(&now, &tmv))
        strftime(timestr, sizeof(timestr), "%H:%M", &tmv);

    char *logo = distro_logo_text(d);
    char *cwd_icon = cwd_icon_text(d);
    const char *custom;
    const Distro *dist = draft_distro(d, &custom);
    const char *distro_name = dist ? dist->name : "";

    struct { const char *name, *text; int color; int raw; } segs[] = {
        { "cwd", "~/projects/crush", COL_CWD, 0 },
        { "cwd_short", "crush", COL_CWD, 0 },
        { "cwd_icon", cwd_icon, -1, 1 },
        { "git", d->show_git ? "(main)" : "", COL_GIT, 0 },
        { "git_status", "", COL_GIT, 0 },
        { "user", user, COL_USER, 0 },
        { "host", host, COL_HOST, 0 },
        { "time", timestr, COL_TIME, 0 },
        { "status", d->symbol, status == 0 ? COL_OK : COL_ERR, 0 },
        { "exit_code", (status && d->show_exit_code) ? "[1]" : "", -1, 0 },
        { "duration", "took 3.2s", -1, 0 },
        { "jobs", "[1 job]", -1, 0 },
        { "distro", logo, -1, 1 },
        { "os", logo, -1, 1 },
        { "distro_name", distro_name, COL_CWD, 0 },
        { "venv", "", -1, 0 },
        { "newline", "\n", -1, 0 },
    };

    StrBuf out = {0};
    const char *fmt = d->format;
    int has_status = strstr(fmt, "{status}") != NULL;
    int has_exit = strstr(fmt, "{exit_code}") != NULL;
    if (!has_exit && status && d->show_exit_code)
        sb_puts(&out, "[1] ");

    const char *p = fmt;
    while (*p) {
        int matched = 0;
        if (*p == '{') {
            for (size_t i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
                size_t n = strlen(segs[i].name);
                if (strncmp(p + 1, segs[i].name, n) == 0 && p[1 + n] == '}') {
                    matched = 1;
                    p += n + 2;
                    if (!*segs[i].text) {
                        /* Vanished segment swallows a neighbour space. */
                        if (*p == ' ')
                            p++;
                        else if (out.len > 0 && out.buf[out.len - 1] == ' ')
                            out.buf[--out.len] = '\0';
                    } else if (segs[i].raw) {
                        sb_puts(&out, segs[i].text);
                    } else if (segs[i].color >= 0) {
                        sb_put_colored(&out, d->colors[segs[i].color],
                                       segs[i].text);
                    } else {
                        sb_puts(&out, segs[i].text);
                    }
                    break;
                }
            }
        }
        if (!matched) {
            sb_putc(&out, *p);
            p++;
        }
    }
    if (!has_status) {
        if (out.len > 0 && out.buf[out.len - 1] != ' ' &&
            out.buf[out.len - 1] != '\n')
            sb_putc(&out, ' ');
        sb_put_colored(&out, d->colors[status == 0 ? COL_OK : COL_ERR],
                       d->symbol);
    }
    if (out.len > 0 && out.buf[out.len - 1] != ' ' &&
        out.buf[out.len - 1] != '\n')
        sb_putc(&out, ' ');
    free(logo);
    free(cwd_icon);
    return sb_steal(&out);
}

/* Sample listing for the postcard: landmarks, a repo, code, image,
 * archive and an executable, so previews compare across themes. */
typedef struct {
    const char *name;
    ListingKind kind;
    int cat;          /* listing_spec index, or -1 */
    const char *nerd, *unicode, *color;
    int indicator;
} SampleEntry;

static const SampleEntry sample_entries[] = {
    { "Desktop",   LISTING_DIRECTORY, 0, "\uf108", "▭", "bold cyan", '/' },
    { "Documents", LISTING_DIRECTORY, 0, "\uf02d", "▤", "bold yellow", '/' },
    { "Downloads", LISTING_DIRECTORY, 0, "\uf019", "↓", "bold green", '/' },
    { "crush",     LISTING_DIRECTORY, 0, "\ue5fb", "⎇", "bold #f05033", '/' },
    { "deploy",    LISTING_EXECUTABLE, 1, "\uf120", "⚙", "bold green", '*' },
    { "backup.zip", LISTING_ARCHIVE, 5, "\uf1c6", "▩", "red", 0 },
    { "photo.png", LISTING_IMAGE, 4, "\uf03e", "▦", "magenta", 0 },
    { "main.c",    LISTING_CODE, 3, "\uf1c9", "✎", "yellow", 0 },
};
#define NSAMPLE (int)(sizeof(sample_entries) / sizeof(sample_entries[0]))

/** One sample entry, through the core listing renderer when it is
 *  linked -- draft_apply() has pushed the draft (category
 *  overrides and ascii flag included) into g_cfg, so the preview
 *  is exactly what `ls` will print -- else the local fallback. */
static char *format_sample_entry(const Draft *d, const SampleEntry *e)
{
    CrushIconMode icons = resolve_icons(d);
    int use_color = d->listing_colors && colors_on();
    int indicator = e->indicator == '/'
                        ? '/'
                        : (icons == CRUSH_ICONS_NONE ? e->indicator : 0);
    const char *override =
        e->cat >= 0 && d->listing_spec[e->cat][0]
            ? d->listing_spec[e->cat]
            : NULL;
    if (listing_format_name) {
        char *text = listing_format_name(e->name, e->name, e->kind,
                                         icons, use_color, indicator,
                                         NULL);
        if (text)
            return text;
    }
    StrBuf out = {0};
    const char *color = override ? override : e->color;
    char plain[128];
    const char *icon = icons == CRUSH_ICONS_NERD    ? e->nerd
                       : icons == CRUSH_ICONS_UNICODE ? e->unicode
                                                      : "";
    if (*icon)
        snprintf(plain, sizeof(plain), "%s %s%c", icon, e->name,
                 indicator ? indicator : '\0');
    else
        snprintf(plain, sizeof(plain), "%s%c", e->name,
                 indicator ? indicator : '\0');
    if (use_color)
        sb_put_colored(&out, color, plain);
    else
        sb_puts(&out, plain);
    return sb_steal(&out);
}

/* ------------------------------------------------------------------ */
/* Terminal handling (raw mode, alternate screen, always restored)     */
/* ------------------------------------------------------------------ */

static struct termios saved_termios;
static volatile sig_atomic_t term_active = 0;
static volatile sig_atomic_t got_winch = 0;
static struct sigaction saved_sigterm, saved_sighup, saved_sigwinch;
static int have_saved_handlers = 0;

static void term_restore(void)
{
    if (!term_active)
        return;
    term_active = 0;
    /* Show cursor, leave alternate screen, restore termios. Only
     * async-signal-safe calls: this also runs from on_fatal_signal. */
    const char *seq = "\033[?25h\033[?1049l";
    ssize_t ignored = write(STDOUT_FILENO, seq, strlen(seq));
    (void)ignored;
    tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
}

/** term_restore() plus putting the previous signal handlers back,
 *  so the configurator leaves no trace in the calling process. */
static void term_leave(void)
{
    term_restore();
    if (have_saved_handlers) {
        sigaction(SIGTERM, &saved_sigterm, NULL);
        sigaction(SIGHUP, &saved_sighup, NULL);
        sigaction(SIGWINCH, &saved_sigwinch, NULL);
        have_saved_handlers = 0;
    }
}

static void on_fatal_signal(int sig)
{
    /* Do not _exit here: inside the shell that would skip history
     * saving and cleanup. Flag it (the shared g_terminate_sig);
     * read_key() wakes with EINTR, the loop breaks, the terminal
     * and handlers are restored, unsaved draft changes roll back,
     * and the caller exits with 128 + sig. */
    g_terminate_sig = sig;
}

static void on_winch(int sig)
{
    (void)sig;
    got_winch = 1;
}

static int term_enter(void)
{
    if (tcgetattr(STDIN_FILENO, &saved_termios) != 0)
        return -1;
    struct termios raw = saved_termios;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0)
        return -1;
    term_active = 1;
    static int atexit_registered = 0;
    if (!atexit_registered) {
        atexit(term_restore);
        atexit_registered = 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_fatal_signal;
    sigaction(SIGTERM, &sa, &saved_sigterm);
    sigaction(SIGHUP, &sa, &saved_sighup);
    sa.sa_handler = on_winch;
    sa.sa_flags = 0; /* no SA_RESTART: read() wakes up to redraw */
    sigaction(SIGWINCH, &sa, &saved_sigwinch);
    have_saved_handlers = 1;

    /* Alternate screen + hide cursor (shown again in text edit). */
    fputs("\033[?1049h\033[?25l", stdout);
    fflush(stdout);
    return 0;
}

static void term_size(int *rows, int *cols)
{
    struct winsize ws;
    *rows = 24;
    *cols = 80;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_row > 0)
            *rows = ws.ws_row;
        if (ws.ws_col > 0)
            *cols = ws.ws_col;
    }
}

/* ------------------------------------------------------------------ */
/* Key input                                                           */
/* ------------------------------------------------------------------ */

enum {
    KEY_NONE = -1, KEY_UP = -2, KEY_DOWN = -3, KEY_LEFT = -4,
    KEY_RIGHT = -5, KEY_HOME = -6, KEY_END = -7, KEY_PGUP = -8,
    KEY_PGDN = -9, KEY_ESC = -10, KEY_DELETE = -11, KEY_SHIFT_TAB = -12,
    KEY_EOF = -13
};

/** Read one key: a byte value, or a negative KEY_* code. */
static int read_key(void)
{
    unsigned char c;
    ssize_t n;
    do {
        n = read(STDIN_FILENO, &c, 1);
    } while (n < 0 && errno == EINTR && !got_winch &&
             !g_terminate_sig);
    if (g_terminate_sig)
        return KEY_EOF; /* main loop breaks and rolls back */
    if (n == 0)
        return KEY_EOF; /* terminal went away: do not spin on it */
    if (n < 0)
        return KEY_NONE; /* interrupted (resize): just redraw */
    if (c != '\033')
        return c;

    /* Escape alone, or a sequence? Wait briefly for the rest. */
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
    if (poll(&pfd, 1, 30) <= 0)
        return KEY_ESC;
    unsigned char seq[32];
    if (read(STDIN_FILENO, &seq[0], 1) != 1)
        return KEY_ESC;
    if (seq[0] == 'O') { /* SS3: arrows/Home/End on some terminals */
        if (read(STDIN_FILENO, &seq[1], 1) != 1)
            return KEY_ESC;
        switch (seq[1]) {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
        default: return KEY_NONE;
        }
    }
    if (seq[0] != '[')
        return KEY_ESC; /* Alt+key etc.: treat as Esc */
    int len = 0;
    while (len < (int)sizeof(seq) - 1) {
        if (read(STDIN_FILENO, &seq[len], 1) != 1)
            return KEY_ESC;
        unsigned char ch = seq[len++];
        if (ch >= 0x40 && ch <= 0x7e)
            break; /* final byte */
    }
    char final = (char)seq[len - 1];
    int num = 0;
    for (int i = 0; i < len - 1; i++)
        if (seq[i] >= '0' && seq[i] <= '9')
            num = num * 10 + (seq[i] - '0');
    switch (final) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case 'Z': return KEY_SHIFT_TAB;
    case '~':
        switch (num) {
        case 1: case 7: return KEY_HOME;
        case 4: case 8: return KEY_END;
        case 3: return KEY_DELETE;
        case 5: return KEY_PGUP;
        case 6: return KEY_PGDN;
        default: return KEY_NONE;
        }
    default: return KEY_NONE;
    }
}

/* ------------------------------------------------------------------ */
/* UI state and the section model                                      */
/* ------------------------------------------------------------------ */

enum {
    SEC_LOOK, SEC_PROMPT, SEC_FILES, SEC_FONT, SEC_SHORTCUTS,
    SEC_BEHAVIOUR, SEC_STARTUP, NSECTIONS
};

static const char *const section_names[NSECTIONS] = {
    "Look", "Prompt", "Files & icons", "Font",
    "Shortcuts", "Behaviour", "Startup",
};

typedef enum { MODE_SECTION, MODE_CHOOSER, MODE_EDIT, MODE_CONFIRM,
               MODE_HELP, MODE_SEARCH } Mode;
typedef enum { CH_COLOR, CH_FORMAT, CH_SYMBOL, CH_DISTRO, CH_ICONS,
               CH_FONT } ChooserKind;
typedef enum { EDIT_FORMAT, EDIT_SYMBOL, EDIT_DISTRO, EDIT_FONT,
               EDIT_COLOR } EditTarget;

#define MAX_SEARCH 160
#define MAX_UNDO 20

typedef struct {
    Draft draft;   /* what the preview shows */
    Draft saved;   /* last state known to be on disk */
    Draft snapshot; /* draft before catalogue/font browsing preview */
    Draft undo[MAX_UNDO];
    int undo_len;
    Mode mode;
    int section;
    int sel[NSECTIONS];
    int offset[NSECTIONS];
    int previewing;        /* browsing Look/Font: draft is a preview */
    int extra_installed[NEXTRAS];
    int first_run;
    int malformed_json;
    int show_preview;      /* `p` overlay on compact terminals */
    /* chooser */
    ChooserKind ch_kind;
    int ch_color;          /* prompt colour idx, or listing cat + 100 */
    int ch_sel, ch_offset;
    int ch_custom_row;
    Draft ch_snapshot;
    /* text edit */
    EditTarget edit_target;
    char edit_buf[512];
    int edit_cursor;
    Draft edit_snapshot;
    /* search */
    char search_buf[128];
    int search_sel, search_offset;
    int search_sec[MAX_SEARCH], search_row[MAX_SEARCH], search_count;
    /* status */
    char status[640];
    int save_failed;
    ConfiguratorResult *result;
} Ui;

static void ui_set_status(Ui *ui, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void ui_set_status(Ui *ui, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ui->status, sizeof(ui->status), fmt, ap);
    va_end(ap);
}

static int ui_dirty(const Ui *ui)
{
    return !draft_equal(&ui->draft, &ui->saved);
}

/** Dirty for quit purposes: a pure browsing preview over a saved
 *  snapshot is not unsaved work. */
static int ui_effectively_dirty(const Ui *ui)
{
    if (ui->previewing && draft_equal(&ui->snapshot, &ui->saved))
        return 0;
    return ui_dirty(ui);
}

static void ui_push_undo(Ui *ui)
{
    if (ui->undo_len == MAX_UNDO) {
        draft_free(&ui->undo[0]);
        memmove(&ui->undo[0], &ui->undo[1],
                sizeof(Draft) * (MAX_UNDO - 1));
        ui->undo_len--;
    }
    draft_clone(&ui->undo[ui->undo_len++], &ui->draft);
}

static void ui_refresh_extras(Ui *ui)
{
    for (int i = 0; i < NEXTRAS; i++)
        ui->extra_installed[i] = extra_is_installed(&extras[i]);
}

/** Save the draft to config.json; update saved snapshot + status. */
static int ui_save(Ui *ui)
{
    char *path = save_config_json(&ui->draft);
    if (!path) {
        ui->save_failed = 1;
        ui_set_status(ui, "✗ Could not save: %s — draft kept, s retries.",
                      strerror(errno));
        return -1;
    }
    draft_assign(&ui->saved, &ui->draft);
    ui->save_failed = 0;
    ui->malformed_json = 0;
    if (ui->result)
        ui->result->config_saved = 1;
    ui_set_status(ui, "✓ Saved to %s%s", path,
                  g_interactive
                      ? " — already live in this shell."
                      : " — the next crush opens like this.");
    free(path);
    return 0;
}

/* Row counts / headers ------------------------------------------------ */

static int section_row_count(int sec)
{
    switch (sec) {
    case SEC_LOOK:
        return 1 + NIDENTITY + 1 + nthemes() + 1 + NPROMPT_PRESETS;
    case SEC_PROMPT: return 8 + NCOLORS;
    case SEC_FILES: return 6 + NLISTING_CATS + 1;
    case SEC_FONT: return 12;
    case SEC_SHORTCUTS: return NEXTRAS;
    case SEC_BEHAVIOUR: return 5;
    case SEC_STARTUP: return 7;
    }
    return 0;
}

static int row_is_header(int sec, int idx)
{
    switch (sec) {
    case SEC_LOOK:
        return idx == 0 || idx == 1 + NIDENTITY ||
               idx == 1 + NIDENTITY + 1 + nthemes();
    case SEC_PROMPT: return idx == 7;
    case SEC_FILES: return idx == 5;
    case SEC_FONT:
        return idx != 2 && idx != 3 && idx != 4 && idx != 6;
    case SEC_STARTUP: return idx != 4;
    default: return 0;
    }
}

/* Look row decoding: identity presets, then themes, then prompt
 * presets. Returns kind 0/1/2 and the index within its group. */
static int look_decode(int idx, int *sub)
{
    if (idx >= 1 && idx < 1 + NIDENTITY) {
        *sub = idx - 1;
        return 0;
    }
    int theme_start = 1 + NIDENTITY + 1;
    if (idx >= theme_start && idx < theme_start + nthemes()) {
        *sub = idx - theme_start;
        return 1;
    }
    *sub = idx - (theme_start + nthemes() + 1);
    return 2;
}

/** Plain label of a row (search, rendering). */
static void row_label(Ui *ui, int sec, int idx, char *buf, size_t bufsz)
{
    (void)ui;
    buf[0] = '\0';
    switch (sec) {
    case SEC_LOOK: {
        if (idx == 0) { snprintf(buf, bufsz, "Identity presets"); return; }
        if (idx == 1 + NIDENTITY) { snprintf(buf, bufsz, "Themes"); return; }
        if (idx == 1 + NIDENTITY + 1 + nthemes()) {
            snprintf(buf, bufsz, "Prompt presets");
            return;
        }
        int sub, kind = look_decode(idx, &sub);
        if (kind == 0)
            snprintf(buf, bufsz, "%s", identity_presets[sub].name);
        else if (kind == 1)
            snprintf(buf, bufsz, "Theme: %s",
                     crush_themes(NULL)[sub].name);
        else
            snprintf(buf, bufsz, "%s", prompt_presets[sub].name);
        return;
    }
    case SEC_PROMPT: {
        static const char *const names[] = {
            "Format preset", "Format", "Symbol", "Distro logo",
            "Show error code", "Show git branch", "Duration threshold",
            "Prompt colours",
        };
        if (idx < 8)
            snprintf(buf, bufsz, "%s", names[idx]);
        else
            snprintf(buf, bufsz, "Colour · %s",
                     color_names[idx - 8]);
        return;
    }
    case SEC_FILES:
        if (idx == 0) snprintf(buf, bufsz, "Icon set");
        else if (idx == 1) snprintf(buf, bufsz, "Listing colours");
        else if (idx == 2) snprintf(buf, bufsz, "Built-in ls");
        else if (idx == 3) snprintf(buf, bufsz, "Folders first");
        else if (idx == 4) snprintf(buf, bufsz, "Export LS_COLORS");
        else if (idx == 5) snprintf(buf, bufsz, "File colours");
        else if (idx < 6 + NLISTING_CATS)
            snprintf(buf, bufsz, "%s colour",
                     listing_cat_labels[idx - 6]);
        else
            snprintf(buf, bufsz, "Reset file colours to theme");
        return;
    case SEC_FONT:
        switch (idx) {
        case 0: snprintf(buf, bufsz, "Font & icons — can you see "
                                      "these symbols correctly?"); break;
        case 1: snprintf(buf, bufsz, "glyph self-test"); break;
        case 2: snprintf(buf, bufsz, "Yes, they look right"); break;
        case 3: snprintf(buf, bufsz, "I see boxes — use simple symbols");
            break;
        case 4: snprintf(buf, bufsz, "No symbols at all"); break;
        case 5: snprintf(buf, bufsz, "Recommended Nerd Fonts"); break;
        case 6: snprintf(buf, bufsz, "Preferred font family"); break;
        case 7: snprintf(buf, bufsz, "Setting for your terminal"); break;
        case 8: snprintf(buf, bufsz, "terminal snippet"); break;
        case 9: snprintf(buf, bufsz, "install hint"); break;
        case 11: snprintf(buf, bufsz, "installed Nerd Fonts (fc-list)");
            break;
        default: snprintf(buf, bufsz, "the terminal owns the font");
            break;
        }
        return;
    case SEC_SHORTCUTS:
        snprintf(buf, bufsz, "%s", extras[idx].name);
        return;
    case SEC_BEHAVIOUR: {
        static const char *const names[] = {
            "Ghost autosuggestions", "Syntax highlighting",
            "Tab completion", "Report finished jobs", "History size",
        };
        snprintf(buf, bufsz, "%s", names[idx]);
        return;
    }
    case SEC_STARTUP:
        switch (idx) {
        case 0: snprintf(buf, bufsz, "config.json (declarative)"); break;
        case 1: snprintf(buf, bufsz, "startup.crush (principal)"); break;
        case 2: snprintf(buf, bufsz, "startup state"); break;
        case 3: snprintf(buf, bufsz, "config.crush (legacy)"); break;
        case 4: snprintf(buf, bufsz, "Create / migrate startup.crush");
            break;
        case 5: snprintf(buf, bufsz, "installed extras"); break;
        default: snprintf(buf, bufsz, "editing"); break;
        }
        return;
    }
}

/** One-line description / search keywords for a row. */
static const char *row_desc(int sec, int idx)
{
    switch (sec) {
    case SEC_LOOK: {
        if (row_is_header(sec, idx))
            return "catalogue look theme preset identity";
        int sub, kind = look_decode(idx, &sub);
        if (kind == 0)
            return identity_presets[sub].desc;
        if (kind == 1)
            return theme_desc(sub);
        return prompt_presets[sub].desc;
    }
    case SEC_PROMPT:
        if (idx == 3) return "distro logo arch pop ubuntu symbol identity";
        if (idx == 2) return "arrow symbol glyph crab distro";
        if (idx >= 8) return "colour color palette swatch";
        return "prompt format placeholder";
    case SEC_FILES:
        if (idx == 0) return "icons nerd unicode none font glyphs ls";
        if (idx >= 6) return "file colour color ls listing palette";
        return "ls listing colours icons";
    case SEC_FONT:
        return "font nerd glyphs boxes terminal kitty alacritty "
               "wezterm ghostty foot icons";
    case SEC_SHORTCUTS:
        return extras[idx].desc;
    case SEC_BEHAVIOUR:
        return "editor ghost highlighting completion jobs history toggle";
    case SEC_STARTUP:
        return "startup.crush config.crush legacy create migrate file";
    }
    return "";
}

/* Font section text --------------------------------------------------- */

/** The exact font setting for the detected terminal, as two lines
 *  (comment + setting), or generic guidance when unknown. */
static void terminal_snippet(const Draft *d, char *line1, size_t s1,
                             char *line2, size_t s2)
{
    const char *font = d->font_family[0] ? d->font_family
                                         : "JetBrainsMono Nerd Font";
    if (getenv("KITTY_WINDOW_ID")) {
        snprintf(line1, s1, "# ~/.config/kitty/kitty.conf");
        snprintf(line2, s2, "font_family %s", font);
    } else if (getenv("ALACRITTY_WINDOW_ID") || getenv("ALACRITTY_LOG")) {
        snprintf(line1, s1, "# ~/.config/alacritty/alacritty.toml  [font]");
        snprintf(line2, s2, "normal = { family = \"%s\" }", font);
    } else if (getenv("WEZTERM_PANE")) {
        snprintf(line1, s1, "-- ~/.config/wezterm/wezterm.lua");
        snprintf(line2, s2, "font = wezterm.font(\"%s\")", font);
    } else if (getenv("GHOSTTY_RESOURCES_DIR")) {
        snprintf(line1, s1, "# ~/.config/ghostty/config");
        snprintf(line2, s2, "font-family = %s", font);
    } else if (getenv("FOOT_TERMINAL") || getenv("FOOT_VERSION")) {
        snprintf(line1, s1, "# ~/.config/foot/foot.ini  [main]");
        snprintf(line2, s2, "font=%s:size=12", font);
    } else if (getenv("KONSOLE_VERSION")) {
        snprintf(line1, s1, "# Konsole profile: Settings > Edit Profile");
        snprintf(line2, s2, "Font=%s,12", font);
    } else if (getenv("VTE_VERSION")) {
        snprintf(line1, s1, "# GNOME Terminal / Ptyxis: Preferences > Font");
        snprintf(line2, s2, "choose \"%s\" there (crush cannot set it)",
                 font);
    } else if (getenv("WT_SESSION")) {
        snprintf(line1, s1, "// Windows Terminal settings.json");
        snprintf(line2, s2, "\"font\": { \"face\": \"%s\" }", font);
    } else {
        const char *prog = getenv("TERM_PROGRAM");
        snprintf(line1, s1, "# your terminal%s%s preferences > font",
                 prog ? " (" : "", prog ? prog : "");
        if (prog) {
            size_t len = strlen(line1);
            snprintf(line1 + len, s1 - len, ")");
        }
        snprintf(line2, s2, "set the font to \"%s\", size 11-13", font);
    }
}

/* Installed Nerd Font families via fontconfig, cached: the Font
 * section lists what is actually on the machine (acceptance
 * P0-13) instead of only recommending names. Absent fontconfig
 * or no Nerd Font is reported plainly, never as an error. The
 * command is fixed (no user input) and runs at most once. */
static const char *installed_nerd_fonts(void)
{
    static char buf[512];
    static int done = 0;
    if (done)
        return buf;
    done = 1;
    snprintf(buf, sizeof(buf),
             "Installed Nerd Fonts: none found via fc-list");
    FILE *f = popen("fc-list : family 2>/dev/null", "r");
    if (!f)
        return buf;
    char line[512];
    char found[384] = "";
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        /* Family list is comma-separated; keep the first family. */
        char *comma = strchr(line, ',');
        if (comma)
            *comma = '\0';
        int nerd = 0;
        for (const char *q = line; *q && !nerd; q++)
            if (strncasecmp(q, "nerd", 4) == 0)
                nerd = 1;
        if (!nerd || !*line || strstr(found, line))
            continue;
        if (count >= 4)
            continue;
        size_t used = strlen(found);
        snprintf(found + used, sizeof(found) - used, "%s%.80s",
                 count ? ", " : "", line);
        count++;
    }
    pclose(f);
    if (count)
        snprintf(buf, sizeof(buf), "Installed Nerd Fonts: %s",
                 found);
    return buf;
}

static const char *font_install_hint(void)
{
    const Distro *dist = detect_distro();
    if (!dist)
        return "Install via your package manager or nerdfonts.com, "
               "then select it in your terminal and restart it.";
    if (strcmp(dist->id, "arch") == 0 ||
        strcmp(dist->id, "manjaro") == 0 ||
        strcmp(dist->id, "endeavouros") == 0)
        return "On Arch: ttf-jetbrains-mono-nerd (pacman), then "
               "select it in your terminal and restart it.";
    if (strcmp(dist->id, "debian") == 0 ||
        strcmp(dist->id, "ubuntu") == 0 ||
        strcmp(dist->id, "pop") == 0 ||
        strcmp(dist->id, "linuxmint") == 0)
        return "On Debian/Ubuntu/Pop: fonts-jetbrains-mono plus the "
               "Nerd Fonts release, then select it in your terminal.";
    if (strcmp(dist->id, "fedora") == 0)
        return "On Fedora: jetbrains-mono-fonts plus the Nerd Fonts "
               "release, then select it in your terminal.";
    return "Install via your package manager or nerdfonts.com, "
           "then select it in your terminal and restart it.";
}

/* ------------------------------------------------------------------ */
/* Drawing helpers                                                     */
/* ------------------------------------------------------------------ */

/** Visible width in terminal columns; ANSI escapes count as zero. */
static int visible_width(const char *s)
{
    int w = 0;
    const char *p = s;
    while (*p) {
        if (*p == '\033' && p[1] == '[') {
            p += 2;
            while (*p && !(*p >= 0x40 && *p <= 0x7e))
                p++;
            if (*p)
                p++;
        } else {
            const char *start = p;
            while (*p && *p != '\033')
                p++;
            w += utf8_width(start, (size_t)(p - start));
        }
    }
    return w;
}

/** Append one line to the frame, truncated to cols, cleared to EOL. */
static void frame_line(StrBuf *f, const char *line, int cols)
{
    int w = 0;
    const unsigned char *p = (const unsigned char *)line;
    while (*p) {
        if (*p == '\033' && p[1] == '[') {
            const unsigned char *start = p;
            p += 2;
            while (*p && !(*p >= 0x40 && *p <= 0x7e))
                p++;
            if (!*p)
                break;
            p++; /* final byte */
            sb_putn(f, (const char *)start, (size_t)(p - start));
            continue;
        }
        /* One code point (or one invalid byte), if it fits. */
        size_t len = 1;
        if ((*p & 0xE0) == 0xC0) len = 2;
        else if ((*p & 0xF0) == 0xE0) len = 3;
        else if ((*p & 0xF8) == 0xF0) len = 4;
        if (len > strlen((const char *)p))
            len = 1;
        int cw = utf8_width((const char *)p, len);
        if (w + cw > cols)
            break;
        w += cw;
        sb_putn(f, (const char *)p, len);
        p += len;
    }
    sb_puts(f, "\033[0m\033[K\r\n");
}

/** Append text padded with spaces to the given visible width. */
static void sb_put_padded(StrBuf *b, const char *text, int width)
{
    sb_puts(b, text);
    for (int w = visible_width(text); w < width; w++)
        sb_putc(b, ' ');
}

/** Wrap a selected row in reverse video, re-applying after resets. */
static char *highlight_row(const char *row)
{
    StrBuf b = {0};
    sb_puts(&b, "\033[7m");
    const char *p = row;
    const char *reset;
    while ((reset = strstr(p, "\033[0m")) != NULL) {
        sb_putn(&b, p, (size_t)(reset - p));
        sb_puts(&b, "\033[0m\033[7m");
        p = reset + 4;
    }
    sb_puts(&b, p);
    sb_puts(&b, "\033[0m");
    return sb_steal(&b);
}

/** Adjust a scroll offset so sel is inside a window of height rows. */
static int window_offset(int offset, int sel, int count, int rows)
{
    if (rows < 1)
        rows = 1;
    if (sel < offset)
        offset = sel;
    if (sel >= offset + rows)
        offset = sel - rows + 1;
    if (offset > count - rows)
        offset = count - rows;
    if (offset < 0)
        offset = 0;
    return offset;
}

static int ascii_decor(const Draft *d)
{
    return resolve_icons(d) == CRUSH_ICONS_NONE;
}

static const char *cursor_glyph(const Draft *d)
{
    return ascii_decor(d) ? ">" : "❯";
}

/** [applied] / [installed] / [available] badge; text always, so
 *  the state survives NO_COLOR and icons=none. */
static void sb_put_badge(StrBuf *b, const Draft *d, int applied,
                         const char *applied_word)
{
    if (applied) {
        sb_printf(b, "%s%s[%s]%s ", STY_GOOD,
                  ascii_decor(d) ? "" : "✓ ", applied_word, STY_RESET);
    } else {
        sb_printf(b, "%s%s[available]%s ", STY_DIM,
                  ascii_decor(d) ? "" : "○ ", STY_RESET);
    }
}

static void sb_put_toggle(StrBuf *b, int on, const char *key)
{
    if (on)
        sb_printf(b, "%s[x] on%s", STY_GOOD, STY_RESET);
    else
        sb_puts(b, "[ ] off");
    if (key)
        sb_printf(b, " %s(%s)%s", STY_DIM, key, STY_RESET);
}

/* Row rendering ------------------------------------------------------- */

static void row_render(Ui *ui, int sec, int idx, StrBuf *row)
{
    Draft *d = &ui->draft;
    char label[256];
    row_label(ui, sec, idx, label, sizeof(label));

    if (row_is_header(sec, idx)) {
        /* Section-specific header text. */
        char text[640];
        text[0] = '\0';
        if (sec == SEC_FONT) {
            char l1[256], l2[256];
            switch (idx) {
            case 0:
                snprintf(text, sizeof(text),
                         "Can you see these symbols correctly?");
                break;
            case 1: {
                const Distro *dist = detect_distro();
                snprintf(text, sizeof(text),
                         "    \uf07b  \uf02d  \uf019  \uf03e  \uf001  "
                         "\uf008  %s  \ue5fb  \uf120  \uf0c1",
                         dist ? dist->glyph : "\uf303");
                break;
            }
            case 5:
                snprintf(text, sizeof(text),
                         "Recommended: JetBrainsMono / FiraCode / Hack / "
                         "MesloLGS / CaskaydiaCove / IosevkaTerm Nerd Font, "
                         "size 11-13");
                break;
            case 7:
                snprintf(text, sizeof(text),
                         "Setting for your terminal (copy it there):");
                break;
            case 8:
                terminal_snippet(d, l1, sizeof(l1), l2, sizeof(l2));
                snprintf(text, sizeof(text), "    %s   %s", l1, l2);
                break;
            case 9:
                snprintf(text, sizeof(text), "%s", font_install_hint());
                break;
            case 11:
                snprintf(text, sizeof(text), "%s",
                         installed_nerd_fonts());
                break;
            default:
                snprintf(text, sizeof(text),
                         "Your terminal renders the font; crush cannot "
                         "install or detect it. Choosing a family only "
                         "remembers the name for the snippet above.");
                break;
            }
        } else if (sec == SEC_STARTUP) {
            char *path;
            switch (idx) {
            case 0:
                path = config_json_path();
                snprintf(text, sizeof(text), "Settings: %s", path);
                free(path);
                break;
            case 1:
                path = startup_path();
                snprintf(text, sizeof(text), "Startup:  %s", path);
                free(path);
                break;
            case 2:
                snprintf(text, sizeof(text), "State:    %s",
                         startup_state_text(startup_state()));
                break;
            case 3: {
                path = legacy_startup_path();
                snprintf(text, sizeof(text),
                         "Legacy:   %s (%s)", path,
                         file_exists(path)
                             ? "runs first; startup.crush wins "
                               "on conflicts"
                             : "absent");
                free(path);
                break;
            }
            case 5: {
                StrBuf names = {0};
                int any = 0;
                for (int i = 0; i < NEXTRAS; i++)
                    if (ui->extra_installed[i]) {
                        sb_printf(&names, "%s%s", any ? ", " : "",
                                  extras[i].id);
                        any = 1;
                    }
                char *joined = sb_steal(&names);
                snprintf(text, sizeof(text), "Extras installed: %s",
                         any ? joined : "none yet (see Shortcuts)");
                free(joined);
                break;
            }
            default:
                snprintf(text, sizeof(text),
                         "Edit startup.crush with any editor; "
                         "`crush reload` re-runs it. Extras live there "
                         "in marker blocks.");
                break;
            }
        } else {
            snprintf(text, sizeof(text), "%s", label);
        }
        sb_printf(row, "%s%s%s%s", STY_BOLD, STY_ACCENT, text, STY_RESET);
        return;
    }

    switch (sec) {
    case SEC_LOOK: {
        int sub, kind = look_decode(idx, &sub);
        sb_put_padded(row, label, 26);
        if (kind == 0) {
            const IdentityPreset *p = &identity_presets[sub];
            sb_put_badge(row, d, identity_is_applied(&ui->saved, p),
                         "applied");
            /* Swatches: the preset's colours at a glance. */
            Draft tmp;
            draft_clone(&tmp, &ui->saved);
            draft_apply_identity(&tmp, p);
            for (int i = 0; i < NTHEME_COLORS; i++)
                sb_put_colored(row, tmp.colors[i], "●");
            draft_free(&tmp);
            sb_printf(row, " %s%s%s", STY_DIM, p->desc, STY_RESET);
        } else if (kind == 1) {
            const CrushTheme *t = &crush_themes(NULL)[sub];
            sb_put_badge(row, d, theme_is_applied(&ui->saved, sub),
                         "applied");
            for (int i = 0; i < NTHEME_COLORS; i++)
                sb_put_colored(row, t->colors[i], "●");
            sb_printf(row, " %s%s%s", STY_DIM, theme_desc(sub),
                      STY_RESET);
        } else {
            const PromptPreset *p = &prompt_presets[sub];
            int applied = strcmp(ui->saved.format, p->format) == 0 &&
                          strcmp(ui->saved.symbol, p->symbol) == 0;
            sb_put_badge(row, d, applied, "applied");
            sb_printf(row, "%s%s%s", STY_DIM, p->desc, STY_RESET);
        }
        return;
    }
    case SEC_PROMPT:
        sb_put_padded(row, label, 30);
        switch (idx) {
        case 0: {
            const char *name = "custom";
            for (int i = 0; i < NFORMATS - 1; i++)
                if (strcmp(d->format, format_presets[i].format) == 0)
                    name = format_presets[i].label;
            sb_printf(row, "%s %s(Enter chooses)%s", name, STY_DIM,
                      STY_RESET);
            break;
        }
        case 1:
            sb_puts(row, d->format);
            break;
        case 2:
            sb_put_colored(row, d->colors[COL_OK], d->symbol);
            sb_printf(row, "  %s(←→: ❯ ➜ » $ λ distro-logo 🦀)%s",
                      STY_DIM, STY_RESET);
            break;
        case 3: {
            const char *custom;
            const Distro *dist = draft_distro(d, &custom);
            const Distro *detected = detect_distro();
            char *logo = distro_logo_text(d);
            if (strcmp(d->distro, "auto") == 0)
                sb_printf(row, "auto — %s %s detected",
                          detected ? detected->name : "no distro",
                          logo);
            else if (strcmp(d->distro, "none") == 0)
                sb_puts(row, "none");
            else if (dist)
                sb_printf(row, "%s %s%s%s", dist->name, logo,
                          detected && detected != dist
                              ? " (chosen; detected " : "",
                          detected && detected != dist
                              ? detected->name : "");
            else
                sb_printf(row, "custom glyph %s", d->distro);
            if (detected && dist && detected != dist &&
                strcmp(d->distro, "auto") != 0)
                sb_putc(row, ')');
            free(logo);
            break;
        }
        case 4: sb_put_toggle(row, d->show_exit_code, "show_exit_code");
            break;
        case 5: sb_put_toggle(row, d->show_git, "show_git"); break;
        case 6:
            if (d->duration_over_ms == 0)
                sb_puts(row, "always show duration");
            else
                sb_printf(row, "show \"took\" over %d ms",
                          d->duration_over_ms);
            sb_printf(row, " %s(←→ steps)%s", STY_DIM, STY_RESET);
            break;
        default: {
            int c = idx - 8;
            sb_put_colored(row, d->colors[c], "●");
            sb_printf(row, " %s %s(%s · %s)%s", d->colors[c], STY_DIM,
                      color_labels[c], color_hints[c], STY_RESET);
            break;
        }
        }
        return;
    case SEC_FILES:
        sb_put_padded(row, label, 30);
        if (idx == 0) {
            sb_printf(row, "%s", draft_icons_name(d));
            if (d->listing_icons == CRUSH_ICONS_AUTO)
                sb_printf(row, " %s(→ %s)%s", STY_DIM,
                          icons_name(resolve_icons(d)), STY_RESET);
            sb_printf(row, " %s(←→ cycles)%s", STY_DIM, STY_RESET);
        } else if (idx == 1) {
            sb_put_toggle(row, d->listing_colors, "listing_colors");
            sb_printf(row, " %s(colour ls by type)%s", STY_DIM,
                      STY_RESET);
        } else if (idx == 2) {
            sb_put_toggle(row, d->builtin_ls, "builtin_ls");
            sb_printf(row, " %s(pretty ls on terminals)%s", STY_DIM,
                      STY_RESET);
        } else if (idx == 3) {
            sb_put_toggle(row, d->dirs_first, "dirs_first");
            sb_printf(row, " %s(directories before files)%s", STY_DIM,
                      STY_RESET);
        } else if (idx == 4) {
            sb_put_toggle(row, d->export_ls_colors,
                          "export_ls_colors");
            sb_printf(row, " %s(for other tools)%s", STY_DIM,
                      STY_RESET);
        } else if (idx < 6 + NLISTING_CATS) {
            int cat = idx - 6;
            if (d->listing_spec[cat][0]) {
                sb_put_colored(row, d->listing_spec[cat], "●");
                sb_printf(row, " %s %s(%s)%s", d->listing_spec[cat],
                          STY_DIM, listing_cat_keys[cat], STY_RESET);
            } else {
                sb_printf(row, "%s● theme/default%s %s(%s)%s", STY_DIM,
                          STY_RESET, STY_DIM, listing_cat_keys[cat],
                          STY_RESET);
            }
        } else {
            sb_printf(row, "%s(Enter clears every override)%s", STY_DIM,
                      STY_RESET);
        }
        return;
    case SEC_FONT:
        sb_put_padded(row, label, 44);
        if (idx == 2)
            sb_printf(row, "%sicons: nerd%s", STY_DIM, STY_RESET);
        else if (idx == 3)
            sb_printf(row, "%sicons: unicode%s", STY_DIM, STY_RESET);
        else if (idx == 4)
            sb_printf(row, "%sicons: none%s", STY_DIM, STY_RESET);
        else
            sb_printf(row, "%s %s(remembered for snippets)%s",
                      d->font_family[0] ? d->font_family : "(not chosen)",
                      STY_DIM, STY_RESET);
        return;
    case SEC_SHORTCUTS: {
        const Extra *e = &extras[idx];
        sb_put_padded(row, label, 26);
        sb_put_badge(row, d, ui->extra_installed[idx], "installed");
        sb_printf(row, "%s%s%s", STY_DIM, e->desc, STY_RESET);
        return;
    }
    case SEC_BEHAVIOUR: {
        static const char *const keys[] = {
            "autosuggestions", "syntax_highlighting", "completion",
            "report_deaths", "max_entries",
        };
        static const char *const descs[] = {
            "ghost text from history, Right accepts",
            "colour the line as you type",
            "Tab completes commands and paths",
            "announce background jobs as they finish",
            "entries kept (←→ steps by 500)",
        };
        sb_put_padded(row, label, 26);
        int vals[4] = { d->autosuggestions, d->syntax_highlighting,
                        d->completion, d->report_deaths };
        if (idx < 4)
            sb_put_toggle(row, vals[idx], keys[idx]);
        else
            sb_printf(row, "%d %s(%s)%s", d->history_max, STY_DIM,
                      keys[idx], STY_RESET);
        sb_printf(row, " %s%s%s", STY_DIM, descs[idx], STY_RESET);
        return;
    }
    case SEC_STARTUP:
        sb_put_padded(row, label, 34);
        sb_printf(row, "%s(Enter ensures the file)%s", STY_DIM,
                  STY_RESET);
        return;
    }
}

/* Preview postcard ---------------------------------------------------- */

/** Append `text` inside a bordered box line of total width cols. */
static void box_line(StrVec *lines, const char *text, int cols,
                     int ascii)
{
    StrBuf b = {0};
    sb_printf(&b, "%s ", ascii ? "|" : "│");
    sb_puts(&b, text);
    int w = visible_width(b.buf ? b.buf : "");
    for (; w < cols - 1; w++)
        sb_putc(&b, ' ');
    sb_puts(&b, ascii ? "|" : "│");
    sv_push(lines, sb_steal(&b));
}

/**
 * The postcard: prompt ok/err, sample listing, edited line with
 * ghost + highlighting, completion candidates. Rendered from the
 * draft every frame, so browsing previews truthfully.
 */
static void postcard_lines(Ui *ui, StrVec *lines, int cols, int full)
{
    Draft *d = &ui->draft;
    int ascii = ascii_decor(d);
    int inner = cols - 4;
    if (inner < 20)
        inner = 20;

    StrBuf title = {0};
    const char *what = ui->previewing
                           ? "Preview — not saved yet (Enter applies)"
                           : ui_dirty(ui)
                                 ? "Preview — unsaved changes (s saves)"
                                 : "Preview";
    sb_printf(&title, "%s%s %s ", ascii ? "+-" : "╭─", STY_BOLD, what);
    sb_puts(&title, STY_RESET);
    int tw = visible_width(title.buf);
    for (; tw < cols - 1; tw++)
        sb_puts(&title, ascii ? "-" : "─");
    sb_puts(&title, ascii ? "+" : "╮");
    sv_push(lines, sb_steal(&title));

    char *ok = render_preview_prompt(d, 0);
    char *err = render_preview_prompt(d, 1);
    /* A {newline} format renders two lines; keep the last part on
     * the command line and show the first part above it. */
    const char *prompts[2] = { ok, err };
    const char *cmds[2] = { "echo hi", "false" };
    for (int i = 0; i < 2; i++) {
        const char *nl = strrchr(prompts[i], '\n');
        StrBuf b = {0};
        if (nl) {
            sb_putn(&b, prompts[i], (size_t)(nl - prompts[i]));
            char *first = sb_steal(&b);
            box_line(lines, first, cols, ascii);
            free(first);
            sb_puts(&b, nl + 1);
        } else {
            sb_puts(&b, prompts[i]);
        }
        sb_printf(&b, "%s%s%s", STY_DIM, cmds[i], STY_RESET);
        char *text = sb_steal(&b);
        box_line(lines, text, cols, ascii);
        free(text);
    }
    free(ok);
    free(err);

    /* Sample listing, two rows of four (one row when compact). */
    int per_row = inner >= 56 ? 4 : 2;
    int rows = full ? (NSAMPLE + per_row - 1) / per_row : 1;
    for (int r = 0; r < rows; r++) {
        StrBuf b = {0};
        for (int i = 0; i < per_row; i++) {
            int idx = r * per_row + i;
            if (idx >= NSAMPLE)
                break;
            char *entry = format_sample_entry(d, &sample_entries[idx]);
            sb_put_padded(&b, entry, inner / per_row);
            free(entry);
        }
        char *text = sb_steal(&b);
        box_line(lines, text, cols, ascii);
        free(text);
    }

    if (full) {
        /* Edited line: highlighting + ghost suggestion. */
        char *prompt = render_preview_prompt(d, 0);
        const char *nl = strrchr(prompt, '\n');
        StrBuf b = {0};
        sb_puts(&b, nl ? nl + 1 : prompt);
        if (d->syntax_highlighting)
            sb_put_colored(&b, d->colors[COL_OK], "git");
        else
            sb_puts(&b, "git");
        sb_puts(&b, " st");
        if (d->autosuggestions)
            sb_put_colored(&b, d->colors[COL_GHOST], "atus --short");
        sb_printf(&b, "  %s(ghost: Right accepts)%s", STY_DIM,
                  STY_RESET);
        char *text = sb_steal(&b);
        box_line(lines, text, cols, ascii);
        free(text);
        free(prompt);

        /* Completion candidates with the same icons/colours. */
        StrBuf c = {0};
        sb_printf(&c, "%scd Do%s  ", STY_DIM,
                  ascii ? "<Tab>" : "⇥");
        sb_puts(&c, STY_RESET);
        const SampleEntry *docs = &sample_entries[1];
        const SampleEntry *downs = &sample_entries[2];
        char *a = format_sample_entry(d, docs);
        char *bb = format_sample_entry(d, downs);
        sb_printf(&c, "%s   %s", a, bb);
        free(a);
        free(bb);
        text = sb_steal(&c);
        box_line(lines, text, cols, ascii);
        free(text);
    }

    StrBuf bottom = {0};
    sb_puts(&bottom, ascii ? "+" : "╰");
    for (int w = 1; w < cols - 1; w++)
        sb_puts(&bottom, ascii ? "-" : "─");
    sb_puts(&bottom, ascii ? "+" : "╯");
    sv_push(lines, sb_steal(&bottom));
}

/* Chooser data -------------------------------------------------------- */

static int chooser_count(Ui *ui)
{
    switch (ui->ch_kind) {
    case CH_COLOR: return NPALETTE + (ui->ch_custom_row ? 1 : 0) + 1;
    case CH_FORMAT: return NFORMATS;
    case CH_SYMBOL: return NSYMBOL_PRESETS + NDISTROS + 1;
    case CH_DISTRO: return NDISTROS + 3;
    case CH_ICONS: return 5;
    case CH_FONT: return NFONTS + 1;
    }
    return 0;
}

static const char *chooser_title(Ui *ui)
{
    switch (ui->ch_kind) {
    case CH_COLOR:
        return ui->ch_color >= 100
                   ? listing_cat_labels[ui->ch_color - 100]
                   : color_names[ui->ch_color];
    case CH_FORMAT: return "prompt format";
    case CH_SYMBOL: return "prompt symbol (distro logos included)";
    case CH_DISTRO: return "distro logo";
    case CH_ICONS: return "icon set";
    case CH_FONT: return "preferred font family";
    }
    return "";
}

static void chooser_row(Ui *ui, int idx, StrBuf *row)
{
    Draft *d = &ui->draft;
    switch (ui->ch_kind) {
    case CH_COLOR: {
        int manual = idx == chooser_count(ui) - 1;
        if (manual) {
            sb_printf(row, "Edit hex manually... %s(e.g. #bd93f9)%s",
                      STY_DIM, STY_RESET);
            return;
        }
        const char *name;
        if (ui->ch_custom_row && idx == 0)
            name = ui->ch_color >= 100
                       ? ui->ch_snapshot.listing_spec[ui->ch_color - 100]
                       : ui->ch_snapshot.colors[ui->ch_color];
        else
            name = palette[idx - (ui->ch_custom_row ? 1 : 0)];
        sb_put_colored(row, name, "●");
        sb_printf(row, " %s%s", name,
                  (ui->ch_custom_row && idx == 0) ? " (current)" : "");
        return;
    }
    case CH_FORMAT: {
        const FormatPreset *fp = &format_presets[idx];
        sb_put_padded(row, fp->label, 28);
        if (fp->format)
            sb_printf(row, "%s%s%s", STY_DIM, fp->format, STY_RESET);
        else
            sb_printf(row, "%scurrent: %s%s", STY_DIM, d->format,
                      STY_RESET);
        return;
    }
    case CH_SYMBOL:
        if (idx < NSYMBOL_PRESETS) {
            sb_put_colored(row, d->colors[COL_OK], symbol_presets[idx]);
            sb_printf(row, "  %ssymbol%s", STY_DIM, STY_RESET);
        } else if (idx < NSYMBOL_PRESETS + NDISTROS) {
            const Distro *dist = &distros[idx - NSYMBOL_PRESETS];
            sb_put_colored(row, dist->brand, dist->glyph);
            sb_printf(row, "  %s logo %s(%s)%s", dist->name, STY_DIM,
                      dist->id, STY_RESET);
        } else {
            sb_printf(row, "Edit manually... %s(current: %s)%s",
                      STY_DIM, d->symbol, STY_RESET);
        }
        return;
    case CH_DISTRO:
        if (idx == 0) {
            const Distro *detected = detect_distro();
            sb_printf(row, "Auto %s(detected: %s)%s", STY_DIM,
                      detected ? detected->name : "none", STY_RESET);
        } else if (idx <= NDISTROS) {
            const Distro *dist = &distros[idx - 1];
            sb_put_colored(row, dist->brand, dist->glyph);
            sb_printf(row, "  %s %s%s %s%s", dist->name, STY_DIM,
                      dist->id, dist->badge, STY_RESET);
            sb_put_colored(row, dist->brand, " ●");
        } else if (idx == NDISTROS + 1) {
            sb_puts(row, "None (no logo)");
        } else {
            sb_printf(row, "Custom glyph... %s(one symbol)%s",
                      STY_DIM, STY_RESET);
        }
        return;
    case CH_ICONS: {
        static const char *const descs[5] = {
            "auto — nerd if a Nerd Font is detected, else unicode",
            "nerd — Nerd Font glyphs (needs the font, see Font)",
            "unicode — simple symbols any font has",
            "ascii — plain ASCII glyphs, any terminal",
            "none — no icons, colour and / * @ only",
        };
        sb_puts(row, descs[idx]);
        return;
    }
    case CH_FONT:
        if (idx < NFONTS)
            sb_puts(row, font_recommendations[idx]);
        else
            sb_printf(row, "Edit manually... %s(current: %s)%s",
                      STY_DIM,
                      d->font_family[0] ? d->font_family : "not chosen",
                      STY_RESET);
        return;
    }
}

/* Whole frame --------------------------------------------------------- */

static void push_blank_lines(StrVec *lines, int target)
{
    while (lines->len < target)
        sv_push_dup(lines, "");
}

static void content_lines(Ui *ui, StrVec *lines, int height, int cols)
{
    if (height < 1)
        height = 1;
    switch (ui->mode) {
    case MODE_SECTION: {
        int sec = ui->section;
        int count = section_row_count(sec);
        int sel = ui->sel[sec];
        /* Shortcuts detail: exact snippet of the selected extra. */
        int detail = (sec == SEC_SHORTCUTS && height >= 10) ? 4 : 0;
        int list_h = height - detail;
        ui->offset[sec] = window_offset(ui->offset[sec], sel, count,
                                        list_h);
        for (int i = 0; i < list_h; i++) {
            int idx = ui->offset[sec] + i;
            if (idx >= count) {
                if (detail)
                    break;
                sv_push_dup(lines, "");
                continue;
            }
            StrBuf row = {0};
            sb_printf(&row, "%s ", idx == sel ? cursor_glyph(&ui->draft)
                                              : " ");
            if (idx != sel)
                sb_putc(&row, ' ');
            row_render(ui, sec, idx, &row);
            char *text = sb_steal(&row);
            if (idx == sel && !row_is_header(sec, idx)) {
                char *hl = highlight_row(text);
                sv_push(lines, hl);
                free(text);
            } else {
                sv_push(lines, text);
            }
        }
        if (detail) {
            sv_push_dup(lines, "");
            const Extra *e = &extras[sel];
            StrBuf head = {0};
            sb_printf(&head, "%sExact lines Enter writes to "
                             "startup.crush:%s", STY_BOLD, STY_RESET);
            sv_push(lines, sb_steal(&head));
            char *copy = xstrdup(e->snippet);
            int shown = 1;
            char *save = NULL;
            for (char *ln = strtok_r(copy, "\n", &save);
                 ln && shown < detail;
                 ln = strtok_r(NULL, "\n", &save), shown++) {
                StrBuf b = {0};
                sb_printf(&b, "  %s%s%s", STY_DIM, ln, STY_RESET);
                sv_push(lines, sb_steal(&b));
            }
            free(copy);
        }
        break;
    }
    case MODE_CHOOSER: {
        StrBuf title = {0};
        sb_printf(&title, "%sChoose: %s%s %s(live preview)%s",
                  STY_BOLD, chooser_title(ui), STY_RESET, STY_DIM,
                  STY_RESET);
        sv_push(lines, sb_steal(&title));
        int count = chooser_count(ui);
        if (ui->ch_kind == CH_COLOR && cols >= 60) {
            /* Palette grid: swatches in rows, arrows move in 2-D. */
            int per_row = cols / 21;
            if (per_row > 6)
                per_row = 6;
            if (per_row < 2)
                per_row = 2;
            int grid_rows = (count + per_row - 1) / per_row;
            int avail = height - 1;
            int first = window_offset(0, ui->ch_sel / per_row,
                                      grid_rows, avail);
            for (int r = 0; r < avail; r++) {
                int gr = first + r;
                if (gr >= grid_rows) {
                    sv_push_dup(lines, "");
                    continue;
                }
                StrBuf row = {0};
                for (int c = 0; c < per_row; c++) {
                    int idx = gr * per_row + c;
                    if (idx >= count)
                        break;
                    StrBuf cell = {0};
                    sb_printf(&cell, "%s ",
                              idx == ui->ch_sel
                                  ? cursor_glyph(&ui->draft)
                                  : " ");
                    chooser_row(ui, idx, &cell);
                    char *text = sb_steal(&cell);
                    if (idx == ui->ch_sel) {
                        char *hl = highlight_row(text);
                        sb_put_padded(&row, hl, 21);
                        free(hl);
                    } else {
                        sb_put_padded(&row, text, 21);
                    }
                    free(text);
                }
                sv_push(lines, sb_steal(&row));
            }
        } else {
            ui->ch_offset = window_offset(ui->ch_offset, ui->ch_sel,
                                          count, height - 1);
            for (int i = 0; i < height - 1; i++) {
                int idx = ui->ch_offset + i;
                if (idx >= count) {
                    sv_push_dup(lines, "");
                    continue;
                }
                StrBuf row = {0};
                sb_printf(&row, "%s ",
                          idx == ui->ch_sel
                              ? cursor_glyph(&ui->draft)
                              : "  ");
                chooser_row(ui, idx, &row);
                char *text = sb_steal(&row);
                if (idx == ui->ch_sel) {
                    char *hl = highlight_row(text);
                    sv_push(lines, hl);
                    free(text);
                } else {
                    sv_push(lines, text);
                }
            }
        }
        break;
    }
    case MODE_EDIT: {
        const char *what = ui->edit_target == EDIT_SYMBOL  ? "symbol"
                           : ui->edit_target == EDIT_DISTRO
                               ? "custom distro glyph"
                           : ui->edit_target == EDIT_FONT
                               ? "font family name"
                           : ui->edit_target == EDIT_COLOR
                               ? "colour (name or #rrggbb)"
                               : "prompt format";
        StrBuf title = {0};
        sb_printf(&title, "%sEdit %s%s", STY_BOLD, what, STY_RESET);
        sv_push(lines, sb_steal(&title));
        if (ui->edit_target == EDIT_FORMAT) {
            StrBuf hint = {0};
            sb_printf(&hint,
                      "%sPlaceholders: {cwd} {cwd_short} {cwd_icon} "
                      "{git} {user} {host} {time} {status} "
                      "{exit_code} {duration} {jobs} {distro} "
                      "{distro_name} {newline}%s",
                      STY_DIM, STY_RESET);
            sv_push(lines, sb_steal(&hint));
        }
        StrBuf b = {0};
        sb_puts(&b, "  ");
        sb_putn(&b, ui->edit_buf, (size_t)ui->edit_cursor);
        sb_puts(&b, "\033[7m \033[0m"); /* block cursor */
        sb_puts(&b, ui->edit_buf + ui->edit_cursor);
        sv_push(lines, sb_steal(&b));
        break;
    }
    case MODE_CONFIRM:
        sv_push_dup(lines, "You have unsaved changes. Save before "
                           "quitting?");
        sv_push_dup(lines, "  s — save and quit");
        sv_push_dup(lines, "  q — quit without saving");
        sv_push_dup(lines, "  Esc — go back and keep editing");
        break;
    case MODE_HELP: {
        char *json = config_json_path();
        char *startup = startup_path();
        const char *help[] = {
            "Keys",
            "  ↑/↓ or j/k move · ←/→ change in place · Enter "
            "apply/open · Space toggle",
            "  Tab/Shift-Tab or 1-7 switch section · / search · "
            "? this help",
            "  r remove/reset highlighted · u undo · s save · "
            "p preview · q quit · Esc back",
            "  PgUp/PgDn page · g/G first/last · Ctrl-C/Ctrl-D quit",
            "",
            "Catalogue (Look, Shortcuts, Font answers): browsing "
            "previews,",
            "  Enter applies and saves in one step, r removes back "
            "to the default.",
            "Fine-tuning (Prompt, Files, Behaviour): edits a draft, "
            "s saves it.",
            "",
            "Icon sets: nerd = Nerd Font glyphs · unicode = simple "
            "symbols ·",
            "  none = no icons (colour, /, * and @ still tell types "
            "apart).",
            "",
            NULL,
        };
        for (int i = 0; help[i]; i++) {
            StrBuf b = {0};
            if (i == 0)
                sb_printf(&b, "%s%s%s", STY_BOLD, help[i], STY_RESET);
            else
                sb_puts(&b, help[i]);
            sv_push(lines, sb_steal(&b));
        }
        StrBuf b = {0};
        sb_printf(&b, "Files: %s", json);
        sv_push(lines, sb_steal(&b));
        StrBuf c = {0};
        sb_printf(&c, "       %s (legacy config.crush is migrated, "
                      "never written)", startup);
        sv_push(lines, sb_steal(&c));
        free(json);
        free(startup);
        break;
    }
    case MODE_SEARCH: {
        StrBuf title = {0};
        sb_printf(&title, "%sSearch:%s /%s%s", STY_BOLD, STY_RESET,
                  ui->search_buf, "\033[7m \033[0m");
        sv_push(lines, sb_steal(&title));
        if (ui->search_count == 0) {
            StrBuf b = {0};
            sb_printf(&b, "  No matches for \"%s\" — Esc clears the "
                          "search.", ui->search_buf);
            sv_push(lines, sb_steal(&b));
            break;
        }
        ui->search_offset = window_offset(ui->search_offset,
                                          ui->search_sel,
                                          ui->search_count, height - 1);
        for (int i = 0; i < height - 1; i++) {
            int idx = ui->search_offset + i;
            if (idx >= ui->search_count) {
                sv_push_dup(lines, "");
                continue;
            }
            char label[256];
            row_label(ui, ui->search_sec[idx], ui->search_row[idx],
                      label, sizeof(label));
            StrBuf row = {0};
            sb_printf(&row, "%s ", idx == ui->search_sel
                                       ? cursor_glyph(&ui->draft)
                                       : "  ");
            sb_put_padded(&row, label, 34);
            sb_printf(&row, "%s%s · %s%s", STY_DIM,
                      section_names[ui->search_sec[idx]],
                      row_desc(ui->search_sec[idx],
                               ui->search_row[idx]),
                      STY_RESET);
            char *text = sb_steal(&row);
            if (idx == ui->search_sel) {
                char *hl = highlight_row(text);
                sv_push(lines, hl);
                free(text);
            } else {
                sv_push(lines, text);
            }
        }
        break;
    }
    }
    push_blank_lines(lines, height);
}

static const char *footer_keys(Ui *ui, int cols)
{
    if (cols < 70) {
        switch (ui->mode) {
        case MODE_CHOOSER: return "↑↓ choose · Enter ok · Esc cancel";
        case MODE_EDIT: return "type · Enter ok · Esc cancel";
        case MODE_SEARCH: return "type · ↑↓ · Enter go · Esc clear";
        case MODE_HELP: return "any key closes help";
        case MODE_CONFIRM: return "s save+quit · q discard · Esc back";
        default:
            return "↑↓ move · Enter apply · Tab section · / ? · q quit";
        }
    }
    switch (ui->mode) {
    case MODE_CHOOSER:
        return "↑↓ choose (live preview) · Enter confirm · Esc cancel";
    case MODE_EDIT:
        return "type · ←→ move · Enter confirm · Esc cancel · "
               "Ctrl-U clear · Ctrl-W delete word";
    case MODE_SEARCH:
        return "type to filter · ↑↓ move · Enter go/apply · Esc clear";
    case MODE_HELP:
        return "any key closes help";
    case MODE_CONFIRM:
        return "s save and quit · q quit without saving · Esc back";
    default:
        if (ui->section == SEC_LOOK || ui->section == SEC_SHORTCUTS ||
            ui->section == SEC_FONT)
            return "↑↓ move · Enter apply+save · r remove · "
                   "Tab section · / search · ? help · q quit";
        return "↑↓ move · ←→ change · Enter choose · r reset · "
               "u undo · s save · / ? · q quit";
    }
}

static void ui_draw(Ui *ui)
{
    int rows, cols;
    term_size(&rows, &cols);
    StrBuf f = {0};
    sb_puts(&f, "\033[H");

    if (cols < 40 || rows < 10) {
        frame_line(&f, "crush config", cols);
        frame_line(&f, "", cols);
        frame_line(&f, "Terminal too small.",
                   cols);
        frame_line(&f, "Make it bigger, or q to quit.", cols);
        for (int i = 4; i < rows; i++)
            frame_line(&f, "", cols);
        sb_puts(&f, "\033[J");
        char *frame = sb_steal(&f);
        fputs(frame, stdout);
        fflush(stdout);
        free(frame);
        return;
    }

    int wide = cols >= 100;
    int compact = cols < 80;

    /* Title line. */
    StrBuf title = {0};
    sb_printf(&title, "%scrush config%s%s — make crush yours",
              STY_BOLD, STY_RESET,
              ascii_decor(&ui->draft) ? "" : " 🦀");
    if (ui->previewing)
        sb_printf(&title, "  %s● previewing%s", STY_WARN, STY_RESET);
    else if (ui_dirty(ui))
        sb_printf(&title, "  %s● unsaved changes%s", STY_WARN,
                  STY_RESET);
    else
        sb_printf(&title, "  %s✓ saved%s", STY_GOOD, STY_RESET);
    char *title_text = sb_steal(&title);
    frame_line(&f, title_text, cols);
    free(title_text);

    /* Greeting / banner / tabs line. */
    if (wide && ui->mode == MODE_SECTION) {
        const char *greet;
        if (ui->malformed_json)
            greet = "config.json could not be read; saving keeps a "
                    "copy as config.json.bak";
        else if (no_config_env())
            greet = "CRUSH_NO_CONFIG is set: saving writes the file, "
                    "but crush ignores config";
        else if (ui->first_run)
            greet = "Welcome! crush already looks like this — no "
                    "setup needed. Change anything; Esc brings you back.";
        else
            greet = "Nothing here can break your shell: every change "
                    "previews live, Enter applies, s saves.";
        StrBuf g = {0};
        sb_printf(&g, "%s%s%s", STY_DIM, greet, STY_RESET);
        char *gt = sb_steal(&g);
        frame_line(&f, gt, cols);
        free(gt);
    } else {
        StrBuf tabs = {0};
        for (int i = 0; i < NSECTIONS; i++) {
            if (compact)
                sb_printf(&tabs, "%s%d%s ", i == ui->section ? "[" : "",
                          i + 1, i == ui->section ? "]" : "");
            else if (i == ui->section)
                sb_printf(&tabs, "%s[%d %s]%s ", STY_BOLD, i + 1,
                          section_names[i], STY_RESET);
            else
                sb_printf(&tabs, "%s%d %s%s  ", STY_DIM, i + 1,
                          section_names[i], STY_RESET);
        }
        if (compact) {
            sb_printf(&tabs, " %s%s%s", STY_BOLD,
                      section_names[ui->section], STY_RESET);
        }
        char *tt = sb_steal(&tabs);
        frame_line(&f, tt, cols);
        free(tt);
    }

    /* Preview sizing. */
    int header_h = 2, footer_h = 2;
    int preview_full = wide || ui->show_preview;
    int want_preview = ui->mode == MODE_SECTION ||
                       ui->mode == MODE_CHOOSER ||
                       ui->mode == MODE_EDIT;
    if (compact && !ui->show_preview)
        want_preview = 0;
    StrVec preview = {0};
    if (want_preview) {
        postcard_lines(ui, &preview, cols, preview_full);
        /* Keep at least five content rows. */
        while (preview.len > 0 &&
               rows - header_h - footer_h - preview.len < 5) {
            sv_free(&preview);
            if (preview_full) {
                preview_full = 0;
                postcard_lines(ui, &preview, cols, 0);
            } else {
                break;
            }
        }
    }
    int content_h = rows - header_h - footer_h - preview.len;
    if (content_h < 3)
        content_h = 3;

    StrVec content = {0};
    if (compact && ui->show_preview && ui->mode == MODE_SECTION &&
        preview.len == 0) {
        /* Overlay was squeezed out above; show it instead. */
        postcard_lines(ui, &content, cols, 1);
        push_blank_lines(&content, content_h);
    } else {
        content_lines(ui, &content, content_h,
                      wide ? cols - 27 : cols);
    }

    if (wide && ui->mode == MODE_SECTION) {
        /* Navigation rail + content side by side. */
        for (int i = 0; i < content_h; i++) {
            StrBuf line = {0};
            if (i < NSECTIONS) {
                char rail[128];
                snprintf(rail, sizeof(rail), "%s %d %s",
                         i == ui->section ? cursor_glyph(&ui->draft)
                                          : " ",
                         i + 1, section_names[i]);
                if (i == ui->section) {
                    char *hl = highlight_row(rail);
                    sb_put_padded(&line, hl, 24);
                    free(hl);
                } else {
                    sb_put_padded(&line, rail, 24);
                }
            } else if (i == NSECTIONS + 1) {
                char summary[128];
                const Distro *detected = detect_distro();
                snprintf(summary, sizeof(summary), "Theme: %s",
                         ui->draft.theme);
                sb_put_padded(&line, summary, 24);
                (void)detected;
            } else if (i == NSECTIONS + 2) {
                char summary[128];
                snprintf(summary, sizeof(summary), "Icons: %s",
                         icons_name(resolve_icons(&ui->draft)));
                sb_put_padded(&line, summary, 24);
            } else if (i == NSECTIONS + 3) {
                char summary[160];
                const Distro *detected = detect_distro();
                snprintf(summary, sizeof(summary), "Distro: %s %s",
                         detected ? detected->name : "unknown",
                         detected && !ascii_decor(&ui->draft)
                             ? detected->glyph
                             : "");
                sb_put_padded(&line, summary, 24);
            } else {
                sb_put_padded(&line, "", 24);
            }
            sb_printf(&line, "%s│%s ", STY_DIM, STY_RESET);
            if (i < content.len)
                sb_puts(&line, content.items[i]);
            char *text = sb_steal(&line);
            frame_line(&f, text, cols);
            free(text);
        }
    } else {
        for (int i = 0; i < content_h && i < content.len; i++)
            frame_line(&f, content.items[i], cols);
    }
    sv_free(&content);

    for (int i = 0; i < preview.len; i++)
        frame_line(&f, preview.items[i], cols);
    sv_free(&preview);

    /* Footer: status + keys. */
    if (ui->status[0]) {
        StrBuf s = {0};
        sb_printf(&s, "%s%s%s",
                  ui->save_failed ? STY_BAD : STY_ACCENT, ui->status,
                  STY_RESET);
        char *text = sb_steal(&s);
        frame_line(&f, text, cols);
        free(text);
    } else {
        frame_line(&f, "", cols);
    }
    StrBuf keys = {0};
    sb_printf(&keys, "%s%s%s", STY_DIM, footer_keys(ui, cols),
              STY_RESET);
    char *keys_text = sb_steal(&keys);
    frame_line(&f, keys_text, cols);
    free(keys_text);

    sb_puts(&f, "\033[J");
    char *frame = sb_steal(&f);
    fputs(frame, stdout);
    fflush(stdout);
    free(frame);
}

/* ------------------------------------------------------------------ */
/* Actions                                                             */
/* ------------------------------------------------------------------ */

static int wrap_index(int idx, int dir, int count)
{
    return ((idx + dir) % count + count) % count;
}

static void push_undo_draft(Ui *ui, const Draft *d)
{
    Draft keep;
    draft_clone(&keep, &ui->draft);
    draft_assign(&ui->draft, d);
    ui_push_undo(ui);
    draft_assign(&ui->draft, &keep);
    draft_free(&keep);
}

/** Preview the highlighted Look/Font row over the snapshot. */
static void preview_current(Ui *ui)
{
    if (!ui->previewing)
        return;
    draft_assign(&ui->draft, &ui->snapshot);
    int sel = ui->sel[ui->section];
    if (ui->section == SEC_LOOK && !row_is_header(SEC_LOOK, sel)) {
        int sub, kind = look_decode(sel, &sub);
        if (kind == 0)
            draft_apply_identity(&ui->draft, &identity_presets[sub]);
        else if (kind == 1)
            draft_apply_theme(&ui->draft, sub);
        else {
            set_owned(&ui->draft.format, prompt_presets[sub].format);
            set_owned(&ui->draft.symbol, prompt_presets[sub].symbol);
        }
    } else if (ui->section == SEC_FONT) {
        if (sel == 2) {
            ui->draft.listing_icons = CRUSH_ICONS_NERD;
            ui->draft.icons_ascii = 0;
        } else if (sel == 3) {
            ui->draft.listing_icons = CRUSH_ICONS_UNICODE;
            ui->draft.icons_ascii = 0;
        } else if (sel == 4) {
            ui->draft.listing_icons = CRUSH_ICONS_NONE;
            ui->draft.icons_ascii = 0;
        }
    }
}

static void enter_section(Ui *ui, int sec)
{
    if (ui->previewing) {
        draft_assign(&ui->draft, &ui->snapshot);
        ui->previewing = 0;
    }
    ui->section = sec;
    ui->mode = MODE_SECTION;
    if (sec == SEC_SHORTCUTS || sec == SEC_STARTUP)
        ui_refresh_extras(ui);
    if (sec == SEC_LOOK || sec == SEC_FONT) {
        draft_assign(&ui->snapshot, &ui->draft);
        ui->previewing = 1;
        preview_current(ui);
    }
}

static void move_selection(Ui *ui, int dir, int steps)
{
    int sec = ui->section;
    int count = section_row_count(sec);
    int sel = ui->sel[sec];
    for (int s = 0; s < steps; s++) {
        int next = sel;
        do {
            next = wrap_index(next, dir, count);
        } while (row_is_header(sec, next) && next != sel);
        sel = next;
    }
    ui->sel[sec] = sel;
    preview_current(ui);
}

static void jump_selection(Ui *ui, int last)
{
    int sec = ui->section;
    int count = section_row_count(sec);
    int idx = last ? count - 1 : 0;
    while (row_is_header(sec, idx))
        idx += last ? -1 : 1;
    ui->sel[sec] = idx;
    preview_current(ui);
}

/* Catalogue apply/remove ---------------------------------------------- */

static void apply_look(Ui *ui)
{
    int sel = ui->sel[SEC_LOOK];
    if (row_is_header(SEC_LOOK, sel))
        return;
    int sub, kind = look_decode(sel, &sub);
    const char *name = kind == 0 ? identity_presets[sub].name
                       : kind == 1 ? crush_themes(NULL)[sub].name
                                   : prompt_presets[sub].name;
    push_undo_draft(ui, &ui->snapshot);
    preview_current(ui);
    if (ui_save(ui) == 0) {
        draft_assign(&ui->snapshot, &ui->draft);
        ui_set_status(ui, "%s applied and saved — %s", name,
                      g_interactive
                          ? "already live in this shell."
                          : "the next crush opens like this.");
    }
}

static void remove_look(Ui *ui)
{
    int sel = ui->sel[SEC_LOOK];
    if (row_is_header(SEC_LOOK, sel))
        return;
    int sub, kind = look_decode(sel, &sub);
    int applied = kind == 0
                      ? identity_is_applied(&ui->saved,
                                            &identity_presets[sub])
                  : kind == 1 ? theme_is_applied(&ui->saved, sub)
                              : strcmp(ui->saved.format,
                                       prompt_presets[sub].format) == 0 &&
                                    strcmp(ui->saved.symbol,
                                           prompt_presets[sub].symbol) == 0;
    const char *name = kind == 0 ? identity_presets[sub].name
                       : kind == 1 ? crush_themes(NULL)[sub].name
                                   : prompt_presets[sub].name;
    if (!applied) {
        ui_set_status(ui, "%s is not applied (current theme: %s).",
                      name, ui->saved.theme);
        return;
    }
    push_undo_draft(ui, &ui->snapshot);
    draft_assign(&ui->draft, &ui->snapshot);
    Draft defaults;
    draft_defaults(&defaults);
    if (kind == 1) {
        draft_apply_theme(&ui->draft, 0);
    } else if (kind == 2) {
        set_owned(&ui->draft.format, defaults.format);
        set_owned(&ui->draft.symbol, defaults.symbol);
    } else {
        const IdentityPreset *p = &identity_presets[sub];
        draft_apply_theme(&ui->draft, 0);
        set_owned(&ui->draft.format, defaults.format);
        set_owned(&ui->draft.symbol, defaults.symbol);
        if (p->icons >= 0)
            ui->draft.listing_icons = CRUSH_ICONS_AUTO;
        if (p->distro)
            set_owned(&ui->draft.distro, "auto");
        if (p->autosuggestions >= 0)
            ui->draft.autosuggestions = defaults.autosuggestions;
        if (p->syntax_highlighting >= 0)
            ui->draft.syntax_highlighting =
                defaults.syntax_highlighting;
        if (p->listing_colors >= 0)
            ui->draft.listing_colors = defaults.listing_colors;
    }
    draft_free(&defaults);
    if (ui_save(ui) == 0) {
        draft_assign(&ui->snapshot, &ui->draft);
        ui_set_status(ui, "%s removed — back to the default, saved.",
                      name);
    }
}

static void apply_extra(Ui *ui, int idx)
{
    const Extra *e = &extras[idx];
    if (ui->extra_installed[idx]) {
        ui_set_status(ui, "%s is already installed (r removes it).",
                      e->name);
        return;
    }
    if (extra_install(e) != 0) {
        ui->save_failed = 1;
        ui_set_status(ui, "✗ Could not install %s: %s", e->name,
                      strerror(errno));
        return;
    }
    ui->save_failed = 0;
    if (ui->result)
        ui->result->extras_changed = 1;
    ui_refresh_extras(ui);
    ui_set_status(ui, "%s installed in startup.crush — %s", e->name,
                  g_interactive
                      ? "its aliases are live in this shell."
                      : "applies to the next crush (or `crush reload`).");
}

static void remove_extra(Ui *ui, int idx)
{
    const Extra *e = &extras[idx];
    if (!ui->extra_installed[idx]) {
        ui_set_status(ui, "%s is not installed.", e->name);
        return;
    }
    if (extra_remove(e) != 0) {
        ui->save_failed = 1;
        ui_set_status(ui, "✗ Could not remove %s: %s", e->name,
                      strerror(errno));
        return;
    }
    ui->save_failed = 0;
    if (ui->result)
        ui->result->extras_changed = 1;
    ui_refresh_extras(ui);
    ui_set_status(ui, "%s removed from startup.crush%s.", e->name,
                  g_interactive
                      ? " — its aliases are gone from this shell too"
                      : "");
}

static void apply_font_answer(Ui *ui)
{
    int sel = ui->sel[SEC_FONT];
    push_undo_draft(ui, &ui->snapshot);
    preview_current(ui);
    if (ui_save(ui) == 0) {
        draft_assign(&ui->snapshot, &ui->draft);
        ui_set_status(ui, "Icons set to %s and saved.%s",
                      draft_icons_name(&ui->draft),
                      sel == 3
                          ? " Simple symbols need no special font."
                          : "");
    }
}

/* Chooser / edit ------------------------------------------------------- */

static void open_chooser(Ui *ui, ChooserKind kind, int color_idx);
static void open_edit(Ui *ui, EditTarget target);

static void chooser_preview(Ui *ui)
{
    draft_assign(&ui->draft, &ui->ch_snapshot);
    int idx = ui->ch_sel;
    switch (ui->ch_kind) {
    case CH_COLOR: {
        if (idx == chooser_count(ui) - 1)
            break; /* manual row: keep current */
        const char *name;
        if (ui->ch_custom_row && idx == 0)
            name = ui->ch_color >= 100
                       ? ui->ch_snapshot.listing_spec[ui->ch_color - 100]
                       : ui->ch_snapshot.colors[ui->ch_color];
        else
            name = palette[idx - (ui->ch_custom_row ? 1 : 0)];
        if (ui->ch_color >= 100)
            set_owned(&ui->draft.listing_spec[ui->ch_color - 100], name);
        else
            set_owned(&ui->draft.colors[ui->ch_color], name);
        break;
    }
    case CH_FORMAT:
        if (format_presets[idx].format)
            set_owned(&ui->draft.format, format_presets[idx].format);
        break;
    case CH_SYMBOL:
        if (idx < NSYMBOL_PRESETS)
            set_owned(&ui->draft.symbol, symbol_presets[idx]);
        else if (idx < NSYMBOL_PRESETS + NDISTROS)
            set_owned(&ui->draft.symbol,
                      distros[idx - NSYMBOL_PRESETS].glyph);
        break;
    case CH_DISTRO:
        if (idx == 0)
            set_owned(&ui->draft.distro, "auto");
        else if (idx <= NDISTROS)
            set_owned(&ui->draft.distro, distros[idx - 1].id);
        else if (idx == NDISTROS + 1)
            set_owned(&ui->draft.distro, "none");
        break;
    case CH_ICONS: {
        static const int modes[5] = { CRUSH_ICONS_AUTO, CRUSH_ICONS_NERD,
                                      CRUSH_ICONS_UNICODE,
                                      CRUSH_ICONS_UNICODE,
                                      CRUSH_ICONS_NONE };
        ui->draft.listing_icons = modes[idx];
        ui->draft.icons_ascii = idx == 3;
        break;
    }
    case CH_FONT:
        if (idx < NFONTS)
            set_owned(&ui->draft.font_family, font_recommendations[idx]);
        break;
    }
}

static void open_chooser(Ui *ui, ChooserKind kind, int color_idx)
{
    /* Choosers edit the snapshot when browsing a preview section,
     * so a font-family choice is not built on a previewed icon set. */
    if (ui->previewing) {
        draft_assign(&ui->draft, &ui->snapshot);
        ui->previewing = 0;
    }
    draft_assign(&ui->ch_snapshot, &ui->draft);
    ui->ch_kind = kind;
    ui->ch_color = color_idx;
    ui->ch_custom_row = 0;
    ui->ch_sel = 0;
    ui->ch_offset = 0;
    switch (kind) {
    case CH_COLOR: {
        const char *cur = color_idx >= 100
                              ? ui->draft.listing_spec[color_idx - 100]
                              : ui->draft.colors[color_idx];
        ui->ch_sel = -1;
        for (int i = 0; i < NPALETTE; i++)
            if (strcmp(cur, palette[i]) == 0)
                ui->ch_sel = i;
        if (ui->ch_sel < 0) {
            ui->ch_custom_row = 1;
            ui->ch_sel = 0;
        }
        break;
    }
    case CH_FORMAT:
        ui->ch_sel = NFORMATS - 1;
        for (int i = 0; i < NFORMATS - 1; i++)
            if (strcmp(ui->draft.format, format_presets[i].format) == 0)
                ui->ch_sel = i;
        break;
    case CH_SYMBOL:
        ui->ch_sel = NSYMBOL_PRESETS + NDISTROS;
        for (int i = 0; i < NSYMBOL_PRESETS; i++)
            if (strcmp(ui->draft.symbol, symbol_presets[i]) == 0)
                ui->ch_sel = i;
        for (int i = 0; i < NDISTROS; i++)
            if (strcmp(ui->draft.symbol, distros[i].glyph) == 0)
                ui->ch_sel = NSYMBOL_PRESETS + i;
        break;
    case CH_DISTRO:
        if (strcmp(ui->draft.distro, "auto") == 0)
            ui->ch_sel = 0;
        else if (strcmp(ui->draft.distro, "none") == 0)
            ui->ch_sel = NDISTROS + 1;
        else {
            ui->ch_sel = NDISTROS + 2;
            for (int i = 0; i < NDISTROS; i++)
                if (strcmp(ui->draft.distro, distros[i].id) == 0)
                    ui->ch_sel = i + 1;
        }
        break;
    case CH_ICONS: {
        if (ui->draft.listing_icons == CRUSH_ICONS_UNICODE &&
            ui->draft.icons_ascii)
            ui->ch_sel = 3;
        else {
            static const int modes[5] = { CRUSH_ICONS_AUTO,
                                          CRUSH_ICONS_NERD,
                                          CRUSH_ICONS_UNICODE, -1,
                                          CRUSH_ICONS_NONE };
            for (int i = 0; i < 5; i++)
                if (ui->draft.listing_icons == modes[i])
                    ui->ch_sel = i;
        }
        break;
    }
    case CH_FONT:
        ui->ch_sel = NFONTS;
        for (int i = 0; i < NFONTS; i++)
            if (strcmp(ui->draft.font_family, font_recommendations[i]) == 0)
                ui->ch_sel = i;
        break;
    }
    ui->mode = MODE_CHOOSER;
    chooser_preview(ui);
}

static const char *edit_current(Ui *ui)
{
    switch (ui->edit_target) {
    case EDIT_SYMBOL: return ui->draft.symbol;
    case EDIT_DISTRO: return ui->draft.distro;
    case EDIT_FONT: return ui->draft.font_family;
    case EDIT_COLOR:
        return ui->ch_color >= 100
                   ? ui->draft.listing_spec[ui->ch_color - 100]
                   : ui->draft.colors[ui->ch_color];
    default: return ui->draft.format;
    }
}

static void open_edit(Ui *ui, EditTarget target)
{
    if (ui->previewing) {
        draft_assign(&ui->draft, &ui->snapshot);
        ui->previewing = 0;
    }
    ui->edit_target = target;
    const char *current = edit_current(ui);
    if (strlen(current) >= sizeof(ui->edit_buf)) {
        ui->mode = MODE_SECTION;
        ui_set_status(ui, "That value is too long to edit here "
                          "(%zu chars); edit config.json instead.",
                      strlen(current));
        return;
    }
    draft_assign(&ui->edit_snapshot, &ui->draft);
    snprintf(ui->edit_buf, sizeof(ui->edit_buf), "%s", current);
    ui->edit_cursor = (int)strlen(ui->edit_buf);
    ui->mode = MODE_EDIT;
    fputs("\033[?25h", stdout); /* show cursor while editing */
    fflush(stdout);
}

static void close_edit(Ui *ui)
{
    fputs("\033[?25l", stdout);
    fflush(stdout);
    ui->mode = MODE_SECTION;
}

/** Mirror the edit buffer into the draft for the live preview. */
static void edit_preview(Ui *ui)
{
    switch (ui->edit_target) {
    case EDIT_SYMBOL: set_owned(&ui->draft.symbol, ui->edit_buf); break;
    case EDIT_DISTRO: set_owned(&ui->draft.distro, ui->edit_buf); break;
    case EDIT_FONT: set_owned(&ui->draft.font_family, ui->edit_buf);
        break;
    case EDIT_COLOR:
        if (ui->ch_color >= 100)
            set_owned(&ui->draft.listing_spec[ui->ch_color - 100],
                      ui->edit_buf);
        else
            set_owned(&ui->draft.colors[ui->ch_color], ui->edit_buf);
        break;
    default: set_owned(&ui->draft.format, ui->edit_buf); break;
    }
}

/* Fine-tuning cycle / enter / remove ----------------------------------- */

static void cycle_value(Ui *ui, int dir)
{
    Draft *d = &ui->draft;
    int sec = ui->section;
    int sel = ui->sel[sec];

    if (sec == SEC_LOOK || sec == SEC_FONT) {
        /* ←/→ keeps the browsed preview as an unsaved draft edit. */
        push_undo_draft(ui, &ui->snapshot);
        move_selection(ui, dir, 1);
        ui->previewing = 0;
        draft_assign(&ui->snapshot, &ui->draft);
        ui_set_status(ui, "Kept as an unsaved change — s saves, "
                          "u undoes.");
        return;
    }
    if (row_is_header(sec, sel))
        return;
    ui_push_undo(ui);

    if (sec == SEC_PROMPT) {
        if (sel == 0 || sel == 1) {
            int cur = -1;
            for (int i = 0; i < NFORMATS - 1; i++)
                if (strcmp(d->format, format_presets[i].format) == 0)
                    cur = i;
            int next = cur < 0 ? 0 : wrap_index(cur, dir, NFORMATS - 1);
            set_owned(&d->format, format_presets[next].format);
        } else if (sel == 2) {
            int cur = -1;
            for (int i = 0; i < NSYMBOL_PRESETS; i++)
                if (strcmp(d->symbol, symbol_presets[i]) == 0)
                    cur = i;
            int next = cur < 0 ? 0
                               : wrap_index(cur, dir, NSYMBOL_PRESETS);
            set_owned(&d->symbol, symbol_presets[next]);
        } else if (sel == 3) {
            /* auto -> each distro -> none */
            int count = NDISTROS + 2;
            int cur = 0;
            if (strcmp(d->distro, "none") == 0)
                cur = count - 1;
            else
                for (int i = 0; i < NDISTROS; i++)
                    if (strcmp(d->distro, distros[i].id) == 0)
                        cur = i + 1;
            int next = wrap_index(cur, dir, count);
            if (next == 0)
                set_owned(&d->distro, "auto");
            else if (next == count - 1)
                set_owned(&d->distro, "none");
            else
                set_owned(&d->distro, distros[next - 1].id);
        } else if (sel == 4) {
            d->show_exit_code = !d->show_exit_code;
        } else if (sel == 5) {
            d->show_git = !d->show_git;
        } else if (sel == 6) {
            static const int steps[] = { 0, 500, 1000, 2000, 5000,
                                         10000 };
            int cur = 3;
            for (int i = 0; i < 6; i++)
                if (d->duration_over_ms == steps[i])
                    cur = i;
            d->duration_over_ms = steps[wrap_index(cur, dir, 6)];
        } else {
            int c = sel - 8, cur = -1;
            for (int i = 0; i < NPALETTE; i++)
                if (strcmp(d->colors[c], palette[i]) == 0)
                    cur = i;
            int next = cur < 0 ? 0 : wrap_index(cur, dir, NPALETTE);
            set_owned(&d->colors[c], palette[next]);
        }
    } else if (sec == SEC_FILES) {
        if (sel == 0) {
            static const int modes[5] = { CRUSH_ICONS_AUTO,
                                          CRUSH_ICONS_NERD,
                                          CRUSH_ICONS_UNICODE,
                                          CRUSH_ICONS_UNICODE,
                                          CRUSH_ICONS_NONE };
            int cur = 0;
            if (d->listing_icons == CRUSH_ICONS_UNICODE &&
                d->icons_ascii)
                cur = 3;
            else
                for (int i = 0; i < 5; i++)
                    if (i != 3 && d->listing_icons == modes[i])
                        cur = i;
            int next = wrap_index(cur, dir, 5);
            d->listing_icons = modes[next];
            d->icons_ascii = next == 3;
        } else if (sel == 1) {
            d->listing_colors = !d->listing_colors;
        } else if (sel == 2) {
            d->builtin_ls = !d->builtin_ls;
        } else if (sel == 3) {
            d->dirs_first = !d->dirs_first;
        } else if (sel == 4) {
            d->export_ls_colors = !d->export_ls_colors;
        } else if (sel < 6 + NLISTING_CATS) {
            int cat = sel - 6, cur = -1;
            for (int i = 0; i < NPALETTE; i++)
                if (strcmp(d->listing_spec[cat], palette[i]) == 0)
                    cur = i;
            int next = cur < 0 ? 0 : wrap_index(cur, dir, NPALETTE);
            set_owned(&d->listing_spec[cat], palette[next]);
        }
    } else if (sec == SEC_BEHAVIOUR) {
        int *toggles[4] = { &d->autosuggestions,
                            &d->syntax_highlighting, &d->completion,
                            &d->report_deaths };
        if (sel < 4) {
            *toggles[sel] = !*toggles[sel];
        } else {
            d->history_max += dir * 500;
            if (d->history_max < 0)
                d->history_max = 0;
            if (d->history_max > 50000)
                d->history_max = 50000;
        }
    }
}

static void row_enter(Ui *ui)
{
    int sec = ui->section;
    int sel = ui->sel[sec];
    if (row_is_header(sec, sel))
        return;
    switch (sec) {
    case SEC_LOOK:
        apply_look(ui);
        return;
    case SEC_SHORTCUTS:
        apply_extra(ui, sel);
        return;
    case SEC_FONT:
        if (sel == 6)
            open_chooser(ui, CH_FONT, 0);
        else
            apply_font_answer(ui);
        return;
    case SEC_STARTUP: {
        ConfigStartupState state;
        if (ensure_startup(&state) != 0) {
            ui->save_failed = 1;
            ui_set_status(ui, "✗ Could not create startup.crush: %s",
                          strerror(errno));
        } else {
            ui->save_failed = 0;
            char *path = startup_path();
            ui_set_status(ui, "startup.crush %s: %s",
                          startup_state_text(state), path);
            free(path);
            ui_refresh_extras(ui);
        }
        return;
    }
    case SEC_PROMPT:
        if (sel == 0)
            open_chooser(ui, CH_FORMAT, 0);
        else if (sel == 1)
            open_edit(ui, EDIT_FORMAT);
        else if (sel == 2)
            open_chooser(ui, CH_SYMBOL, 0);
        else if (sel == 3)
            open_chooser(ui, CH_DISTRO, 0);
        else if (sel >= 8)
            open_chooser(ui, CH_COLOR, sel - 8);
        else
            cycle_value(ui, 1); /* toggle / stepper */
        return;
    case SEC_FILES:
        if (sel == 0)
            open_chooser(ui, CH_ICONS, 0);
        else if (sel >= 1 && sel <= 4)
            cycle_value(ui, 1);
        else if (sel < 6 + NLISTING_CATS)
            open_chooser(ui, CH_COLOR, 100 + (sel - 6));
        else {
            ui_push_undo(ui);
            for (int i = 0; i < NLISTING_CATS; i++)
                set_owned(&ui->draft.listing_spec[i], "");
            ui_set_status(ui, "File colours reset to the theme — "
                              "s saves.");
        }
        return;
    case SEC_BEHAVIOUR:
        cycle_value(ui, 1);
        return;
    }
}

/** `r`: remove/reset the highlighted thing. Catalogue entries save
 *  immediately; fine-tuning resets the draft (s saves). */
static void row_remove(Ui *ui)
{
    int sec = ui->section;
    int sel = ui->sel[sec];
    if (row_is_header(sec, sel))
        return;
    Draft defaults;
    draft_defaults(&defaults);
    switch (sec) {
    case SEC_LOOK:
        remove_look(ui);
        break;
    case SEC_SHORTCUTS:
        remove_extra(ui, sel);
        break;
    case SEC_FONT:
        if (sel == 6) {
            if (ui->previewing) {
                draft_assign(&ui->draft, &ui->snapshot);
                ui->previewing = 0;
            }
            ui_push_undo(ui);
            set_owned(&ui->draft.font_family, "");
            ui_set_status(ui, "Preferred font cleared — s saves.");
        } else {
            push_undo_draft(ui, &ui->snapshot);
            draft_assign(&ui->draft, &ui->snapshot);
            ui->draft.listing_icons = CRUSH_ICONS_AUTO;
            ui->draft.icons_ascii = 0;
            if (ui_save(ui) == 0) {
                draft_assign(&ui->snapshot, &ui->draft);
                ui_set_status(ui, "Icons back to auto, saved.");
            }
        }
        break;
    case SEC_PROMPT:
        ui_push_undo(ui);
        if (sel == 0 || sel == 1)
            set_owned(&ui->draft.format, defaults.format);
        else if (sel == 2)
            set_owned(&ui->draft.symbol, defaults.symbol);
        else if (sel == 3)
            set_owned(&ui->draft.distro, "auto");
        else if (sel == 4)
            ui->draft.show_exit_code = defaults.show_exit_code;
        else if (sel == 5)
            ui->draft.show_git = defaults.show_git;
        else if (sel == 6)
            ui->draft.duration_over_ms = defaults.duration_over_ms;
        else {
            int c = sel - 8;
            int t = theme_index_of(ui->draft.theme);
            set_owned(&ui->draft.colors[c],
                      c < NTHEME_COLORS && t >= 0
                          ? crush_themes(NULL)[t].colors[c]
                          : defaults.colors[c]);
        }
        ui_set_status(ui, "Reset to the default — s saves.");
        break;
    case SEC_FILES:
        ui_push_undo(ui);
        if (sel == 0) {
            ui->draft.listing_icons = CRUSH_ICONS_AUTO;
            ui->draft.icons_ascii = 0;
        }
        else if (sel == 1)
            ui->draft.listing_colors = defaults.listing_colors;
        else if (sel == 2)
            ui->draft.builtin_ls = defaults.builtin_ls;
        else if (sel == 3)
            ui->draft.dirs_first = defaults.dirs_first;
        else if (sel == 4)
            ui->draft.export_ls_colors = defaults.export_ls_colors;
        else if (sel < 6 + NLISTING_CATS)
            set_owned(&ui->draft.listing_spec[sel - 6], "");
        ui_set_status(ui, "Reset to the default — s saves.");
        break;
    case SEC_BEHAVIOUR: {
        ui_push_undo(ui);
        int *dst[4] = { &ui->draft.autosuggestions,
                        &ui->draft.syntax_highlighting,
                        &ui->draft.completion,
                        &ui->draft.report_deaths };
        int src[4] = { defaults.autosuggestions,
                       defaults.syntax_highlighting, defaults.completion,
                       defaults.report_deaths };
        if (sel < 4)
            *dst[sel] = src[sel];
        else
            ui->draft.history_max = defaults.history_max;
        ui_set_status(ui, "Reset to the default — s saves.");
        break;
    }
    default:
        break;
    }
    draft_free(&defaults);
}

static void ui_undo(Ui *ui)
{
    if (ui->undo_len == 0) {
        ui_set_status(ui, "Nothing to undo.");
        return;
    }
    Draft prev = ui->undo[--ui->undo_len];
    draft_free(&ui->draft);
    ui->draft = prev;
    if (ui->previewing) {
        draft_assign(&ui->snapshot, &ui->draft);
        preview_current(ui);
    }
    ui_set_status(ui, "Undone.%s",
                  ui_dirty(ui) ? " (unsaved changes)" : "");
}

/* Search ---------------------------------------------------------------- */

static int contains_ci(const char *hay, const char *needle)
{
    if (!*needle)
        return 1;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) ==
                   tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen)
            return 1;
    }
    return 0;
}

static void search_rebuild(Ui *ui)
{
    ui->search_count = 0;
    /* colour/color both match. */
    char alt[160];
    snprintf(alt, sizeof(alt), "%s", ui->search_buf);
    char *hit = strstr(alt, "color");
    if (hit && strlen(alt) + 1 < sizeof(alt)) {
        memmove(hit + 6, hit + 5, strlen(hit + 5) + 1);
        memcpy(hit, "colour", 6);
    } else if ((hit = strstr(alt, "colour")) != NULL) {
        memmove(hit + 5, hit + 6, strlen(hit + 6) + 1);
    }

    for (int sec = 0; sec < NSECTIONS; sec++) {
        int count = section_row_count(sec);
        for (int idx = 0; idx < count; idx++) {
            if (row_is_header(sec, idx))
                continue;
            char label[256], hay[768];
            row_label(ui, sec, idx, label, sizeof(label));
            snprintf(hay, sizeof(hay), "%s %s %s", label,
                     section_names[sec], row_desc(sec, idx));
            if (!contains_ci(hay, ui->search_buf) &&
                !contains_ci(hay, alt))
                continue;
            if (ui->search_count >= MAX_SEARCH)
                return;
            ui->search_sec[ui->search_count] = sec;
            ui->search_row[ui->search_count] = idx;
            ui->search_count++;
        }
    }
    if (ui->search_sel >= ui->search_count)
        ui->search_sel = ui->search_count > 0 ? ui->search_count - 1 : 0;
    if (ui->search_sel < 0)
        ui->search_sel = 0;
}

static void search_enter(Ui *ui)
{
    if (ui->search_count == 0)
        return;
    int sec = ui->search_sec[ui->search_sel];
    int row = ui->search_row[ui->search_sel];
    enter_section(ui, sec);
    ui->sel[sec] = row;
    preview_current(ui);
    /* Catalogue entries apply in one step, like Enter there;
     * settings just land on their row. */
    if (sec == SEC_LOOK || sec == SEC_SHORTCUTS ||
        (sec == SEC_FONT && row >= 2 && row <= 4))
        row_enter(ui);
}

/* ------------------------------------------------------------------ */
/* Key handling per mode                                               */
/* ------------------------------------------------------------------ */

static int is_enter(int key) { return key == '\r' || key == '\n'; }

/** @return 1 when the configurator should exit. */
static int quit_flow(Ui *ui)
{
    if (ui_effectively_dirty(ui)) {
        ui->mode = MODE_CONFIRM;
        return 0;
    }
    if (ui->previewing)
        draft_assign(&ui->draft, &ui->snapshot);
    return 1;
}

static int handle_section_key(Ui *ui, int key)
{
    switch (key) {
    case KEY_UP: case 'k':
        move_selection(ui, -1, 1);
        return 0;
    case KEY_DOWN: case 'j':
        move_selection(ui, 1, 1);
        return 0;
    case KEY_PGUP: move_selection(ui, -1, 8); return 0;
    case KEY_PGDN: move_selection(ui, 1, 8); return 0;
    case KEY_HOME: case 'g': jump_selection(ui, 0); return 0;
    case KEY_END: case 'G': jump_selection(ui, 1); return 0;
    case KEY_LEFT: case 'h': cycle_value(ui, -1); return 0;
    case KEY_RIGHT: case 'l': cycle_value(ui, 1); return 0;
    case '\t':
        enter_section(ui, (ui->section + 1) % NSECTIONS);
        return 0;
    case KEY_SHIFT_TAB:
        enter_section(ui, (ui->section + NSECTIONS - 1) % NSECTIONS);
        return 0;
    case '/':
        if (ui->previewing) {
            draft_assign(&ui->draft, &ui->snapshot);
            ui->previewing = 0;
        }
        ui->search_buf[0] = '\0';
        ui->search_sel = 0;
        ui->search_offset = 0;
        search_rebuild(ui);
        ui->mode = MODE_SEARCH;
        return 0;
    case '?':
        ui->mode = MODE_HELP;
        return 0;
    case 'p':
        ui->show_preview = !ui->show_preview;
        return 0;
    case 'u':
        ui_undo(ui);
        return 0;
    case 'r': case KEY_DELETE:
        row_remove(ui);
        return 0;
    case 's': case 19: /* Ctrl-S */
        if (ui->previewing) {
            push_undo_draft(ui, &ui->snapshot);
            if (ui_save(ui) == 0)
                draft_assign(&ui->snapshot, &ui->draft);
        } else {
            ui_save(ui);
        }
        return 0;
    case 'q': case 3: /* Ctrl-C */
        return quit_flow(ui);
    case KEY_ESC:
        if (ui->previewing &&
            !draft_equal(&ui->draft, &ui->snapshot)) {
            draft_assign(&ui->draft, &ui->snapshot);
            ui_set_status(ui, "Preview reverted.");
            return 0;
        }
        return quit_flow(ui);
    default:
        if (key >= '1' && key <= '0' + NSECTIONS) {
            enter_section(ui, key - '1');
            return 0;
        }
        if (is_enter(key) || key == ' ')
            row_enter(ui);
        return 0;
    }
}

static void handle_chooser_key(Ui *ui, int key)
{
    int count = chooser_count(ui);
    int rows, cols;
    term_size(&rows, &cols);
    (void)rows;
    int per_row = ui->ch_kind == CH_COLOR && cols >= 60
                      ? (cols / 21 > 6 ? 6 : cols / 21)
                      : 1;
    if (per_row < 1)
        per_row = 1;
    switch (key) {
    case KEY_UP: case 'k':
        ui->ch_sel = wrap_index(ui->ch_sel, -per_row, count);
        chooser_preview(ui);
        break;
    case KEY_DOWN: case 'j': case '\t':
        ui->ch_sel = wrap_index(ui->ch_sel, per_row, count);
        chooser_preview(ui);
        break;
    case KEY_LEFT: case 'h':
        if (per_row > 1) {
            ui->ch_sel = wrap_index(ui->ch_sel, -1, count);
            chooser_preview(ui);
        }
        break;
    case KEY_RIGHT: case 'l':
        if (per_row > 1) {
            ui->ch_sel = wrap_index(ui->ch_sel, 1, count);
            chooser_preview(ui);
        }
        break;
    case KEY_PGUP:
        ui->ch_sel = ui->ch_sel > 8 ? ui->ch_sel - 8 : 0;
        chooser_preview(ui);
        break;
    case KEY_PGDN:
        ui->ch_sel = ui->ch_sel + 8 < count ? ui->ch_sel + 8
                                            : count - 1;
        chooser_preview(ui);
        break;
    case KEY_HOME: case 'g':
        ui->ch_sel = 0;
        chooser_preview(ui);
        break;
    case KEY_END: case 'G':
        ui->ch_sel = count - 1;
        chooser_preview(ui);
        break;
    default:
        if (is_enter(key) || key == ' ') {
            int manual =
                (ui->ch_kind == CH_FORMAT &&
                 !format_presets[ui->ch_sel].format) ||
                (ui->ch_kind == CH_SYMBOL &&
                 ui->ch_sel == NSYMBOL_PRESETS + NDISTROS) ||
                (ui->ch_kind == CH_DISTRO &&
                 ui->ch_sel == NDISTROS + 2) ||
                (ui->ch_kind == CH_FONT && ui->ch_sel == NFONTS) ||
                (ui->ch_kind == CH_COLOR &&
                 ui->ch_sel == chooser_count(ui) - 1);
            if (manual) {
                EditTarget target =
                    ui->ch_kind == CH_FORMAT   ? EDIT_FORMAT
                    : ui->ch_kind == CH_SYMBOL ? EDIT_SYMBOL
                    : ui->ch_kind == CH_DISTRO ? EDIT_DISTRO
                    : ui->ch_kind == CH_FONT   ? EDIT_FONT
                                               : EDIT_COLOR;
                draft_assign(&ui->draft, &ui->ch_snapshot);
                open_edit(ui, target);
            } else {
                chooser_preview(ui);
                push_undo_draft(ui, &ui->ch_snapshot);
                ui->mode = MODE_SECTION;
                if (ui->section == SEC_LOOK ||
                    ui->section == SEC_FONT) {
                    /* Back into a browsing section: the chosen
                     * value becomes the new snapshot base. */
                    draft_assign(&ui->snapshot, &ui->draft);
                    ui->previewing = 1;
                    preview_current(ui);
                }
                ui_set_status(ui, "Applied to the preview — s saves.");
            }
        } else if (key == KEY_ESC || key == 'q' || key == 3) {
            draft_assign(&ui->draft, &ui->ch_snapshot);
            ui->mode = MODE_SECTION;
            if (ui->section == SEC_LOOK || ui->section == SEC_FONT) {
                draft_assign(&ui->snapshot, &ui->draft);
                ui->previewing = 1;
                preview_current(ui);
            }
        }
        break;
    }
}

static void handle_edit_key(Ui *ui, int key)
{
    int len = (int)strlen(ui->edit_buf);
    if (is_enter(key)) {
        if ((ui->edit_target == EDIT_SYMBOL ||
             ui->edit_target == EDIT_DISTRO) &&
            ui->edit_buf[0] == '\0') {
            draft_assign(&ui->draft, &ui->edit_snapshot);
            ui_set_status(ui, "An empty value is not allowed — kept "
                              "the previous one.");
        } else {
            edit_preview(ui);
            push_undo_draft(ui, &ui->edit_snapshot);
            ui_set_status(ui, "Applied to the preview — s saves.");
        }
        close_edit(ui);
    } else if (key == KEY_ESC || key == 3) {
        draft_assign(&ui->draft, &ui->edit_snapshot);
        close_edit(ui);
    } else if (key == 21) { /* Ctrl-U */
        ui->edit_buf[0] = '\0';
        ui->edit_cursor = 0;
        edit_preview(ui);
    } else if (key == 23) { /* Ctrl-W: delete word before cursor */
        int end = ui->edit_cursor;
        while (end > 0 && ui->edit_buf[end - 1] == ' ')
            end--;
        while (end > 0 && ui->edit_buf[end - 1] != ' ')
            end--;
        memmove(&ui->edit_buf[end], &ui->edit_buf[ui->edit_cursor],
                (size_t)(len - ui->edit_cursor + 1));
        ui->edit_cursor = end;
        edit_preview(ui);
    } else if (key == 127 || key == 8) { /* Backspace, UTF-8 aware */
        if (ui->edit_cursor > 0) {
            int start = ui->edit_cursor - 1;
            while (start > 0 &&
                   (ui->edit_buf[start] & 0xC0) == 0x80)
                start--;
            memmove(&ui->edit_buf[start], &ui->edit_buf[ui->edit_cursor],
                    (size_t)(len - ui->edit_cursor + 1));
            ui->edit_cursor = start;
            edit_preview(ui);
        }
    } else if (key == KEY_DELETE) {
        if (ui->edit_cursor < len) {
            int end = ui->edit_cursor + 1;
            while (end < len && (ui->edit_buf[end] & 0xC0) == 0x80)
                end++;
            memmove(&ui->edit_buf[ui->edit_cursor], &ui->edit_buf[end],
                    (size_t)(len - end + 1));
            edit_preview(ui);
        }
    } else if (key == KEY_LEFT) {
        if (ui->edit_cursor > 0) {
            ui->edit_cursor--;
            while (ui->edit_cursor > 0 &&
                   (ui->edit_buf[ui->edit_cursor] & 0xC0) == 0x80)
                ui->edit_cursor--;
        }
    } else if (key == KEY_RIGHT) {
        if (ui->edit_cursor < len) {
            ui->edit_cursor++;
            while (ui->edit_cursor < len &&
                   (ui->edit_buf[ui->edit_cursor] & 0xC0) == 0x80)
                ui->edit_cursor++;
        }
    } else if (key == KEY_HOME || key == 1) {
        ui->edit_cursor = 0;
    } else if (key == KEY_END || key == 5) {
        ui->edit_cursor = len;
    } else if (key >= 32 && key < 256) {
        /* Printable ASCII or one byte of a UTF-8 sequence. */
        if (len + 1 < (int)sizeof(ui->edit_buf)) {
            memmove(&ui->edit_buf[ui->edit_cursor + 1],
                    &ui->edit_buf[ui->edit_cursor],
                    (size_t)(len - ui->edit_cursor + 1));
            ui->edit_buf[ui->edit_cursor++] = (char)key;
            edit_preview(ui);
        }
    }
}

static void handle_search_key(Ui *ui, int key)
{
    int len = (int)strlen(ui->search_buf);
    if (is_enter(key)) {
        search_enter(ui);
    } else if (key == KEY_ESC || key == 3) {
        ui->mode = MODE_SECTION;
        if (ui->section == SEC_LOOK || ui->section == SEC_FONT) {
            draft_assign(&ui->snapshot, &ui->draft);
            ui->previewing = 1;
            preview_current(ui);
        }
        ui_set_status(ui, "%s", "");
    } else if (key == KEY_UP) {
        if (ui->search_count)
            ui->search_sel = wrap_index(ui->search_sel, -1,
                                        ui->search_count);
    } else if (key == KEY_DOWN || key == '\t') {
        if (ui->search_count)
            ui->search_sel = wrap_index(ui->search_sel, 1,
                                        ui->search_count);
    } else if (key == 21) { /* Ctrl-U */
        ui->search_buf[0] = '\0';
        ui->search_sel = 0;
        search_rebuild(ui);
    } else if (key == 127 || key == 8) {
        if (len > 0) {
            int start = len - 1;
            while (start > 0 && (ui->search_buf[start] & 0xC0) == 0x80)
                start--;
            ui->search_buf[start] = '\0';
            ui->search_sel = 0;
            search_rebuild(ui);
        }
    } else if (key >= 32 && key < 256) {
        if (len + 1 < (int)sizeof(ui->search_buf)) {
            ui->search_buf[len] = (char)key;
            ui->search_buf[len + 1] = '\0';
            ui->search_sel = 0;
            search_rebuild(ui);
        }
    }
}

/** @return 1 when the configurator should exit. */
static int handle_confirm_key(Ui *ui, int key)
{
    if (key == 's') {
        if (ui_save(ui) == 0)
            return 1;
        ui->mode = MODE_SECTION; /* save failed: stay, show the error */
        return 0;
    }
    if (key == 'q' || key == 3)
        return 1; /* discard: caller rolls back to saved */
    if (key == KEY_ESC)
        ui->mode = MODE_SECTION;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

/** Non-tty / TERM=dumb: print the current configuration. */
static int print_current_config(Ui *ui)
{
    Draft *d = &ui->draft;
    char *path = config_json_path();
    char *startup = startup_path();
    fprintf(stderr,
            "crush config: needs an interactive terminal.\n"
            "Current configuration (from %s):\n", path);
    printf("theme: %s\nformat: %s\nsymbol: %s\ndistro: %s\n",
           d->theme, d->format, d->symbol, d->distro);
    for (int i = 0; i < NCOLORS; i++)
        printf("color %s: %s\n", color_labels[i], d->colors[i]);
    printf("show_exit_code: %s\nshow_git: %s\nreport_deaths: %s\n"
           "completion: %s\nautosuggestions: %s\n"
           "syntax_highlighting: %s\nicons: %s\n"
           "listing_colors: %s\nfont_family: %s\n",
           d->show_exit_code ? "true" : "false",
           d->show_git ? "true" : "false",
           d->report_deaths ? "true" : "false",
           d->completion ? "true" : "false",
           d->autosuggestions ? "true" : "false",
           d->syntax_highlighting ? "true" : "false",
           draft_icons_name(d),
           d->listing_colors ? "true" : "false",
           d->font_family[0] ? d->font_family : "(not chosen)");
    printf("startup.crush: %s (%s)\n", startup,
           startup_state_text(startup_state()));
    for (int i = 0; i < NEXTRAS; i++)
        if (ui->extra_installed[i])
            printf("extra installed: %s\n", extras[i].id);
    free(path);
    free(startup);
    return 1;
}

static void ui_free(Ui *ui)
{
    draft_free(&ui->draft);
    draft_free(&ui->saved);
    draft_free(&ui->snapshot);
    draft_free(&ui->ch_snapshot);
    draft_free(&ui->edit_snapshot);
    for (int i = 0; i < ui->undo_len; i++)
        draft_free(&ui->undo[i]);
}

int configurator_run_ex(ConfiguratorResult *result)
{
    if (result)
        memset(result, 0, sizeof(*result));
    Ui ui;
    memset(&ui, 0, sizeof(ui));
    ui.result = result;
    draft_from_globals(&ui.draft);
    draft_clone(&ui.saved, &ui.draft);
    draft_clone(&ui.snapshot, &ui.draft);
    draft_clone(&ui.ch_snapshot, &ui.draft);
    draft_clone(&ui.edit_snapshot, &ui.draft);
    ui.mode = MODE_SECTION;
    ui.section = SEC_LOOK;
    ui_refresh_extras(&ui);
    ui.malformed_json = config_json_malformed();

    char *json_path = config_json_path();
    ui.first_run = !file_exists(json_path) &&
                   startup_state() == CONFIG_STARTUP_MISSING;
    free(json_path);

    /* Starting selections: current theme in Look (My distro on
     * first run), the matching answer in Font. */
    int theme_idx = theme_index_of(ui.draft.theme);
    ui.sel[SEC_LOOK] = ui.first_run
                           ? 1
                           : 1 + NIDENTITY + 1 +
                                 (theme_idx >= 0 ? theme_idx : 0);
    ui.sel[SEC_STARTUP] = 4; /* the create/migrate action row */
    ui.sel[SEC_FONT] = resolve_icons(&ui.draft) == CRUSH_ICONS_UNICODE
                           ? 3
                       : resolve_icons(&ui.draft) == CRUSH_ICONS_NONE
                           ? 4
                           : 2;

    const char *term = getenv("TERM");
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) ||
        (term && strcmp(term, "dumb") == 0)) {
        int rc = print_current_config(&ui);
        ui_free(&ui);
        return rc;
    }
    if (tcgetpgrp(STDIN_FILENO) != getpgrp()) {
        /* Pipeline/background inside the shell: a summary into the
         * pipe would corrupt its output, so only say why. */
        fprintf(stderr, "crush config: needs the foreground "
                        "terminal.\n");
        ui_free(&ui);
        return 1;
    }

    if (ui.malformed_json)
        ui_set_status(&ui, "config.json could not be read; saving "
                           "keeps a copy as config.json.bak");
    else if (no_config_env())
        ui_set_status(&ui, "Note: CRUSH_NO_CONFIG is set — saving "
                           "writes the file, but crush ignores it.");
    else if (ui.first_run)
        ui_set_status(&ui, "Welcome! Enter applies and saves; "
                           "nothing is written until you choose.");
    else
        ui_set_status(&ui, "Enter applies and saves in the "
                           "catalogue; fine-tuning saves with s.");

    if (term_enter() != 0) {
        fprintf(stderr, "crush config: could not use the terminal: %s\n",
                strerror(errno));
        ui_free(&ui);
        return 1;
    }

    enter_section(&ui, SEC_LOOK); /* catalogue first, previewing */

    int done = 0;
    while (!done) {
        got_winch = 0;
        ui_draw(&ui);
        int key = read_key();
        if (key == KEY_EOF)
            break; /* stdin closed: leave, rolling back unsaved */
        if (key == KEY_NONE)
            continue; /* resize or stray sequence: just redraw */
        if (key == 4 && ui.mode != MODE_EDIT &&
            ui.mode != MODE_SEARCH) /* Ctrl-D quits like q */
            key = 'q';
        switch (ui.mode) {
        case MODE_SECTION: done = handle_section_key(&ui, key); break;
        case MODE_CHOOSER: handle_chooser_key(&ui, key); break;
        case MODE_EDIT: handle_edit_key(&ui, key); break;
        case MODE_SEARCH: handle_search_key(&ui, key); break;
        case MODE_HELP:
            ui.mode = MODE_SECTION; /* any key closes help */
            break;
        case MODE_CONFIRM: done = handle_confirm_key(&ui, key); break;
        }
        draft_apply(&ui.draft); /* keep live globals in sync */
    }

    term_leave();
    /* Roll back anything unsaved: globals keep the on-disk state. */
    draft_apply(&ui.saved);
    int rc = g_terminate_sig ? 128 + g_terminate_sig
             : ui.save_failed ? 1 : 0;
    ui_free(&ui);
    return rc;
}

int configurator_run(void)
{
    return configurator_run_ex(NULL);
}
