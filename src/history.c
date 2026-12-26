/**
 * @file history.c
 * @brief In-memory history + file persistence (see history.h).
 *
 * Path: g_cfg.history_file when set (config.c already expanded a
 * leading ~; expand again here so a programmatically set "~/..."
 * also works), else $XDG_DATA_HOME/crush/history, else
 * ~/.local/share/crush/history.
 *
 * g_cfg.history_max <= 0 disables history: nothing is loaded, added
 * or written (the existing file is left untouched).
 */
#include "crush.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

static StrVec entries; /* oldest first */

static char *history_path(void)
{
    if (g_cfg.history_file && *g_cfg.history_file)
        return expand_tilde(g_cfg.history_file);
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        char *dir = path_join(xdg, "crush");
        char *path = path_join(dir, "history");
        free(dir);
        return path;
    }
    const char *home = home_dir();
    if (!home)
        return xstrdup(".crush_history");
    char *p1 = path_join(home, ".local");
    char *p2 = path_join(p1, "share");
    char *p3 = path_join(p2, "crush");
    char *path = path_join(p3, "history");
    free(p1);
    free(p2);
    free(p3);
    return path;
}

/** Drop oldest entries until within the configured cap. */
static void trim_to_cap(void)
{
    if (g_cfg.history_max <= 0) {
        sv_free(&entries);
        return;
    }
    while (entries.len > g_cfg.history_max) {
        free(entries.items[0]);
        memmove(&entries.items[0], &entries.items[1],
                (size_t)entries.len * sizeof(char *)); /* incl. NULL */
        entries.len--;
    }
}

static int is_blank(const char *s)
{
    for (; *s; s++)
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r')
            return 0;
    return 1;
}

void history_load(void)
{
    sv_free(&entries);
    if (g_cfg.history_max <= 0)
        return;
    char *path = history_path();
    FILE *f = fopen(path, "r");
    free(path);
    if (!f)
        return; /* first run: missing file is not an error */
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) > 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        /* Undo history_save()'s escaping of embedded newlines. */
        StrBuf b = {0};
        for (char *p = line; *p; p++) {
            if (p[0] == '\\' && p[1] == 'n') {
                sb_putc(&b, '\n');
                p++;
            } else if (p[0] == '\\' && p[1] == '\\') {
                sb_putc(&b, '\\');
                p++;
            } else {
                sb_putc(&b, *p);
            }
        }
        char *entry = sb_steal(&b);
        if (!is_blank(entry)) {
            sv_push(&entries, entry);
            if (entries.len > g_cfg.history_max * 2)
                trim_to_cap(); /* bound memory on a huge file */
        } else {
            free(entry);
        }
    }
    free(line);
    fclose(f);
    trim_to_cap(); /* keep only the most recent history_max */
}

void history_add(const char *line)
{
    if (!line || g_cfg.history_max <= 0)
        return;
    if (is_blank(line))
        return;
    if (line[0] == ' ' || line[0] == '\t')
        return; /* leading space: keep it out of history (fish/bash) */
    if (g_cfg.history_ignore_dups && entries.len > 0 &&
        strcmp(entries.items[entries.len - 1], line) == 0)
        return;
    sv_push_dup(&entries, line);
    trim_to_cap();
}

/** mkdir -p for the parent directory of path. 0 ok, -1 on error. */
static int make_parent_dirs(const char *path)
{
    char *copy = xstrdup(path);
    int rc = 0;
    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0755) != 0 && errno != EEXIST)
                rc = -1;
            *p = '/';
            if (rc != 0)
                break;
        }
    }
    free(copy);
    return rc;
}

void history_save(void)
{
    if (g_cfg.history_max <= 0)
        return; /* disabled: do not touch the file */
    char *path = history_path();
    if (make_parent_dirs(path) != 0) {
        fprintf(stderr, "crush: history: cannot create directories for %s: %s\n",
                path, strerror(errno));
        free(path);
        return;
    }
    /* If the history path is a symlink, write through to its target
     * (the atomic rename below would otherwise replace the link). */
    char resolved[PATH_MAX];
    const char *target = path;
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode) &&
        realpath(path, resolved) != NULL)
        target = resolved;

    /* Write to a temp file in the same directory and rename, so a
     * crash mid-save cannot truncate the existing history. 0600:
     * command history can contain secrets. */
    static int counter = 0;
    char *tmp_path = NULL;
    int fd = -1;
    for (int attempt = 0; attempt < 100 && fd < 0; attempt++) {
        StrBuf tmp = {0};
        sb_printf(&tmp, "%s.tmp%ld.%d", target, (long)getpid(), counter++);
        free(tmp_path);
        tmp_path = sb_steal(&tmp);
        fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST)
            break;
    }
    if (fd < 0) {
        fprintf(stderr, "crush: history: cannot write %s: %s\n",
                path, strerror(errno));
        free(tmp_path);
        free(path);
        return;
    }
    FILE *f = fdopen(fd, "w");
    if (!f) {
        fprintf(stderr, "crush: history: cannot write %s: %s\n",
                path, strerror(errno));
        close(fd);
        unlink(tmp_path);
        free(tmp_path);
        free(path);
        return;
    }
    int ok = 1;
    for (int i = 0; i < entries.len && ok; i++) {
        /* One entry per line: escape embedded newlines (multiline
         * commands) and backslashes; history_load() reverses this. */
        for (const char *p = entries.items[i]; *p; p++) {
            if (*p == '\n')
                ok = fputs("\\n", f) >= 0;
            else if (*p == '\\')
                ok = fputs("\\\\", f) >= 0;
            else
                ok = fputc((unsigned char)*p, f) != EOF;
            if (!ok)
                break;
        }
        if (ok)
            ok = fputc('\n', f) != EOF;
    }
    if (ok && fflush(f) != 0)
        ok = 0;
    if (ok && fsync(fileno(f)) != 0)
        ok = 0;
    if (fclose(f) != 0)
        ok = 0;
    if (ok && rename(tmp_path, target) != 0)
        ok = 0;
    if (!ok) {
        fprintf(stderr, "crush: history: cannot write %s: %s\n",
                path, strerror(errno));
        unlink(tmp_path);
    }
    free(tmp_path);
    free(path);
}

void history_print(void)
{
    for (int i = 0; i < entries.len; i++)
        printf("%5d  %s\n", i + 1, entries.items[i]);
}

/**
 * @brief Print numbered entries containing text (case-insensitive).
 * @return Number of entries printed.
 * @note Backs `history <text>` in the builtin; declared extern
 *       there until history.h grows the prototype.
 */
int history_print_matching(const char *text)
{
    if (!text || !*text) {
        history_print();
        return entries.len;
    }
    int printed = 0;
    size_t nlen = strlen(text);
    for (int i = 0; i < entries.len; i++) {
        const char *entry = entries.items[i];
        int hit = 0;
        for (const char *p = entry; *p && !hit; p++) {
            size_t j = 0;
            while (j < nlen && p[j] &&
                   (p[j] == text[j] ||
                    (p[j] >= 'A' && p[j] <= 'Z' &&
                     p[j] + 32 == text[j]) ||
                    (text[j] >= 'A' && text[j] <= 'Z' &&
                     text[j] + 32 == p[j])))
                j++;
            hit = j == nlen;
        }
        if (hit) {
            printf("%5d  %s\n", i + 1, entry);
            printed++;
        }
    }
    return printed;
}

int history_count(void)
{
    return entries.len;
}

const char *history_get(int index)
{
    if (index < 0 || index >= entries.len)
        return NULL;
    return entries.items[index];
}

void history_clear(void)
{
    sv_free(&entries);
}

void history_free(void)
{
    sv_free(&entries);
}
