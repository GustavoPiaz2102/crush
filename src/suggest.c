/**
 * @file suggest.c
 * @brief Fish-style autosuggestions: ghost text from history
 *        (see suggest.h for the contract).
 *
 * Pure lookup over the in-memory history, most recent first. The
 * editor owns rendering and key handling; this module only decides
 * what suffix, if any, may be shown after the cursor.
 */
#include "crush.h"
#include <ctype.h>

char *suggest_ghost_text(const char *line, int cursor)
{
    if (!line || cursor < 0)
        return NULL;
    size_t len = strlen(line);
    if ((size_t)cursor != len || len == 0)
        return NULL; /* only at end of a non-empty line */

    int only_space = 1;
    for (size_t i = 0; i < len; i++)
        if (!isspace((unsigned char)line[i]))
            only_space = 0;
    if (only_space)
        return NULL;

    for (int i = history_count() - 1; i >= 0; i--) {
        const char *entry = history_get(i);
        if (!entry || strchr(entry, '\n'))
            continue; /* a multiline ghost would break redraw */
        int has_control = 0;
        for (const unsigned char *p = (const unsigned char *)entry;
             *p; p++)
            if (*p < 0x20 || *p == 0x7F)
                has_control = 1;
        if (has_control)
            continue; /* hostile history: never ghost escapes */
        if (strncmp(entry, line, len) != 0)
            continue;
        if (entry[len] == '\0')
            continue; /* exact match: keep looking at older entries */
        return xstrdup(entry + len);
    }
    return NULL;
}
