/**
 * @file suggest.c
 * @brief Fish-style autosuggestions: ghost text from history
 *        (see suggest.h for the contract).
 *
 * Pure lookup over the in-memory history. Exact-case prefix
 * matches win over case-insensitive ones (when
 * g_cfg.case_insensitive_completion is on); within each tier the
 * most recent entry wins. The editor owns rendering and key
 * handling; this module only decides which history entry, if any,
 * may be offered for the line being edited.
 */
#include "crush.h"
#include <ctype.h>

char *suggest_ghost_line(const char *line, int cursor)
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

    /* Tier 2 is an exact-case prefix, tier 1 a case-insensitive
     * one (str_prefix_case_rank). Search the exact tier first so
     * an older exact match beats a newer case-insensitive one;
     * recency decides within a tier. */
    for (int tier = 2; tier >= 1; tier--) {
        if (tier == 1 && !g_cfg.case_insensitive_completion)
            break;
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
            if (str_prefix_case_rank(entry, line) != tier)
                continue;
            if (entry[len] == '\0')
                continue; /* exact match: keep looking at older entries */
            return xstrdup(entry);
        }
    }
    return NULL;
}
