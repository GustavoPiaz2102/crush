/**
 * @file configurator.h
 * @brief Interactive personalisation manager (`crush config`).
 *
 * One terminal screen, in the spirit of a plugin/theme manager
 * (fisher) but deliberately simpler: a built-in catalogue of
 * themes, prompt presets and small startup.crush extras ("extras"
 * are managed alias snippets), plus fine-tuning of individual
 * colours, the prompt format/symbol, listing icons and the editor
 * toggles. No browser, no network, no package manager, no files
 * for the user to know about. It opens identically from the
 * command line (`crush config`) and from inside the shell (the
 * `crush config` builtin, builtins.h); the difference is only
 * what the caller does with ConfiguratorResult afterwards.
 *
 * Screens and flow (the design contract for the TUI):
 *  - Home is the catalogue, grouped under non-selectable headers:
 *    Themes, Prompt presets, Extras, then two action rows,
 *    "Fine-tuning..." and "Startup file...". A header shows the
 *    crush name/tagline; a preview card under it always shows the
 *    live prompt (example cwd/git/status values, so it looks the
 *    same inside or outside a repository) and, contextually, a
 *    sample listing line on icon/listing rows and a sample command
 *    line with highlighting and ghost text on editor rows. Moving
 *    the cursor previews themes/presets live; Enter applies AND
 *    saves in one step (an already-installed extra just reports
 *    that in the status line); `r` removes (theme/preset back to
 *    the default, extra snippet deleted). `/` opens a filter:
 *    typing narrows the catalogue by name/description, Enter
 *    applies the selected entry and leaves the filter, Esc clears
 *    it. Applied/installed entries carry a filled badge, available
 *    ones a hollow badge, and the selected row is unmistakable
 *    (cursor glyph plus reverse/bold) even with colours off.
 *  - Fine-tuning edits a draft: prompt format, symbol, the seven
 *    theme colours plus the ghost colour, and toggles for exit
 *    code, git segment, job death reports, completion,
 *    autosuggestions, syntax highlighting and listing colours,
 *    plus the icons cycle (auto -> nerd -> unicode -> none).
 *    Left/right cycles a value in place with live preview;
 *    Enter/Space opens a chooser (palette, format presets,
 *    symbols, icons) or flips a toggle; choosers preview live,
 *    Enter confirms into the draft, Esc reverts, and format/symbol
 *    choosers end with a manual-edit entry. `s` saves the draft;
 *    `q`/Esc with unsaved changes asks first (save / discard /
 *    back), without changes it just goes back or quits.
 *  - Startup file shows the startup.crush path and its state
 *    (config_startup_state(): existing, would be created from the
 *    template, would migrate config.crush, legacy file ignored,
 *    or disabled by $CRUSH_NO_CONFIG). Enter ensures the file
 *    (config_ensure_startup()) and reports what happened. There
 *    is deliberately no built-in text editor and no $EDITOR
 *    launch this cycle; the screen says to edit the file with any
 *    editor and that `crush reload` re-runs it.
 *  - Every screen has a footer with the keys that work there and
 *    a status line that confirms each apply/remove/save (or the
 *    error, staying open). Arrows and j/k move, PgUp/PgDn page,
 *    Home/End jump, Ctrl-C/Ctrl-D quit like `q` (with the same
 *    unsaved-changes prompt). The catalogue and fine-tuning lists
 *    scroll; group headers never take the selection.
 *
 * Look and degradation: alternate screen, hidden cursor except in
 * text edit, rounded box-drawing preview card, accents taken from
 * the live theme colours (the mono theme means no colour except
 * errors and the selection). When icons are "none", TERM=dumb or
 * colours are disabled, decorative glyphs degrade with them:
 * ASCII borders/badges/cursor, no emoji, selection still visible
 * by reverse video. A terminal smaller than about 40x10 shows a
 * plain "terminal too small" message with `q` to quit instead of
 * a garbled layout; resizing redraws at the new size. The
 * terminal (termios, alternate screen, cursor, signal handlers)
 * is restored on every exit path, including signals and atexit(),
 * so returning into a live shell leaves it exactly as found.
 *
 * Persistence: config.json in config_dir() (see config.h; honours
 * $CRUSH_CONFIG_DIR / $XDG_CONFIG_HOME), rewritten with the known
 * keys at their current values — including the new "icons",
 * "listing_colors", "autosuggestions", "syntax_highlighting" and
 * "ghost" keys — plus any unknown keys preserved verbatim, at the
 * top level and nested inside the known objects. The draft,
 * saved snapshot and rollback therefore cover every Config field
 * the TUI can touch; a field the TUI does not know must still
 * survive a save through unknown-key preservation. Extras live in
 * startup.crush inside marker comments
 * (`# >>> crush config: <id> >>>` ... `# <<< ... <<<`), so
 * installing/removing one never touches the rest of the file, and
 * extra ids never change (the historical `atalhos-git` id
 * included). Installing an extra first ensures startup.crush
 * (template or migration, config.h) and only then appends the
 * block; removing one never creates the file. The user's own
 * startup.crush content is never rewritten, and config.crush is
 * never written at all any more.
 *
 * Implementation notes: raw termios + ANSI only (no ncurses), the
 * same approach as editor.c. The draft is applied to g_cfg on
 * every change so previews are truthful, and rolled back to the
 * last saved snapshot when the user quits without saving, so the
 * calling process never keeps state that is not on disk.
 */
#ifndef CRUSH_CONFIGURATOR_H
#define CRUSH_CONFIGURATOR_H

/**
 * @brief What a configurator session changed, for the caller.
 *
 * The `crush config` builtin reloads the shell through
 * config_load() when either flag is set (builtins.h), so saved
 * themes/icons/toggles and freshly installed extra aliases are
 * live immediately; the command-line `crush config` ignores the
 * result because the process is about to exit. Flags are set the
 * moment a save lands on disk, so a session that applied a theme,
 * then failed a later save, still reports config_saved.
 */
typedef struct {
    int config_saved;   /**< config.json was written (theme, preset
                             or fine-tuning save, including a
                             removal back to the default). */
    int extras_changed; /**< A startup.crush extra block was
                             installed or removed. */
} ConfiguratorResult;

/**
 * @brief Run the interactive configurator until the user quits.
 * @param result When non-NULL, zeroed first, then filled with what
 *             the session saved (see ConfiguratorResult). May be
 *             NULL when the caller does not care.
 * @return 0 on a clean exit (saved or not), 1 when the UI could
 *         not open — stdin/stdout is not a terminal, TERM=dumb, or
 *         the process is not in the terminal's foreground process
 *         group (pipeline/background/redirection from inside the
 *         shell) — or when saving failed and the user quit anyway.
 *         When the UI cannot open for lack of a terminal, a
 *         summary of the current configuration is printed instead
 *         (theme, format, symbol, colours including ghost, every
 *         toggle, icons, listing colours, startup.crush path and
 *         state, installed extras); the foreground-group refusal
 *         prints only the reason, since a summary into a pipe
 *         would corrupt the pipeline's output.
 * @note Assumes config_load() has run: the starting draft is the
 *       live configuration (g_cfg). Unsaved changes are rolled
 *       back into g_cfg before returning, so the calling process
 *       keeps the saved state. Never creates or runs
 *       startup.crush on entry; creation happens only when an
 *       extra is installed or the user confirms on the startup
 *       screen, so `crush config` from the command line stays
 *       side-effect-free until the user acts.
 */
int configurator_run_ex(ConfiguratorResult *result);

/**
 * @brief Run the configurator, ignoring what it changed.
 * @return As configurator_run_ex().
 * @note Compatibility wrapper for the command-line entry point;
 *       the `crush config` builtin uses configurator_run_ex() so
 *       it knows whether to reload the live shell.
 */
int configurator_run(void);

#endif /* CRUSH_CONFIGURATOR_H */
