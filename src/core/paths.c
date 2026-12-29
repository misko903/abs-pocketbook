#include "core/paths.h"

#include <ctype.h>
#include <string.h>
#include <strings.h>

/* Illegal on FAT32, plus a few that confuse shell-ish consumers on device. */
static int is_forbidden(unsigned char c)
{
    if (c < 0x20) return 1;
    return strchr("<>:\"/\\|?*", c) != NULL;
}

void abs_str_copy_n(char *dst, size_t dst_size, const char *src, size_t len)
{
    if (dst == NULL || dst_size == 0) return;

    if (src == NULL) { dst[0] = '\0'; return; }
    if (len >= dst_size) len = dst_size - 1;

    memcpy(dst, src, len);
    dst[len] = '\0';
}

size_t abs_sanitize_component(const char *in, char *out, size_t out_size)
{
    size_t w = 0;
    int pending_space = 0;

    if (out == NULL || out_size == 0) return 0;

    if (in != NULL) {
        for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
            unsigned char c = *p;

            if (isspace(c) || is_forbidden(c)) {
                /* Collapse any run of separators into a single space, and
                 * never emit one before real content. */
                if (w > 0) pending_space = 1;
                continue;
            }

            if (pending_space) {
                if (w + 1 >= out_size) break;
                out[w++] = ' ';
                pending_space = 0;
            }

            if (w + 1 >= out_size) break;
            out[w++] = (char)c;
        }
    }

    /* Trailing dots and spaces are silently dropped by FAT32. */
    while (w > 0 && (out[w - 1] == '.' || out[w - 1] == ' ')) w--;

    if (w == 0) {
        const char *fallback = "untitled";
        for (const char *p = fallback; *p && w + 1 < out_size; p++) out[w++] = *p;
    }

    out[w] = '\0';
    return w;
}

int abs_is_book_dir(const char *dir)
{
    static const char root[] = ABS_AUDIO_DIR "/";

    if (dir == NULL || strncmp(dir, root, sizeof root - 1) != 0) return 0;

    const char *name = dir + sizeof root - 1;
    if (name[0] == '\0' || strchr(name, '/') != NULL) return 0;
    return strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

int abs_is_audio_name(const char *name)
{
    static const char *const ext[] = {
        "m4b", "m4a", "mp3", "mp4", "aac", "ogg", "oga", "opus", "flac",
        "wav", "wma", "webm", "mka", "aiff"
    };

    if (name == NULL || name[0] == '.') return 0;
    const char *dot = strrchr(name, '.');
    if (dot == NULL) return 0;

    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++) {
        if (strcasecmp(dot + 1, ext[i]) == 0) return 1;
    }
    return 0;
}

int abs_is_book_file(const char *name)
{
    if (name == NULL) return 0;
    if (abs_is_audio_name(name)) return 1;
    if (strcmp(name, "cover.jpg") == 0 || strcmp(name, "cover.png") == 0) return 1;

    size_t len = strlen(name);
    return len > 5 && strcmp(name + len - 5, ".part") == 0;
}

int abs_is_ebook_name(const char *name)
{
    static const char *const ext[] = { "epub", "pdf", "mobi", "azw3", "cbr", "cbz" };

    if (name == NULL || name[0] == '.') return 0;
    const char *dot = strrchr(name, '.');
    if (dot == NULL) return 0;

    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++) {
        if (strcasecmp(dot + 1, ext[i]) == 0) return 1;
    }
    return 0;
}

int abs_is_ebook_path(const char *path)
{
    static const char root[] = ABS_EBOOK_DIR "/";

    if (path == NULL || strncmp(path, root, sizeof root - 1) != 0) return 0;

    const char *name = path + sizeof root - 1;
    return strchr(name, '/') == NULL && abs_is_ebook_name(name);
}
