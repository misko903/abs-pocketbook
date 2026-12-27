#include "core/i18n.h"

#include <ctype.h>
#include <string.h>

enum { LANGUAGES = 7 };

static const char codes[LANGUAGES][3] = { "sk", "cs", "de", "pl", "fr", "es", "it" };

static const struct {
    const char *english;
    const char *text[LANGUAGES];            /* in the order of `codes` */
} texts[] = {
#define T(en, sk, cs, de, pl, fr, es, it) { en, { sk, cs, de, pl, fr, es, it } },
#include "core/lang.inc"
#undef T
};

static int language = -1;                   /* English */

void abs_set_language(const char *code)
{
    language = -1;
    if (code == NULL || code[0] == '\0') return;

    int a = tolower((unsigned char)code[0]);
    int b = tolower((unsigned char)code[1]);
    if (a == 'c' && b == 'z') b = 's';      /* the country */

    for (int i = 0; i < LANGUAGES; i++) {
        if (codes[i][0] == a && codes[i][1] == b) language = i;
    }
}

const char *tr(const char *english)
{
    if (language < 0) return english;

    for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
        if (strcmp(texts[i].english, english) == 0) return texts[i].text[language];
    }
    return english;
}
