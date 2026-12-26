/**
 * @file listing.h
 * @brief Pretty directory listings: the `ls` builtin and the shared
 *        icon/colour vocabulary for every file listing in crush.
 *
 * One classifier and one style table serve three surfaces, so they
 * can never disagree about what a folder or a `.png` looks like:
 *  - the `ls` builtin (listing_run(), dispatched from builtins.h);
 *  - the line editor's Tab-candidate listing (editor.h), through
 *    listing_format_candidate();
 *  - the configurator's icon/listing preview (configurator.h),
 *    through listing_style() / listing_format_name().
 *
 * Icons come in three flavours (CrushIconMode, config.h): Nerd Font
 * glyphs, a Unicode fallback for terminals without a Nerd Font
 * (plus an ascii column for icons.mode "ascii"), and none. "auto"
 * resolves to Nerd Font only when a Nerd Font is actually
 * installed in the usual font directories (cached filename scan;
 * $CRUSH_NERD_FONT=1/0 forces the answer), otherwise to the
 * unicode set, so a fresh user never sees tofu boxes. An explicit
 * choice ($CRUSH_ICONS, icons.mode, the configurator glyph test)
 * always wins over auto; `ls --icons=...` overrides per call.
 * Colours are colour specs in the config_color_escape() vocabulary
 * (config.h); $NO_COLOR and TERM=dumb always win over every
 * "always" flag below.
 *
 * The `ls` builtin, deliberately a friendly subset of GNU ls:
 *
 *     ls [-aAlFph1rtS] [--color=auto|always|never]
 *        [--icons=auto|nerd|unicode|none]
 *        [--group-directories-first] [--no-group-directories-first]
 *        [--help] [--] [file ...]
 *
 *  - No operand lists `.`. File operands print first, then each
 *    directory operand; several directory operands get `name:`
 *    headers separated by blank lines, a lone directory does not.
 *    A symlink-to-directory operand lists the target's contents,
 *    except under `-l`/`-d`, which list the link itself.
 *  - Dotfiles are hidden unless `-a` (also `.`/`..`) or `-A`.
 *    Sorting is by name, case-insensitive with byte-wise ties;
 *    `-t` newest first, `-S` largest first, `-r` reverses, and
 *    --group-directories-first floats directories to the top
 *    within the chosen sort. `-d` lists directory operands
 *    themselves instead of their contents.
 *  - On a terminal: a column grid (row-major reading order, cell
 *    width from the widest entry), icons and colours by type, a
 *    trailing `/` on directories. `-1` forces one per line, `-F`
 *    adds the classic `/ * @ | =` indicators, `-p` only `/`.
 *  - `-l` is one entry per line: permissions, owner, size (bytes,
 *    or human-readable with `-h`), date (`%b %e %H:%M`, or the year
 *    for entries older than six months / in the future), then the
 *    icon and name, with `-> target` for symlinks. There is no
 *    link count, group or `total` line; that is deliberate.
 *  - When stdout is not a terminal (pipe, redirection, pipeline
 *    stage) the output is plain: one name per line, no icons, no
 *    colours, no trailing slash unless `-F`/`-p` asked for it, so
 *    scripts parsing `ls` keep working. `--color=always` and an
 *    explicit `--icons=nerd|unicode` force the pretty form anyway;
 *    the "icons" config key alone never forces icons into a pipe.
 *  - Names with control characters render those bytes as `?` in
 *    the pretty form; the plain form prints names raw, byte for
 *    byte. Hidden entries are dimmed in the pretty form.
 *  - Exit status: 0 when everything listed, 1 when some operand
 *    could not be accessed (the rest still list, each failure is
 *    reported as `crush: ls: cannot access 'x': <strerror>`), 2
 *    for a usage error. Unsupported options (including `-R` and
 *    GNU long options not listed above) are usage errors, never
 *    silently ignored; `/usr/bin/ls` remains available by path, and
 *    `alias ls='/usr/bin/ls'` in startup.crush restores it wholesale
 *    (alias expansion runs before builtin dispatch).
 *
 * Classification (listing_classify()) is by lstat type first, then
 * by well-known file name, then by extension (case-insensitive):
 *  - archive:  tar gz bz2 xz zst 7z zip rar lz4 tgz
 *  - image:    png jpg jpeg gif webp svg ico bmp tif tiff avif
 *  - audio:    mp3 flac ogg wav m4a opus aac
 *  - video:    mp4 mkv webm mov avi m4v
 *  - document: pdf md txt rst doc docx odt epub tex
 *  - code:     c h cc cpp cxx hpp rs go py js ts jsx tsx java rb
 *              php lua sh bash zsh fish crush html css scss sql
 *  - config:   json toml yaml yml ini cfg conf env properties
 *  - data:     csv tsv db sqlite log bin dat
 *  - well-known names beat extensions: README*, LICENSE* and
 *    COPYING*, Makefile, Dockerfile, .gitignore, .env*, *.lock,
 *    and package
 *    manifests (package.json, Cargo.toml, go.mod, pyproject.toml).
 * An executable regular file is LISTING_EXECUTABLE unless a
 * well-known name or a media/archive extension claims it first, so
 * a +x `photo.png` still looks like a photo and a +x `deploy.sh`
 * looks like code; a plain +x binary gets the executable style.
 *
 * Well-known directories get their own icon (and mostly their own
 * colour) in listing_style(): `.git`, `.github`, `src`, `include`,
 * `docs`/`doc`, `tests`/`test`, `build`/`target`/`dist`,
 * `node_modules`, `bin`, `lib`, `.config`, `.cache`, `.local`,
 * `Documents`, `Downloads`, `Pictures`, `Music`, `Videos`,
 * `Desktop`, and the user's home directory itself when the path
 * given is exactly home_dir(). Matching is by basename and
 * case-sensitive, except the capitalised XDG user folders, which
 * also match lowercase.
 */
#ifndef CRUSH_LISTING_H
#define CRUSH_LISTING_H

#include "complete.h" /* CompletionKind, for listing_format_candidate() */
#include "config.h"   /* CrushIconMode, colour specs */

#include <stddef.h>
#include <sys/types.h> /* mode_t */

/**
 * @brief What a directory entry is, for icon/colour purposes.
 *
 * The file-type kinds (directory, symlink, fifo, ...) come from
 * lstat(); the rest refine regular files by name/extension. The
 * numeric values are not persisted anywhere; do not rely on them.
 */
typedef enum {
    LISTING_UNKNOWN = 0, /**< Stat failed or type unrecognised. */
    LISTING_DIRECTORY,   /**< Directory (see known-folder styles). */
    LISTING_FILE,        /**< Plain regular file. */
    LISTING_EXECUTABLE,  /**< Regular file with any execute bit. */
    LISTING_SYMLINK,     /**< Symlink whose target exists. */
    LISTING_BROKEN_SYMLINK, /**< Symlink whose target is missing. */
    LISTING_FIFO,        /**< Named pipe. */
    LISTING_SOCKET,      /**< Unix socket. */
    LISTING_DEVICE,      /**< Block or character device. */
    LISTING_ARCHIVE,     /**< tar/zip/... (see file brief). */
    LISTING_IMAGE,       /**< png/jpg/... */
    LISTING_AUDIO,       /**< mp3/flac/... */
    LISTING_VIDEO,       /**< mp4/mkv/... */
    LISTING_DOCUMENT,    /**< pdf/md/txt/... */
    LISTING_CODE,        /**< Source code by extension. */
    LISTING_CONFIG,      /**< json/toml/yaml/... and dotfile configs. */
    LISTING_DATA         /**< csv/db/log/... */
} ListingKind;

/**
 * @brief Resolved icon + colour for one entry.
 *
 * Borrowed static storage: never free or modify. `icon` is ""
 * when icons are off; when present it carries no trailing space
 * (renderers add exactly one). `color` is a colour spec for
 * config_color_escape(), never NULL ("none" means uncoloured).
 */
typedef struct {
    const char *icon;  /**< Icon glyph, or "" for no icon. */
    const char *color; /**< Colour spec (config.h vocabulary). */
    int icon_width;    /**< Terminal columns @ref icon occupies
                            (utf8_width()); 0 when icon is "". */
} ListingStyle;

/**
 * @brief When `ls` colours its output (`--color=`).
 *
 * AUTO colours only a terminal (and only when g_cfg.listing_colors
 * and config_colors_enabled() allow); ALWAYS also colours pipes
 * and redirections; NEVER never colours. $NO_COLOR / TERM=dumb
 * override even ALWAYS, via config_color_escape().
 */
typedef enum {
    LISTING_COLOR_AUTO = 0, /**< Colour a terminal only. */
    LISTING_COLOR_ALWAYS,   /**< Colour even into pipes/files. */
    LISTING_COLOR_NEVER     /**< Never colour. */
} ListingColorMode;

/**
 * @brief Parsed `ls` options (see the file brief for the flags).
 *
 * Zero-initialise, then listing_parse_args() fills it; the defaults
 * a zeroed struct represents are: no -a/-A/-l/-1/-F/-p/-h/-r/-t/-S,
 * name sort, directories not grouped, colour auto, icons taken
 * from g_cfg.listing_icons (icons_explicit == 0).
 */
typedef struct {
    int all;           /**< -a: include dotfiles, `.` and `..`. */
    int almost_all;    /**< -A: include dotfiles except `.`/`..`. */
    int long_format;   /**< -l: permissions/owner/size/date lines. */
    int one_per_line;  /**< -1: no column grid. */
    int classify;      /**< -F: append / * @ | = indicators. */
    int slash_dirs;    /**< -p: append `/` to directories only. */
    int human;         /**< -h: human-readable sizes under -l. */
    int reverse;       /**< -r: reverse the sort. */
    int sort_time;     /**< -t: newest mtime first. */
    int sort_size;     /**< -S: largest size first. */
    int dirs_first;    /**< --group-directories-first. */
    int directory;     /**< -d: list operands, not contents. */
    ListingColorMode color; /**< --color= mode; default AUTO. */
    CrushIconMode icons;    /**< --icons= mode, or the config value
                                 when @ref icons_explicit is 0. */
    int icons_explicit;     /**< 1 when --icons= was given; only an
                                 explicit nerd/unicode forces icons
                                 into a pipe (see file brief). */
    int help;          /**< --help was given; listing_run() prints
                            usage to stdout and returns 0. */
} ListingOptions;

/**
 * @brief Classify one entry from its name and stat modes.
 * @param name Entry name or path; only the basename is matched
 *             against well-known names/extensions. Must not be NULL.
 * @param lmode st_mode from lstat(), or 0 when unknown/stat failed
 *              (then only name/extension rules apply).
 * @param target_mode st_mode from stat() following symlinks, or 0
 *              when @p lmode is not a symlink or the target does
 *              not exist. A symlink with target_mode == 0 is
 *              LISTING_BROKEN_SYMLINK; a symlink to a directory is
 *              still LISTING_SYMLINK (the link is what is listed),
 *              and renderers take its trailing `/` from the target.
 * @return The entry's kind; LISTING_UNKNOWN only when nothing at
 *         all is known about it. Pure: no filesystem access, so
 *         callers stat once and classify many times.
 */
ListingKind listing_classify(const char *name, mode_t lmode,
                             mode_t target_mode);

/**
 * @brief Icon and colour for an entry of a given kind.
 * @param kind Kind from listing_classify() (or a completion kind
 *             already mapped by listing_format_candidate()).
 * @param path_or_name Entry path or bare name; the basename selects
 *             well-known folder/file styles, and an absolute path
 *             equal to home_dir() selects the home style. May be
 *             NULL, meaning "no name-based override".
 * @param icons Icon flavour; CRUSH_ICONS_AUTO is resolved through
 *             listing_resolve_icons() first.
 * @return Borrowed static style; do not free or modify. The same
 *         (kind, name, icons) triple always yields the same style,
 *         which is what keeps `ls`, candidate listing and the
 *         configurator preview in agreement. Hidden-name dimming
 *         is a renderer rule, not part of the style (see brief).
 */
const ListingStyle *listing_style(ListingKind kind,
                                  const char *path_or_name,
                                  CrushIconMode icons);

/**
 * @brief Resolve CRUSH_ICONS_AUTO to a concrete icon flavour.
 * @param configured The configured mode (g_cfg.listing_icons, or a
 *             --icons= value). Non-AUTO values pass through,
 *             except that $CRUSH_ICONS (nerd|unicode|none) wins
 *             over the config key; it does not win over an explicit
 *             --icons= flag, which the caller passes already
 *             resolved by only calling this for config values.
 * @return NERD, UNICODE or NONE, never AUTO: $CRUSH_ICONS first,
 *         then @p configured, then the auto rule — NONE when TERM
 *         is unset or "dumb" or the locale is not UTF-8, UNICODE
 *         on the Linux console, NERD only when a Nerd Font is
 *         installed (see the file brief), UNICODE otherwise.
 *         Does not check isatty(): whether
 *         icons appear in a pipe is listing_run()'s decision.
 */
CrushIconMode listing_resolve_icons(CrushIconMode configured);

/**
 * @brief Format one entry name with icon, colour and indicator.
 * @param name Display name (basename, already unescaped by the
 *             caller if it came from completion); borrowed.
 * @param path Full path for known-folder/home matching, or NULL to
 *             match on @p name alone; borrowed.
 * @param kind The entry's kind.
 * @param icons Icon flavour (AUTO is resolved internally).
 * @param use_color 1 to wrap icon+name in the style colour (and
 *             dim hidden names), 0 for plain text. Callers combine
 *             isatty(), g_cfg.listing_colors and
 *             config_colors_enabled() into this flag.
 * @param indicator Trailing indicator character ('/', '*', '@',
 *             '|', '=') or 0 for none; appended after the name,
 *             inside the colour.
 * @param display_width When non-NULL, receives the visible column
 *             count of the result (icon + space + name + indicator,
 *             escapes excluded) for grid/padding maths.
 * @return Newly allocated string, owned by the caller: `icon name/`
 *         with exactly one space after a present icon, colour
 *         escapes around the whole, reset at the end. Control
 *         bytes in @p name are rendered as `?` whenever icons or
 *         colour are on; with both off the name is copied raw.
 */
char *listing_format_name(const char *name, const char *path,
                          ListingKind kind, CrushIconMode icons,
                          int use_color, int indicator,
                          int *display_width);

/**
 * @brief Format one Tab-completion candidate for the listing.
 * @param candidate Candidate replacement text as produced by
 *             complete_line() (may be an escaped path); borrowed.
 *             Used for classification and known-folder matching.
 * @param display Text to show (usually the basename of
 *             @p candidate); borrowed, or NULL to show
 *             @p candidate itself.
 * @param kind What the candidate is (complete.h). DIRECTORY/FILE
 *             candidates are refined through listing_classify()
 *             (a FILE candidate is stat'ed once so executables,
 *             symlinks and media get their real style; a trailing
 *             `/` means directory even without stat). COMMAND,
 *             BUILTIN, ALIAS, VARIABLE, JOB and SUBCOMMAND get
 *             their own fixed icon/colour so a mixed listing reads
 *             at a glance.
 * @param icons Icon flavour (AUTO is resolved internally).
 * @param use_color As listing_format_name().
 * @param display_width As listing_format_name().
 * @return Newly allocated string, owned by the caller, in the same
 *         `icon name` shape as listing_format_name(). Directory
 *         candidates keep their trailing `/`.
 */
char *listing_format_candidate(const char *candidate,
                               const char *display,
                               CompletionKind kind,
                               CrushIconMode icons, int use_color,
                               int *display_width);

/**
 * @brief Parse `ls` arguments into options and operands.
 * @param argv Expanded, NULL-terminated arguments; argv[0] is "ls".
 *             Borrowed; strings are not modified.
 * @param argc Number of arguments, including argv[0].
 * @param opts Receives the options; zeroed first by this function,
 *             with icons seeded from g_cfg.listing_icons.
 * @param operands Receives the operand paths (copies, owned by the
 *             vector; release with sv_free()). Previous contents
 *             are released first, so pass a zeroed or reused StrVec.
 *             Empty means "list `.`", which listing_run() supplies.
 * @return 0 on success (including --help, reported via opts->help),
 *         -1 on a usage error, with `crush: ls: ...` and a short
 *         usage already printed to stderr. Combined short flags
 *         (`-la`) and `--` are supported; a lone `-` is an operand.
 */
int listing_parse_args(char **argv, int argc, ListingOptions *opts,
                       StrVec *operands);

/**
 * @brief Run the `ls` builtin.
 * @param argv Expanded, NULL-terminated arguments; argv[0] is "ls".
 *             Borrowed, as run_builtin() receives them.
 * @param argc Number of arguments, including argv[0].
 * @return Exit status per the file brief: 0, 1 (some operand
 *         inaccessible) or 2 (usage error). Output goes to the
 *         current stdout, errors to stderr; whether stdout is a
 *         terminal decides the pretty/plain form, so the same
 *         code serves the in-process builtin and the forked
 *         pipeline/background child (exec.h).
 * @note Reads g_cfg.listing_icons / g_cfg.listing_colors for the
 *       defaults; never modifies shell state, so it is safe in a
 *       child and needs no save/restore in-process.
 */
int listing_run(char **argv, int argc);

#endif /* CRUSH_LISTING_H */
