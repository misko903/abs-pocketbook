#ifndef ABS_CATEGORIES_H
#define ABS_CATEGORIES_H

#include <stddef.h>

/*
 * What the books of a library can be narrowed down by: the reply of
 * GET /api/libraries/:id/filterdata, and the `filter` of the item list.
 */

typedef enum {                      /* stored between runs: add at the end */
    ABS_GROUP_NONE = 0,             /* the whole library */
    ABS_GROUP_PROGRESS,             /* the books being listened to */
    ABS_GROUP_GENRES,
    ABS_GROUP_AUTHORS,
    ABS_GROUP_SERIES,
    ABS_GROUP_NARRATORS,
    ABS_GROUP_TAGS,
    ABS_GROUP_COUNT
} abs_group;

typedef struct {
    char *name;
    char *value;                    /* what the server filters by; an id or the name */
} abs_category;

typedef struct {
    abs_category *items;
    int           count;
} abs_category_list;

typedef struct {
    abs_category_list groups[ABS_GROUP_COUNT];
    int               book_count;   /* -1 = the server did not say */
} abs_categories;

#define ABS_MAX_FILTER 512          /* a name of ABS_MAX_NAME, encoded */

/*
 * Returns 1 and fills `out`, or 0 with `out` empty if this is no such reply.
 * `out` must not hold anything; free it with abs_categories_free().
 */
int  abs_parse_categories(const char *json, abs_categories *out);
void abs_categories_free(abs_categories *categories);

/*
 * The query parameters for the books of one category, sorted as fits it:
 * "&sort=sequence&filter=series.c2VyXzE%3D". Returns 0 if it does not fit.
 */
size_t abs_build_filter(abs_group group, const char *value, char *out, size_t out_size);

#endif /* ABS_CATEGORIES_H */
