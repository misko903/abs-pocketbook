/*
 * The icons of the screens. They are pictures and not text, so they do not
 * depend on the fonts of the reader.
 */
#include "ui/icons.h"

#include <inkview.h>

#include <stdlib.h>

#define SRC 128

static const char *const pictures[UI_ICON_COUNT] = {
#include "ui/icon_data.inc"
};

static int gray_at(const char *picture, int x, int y)
{
    char c = picture[y * SRC + x];
    return ((c <= '9') ? c - '0' : c - 'a' + 10) * 17;
}

/* The part of source pixel `i` that lies between `from` and `to`. */
static double share(int i, double from, double to)
{
    double a = (from > i) ? from : i;
    double b = (to < i + 1) ? to : i + 1;
    return b - a;
}

/* Every pixel is the average of the area it covers. */
static ibitmap *scaled(const char *picture, int size, int color)
{
    ibitmap *b = malloc(sizeof *b + (size_t)size * (size_t)size);
    if (b == NULL) return NULL;

    b->width = b->height = b->scanline = (unsigned short)size;
    b->depth = 8;

    int dark = color & 0xff;
    double step = (double)SRC / size;

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            double x0 = x * step, x1 = x0 + step;
            double y0 = y * step, y1 = y0 + step;
            double sum = 0, area = 0;

            for (int sy = (int)y0; sy < SRC && sy < y1; sy++) {
                for (int sx = (int)x0; sx < SRC && sx < x1; sx++) {
                    double part = share(sy, y0, y1) * share(sx, x0, x1);
                    sum += part * gray_at(picture, sx, sy);
                    area += part;
                }
            }
            b->data[y * size + x] =
                (unsigned char)(dark + sum / area * (255 - dark) / 255 + 0.5);
        }
    }
    return b;
}

void abs_draw_icon(ui_icon icon, int x, int y, int size, int color)
{
    /* The screens use few sizes, so everything stays here once scaled. */
    static struct { ui_icon icon; int size, color; ibitmap *bitmap; } cache[32];
    static int cached;

    if (size <= 0 || (int)icon < 0 || icon >= UI_ICON_COUNT) return;

    for (int i = 0; i < cached; i++) {
        if (cache[i].icon == icon && cache[i].size == size && cache[i].color == color) {
            DrawBitmap(x, y, cache[i].bitmap);
            return;
        }
    }

    ibitmap *bitmap = scaled(pictures[icon], size, color);
    if (bitmap == NULL) return;
    DrawBitmap(x, y, bitmap);

    if (cached < (int)(sizeof cache / sizeof cache[0])) {
        cache[cached].icon = icon;
        cache[cached].size = size;
        cache[cached].color = color;
        cache[cached].bitmap = bitmap;
        cached++;
    } else {
        free(bitmap);
    }
}
