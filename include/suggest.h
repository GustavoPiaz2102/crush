/**
 * @file suggest.h
 * @brief Fish-style autosuggestions: ghost text from history.
 *
 * As the user types, a history entry that starts with the line
 * typed so far is offered as dim "ghost text" after the cursor.
 * Right arrow or End accepts the whole suggestion; anything else
 * edits the typed line and the suggestion is recomputed. This
 * module is only the pure lookup — rendering, key handling and
 * the accept action live in the line editor (editor.h), which
 * owns the buffer the ghost text must never become part of until
 * accepted.
 *
 * Lookup rules (suggest_ghost_line()):
 *  - Only at the end of the line: a cursor mid-line suggests
 *    nothing, because the ghost would have to overwrite real text.
 *  - The typed line must be a strict prefix of the history entry;
 *    an exact match is skipped and the search continues to older
 *    entries, so typing `git` with `git` newest and `git status`
 *    older still suggests ` status`.
 *  - Matching is smart-case when
 *    g_cfg.case_insensitive_completion is on (the default):
 *    typing `GIT` or `Git` suggests `git status`. Exact-case
 *    prefix matches rank first — an older exact match beats a
 *    newer case-insensitive one — and the most recent entry wins
 *    within each tier. With the option off, only exact-case
 *    prefixes match, as before.
 *  - Entries containing a newline are skipped (a multiline ghost
 *    would break the editor's redraw and accepting half a logical
 *    line would be a surprise).
 *  - An empty or whitespace-only line suggests nothing; a line
 *    ending in a space may suggest the next word (`git ` ->
 *    `status`), matching fish.
 *
 * The lookup returns the whole history entry, not just the suffix
 * after the typed line: for a case-insensitive match the typed
 * prefix differs from the entry's own casing, and both the
 * display and acceptance must use the entry's casing for the
 * whole line (typing `GIT` shows `git` + ghost ` status`, and
 * accepting yields `git status`, never `GIT status`).
 *
 * The editor shows a suggestion only when g_cfg.autosuggestions
 * is on, stdout is a terminal, colours are enabled
 * (config_colors_enabled() — uncoloured ghost text would be
 * indistinguishable from typed text), the user is editing the
 * current line rather than browsing history with Up/Down, and it
 * is the first physical line (not a `> ` continuation). Enter
 * always runs the typed line only, never the ghost. Tab still
 * completes the typed line; the ghost plays no part in it.
 */
#ifndef CRUSH_SUGGEST_H
#define CRUSH_SUGGEST_H

/**
 * @brief History entry to offer as ghost text for the edited line.
 * @param line Line as typed so far, NUL-terminated, no newline.
 *             Borrowed; must not be NULL.
 * @param cursor Byte offset of the cursor within @p line
 *             (0..strlen(line)). Anything but the end of the line
 *             yields NULL.
 * @return Newly allocated copy of the whole history entry, owned
 *         by the caller, or NULL when there is no suggestion.
 *         The entry is strictly longer than @p line, starts with
 *         it exactly or (when case-insensitive matching is on)
 *         case-insensitively, and never contains a newline. The
 *         ghost suffix to draw after the cursor is the part past
 *         strlen(@p line); the part before it is the entry's own
 *         casing of the typed prefix, which the editor displays
 *         in place of the typed bytes and acceptance installs.
 * @note Pure lookup over history_get()/history_count() and
 *       g_cfg.case_insensitive_completion: it does not consult
 *       g_cfg.autosuggestions or the terminal, so it is
 *       unit-testable with a seeded history. The editor decides
 *       whether a returned entry is actually shown (see the file
 *       brief) and frees it after every redraw/accept.
 */
char *suggest_ghost_line(const char *line, int cursor);

#endif /* CRUSH_SUGGEST_H */
