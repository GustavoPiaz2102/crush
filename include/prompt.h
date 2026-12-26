/**
 * @file prompt.h
 * @brief The dynamic interactive prompt.
 *
 * Built fresh before every line from `g_cfg` (config.h).
 * Placeholders: `{cwd}` (current directory, $HOME abbreviated to
 * `~`, in `color_cwd`), `{cwd_short}`, `{git}` (`(branch)` inside
 * a git work tree, omitted outside one or when `show_git` is
 * off), `{git_status}`, `{venv}`, `{distro}`/`{os}` (the distro
 * logo glyph in its brand colour, degrading with the icon mode;
 * with the stock format it leads the prompt automatically),
 * `{distro_name}`, `{cwd_icon}`, `{user}`, `{host}`, `{time}`,
 * `{status}` (the symbol, in `color_ok`/`color_err`),
 * `{exit_code}`, `{duration}`, `{jobs}` and `{newline}`. A
 * placeholder that expands to nothing swallows one neighbouring
 * space. Automatic `took Ns` / `[code]` prefixes and the closing
 * arrow appear unless the format places the corresponding
 * placeholder itself.
 *
 * This header also declares the terminal-integration entry
 * points (OSC 7 / OSC 133 / window title) and the optional
 * greeting line, defined in prompt.c and called by the REPL and
 * the editor; they are gated on an interactive tty session, the
 * `terminal.integration` / `terminal.title` / `greeting.enabled`
 * config keys (read by prompt.c) and a non-dumb TERM, and emit
 * nothing in scripts, `-c` or pipes.
 *
 * Non-printing sequences (ANSI colours) are wrapped in \001..\002
 * markers so the line editor can compute the visible width; see
 * prompt_display_width().
 */
#ifndef CRUSH_PROMPT_H
#define CRUSH_PROMPT_H

/**
 * @brief Build the prompt string for the next input line.
 * @param last_duration_s Wall-clock seconds the previous command
 *                        took; 0 (or negative) before the first one.
 * @return Newly allocated prompt, owned by the caller, ready to hand
 *         to editor_readline(). Contains \001..\002 markers around
 *         colour escapes.
 */
char *build_prompt(double last_duration_s);

/**
 * @brief Visible width of a prompt built by build_prompt().
 * @param prompt Prompt string, possibly with \001..\002 markers.
 * @return Number of terminal columns the prompt occupies: marker
 *         spans and ANSI escapes count as zero, wide glyphs count
 *         two and combining marks zero (see utf8_width()). Only
 *         the last line counts when the prompt contains a newline.
 */
int prompt_display_width(const char *prompt);

/**
 * @brief Whether terminal integration may emit anything now.
 * @return 1 only in an interactive session with a tty stdout, a
 *         non-dumb TERM and integration enabled in the config
 *         (default on; $CRUSH_TERMINAL_INTEGRATION overrides).
 */
int crush_terminal_integration_enabled(void);

/** @brief OSC 7 (cwd), OSC 133;A and the window title, before a prompt. */
void crush_terminal_before_prompt(void);

/** @brief OSC 133;B: input starts here (after the prompt). */
void crush_terminal_input_start(void);

/** @brief OSC 133;C: a command is about to run. */
void crush_terminal_command_start(void);

/**
 * @brief OSC 133;D;<status>: the command finished.
 * @param status The finished command's exit status.
 */
void crush_terminal_command_done(int status);

/**
 * @brief One-line greeting when `greeting.enabled` is on.
 * @return Newly allocated line owned by the caller, or NULL when
 *         the greeting is off (the default) or the session is
 *         not an interactive tty. $CRUSH_GREETING overrides.
 */
char *crush_greeting_line(void);

#endif /* CRUSH_PROMPT_H */
