/**
 * @file history.h
 * @brief Command history: in-memory list plus file persistence.
 *
 * The history module owns the list; the line editor (editor.h)
 * navigates it with the arrow keys and the `history` builtin prints
 * it. Entries are stored oldest-first, capped at
 * `g_cfg.history_max`, and persisted one command per line to
 * `g_cfg.history_file` (default ~/.local/share/crush/history).
 *
 * Typical lifecycle in main(): history_load() once at startup,
 * history_add() for each non-empty interactive line, history_save()
 * at exit. Non-interactive modes (script, -c) neither load nor save.
 *
 * Autosuggestions (suggest.h) read this list through
 * history_count()/history_get(), most recent first; no separate
 * index is kept, so a line added this session can be suggested
 * back immediately.
 */
#ifndef CRUSH_HISTORY_H
#define CRUSH_HISTORY_H

/**
 * @brief Load history from the configured file into memory.
 * @note Missing file is not an error (first run). At most
 *       `g_cfg.history_max` most recent entries are kept. Replaces
 *       any entries already in memory. Call after config_load().
 */
void history_load(void);

/**
 * @brief Write the in-memory history back to the configured file.
 * @note Creates parent directories as needed. Failures are reported
 *       to stderr but are not fatal to the shell.
 */
void history_save(void);

/**
 * @brief Record one command line.
 * @param line Line as typed, without the trailing newline.
 * @note Empty and whitespace-only lines are ignored, as is a line
 *       identical to the previous entry when
 *       `g_cfg.history_ignore_dups` is on. The oldest entries are
 *       dropped once `g_cfg.history_max` is exceeded. The string
 *       is copied; the caller keeps its own.
 */
void history_add(const char *line);

/**
 * @brief Print the history, numbered from 1, oldest first.
 * @note Backs the `history` builtin; prints to stdout.
 */
void history_print(void);

/**
 * @brief Number of entries currently held.
 * @return Entry count, 0 when empty.
 */
int history_count(void);

/**
 * @brief Fetch one entry by position.
 * @param index 0-based position, 0 = oldest.
 * @return Borrowed entry text, or NULL when @p index is out of
 *         range. Invalidated by history_add()/history_clear().
 * @note The line editor uses this for Up/Down navigation.
 */
const char *history_get(int index);

/**
 * @brief Forget every entry (the `history clear` builtin).
 * @note Memory only; the file is updated on the next history_save().
 */
void history_clear(void);

/**
 * @brief Free the in-memory history (shell shutdown).
 * @note Does not save; call history_save() first if wanted.
 */
void history_free(void);

#endif /* CRUSH_HISTORY_H */
