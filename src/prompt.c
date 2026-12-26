/**
 * @file prompt.c
 * @brief Dynamic prompt builder (see prompt.h, docs/CUSTOMIZATION.md).
 *
 * Placeholders: {cwd} {cwd_short} {git} {git_status} {venv}
 * {distro} {os} {distro_name} {cwd_icon} {user} {host} {time}
 * {status} {exit_code} {duration} {jobs} {newline}. A placeholder
 * that expands to nothing swallows one neighbouring space, so
 * "{cwd} {git} {status}" has no double space outside a repository.
 * When the format already contains {status} / {exit_code} /
 * {duration}, the corresponding automatic piece (trailing arrow,
 * [code] prefix, took prefix) is suppressed.
 *
 * Colours are specs from the config (names, bright-*, styles, hex);
 * config_color_escape() in config.c translates them, honouring
 * NO_COLOR and TERM=dumb.
 */
#include "crush.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

/* All settings come from g_cfg (config.h). */

/* ------------------------------------------------------------------ */
/* Colours                                                             */
/* ------------------------------------------------------------------ */

/** Append text wrapped in colour + \001..\002 markers (or bare). */
static void sb_put_colored(StrBuf *b, const char *color, const char *text)
{
    char code[128];
    config_color_escape(color, code, sizeof(code));
    if (!code[0]) {
        sb_puts(b, text);
        return;
    }
    sb_putc(b, '\001');
    sb_puts(b, code);
    sb_putc(b, '\002');
    sb_puts(b, text);
    sb_putc(b, '\001');
    sb_puts(b, "\033[0m");
    sb_putc(b, '\002');
}

/* ------------------------------------------------------------------ */
/* Segment values                                                      */
/* ------------------------------------------------------------------ */

/* Directory/branch/user names are hostile input to the terminal:
 * control bytes (ESC above all) render as '?', never as escapes. */
static char *sanitize_segment(char *owned)
{
    if (owned)
        for (char *p = owned; *p; p++)
            if ((unsigned char)*p < 0x20 || *p == 0x7F)
                *p = '?';
    return owned;
}

static char *short_cwd(void)
{
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd)))
        return xstrdup("?");
    const char *home = home_dir();
    if (home && *home) {
        size_t hlen = strlen(home);
        /* Only abbreviate at a path boundary: /home/user2 is not
         * inside /home/user. */
        if (strcmp(cwd, home) == 0)
            return xstrdup("~");
        if (strncmp(cwd, home, hlen) == 0 && cwd[hlen] == '/') {
            StrBuf b = {0};
            sb_putc(&b, '~');
            sb_puts(&b, cwd + hlen);
            return sb_steal(&b);
        }
    }
    return xstrdup(cwd);
}

static char *cwd_short(void)
{
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd)))
        return xstrdup("?");
    const char *home = home_dir();
    if (home && strcmp(cwd, home) == 0)
        return xstrdup("~");
    if (strcmp(cwd, "/") == 0)
        return xstrdup("/");
    const char *slash = strrchr(cwd, '/');
    return xstrdup(slash ? slash + 1 : cwd);
}

/** Read a HEAD file: branch name, or short hash when detached. */
static char *read_head(const char *head_path)
{
    FILE *f = fopen(head_path, "r");
    if (!f)
        return NULL;
    char line[512];
    char *res = NULL;
    if (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        const char *prefix = "ref: refs/heads/";
        if (strncmp(line, prefix, strlen(prefix)) == 0)
            res = xstrdup(line + strlen(prefix));
        else if (line[0])
            res = xstrndup(line, 7); /* detached HEAD: short commit */
    }
    fclose(f);
    return res;
}

static char *git_branch(void)
{
    char dir[PATH_MAX];
    if (!getcwd(dir, sizeof(dir)))
        return NULL;
    for (;;) {
        char *git = path_join(dir, ".git");
        char *head = path_join(git, "HEAD");
        char *branch = read_head(head);
        free(head);
        if (branch) {
            free(git);
            return branch;
        }
        /* Worktree/submodule: .git is a file "gitdir: <path>". */
        FILE *f = fopen(git, "r");
        if (f) {
            char line[PATH_MAX];
            if (fgets(line, sizeof(line), f) &&
                strncmp(line, "gitdir:", 7) == 0) {
                char *target = line + 7;
                while (*target == ' ' || *target == '\t')
                    target++;
                target[strcspn(target, "\r\n")] = '\0';
                char *gitdir = target[0] == '/'
                    ? xstrdup(target) : path_join(dir, target);
                char *h = path_join(gitdir, "HEAD");
                branch = read_head(h);
                free(h);
                free(gitdir);
            }
            fclose(f);
            free(git);
            return branch; /* found a .git: stop walking up */
        }
        free(git);
        char *slash = strrchr(dir, '/');
        if (!slash)
            return NULL;
        if (slash == dir) {
            if (dir[1] == '\0')
                return NULL; /* already at / */
            dir[1] = '\0';   /* next iteration checks / itself */
        } else {
            *slash = '\0';
        }
    }
}

static char *user_name(void)
{
    const char *user = getenv("USER");
    if (user && *user)
        return xstrdup(user);
    struct passwd *pw = getpwuid(getuid());
    return xstrdup(pw && pw->pw_name ? pw->pw_name : "");
}

static char *host_name(void)
{
    char buf[256];
    if (gethostname(buf, sizeof(buf)) != 0)
        return xstrdup("");
    buf[sizeof(buf) - 1] = '\0';
    char *dot = strchr(buf, '.'); /* short name only */
    if (dot)
        *dot = '\0';
    return xstrdup(buf);
}

static char *time_now(void)
{
    char buf[16];
    time_t now = time(NULL);
    struct tm tmv;
    if (!localtime_r(&now, &tmv) ||
        strftime(buf, sizeof(buf), "%H:%M", &tmv) == 0)
        return xstrdup("");
    return xstrdup(buf);
}

static int duration_visible(double last_duration_s)
{
    return last_duration_s > 0 &&
           last_duration_s * 1000.0 >= (double)g_cfg.duration_over_ms;
}


/* ------------------------------------------------------------------ */
/* Environment overrides for g_cfg toggles                             */
/*                                                                     */
/* terminal.integration / terminal.title / prompt.distro /           */
/* greeting.enabled live in g_cfg (config.c is the only reader of    */
/* config.json); CRUSH_* environment variables override them for a   */
/* single session.                                                    */
/* ------------------------------------------------------------------ */

static int env_bool(const char *name, int fallback)
{
    const char *v = getenv(name);
    if (!v || !*v)
        return fallback;
    return !(strcmp(v, "0") == 0 || strcmp(v, "false") == 0 ||
             strcmp(v, "no") == 0 || strcmp(v, "off") == 0);
}

/* ------------------------------------------------------------------ */
/* Distro identity ({distro} / {os} / {distro_name})                  */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *id;
    const char *name;
    const char *glyph; /* Nerd Font nf-linux-* private-use glyph */
    const char *brand; /* brand colour spec */
    const char *badge; /* unicode fallback, explicit choice only */
} Distro;

static const Distro distros[] = {
    { "arch",        "Arch Linux",      "\uF303", "#1793d1", "[A]" },
    { "pop",         "Pop!_OS",         "\uF32A", "#48b9c7", "[P!]" },
    { "ubuntu",      "Ubuntu",          "\uF31B", "#e95420", "[U]" },
    { "debian",      "Debian",          "\uF306", "#a80030", "[D]" },
    { "fedora",      "Fedora",          "\uF30A", "#51a2da", "[F]" },
    { "manjaro",     "Manjaro",         "\uF312", "#35bf5c", "[M]" },
    { "opensuse",    "openSUSE",        "\uF314", "#73ba25", "[S]" },
    { "opensuse-tumbleweed", "openSUSE", "\uF314", "#73ba25", "[S]" },
    { "opensuse-leap", "openSUSE",      "\uF314", "#73ba25", "[S]" },
    { "sles",        "openSUSE",        "\uF314", "#73ba25", "[S]" },
    { "linuxmint",   "Linux Mint",      "\uF30E", "#87cf3e", "[M]" },
    { "mint",        "Linux Mint",      "\uF30E", "#87cf3e", "[M]" },
    { "gentoo",      "Gentoo",          "\uF30D", "#54487a", "[G]" },
    { "nixos",       "NixOS",           "\uF313", "#5277c3", "[N]" },
    { "void",        "Void Linux",      "\uF32E", "#478061", "[V]" },
    { "alpine",      "Alpine",          "\uF300", "#0d597f", "[A]" },
    { "centos",      "CentOS",          "\uF304", "#932279", "[C]" },
    { "rhel",        "Red Hat",         "\uF316", "#ee0000", "[R]" },
    { "elementary",  "elementary OS",   "\uF309", "#3689e6", "[e]" },
    { "endeavouros", "EndeavourOS",     "\uF322", "#7f3fbf", "[E]" },
    { "kali",        "Kali Linux",      "\uF327", "#557c94", "[K]" },
    { "raspbian",    "Raspberry Pi OS", "\uF315", "#c51a4a", "[pi]" },
    { "raspberrypi", "Raspberry Pi OS", "\uF315", "#c51a4a", "[pi]" },
    { NULL, NULL, NULL, NULL, NULL }
};

static const Distro generic_linux = {
    "linux", "Linux", "\uF17C", "none", "[L]"
};

static const Distro *distro_by_id(const char *id)
{
    if (!id)
        return NULL;
    for (int i = 0; distros[i].id; i++)
        if (strcmp(distros[i].id, id) == 0)
            return &distros[i];
    return NULL;
}

/** Read one KEY=value from an os-release file (unquoted). */
static char *os_release_value(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return NULL;
    char *line = NULL;
    size_t cap = 0;
    char *res = NULL;
    size_t klen = strlen(key);
    while (getline(&line, &cap, f) > 0) {
        if (strncmp(line, key, klen) != 0 || line[klen] != '=')
            continue;
        char *v = line + klen + 1;
        v[strcspn(v, "\r\n")] = '\0';
        size_t n = strlen(v);
        if (n >= 2 && ((v[0] == '"' && v[n - 1] == '"') ||
                       (v[0] == '\'' && v[n - 1] == '\''))) {
            v[n - 1] = '\0';
            v++;
        }
        res = xstrdup(v);
        break;
    }
    free(line);
    fclose(f);
    return res;
}

/* Resolved identity, cached: detection reads os-release once;
 * CRUSH_DISTRO / g_cfg.distro are re-checked cheaply through the
 * stamp, so `crush reload` and the configurator take effect. */
typedef struct {
    const Distro *distro; /* NULL: none/custom/no detection */
    char *custom;         /* literal glyph, "crab" rendered, or NULL */
    int explicit_choice;  /* user asked for this identity */
    int resolved;
    char *stamp;          /* env+config value the cache was built for */
} Identity;

static Identity identity;

static void resolve_identity(void)
{
    const char *env = getenv("CRUSH_DISTRO");
    const char *want = env ? env
                           : (g_cfg.distro ? g_cfg.distro : "auto");
    const char *stamp = want ? want : "";
    if (identity.resolved && identity.stamp &&
        strcmp(identity.stamp, stamp) == 0)
        return;
    free(identity.custom);
    free(identity.stamp);
    memset(&identity, 0, sizeof(identity));
    identity.resolved = 1;
    identity.stamp = xstrdup(stamp);

    if (want && strcmp(want, "none") == 0) {
        identity.explicit_choice = 1;
    } else if (want && strcmp(want, "crab") == 0) {
        identity.custom = xstrdup("\U0001F980"); /* crab */
        identity.explicit_choice = 1;
    } else if (want && strcmp(want, "auto") != 0 &&
               distro_by_id(want)) {
        identity.distro = distro_by_id(want);
        identity.explicit_choice = 1;
    } else if (want && strcmp(want, "auto") != 0 && *want) {
        identity.custom = xstrdup(want); /* literal custom glyph */
        identity.explicit_choice = 1;
    } else {
        /* auto: /etc/os-release, then /usr/lib/os-release;
         * CRUSH_OS_RELEASE is the documented test override. */
        const char *paths[3];
        const char *override = getenv("CRUSH_OS_RELEASE");
        paths[0] = override ? override : "/etc/os-release";
        paths[1] = "/usr/lib/os-release";
        paths[2] = NULL;
        for (int i = 0; paths[i] && !identity.distro; i++) {
            char *id = os_release_value(paths[i], "ID");
            if (!id)
                continue;
            identity.distro = distro_by_id(id);
            if (!identity.distro) {
                char *like = os_release_value(paths[i], "ID_LIKE");
                if (like) {
                    char *save = NULL;
                    for (char *tok = strtok_r(like, " \t", &save); tok;
                         tok = strtok_r(NULL, " \t", &save)) {
                        identity.distro = distro_by_id(tok);
                        if (identity.distro)
                            break;
                    }
                    free(like);
                }
            }
            if (!identity.distro)
                identity.distro = &generic_linux;
            free(id);
        }
    }
}

/** Glyph/badge text for {distro}, or "" when it should vanish.
 *  Nerd icons: brand glyph. Unicode icons: badge only when the
 *  user explicitly chose a distro (a badge pretending to be a
 *  logo is worse than none in auto). No icons: nothing, except
 *  an explicit crab/custom glyph, which is text, not an icon. */
static char *distro_text(const char **color_out)
{
    resolve_identity();
    *color_out = "none";
    if (identity.custom)
        return xstrdup(identity.custom);
    if (!identity.distro)
        return xstrdup("");
    CrushIconMode icons = listing_resolve_icons(g_cfg.listing_icons);
    if (icons == CRUSH_ICONS_NERD) {
        *color_out = identity.distro->brand;
        return xstrdup(identity.distro->glyph);
    }
    if (icons == CRUSH_ICONS_UNICODE && identity.explicit_choice) {
        *color_out = identity.distro->brand;
        return xstrdup(identity.distro->badge);
    }
    return xstrdup("");
}

static char *distro_name_text(void)
{
    resolve_identity();
    if (identity.distro)
        return xstrdup(identity.distro->name);
    return xstrdup("");
}

/* ------------------------------------------------------------------ */
/* Git repository discovery + {git_status}                             */
/* ------------------------------------------------------------------ */

/** Locate the work tree root and .git directory for cwd.
 *  Returns 1 and fills owned *root_out / *gitdir_out, else 0. */
static int find_repo(char **root_out, char **gitdir_out)
{
    char dir[PATH_MAX];
    *root_out = NULL;
    *gitdir_out = NULL;
    if (!getcwd(dir, sizeof(dir)))
        return 0;
    for (;;) {
        char *git = path_join(dir, ".git");
        struct stat st;
        if (stat(git, &st) == 0 && S_ISDIR(st.st_mode)) {
            *root_out = xstrdup(dir);
            *gitdir_out = git;
            return 1;
        }
        FILE *f = fopen(git, "r");
        if (f) {
            char line[PATH_MAX];
            int ok = 0;
            if (fgets(line, sizeof(line), f) &&
                strncmp(line, "gitdir:", 7) == 0) {
                char *target = line + 7;
                while (*target == ' ' || *target == '\t')
                    target++;
                target[strcspn(target, "\r\n")] = '\0';
                *root_out = xstrdup(dir);
                *gitdir_out = target[0] == '/' ? xstrdup(target)
                                               : path_join(dir, target);
                ok = 1;
            }
            fclose(f);
            free(git);
            return ok; /* found a .git: stop walking up */
        }
        free(git);
        char *slash = strrchr(dir, '/');
        if (!slash)
            return 0;
        if (slash == dir) {
            if (dir[1] == '\0')
                return 0;
            dir[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
}

typedef struct {
    int modified, staged, untracked, stashed;
    int ahead, behind;
} GitStatus;

/** Run `git status --porcelain=v2 --branch` in root with a hard
 *  timeout (default 200 ms, CRUSH_GIT_STATUS_TIMEOUT_MS overrides):
 *  the prompt never stalls visibly on a huge or wedged repo, and
 *  outside a repo this is never called at all. */
static int git_status_run(const char *root, GitStatus *gs)
{
    memset(gs, 0, sizeof(*gs));
    int timeout_ms = 200;
    const char *tenv = getenv("CRUSH_GIT_STATUS_TIMEOUT_MS");
    if (tenv) {
        long v = strtol(tenv, NULL, 10);
        if (v > 0)
            timeout_ms = v > 10000 ? 10000 : (int)v;
    }
    int pipefd[2];
    if (pipe(pipefd) != 0)
        return 0;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return 0;
    }
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        if (chdir(root) != 0)
            _exit(127);
        execlp("git", "git", "status", "--porcelain=v2", "--branch",
               "--untracked-files=normal", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    StrBuf out = {0};
    int ok = 1, truncated = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - start.tv_sec) * 1000 +
                       (now.tv_nsec - start.tv_nsec) / 1000000;
        long remain = timeout_ms - elapsed;
        if (remain <= 0) {
            ok = 0;
            break;
        }
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
        int rc = poll(&pfd, 1, (int)remain);
        if (rc < 0 && errno == EINTR)
            continue; /* SIGCHLD etc.: recompute the deadline */
        if (rc < 0) {
            ok = 0;
            break;
        }
        if (rc == 0) {
            ok = 0;
            break;
        }
        char chunk[4096];
        ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            ok = 0;
            break;
        }
        if (n == 0)
            break; /* EOF: git finished */
        sb_putn(&out, chunk, (size_t)n);
        if (out.len > 1024 * 1024) {
            truncated = 1;
            break; /* enough to know the flags; stop reading */
        }
    }
    close(pipefd[0]);
    if (!ok || truncated)
        kill(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        /* retry on EINTR only; ECHILD must not spin */
    }
    if (!ok || (!truncated &&
                (!WIFEXITED(status) || WEXITSTATUS(status) != 0))) {
        sb_free(&out);
        return 0;
    }
    char *save = NULL;
    for (char *line = out.buf ? strtok_r(out.buf, "\n", &save) : NULL;
         line;
         line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "# branch.ab ", 12) == 0) {
            int a = 0, b = 0;
            if (sscanf(line + 12, "+%d -%d", &a, &b) == 2) {
                gs->ahead = a;
                gs->behind = b;
            }
        } else if (line[0] == '?' && line[1] == ' ') {
            gs->untracked = 1;
        } else if ((line[0] == '1' || line[0] == '2' || line[0] == 'u') &&
                   line[1] == ' ' && line[2] && line[3]) {
            if (line[2] != '.')
                gs->staged = 1;
            if (line[3] != '.')
                gs->modified = 1;
        }
    }
    sb_free(&out);
    return 1;
}

/* Memoised for one build_prompt() call so a format naming
 * {git_status} twice forks once; reset by build_prompt(). */
static char *build_status_cache = NULL;
static int build_status_done = 0;

static char *git_status_text(void)
{
    if (build_status_done)
        return xstrdup(build_status_cache ? build_status_cache : "");
    build_status_done = 1;
    free(build_status_cache);
    build_status_cache = xstrdup("");
    if (!g_cfg.show_git)
        return xstrdup("");
    char *root = NULL, *gitdir = NULL;
    if (!find_repo(&root, &gitdir))
        return xstrdup("");
    GitStatus gs;
    int have = git_status_run(root, &gs);
    /* Stash: refs/stash reflog, readable without git. */
    char *stash_log = path_join(gitdir, "logs/refs/stash");
    struct stat st;
    if (stat(stash_log, &st) == 0 && st.st_size > 0)
        gs.stashed = 1;
    free(stash_log);
    free(root);
    free(gitdir);
    if (!have && !gs.stashed)
        return xstrdup("");
    StrBuf b = {0};
    if (gs.modified)
        sb_puts(&b, "\u25CF");       /* ● modified */
    if (gs.staged)
        sb_puts(&b, "+");            /* + staged */
    if (gs.untracked)
        sb_puts(&b, "?");            /* ? untracked */
    if (gs.ahead > 0)
        sb_printf(&b, "\u21E1%d", gs.ahead);  /* ⇡n ahead */
    if (gs.behind > 0)
        sb_printf(&b, "\u21E3%d", gs.behind); /* ⇣n behind */
    if (gs.stashed)
        sb_puts(&b, "\u2261");       /* ≡ stashed */
    free(build_status_cache);
    build_status_cache = sb_steal(&b);
    return xstrdup(build_status_cache);
}

static char *venv_text(void)
{
    const char *venv = getenv("VIRTUAL_ENV");
    if (!venv || !*venv)
        venv = getenv("CONDA_DEFAULT_ENV");
    if (!venv || !*venv)
        return xstrdup("");
    const char *base = strrchr(venv, '/');
    base = (base && base[1]) ? base + 1 : venv;
    /* A trailing slash (VIRTUAL_ENV=/x/myenv/) names the parent. */
    StrBuf name = {0};
    sb_puts(&name, base);
    while (name.len > 1 && name.buf[name.len - 1] == '/')
        name.buf[--name.len] = '\0';
    const char *slash = strrchr(name.buf, '/');
    StrBuf b = {0};
    sb_printf(&b, "(%s)", slash ? slash + 1 : name.buf);
    sb_free(&name);
    return sb_steal(&b);
}

static char *cwd_icon_text(void)
{
    CrushIconMode icons = listing_resolve_icons(g_cfg.listing_icons);
    if (icons == CRUSH_ICONS_NONE)
        return xstrdup("");
    if (icons == CRUSH_ICONS_UNICODE)
        return xstrdup("\u25B8"); /* ▸ */
    char cwd[PATH_MAX];
    const char *home = home_dir();
    if (getcwd(cwd, sizeof(cwd)) && home && strcmp(cwd, home) == 0)
        return xstrdup("\uF015"); /* home */
    char *root = NULL, *gitdir = NULL;
    if (find_repo(&root, &gitdir)) {
        free(root);
        free(gitdir);
        return xstrdup("\uF115"); /* open folder: in a repo */
    }
    return xstrdup("\uF07B");     /* folder */
}

/* ------------------------------------------------------------------ */
/* Prompt assembly                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char *rendered; /* coloured text, owned; "" when empty */
    int empty;
    char last_visible; /* last visible byte, 0 when empty */
} Segment;

static Segment segment_plain(char *owned_text)
{
    Segment s;
    s.empty = !owned_text || !*owned_text;
    s.last_visible = s.empty ? 0 : owned_text[strlen(owned_text) - 1];
    s.rendered = owned_text ? owned_text : xstrdup("");
    return s;
}

static Segment segment_colored(const char *color, char *owned_text)
{
    if (!owned_text || !*owned_text) {
        free(owned_text);
        return segment_plain(xstrdup(""));
    }
    Segment s;
    s.empty = 0;
    s.last_visible = owned_text[strlen(owned_text) - 1];
    StrBuf b = {0};
    sb_put_colored(&b, color, owned_text);
    free(owned_text);
    s.rendered = sb_steal(&b);
    return s;
}

static Segment placeholder_value(const char *name, double last_duration_s)
{
    if (strcmp(name, "cwd") == 0)
        return segment_colored(g_cfg.color_cwd,
                               sanitize_segment(short_cwd()));
    if (strcmp(name, "cwd_short") == 0)
        return segment_colored(g_cfg.color_cwd,
                               sanitize_segment(cwd_short()));
    if (strcmp(name, "git") == 0) {
        if (!g_cfg.show_git)
            return segment_plain(xstrdup(""));
        char *branch = git_branch();
        if (!branch)
            return segment_plain(xstrdup(""));
        StrBuf b = {0};
        sb_printf(&b, "(%s)", sanitize_segment(branch));
        free(branch);
        return segment_colored(g_cfg.color_git, sb_steal(&b));
    }
    if (strcmp(name, "git_status") == 0)
        return segment_colored(g_cfg.color_git, git_status_text());
    if (strcmp(name, "venv") == 0)
        return segment_colored(g_cfg.color_user,
                               sanitize_segment(venv_text()));
    if (strcmp(name, "distro") == 0 || strcmp(name, "os") == 0) {
        const char *color = "none";
        char *text = distro_text(&color);
        return segment_colored(color, text);
    }
    if (strcmp(name, "distro_name") == 0)
        return segment_plain(distro_name_text());
    if (strcmp(name, "cwd_icon") == 0)
        return segment_colored(g_cfg.color_cwd, cwd_icon_text());
    if (strcmp(name, "user") == 0)
        return segment_colored(g_cfg.color_user,
                               sanitize_segment(user_name()));
    if (strcmp(name, "host") == 0)
        return segment_colored(g_cfg.color_host,
                               sanitize_segment(host_name()));
    if (strcmp(name, "time") == 0)
        return segment_colored(g_cfg.color_time, time_now());
    if (strcmp(name, "status") == 0) {
        const char *symbol = g_cfg.symbol ? g_cfg.symbol : "❯";
        const char *color = g_last_status == 0 ? g_cfg.color_ok : g_cfg.color_err;
        return segment_colored(color, xstrdup(symbol));
    }
    if (strcmp(name, "exit_code") == 0) {
        if (!g_cfg.show_exit_code || g_last_status == 0)
            return segment_plain(xstrdup(""));
        StrBuf b = {0};
        sb_printf(&b, "[%d]", g_last_status);
        return segment_plain(sb_steal(&b));
    }
    if (strcmp(name, "duration") == 0) {
        if (!duration_visible(last_duration_s))
            return segment_plain(xstrdup(""));
        StrBuf b = {0};
        sb_printf(&b, "took %.1fs", last_duration_s);
        return segment_plain(sb_steal(&b));
    }
    if (strcmp(name, "jobs") == 0) {
        /* The REPL reaps before building the prompt, so this count
         * is current; do not reap here (it would eat death reports). */
        int n = jobs_active_count();
        if (n <= 0)
            return segment_plain(xstrdup(""));
        StrBuf b = {0};
        sb_printf(&b, "[%d job%s]", n, n == 1 ? "" : "s");
        return segment_plain(sb_steal(&b));
    }
    /* "newline" */
    return segment_plain(xstrdup("\n"));
}

static const char *const placeholder_names[] = {
    "cwd", "cwd_short", "git", "git_status", "venv", "distro", "os",
    "distro_name", "cwd_icon", "user", "host", "time",
    "status", "exit_code", "duration", "jobs", "newline", NULL
};

/** If p starts a known "{name}", return the name and its total length. */
static const char *match_placeholder(const char *p, size_t *len)
{
    if (p[0] != '{')
        return NULL;
    for (int i = 0; placeholder_names[i]; i++) {
        size_t n = strlen(placeholder_names[i]);
        if (strncmp(p + 1, placeholder_names[i], n) == 0 && p[1 + n] == '}') {
            *len = n + 2;
            return placeholder_names[i];
        }
    }
    return NULL;
}

char *build_prompt(double last_duration_s)
{
    build_status_done = 0;
    const char *fmt = g_cfg.prompt_format ? g_cfg.prompt_format
                                          : "{cwd} {git} {status}";
    /* Identity by default: with the stock format and a distro
     * glyph to show, the logo leads the prompt. A user-set format
     * is never rewritten; {distro} is simply available in it. */
    char *default_fmt = NULL;
    if (strcmp(fmt, "{cwd} {git} {status}") == 0) {
        const char *color = NULL;
        char *glyph = distro_text(&color);
        if (*glyph) {
            default_fmt = xstrdup("{distro} {cwd} {git} {status}");
            fmt = default_fmt;
        }
        free(glyph);
    }
    int has_status = strstr(fmt, "{status}") != NULL;
    int has_exit = strstr(fmt, "{exit_code}") != NULL;
    int has_duration = strstr(fmt, "{duration}") != NULL;

    StrBuf out = {0};
    char last_visible = 0;

    /* Automatic prefixes, suppressed when the format places them. */
    if (!has_duration && duration_visible(last_duration_s)) {
        sb_printf(&out, "took %.1fs ", last_duration_s);
        last_visible = ' ';
    }
    if (!has_exit && g_cfg.show_exit_code && g_last_status != 0) {
        sb_printf(&out, "[%d] ", g_last_status);
        last_visible = ' ';
    }

    const char *p = fmt;
    while (*p) {
        size_t plen = 0;
        const char *name = match_placeholder(p, &plen);
        if (!name) {
            sb_putc(&out, *p);
            last_visible = *p;
            p++;
            continue;
        }
        Segment seg = placeholder_value(name, last_duration_s);
        p += plen;
        if (seg.empty) {
            /* Swallow one neighbouring space so vanished segments
             * leave no double space / dangling trailing space. */
            if (*p == ' ')
                p++;
            else if (out.len > 0 && out.buf[out.len - 1] == ' ') {
                out.buf[--out.len] = '\0';
                last_visible = out.len > 0 ? 'x' : 0;
            }
            free(seg.rendered);
            continue;
        }
        sb_puts(&out, seg.rendered);
        last_visible = seg.last_visible;
        free(seg.rendered);
    }

    if (!has_status) {
        if (out.len > 0 && last_visible != ' ' && last_visible != '\n')
            sb_putc(&out, ' ');
        const char *symbol = g_cfg.symbol ? g_cfg.symbol : "❯";
        const char *color = g_last_status == 0 ? g_cfg.color_ok : g_cfg.color_err;
        sb_put_colored(&out, color, symbol);
        if (*symbol)
            last_visible = symbol[strlen(symbol) - 1];
    }

    if (out.len > 0 && last_visible != ' ' && last_visible != '\n')
        sb_putc(&out, ' ');
    free(default_fmt);
    return sb_steal(&out);
}

int prompt_display_width(const char *prompt)
{
    if (!prompt)
        return 0;
    /* Only the last line matters to the editor. */
    const char *last = strrchr(prompt, '\n');
    const char *p = last ? last + 1 : prompt;
    int width = 0;
    while (*p) {
        if (*p == '\001') { /* marker span: skip to \002 */
            while (*p && *p != '\002')
                p++;
            if (*p)
                p++;
        } else if (*p == '\033' && p[1] == ']') { /* OSC: to BEL/ST */
            p += 2;
            while (*p && *p != '\a' &&
                   !(*p == '\033' && p[1] == '\\'))
                p++;
            if (*p == '\a')
                p++;
            else if (*p)
                p += 2;
        } else if (*p == '\033' && p[1] == '[') { /* raw CSI sequence */
            p += 2;
            while (*p && !isalpha((unsigned char)*p))
                p++;
            if (*p)
                p++;
        } else {
            const char *start = p;
            while (*p && *p != '\001' && *p != '\033')
                p++;
            width += utf8_width(start, (size_t)(p - start));
        }
    }
    return width;
}

/* ------------------------------------------------------------------ */
/* Terminal integration: OSC 7 / OSC 133 / title / greeting            */
/*                                                                     */
/* Declared in prompt.h. Everything is                               */
/* gated on an interactive session with a tty stdout,                 */
/* terminal.integration (default on) and a non-dumb TERM; scripts,   */
/* -c and pipes emit nothing.                                        */
/* ------------------------------------------------------------------ */

static int terminal_usable(void)
{
    if (!g_interactive || !isatty(STDOUT_FILENO))
        return 0;
    const char *term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0)
        return 0;
    return 1;
}

int crush_terminal_integration_enabled(void)
{
    if (!terminal_usable())
        return 0;
    return env_bool("CRUSH_TERMINAL_INTEGRATION",
                    g_cfg.terminal_integration);
}

static int terminal_title_enabled(void)
{
    if (!crush_terminal_integration_enabled())
        return 0;
    return env_bool("CRUSH_TERMINAL_TITLE", g_cfg.terminal_title);
}

/** OSC 7 (cwd report), OSC 133;A (prompt start) and the window
 *  title "cwd — crush", emitted before each prompt. */
void crush_terminal_before_prompt(void)
{
    if (!crush_terminal_integration_enabled())
        return;
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        char host[256];
        if (gethostname(host, sizeof(host)) != 0)
            snprintf(host, sizeof(host), "localhost");
        host[sizeof(host) - 1] = '\0';
        printf("\033]7;file://%s", host);
        for (const unsigned char *p = (const unsigned char *)cwd; *p; p++) {
            if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                (*p >= '0' && *p <= '9') ||
                strchr("/._-~", *p) != NULL)
                putchar(*p);
            else
                printf("%%%02X", *p);
        }
        printf("\a");
    }
    printf("\033]133;A\a");
    if (terminal_title_enabled()) {
        char *shortened = short_cwd();
        printf("\033]0;");
        for (const char *p = shortened; *p; p++)
            if ((unsigned char)*p >= 0x20 && *p != '\a')
                putchar((unsigned char)*p);
        printf(" \u2014 crush\a");
        free(shortened);
    }
    fflush(stdout);
}

/** OSC 133;B: input starts here (after the prompt). */
void crush_terminal_input_start(void)
{
    if (!crush_terminal_integration_enabled())
        return;
    printf("\033]133;B\a");
    fflush(stdout);
}

/** OSC 133;C: a command is about to run. */
void crush_terminal_command_start(void)
{
    if (!crush_terminal_integration_enabled())
        return;
    printf("\033]133;C\a");
    fflush(stdout);
}

/** OSC 133;D;<status>: the command finished. */
void crush_terminal_command_done(int status)
{
    if (!crush_terminal_integration_enabled())
        return;
    printf("\033]133;D;%d\a", status);
    fflush(stdout);
}

/** One-line greeting when greeting.enabled is on, else NULL.
 *  Interactive tty sessions only; never in scripts/-c/pipes. */
char *crush_greeting_line(void)
{
    if (!terminal_usable())
        return NULL;
    if (!env_bool("CRUSH_GREETING", g_cfg.greeting_enabled))
        return NULL;
    const char *color = NULL;
    char *glyph = distro_text(&color);
    StrBuf b = {0};
    if (*glyph)
        sb_printf(&b, "%s ", glyph);
    free(glyph);
    sb_printf(&b, "\U0001F980 crush %s \u2014 type 'crush config' "
                  "to personalise", CRUSH_VERSION);
    return sb_steal(&b);
}
