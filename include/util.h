/**
 * @file util.h
 * @brief Allocation helpers and small containers used by every module.
 *
 * Ownership conventions used across the whole project:
 *  - Functions returning `char *` / `void *` hand ownership to the caller,
 *    who must `free()` it, unless the documentation says "borrowed".
 *  - `StrVec` / `StrBuf` own their buffers; release them with
 *    `sv_free()` / `sb_free()` (or steal the buffer, see `sb_steal()`).
 *  - The `x*` allocators never return NULL: on out-of-memory they print
 *    an error and exit the process, so callers need no NULL checks.
 */
#ifndef CRUSH_UTIL_H
#define CRUSH_UTIL_H

#include <stddef.h>

/* ------------------------------------------------------------------ */
/* Checked allocation                                                  */
/* ------------------------------------------------------------------ */

/**
 * @brief malloc() that aborts the shell on failure.
 * @param n Number of bytes; 0 is treated as 1.
 * @return Pointer to uninitialised memory, owned by the caller.
 */
void *xmalloc(size_t n);

/**
 * @brief realloc() that aborts the shell on failure.
 * @param p Block previously returned by malloc/realloc, or NULL.
 * @param n New size in bytes; 0 is treated as 1.
 * @return Pointer to the resized block, owned by the caller.
 * @note On failure the process exits; the old block is never leaked
 *       back to a caller that cannot handle it.
 */
void *xrealloc(void *p, size_t n);

/**
 * @brief strdup() that aborts the shell on failure.
 * @param s String to copy; NULL is treated as "".
 * @return Newly allocated copy, owned by the caller.
 */
char *xstrdup(const char *s);

/**
 * @brief strndup() that aborts the shell on failure.
 * @param s String to copy from; must not be NULL.
 * @param n Maximum number of bytes to copy (a NUL is always appended).
 * @return Newly allocated, NUL-terminated copy, owned by the caller.
 */
char *xstrndup(const char *s, size_t n);

/* ------------------------------------------------------------------ */
/* StrVec: growable vector of owned strings                            */
/* ------------------------------------------------------------------ */

/**
 * @brief Growable, NULL-terminated vector of heap strings.
 *
 * Zero-initialise before first use: `StrVec v = {0};`. The vector owns
 * every string pushed into it. `items[len]` is always NULL, so
 * `items` can be passed directly as an `argv` array to execvp().
 */
typedef struct {
    char **items; /**< Array of owned strings, NULL-terminated. */
    int len;      /**< Number of strings currently stored. */
    int cap;      /**< Allocated capacity of @ref items. */
} StrVec;

/**
 * @brief Append a string to the vector, taking ownership of it.
 * @param v Vector (zero-initialised or previously used).
 * @param s Heap string; ownership moves to @p v. Do not free it after.
 */
void sv_push(StrVec *v, char *s);

/**
 * @brief Append a copy of a string to the vector.
 * @param v Vector (zero-initialised or previously used).
 * @param s String to copy; the caller keeps ownership of the original.
 */
void sv_push_dup(StrVec *v, const char *s);

/**
 * @brief Free every string in the vector and the array itself.
 * @param v Vector to release; reset to the zero state, so it may be
 *          reused or freed again safely.
 */
void sv_free(StrVec *v);

/* ------------------------------------------------------------------ */
/* StrBuf: growable character buffer for building strings              */
/* ------------------------------------------------------------------ */

/**
 * @brief Growable, always NUL-terminated character buffer.
 *
 * Zero-initialise before first use: `StrBuf b = {0};`. Used by the
 * expander, prompt builder, completion and line editor to assemble
 * strings without fixed-size stack buffers.
 */
typedef struct {
    char *buf;  /**< Owned buffer; NULL until the first append. */
    size_t len; /**< Length in bytes, excluding the NUL. */
    size_t cap; /**< Allocated capacity of @ref buf. */
} StrBuf;

/**
 * @brief Append one character.
 * @param b Buffer (zero-initialised or previously used).
 * @param c Character to append (may be any byte except that an
 *          embedded NUL makes later C-string use see a shorter string).
 */
void sb_putc(StrBuf *b, char c);

/**
 * @brief Append a NUL-terminated string.
 * @param b Buffer (zero-initialised or previously used).
 * @param s String to append; NULL is treated as "".
 */
void sb_puts(StrBuf *b, const char *s);

/**
 * @brief Append at most @p n bytes of a string.
 * @param b Buffer (zero-initialised or previously used).
 * @param s Bytes to append; need not be NUL-terminated within @p n.
 * @param n Number of bytes to append.
 */
void sb_putn(StrBuf *b, const char *s, size_t n);

/**
 * @brief Append printf-style formatted text.
 * @param b Buffer (zero-initialised or previously used).
 * @param fmt printf format string, followed by its arguments.
 */
void sb_printf(StrBuf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/**
 * @brief Detach the built string from the buffer.
 * @param b Buffer to drain; reset to the zero state.
 * @return The accumulated string, owned by the caller (free() it).
 *         Never NULL: an untouched buffer yields a copy of "".
 */
char *sb_steal(StrBuf *b);

/**
 * @brief Free the buffer's memory.
 * @param b Buffer to release; reset to the zero state.
 */
void sb_free(StrBuf *b);

/* ------------------------------------------------------------------ */
/* Miscellaneous helpers                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief Decode a waitpid() status into a shell exit code.
 * @param wait_status Raw status filled in by waitpid()/wait().
 * @return WEXITSTATUS() for normal exits, 128 + signal number for
 *         death by signal, 1 for anything else. This is the value
 *         stored in `g_last_status` and expanded by `$?`.
 */
int decode_wait_status(int wait_status);

/**
 * @brief Test whether a string starts with a prefix.
 * @param s String to test; must not be NULL.
 * @param prefix Prefix to look for; must not be NULL.
 * @return 1 if @p s begins with @p prefix, 0 otherwise.
 */
int str_starts_with(const char *s, const char *prefix);

/**
 * @brief Rank a prefix match by case, for smart-case matching.
 * @param s Candidate string; must not be NULL. Only the first
 *          strlen(@p prefix) bytes are examined, so @p s need not
 *          be NUL-terminated within that range (an environment
 *          entry "NAME=value" can be tested against "na").
 * @param prefix Typed prefix; must not be NULL.
 * @return 2 when @p s starts with @p prefix in exactly the typed
 *         case, 1 when it starts with it only case-insensitively
 *         (ASCII folding; other bytes must match exactly), and 0
 *         when it does not start with it at all. An empty prefix
 *         ranks 2. Completion and autosuggestions sort/filter by
 *         this rank so exact-case matches always win over
 *         case-insensitive ones.
 */
int str_prefix_case_rank(const char *s, const char *prefix);

/**
 * @brief Join a directory and a file name with exactly one '/'.
 * @param dir Directory part; a trailing '/' is not duplicated.
 * @param name File name part.
 * @return Newly allocated "dir/name" path, owned by the caller.
 */
char *path_join(const char *dir, const char *name);

/**
 * @brief Terminal columns occupied by a UTF-8 byte range.
 * @param s Bytes to measure; need not be NUL-terminated within @p n.
 * @param n Number of bytes.
 * @return Column count: wide glyphs (CJK, most emoji) count 2,
 *         combining marks, variation selectors and ZWJ count 0,
 *         everything else (including invalid bytes and the
 *         private-use code points Nerd Font icons live in) counts
 *         1. Shared by the line editor, the prompt, listings and
 *         the configurator so cursor and column maths agree
 *         everywhere.
 */
int utf8_width(const char *s, size_t n);

/**
 * @brief Resolve the user's home directory.
 * @return Borrowed pointer to $HOME, or to the passwd entry's home
 *         when $HOME is unset; NULL only if both lookups fail.
 *         Do not free() the result.
 */
const char *home_dir(void);

#endif /* CRUSH_UTIL_H */
