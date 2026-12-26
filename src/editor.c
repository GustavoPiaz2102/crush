/**
 * @file editor.c
 * @brief Raw-mode line editor, no readline dependency (see editor.h).
 *
 * The terminal is put in raw mode for the duration of each physical
 * line read and restored before returning, so external commands
 * always inherit a sane terminal. Ctrl-C/Ctrl-D arrive as bytes
 * (ISIG off) and are handled here; the shell process itself ignores
 * SIGINT (see repl.c).
 *
 * Features layered on the buffer, all display-only until accepted:
 *  - ghost autosuggestions from history (suggest.h): Right / End /
 *    Ctrl-F / Ctrl-E accept the whole suggestion, Alt-Right /
 *    Alt-F accept one word, Esc dismisses, Enter never runs it.
 *    Matching is smart-case (GIT suggests git status, shown and
 *    accepted in the entry's own casing);
 *  - syntax highlighting (highlight.h) on every refresh;
 *  - Ctrl-R incremental reverse history search (substring, then
 *    subsequence/fuzzy), Up/Down prefix search;
 *  - a selectable completion menu (second Tab, or Tab when the
 *    common prefix is already inserted) with descriptions and the
 *    icon/colour classification of listing.h — the icon is never
 *    inserted, only the candidate text;
 *  - kill ring (Ctrl-U/K/W save, Ctrl-Y yanks) and Alt-. for the
 *    last argument of previous commands, cycling on repeats.
 *
 * Multiline: when the accepted line has an unclosed quote, a
 * trailing |, &&, || or redirection, or a trailing backslash, a
 * "> " continuation prompt reads more physical lines and the pieces
 * are joined with '\n'. No ghost text on continuation lines.
 *
 * Refresh is wrap-safe: it tracks how many physical rows the last
 * draw occupied (prompt + buffer + ghost + menu, at the terminal
 * width then in effect), moves back to the first of them, clears
 * to end of screen, redraws, and places the cursor by row/column.
 * Cursor maths count terminal columns via utf8_width().
 */
#include "crush.h"
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>

/* Descriptions parallel to the last complete_line() result
 * (complete.c; complete.h has no field for them yet). */
extern const char *const *completion_descriptions(void);
/* OSC 133;B after the prompt (prompt.c terminal integration). */
extern void crush_terminal_input_start(void);
/* Abbreviation table (builtins.c); expansion happens here, in the
 * editor, so it is visible in the line and in history. */
extern const char *crush_abbr_get(const char *name);

static struct termios saved_termios;
static int have_saved_termios = 0;
static int raw_active = 0;
static volatile sig_atomic_t got_winch = 0;

static void on_winch(int sig)
{
    (void)sig;
    got_winch = 1;
}

void editor_init(void)
{
    if (!isatty(STDIN_FILENO))
        return;
    if (tcgetattr(STDIN_FILENO, &saved_termios) == 0) {
        have_saved_termios = 1;
        atexit(editor_shutdown); /* never leave the terminal raw */
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_winch;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART: resize wakes read() */
    sigaction(SIGWINCH, &sa, NULL);
}

void editor_shutdown(void)
{
    if (raw_active && have_saved_termios) {
        const char *seq = "\033[?2004l"; /* bracketed paste off */
        ssize_t ignored = write(STDOUT_FILENO, seq, strlen(seq));
        (void)ignored;
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
        raw_active = 0;
    }
}

static int enter_raw(void)
{
    /* Refresh the saved state on every entry (we are in cooked
     * mode here): a command that changed the terminal with stty
     * must not have its settings reverted by a stale snapshot,
     * and raw mode builds on the current settings. */
    if (!raw_active &&
        tcgetattr(STDIN_FILENO, &saved_termios) == 0)
        have_saved_termios = 1;
    if (!have_saved_termios)
        return -1;
    struct termios raw = saved_termios;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cflag |= CS8;
    /* OPOST stays on so '\n' still moves to column 0. */
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0)
        return -1;
    raw_active = 1;
    fputs("\033[?2004h", stdout); /* bracketed paste on */
    fflush(stdout);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

/** Feature toggle: CRUSH_<NAME>=0/1 overrides the config value for
 *  one session (like CRUSH_ICONS); otherwise the config decides. */
static int feature_enabled(int cfg_value, const char *env_name)
{
    const char *v = getenv(env_name);
    if (v && *v)
        return !(strcmp(v, "0") == 0 || strcmp(v, "false") == 0 ||
                 strcmp(v, "off") == 0);
    return cfg_value;
}

static int colors_usable(void)
{
    return isatty(STDOUT_FILENO) && config_colors_enabled();
}

static void term_size(int *width, int *height)
{
    *width = 80;
    *height = 24;
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_col > 0)
            *width = ws.ws_col;
        if (ws.ws_row > 0)
            *height = ws.ws_row;
    }
    if (*width < 10)
        *width = 10;
}

/** Print a prompt, stripping \001..\002 markers (and ANSI escapes
 *  too when stdout is not a terminal). */
static void print_prompt(const char *prompt)
{
    int strip_ansi = !isatty(STDOUT_FILENO);
    for (const char *p = prompt; *p; p++) {
        if (*p == '\001' || *p == '\002')
            continue;
        if (strip_ansi && *p == '\033' && p[1] == '[') {
            p += 2;
            while (*p && !((*p >= '@' && *p <= '~')))
                p++;
            if (!*p)
                break;
            continue;
        }
        putchar((unsigned char)*p);
    }
}

static const char *prompt_last_line(const char *prompt)
{
    const char *nl = strrchr(prompt, '\n');
    return nl ? nl + 1 : prompt;
}

/* ------------------------------------------------------------------ */
/* Editing state                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t len, cap;
    size_t cursor; /* byte offset */
    const char *prompt;
    int continuation;
    int prev_rows; /* physical rows the last refresh drew */
    /* history browsing / prefix search */
    int hist_index;   /* position shown; count = current line */
    char *saved_line; /* line before browsing started */
    char *hist_prefix; /* non-NULL: Up/Down match this prefix */
    int browsing;
    /* ghost text */
    int ghost_dismissed;  /* Esc: until the next edit */
    int ghost_suppressed; /* just pasted: until the next edit */
    int last_was_tab;
    /* completion menu */
    int menu_open;
    Completion menu;
    char **menu_descs; /* owned copies, parallel to menu.candidates */
    int menu_sel;
    /* Ctrl-R search */
    int search_open;
    char *search_query;
    char *search_original;
    size_t search_orig_cursor;
    int *search_matches; /* history indices, most recent first */
    int search_nmatches;
    int search_pos;
    /* Alt-. cycling */
    int alt_dot_active;
    size_t alt_dot_start, alt_dot_len;
    int alt_dot_hist; /* history index last used */
} Editor;

static char *kill_ring = NULL; /* persists across lines */

static void ed_reserve(Editor *e, size_t need)
{
    if (need <= e->cap)
        return;
    size_t cap = e->cap ? e->cap : 64;
    while (cap < need)
        cap *= 2;
    e->buf = xrealloc(e->buf, cap);
    e->cap = cap;
}

static void ed_set(Editor *e, const char *text)
{
    size_t n = strlen(text);
    ed_reserve(e, n + 1);
    memcpy(e->buf, text, n + 1);
    e->len = n;
    e->cursor = n;
}

static void ed_insert(Editor *e, const char *text, size_t n)
{
    ed_reserve(e, e->len + n + 1);
    memmove(e->buf + e->cursor + n, e->buf + e->cursor,
            e->len - e->cursor + 1);
    memcpy(e->buf + e->cursor, text, n);
    e->len += n;
    e->cursor += n;
}

static void ed_delete_range(Editor *e, size_t from, size_t to)
{
    if (from >= to || from >= e->len)
        return;
    if (to > e->len)
        to = e->len;
    memmove(e->buf + from, e->buf + to, e->len - to + 1);
    e->len -= to - from;
    if (e->cursor > from)
        e->cursor = e->cursor >= to ? e->cursor - (to - from) : from;
}

static size_t prev_cp(const Editor *e, size_t pos)
{
    if (pos == 0)
        return 0;
    pos--;
    while (pos > 0 && ((unsigned char)e->buf[pos] & 0xC0) == 0x80)
        pos--;
    return pos;
}

static size_t next_cp(const Editor *e, size_t pos)
{
    if (pos >= e->len)
        return e->len;
    pos++;
    while (pos < e->len && ((unsigned char)e->buf[pos] & 0xC0) == 0x80)
        pos++;
    return pos;
}

static size_t word_left(const Editor *e, size_t pos)
{
    while (pos > 0 && (e->buf[pos - 1] == ' ' || e->buf[pos - 1] == '\t'))
        pos--;
    while (pos > 0 && e->buf[pos - 1] != ' ' && e->buf[pos - 1] != '\t')
        pos--;
    return pos;
}

static size_t word_right(const Editor *e, size_t pos)
{
    while (pos < e->len && (e->buf[pos] == ' ' || e->buf[pos] == '\t'))
        pos++;
    while (pos < e->len && e->buf[pos] != ' ' && e->buf[pos] != '\t')
        pos++;
    return pos;
}

/** An edit ends history browsing and re-arms the ghost. */
static void ed_edited(Editor *e)
{
    e->browsing = 0;
    e->hist_index = history_count();
    free(e->saved_line);
    e->saved_line = NULL;
    free(e->hist_prefix);
    e->hist_prefix = NULL;
    e->ghost_dismissed = 0;
    e->ghost_suppressed = 0;
}

static void kill_save(const char *text, size_t n)
{
    if (n == 0)
        return;
    free(kill_ring);
    kill_ring = xstrndup(text, n);
}

/* ------------------------------------------------------------------ */
/* Ghost text + highlighting                                           */
/* ------------------------------------------------------------------ */

/** Current ghost entry (the whole suggested line, suggest.h), or
 *  NULL. Display only: never in the buffer until accepted. The
 *  first e->len bytes are the entry's own casing of the typed
 *  prefix, which may differ from the buffer for a
 *  case-insensitive match; the rest is the dim suffix. */
static char *ed_ghost(Editor *e)
{
    if (e->continuation || e->search_open || e->menu_open ||
        e->browsing || e->ghost_dismissed || e->ghost_suppressed)
        return NULL;
    if (!feature_enabled(g_cfg.autosuggestions, "CRUSH_AUTOSUGGESTIONS"))
        return NULL;
    if (!colors_usable())
        return NULL; /* uncoloured ghost = indistinguishable text */
    if (e->cursor != e->len || e->len == 0)
        return NULL;
    if (memchr(e->buf, '\n', e->len) != NULL)
        return NULL;
    return suggest_ghost_line(e->buf, (int)e->cursor);
}

static int highlighting_on(void)
{
    return feature_enabled(g_cfg.syntax_highlighting,
                           "CRUSH_SYNTAX_HIGHLIGHTING") &&
           colors_usable();
}

/* ------------------------------------------------------------------ */
/* Wrap-safe refresh                                                   */
/* ------------------------------------------------------------------ */

/** Simulate printing text starting at (row, col) in a width-wide
 *  terminal; update row/col. Deferred wrap: a line that exactly
 *  fills the width stays on its row until the next character. */
static void simulate(const char *s, size_t n, int width,
                     int *row, int *col)
{
    size_t i = 0;
    while (i < n) {
        if (s[i] == '\n') {
            (*row)++;
            *col = 0;
            i++;
            continue;
        }
        size_t j = i + 1;
        while (j < n && ((unsigned char)s[j] & 0xC0) == 0x80)
            j++;
        int w = utf8_width(s + i, j - i);
        if (w > 0 && *col + w > width) {
            (*row)++;
            *col = w;
        } else {
            *col += w;
        }
        i = j;
    }
}

static const char *search_match_text(Editor *e)
{
    if (e->search_nmatches == 0)
        return NULL;
    return history_get(e->search_matches[e->search_pos]);
}

/** Rows the menu will draw (0 when closed), and its window start. */
static int menu_window(Editor *e, int term_height, int *start_out)
{
    int n = e->menu.candidates.len;
    int max_rows = term_height - 4;
    if (max_rows > 12)
        max_rows = 12;
    if (max_rows < 3)
        max_rows = 3;
    int rows = n < max_rows ? n : max_rows;
    int start = 0;
    if (e->menu_sel >= rows)
        start = e->menu_sel - rows + 1;
    if (start + rows > n)
        start = n - rows;
    if (start < 0)
        start = 0;
    *start_out = start;
    return rows;
}

/* Display copy with control bytes (ESC above all, from a hostile
 * history file or filename) shown as '?': the buffer itself is
 * untouched, only what reaches the terminal is sanitised. The
 * newline of a multiline buffer is kept: it is layout, and the
 * wrap maths already account for it. */
static char *sanitize_display(const char *text, size_t len)
{
    char *copy = xstrndup(text, len);
    for (size_t i = 0; i < len; i++)
        if (((unsigned char)copy[i] < 0x20 && copy[i] != '\n' &&
             copy[i] != '\t') ||
            copy[i] == 0x7F)
            copy[i] = '?';
    return copy;
}

static void draw_menu(Editor *e, int width, int height)
{
    int start = 0;
    int rows = menu_window(e, height, &start);
    int n = e->menu.candidates.len;
    int use_color = colors_usable() &&
                    feature_enabled(g_cfg.listing_colors,
                                    "CRUSH_LISTING_COLORS");
    /* Widest candidate in the window, for description alignment. */
    int widest = 0;
    char **formatted = xmalloc((size_t)rows * sizeof(char *));
    int *widths = xmalloc((size_t)rows * sizeof(int));
    for (int r = 0; r < rows; r++) {
        int i = start + r;
        const char *cand = e->menu.candidates.items[i];
        CompletionKind kind = e->menu.kinds ? e->menu.kinds[i]
                                            : COMPLETION_UNKNOWN;
        const char *display = cand;
        if (kind == COMPLETION_FILE || kind == COMPLETION_DIRECTORY) {
            const char *slash = strrchr(cand, '/');
            if (slash && slash[1] && cand[0] != '/')
                display = slash + 1;
            else if (slash && !slash[1] && cand[0] != '/') {
                /* "sub/dir/": show "dir/" */
                const char *prev = slash;
                while (prev > cand && prev[-1] != '/')
                    prev--;
                display = prev;
            }
        }
        int dw = 0;
        formatted[r] = listing_format_candidate(
            cand, display, kind, g_cfg.listing_icons, use_color, &dw);
        widths[r] = dw;
        if (dw > widest)
            widest = dw;
    }
    for (int r = 0; r < rows; r++) {
        int i = start + r;
        int selected = i == e->menu_sel;
        putchar('\n');
        if (selected && use_color)
            fputs("\033[7m", stdout); /* reverse video */
        fputs(selected ? "> " : "  ", stdout);
        int col = 2;
        if (widths[r] > width - 4) {
            /* Too wide to format safely: plain truncated text. */
            const char *cand = e->menu.candidates.items[i];
            int room = width - 4;
            if (room < 1)
                room = 1;
            size_t show = strlen(cand) < (size_t)room
                              ? strlen(cand) : (size_t)room;
            char *shown = sanitize_display(cand, show);
            fwrite(shown, 1, show, stdout);
            free(shown);
            col += room;
        } else {
            fputs(formatted[r], stdout);
            col += widths[r];
        }
        const char *desc = e->menu_descs ? e->menu_descs[i] : NULL;
        if (desc && *desc) {
            int target = 2 + widest + 2;
            int room = width - target - 1;
            if (room >= 4) {
                while (col < target) {
                    putchar(' ');
                    col++;
                }
                if (use_color)
                    fputs("\033[2m", stdout); /* dim description */
                int dlen = (int)strlen(desc);
                if (dlen > room)
                    dlen = room;
                char *shown = sanitize_display(desc, (size_t)dlen);
                fwrite(shown, 1, (size_t)dlen, stdout);
                free(shown);
                col += dlen;
                if (use_color)
                    fputs("\033[0m", stdout);
            }
        }
        if (selected && use_color) {
            /* Pad the selection bar to a tidy edge, then reset. */
            int bar = width - 1;
            if (bar > 2 + widest + 24)
                bar = 2 + widest + 24;
            while (col < bar) {
                putchar(' ');
                col++;
            }
            fputs("\033[0m", stdout);
        }
        free(formatted[r]);
    }
    free(formatted);
    free(widths);
    if (n > rows) {
        /* Scroll hint row; counted by the caller via menu_rows. */
        if (use_color)
            printf("\n  \033[2m%d/%d\033[0m", e->menu_sel + 1, n);
        else
            printf("\n  %d/%d", e->menu_sel + 1, n);
    }
}

static int menu_total_rows(Editor *e, int height)
{
    if (!e->menu_open)
        return 0;
    int start = 0;
    int rows = menu_window(e, height, &start);
    if (e->menu.candidates.len > rows)
        rows++; /* scroll hint */
    return rows;
}

static void ed_refresh(Editor *e)
{
    int width, height;
    term_size(&width, &height);

    /* Back to the first row of the previous draw and clear down. */
    putchar('\r');
    if (e->prev_rows > 1)
        printf("\033[%dA", e->prev_rows - 1);
    fputs("\033[J", stdout);

    int cursor_row = 0, cursor_col = 0;
    int end_row = 0, end_col = 0;

    if (e->search_open) {
        const char *match = search_match_text(e);
        StrBuf disp = {0};
        if (!match && e->search_query && *e->search_query)
            sb_printf(&disp, "(failed reverse-i-search)`%s': ",
                      e->search_query);
        else
            sb_printf(&disp, "(reverse-i-search)`%s': %s",
                      e->search_query ? e->search_query : "",
                      match ? match : "");
        char *shown = sanitize_display(disp.buf, disp.len);
        fputs(shown, stdout);
        /* Cursor sits just after the query, bash-style. */
        const char *tick = strchr(shown, '\'');
        size_t cur = tick ? (size_t)(tick - shown) : disp.len;
        simulate(shown, cur, width, &cursor_row, &cursor_col);
        simulate(shown, disp.len, width, &end_row, &end_col);
        free(shown);
        sb_free(&disp);
    } else {
        const char *last = prompt_last_line(e->prompt);
        print_prompt(last);
        int prompt_w = prompt_display_width(last);
        cursor_col = prompt_w;
        end_col = prompt_w;
        if (cursor_col > width)
            cursor_col = end_col = width;

        /* With a ghost, the suggested entry's own casing of the
         * typed prefix is what is shown (typing GIT displays git
         * plus the dim suffix); the buffer itself is untouched
         * until acceptance. The prefix is the same byte length
         * as the buffer, so cursor maths is unchanged. */
        char *ghost = ed_ghost(e);
        const char *display = ghost ? ghost : e->buf;
        char *shown_buf = sanitize_display(display, e->len);
        char *rendered = NULL;
        if (highlighting_on() && e->len > 0)
            rendered = highlight_render(
                shown_buf,
                HIGHLIGHT_CHECK_COMMANDS | HIGHLIGHT_CHECK_PATHS, 1);
        if (rendered)
            fputs(rendered, stdout);
        else if (e->len > 0)
            fwrite(shown_buf, 1, e->len, stdout);
        free(rendered);

        const char *suffix = ghost ? ghost + e->len : NULL;
        if (ghost) {
            char code[128];
            config_color_escape(g_cfg.color_ghost ? g_cfg.color_ghost
                                                 : "bright-black",
                                code, sizeof(code));
            fputs("\033[2m", stdout); /* dim, whatever the colour */
            if (code[0])
                fputs(code, stdout);
            char *shown_ghost = sanitize_display(suffix, strlen(suffix));
            fputs(shown_ghost, stdout);
            free(shown_ghost);
            fputs("\033[0m", stdout);
        }
        simulate(shown_buf, e->cursor, width, &cursor_row,
                 &cursor_col);
        simulate(shown_buf, e->len, width, &end_row, &end_col);
        free(shown_buf);
        if (ghost) {
            char *shown_ghost = sanitize_display(suffix, strlen(suffix));
            simulate(shown_ghost, strlen(shown_ghost), width,
                     &end_row, &end_col);
            free(shown_ghost);
        }
        free(ghost);
    }

    int rows = end_row + 1;
    if (e->menu_open) {
        draw_menu(e, width, height);
        rows += menu_total_rows(e, height);
    }
    e->prev_rows = rows;

    /* Place the cursor: up from the last drawn row, then across. */
    int up = (rows - 1) - cursor_row;
    if (up > 0)
        printf("\033[%dA", up);
    putchar('\r');
    int col = cursor_col;
    if (col >= width)
        col = width - 1; /* exact-fill: cursor on the last cell */
    if (col > 0)
        printf("\033[%dC", col);
    fflush(stdout);
}

static void ed_full_redraw(Editor *e)
{
    fputs("\033[H\033[2J", stdout);
    e->prev_rows = 1;
    ed_refresh(e);
}

/* ------------------------------------------------------------------ */
/* History navigation + prefix search                                  */
/* ------------------------------------------------------------------ */

static void hist_show(Editor *e, int index)
{
    e->hist_index = index;
    ed_set(e, history_get(index));
}

static void hist_restore(Editor *e)
{
    e->browsing = 0;
    e->hist_index = history_count();
    ed_set(e, e->saved_line ? e->saved_line : "");
    free(e->saved_line);
    e->saved_line = NULL;
    free(e->hist_prefix);
    e->hist_prefix = NULL;
}

static void hist_up(Editor *e)
{
    int count = history_count();
    if (count == 0)
        return;
    if (!e->browsing) {
        free(e->saved_line);
        e->saved_line = xstrdup(e->buf ? e->buf : "");
        free(e->hist_prefix);
        e->hist_prefix = e->len > 0 ? xstrdup(e->buf) : NULL;
        e->browsing = 1;
        e->hist_index = count;
    }
    if (e->hist_prefix) {
        size_t plen = strlen(e->hist_prefix);
        for (int i = e->hist_index - 1; i >= 0; i--) {
            const char *entry = history_get(i);
            if (strncmp(entry, e->hist_prefix, plen) == 0 &&
                strcmp(entry, e->buf) != 0) {
                hist_show(e, i);
                return;
            }
        }
        if (e->hist_index == count)
            hist_restore(e); /* no match at all: stay on the typed line */
        return;
    }
    if (e->hist_index > 0)
        hist_show(e, e->hist_index - 1);
}

static void hist_down(Editor *e)
{
    int count = history_count();
    if (!e->browsing)
        return;
    if (e->hist_prefix) {
        size_t plen = strlen(e->hist_prefix);
        for (int i = e->hist_index + 1; i < count; i++) {
            const char *entry = history_get(i);
            if (strncmp(entry, e->hist_prefix, plen) == 0) {
                hist_show(e, i);
                return;
            }
        }
        hist_restore(e); /* past the newest: back to the typed text */
        return;
    }
    if (e->hist_index + 1 < count)
        hist_show(e, e->hist_index + 1);
    else
        hist_restore(e);
}

/* ------------------------------------------------------------------ */
/* Ctrl-R reverse search                                               */
/* ------------------------------------------------------------------ */

static int ci_substring(const char *s, const char *needle)
{
    size_t n = strlen(needle);
    if (n == 0)
        return 1;
    for (; *s; s++) {
        size_t i = 0;
        while (i < n && s[i] &&
               tolower((unsigned char)s[i]) ==
                   tolower((unsigned char)needle[i]))
            i++;
        if (i == n)
            return 1;
    }
    return 0;
}

static int ci_subsequence(const char *s, const char *needle)
{
    for (; *needle; needle++) {
        while (*s && tolower((unsigned char)*s) !=
                         tolower((unsigned char)*needle))
            s++;
        if (!*s)
            return 0;
        s++;
    }
    return 1;
}

static void search_recompute(Editor *e)
{
    free(e->search_matches);
    e->search_matches = NULL;
    e->search_nmatches = 0;
    e->search_pos = 0;
    int count = history_count();
    if (count == 0)
        return;
    e->search_matches = xmalloc((size_t)count * sizeof(int));
    const char *q = e->search_query ? e->search_query : "";
    for (int pass = 0; pass < 2 && e->search_nmatches == 0; pass++) {
        for (int i = count - 1; i >= 0; i--) {
            const char *entry = history_get(i);
            int hit = pass == 0 ? ci_substring(entry, q)
                                : ci_subsequence(entry, q);
            if (hit)
                e->search_matches[e->search_nmatches++] = i;
        }
    }
}

static void search_open(Editor *e)
{
    e->search_open = 1;
    free(e->search_original);
    e->search_original = xstrdup(e->buf ? e->buf : "");
    e->search_orig_cursor = e->cursor;
    free(e->search_query);
    e->search_query = xstrdup("");
    search_recompute(e);
}

static void search_close(Editor *e)
{
    e->search_open = 0;
    free(e->search_query);
    e->search_query = NULL;
    free(e->search_original);
    e->search_original = NULL;
    free(e->search_matches);
    e->search_matches = NULL;
    e->search_nmatches = 0;
    e->search_pos = 0;
}

/** Accept the match into the edit line without running it. */
static void search_accept_edit(Editor *e)
{
    const char *match = search_match_text(e);
    char *copy = match ? xstrdup(match) : NULL;
    search_close(e);
    if (copy) {
        ed_set(e, copy);
        free(copy);
        ed_edited(e);
    }
}

/** Cancel: the original line comes back, cursor and all. */
static void search_cancel(Editor *e)
{
    char *orig = e->search_original ? xstrdup(e->search_original) : NULL;
    size_t cur = e->search_orig_cursor;
    search_close(e);
    if (orig) {
        ed_set(e, orig);
        free(orig);
        e->cursor = cur <= e->len ? cur : e->len;
    }
}

/* ------------------------------------------------------------------ */
/* Completion menu                                                     */
/* ------------------------------------------------------------------ */

static void menu_close(Editor *e)
{
    if (!e->menu_open)
        return;
    e->menu_open = 0;
    if (e->menu_descs) {
        for (int i = 0; i < e->menu.candidates.len; i++)
            free(e->menu_descs[i]);
        free(e->menu_descs);
        e->menu_descs = NULL;
    }
    completion_free(&e->menu);
    e->menu_sel = 0;
}

/** Take ownership of c and open the menu on it. */
static void menu_open_with(Editor *e, Completion *c)
{
    menu_close(e);
    e->menu = *c;
    memset(c, 0, sizeof(*c));
    e->menu_open = 1;
    e->menu_sel = 0;
    const char *const *descs = completion_descriptions();
    e->menu_descs = xmalloc((size_t)(e->menu.candidates.len > 0
                                         ? e->menu.candidates.len : 1) *
                            sizeof(char *));
    for (int i = 0; i < e->menu.candidates.len; i++)
        e->menu_descs[i] = descs && descs[i] ? xstrdup(descs[i]) : NULL;
}

static void ed_replace_range(Editor *e, size_t from, size_t to,
                             const char *text)
{
    ed_delete_range(e, from, to);
    e->cursor = from;
    ed_insert(e, text, strlen(text));
}

/** Insert a chosen candidate (text only, never its icon) plus the
 *  customary trailing space for a finished word. */
static void insert_candidate(Editor *e, const Completion *c,
                             const char *cand)
{
    ed_replace_range(e, (size_t)c->replace_start, (size_t)c->replace_end,
                     cand);
    size_t clen = strlen(cand);
    if (clen > 0 && cand[clen - 1] != '/' &&
        (e->cursor >= e->len || e->buf[e->cursor] != ' '))
        ed_insert(e, " ", 1);
    ed_edited(e);
}

static void menu_accept(Editor *e)
{
    if (e->menu.candidates.len == 0) {
        menu_close(e);
        return;
    }
    char *cand = xstrdup(e->menu.candidates.items[e->menu_sel]);
    Completion c = e->menu;
    e->menu_open = 0;
    if (e->menu_descs) {
        for (int i = 0; i < c.candidates.len; i++)
            free(e->menu_descs[i]);
        free(e->menu_descs);
        e->menu_descs = NULL;
    }
    memset(&e->menu, 0, sizeof(e->menu));
    insert_candidate(e, &c, cand);
    free(cand);
    completion_free(&c);
}

/** Recompute candidates after typing/backspace inside the menu. */
static void menu_refilter(Editor *e)
{
    Completion c = {0};
    int n = complete_line(e->buf ? e->buf : "", (int)e->cursor, &c);
    if (n == 0) {
        completion_free(&c);
        menu_close(e);
        putchar('\a');
        return;
    }
    menu_open_with(e, &c);
}

static void ed_tab(Editor *e)
{
    if (e->menu_open) {
        int n = e->menu.candidates.len;
        if (n > 0)
            e->menu_sel = (e->menu_sel + 1) % n;
        ed_refresh(e);
        return;
    }
    Completion c = {0};
    int n = complete_line(e->buf ? e->buf : "", (int)e->cursor, &c);
    if (n == 0) {
        putchar('\a');
        fflush(stdout);
        completion_free(&c);
        return;
    }
    size_t word_len = (size_t)(e->cursor - c.replace_start);
    /* The common prefix is worth inserting when it extends the
     * word, or when it is the same length but fixes the typed
     * case (GIT -> git, with git/github still to choose between:
     * the next Tab opens the menu). A shorter common prefix —
     * candidates that differ in case inside the typed region,
     * README.md vs Readme.txt from "read" — goes straight to the
     * menu instead of shrinking the word. */
    int prefix_helps = 0;
    if (c.common_prefix) {
        size_t plen = strlen(c.common_prefix);
        if (plen > word_len) {
            prefix_helps = 1;
        } else if (plen == word_len && word_len > 0) {
            char *typed = xstrndup(e->buf + c.replace_start, word_len);
            prefix_helps =
                str_prefix_case_rank(c.common_prefix, typed) == 1;
            free(typed);
        }
    }
    if (n == 1) {
        insert_candidate(e, &c, c.candidates.items[0]);
        completion_free(&c);
        ed_refresh(e);
    } else if (prefix_helps) {
        ed_replace_range(e, (size_t)c.replace_start,
                         (size_t)c.replace_end, c.common_prefix);
        ed_edited(e);
        completion_free(&c);
        ed_refresh(e);
    } else {
        /* Common prefix already inserted: open the menu. This is
         * both the second Tab and Tab-after-prefix cases. */
        menu_open_with(e, &c);
        ed_refresh(e);
    }
}

/* ------------------------------------------------------------------ */
/* Ghost acceptance, kill ring, Alt-.                                  */
/* ------------------------------------------------------------------ */

static int accept_ghost(Editor *e, int one_word)
{
    char *ghost = ed_ghost(e); /* the whole suggested entry */
    if (!ghost)
        return 0;
    /* The suffix past the typed prefix; accepting installs the
     * entry's own casing for the prefix too, so a
     * case-insensitive suggestion (GIT -> git status) never
     * leaves the typed case glued to the suggested remainder. */
    const char *suffix = ghost + e->len;
    size_t n = strlen(suffix);
    if (one_word) {
        n = 0;
        while (suffix[n] == ' ' || suffix[n] == '\t')
            n++;
        while (suffix[n] && suffix[n] != ' ' && suffix[n] != '\t')
            n++;
        if (n == 0)
            n = strlen(suffix);
    }
    char *accepted = xstrndup(ghost, e->len + n);
    ed_set(e, accepted); /* cursor to the new end */
    free(accepted);
    free(ghost);
    ed_edited(e);
    return 1;
}

/** Last argument of a history entry, quotes stripped, or NULL. */
static char *last_argument(const char *entry)
{
    const char *last = NULL;
    size_t last_len = 0;
    const char *p = entry;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n')
            p++;
        if (!*p)
            break;
        const char *start = p;
        char quote = 0;
        while (*p) {
            if (quote) {
                if (*p == quote)
                    quote = 0;
            } else if (*p == '\'' || *p == '"') {
                quote = *p;
            } else if (*p == '\\' && p[1]) {
                p++;
            } else if (*p == ' ' || *p == '\t' || *p == '\n' ||
                       *p == '|' || *p == ';' || *p == '&') {
                break;
            }
            p++;
        }
        if (p > start) {
            last = start;
            last_len = (size_t)(p - start);
        }
        if (*p && strchr("|;&", *p))
            p++;
    }
    if (!last)
        return NULL;
    /* Strip one layer of surrounding quotes. */
    if (last_len >= 2 &&
        ((last[0] == '\'' && last[last_len - 1] == '\'') ||
         (last[0] == '"' && last[last_len - 1] == '"'))) {
        last++;
        last_len -= 2;
    }
    return xstrndup(last, last_len);
}

static void alt_dot(Editor *e)
{
    int count = history_count();
    if (count == 0) {
        putchar('\a');
        fflush(stdout);
        return;
    }
    int start = e->alt_dot_active ? e->alt_dot_hist - 1 : count - 1;
    for (int i = start; i >= 0; i--) {
        char *arg = last_argument(history_get(i));
        if (!arg)
            continue;
        if (e->alt_dot_active)
            ed_delete_range(e, e->alt_dot_start,
                            e->alt_dot_start + e->alt_dot_len);
        e->alt_dot_start = e->cursor;
        ed_insert(e, arg, strlen(arg));
        e->alt_dot_len = strlen(arg);
        e->alt_dot_hist = i;
        e->alt_dot_active = 1;
        free(arg);
        /* An edit, but keep alt_dot_active for the next press. */
        e->browsing = 0;
        e->ghost_dismissed = 0;
        e->ghost_suppressed = 0;
        ed_refresh(e);
        return;
    }
    putchar('\a');
    fflush(stdout);
}


/**
 * Abbreviation expansion (P0-12e): when Space or Enter follows a
 * word in command position that names an abbreviation, replace it
 * visibly with its expansion before the space is inserted / the
 * line runs, so history contains the full command. An alias of the
 * same name wins (no expansion); inside quotes nothing expands.
 */
static void try_abbr_expand(Editor *e)
{
    if (shell_option_get(OPT_POSIX))
        return; /* abbreviations are off in POSIX mode */
    if (e->cursor == 0 || e->menu_open || e->search_open)
        return;
    size_t end = e->cursor;
    size_t start = end;
    while (start > 0 && !strchr(" \t\n|;&<>", e->buf[start - 1]))
        start--;
    if (start == end)
        return;
    /* Not inside quotes at the word start. */
    char quote = 0;
    for (size_t i = 0; i < start; i++) {
        char c = e->buf[i];
        if (quote) {
            if (c == quote)
                quote = 0;
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == '\\' && i + 1 < start) {
            i++;
        }
    }
    if (quote)
        return;
    /* Command position: only operators, assignments and prefix
     * commands (sudo/command/env/timeout N) may precede the word
     * in this segment. */
    size_t seg = start;
    quote = 0;
    for (size_t i = 0; i < start; i++) {
        char c = e->buf[i];
        if (quote) {
            if (c == quote)
                quote = 0;
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == '|' || c == ';' || c == '&' || c == '\n') {
            seg = i + 1;
        }
    }
    int expect_timeout_arg = 0;
    size_t i = seg;
    while (i < start) {
        while (i < start && (e->buf[i] == ' ' || e->buf[i] == '\t'))
            i++;
        if (i >= start)
            break;
        size_t ws = i;
        while (i < start && e->buf[i] != ' ' && e->buf[i] != '\t')
            i++;
        size_t wlen = i - ws;
        const char *w = e->buf + ws;
        if (expect_timeout_arg) {
            expect_timeout_arg = 0;
            continue;
        }
        if (wlen == 7 && strncmp(w, "timeout", 7) == 0) {
            expect_timeout_arg = 1;
            continue;
        }
        if ((wlen == 4 && strncmp(w, "sudo", 4) == 0) ||
            (wlen == 7 && strncmp(w, "command", 7) == 0) ||
            (wlen == 3 && strncmp(w, "env", 3) == 0))
            continue;
        /* VAR=value assignment prefix? */
        size_t eq = 0;
        while (eq < wlen && (isalnum((unsigned char)w[eq]) || w[eq] == '_'))
            eq++;
        if (eq > 0 && eq < wlen && w[eq] == '=')
            continue;
        return; /* a real word precedes: not command position */
    }
    char *word = xstrndup(e->buf + start, end - start);
    const char *expansion = alias_get(word) ? NULL : crush_abbr_get(word);
    free(word);
    if (!expansion)
        return;
    char *copy = xstrdup(expansion);
    ed_delete_range(e, start, end);
    e->cursor = start;
    ed_insert(e, copy, strlen(copy));
    free(copy);
    ed_edited(e);
}

/* ------------------------------------------------------------------ */
/* Key decoding                                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    KEY_NONE, KEY_CHAR, KEY_ENTER, KEY_TAB, KEY_BACKTAB, KEY_BACKSPACE,
    KEY_DELETE, KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN, KEY_HOME,
    KEY_END, KEY_PGUP, KEY_PGDN, KEY_CTRL_LEFT, KEY_CTRL_RIGHT,
    KEY_ALT_LEFT, KEY_ALT_RIGHT, KEY_ALT_CHAR, KEY_ESC, KEY_CTRL,
    KEY_PASTE, KEY_RESIZE, KEY_EOF
} KeyType;

typedef struct {
    KeyType type;
    int ch;     /* byte for KEY_CHAR / KEY_CTRL / KEY_ALT_CHAR */
    char *paste; /* owned, for KEY_PASTE */
} Key;

/** Read one byte; -1 on EOF/error, -2 when a resize interrupted. */
static int read_byte(void)
{
    unsigned char ch;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, &ch, 1);
        if (n == 1)
            return ch;
        if (n < 0 && errno == EINTR) {
            if (got_winch) {
                got_winch = 0;
                return -2;
            }
            if (g_terminate_sig)
                return -1; /* EOF: dispatch must not accept */
            continue; /* SIGCHLD and friends: keep editing */
        }
        return -1;
    }
}

static int read_byte_timeout(int ms)
{
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
    int rc;
    do {
        rc = poll(&pfd, 1, ms);
    } while (rc < 0 && errno == EINTR && !got_winch);
    if (rc <= 0)
        return -1;
    return read_byte();
}

/** Bracketed paste body (ESC[200~ consumed): text up to ESC[201~.
 *  Newlines stay literal; control bytes/escapes are dropped; a
 *  1 MiB cap keeps a missing terminator from eating the session. */
static char *read_paste(void)
{
    static const char terminator[] = "\033[201~";
    StrBuf paste = {0};
    int matched = 0;
    for (;;) {
        int ch = read_byte();
        if (ch < 0)
            break;
        if (ch == (unsigned char)terminator[matched]) {
            matched++;
            if (terminator[matched] == '\0')
                break;
            continue;
        }
        if (matched > 0) {
            matched = 0;
            if (ch == '[') {
                int c;
                do {
                    c = read_byte();
                } while (c >= 0 && !(c >= '@' && c <= '~'));
                continue;
            }
            if (ch == 0x1b) {
                matched = 1;
                continue;
            }
        }
        if (ch == '\r')
            ch = '\n';
        if ((ch >= 0x20 || ch == '\n' || ch == '\t') &&
            paste.len < 1024 * 1024)
            sb_putc(&paste, (char)ch);
    }
    return sb_steal(&paste);
}

static Key read_key(void)
{
    Key k = { KEY_NONE, 0, NULL };
    int ch = read_byte();
    if (ch == -2) {
        k.type = KEY_RESIZE;
        return k;
    }
    if (ch < 0) {
        k.type = KEY_EOF;
        return k;
    }
    if (ch == '\r' || ch == '\n') {
        k.type = KEY_ENTER;
        return k;
    }
    if (ch == '\t') {
        k.type = KEY_TAB;
        return k;
    }
    if (ch == 0x7f || ch == 0x08) {
        k.type = KEY_BACKSPACE;
        return k;
    }
    if (ch == 0x1b) {
        /* A bare Esc must not block, nor eat the next keystroke. */
        int c1 = read_byte_timeout(50);
        if (c1 < 0) {
            k.type = KEY_ESC;
            return k;
        }
        if (c1 == '[' || c1 == 'O') {
            char params[32];
            size_t plen = 0;
            int final = -1;
            for (;;) {
                int c = read_byte();
                if (c < 0) {
                    k.type = KEY_EOF;
                    return k;
                }
                if (c >= '@' && c <= '~') {
                    final = c;
                    break;
                }
                if (plen + 1 < sizeof(params))
                    params[plen++] = (char)c;
            }
            params[plen] = '\0';
            int num = atoi(params);
            int alt = strstr(params, ";3") != NULL ||
                      strstr(params, ";9") != NULL;
            int ctrl = strstr(params, ";5") != NULL;
            switch (final) {
            case 'A': k.type = KEY_UP; break;
            case 'B': k.type = KEY_DOWN; break;
            case 'C':
                k.type = ctrl ? KEY_CTRL_RIGHT
                              : alt ? KEY_ALT_RIGHT : KEY_RIGHT;
                break;
            case 'D':
                k.type = ctrl ? KEY_CTRL_LEFT
                              : alt ? KEY_ALT_LEFT : KEY_LEFT;
                break;
            case 'H': k.type = KEY_HOME; break;
            case 'F': k.type = KEY_END; break;
            case 'Z': k.type = KEY_BACKTAB; break;
            case '~':
                switch (num) {
                case 1: case 7: k.type = KEY_HOME; break;
                case 4: case 8: k.type = KEY_END; break;
                case 3: k.type = KEY_DELETE; break;
                case 5: k.type = KEY_PGUP; break;
                case 6: k.type = KEY_PGDN; break;
                case 200:
                    k.type = KEY_PASTE;
                    k.paste = read_paste();
                    break;
                default: k.type = KEY_NONE; break;
                }
                break;
            default: k.type = KEY_NONE; break;
            }
            return k;
        }
        k.type = KEY_ALT_CHAR;
        k.ch = c1;
        return k;
    }
    if (ch < 0x20) {
        k.type = KEY_CTRL;
        k.ch = ch;
        return k;
    }
    k.type = KEY_CHAR;
    k.ch = ch;
    return k;
}

/* ------------------------------------------------------------------ */
/* Key dispatch                                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    ACT_CONTINUE, ACT_ACCEPT, ACT_EOF, ACT_INTERRUPTED
} Action;

static void ed_suspend(Editor *e)
{
    fputs("^Z\n", stdout);
    fflush(stdout);
    editor_shutdown();
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
    signal(SIGTSTP, SIG_IGN);
    if (enter_raw() == 0) {
        e->prev_rows = 1;
        print_prompt(e->prompt);
        if (!e->continuation)
            crush_terminal_input_start();
        fflush(stdout);
        ed_refresh(e);
    }
}

static Action dispatch_search(Editor *e, Key k)
{
    switch (k.type) {
    case KEY_ENTER: {
        const char *match = search_match_text(e);
        if (!match) {
            putchar('\a');
            fflush(stdout);
            return ACT_CONTINUE;
        }
        char *copy = xstrdup(match);
        search_close(e);
        ed_set(e, copy);
        free(copy);
        ed_edited(e);
        return ACT_ACCEPT; /* Enter in search runs the match */
    }
    case KEY_ESC:
    case KEY_TAB:
    case KEY_RIGHT:
        search_accept_edit(e);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_CTRL:
        if (k.ch == 0x07 || k.ch == 0x03) { /* Ctrl-G / Ctrl-C */
            search_cancel(e);
            ed_refresh(e);
            return ACT_CONTINUE;
        }
        if (k.ch == 0x12) { /* Ctrl-R: next older */
            if (e->search_pos + 1 < e->search_nmatches)
                e->search_pos++;
            ed_refresh(e);
            return ACT_CONTINUE;
        }
        if (k.ch == 0x13) { /* Ctrl-S: next newer */
            if (e->search_pos > 0)
                e->search_pos--;
            ed_refresh(e);
            return ACT_CONTINUE;
        }
        if (k.ch == 0x15) { /* Ctrl-U: clear query */
            free(e->search_query);
            e->search_query = xstrdup("");
            search_recompute(e);
            ed_refresh(e);
            return ACT_CONTINUE;
        }
        if (k.ch == 0x17) { /* Ctrl-W: delete query word */
            char *q = e->search_query;
            size_t n = strlen(q);
            while (n > 0 && q[n - 1] == ' ')
                q[--n] = '\0';
            while (n > 0 && q[n - 1] != ' ')
                q[--n] = '\0';
            search_recompute(e);
            ed_refresh(e);
            return ACT_CONTINUE;
        }
        return ACT_CONTINUE;
    case KEY_UP:
        if (e->search_pos + 1 < e->search_nmatches)
            e->search_pos++;
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_DOWN:
        if (e->search_pos > 0)
            e->search_pos--;
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_BACKSPACE: {
        char *q = e->search_query;
        size_t n = strlen(q);
        if (n > 0) {
            n--;
            while (n > 0 && ((unsigned char)q[n] & 0xC0) == 0x80)
                n--;
            q[n] = '\0';
            search_recompute(e);
        }
        ed_refresh(e);
        return ACT_CONTINUE;
    }
    case KEY_CHAR: {
        StrBuf b = {0};
        sb_puts(&b, e->search_query);
        sb_putc(&b, (char)k.ch);
        free(e->search_query);
        e->search_query = sb_steal(&b);
        search_recompute(e);
        ed_refresh(e);
        return ACT_CONTINUE;
    }
    case KEY_PASTE:
        if (k.paste) {
            StrBuf b = {0};
            sb_puts(&b, e->search_query);
            for (char *p = k.paste; *p; p++)
                if (*p != '\n')
                    sb_putc(&b, *p);
            free(e->search_query);
            e->search_query = sb_steal(&b);
            search_recompute(e);
        }
        ed_refresh(e);
        return ACT_CONTINUE;
    default:
        return ACT_CONTINUE;
    }
}

/** Menu keys; returns 1 when the key was consumed by the menu. */
static int dispatch_menu(Editor *e, Key k, Action *action)
{
    int n = e->menu.candidates.len;
    switch (k.type) {
    case KEY_TAB:
        if (n > 0)
            e->menu_sel = (e->menu_sel + 1) % n;
        ed_refresh(e);
        return 1;
    case KEY_BACKTAB:
    case KEY_UP:
        if (n > 0)
            e->menu_sel = (e->menu_sel + n - 1) % n;
        ed_refresh(e);
        return 1;
    case KEY_DOWN:
        if (n > 0)
            e->menu_sel = (e->menu_sel + 1) % n;
        ed_refresh(e);
        return 1;
    case KEY_ENTER:
    case KEY_RIGHT:
        menu_accept(e); /* into the line; never runs it */
        ed_refresh(e);
        return 1;
    case KEY_ESC:
        menu_close(e); /* line untouched */
        ed_refresh(e);
        return 1;
    case KEY_CHAR:
        if (k.ch == 'j' || k.ch == 'k') {
            if (n > 0)
                e->menu_sel = (e->menu_sel + (k.ch == 'j' ? 1 : n - 1)) % n;
            ed_refresh(e);
            return 1;
        }
        /* Typing filters: insert, then recompute candidates. */
        {
            char c = (char)k.ch;
            ed_insert(e, &c, 1);
            ed_edited(e);
            menu_refilter(e);
            ed_refresh(e);
        }
        return 1;
    case KEY_BACKSPACE:
        if (e->cursor > 0) {
            size_t p = prev_cp(e, e->cursor);
            ed_delete_range(e, p, e->cursor);
            e->cursor = p;
            ed_edited(e);
            menu_refilter(e);
        }
        ed_refresh(e);
        return 1;
    case KEY_CTRL:
        if (k.ch == 0x07) { /* Ctrl-G cancels the menu */
            menu_close(e);
            ed_refresh(e);
            return 1;
        }
        if (k.ch == 0x03) { /* Ctrl-C abandons menu and line */
            menu_close(e);
            *action = ACT_INTERRUPTED;
            return 1;
        }
        menu_close(e); /* other controls act on the line */
        return 0;
    default:
        menu_close(e);
        return 0;
    }
}

static Action dispatch(Editor *e, Key k)
{
    if (k.type == KEY_RESIZE) {
        ed_refresh(e);
        return ACT_CONTINUE;
    }
    if (k.type == KEY_EOF) {
        /* A terminate signal mid-edit is not Enter: never run the
         * typed line. Plain stdin EOF keeps the old behaviour. */
        if (g_terminate_sig)
            return ACT_EOF;
        return e->len > 0 ? ACT_ACCEPT : ACT_EOF;
    }
    int is_alt_dot = k.type == KEY_ALT_CHAR &&
                     (k.ch == '.' || k.ch == '_');
    if (!is_alt_dot)
        e->alt_dot_active = 0;
    e->last_was_tab = k.type == KEY_TAB;

    if (e->search_open)
        return dispatch_search(e, k);
    if (e->menu_open) {
        Action action = ACT_CONTINUE;
        if (dispatch_menu(e, k, &action))
            return action;
        /* fall through with the menu closed */
    }

    switch (k.type) {
    case KEY_ENTER:
        try_abbr_expand(e);
        return ACT_ACCEPT; /* typed text only; ghost never runs */
    case KEY_TAB:
        ed_tab(e);
        return ACT_CONTINUE;
    case KEY_ESC:
        e->ghost_dismissed = 1; /* dismiss the suggestion */
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_LEFT:
        e->cursor = prev_cp(e, e->cursor);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_RIGHT:
        if (e->cursor == e->len && accept_ghost(e, 0))
            ;
        else
            e->cursor = next_cp(e, e->cursor);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_ALT_RIGHT:
        if (e->len == 0 && !e->continuation) { /* dir history */
            ed_set(e, "nextd");
            return ACT_ACCEPT;
        }
        if (e->cursor == e->len && accept_ghost(e, 1))
            ;
        else
            e->cursor = word_right(e, e->cursor);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_ALT_LEFT:
        if (e->len == 0 && !e->continuation) {
            ed_set(e, "prevd");
            return ACT_ACCEPT;
        }
        e->cursor = word_left(e, e->cursor);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_CTRL_RIGHT:
        e->cursor = word_right(e, e->cursor);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_CTRL_LEFT:
        e->cursor = word_left(e, e->cursor);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_UP:
        hist_up(e);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_DOWN:
        hist_down(e);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_HOME:
        e->cursor = 0;
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_END:
        if (e->cursor == e->len && accept_ghost(e, 0))
            ;
        else
            e->cursor = e->len;
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_DELETE:
        if (e->cursor < e->len) {
            ed_delete_range(e, e->cursor, next_cp(e, e->cursor));
            ed_edited(e);
            ed_refresh(e);
        }
        return ACT_CONTINUE;
    case KEY_PGUP:
        if (!e->browsing)
            hist_up(e);
        while (e->browsing && e->hist_index > 0) {
            int before = e->hist_index;
            hist_up(e);
            if (e->hist_index == before)
                break;
        }
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_PGDN:
        if (e->browsing)
            hist_restore(e);
        ed_refresh(e);
        return ACT_CONTINUE;
    case KEY_BACKSPACE:
        if (e->cursor > 0) {
            size_t p = prev_cp(e, e->cursor);
            ed_delete_range(e, p, e->cursor);
            e->cursor = p;
            ed_edited(e);
            ed_refresh(e);
        }
        return ACT_CONTINUE;
    case KEY_PASTE:
        if (k.paste && *k.paste) {
            ed_insert(e, k.paste, strlen(k.paste));
            ed_edited(e);
            e->ghost_suppressed = 1; /* no ghost straight after paste */
            ed_refresh(e);
        }
        return ACT_CONTINUE;
    case KEY_ALT_CHAR:
        switch (k.ch) {
        case '.': case '_':
            alt_dot(e);
            break;
        case 'f': case 'F': /* Alt-F: accept a word / move a word */
            if (e->cursor == e->len && accept_ghost(e, 1))
                ;
            else
                e->cursor = word_right(e, e->cursor);
            ed_refresh(e);
            break;
        case 'b': case 'B':
            e->cursor = word_left(e, e->cursor);
            ed_refresh(e);
            break;
        case 'd': case 'D': {
            size_t to = word_right(e, e->cursor);
            kill_save(e->buf + e->cursor, to - e->cursor);
            ed_delete_range(e, e->cursor, to);
            ed_edited(e);
            ed_refresh(e);
            break;
        }
        case 0x7f: { /* Alt-Backspace */
            size_t from = word_left(e, e->cursor);
            kill_save(e->buf + from, e->cursor - from);
            ed_delete_range(e, from, e->cursor);
            e->cursor = from;
            ed_edited(e);
            ed_refresh(e);
            break;
        }
        default:
            break;
        }
        return ACT_CONTINUE;
    case KEY_CTRL:
        switch (k.ch) {
        case 0x03: /* Ctrl-C */
            return ACT_INTERRUPTED;
        case 0x04: /* Ctrl-D */
            if (e->len == 0)
                return ACT_EOF;
            if (e->cursor < e->len) {
                ed_delete_range(e, e->cursor, next_cp(e, e->cursor));
                ed_edited(e);
                ed_refresh(e);
            }
            return ACT_CONTINUE;
        case 0x01: e->cursor = 0; ed_refresh(e); break;      /* Ctrl-A */
        case 0x05:                                           /* Ctrl-E */
            if (e->cursor == e->len && accept_ghost(e, 0))
                ;
            else
                e->cursor = e->len;
            ed_refresh(e);
            break;
        case 0x02: /* Ctrl-B */
            e->cursor = prev_cp(e, e->cursor);
            ed_refresh(e);
            break;
        case 0x06: /* Ctrl-F: accept ghost / move right */
            if (e->cursor == e->len && accept_ghost(e, 0))
                ;
            else
                e->cursor = next_cp(e, e->cursor);
            ed_refresh(e);
            break;
        case 0x0b: /* Ctrl-K: kill to end */
            kill_save(e->buf + e->cursor, e->len - e->cursor);
            ed_delete_range(e, e->cursor, e->len);
            ed_edited(e);
            ed_refresh(e);
            break;
        case 0x15: /* Ctrl-U: kill the whole line */
            kill_save(e->buf, e->len);
            ed_set(e, "");
            ed_edited(e);
            ed_refresh(e);
            break;
        case 0x17: { /* Ctrl-W: kill previous word */
            size_t from = word_left(e, e->cursor);
            kill_save(e->buf + from, e->cursor - from);
            ed_delete_range(e, from, e->cursor);
            e->cursor = from;
            ed_edited(e);
            ed_refresh(e);
            break;
        }
        case 0x19: /* Ctrl-Y: yank */
            if (kill_ring && *kill_ring) {
                ed_insert(e, kill_ring, strlen(kill_ring));
                ed_edited(e);
                ed_refresh(e);
            }
            break;
        case 0x12: /* Ctrl-R: reverse history search */
            search_open(e);
            ed_refresh(e);
            break;
        case 0x0c: ed_full_redraw(e); break;                 /* Ctrl-L */
        case 0x1a: ed_suspend(e); break;                     /* Ctrl-Z */
        case 0x07: /* Ctrl-G: dismiss ghost */
            e->ghost_dismissed = 1;
            ed_refresh(e);
            break;
        default:
            break;
        }
        return ACT_CONTINUE;
    case KEY_CHAR: {
        char c = (char)k.ch;
        if (c == ' ')
            try_abbr_expand(e);
        ed_insert(e, &c, 1);
        ed_edited(e);
        ed_refresh(e);
        return ACT_CONTINUE;
    }
    default:
        return ACT_CONTINUE;
    }
}

/* ------------------------------------------------------------------ */
/* Reading a physical line                                             */
/* ------------------------------------------------------------------ */

static char *read_physical_tty(const char *prompt, int continuation,
                               EditorResult *result)
{
    Editor e = {0};
    e.prompt = prompt;
    e.continuation = continuation;
    e.hist_index = history_count();
    e.prev_rows = 1;
    ed_set(&e, "");

    if (enter_raw() != 0) {
        free(e.buf);
        return NULL; /* caller falls back to getline */
    }
    print_prompt(prompt);
    if (!continuation)
        crush_terminal_input_start(); /* OSC 133;B */
    fflush(stdout);

    char *line = NULL;
    for (;;) {
        Key k = read_key();
        Action action = dispatch(&e, k);
        free(k.paste);
        if (action == ACT_CONTINUE)
            continue;
        if (action == ACT_ACCEPT) {
            e.cursor = e.len;
            e.ghost_dismissed = 1; /* final draw: typed text only */
            menu_close(&e);
            if (e.search_open)
                search_close(&e);
            ed_refresh(&e);
            putchar('\n');
            fflush(stdout);
            *result = EDITOR_OK;
            line = xstrdup(e.buf);
        } else if (action == ACT_INTERRUPTED) {
            /* Redraw only when a ghost/menu must be cleared, so a
             * plain Ctrl-C leaves the typed line as it was. */
            char *ghost = ed_ghost(&e);
            int had_ghost = ghost != NULL;
            free(ghost);
            e.ghost_dismissed = 1;
            if (had_ghost || e.menu_open) {
                menu_close(&e);
                ed_refresh(&e);
            }
            fputs("^C\n", stdout);
            fflush(stdout);
            *result = EDITOR_INTERRUPTED;
        } else { /* ACT_EOF */
            putchar('\n');
            fflush(stdout);
            *result = EDITOR_EOF;
        }
        break;
    }

    editor_shutdown(); /* restore cooked mode for commands */
    menu_close(&e);
    search_close(&e);
    free(e.buf);
    free(e.saved_line);
    free(e.hist_prefix);
    return line;
}

/** Plain getline() fallback: no prompt, EOF maps to EDITOR_EOF. */
static char *read_physical_plain(EditorResult *result)
{
    /* Byte-wise: stdio buffering must not consume input that
     * belongs to commands the shell runs (read builtin). */
    StrBuf sb = {0};
    int got_any = 0;
    for (;;) {
        char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n < 0) {
            if (errno == EINTR && !g_terminate_sig)
                continue;
            break;
        }
        if (n == 0)
            break;
        got_any = 1;
        if (c == '\n')
            break;
        sb_putc(&sb, c);
    }
    if (!got_any) {
        sb_free(&sb);
        *result = EDITOR_EOF;
        return NULL;
    }
    while (sb.len > 0 && sb.buf[sb.len - 1] == '\r')
        sb.buf[--sb.len] = '\0';
    *result = EDITOR_OK;
    return sb_steal(&sb);
}

/* ------------------------------------------------------------------ */
/* Multiline continuation                                              */
/* ------------------------------------------------------------------ */

static int needs_continuation(const char *line)
{
    return lex_program_incomplete(line) != 0;
}

char *editor_readline(const char *prompt, EditorResult *result)
{
    if (!prompt)
        prompt = "";
    int tty = isatty(STDIN_FILENO);
    StrBuf full = {0};
    const char *current_prompt = prompt;
    int continuation = 0;

    for (;;) {
        EditorResult r = EDITOR_OK;
        char *line = tty ? read_physical_tty(current_prompt, continuation,
                                             &r)
                         : read_physical_plain(&r);
        if (tty && !line && r == EDITOR_OK) {
            tty = 0; /* raw mode unavailable: degrade to getline */
            line = read_physical_plain(&r);
        }
        if (r == EDITOR_INTERRUPTED) {
            free(line);
            sb_free(&full);
            *result = EDITOR_INTERRUPTED;
            return NULL;
        }
        if (r == EDITOR_EOF) {
            free(line);
            if (full.len > 0 && !g_terminate_sig) {
                *result = EDITOR_OK; /* EOF mid-continuation */
                return sb_steal(&full);
            }
            sb_free(&full);
            *result = EDITOR_EOF;
            return NULL;
        }
        if (full.len > 0)
            sb_putc(&full, '\n');
        sb_puts(&full, line);
        free(line);
        if (!needs_continuation(full.buf ? full.buf : ""))
            break;
        current_prompt = "> ";
        continuation = 1;
    }
    *result = EDITOR_OK;
    return sb_steal(&full);
}
