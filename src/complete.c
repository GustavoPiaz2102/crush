/**
 * @file complete.c
 * @brief Tab-completion engine (see complete.h).
 *
 * Contexts, in the order they are recognised for the word at the
 * cursor:
 *  - `$VAR` / `${VAR}` anywhere in the word: environment names
 *    (plus $? $$ $# $@ $* $! and positional $0..$n when present);
 *  - `%...`: running job ids ("%1", "%2", ...);
 *  - first word of a command (start, or after | ; & && ||, skipping
 *    VAR=value prefixes, timeout/sudo/command/env/exec, and the
 *    POSIX openers if/then/elif/else/while/until/do/{/!):
 *    builtins, POSIX reserved words, aliases and executables on
 *    $PATH — or paths, when the word already contains a '/'.
 *    The same applies inside $(...) and backticks; inside
 *    $((...)) bare variable names are offered;
 *  - starter specs: `git` subcommands (with descriptions) and
 *    branch names after checkout/switch/merge/rebase (read from
 *    .git/refs and packed-refs, no fork), `crush`
 *    config/reload/doctor, `kill` signals, `set` options,
 *    `trap` signal names, `history clear`, `in`/`do` after
 *    `for NAME`, `in` after `case WORD`;
 *  - after `cd`/`z`: directories only (`z` also offers the known
 *    directories from the frecency store);
 *  - otherwise: filesystem paths, directories with a trailing '/',
 *    hidden files only when the typed prefix starts with '.'.
 *
 * Candidates replace the whole word range and are sorted with
 * duplicates removed; kinds and descriptions travel with their
 * candidate through the sort (on a duplicate the first kind wins,
 * so a name that is both a builtin and a $PATH executable reads
 * as a builtin). Shell-special characters in file names are
 * backslash-escaped so an inserted candidate stays one word; the
 * icon/colour a candidate is displayed with never enters the line.
 *
 * Matching is smart-case when g_cfg.case_insensitive_completion
 * is on (the default): every source above matches the typed
 * prefix case-insensitively as well as exactly (GIT completes
 * git, read completes README.md, $ho completes $HOME, git STAT
 * completes git status), exact-case matches rank before
 * case-insensitive-only ones, alphabetical within each tier, and
 * the candidate's own casing replaces the typed prefix on
 * insertion. Distinct names that differ only by case are never
 * merged. Directory components resolve case-insensitively too
 * (resolve_dir_part()). With the option off, matching is
 * exact-case only.
 * Context words are recognised case-insensitively too (GIT STAT,
 * CD app), so the spec/directory contexts still apply; the typed
 * command word itself is left as typed.
 */
#include "crush.h"
#include <ctype.h>
#include <dirent.h>
#include <pwd.h>
#include <sys/stat.h>

extern char **environ;

/* g_script_argc is declared in expand.h; redeclared weak here so
 * this module can be unit-tested (and linked) without the REPL or
 * the expander, in which case &g_script_argc is NULL. */
extern int g_script_argc __attribute__((weak));

/* ------------------------------------------------------------------ */
/* Candidate collection                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char *text;           /* owned candidate replacement */
    CompletionKind kind;
    char *desc;           /* owned description, or NULL */
    int rank;             /* 0 = exact-case prefix match,
                             1 = case-insensitive only; exact
                             matches sort first (match_rank()) */
} Cand;

typedef struct {
    Cand *items;
    int len, cap;
} CandVec;

static void cand_push(CandVec *v, char *text, CompletionKind kind,
                      char *desc, int rank)
{
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->items = xrealloc(v->items, (size_t)v->cap * sizeof(Cand));
    }
    v->items[v->len].text = text;
    v->items[v->len].kind = kind;
    v->items[v->len].desc = desc;
    v->items[v->len].rank = rank;
    v->len++;
}

static void cand_push_dup(CandVec *v, const char *text,
                          CompletionKind kind, const char *desc,
                          int rank)
{
    cand_push(v, xstrdup(text), kind, desc ? xstrdup(desc) : NULL,
              rank);
}

/**
 * Rank a candidate name against the typed prefix: 0 for an
 * exact-case prefix match, 1 for a case-insensitive-only match
 * (when g_cfg.case_insensitive_completion is on), -1 for no
 * match. Only strlen(typed) bytes of cand are examined, so an
 * environment entry "NAME=value" can be ranked against "na"
 * (callers still check the name is at least that long). Every
 * completion source filters and ranks through here, so the
 * exact-before-insensitive ordering is uniform.
 */
static int match_rank(const char *cand, const char *typed)
{
    int r = str_prefix_case_rank(cand, typed);
    if (r == 2)
        return 0;
    if (r == 1 && g_cfg.case_insensitive_completion)
        return 1;
    return -1;
}

static int cmp_cand_text(const void *a, const void *b)
{
    return strcmp(((const Cand *)a)->text, ((const Cand *)b)->text);
}

static int cmp_cand_ranked(const void *a, const void *b)
{
    const Cand *ca = a, *cb = b;
    if (ca->rank != cb->rank)
        return ca->rank < cb->rank ? -1 : 1;
    return strcmp(ca->text, cb->text);
}

/* Stable-enough sort + dedup: qsort is not stable, so duplicates are
 * resolved by kind priority instead — the lowest CompletionKind
 * value among duplicates wins (BUILTIN < COMMAND is false in the
 * enum, so compare through a priority table). */
static int kind_priority(CompletionKind k)
{
    switch (k) {
    case COMPLETION_BUILTIN: return 0;
    case COMPLETION_ALIAS: return 1;
    case COMPLETION_SUBCOMMAND: return 2;
    case COMPLETION_COMMAND: return 3;
    case COMPLETION_DIRECTORY: return 4;
    case COMPLETION_FILE: return 5;
    case COMPLETION_VARIABLE: return 6;
    case COMPLETION_JOB: return 7;
    case COMPLETION_KEYWORD: return 1; /* a reserved word beats a
                                          same-named executable */
    default: return 8;
    }
}

static void cand_sort_dedup(CandVec *v)
{
    /* Dedup on exact text first (names differing only by case are
     * distinct candidates and both survive), then order by rank:
     * exact-case matches before case-insensitive ones,
     * alphabetical within each tier. Two sorts keep duplicates
     * adjacent for the dedup pass even when their ranks differ. */
    if (v->len > 1)
        qsort(v->items, (size_t)v->len, sizeof(Cand), cmp_cand_text);
    int w = 0;
    for (int r = 0; r < v->len; r++) {
        if (w > 0 && strcmp(v->items[w - 1].text, v->items[r].text) == 0) {
            if (v->items[r].rank < v->items[w - 1].rank)
                v->items[w - 1].rank = v->items[r].rank;
            /* Keep the better-priority kind/description. */
            if (kind_priority(v->items[r].kind) <
                kind_priority(v->items[w - 1].kind)) {
                free(v->items[w - 1].desc);
                v->items[w - 1].kind = v->items[r].kind;
                v->items[w - 1].desc = v->items[r].desc;
            } else if (!v->items[w - 1].desc) {
                v->items[w - 1].desc = v->items[r].desc;
            } else {
                free(v->items[r].desc);
            }
            free(v->items[r].text);
        } else {
            v->items[w++] = v->items[r];
        }
    }
    v->len = w;
    if (v->len > 1)
        qsort(v->items, (size_t)v->len, sizeof(Cand), cmp_cand_ranked);
}

static void cand_free(CandVec *v)
{
    for (int i = 0; i < v->len; i++) {
        free(v->items[i].text);
        free(v->items[i].desc);
    }
    free(v->items);
    memset(v, 0, sizeof(*v));
}

/* Descriptions for the most recent complete_line() call, parallel
 * to its candidates. complete.h has no descriptions field, so the
 * editor reads them through completion_descriptions() and copies
 * what it needs before the next completion attempt. */
static char **last_descriptions = NULL;
static int last_descriptions_len = 0;

static void clear_descriptions(void)
{
    for (int i = 0; i < last_descriptions_len; i++)
        free(last_descriptions[i]);
    free(last_descriptions);
    last_descriptions = NULL;
    last_descriptions_len = 0;
}

/**
 * @brief Descriptions parallel to the last complete_line() result.
 * @return Borrowed array of borrowed strings (NULL entries where a
 *         candidate has no description), valid until the next
 *         complete_line() or completion_free() call; NULL when the
 *         last result was empty.
 */
const char *const *completion_descriptions(void)
{
    return (const char *const *)last_descriptions;
}

char *completion_common_prefix(const StrVec *candidates)
{
    if (!candidates || candidates->len == 0)
        return xstrdup("");
    const char *first = candidates->items[0];
    size_t n = strlen(first);
    for (int i = 1; i < candidates->len; i++) {
        size_t j = 0;
        while (j < n && candidates->items[i][j] == first[j])
            j++;
        n = j;
        if (n == 0)
            break;
    }
    return xstrndup(first, n);
}

void completion_free(Completion *c)
{
    if (!c)
        return;
    sv_free(&c->candidates);
    free(c->common_prefix);
    free(c->kinds);
    memset(c, 0, sizeof(*c));
    clear_descriptions();
}

static int is_delim(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '|' || c == ';' ||
           c == '&' || c == '<' || c == '>' || c == '(' || c == ')' ||
           c == '\'' || c == '"' || c == '`';
}

/** Escape shell-special characters so the candidate stays one word. */
static char *escape_name(const char *name)
{
    static const char specials[] = " \t'\"$`;&|<>()*?[]{}#\\!=~%";
    StrBuf b = {0};
    for (const char *p = name; *p; p++) {
        if (strchr(specials, *p) || (unsigned char)*p < 0x20 ||
            *p == 0x7F)
            sb_putc(&b, '\\');
        sb_putc(&b, *p);
    }
    return sb_steal(&b);
}

/** Remove backslash escapes from a typed prefix, for matching. */
static char *unescape(const char *s)
{
    StrBuf b = {0};
    for (const char *p = s; *p; p++) {
        if (*p == '\\' && p[1])
            p++;
        sb_putc(&b, *p);
    }
    return sb_steal(&b);
}

static int ci_starts_with(const char *s, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

static int ci_contains(const char *s, const char *needle)
{
    size_t n = strlen(needle);
    if (n == 0)
        return 1;
    for (; *s; s++)
        if (ci_starts_with(s, needle))
            return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Spec tables (starter native completion specs)                       */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    const char *desc;
} Spec;

static const Spec builtin_specs[] = {
    { "cd", "change directory" },
    { "pwd", "print working directory" },
    { "echo", "print arguments" },
    { "export", "set environment variable" },
    { "unset", "remove variable" },
    { "env", "print environment" },
    { "exit", "exit the shell" },
    { "help", "list builtins" },
    { "type", "describe a command" },
    { "alias", "define or list aliases" },
    { "unalias", "remove an alias" },
    { "abbr", "define an abbreviation" },
    { "history", "show command history" },
    { "jobs", "list background jobs" },
    { "fg", "foreground a job" },
    { "bg", "background a job" },
    { "kill", "signal a job or process" },
    { "wait", "wait for jobs" },
    { "disown", "detach a job" },
    { "reap", "report finished jobs" },
    { "source", "run a script in this shell" },
    { ".", "run a script in this shell" },
    { "crush", "config / reload / doctor" },
    { "set", "shell options" },
    { "trace", "toggle tracing" },
    { "true", "succeed" },
    { "false", "fail" },
    { ":", "do nothing, succeed" },
    { "ls", "list directory (native)" },
    { "z", "jump to a known directory" },
    { "prevd", "previous directory" },
    { "nextd", "next directory" },
    { "dirh", "directory history" },
    /* POSIX builtins the core is adding: described here so the
     * menu is ready the moment builtin_names registers them, and
     * offered by complete_command() until it does. */
    { "return", "return from a function or sourced script" },
    { "break", "leave the innermost loop" },
    { "continue", "next iteration of the innermost loop" },
    { "local", "declare a function-local variable" },
    { "trap", "run a command when a signal arrives" },
    { "eval", "run arguments as a command" },
    { "exec", "replace the shell with a command" },
    { "shift", "drop the first positional parameter" },
    { "getopts", "parse options in a script" },
    { "read", "read a line into variables" },
    { "readonly", "mark a variable read-only" },
    { "command", "run a command, bypassing functions" },
    { NULL, NULL }
};

/* POSIX reserved words, offered in command position. The opener
 * descriptions double as a tiny syntax reminder in the menu. */
static const Spec keyword_specs[] = {
    { "if", "if cmd; then ...; fi" },
    { "then", "then-branch of an if" },
    { "elif", "else-if branch" },
    { "else", "else-branch of an if" },
    { "fi", "close an if" },
    { "for", "for name in words; do ...; done" },
    { "while", "while cmd; do ...; done" },
    { "until", "until cmd; do ...; done" },
    { "do", "open a loop body" },
    { "done", "close a for/while/until loop" },
    { "case", "case word in pattern) ... ;; esac" },
    { "esac", "close a case" },
    { "function", "define a function" },
    { "in", "for name in ... / case word in ..." },
    { NULL, NULL }
};

/* Signal names for `trap 'cmd' SIGNAL...` (no leading dash,
 * unlike kill). EXIT is the pseudo-signal for shell exit. */
static const Spec trap_specs[] = {
    { "EXIT", "when the shell exits" },
    { "INT", "interrupt, like Ctrl-C (2)" },
    { "TERM", "terminate (15)" },
    { "HUP", "hangup (1)" },
    { "QUIT", "quit with core dump (3)" },
    { "USR1", "user signal 1 (10)" },
    { "USR2", "user signal 2 (12)" },
    { "PIPE", "broken pipe (13)" },
    { "ALRM", "timer alarm (14)" },
    { "WINCH", "window size changed (28)" },
    { "CONT", "continue a stopped process (18)" },
    { "STOP", "stop, cannot be caught (19)" },
    { "KILL", "kill, cannot be caught (9)" },
    { NULL, NULL }
};

static const char *builtin_description(const char *name)
{
    for (int i = 0; builtin_specs[i].name; i++)
        if (strcmp(builtin_specs[i].name, name) == 0)
            return builtin_specs[i].desc;
    return "builtin";
}

static const Spec git_specs[] = {
    { "status", "show working tree status" },
    { "add", "stage files" },
    { "commit", "record changes" },
    { "push", "push to a remote" },
    { "pull", "fetch and merge" },
    { "fetch", "download from a remote" },
    { "checkout", "switch branch or restore files" },
    { "switch", "switch branch" },
    { "merge", "merge a branch" },
    { "rebase", "reapply commits on another base" },
    { "branch", "list or manage branches" },
    { "log", "show commit history" },
    { "diff", "show changes" },
    { "stash", "stash working tree changes" },
    { "clone", "clone a repository" },
    { "init", "create a repository" },
    { "reset", "reset HEAD or index" },
    { "restore", "restore working tree files" },
    { "rm", "remove files from the index" },
    { "mv", "move or rename a file" },
    { "remote", "manage remotes" },
    { "tag", "list or create tags" },
    { "show", "show a commit or object" },
    { "blame", "annotate file lines" },
    { "cherry-pick", "apply a commit" },
    { "revert", "revert a commit" },
    { "bisect", "binary-search a regression" },
    { "clean", "remove untracked files" },
    { "config", "get or set git options" },
    { "grep", "search tracked files" },
    { "rev-parse", "parse revisions" },
    { NULL, NULL }
};

static const Spec crush_specs[] = {
    { "config", "open the configurator" },
    { "reload", "reload config and startup.crush" },
    { "doctor", "check configuration health" },
    { NULL, NULL }
};

static const Spec signal_specs[] = {
    { "-TERM", "terminate (15)" },
    { "-KILL", "kill, cannot be caught (9)" },
    { "-INT", "interrupt, like Ctrl-C (2)" },
    { "-HUP", "hangup (1)" },
    { "-QUIT", "quit with core dump (3)" },
    { "-USR1", "user signal 1 (10)" },
    { "-USR2", "user signal 2 (12)" },
    { "-STOP", "stop, cannot be caught (19)" },
    { "-CONT", "continue a stopped process (18)" },
    { "-PIPE", "broken pipe (13)" },
    { "-ALRM", "timer alarm (14)" },
    { "-WINCH", "window size changed (28)" },
    { NULL, NULL }
};

static void complete_specs(const Spec *specs, const char *word,
                           CandVec *out)
{
    for (int i = 0; specs[i].name; i++) {
        int rank = match_rank(specs[i].name, word);
        if (rank >= 0)
            cand_push_dup(out, specs[i].name, COMPLETION_SUBCOMMAND,
                          specs[i].desc, rank);
    }
}

/* ------------------------------------------------------------------ */
/* Context: variables                                                  */
/* ------------------------------------------------------------------ */

/* braced: ${NAME}; hash: ${#NAME} (length). Both imply braces. */
static void complete_variable(const char *prefix, int braced, int hash,
                              CandVec *out)
{
    size_t plen = strlen(prefix);
    for (char **e = environ; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq)
            continue;
        size_t nlen = (size_t)(eq - *e);
        int rank = nlen >= plen ? match_rank(*e, prefix) : -1;
        if (rank >= 0) {
            StrBuf b = {0};
            if (hash)
                sb_printf(&b, "${#%.*s}", (int)nlen, *e);
            else if (braced)
                sb_printf(&b, "${%.*s}", (int)nlen, *e);
            else
                sb_printf(&b, "$%.*s", (int)nlen, *e);
            cand_push(out, sb_steal(&b), COMPLETION_VARIABLE,
                      xstrdup(hash ? "length of the variable"
                                   : "environment variable"),
                      rank);
        }
    }
    if (!braced) {
        static const Spec specials[] = {
            { "?", "last exit status" }, { "$", "shell pid" },
            { "#", "argument count" },   { "@", "all arguments" },
            { "*", "all arguments joined" }, { "!", "last background pid" },
            { NULL, NULL }
        };
        for (int i = 0; specials[i].name; i++) {
            int rank = match_rank(specials[i].name, prefix);
            if (rank >= 0) {
                StrBuf b = {0};
                sb_printf(&b, "$%s", specials[i].name);
                cand_push(out, sb_steal(&b), COMPLETION_VARIABLE,
                          xstrdup(specials[i].desc), rank);
            }
        }
        int max_pos = (&g_script_argc && g_script_argc > 0)
                          ? g_script_argc : 0;
        if (max_pos > 9)
            max_pos = 9;
        for (int i = 0; i <= max_pos; i++) {
            char digit[2] = { (char)('0' + i), '\0' };
            int rank = match_rank(digit, prefix);
            if (rank >= 0) {
                StrBuf b = {0};
                sb_printf(&b, "$%s", digit);
                cand_push(out, sb_steal(&b), COMPLETION_VARIABLE,
                          xstrdup("positional parameter"), rank);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Context: jobs                                                       */
/* ------------------------------------------------------------------ */

static void complete_job(const char *word, CandVec *out)
{
    for (int i = 0; i < g_njobs; i++) {
        if (g_jobs[i].done)
            continue;
        char buf[32];
        snprintf(buf, sizeof(buf), "%%%d", g_jobs[i].id);
        int rank = match_rank(buf, word);
        if (rank >= 0)
            cand_push_dup(out, buf, COMPLETION_JOB,
                          g_jobs[i].cmdline ? g_jobs[i].cmdline : "job",
                          rank);
    }
}

/* ------------------------------------------------------------------ */
/* Context: files                                                      */
/* ------------------------------------------------------------------ */

/** Expand a leading ~ or ~user in a directory part, for listing. */
static char *expand_dir_tilde(const char *dir)
{
    if (dir[0] != '~')
        return xstrdup(dir);
    const char *slash = strchr(dir, '/');
    size_t ulen = slash ? (size_t)(slash - (dir + 1)) : strlen(dir + 1);
    const char *home = NULL;
    if (ulen == 0) {
        home = home_dir();
    } else {
        char *user = xstrndup(dir + 1, ulen);
        struct passwd *pw = getpwnam(user);
        if (pw)
            home = pw->pw_dir;
        free(user);
    }
    if (!home)
        return xstrdup(dir);
    StrBuf b = {0};
    sb_puts(&b, home);
    if (slash)
        sb_puts(&b, slash);
    return sb_steal(&b);
}

/** Offer the entries of one directory matching the typed final
 *  component. display_dir is the directory part candidates are
 *  prefixed with: as typed when it opened exactly, otherwise the
 *  resolved directory's own casing. */
static void complete_dir_entries(const char *list_dir,
                                 const char *display_dir,
                                 const char *base_plain, int dirs_only,
                                 int exec_only, CandVec *out)
{
    DIR *d = opendir(list_dir);
    if (!d)
        return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (name[0] == '.' && base_plain[0] != '.')
            continue; /* hidden only when the prefix asks */
        /* Smart-case on the final component: "read" offers
         * README.md in its own casing. */
        int rank = match_rank(name, base_plain);
        if (rank < 0)
            continue;
        char *full = path_join(list_dir, name);
        struct stat st;
        int is_dir = 0, is_exec = 0;
        if (stat(full, &st) == 0) {
            is_dir = S_ISDIR(st.st_mode);
            is_exec = !is_dir && access(full, X_OK) == 0;
        }
        free(full);
        if (dirs_only && !is_dir)
            continue;
        if (exec_only && !is_dir && !is_exec)
            continue;
        char *esc = escape_name(name);
        StrBuf b = {0};
        sb_puts(&b, display_dir);
        sb_puts(&b, esc);
        if (is_dir)
            sb_putc(&b, '/');
        free(esc);
        CompletionKind kind = is_dir ? COMPLETION_DIRECTORY
                              : exec_only ? COMPLETION_COMMAND
                                          : COMPLETION_FILE;
        cand_push(out, sb_steal(&b), kind,
                  is_dir ? xstrdup("directory") : NULL, rank);
    }
    closedir(d);
}

/* A directory to list, and the prefix its candidates carry. */
typedef struct {
    char *fs;      /* owned path to open */
    char *display; /* owned candidate prefix, ending in '/' or "" */
} DirCand;

static void dircand_push(DirCand **v, int *len, int *cap,
                         char *fs, char *display)
{
    if (*len >= 128) { /* case variants cannot explode the list */
        free(fs);
        free(display);
        return;
    }
    if (*len == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *v = xrealloc(*v, (size_t)*cap * sizeof(DirCand));
    }
    (*v)[*len].fs = fs;
    (*v)[*len].display = display;
    (*len)++;
}

static void dircand_free(DirCand *v, int len)
{
    for (int i = 0; i < len; i++) {
        free(v[i].fs);
        free(v[i].display);
    }
    free(v);
}

/**
 * Resolve a typed directory part that did not open as-is,
 * matching each component case-insensitively (SUB/ -> sub/, so
 * "cat SUB/read" completes "sub/README.md"). An exact-case
 * component wins over case variants in the same parent; when
 * several directories differ only by case, all of them are
 * listed and their candidates carry their own casing. Returns
 * the number of directories to list (0 when any component has
 * no match, or case-insensitive matching is off).
 */
static int resolve_dir_part(const char *dir_part, DirCand **out)
{
    *out = NULL;
    if (!g_cfg.case_insensitive_completion || !*dir_part)
        return 0;
    char *trimmed = xstrndup(dir_part, strlen(dir_part) - 1);
    DirCand *cur = NULL;
    int ncur = 0, cap = 0;
    const char *rest;
    if (trimmed[0] == '~') {
        const char *slash = strchr(trimmed, '/');
        char *home_part = slash
            ? xstrndup(trimmed, (size_t)(slash - trimmed))
            : xstrdup(trimmed);
        char *fs = expand_dir_tilde(home_part);
        StrBuf disp = {0};
        sb_puts(&disp, home_part);
        sb_putc(&disp, '/');
        free(home_part);
        dircand_push(&cur, &ncur, &cap, fs, sb_steal(&disp));
        rest = slash ? slash + 1 : "";
    } else if (trimmed[0] == '/') {
        dircand_push(&cur, &ncur, &cap, xstrdup("/"), xstrdup("/"));
        rest = trimmed + 1;
    } else {
        dircand_push(&cur, &ncur, &cap, xstrdup("."), xstrdup(""));
        rest = trimmed;
    }
    char *components = xstrdup(rest);
    free(trimmed);
    for (char *comp = components; *comp && ncur > 0;) {
        char *slash = strchr(comp, '/');
        if (slash)
            *slash = '\0';
        char *comp_plain = unescape(comp);
        DirCand *next = NULL;
        int nnext = 0, ncap = 0;
        for (int i = 0; i < ncur; i++) {
            if (strcmp(comp_plain, ".") == 0 ||
                strcmp(comp_plain, "..") == 0 || !*comp_plain) {
                StrBuf disp = {0};
                sb_puts(&disp, cur[i].display);
                sb_puts(&disp, comp);
                sb_putc(&disp, '/');
                dircand_push(&next, &nnext, &ncap,
                             path_join(cur[i].fs,
                                       *comp_plain ? comp_plain : "."),
                             sb_steal(&disp));
                continue;
            }
            DIR *d = opendir(cur[i].fs);
            if (!d)
                continue;
            /* Collect this parent's matches, exact case first:
             * if an exact component exists, variants are dropped. */
            DirCand *found = NULL;
            int nfound = 0, fcap = 0, have_exact = 0;
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                const char *name = ent->d_name;
                if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                    continue;
                if (strlen(name) != strlen(comp_plain))
                    continue;
                int rank = match_rank(name, comp_plain);
                if (rank < 0)
                    continue;
                char *full = path_join(cur[i].fs, name);
                struct stat st;
                if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) {
                    free(full);
                    continue;
                }
                if (rank == 0 && !have_exact) {
                    dircand_free(found, nfound);
                    found = NULL;
                    nfound = 0;
                    fcap = 0;
                    have_exact = 1;
                } else if (rank > 0 && have_exact) {
                    free(full);
                    continue;
                }
                char *esc = escape_name(name);
                StrBuf disp = {0};
                sb_puts(&disp, cur[i].display);
                sb_puts(&disp, esc);
                sb_putc(&disp, '/');
                free(esc);
                dircand_push(&found, &nfound, &fcap, full,
                             sb_steal(&disp));
            }
            closedir(d);
            for (int j = 0; j < nfound; j++)
                dircand_push(&next, &nnext, &ncap, found[j].fs,
                             found[j].display);
            free(found);
        }
        free(comp_plain);
        dircand_free(cur, ncur);
        cur = next;
        ncur = nnext;
        cap = ncap;
        if (!slash)
            break;
        comp = slash + 1;
    }
    free(components);
    *out = cur;
    return ncur;
}

static void complete_file(const char *word, int dirs_only,
                          int exec_only, CandVec *out)
{
    const char *slash = strrchr(word, '/');
    char *dir_part;   /* as typed, including trailing '/', or "" */
    const char *base; /* typed prefix of the final component */
    if (slash) {
        dir_part = xstrndup(word, (size_t)(slash - word) + 1);
        base = slash + 1;
    } else {
        dir_part = xstrdup("");
        base = word;
    }
    char *base_plain = unescape(base);

    char *list_dir;
    if (!*dir_part) {
        list_dir = xstrdup(".");
    } else {
        char *trimmed = xstrndup(dir_part, strlen(dir_part) - 1);
        list_dir = expand_dir_tilde(*trimmed ? trimmed : "/");
        free(trimmed);
    }

    DIR *probe = opendir(list_dir);
    if (probe) {
        /* The typed directory exists: list it as typed, and do
         * not merge in case variants of it. */
        closedir(probe);
        complete_dir_entries(list_dir, dir_part, base_plain,
                             dirs_only, exec_only, out);
    } else {
        DirCand *dirs = NULL;
        int ndirs = resolve_dir_part(dir_part, &dirs);
        for (int i = 0; i < ndirs; i++)
            complete_dir_entries(dirs[i].fs, dirs[i].display,
                                 base_plain, dirs_only, exec_only,
                                 out);
        dircand_free(dirs, ndirs);
    }
    free(dir_part);
    free(base_plain);
    free(list_dir);
}

/** Known directories from the `z` frecency store, for `z` completion.
 *  The store format is owned by the navigation code; tolerate the
 *  plausible shapes: a bare path per line, or tab/space separated
 *  fields with the path in one of them. Missing file: no candidates. */
static void complete_known_dirs(const char *word, CandVec *out)
{
    char *path = NULL;
    const char *override = getenv("CRUSH_DIRS_FILE");
    if (override && *override)
        path = xstrdup(override);
    const char *xdg = getenv("XDG_DATA_HOME");
    if (!path && xdg && *xdg) {
        char *dir = path_join(xdg, "crush");
        path = path_join(dir, "dirs");
        free(dir);
    } else if (!path) {
        const char *home = home_dir();
        if (!home)
            return;
        char *p1 = path_join(home, ".local/share/crush");
        path = path_join(p1, "dirs");
        free(p1);
    }
    struct stat pst;
    if (stat(path, &pst) != 0 || !S_ISREG(pst.st_mode)) {
        free(path);
        return; /* missing, or a FIFO: never block completion */
    }
    FILE *f = fopen(path, "re");
    free(path);
    if (!f)
        return;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    int lines = 0;
    while (lines++ < 10000 && (n = getline(&line, &cap, f)) > 0) {
        if (n > 8192)
            continue;
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        /* Locate the path: first '/' that starts a field. */
        char *p = line;
        if (p[0] != '/') {
            p = NULL;
            for (char *q = line; *q; q++) {
                if ((*q == '\t' || *q == ' ') && q[1] == '/') {
                    p = q + 1;
                    break;
                }
            }
            if (!p)
                continue;
        }
        char *tab = strchr(p, '\t');
        if (tab)
            *tab = '\0';
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISDIR(st.st_mode))
            continue; /* stale entry */
        const char *base = strrchr(p, '/');
        base = base ? base + 1 : p;
        /* Exact-case path prefix / basename substring ranks
         * first; case-insensitive matches follow when enabled. */
        int rank = -1;
        if (!*word || str_starts_with(p, word) || strstr(base, word))
            rank = 0;
        else if (g_cfg.case_insensitive_completion &&
                 (ci_starts_with(p, word) || ci_contains(base, word)))
            rank = 1;
        if (rank >= 0) {
            StrBuf b = {0};
            char *esc = escape_name(p);
            sb_puts(&b, esc);
            free(esc);
            if (b.len == 0 || b.buf[b.len - 1] != '/')
                sb_putc(&b, '/');
            cand_push(out, sb_steal(&b), COMPLETION_DIRECTORY,
                      xstrdup("known directory"), rank);
        }
    }
    free(line);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* Context: git branches (no fork: read .git/refs)                     */
/* ------------------------------------------------------------------ */

/** Find the .git directory for cwd, walking up; NULL outside a repo.
 *  Handles the worktree/submodule "gitdir: <path>" file form. */
static char *find_git_dir(void)
{
    char dir[4096];
    if (!getcwd(dir, sizeof(dir)))
        return NULL;
    for (;;) {
        char *git = path_join(dir, ".git");
        struct stat st;
        if (stat(git, &st) == 0 && S_ISDIR(st.st_mode))
            return git;
        FILE *f = stat(git, &st) == 0 && S_ISREG(st.st_mode)
                      ? fopen(git, "re") : NULL;
        if (f) {
            char line[4096];
            char *res = NULL;
            if (fgets(line, sizeof(line), f) &&
                strncmp(line, "gitdir:", 7) == 0) {
                char *target = line + 7;
                while (*target == ' ' || *target == '\t')
                    target++;
                target[strcspn(target, "\r\n")] = '\0';
                res = target[0] == '/' ? xstrdup(target)
                                       : path_join(dir, target);
            }
            fclose(f);
            free(git);
            return res; /* found a .git: stop walking up */
        }
        free(git);
        char *slash = strrchr(dir, '/');
        if (!slash)
            return NULL;
        if (slash == dir) {
            if (dir[1] == '\0')
                return NULL;
            dir[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
}

static void branches_under(const char *refs_dir, const char *prefix,
                           const char *word, CandVec *out, int depth)
{
    if (depth > 8)
        return;
    DIR *d = opendir(refs_dir);
    if (!d)
        return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.')
            continue;
        char *full = path_join(refs_dir, ent->d_name);
        StrBuf name = {0};
        if (*prefix)
            sb_printf(&name, "%s/", prefix);
        sb_puts(&name, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            branches_under(full, name.buf, word, out, depth + 1);
        } else {
            int rank = match_rank(name.buf, word);
            if (rank >= 0)
                cand_push_dup(out, name.buf, COMPLETION_SUBCOMMAND,
                              "branch", rank);
        }
        sb_free(&name);
        free(full);
    }
    closedir(d);
}

static void complete_branches(const char *word, CandVec *out)
{
    char *git = find_git_dir();
    if (!git)
        return;
    char *heads = path_join(git, "refs/heads");
    branches_under(heads, "", word, out, 0);
    free(heads);
    /* packed-refs: "<sha> refs/heads/<name>" lines. */
    char *packed = path_join(git, "packed-refs");
    struct stat pst;
    FILE *f = stat(packed, &pst) == 0 && S_ISREG(pst.st_mode)
                  ? fopen(packed, "re") : NULL;
    free(packed);
    if (f) {
        char *line = NULL;
        size_t cap = 0;
        int lines = 0;
        while (lines++ < 100000 && getline(&line, &cap, f) > 0) {
            char *ref = strstr(line, "refs/heads/");
            if (!ref || ref == line)
                continue;
            char *name = ref + strlen("refs/heads/");
            name[strcspn(name, "\r\n")] = '\0';
            int rank = match_rank(name, word);
            if (rank >= 0)
                cand_push_dup(out, name, COMPLETION_SUBCOMMAND,
                              "branch", rank);
        }
        free(line);
        fclose(f);
    }
    /* The current branch, even if unborn (no ref file yet). */
    char *head = path_join(git, "HEAD");
    f = stat(head, &pst) == 0 && S_ISREG(pst.st_mode)
            ? fopen(head, "re") : NULL;
    free(head);
    if (f) {
        char line[512];
        if (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            const char *prefix = "ref: refs/heads/";
            int rank = strncmp(line, prefix, strlen(prefix)) == 0
                           ? match_rank(line + strlen(prefix), word)
                           : -1;
            if (rank >= 0)
                cand_push_dup(out, line + strlen(prefix),
                              COMPLETION_SUBCOMMAND, "current branch",
                              rank);
        }
        fclose(f);
    }
    free(git);
}

/* ------------------------------------------------------------------ */
/* Context: command names                                              */
/* ------------------------------------------------------------------ */

static void complete_command(const char *word, CandVec *out)
{
    for (int i = 0; builtin_names[i]; i++) {
        int rank = match_rank(builtin_names[i], word);
        if (!(shell_option_get(OPT_POSIX) &&
              is_crush_only_builtin(builtin_names[i])) && rank >= 0)
            cand_push_dup(out, builtin_names[i], COMPLETION_BUILTIN,
                          builtin_description(builtin_names[i]), rank);
    }
    /* POSIX reserved words and the planned POSIX builtins. The
     * builtins are offered even before the core registers them
     * in builtin_names; once it does, dedup keeps one copy. */
    for (int i = 0; keyword_specs[i].name; i++) {
        int rank = match_rank(keyword_specs[i].name, word);
        if (rank >= 0)
            cand_push_dup(out, keyword_specs[i].name,
                          COMPLETION_KEYWORD, keyword_specs[i].desc,
                          rank);
    }
    static const char *const planned_builtins[] = {
        "return", "break", "continue", "local", "trap", "eval",
        "exec", "shift", "getopts", "read", "readonly",
        "command", NULL
    };
    for (int i = 0; planned_builtins[i]; i++) {
        int rank = match_rank(planned_builtins[i], word);
        if (rank >= 0)
            cand_push_dup(out, planned_builtins[i],
                          COMPLETION_BUILTIN,
                          builtin_description(planned_builtins[i]),
                          rank);
    }
    for (Alias *a = g_aliases; a; a = a->next) {
        int rank = match_rank(a->name, word);
        if (rank >= 0) {
            StrBuf d = {0};
            sb_printf(&d, "alias for %s", a->value ? a->value : "");
            cand_push_dup(out, a->name, COMPLETION_ALIAS, d.buf, rank);
            sb_free(&d);
        }
    }

    const char *path = getenv("PATH");
    if (!path)
        return;
    char *copy = xstrdup(path);
    /* Manual split: an empty PATH element means ".". */
    for (char *dir = copy; dir;) {
        char *colon = strchr(dir, ':');
        if (colon) *colon = '\0';
        char *next = colon ? colon + 1 : NULL;
        if (!*dir)
            dir = (char *)".";
        DIR *d = opendir(dir);
        if (!d) {
            dir = next;
            continue;
        }
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            const char *name = ent->d_name;
            int rank = match_rank(name, word);
            if (rank < 0)
                continue;
            char *full = path_join(dir, name);
            struct stat st;
            int ok = stat(full, &st) == 0 && !S_ISDIR(st.st_mode) &&
                     access(full, X_OK) == 0;
            if (ok)
                cand_push(out, escape_name(name), COMPLETION_COMMAND,
                          xstrdup(full), rank);
            free(full);
        }
        closedir(d);
        dir = next;
    }
    free(copy);
}

/* ------------------------------------------------------------------ */
/* Context detection                                                   */
/* ------------------------------------------------------------------ */

/** Is this segment word a VAR=value assignment prefix? */
static int is_assignment(const char *w, size_t len)
{
    if (len == 0 || !(w[0] == '_' || (w[0] >= 'A' && w[0] <= 'Z') ||
                      (w[0] >= 'a' && w[0] <= 'z')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        if (w[i] == '=')
            return 1;
        if (!(w[i] == '_' || (w[i] >= 'A' && w[i] <= 'Z') ||
              (w[i] >= 'a' && w[i] <= 'z') || (w[i] >= '0' && w[i] <= '9')))
            return 0;
    }
    return 0;
}

typedef struct {
    StrVec words;     /* previous words in this command segment */
    int command_idx;  /* index of the command word, -1 = completing it */
} Segment;

/** Split the text before the word into segment words and locate the
 *  command word, skipping assignments and prefix commands. */
static void analyse_segment(const char *line, int word_start,
                            Segment *seg)
{
    memset(seg, 0, sizeof(*seg));
    seg->command_idx = -1;
    /* Last command boundary outside quotes. */
    int boundary = 0;
    char quote = 0;
    for (int i = 0; i < word_start; i++) {
        char c = line[i];
        if (quote) {
            if (c == quote)
                quote = 0;
            else if (c == '\\' && quote == '"' && i + 1 < word_start)
                i++;
            continue;
        }
        if (c == '\'' || c == '"')
            quote = c;
        else if (c == '\\' && i + 1 < word_start)
            i++;
        else if (c == '|' || c == ';' || c == '&' || c == '(' || c == '\n')
            boundary = i + 1;
    }
    int i = boundary;
    while (i < word_start) {
        while (i < word_start && (line[i] == ' ' || line[i] == '\t'))
            i++;
        if (i >= word_start)
            break;
        int start = i;
        char q = 0;
        while (i < word_start) {
            char c = line[i];
            if (q) {
                if (c == q)
                    q = 0;
            } else if (c == '\'' || c == '"') {
                q = c;
            } else if (c == ' ' || c == '\t' || c == '<' || c == '>') {
                break;
            }
            i++;
        }
        if (i == start) { /* a redirection operator: its own word */
            while (i < word_start &&
                   (line[i] == '<' || line[i] == '>' || line[i] == '&' ||
                    (line[i] >= '0' && line[i] <= '9')))
                i++;
            if (i == start)
                i++;
        }
        sv_push(&seg->words, xstrndup(line + start, (size_t)(i - start)));
    }
    /* Locate the command word. */
    int expect_timeout_arg = 0;
    for (int k = 0; k < seg->words.len; k++) {
        const char *w = seg->words.items[k];
        size_t len = strlen(w);
        if (is_assignment(w, len))
            continue;
        if (expect_timeout_arg) {
            expect_timeout_arg = 0;
            int numeric = len > 0;
            for (size_t j = 0; j < len; j++)
                if (!(w[j] >= '0' && w[j] <= '9') && w[j] != '.' &&
                    w[j] != 's' && w[j] != 'm' && w[j] != 'h' && w[j] != 'd')
                    numeric = 0;
            if (numeric)
                continue;
        }
        if (strcmp(w, "timeout") == 0) {
            expect_timeout_arg = 1;
            continue;
        }
        if (strcmp(w, "sudo") == 0 || strcmp(w, "command") == 0 ||
            strcmp(w, "env") == 0 || strcmp(w, "nice") == 0 ||
            strcmp(w, "exec") == 0)
            continue;
        /* POSIX openers: the condition/body command follows, so
         * `if ec<TAB>` and `while tr<TAB>` complete commands.
         * Closers (fi/done/esac/}) stay the "command" so their
         * argument position offers nothing (see complete_line). */
        if (strcmp(w, "if") == 0 || strcmp(w, "then") == 0 ||
            strcmp(w, "elif") == 0 || strcmp(w, "else") == 0 ||
            strcmp(w, "while") == 0 || strcmp(w, "until") == 0 ||
            strcmp(w, "do") == 0 || strcmp(w, "{") == 0 ||
            strcmp(w, "!") == 0)
            continue;
        if (w[0] == '>' || w[0] == '<')
            continue; /* redirection before the command */
        seg->command_idx = k;
        break;
    }
}

/* Is a typed context word this command name? Smart-case like
 * candidate matching, so GIT STAT and CD app still get their
 * subcommand/directory contexts; the typed word is left as-is.
 * (Syntax positions in analyse_segment stay exact-case: IF is
 * not the `if` keyword, and -O is not -o.) */
static int cmd_is(const char *cmd, const char *name)
{
    if (!cmd)
        return 0;
    if (strcmp(cmd, name) == 0)
        return 1;
    return g_cfg.case_insensitive_completion &&
           strlen(cmd) == strlen(name) && ci_starts_with(cmd, name);
}

static int word_is(const Segment *seg, int idx, const char *s)
{
    return idx >= 0 && idx < seg->words.len &&
           cmd_is(seg->words.items[idx], s);
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

static int finish(Completion *out, CandVec *cands)
{
    cand_sort_dedup(cands);
    clear_descriptions();
    if (cands->len > 0) {
        out->kinds = xmalloc((size_t)cands->len * sizeof(CompletionKind));
        last_descriptions = xmalloc((size_t)cands->len * sizeof(char *));
        last_descriptions_len = cands->len;
        for (int i = 0; i < cands->len; i++) {
            sv_push(&out->candidates, cands->items[i].text);
            out->kinds[i] = cands->items[i].kind;
            last_descriptions[i] = cands->items[i].desc;
            cands->items[i].text = NULL;
            cands->items[i].desc = NULL;
        }
        out->common_prefix = completion_common_prefix(&out->candidates);
    }
    cand_free(cands);
    return out->candidates.len;
}

int complete_line(const char *line, int cursor, Completion *out)
{
    if (!out)
        return 0;
    completion_free(out);
    if (!line)
        return 0;
    int linelen = (int)strlen(line);
    if (cursor < 0)
        cursor = 0;
    if (cursor > linelen)
        cursor = linelen;
    out->replace_start = cursor;
    out->replace_end = cursor;
    if (!g_cfg.completion)
        return 0;

    int start = cursor;
    while (start > 0 && !is_delim(line[start - 1]))
        start--;
    int end = cursor;
    while (end < linelen && !is_delim(line[end]))
        end++;
    char *word = xstrndup(line + start, (size_t)(cursor - start));
    out->replace_start = start;
    out->replace_end = end;
    CandVec cands = {0};

    /* $VAR / ${VAR}: the $ may sit inside the word (foo$HO<TAB>). */
    const char *dollar = strrchr(word, '$');
    if (dollar) {
        const char *after = dollar + 1;
        int braced = after[0] == '{';
        const char *prefix = braced ? after + 1 : after;
        int valid = 1;
        for (const char *p = prefix; *p; p++) {
            int ok = (*p == '_') ||
                     (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                     (*p >= '0' && *p <= '9') ||
                     strchr("?$#@*!", *p) != NULL;
            if (!ok)
                valid = 0;
        }
        /* ${#VAR} length: the '#' leads, a name follows. A lone
         * ${#} / $# is the argument count, handled as a special. */
        int hash = braced && prefix[0] == '#' && prefix[1] != '\0';
        if (hash)
            prefix++;
        if (valid) {
            out->replace_start = start + (int)(dollar - word);
            complete_variable(prefix, braced, hash, &cands);
            free(word);
            return finish(out, &cands);
        }
    }

    /* Inside $((...)) arithmetic, variables are bare names:
     * offer environment names with no $ and no braces. The word
     * itself starts after a '(' delimiter, so look backwards for
     * an unclosed "$ ((" — written without the space in code. */
    {
        int arith = 0;
        for (int i = 0; i + 2 < start; i++) {
            if (line[i] == '$' && line[i + 1] == '(' &&
                line[i + 2] == '(')
                arith = 1;
            else if (line[i] == ')' && line[i + 1] == ')')
                arith = 0;
        }
        if (arith) {
            size_t plen = strlen(word);
            for (char **e = environ; e && *e; e++) {
                const char *eq = strchr(*e, '=');
                if (!eq)
                    continue;
                size_t nlen = (size_t)(eq - *e);
                int rank = nlen >= plen ? match_rank(*e, word) : -1;
                if (rank >= 0)
                    cand_push(&cands, xstrndup(*e, nlen),
                              COMPLETION_VARIABLE,
                              xstrdup("variable (arithmetic)"), rank);
            }
            free(word);
            return finish(out, &cands);
        }
    }

    if (word[0] == '%') {
        complete_job(word, &cands);
    } else if (strcmp(word, "~") == 0) {
        cand_push_dup(&cands, "~/", COMPLETION_DIRECTORY,
                      "home directory", 0);
    } else {
        Segment seg;
        analyse_segment(line, start, &seg);
        const char *cmd = seg.command_idx >= 0
                              ? seg.words.items[seg.command_idx] : NULL;
        int arg_idx = seg.command_idx >= 0
                          ? seg.words.len - seg.command_idx : 0;
        /* arg_idx 1 = first argument, 2 = second, ... */
        const char *arg1 = arg_idx >= 2
                               ? seg.words.items[seg.command_idx + 1] : NULL;

        if (cmd && (cmd_is(cmd, "export") || cmd_is(cmd, "unset") ||
                    cmd_is(cmd, "local")) &&
            !strchr(word, '=') && !strchr(word, '/')) {
            size_t plen = strlen(word);
            for (char **e = environ; e && *e; e++) {
                const char *eq = strchr(*e, '=');
                if (!eq)
                    continue;
                size_t nlen = (size_t)(eq - *e);
                int rank = nlen >= plen ? match_rank(*e, word) : -1;
                if (rank >= 0)
                    cand_push(&cands, xstrndup(*e, nlen),
                              COMPLETION_VARIABLE,
                              xstrdup("environment variable"), rank);
            }
        } else if (cmd && cmd_is(cmd, "crush") && arg_idx == 1) {
            complete_specs(crush_specs, word, &cands);
        } else if (cmd && cmd_is(cmd, "git") && arg_idx == 1 &&
                   word[0] != '-') {
            complete_specs(git_specs, word, &cands);
        } else if (cmd && cmd_is(cmd, "git") && arg_idx >= 2 && arg1 &&
                   (cmd_is(arg1, "checkout") ||
                    cmd_is(arg1, "switch") ||
                    cmd_is(arg1, "merge") ||
                    cmd_is(arg1, "rebase") ||
                    cmd_is(arg1, "branch") ||
                    cmd_is(arg1, "log") ||
                    cmd_is(arg1, "show") ||
                    cmd_is(arg1, "diff")) &&
                   word[0] != '-') {
            complete_branches(word, &cands);
            if (cands.len == 0)
                complete_file(word, 0, 0, &cands);
        } else if (cmd && cmd_is(cmd, "kill") && word[0] != '%') {
            if (word[0] == '-' || word[0] == '\0') {
                complete_specs(signal_specs, word, &cands);
                /* Signals are subcommand-flavoured; relabel kind so
                 * the menu icon reads as an option, not a command. */
                for (int i = 0; i < cands.len; i++)
                    cands.items[i].kind = COMPLETION_UNKNOWN;
            }
            if (word[0] == '\0')
                complete_job(word, &cands);
            if (cands.len == 0 && word[0] != '-')
                complete_file(word, 0, 0, &cands);
        } else if (cmd && cmd_is(cmd, "set") && arg_idx == 1) {
            /* crush's own `set pipefail on|off` spelling, plus
             * the POSIX flag and -o spellings. Descriptions say
             * what each option does, not just its name. */
            static const Spec set_specs[] = {
                { "pipefail", "pipeline status from last failure" },
                { "trace", "narrate fork/exec" },
                { "-e", "errexit: exit on a failing command" },
                { "+e", "turn errexit off" },
                { "-u", "nounset: error on unset variables" },
                { "+u", "turn nounset off" },
                { "-x", "xtrace: echo commands as they run" },
                { "+x", "turn xtrace off" },
                { "-a", "allexport: export every variable set" },
                { "+a", "turn allexport off" },
                { "-f", "noglob: disable pathname expansion" },
                { "+f", "turn noglob off" },
                { "-C", "noclobber: refuse to overwrite with >" },
                { "+C", "turn noclobber off" },
                { "-n", "noexec: read commands, do not run them" },
                { "+n", "turn noexec off" },
                { "-v", "verbose: print input lines as read" },
                { "+v", "turn verbose off" },
                { "-b", "notify: report job completion at once" },
                { "-m", "monitor: job control" },
                { "-o", "set an option by name" },
                { "+o", "unset an option by name" },
                { "--", "end of options; set positional parameters" },
                { NULL, NULL }
            };
            complete_specs(set_specs, word, &cands);
        } else if (cmd && cmd_is(cmd, "set") && arg_idx == 2 &&
                   arg1 && (strcmp(arg1, "-o") == 0 ||
                            strcmp(arg1, "+o") == 0)) {
            static const Spec set_option_names[] = {
                { "errexit", "exit on a failing command (-e)" },
                { "nounset", "error on unset variables (-u)" },
                { "xtrace", "echo commands as they run (-x)" },
                { "pipefail", "pipeline status from last failure" },
                { "allexport", "export every variable set (-a)" },
                { "noglob", "disable pathname expansion (-f)" },
                { "noclobber", "refuse to overwrite with > (-C)" },
                { "notify", "report job completion at once (-b)" },
                { "hashall", "hash commands on definition (-h)" },
                { "monitor", "job control (-m)" },
                { "noexec", "read commands, do not run them (-n)" },
                { "verbose", "print input lines as read (-v)" },
                { "wordsplit", "POSIX field splitting after expansion" },
                { "trace", "narrate fork/exec" },
                { NULL, NULL }
            };
            complete_specs(set_option_names, word, &cands);
        } else if (cmd && cmd_is(cmd, "set") && arg_idx == 2) {
            static const Spec onoff[] = {
                { "on", "enable" }, { "off", "disable" }, { NULL, NULL }
            };
            complete_specs(onoff, word, &cands);
        } else if (cmd && cmd_is(cmd, "trap") && arg_idx >= 2) {
            /* trap 'cmd' SIGNAL... — the action (arg 1) is a
             * string and gets no completion; signals follow. */
            complete_specs(trap_specs, word, &cands);
            for (int i = 0; i < cands.len; i++)
                cands.items[i].kind = COMPLETION_KEYWORD;
        } else if (cmd && cmd_is(cmd, "for") && arg_idx == 2) {
            static const Spec for_specs[] = {
                { "in", "for name in words; do ..." },
                { "do", "for name; do ... (over \"$@\")" },
                { NULL, NULL }
            };
            complete_specs(for_specs, word, &cands);
            for (int i = 0; i < cands.len; i++)
                cands.items[i].kind = COMPLETION_KEYWORD;
        } else if (cmd && cmd_is(cmd, "case") && arg_idx == 2) {
            static const Spec case_specs[] = {
                { "in", "case word in pattern) ... ;; esac" },
                { NULL, NULL }
            };
            complete_specs(case_specs, word, &cands);
            for (int i = 0; i < cands.len; i++)
                cands.items[i].kind = COMPLETION_KEYWORD;
        } else if (cmd && ((cmd_is(cmd, "for") && arg_idx == 1) ||
                           cmd_is(cmd, "case") ||
                           cmd_is(cmd, "function") ||
                           cmd_is(cmd, "return") ||
                           cmd_is(cmd, "break") ||
                           cmd_is(cmd, "continue") ||
                           cmd_is(cmd, "shift") ||
                           cmd_is(cmd, "getopts") ||
                           cmd_is(cmd, "trap") ||
                           strcmp(cmd, "fi") == 0 ||
                           strcmp(cmd, "done") == 0 ||
                           strcmp(cmd, "esac") == 0 ||
                           strcmp(cmd, "}") == 0)) {
            /* A name, a number, a pattern or nothing at all goes
             * here — offering file names would only mislead.
             * Context words are recognised smart-case like the
             * branches above (TRAP/FOR offer no files either);
             * the syntax closers fi/done/esac/} stay exact-case. */
            (void)0;
        } else if (cmd && cmd_is(cmd, "history") && arg_idx == 1) {
            static const Spec hist_specs[] = {
                { "clear", "forget all history" }, { NULL, NULL }
            };
            complete_specs(hist_specs, word, &cands);
        } else if (!cmd && !strchr(word, '/')) {
            complete_command(word, &cands);
        } else if (!cmd) {
            complete_file(word, 0, 1, &cands); /* ./scr, /bin/l */
        } else if (word_is(&seg, seg.command_idx, "cd")) {
            complete_file(word, 1, 0, &cands);
        } else if (word_is(&seg, seg.command_idx, "z")) {
            complete_file(word, 1, 0, &cands);
            complete_known_dirs(word, &cands);
        } else {
            complete_file(word, 0, 0, &cands);
        }
        sv_free(&seg.words);
    }
    free(word);
    return finish(out, &cands);
}
