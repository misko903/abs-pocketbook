#include "core/categories.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/abs_api.h"
#include "vendor/cJSON.h"

/* As the server names them. */
static const char *const group_names[ABS_GROUP_COUNT] = {
    "", "progress", "genres", "authors", "series", "narrators", "tags"
};

static char *copy(const char *text)
{
    size_t size = strlen(text) + 1;
    char *out = malloc(size);
    if (out != NULL) memcpy(out, text, size);
    return out;
}

/* Genres, narrators and tags are plain strings, the others { id, name }. */
static void read_list(const cJSON *array, abs_category_list *list)
{
    int size = cJSON_IsArray(array) ? cJSON_GetArraySize(array) : 0;
    if (size <= 0) return;

    list->items = calloc((size_t)size, sizeof *list->items);
    if (list->items == NULL) return;

    const cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, array) {
        const char *name = cJSON_GetStringValue(entry);
        const char *value = name;
        if (cJSON_IsObject(entry)) {
            name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "name"));
            value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "id"));
        }
        if (name == NULL || value == NULL || name[0] == '\0' || value[0] == '\0' ||
            strlen(value) >= ABS_MAX_NAME) continue;

        abs_category *c = &list->items[list->count];
        c->name = copy(name);
        c->value = copy(value);
        if (c->name == NULL || c->value == NULL) {
            free(c->name);
            free(c->value);
            return;
        }
        list->count++;
    }
}

int abs_parse_categories(const char *json, abs_categories *out)
{
    memset(out, 0, sizeof *out);
    out->book_count = -1;
    if (json == NULL) return 0;

    cJSON *root = cJSON_Parse(json);
    int ok = cJSON_IsObject(root) &&
             cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(root, "genres"));
    if (ok) {
        for (int g = ABS_GROUP_GENRES; g < ABS_GROUP_COUNT; g++) {
            read_list(cJSON_GetObjectItemCaseSensitive(root, group_names[g]),
                      &out->groups[g]);
        }
        const cJSON *count = cJSON_GetObjectItemCaseSensitive(root, "bookCount");
        if (cJSON_IsNumber(count) && count->valuedouble >= 0 &&
            count->valuedouble <= 1000000) {
            out->book_count = (int)count->valuedouble;
        }
    }
    cJSON_Delete(root);
    return ok;
}

void abs_categories_free(abs_categories *categories)
{
    for (int g = 0; g < ABS_GROUP_COUNT; g++) {
        abs_category_list *list = &categories->groups[g];
        for (int i = 0; i < list->count; i++) {
            free(list->items[i].name);
            free(list->items[i].value);
        }
        free(list->items);
    }
    memset(categories, 0, sizeof *categories);
    categories->book_count = -1;
}

static size_t base64(const char *in, char *out, size_t out_size)
{
    static const char digits[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t len = strlen(in), w = 0;

    if ((len + 2) / 3 * 4 + 1 > out_size) return 0;

    for (size_t i = 0; i < len; i += 3) {
        unsigned long bits = (unsigned long)(unsigned char)in[i] << 16;
        if (i + 1 < len) bits |= (unsigned long)(unsigned char)in[i + 1] << 8;
        if (i + 2 < len) bits |= (unsigned long)(unsigned char)in[i + 2];
        out[w++] = digits[bits >> 18 & 63];
        out[w++] = digits[bits >> 12 & 63];
        out[w++] = (i + 1 < len) ? digits[bits >> 6 & 63] : '=';
        out[w++] = (i + 2 < len) ? digits[bits & 63] : '=';
    }
    out[w] = '\0';
    return w;
}

size_t abs_build_filter(abs_group group, const char *value, char *out, size_t out_size)
{
    char raw[ABS_MAX_FILTER], encoded[ABS_MAX_FILTER];
    int n;

    if (group <= ABS_GROUP_NONE || group >= ABS_GROUP_COUNT) {
        n = snprintf(out, out_size, "&sort=media.metadata.title");
    } else {
        if (group == ABS_GROUP_PROGRESS) value = "in-progress";
        if (base64(value, raw, sizeof raw) == 0 ||
            abs_url_encode(raw, encoded, sizeof encoded) == 0) return 0;

        n = snprintf(out, out_size, "&sort=%s&filter=%s.%s",
                     group == ABS_GROUP_PROGRESS ? "progress&desc=1"
                     : group == ABS_GROUP_SERIES ? "sequence"
                                                 : "media.metadata.title",
                     group_names[group], encoded);
    }
    return (n < 0 || (size_t)n >= out_size) ? 0 : (size_t)n;
}
