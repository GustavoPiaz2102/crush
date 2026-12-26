/**
 * @file config.h
 * @brief Declarative configuration (~/.config/crush/config.json)
 *        plus the startup.crush startup script.
 *
 * Two layers, applied in this order at startup and on `crush reload`:
 *  1. `config.json` — declarative settings mapped onto the Config
 *     struct below (prompt format/colours, history, job reporting,
 *     completion, listing icons/colours, autosuggestions, syntax
 *     highlighting). Missing file or missing keys keep the
 *     defaults; malformed JSON warns once and keeps the defaults.
 *  2. `startup.crush` — a script in crush syntax (aliases, exports,
 *     `set trace on`, ...), executed line by line, interactive
 *     sessions only, so scripts and `-c` stay predictable. It is
 *     created automatically, with a commented template, the first
 *     time an interactive crush starts (config_ensure_startup()).
 *
 * The legacy name for the startup script is `config.crush`. It is
 * migrated, never silently dropped: when startup.crush is absent
 * and config.crush exists, its contents are copied verbatim into
 * startup.crush (with a migration header comment) and config.crush
 * is left untouched as a backup. When both files exist
 * independently, config.crush runs first and startup.crush second
 * (later definitions win); a migrated startup.crush, which already
 * embeds the legacy content, runs alone so nothing executes twice
 * (config_startup_state() reports the both-present state so the
 * configurator can say so). Deleting startup.crush while
 * config.crush remains re-migrates the legacy file on the next
 * interactive start. The configurator's managed
 * extras live in startup.crush from now on, under the same marker
 * comments as before; ids are unchanged, so an extra migrated from
 * config.crush is still recognised as installed.
 *
 * The config directory is `$CRUSH_CONFIG_DIR` if set, else
 * `$XDG_CONFIG_HOME/crush`, else `~/.config/crush`.
 * Setting `$CRUSH_NO_CONFIG` skips both files entirely: nothing is
 * read, created or executed, including the startup template.
 * Non-interactive modes (`-c`, script files, `crush config` from
 * the command line) likewise never create or run startup.crush;
 * the configurator creates it on demand when an extra is installed
 * or the user asks from its startup screen.
 */
#ifndef CRUSH_CONFIG_H
#define CRUSH_CONFIG_H

#include <stddef.h>

/**
 * @brief Icon flavour for pretty listings (listing.h).
 *
 * JSON key "icons": "auto" | "nerd" | "unicode" | "none".
 * AUTO resolves through listing_resolve_icons() (listing.h):
 * $CRUSH_ICONS wins over the config key, and auto defaults to
 * Nerd Font glyphs on a terminal, with "unicode" (emoji/geometric
 * fallback) and "none" as the explicit fallbacks for terminals
 * without a Nerd Font.
 */
typedef enum {
    CRUSH_ICONS_AUTO = 0, /**< Resolve at listing time (default). */
    CRUSH_ICONS_NERD,     /**< Nerd Font glyphs. */
    CRUSH_ICONS_UNICODE,  /**< Unicode/emoji fallback glyphs. */
    CRUSH_ICONS_NONE      /**< No icons anywhere. */
} CrushIconMode;

/**
 * @brief All user-tunable settings, with their JSON keys.
 *
 * Every `char *` field is owned by the struct and released by
 * config_free() / replaced by config_load(). Colour fields hold
 * colour NAMES ("cyan", "magenta", ...), not escape sequences;
 * prompt.c and friends translate them through
 * config_color_escape(). Boolean fields are 0/1.
 *
 * The JSON reader is a tolerant flat-key extractor: keys are found
 * by name at any nesting level and the first occurrence wins, so
 * every key name below is unique across the whole file. Grouping
 * objects in config.json are organisation only.
 */
typedef struct {
    /* theme (JSON: "theme") */
    char *theme;           /**< Applied built-in theme name ("default"
                                when none was requested or the requested
                                name was unknown). */

    /* prompt (JSON: "prompt": { "format", "symbol", "show_exit_code",
       "duration_over_ms", "colors": { "cwd", "git", "ok", "error",
       "user", "host", "time", "ghost" } }) */
    char *prompt_format;   /**< Template with {cwd} and {git} placeholders. */
    char *symbol;          /**< Prompt arrow text (default the ❯ glyph). */
    char *color_cwd;       /**< Colour name for the {cwd} segment. */
    char *color_git;       /**< Colour name for the {git} segment. */
    char *color_ok;        /**< Colour name for the prompt arrow on success. */
    char *color_err;       /**< Colour name for the prompt arrow on failure. */
    char *color_user;      /**< Colour name for the {user} segment. */
    char *color_host;      /**< Colour name for the {host} segment. */
    char *color_time;      /**< Colour name for the {time} segment. */
    char *color_ghost;     /**< Colour name for autosuggestion ghost
                                text (suggest.h); default "bright-black".
                                Not part of the seven theme colours:
                                applying a theme leaves it alone. */
    int show_exit_code;    /**< Show [code] in the prompt after a failure. */
    int show_git;          /**< Show the {git} branch segment at all. */
    int duration_over_ms;  /**< Show "took Ns" when a command ran at
                                least this many milliseconds; 0 = always. */
    char *distro;          /**< Distro identity for {distro} (JSON:
                                "distro" in the prompt object):
                                "auto" (default; detect from
                                /etc/os-release), a distro id such
                                as "arch"/"pop", "none", "crab", or
                                a literal custom glyph.
                                $CRUSH_DISTRO overrides per session. */

    /* history (JSON: "history": { "file", "max_entries", "ignore_dups" }) */
    char *history_file;    /**< History file path, or NULL for the default
                                (~/.local/share/crush/history). */
    int history_max;       /**< Maximum entries kept, in memory and on disk. */
    int history_ignore_dups; /**< Do not record a line identical to the last. */

    /* jobs (JSON: "jobs": { "report_deaths" }) */
    int report_deaths;     /**< Announce background jobs as they finish. */

    /* completion (JSON: "completion": { "enabled",
       "case_insensitive" }; flat alias "case_insensitive_completion") */
    int completion;        /**< Enable Tab completion in the line editor. */
    int case_insensitive_completion; /**< Smart-case matching for Tab
                                completion and ghost autosuggestions:
                                "GIT" completes/suggests "git ...",
                                exact-case matches rank first and the
                                candidate's own casing is inserted.
                                Default on; off restores exact-case
                                prefix matching everywhere. */

    /* line editor (JSON: "editor": { "autosuggestions",
       "syntax_highlighting" }) */
    int autosuggestions;   /**< Ghost text from history (suggest.h);
                                default on. Right/End accepts. */
    int syntax_highlighting; /**< Highlight the line being edited
                                (highlight.h); default on. */

    /* listings (JSON: "listing": { "icons", "listing_colors" }) */
    CrushIconMode listing_icons; /**< Icon flavour for `ls` and the
                                candidate listing; default AUTO. An
                                unrecognised "icons" value warns and
                                keeps AUTO, like an unknown theme. */
    int listing_colors;    /**< Colour `ls`/candidates by type on a
                                terminal; default on. $NO_COLOR and
                                TERM=dumb override regardless. */
    int listing_icons_ascii; /**< 1 when icons mode is "ascii": the
                                unicode icon set rendered with the
                                ASCII glyph column (listing.c). */
    int builtin_ls;        /**< Pretty builtin `ls` enabled (JSON
                                "builtin_ls" / listing.enabled);
                                default on. Off delegates to the
                                external ls. */
    int dirs_first;        /**< Group directories first in `ls`
                                (JSON "dirs_first"); default on. */
    int navigation_z;      /**< `z` frecency jumps (JSON
                                "navigation_z" / navigation.z);
                                default on. */
    int export_ls_colors;  /**< Export a generated LS_COLORS when
                                the user has none (JSON
                                "export_ls_colors"); default on. */
    /* Per-category listing colour overrides (JSON, in the listing
       object): colour specs, "" = no override (theme/default and
       $LS_COLORS decide). A set override wins over $LS_COLORS --
       including the LS_COLORS crush itself generated -- so a
       colour chosen in the configurator is the colour `ls` uses. */
    char *listing_color_dir;    /**< "color_dir": directories. */
    char *listing_color_exec;   /**< "color_exec": executables. */
    char *listing_color_link;   /**< "color_link": symlinks. */
    char *listing_color_broken; /**< "color_broken": broken links. */
    char *listing_color_code;   /**< "color_code": code files. */
    char *listing_color_image;  /**< "color_image": images. */
    char *listing_color_archive;/**< "color_archive": archives. */
    char *listing_color_doc;    /**< "color_doc": documents. */

    /* font & terminal (JSON: "font": { "font_family" },
       "terminal": { "integration", "title" },
       "greeting": { "enabled" }) */
    char *font_family;     /**< Preferred font family name recorded
                                by the configurator for terminal
                                snippets; "" when not chosen. The
                                terminal owns the font: this alone
                                changes no rendering. */
    int terminal_integration; /**< OSC 7 / OSC 133 / title
                                (prompt.h); default on,
                                $CRUSH_TERMINAL_INTEGRATION
                                overrides. Flat key
                                "terminal_integration" also works. */
    int terminal_title;    /**< Window title "cwd — crush" when
                                integration is on; default on,
                                $CRUSH_TERMINAL_TITLE overrides.
                                Flat key "terminal_title" too. */
    int greeting_enabled;  /**< One-line greeting at interactive
                                startup; default off,
                                $CRUSH_GREETING overrides. Flat
                                keys "greeting"/"greeting_enabled"
                                also work. */

    /* diagnostics (JSON: "trace") */
    int trace;             /**< Start with --trace diagnostics on; copied
                                into g_trace by config_load(). The
                                `set trace` builtin toggles it live. */
} Config;

/** @brief The live configuration; read freely, write via config_load(). */
extern Config g_cfg;

/**
 * @brief Whether $CRUSH_NO_CONFIG disables configuration.
 * @return 1 only for a non-empty value other than "0": unset, ""
 *         and "0" all mean configuration is enabled. This is the
 *         single definition every module uses (config loading,
 *         prompt, configurator, doctor), so the layers can never
 *         disagree about it.
 */
int config_no_config_env(void);

/**
 * @brief One built-in theme: a name and its seven colours, in the
 *        order cwd, git, ok, error, user, host, time (the order of
 *        the Config colour fields and of the configurator's rows).
 *        color_ghost is deliberately not themed.
 */
typedef struct {
    const char *name;      /**< Theme name, e.g. "dracula". */
    const char *colors[7]; /**< Colour specs (see config_color_escape()). */
} CrushTheme;

/**
 * @brief The built-in theme catalogue: the single source of truth
 *        shared by config.json loading and the configurator.
 * @param count When non-NULL, receives the number of themes.
 * @return Borrowed array of themes; index 0 is "default".
 */
const CrushTheme *crush_themes(int *count);

/**
 * @brief Whether colours may be emitted at all in this process.
 * @return 0 when $NO_COLOR is present (any value, including empty,
 *         per no-color.org) or TERM is "dumb", 1 otherwise. Does
 *         not check isatty(): callers combine this with their own
 *         terminal/auto/always logic (listing.h, editor.h).
 * @note config_color_escape() is defined in terms of this, so the
 *       prompt, listings, highlighting, ghost text and the
 *       configurator can never disagree about NO_COLOR.
 */
int config_colors_enabled(void);

/**
 * @brief Translate a colour spec into an ANSI escape sequence.
 * @param name Colour spec from the config: a basic name ("cyan"),
 *             "bright-cyan", style prefixes ("bold cyan", "dim
 *             white", combinable with spaces or '+'), a hex
 *             truecolor value ("#bd93f9"), or "none"/unknown for
 *             no colour.
 * @param buf Destination buffer; receives "" for no colour.
 * @param bufsz Size of @p buf.
 * @note Honours config_colors_enabled(). Shared by the prompt
 *       builder, the configurator, listings and highlighting so
 *       the four can never disagree about what a colour name means.
 */
void config_color_escape(const char *name, char *buf, size_t bufsz);

/**
 * @brief Fill `g_cfg` with the built-in defaults.
 * @note Safe to call on a zero-initialised or previously filled
 *       `g_cfg`: old strings are freed first, so a reload cycle of
 *       config_defaults() + config_load() does not leak. Defaults
 *       include autosuggestions, syntax highlighting and listing
 *       colours on, icons AUTO and ghost colour "bright-black".
 */
void config_defaults(void);

/**
 * @brief Reset to defaults, apply config.json, then ensure and run
 *        startup.crush (interactive only).
 * @note Self-resetting: config_load() starts by calling
 *       config_defaults() itself, so callers must NOT call
 *       config_defaults() first — a bare config_load() is a full
 *       reload, and deleting a key from config.json undoes its
 *       previous value. Absent config.json is silent; a present
 *       but invalid one warns and leaves the defaults in place.
 *       Also copies `g_cfg.trace` into `g_trace`. Honours
 *       $CRUSH_NO_CONFIG and $CRUSH_CONFIG_DIR (see file brief).
 *       The startup script runs through config_run_startup(), so
 *       `crush reload` re-executes it exactly like a fresh
 *       interactive start, template creation/migration included.
 */
void config_load(void);

/**
 * @brief Free every string owned by `g_cfg` and zero the struct.
 * @note For shutdown and before a from-scratch reload. After this
 *       call, config_defaults() must run before anything reads g_cfg.
 */
void config_free(void);

/**
 * @brief Resolve the configuration directory.
 * @return Newly allocated path ($CRUSH_CONFIG_DIR, else
 *         $XDG_CONFIG_HOME/crush, else ~/.config/crush), owned by
 *         the caller. The directory is not created.
 */
char *config_dir(void);

/* ------------------------------------------------------------------ */
/* startup.crush: creation, migration, execution                       */
/* ------------------------------------------------------------------ */

/**
 * @brief What config_ensure_startup() found or did.
 *
 * Reported so the configurator's startup screen and status line
 * can tell the user the truth ("created", "migrated from
 * config.crush", "legacy config.crush runs first") instead of
 * guessing from file existence.
 */
typedef enum {
    CONFIG_STARTUP_EXISTING = 0, /**< startup.crush already there. */
    CONFIG_STARTUP_CREATED,      /**< Template written just now. */
    CONFIG_STARTUP_MIGRATED,     /**< Copied from config.crush. */
    CONFIG_STARTUP_LEGACY_IGNORED, /**< Both exist; legacy runs
                                        first, then startup.crush
                                        (name kept for compat). */
    CONFIG_STARTUP_DISABLED,     /**< $CRUSH_NO_CONFIG: untouched. */
    CONFIG_STARTUP_FAILED,       /**< Could not create/migrate. */
    CONFIG_STARTUP_MISSING,      /**< Neither file exists (state
                                      query only; ensure creates). */
    CONFIG_STARTUP_LEGACY_ONLY   /**< Only config.crush exists
                                      (state query only; ensure
                                      migrates it). */
} ConfigStartupState;

/**
 * @brief Path of the canonical startup script.
 * @return Newly allocated config_dir() + "/startup.crush", owned
 *         by the caller. The file and directory may not exist yet.
 */
char *config_startup_path(void);

/**
 * @brief Path of the legacy startup script.
 * @return Newly allocated config_dir() + "/config.crush", owned by
 *         the caller. Read only for migration/state reporting;
 *         never written by crush any more.
 */
char *config_legacy_startup_path(void);

/**
 * @brief The commented template written to a fresh startup.crush.
 * @return Borrowed static text, NUL-terminated, ending in a
 *         newline. Do not free or modify.
 * @note The template is documentation, not behaviour: a header
 *       explaining that the file runs on interactive startup and
 *       on `crush reload`, where it lives, and that a legacy
 *       config.crush runs before it; then commented-out
 *       examples (EDITOR export, ll/la/.. and git aliases, a
 *       greeting). It contains no active command and prints
 *       nothing, so a first run is indistinguishable from no file
 *       except that the file now exists to edit. Tests and the
 *       configurator read the template through here so the three
 *       can never drift apart.
 */
const char *config_startup_template(void);

/**
 * @brief Make sure startup.crush exists, creating/migrating it.
 * @param state_out When non-NULL, receives what was found/done:
 *             EXISTING, CREATED, MIGRATED, LEGACY_IGNORED (both
 *             files present; startup.crush kept as-is), DISABLED
 *             or FAILED.
 * @return 0 when startup.crush exists afterwards (already there,
 *         template created, or legacy migrated) or when config is
 *         disabled; -1 on failure, with a `crush: ...` warning
 *         already printed to stderr. Failure is never fatal: the
 *         shell still opens, just without a startup script.
 * @note Does not execute anything. Creates config_dir() and any
 *       missing parents (mode 0755 before umask) and the file
 *       itself with O_CREAT|O_EXCL (mode 0644 before umask), so an
 *       existing startup.crush is never overwritten and two crush
 *       processes starting at once cannot clobber each other; the
 *       loser of the race simply sees CONFIG_STARTUP_EXISTING.
 *       Migration copies config.crush verbatim behind a header
 *       comment naming the source file, through a temporary file
 *       in the same directory renamed into place only if
 *       startup.crush is still absent; a failed migration leaves
 *       no partial startup.crush and leaves config.crush
 *       untouched. A symlinked config.crush is followed and its
 *       target's contents copied; the symlink itself is not
 *       recreated. Honours $CRUSH_NO_CONFIG by doing nothing and
 *       reporting CONFIG_STARTUP_DISABLED. Callers gate on
 *       interactivity: config_load() calls this only for
 *       interactive sessions, the configurator only on demand.
 */
int config_ensure_startup(ConfigStartupState *state_out);

/**
 * @brief Ensure startup.crush exists, then execute the startup
 *        scripts in order: legacy config.crush first (unless
 *        startup.crush is its migrated copy), then startup.crush.
 * @return Status of the last line executed (run_script_file()), 0
 *         when config is disabled or the file could not be
 *         created/read after the warning from
 *         config_ensure_startup(). A failing line does not stop
 *         the following lines, exactly like `source`.
 * @note The caller decides whether running is appropriate at all:
 *       config_load() calls this only when g_interactive, and the
 *       `crush config` builtin calls config_load() (not this
 *       directly) after the configurator saves, so declarative
 *       and executable layers reload together. Lines are not
 *       added to history. If the script runs `exit`, g_should_exit
 *       is set and the caller (crush_main()/the REPL) acts on it
 *       as it already does for config.crush today.
 */
int config_run_startup(void);

/**
 * @brief Report the startup files' state without changing anything.
 * @return CONFIG_STARTUP_EXISTING or CONFIG_STARTUP_LEGACY_IGNORED
 *         when startup.crush is present (the latter when
 *         config.crush is present too), CONFIG_STARTUP_LEGACY_ONLY
 *         when only config.crush is present,
 *         CONFIG_STARTUP_MISSING when neither is, and
 *         CONFIG_STARTUP_DISABLED under $CRUSH_NO_CONFIG. Never
 *         creates, copies or executes; CREATED/MIGRATED/FAILED
 *         are reported only by config_ensure_startup() itself.
 * @note For the configurator's startup screen and the non-tty
 *       `crush config` summary, which must describe the files
 *       without side effects.
 */
ConfigStartupState config_startup_state(void);

#endif /* CRUSH_CONFIG_H */
