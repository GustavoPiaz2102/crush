/**
 * @file editor.h
 * @brief Interactive line editor: raw-mode editing, history, Tab,
 *        autosuggestions and syntax highlighting.
 *
 * A small self-contained editor (no readline dependency) used only
 * when stdin is a terminal; otherwise editor_readline() falls back
 * to plain getline() so pipes and scripts behave normally.
 *
 * Keys:
 *  - printable text inserts at the cursor; Backspace/Delete erase
 *  - Left/Right/Home/End and Ctrl-A/Ctrl-E move; Ctrl-K kills to
 *    end of line, Ctrl-U kills the whole line, Ctrl-W kills the
 *    previous word, Ctrl-L redraws with a cleared screen
 *  - Up/Down walk the history (history.h), preserving the line
 *    being edited when returning to the bottom
 *  - Tab completes via complete.h: first Tab inserts the common
 *    prefix, a second Tab lists the candidates — pretty, with the
 *    icons/colours of listing.h (listing_format_candidate()) when
 *    the terminal and config allow, plain otherwise; the column
 *    maths use the formatted display width, never byte length
 *  - Ctrl-C abandons the line (EDITOR_INTERRUPTED), Ctrl-D on an
 *    empty line is EOF (EDITOR_EOF); Enter accepts the line
 *  - Ctrl-Z suspends the shell (terminal restored first); a bare
 *    Esc is ignored rather than eating the next keystroke
 *  - bracketed paste (ESC[200~ ... ESC[201~) inserts the pasted
 *    text as one edit; pasted newlines do not accept the line
 *
 * Autosuggestions (suggest.h): while editing the current line
 * (not browsing history, not a `> ` continuation), the suggested
 * history entry from suggest_ghost_line() is drawn with its
 * suffix after the cursor in g_cfg.color_ghost. It is display
 * only — never part of the buffer, its length or the cursor
 * maths — and is recomputed after every edit. Matching is
 * smart-case when g_cfg.case_insensitive_completion is on:
 * typing `GIT` shows `git` plus the ghost suffix, in the entry's
 * own casing, and acceptance installs that casing for the whole
 * line. Right arrow and End accept the whole suggestion, cursor
 * to the new end, but only when a ghost is actually showing
 * (cursor already at the end); otherwise they move as usual.
 * Ctrl-E mirrors End and Ctrl-F mirrors Right, including
 * acceptance; Alt-Right/Alt-F accept one word of the suggestion.
 * Enter runs the typed line only, Tab completes the typed line
 * only, and any other key simply edits and recomputes. No ghost
 * is shown when g_cfg.autosuggestions is off, stdout is not a
 * terminal, or colours are disabled (config_colors_enabled()).
 *
 * Syntax highlighting (highlight.h): when g_cfg.syntax_highlighting
 * is on, stdout is a terminal and colours are enabled, each
 * refresh renders the buffer through highlight_render() with both
 * check flags, then the ghost text, then repositions the cursor
 * by visible width. Highlighting and ghost text compose in that
 * order and neither changes the buffer's bytes. Both are skipped
 * wholesale — plain buffer, no ghost — when disabled, so the
 * editor's behaviour without them is exactly the old editor.
 *
 * The prompt may contain \001..\002 markers around colour escapes
 * (see prompt.h); they are honoured for cursor maths and stripped
 * before printing when stdout is not a terminal. The redraw is
 * wrap-safe: it tracks the rows the prompt, buffer and ghost
 * occupy at the current terminal width and repositions the cursor
 * by visible width, including across resizes. A SIGHUP/SIGTERM
 * arriving mid-edit ends the read as EDITOR_EOF without accepting
 * or running the typed line (g_terminate_sig, crush.h).
 */
#ifndef CRUSH_EDITOR_H
#define CRUSH_EDITOR_H

/**
 * @brief How an editor_readline() call ended.
 *
 * The REPL distinguishes these because each means something
 * different: run the line, exit the shell, or just reprompt with
 * `g_last_status` set to 130 (128 + SIGINT).
 */
typedef enum {
    EDITOR_OK,          /**< A line was accepted with Enter. */
    EDITOR_EOF,         /**< Ctrl-D on an empty line, or stdin closed. */
    EDITOR_INTERRUPTED  /**< Ctrl-C: line abandoned, nothing to run. */
} EditorResult;

/**
 * @brief Prepare the editor (save terminal state, install handlers).
 * @note Call once before the REPL loop, after config_load(). A
 *       no-op when stdin is not a terminal.
 */
void editor_init(void);

/**
 * @brief Restore the terminal to its original mode.
 * @note Call at shell exit and before running external commands if
 *       the editor left the terminal in raw mode; safe to call
 *       when editor_init() was a no-op. Also registered with
 *       atexit() by editor_init() so the terminal is never left raw.
 *       editor_readline() already restores the terminal before
 *       returning each line, which is what lets builtins such as
 *       `crush config` take over the terminal safely.
 */
void editor_shutdown(void);

/**
 * @brief Read one edited line from the user.
 * @param prompt Prompt to display, as built by build_prompt();
 *               borrowed, may be "" but not NULL.
 * @param result Receives how the call ended; must not be NULL.
 * @return Newly allocated line without the trailing newline, owned
 *         by the caller, when *result is EDITOR_OK. NULL for
 *         EDITOR_EOF and EDITOR_INTERRUPTED. An accepted
 *         autosuggestion is part of the returned line; an
 *         unaccepted ghost never is.
 * @note The line is NOT added to history here; the caller decides
 *       (typically history_add() for non-empty lines), which keeps
 *       startup.crush and pasted blocks out of history if wanted.
 *       When stdin is not a terminal this is a plain getline():
 *       no prompt, highlighting or ghost text, and EOF maps to
 *       EDITOR_EOF.
 */
char *editor_readline(const char *prompt, EditorResult *result);

#endif /* CRUSH_EDITOR_H */
