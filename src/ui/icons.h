#ifndef ABS_ICONS_H
#define ABS_ICONS_H

/* In the order of scripts/make-ui-icons.py. */
typedef enum {
    UI_ICON_APP,
    UI_ICON_BACK,
    UI_ICON_NEXT,
    UI_ICON_SEARCH,
    UI_ICON_GEAR,
    UI_ICON_EXIT,
    UI_ICON_LIBRARY,
    UI_ICON_AUDIO,
    UI_ICON_DOWNLOAD,
    UI_ICON_CHECK,
    UI_ICON_UPDATE,
    UI_ICON_PLAY,
    UI_ICON_GENRES,
    UI_ICON_AUTHOR,
    UI_ICON_SERIES,
    UI_ICON_NARRATOR,
    UI_ICON_TAG,
    UI_ICON_EBOOK,
    UI_ICON_COUNT
} ui_icon;

/* Draws the icon into the square (x, y, size, size), on white. `color` is a gray. */
void abs_draw_icon(ui_icon icon, int x, int y, int size, int color);

#endif /* ABS_ICONS_H */
