#ifndef ABS_UPDATE_H
#define ABS_UPDATE_H

#include <stddef.h>

/*
 * New versions of this app: which one there is, checking the download and
 * putting it in place. No network and no InkView here.
 */

#define ABS_UPDATE_API \
    "https://api.github.com/repos/misko903/abs-pocketbook/releases?per_page=10"

typedef struct {
    char version[32];
    char url[512];
    char sha256[65];
} abs_release;

/* Like 0.10.2; a missing number is 0. Negative when `a` is older than `b`. */
int abs_version_compare(const char *a, const char *b);

/*
 * The newest release that has our package, from the reply of ABS_UPDATE_API.
 * Drafts, foreign addresses and files without a checksum do not count.
 * Returns 0 if there is none or the reply is something else.
 */
int abs_newest_release(const char *json, abs_release *out);

/* Hex SHA-256 of a file. Returns 0 if it cannot be read. */
int abs_sha256_file(const char *path, char out[65]);

/*
 * Unpack the package over the app. Nothing is replaced until every file has
 * been unpacked. `root` is the reader's storage.
 *
 * The previous programs stay as *.old until abs_update_confirm(); if the new
 * one does not start, assets/launcher.sh brings them back.
 */
int abs_update_install(const char *zip, const char *root, char *error,
                       size_t error_size);

/* The new version runs, so drop the previous one and files no longer packed.
 * `dir` is the app's folder. */
void abs_update_confirm(const char *dir);

#endif /* ABS_UPDATE_H */
