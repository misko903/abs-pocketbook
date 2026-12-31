/*
 * Setup form + library list.
 *
 * The device has no clipboard, and an ABS API key is a long JWT that nobody
 * should have to type on an e-ink keyboard. So the app never asks for a key:
 * it takes an admin sign-in once, mints a key over the API, stores that, and
 * forgets the password.
 *
 * Screens are drawn with inkview primitives (there is no widget toolkit) and
 * scale off ScreenWidth()/ScreenHeight() rather than assuming a Verse Pro.
 */
#define _GNU_SOURCE                 /* strverscmp */
#include <inkview.h>

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/abs_api.h"
#include "core/categories.h"
#include "core/config.h"
#include "core/i18n.h"
#include "core/paths.h"
#include "core/manifest.h"
#include "core/state.h"
#include "core/sync.h"
#include "core/version.h"
#include "ui/covers.h"
#include "ui/downloader.h"
#include "ui/icons.h"
#include "core/update.h"
#include "ui/log.h"
#include "ui/net.h"
#include "ui/pbdb.h"

#define MAX_LIBRARIES 32
#define MAX_USERS     128
#define MAX_ITEMS     64      /* one page; paging fetches the next */

#define MAX_DESC_PAGES 64
#define RESPONSE_CAP  (2 * 1024 * 1024)

typedef enum {
    SCREEN_SETUP,
    SCREEN_LIBRARIES,
    SCREEN_ITEMS,
    SCREEN_DETAIL,
    SCREEN_DOWNLOAD,
    /* Saved as numbers between runs, so new screens go at the end. */
    SCREEN_DOWNLOADS,               /* books on this device; needs no network */
    SCREEN_LOCAL,                   /* one of them */
    SCREEN_CATEGORIES,              /* the ways into one library */
    SCREEN_CATEGORY                 /* one of them: genres, authors... */
} screen_id;

typedef struct {
    int x, y, w, h, action;
    int button;                     /* marked around, not inside */
} hit_row;

#define MAX_ROWS 24

static ifont *font_title;
static ifont *font_row;
static ifont *font_sub;

/* screen_h is without the status panel, see set_geometry(). */
static int screen_w, screen_h;
static int margin, row_h, header_h, footer_h;
static int paints;                  /* full repaints so far */

static screen_id current_screen = SCREEN_SETUP;

static abs_config config;
static abs_library libraries[MAX_LIBRARIES];
static int library_count = -1;          /* -1 = not fetched yet */
static char status_message[320];

static hit_row rows[MAX_ROWS];
static int row_count;

enum { ACT_NONE = 0, ACT_EDIT_SERVER, ACT_EDIT_ADMIN_USER, ACT_EDIT_ADMIN_PASS,
       ACT_EDIT_TARGET_USER, ACT_SIGN_IN, ACT_OPEN_SETUP, ACT_SHOW_LIBRARIES,
       ACT_PREV_PAGE, ACT_NEXT_PAGE, ACT_BACK_TO_ITEMS, ACT_GO_BACK,
       ACT_SCROLL_UP, ACT_SCROLL_DOWN,
       ACT_DOWNLOAD, ACT_CANCEL_DL, ACT_PLAY,
       ACT_SEARCH,
       ACT_DOWNLOADS, ACT_CONNECT, ACT_TOGGLE_SYNC,
       ACT_PLAY_LOCAL, ACT_EBOOK, ACT_DELETE, ACT_DELETE_LOCAL, ACT_UPDATE, ACT_EXIT,
       ACT_PICK_LIBRARY_BASE = 1000,     /* + index into `libraries` */
       ACT_PICK_ITEM_BASE    = 2000,     /* + index into `items` */
       ACT_PICK_LOCAL_BASE   = 3000,     /* + index into `manifest` */
       ACT_PICK_GROUP_BASE   = 4000,     /* + abs_group */
       ACT_PICK_CATEGORY_BASE = 5000 };  /* + index, up to thousands */

/*
 * These double as the keyboard's edit buffers: OpenKeyboard writes into the
 * buffer it is given and hands that same pointer back to the callback, so the
 * callback must not copy onto it or clear it.
 */
static char form_server[ABS_MAX_URL];
static char form_admin_user[ABS_MAX_USERNAME];
static char form_admin_pass[ABS_MAX_PASSWORD];
static char form_target_user[ABS_MAX_USERNAME];

static abs_user users[MAX_USERS];

/* Browsing state. */
static abs_item items[MAX_ITEMS];
static int  item_count;
static int  item_total;          /* server's count, drives paging */
static int  item_page;
static int  items_per_page;      /* derived from screen height */
static char current_library_id[ABS_MAX_ID];
static char current_library_name[ABS_MAX_NAME];

/* What the list is narrowed to. `category` is empty for the first two groups. */
static abs_group current_group;
static char category[ABS_MAX_NAME];
static char category_name[ABS_MAX_NAME];

static abs_categories categories;
static char categories_library[ABS_MAX_ID];   /* whose they are, "" = none yet */
static abs_group open_group = ABS_GROUP_GENRES;   /* on SCREEN_CATEGORY */
static int category_page;
static int category_pages = 1;      /* worked out while drawing the list */

static abs_item_detail detail;

/* Where each description page starts, filled in while paging forward, so
 * paging back lands on exactly the same text. */
static int desc_start[MAX_DESC_PAGES];
static int desc_page;
static int desc_next;               /* start of the next page, 0 = last page */

static int library_page;
static int library_pages = 1;       /* worked out while drawing the list */

/*
 * Snapshot of the book being downloaded.
 *
 * The transfer keeps running after the user leaves the download screen, so by
 * the time it finishes `detail` may hold a different book entirely. Filing the
 * result against that would break path-to-item resolution and, with it, sync.
 */
static abs_download dl_entry;

/* Progress the server holds for the open book, so the reader can see where
 * they got to on another device. -1 means "not fetched or none". */
static double server_position = -1;

/* Non-empty means the item list is showing search results, not a page. */
static char search_query[128];
static screen_id search_from;       /* where going back from the results leads */

/* The keyboard edits this; it is promoted to search_query only on success, so
 * cancelling cannot leave results on screen with the pager back. */
static char search_input[128];

/* Cover geometry, derived from row height at init. */
static int cover_w, cover_h;
static int item_row_y[MAX_ITEMS];   /* for repainting a single row */
static int cover_load_index;        /* progressive load cursor */

/* Position restored from the previous run, consumed as we navigate back to it. */
static abs_state restore;
static int restoring;
static char opening[ABS_MAX_DIR];    /* e-book to open after a restart, "" = none */

static abs_manifest manifest;

/* What the stock player has recorded, newest first. */
static abs_pb_state pb_states[ABS_MAX_PB_BOOKS];
static int pb_count;

static int downloads_page;
static int downloads_pages = 1;     /* worked out while drawing the list */
static char local_id[ABS_MAX_ID];   /* the book on SCREEN_LOCAL */
static char delete_id[ABS_MAX_ID];  /* waiting for the user's yes */
static int status_y;                /* status line of the library list */

/* While a dialog is up, timers must not paint: they would draw over it. */
static int dialog_open;

/*
 * Books whose position on the server is further on than ours, waiting for the
 * user to say which one counts.
 */
typedef struct {
    char   item_id[ABS_MAX_ID];
    char   title[ABS_MAX_NAME];
    double local, server, duration;
    int    finished;
} sync_conflict;

/*
 * Choosing with the page keys: a mark beside one of `rows`, moved by a short
 * press and used by a long one. pick_row may also be one of the two below,
 * until the screen that is about to appear knows its rows.
 */
enum { PICK_FIRST = -1, PICK_LAST = -2 };
static int picking;
static int pick_row;
static screen_id pick_screen;       /* the one pick_row belongs to */

static sync_conflict conflicts[16];
static int conflict_count, conflict_index, conflict_push;

static void draw_current_screen(void);
static void fetch_libraries(void);
static void autofetch_cb(void);
static void fetch_items(void);
static void show_categories(void);
static void fetch_search(void);
static void fetch_detail(const char *item_id);
static void cover_tick_cb(void);
static void start_cover_loading(void);
static void save_state(void);
static void dl_pump_cb(void);
static void sync_cb(void);
static void autofetch_cb(void);
static void show_downloads(void);

/* ---------------------------------------------------------------- config -- */

static int copy_data(const char *from, const char *to)
{
    char buf[4096];
    size_t n;
    int ok = 1;

    FILE *in = fopen(from, "rb");
    if (in == NULL) return 0;
    FILE *out = fopen(to, "wb");
    if (out == NULL) { fclose(in); return 0; }

    while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) {
        ok = fwrite(buf, 1, n, out) == n;
    }
    if (ferror(in)) ok = 0;
    if (fclose(out) != 0) ok = 0;
    fclose(in);
    if (!ok) unlink(to);
    return ok;
}

/*
 * This app used to be ABS Client. Take over its sign-in and its list of
 * downloaded books, once. They are copied, not moved, so ABS Client keeps
 * working if it is still there.
 */
static void adopt_old_data(void)
{
    if (access(ABS_CONFIG_PATH, F_OK) == 0 ||
        access(ABS_OLD_DIR "/abs_client.cfg", F_OK) != 0) return;

    iv_mkdir(ABS_APP_DIR, 0777);
    copy_data(ABS_OLD_DIR "/downloads.tsv", ABS_MANIFEST_PATH);
    copy_data(ABS_OLD_DIR "/abs_state.cfg", ABS_STATE_PATH);
    /* Last: this is what tells the next start that it is done. */
    int ok = copy_data(ABS_OLD_DIR "/abs_client.cfg", ABS_CONFIG_PATH);
    abs_log("data of ABS Client: %s", ok ? "copied" : "could not be copied");
}

static void config_load(void)
{
    memset(&config, 0, sizeof config);

    FILE *f = fopen(ABS_CONFIG_PATH, "r");
    if (f == NULL) {
        abs_log("no config at %s", ABS_CONFIG_PATH);
        return;
    }

    char buf[ABS_MAX_URL + ABS_MAX_TOKEN + 512];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    fclose(f);

    abs_config_parse(buf, &config);
    snprintf(form_server, sizeof form_server, "%s", config.server);

    abs_log("config loaded: server=%s token=%s insecure=%d",
            config.server[0] ? config.server : "(unset)",
            config.token[0] ? "(set)" : "(unset)", config.insecure);
}

static int config_save(void)
{
    iv_mkdir(ABS_APP_DIR, 0777);

    char buf[ABS_MAX_URL + ABS_MAX_TOKEN + 512];
    size_t n = abs_config_serialize(&config, buf, sizeof buf);
    if (n == 0) return 0;

    FILE *f = fopen(ABS_CONFIG_PATH, "w");
    if (f == NULL) {
        abs_log("could not write %s", ABS_CONFIG_PATH);
        return 0;
    }
    fwrite(buf, 1, n, f);
    fclose(f);
    abs_log("config saved");
    return 1;
}

/*
 * Persist where the user is.
 *
 * Written on EVT_BACKGROUND and EVT_EXIT rather than on every tap: the Home
 * key always produces both, and writing a file on each navigation would mean
 * a FAT32 write per tap for no benefit.
 */
static void save_state(void)
{
    /* Here only to open a book: the place is what the last process saved. */
    if (opening[0]) return;

    abs_state st;
    char buf[2048];

    memset(&st, 0, sizeof st);
    st.screen = (int)current_screen;
    st.page = search_query[0] ? 0 : item_page;   /* a search is not restored */
    snprintf(st.library_id, sizeof st.library_id, "%s", current_library_id);
    snprintf(st.library_name, sizeof st.library_name, "%s", current_library_name);
    if (current_screen == SCREEN_DETAIL) {
        snprintf(st.item_id, sizeof st.item_id, "%s", detail.id);
    }
    st.group = current_group;
    snprintf(st.category, sizeof st.category, "%s", category);
    snprintf(st.category_name, sizeof st.category_name, "%s", category_name);

    size_t n = abs_state_serialize(&st, buf, sizeof buf);
    if (n == 0) return;

    FILE *f = fopen(ABS_STATE_PATH, "w");
    if (f == NULL) return;
    fwrite(buf, 1, n, f);
    fclose(f);
    abs_log("state saved: screen=%d lib=%s page=%d", st.screen, st.library_id, st.page);
}

/* Does this download still exist on disk? The native player can delete it. */
static int download_present(const char *dir)
{
    struct stat st;

    if (dir == NULL || dir[0] == '\0') return 0;
    if (abs_is_ebook_path(dir)) return stat(dir, &st) == 0 && st.st_size > 0;

    DIR *d = opendir(dir);
    if (d == NULL) return 0;

    int found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

static void manifest_load(void)
{
    memset(&manifest, 0, sizeof manifest);

    FILE *f = fopen(ABS_MANIFEST_PATH, "r");
    if (f == NULL) return;

    static char buf[64 * 1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    fclose(f);

    abs_manifest_parse(buf, &manifest);
    abs_log("manifest: %d downloaded book(s)", manifest.count);
}

static void manifest_save(void)
{
    static char buf[64 * 1024];
    size_t n = abs_manifest_serialize(&manifest, buf, sizeof buf);
    if (n == 0) { abs_log("manifest too large to write"); return; }

    FILE *f = fopen(ABS_MANIFEST_PATH, "w");
    if (f == NULL) { abs_log("could not write manifest"); return; }
    fwrite(buf, 1, n, f);
    fclose(f);
}

/* The record of an item's e-book, NULL if it is not on the reader. */
static const abs_download *ebook_find(const char *item_id)
{
    char key[ABS_MAX_ID];
    abs_ebook_key(item_id, key, sizeof key);
    return abs_manifest_find(&manifest, key);
}

/* "epub" -> "EPUB" */
static const char *format_label(const char *format)
{
    static char out[ABS_MAX_FORMAT];
    size_t i = 0;

    for (; format[i] && i + 1 < sizeof out; i++) {
        out[i] = (char)toupper((unsigned char)format[i]);
    }
    out[i] = '\0';
    return out;
}

/* The format of a downloaded e-book, by its file; "" for an audiobook. */
static const char *file_format(const char *path)
{
    return abs_is_ebook_path(path) ? format_label(strrchr(path, '.') + 1) : "";
}

static void load_state(void)
{
    memset(&restore, 0, sizeof restore);

    FILE *f = fopen(ABS_STATE_PATH, "r");
    if (f == NULL) return;

    char buf[2048];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    fclose(f);

    abs_state_parse(buf, &restore);
    if (restore.group < 0 || restore.group >= ABS_GROUP_COUNT) restore.group = 0;
    abs_log("state loaded: screen=%d lib=%s page=%d item=%s",
            restore.screen, restore.library_id, restore.page, restore.item_id);
}

static void wipe_password(void)
{
    memset(form_admin_pass, 0, sizeof form_admin_pass);
}

/* ---------------------------------------------------------------- drawing -- */

/*
 * The look is that of PB Community Market, sizes included: a header with icons,
 * rows with a thin line under them, and below either the page number between
 * two arrows or a bar with two actions.
 *
 * Coordinates start below the status panel of the reader. The firmware shifts
 * the picture down by the height of the panel whether the app draws it or not,
 * so whoever uses all of ScreenHeight() loses the bottom of the screen; it
 * shows up at the top. 1.2.0 did that.
 */
static void set_geometry(void)
{
    screen_w = ScreenWidth();
    screen_h = ScreenHeight() - PanelHeight();
    margin   = screen_w / 25;
    row_h    = screen_h / 9;
    header_h = screen_h / 9;
    footer_h = screen_h / 11;

    /* Must be non-zero: the server treats limit=0 as "no limit" and would
     * return the entire library in one response. */
    items_per_page = (screen_h - header_h - footer_h) / row_h;
    if (items_per_page < 4) items_per_page = 4;
    if (items_per_page > MAX_ITEMS) items_per_page = MAX_ITEMS;

    /* A square: covers of audiobooks usually are, and tall ones fit in too. */
    cover_h = cover_w = row_h * 4 / 5;
}

/*
 * Register a tappable area.
 *
 * Both axes are stored. Matching on y alone made every side-by-side pair
 * resolve to whichever was registered first -- Delete played the book, and
 * "Next >" fired Prev on any page after the first, leaving the hardware key
 * as the only way forward.
 */
static void add_row_at(int x, int y, int w, int h, int action)
{
    if (row_count < MAX_ROWS) {
        rows[row_count].x = x;
        rows[row_count].y = y;
        rows[row_count].w = w;
        rows[row_count].h = h;
        rows[row_count].action = action;
        rows[row_count].button = 0;
        row_count++;
    }
}

/* Full-width row. */
static void add_row(int y, int h, int action)
{
    add_row_at(0, y, screen_w, h, action);
}

/*
 * A rounded box: `line` pixels of `frame`, filled with `inside`.
 *
 * Not DrawRectRound(): the SDK header leaves its arguments unnamed, and the
 * last two are colour and flags, not radius and colour. It has no radius at
 * all -- it draws four fixed 5 px bars with the bottom one inset, which shows
 * up as a heavy box with notches in its lower corners. The firmware's own
 * DrawFrameCertifiedEx() is avoided too, because an app importing a symbol
 * that some 6.x firmware lacks does not start there.
 *
 * Assumes a white background; corner pixels are blended against it.
 */
static void fill_round(int x, int y, int w, int h, int radius, int line,
                       int frame, int inside)
{
    enum { SUB = 4, ALL = SUB * SUB };      /* 4x4 samples per corner pixel */

    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    if (radius < line) radius = line;

    FillArea(x + radius, y, w - radius * 2, h, frame);
    FillArea(x, y + radius, w, h - radius * 2, frame);
    FillArea(x + radius, y + line, w - radius * 2, h - line * 2, inside);
    FillArea(x + line, y + radius, w - line * 2, h - radius * 2, inside);

    /* Distances are in half-samples, so sample centres stay whole numbers. */
    int outer = radius * SUB * 2;
    int inner = (radius - line) * SUB * 2;

    for (int py = 0; py < radius; py++) {
        for (int px = 0; px < radius; px++) {
            int in_frame = 0, in_middle = 0;

            for (int i = 0; i < ALL; i++) {
                int dx = outer - ((px * SUB + i % SUB) * 2 + 1);
                int dy = outer - ((py * SUB + i / SUB) * 2 + 1);
                int d2 = dx * dx + dy * dy;
                if (d2 < inner * inner) in_middle++;
                else if (d2 <= outer * outer) in_frame++;
            }

            int gray = ((frame & 0xff) * in_frame + (inside & 0xff) * in_middle +
                        255 * (ALL - in_frame - in_middle)) / ALL;
            int color = gray * 0x010101;
            int right = x + w - 1 - px;
            int bottom = y + h - 1 - py;
            DrawPixel(x + px, y + py, color);
            DrawPixel(right, y + py, color);
            DrawPixel(x + px, bottom, color);
            DrawPixel(right, bottom, color);
        }
    }
}


/* Width of the outlines: 3 px on a 1072 px screen, as the firmware has. */
static int line_width(void)
{
    int line = (screen_w * 3 + 536) / 1072;
    return (line < 2) ? 2 : line;
}

/*
 * One line of text, in the middle of the height it is given. What does not fit
 * is cut here: with DOTS alone a tall enough box may get a second line.
 */
static void draw_line(ifont *font, int color, int x, int y, int w, int h,
                      const char *text, int align)
{
    char cut[512];

    SetFont(font, color);
    if (StringWidth(text) > w) {
        size_t n = strlen(text);
        if (n > sizeof cut - 4) n = sizeof cut - 4;
        do {
            /* never inside of a UTF-8 character */
            while (n > 0 && ((unsigned char)text[n] & 0xc0) == 0x80) n--;
            snprintf(cut, sizeof cut, "%.*s...", (int)n, text);
        } while (StringWidth(cut) > w && n-- > 0);
        text = cut;
    }
    DrawTextRect(x, y, w, h, text, align | VALIGN_MIDDLE | DOTS);
}

/* As many lines as it takes, at most `max_h` high. Returns the y below them. */
static int draw_lines(ifont *font, int color, int x, int y, int w, int max_h,
                      const char *text)
{
    if (text == NULL || text[0] == '\0' || max_h <= 0) return y;

    SetFont(font, color);
    int h = TextRectHeight(w, text, ALIGN_LEFT);
    if (h > max_h) h = max_h;
    DrawTextRect(x, y, w, h, text, ALIGN_LEFT);
    return y + h;
}

static int search_size(void) { return header_h / 2 * 4 / 5; }

/*
 * `back` draws the arrow on the left, else the name of the app stands in the
 * middle beside its icon. `search` leaves room for add_search().
 *
 * There is no way to ask a PocketBook whether it has page/back keys --
 * inkview offers QueryTouchpanel() but nothing for hardware keys, and keys are
 * user-remappable anyway. So every key action must also have a touch route.
 */
static void draw_header(const char *title, int back, int search)
{
    int s = header_h / 2;
    int iy = (header_h - s) / 2;

    SetFont(font_title, BLACK);
    if (back) {
        int x = margin * 2 + s;
        int room = screen_w - x - margin - (search ? s + margin : 0);
        abs_draw_icon(UI_ICON_BACK, margin, iy, s, BLACK);
        draw_line(font_title, BLACK, x, 0, room, header_h, title, ALIGN_LEFT);
        add_row_at(0, 0, screen_w / 3, header_h - 3, ACT_GO_BACK);
    } else {
        int gap = margin / 2;
        int w = StringWidth(title) + 2;
        int x = (screen_w - s - gap - w) / 2;
        abs_draw_icon(UI_ICON_APP, x, iy, s, BLACK);
        draw_line(font_title, BLACK, x + s + gap, 0, w, header_h, title, ALIGN_LEFT);
    }
    FillArea(0, header_h - 3, screen_w, 3, BLACK);
}

/* After the rows, so that choosing with the keys starts at the first of them. */
static void add_search(void)
{
    int s = search_size();

    abs_draw_icon(UI_ICON_SEARCH, screen_w - margin - s, (header_h - s) / 2, s, BLACK);
    add_row_at(screen_w - margin * 2 - s, 0, margin * 2 + s, header_h - 3, ACT_SEARCH);
}

static int can_pick_action(int action)
{
    switch (action) {
    case ACT_GO_BACK: case ACT_PREV_PAGE: case ACT_NEXT_PAGE:
    case ACT_SCROLL_UP: case ACT_SCROLL_DOWN:
        return 0;                           /* the keys do these already */
    default:
        return 1;
    }
}

static int can_pick(int row)
{
    return can_pick_action(rows[row].action);
}

/* The next row to choose from `row` on, or -1 if there is none that way. */
static int next_pick(int row, int step)
{
    for (row += step; row >= 0 && row < row_count; row += step) {
        if (can_pick(row)) return row;
    }
    return -1;
}

/*
 * The mark is a frame where nothing else is drawn: inside a row, around a
 * button. So moving it needs no repainting of the screen.
 */
static void draw_pick(int color, int flush)
{
    if (pick_row < 0 || pick_row >= row_count) return;

    const hit_row *r = &rows[pick_row];
    int line = (screen_w / 250 > 3) ? screen_w / 250 : 3;
    int side = r->button ? -2 * line : margin / 3;
    int top = r->button ? -2 * line : line;
    int x = r->x + side;
    int y = r->y + top;
    int w = r->w - 2 * side;
    int h = r->button ? r->h + 4 * line : r->h - 2 * line - 2;

    FillArea(x, y, w, line, color);
    FillArea(x, y + h - line, w, line, color);
    FillArea(x, y, line, h, color);
    FillArea(x + w - line, y, line, h, color);
    if (flush) PartialUpdate(x, y, w, h);
}

static void show_screen(void)
{
    DrawPanel(NULL, "", NULL, -1);
    FullUpdate();
    paints++;
}

/* Every screen ends its painting here. */
static void finish_screen(void)
{
    if (picking) {
        if (pick_screen != current_screen) pick_row = PICK_FIRST;
        pick_screen = current_screen;
        if (pick_row == PICK_LAST) pick_row = next_pick(row_count, -1);
        else if (pick_row < 0) pick_row = next_pick(-1, 1);
        else if (pick_row >= row_count || !can_pick(pick_row))
            pick_row = next_pick(-1, 1);
        draw_pick(BLACK, 0);
    }
    show_screen();
}

/*
 * Warn when certificate verification is off.
 *
 * insecure=1 lives in a plain-text file on FAT32, so anyone with the device
 * can set it, and it applies to every request including the sign-in that
 * carries the admin password. It should never be silently in effect.
 */
static int draw_insecure_banner(int y)
{
    if (!config.insecure) return y;

    draw_line(font_sub, BLACK, margin, y, screen_w - margin * 2, row_h / 3,
              tr("Certificate checking is off (insecure=1)"), ALIGN_LEFT);
    return y + row_h / 3;
}

/* Below a list of several pages: the arrows and the page number. */
static void draw_pager(int y, int page, int pages)
{
    char text[32];
    int s = footer_h / 2;
    int iy = y + (footer_h - s) / 2;

    FillArea(0, y, screen_w, 2, BLACK);
    abs_draw_icon(UI_ICON_BACK, margin, iy, s, page > 0 ? BLACK : LGRAY);
    abs_draw_icon(UI_ICON_NEXT, screen_w - margin - s, iy, s,
                  page + 1 < pages ? BLACK : LGRAY);
    snprintf(text, sizeof text, "%d / %d", page + 1, pages);
    draw_line(font_row, BLACK, 0, y, screen_w, footer_h, text, ALIGN_CENTER);

    add_row_at(0, y, screen_w / 3, footer_h, ACT_PREV_PAGE);
    add_row_at(screen_w / 3, y, screen_w - screen_w / 3, footer_h, ACT_NEXT_PAGE);
}

static void draw_bar_half(int x, ui_icon icon, const char *text, int action)
{
    int y = screen_h - footer_h;
    int half = screen_w / 2;
    int s = footer_h * 9 / 20;
    int gap = margin / 2;

    SetFont(font_row, BLACK);
    int w = StringWidth(text) + 2;
    if (w > half - s - gap - margin) w = half - s - gap - margin;
    int left = x + (half - s - gap - w) / 2;

    abs_draw_icon(icon, left, y + (footer_h - s) / 2, s, BLACK);
    draw_line(font_row, BLACK, left + s + gap, y, w, footer_h, text, ALIGN_LEFT);
    add_row_at(x, y + 2, half, footer_h - 2, action);
}

/* The bottom of a main screen: two actions beside each other. */
static void draw_bar(ui_icon icon1, const char *text1, int action1,
                     ui_icon icon2, const char *text2, int action2)
{
    int y = screen_h - footer_h;

    FillArea(0, y, screen_w, 2, BLACK);
    FillArea(screen_w / 2, y + footer_h / 5, 2, footer_h * 3 / 5, LGRAY);
    draw_bar_half(0, icon1, text1, action1);
    draw_bar_half(screen_w / 2, icon2, text2, action2);
}

/* The two texts of a row, or just the first one in the middle. */
static void draw_row_text(int x, int y, int w, int h, const char *title,
                          const char *subtitle)
{
    if (subtitle == NULL || subtitle[0] == '\0') {
        draw_line(font_row, BLACK, x, y, w, h, title, ALIGN_LEFT);
    } else {
        draw_line(font_row, BLACK, x, y + h / 10, w, h / 2, title, ALIGN_LEFT);
        draw_line(font_sub, DGRAY, x, y + h * 11 / 20, w, h * 7 / 20, subtitle,
                  ALIGN_LEFT);
    }
    DrawLine(margin, y + h - 1, screen_w - margin, y + h - 1, LGRAY);
}

/* A row with an icon and perhaps a value on the right. Returns the y below. */
static int draw_menu_row(int y, ui_icon icon, const char *title,
                         const char *value, int action)
{
    int h = footer_h;
    int s = h * 9 / 20;
    int x = margin * 2 + s;
    int value_w = 0;

    if (value != NULL) {
        SetFont(font_row, DGRAY);
        value_w = StringWidth(value) + 2;
        draw_line(font_row, DGRAY, screen_w - margin - value_w, y, value_w, h,
                  value, ALIGN_RIGHT);
    }
    abs_draw_icon(icon, margin, y + (h - s) / 2, s, BLACK);
    draw_row_text(x, y, screen_w - x - margin * 2 - value_w, h, title, NULL);
    add_row(y, h, action);
    return y + h;
}

/* A setting: its name on the left, what it is set to on the right. */
static int draw_field(int y, const char *label, const char *value, int action)
{
    int h = footer_h;

    SetFont(font_row, BLACK);
    int w = StringWidth(label) + 2;
    draw_row_text(margin, y, w, h, label, NULL);
    draw_line(font_row, DGRAY, margin * 2 + w, y, screen_w - margin * 3 - w, h,
              value, ALIGN_RIGHT);
    add_row(y, h, action);
    return y + h;
}

/*
 * The button styles of the PocketBook firmware: nearly square corners, black
 * with white text for the main action on a screen, a black outline for the
 * others, gray for what is not available right now.
 */
typedef enum { BTN_NORMAL, BTN_MAIN, BTN_OFF } btn_style;

/* Buttons are always at the bottom. */
static int button_y(void) { return screen_h - margin - footer_h; }

static void draw_button(int x, int w, const char *text, int action, btn_style style)
{
    int y = button_y();
    int h = footer_h;
    int frame = (style == BTN_OFF) ? LGRAY : BLACK;

    fill_round(x, y, w, h, margin / 4, line_width(), frame,
               (style == BTN_MAIN) ? BLACK : WHITE);

    /* Some languages need longer words than others. */
    SetFont(font_row, BLACK);
    ifont *font = (StringWidth(text) > w - margin) ? font_sub : font_row;
    draw_line(font, (style == BTN_MAIN) ? WHITE : frame, x + margin / 4, y,
              w - margin / 2, h, text, ALIGN_CENTER);

    if (style != BTN_OFF && row_count < MAX_ROWS) {
        add_row_at(x, y, w, h, action);
        rows[row_count - 1].button = 1;
    }
}

/* Two buttons side by side. */
static void draw_buttons(const char *text1, int action1, btn_style style1,
                         const char *text2, int action2, btn_style style2)
{
    int gap = margin / 2;
    int w = (screen_w - margin * 2 - gap) / 2;

    draw_button(margin, w, text1, action1, style1);
    draw_button(margin + w + gap, w, text2, action2, style2);
}

/*
 * A settings row with a switch, drawn as the firmware draws its own: an oval
 * with a pill over 65 % of it, black on the right for on, gray on the left for
 * off. The firmware does not translate the words, so they are not text to
 * localize.
 */
static int draw_switch(int y, const char *label, int on, int action)
{
    int w = screen_w * 126 / 1072;
    int h = screen_w * 55 / 1072;
    int x = screen_w - margin - w;
    int sy = y + (footer_h - h) / 2;
    int pill = w * 65 / 100;
    int color = on ? BLACK : 0x777777;
    int px = on ? x + w - pill : x;

    draw_row_text(margin, y, x - margin * 2, footer_h, label, NULL);

    fill_round(x, sy, w, h, h / 2, line_width(), color, WHITE);
    fill_round(px, sy, pill, h, h / 2, line_width(), color, color);
    /* The pill's inner end sits inside the oval: its corners were blended with
     * white, which is what is there, so only the outline needs restoring. */
    FillArea(x + h / 2, sy, w - h, line_width(), color);
    FillArea(x + h / 2, sy + h - line_width(), w - h, line_width(), color);

    draw_line(font_sub, WHITE, px, sy, pill, h, on ? "on" : "off", ALIGN_CENTER);

    add_row(y, footer_h, action);
    return y + footer_h;
}

/* --------------------------------------------------------------- screens -- */

static void draw_setup_screen(void)
{
    const char *unset = tr("Not set");

    ClearScreen();
    row_count = 0;
    draw_header(tr("Settings"), 1, 0);

    int w = screen_w - margin * 2;
    int y = draw_insecure_banner(header_h + margin / 2);

    y = draw_lines(font_sub, DGRAY, margin, y, w, row_h * 2 / 3,
                   config.token[0]
                       ? tr("Keys of the reader: hold Next to choose and again to confirm, "
                            "hold Previous to go back.")
                       : tr("Sign in once as an admin. This reader gets its own key, "
                            "your password is not saved."));
    y += margin / 2;

    y = draw_field(y, tr("Server"), form_server[0] ? form_server : unset,
                   ACT_EDIT_SERVER);
    y = draw_field(y, tr("Admin name"),
                   form_admin_user[0] ? form_admin_user : unset, ACT_EDIT_ADMIN_USER);
    y = draw_field(y, tr("Admin password"),
                   form_admin_pass[0] ? tr("Entered") : unset, ACT_EDIT_ADMIN_PASS);
    y = draw_field(y, tr("Listener"),
                   form_target_user[0] ? form_target_user : tr("The same account"),
                   ACT_EDIT_TARGET_USER);
    y = draw_switch(y, tr("Send listening progress"), !config.no_sync, ACT_TOGGLE_SYNC);

    draw_row_text(margin, y, w, footer_h, tr("Check for updates"), abs_version_string());
    add_row(y, footer_h, ACT_UPDATE);
    y += footer_h + margin / 2;

    draw_lines(font_sub, BLACK, margin, y, w, button_y() - margin / 4 - y, status_message);

    int books = manifest.count > 0;
    draw_buttons(tr("Sign in"), ACT_SIGN_IN, BTN_MAIN,
                 books ? tr("Downloaded books") : tr("Exit"),
                 books ? ACT_DOWNLOADS : ACT_EXIT, BTN_NORMAL);

    finish_screen();
}

/* What the last sync did. Only this strip changes when it is done. */
static void draw_status(int flush)
{
    int h = row_h / 2;

    FillArea(0, status_y, screen_w, h - 1, WHITE);
    draw_line(font_sub, DGRAY, margin, status_y, screen_w - margin * 2, h - 1,
              status_message, ALIGN_LEFT);
    if (flush) PartialUpdate(0, status_y, screen_w, h - 1);
}

static void draw_libraries_screen(void)
{
    ClearScreen();
    row_count = 0;
    draw_header("AudioPocketShelf", 0, 0);

    int y = draw_insecure_banner(header_h);

    /*
     * Sync reports here, not on the setup screen: this is where the app lands
     * on launch. With downloads a sync may still report, so keep its place.
     */
    status_y = y;
    if (status_message[0] || manifest.count > 0) {
        draw_status(0);
        y += row_h / 2;
        DrawLine(margin, y - 1, screen_w - margin, y - 1, LGRAY);
    }

    if (manifest.count > 0) {
        char count[16];
        snprintf(count, sizeof count, "%d", manifest.count);
        y = draw_menu_row(y, UI_ICON_DOWNLOAD, tr("Downloaded books"), count, ACT_DOWNLOADS);
    }

    int bottom = screen_h - footer_h;
    library_pages = 1;
    if (library_count > 0) {
        int per_page = (bottom - y) / footer_h;
        if (library_count > per_page) {
            bottom -= footer_h;             /* the arrows go above the bar */
            per_page--;
        }
        if (per_page < 1) per_page = 1;
        library_pages = (library_count + per_page - 1) / per_page;
        if (library_page >= library_pages) library_page = library_pages - 1;

        int first = library_page * per_page;
        for (int i = first; i < library_count && i < first + per_page; i++) {
            y = draw_menu_row(y, UI_ICON_LIBRARY, libraries[i].name, NULL,
                              ACT_PICK_LIBRARY_BASE + i);
        }
        if (library_pages > 1) draw_pager(bottom, library_page, library_pages);
    } else {
        if (library_count < 0) {
            y = draw_menu_row(y, UI_ICON_UPDATE, tr("Connect"), NULL, ACT_CONNECT);
        }
        draw_lines(font_row, DGRAY, margin, y + margin, screen_w - margin * 2,
                   bottom - y - margin,
                   library_count < 0 ? tr("Not connected yet.")
                                     : tr("No book libraries on this server."));
    }

    draw_bar(UI_ICON_GEAR, tr("Settings"), ACT_OPEN_SETUP,
             UI_ICON_EXIT, tr("Exit"), ACT_EXIT);
    finish_screen();
}

/* ----------------------------------------------------------- dark mode -- */

/*
 * The firmware (6.8 and newer) turns the whole screen dark by itself, but only
 * for apps that say they can bear it. Older ones do not have these functions, so
 * they must not be needed to start the program.
 */
static void allow_dark_mode(void)
{
    void (*set_capability)(int);

    *(void **)&set_capability = dlsym(RTLD_DEFAULT, "IvSetAppCapability");
    if (set_capability != NULL) set_capability(APP_CAPABILITY_SUPPORT_SCREEN_INVERSION);
}

static int is_dark(void)
{
    static bool (*get_inversion)(void);
    static int looked;

    if (!looked) {
        *(void **)&get_inversion = dlsym(RTLD_DEFAULT, "IvGetScreenModeInversion");
        looked = 1;
    }
    return get_inversion != NULL && get_inversion();
}

static void invert_bitmap(ibitmap *bmp)
{
    size_t size = (size_t)bmp->scanline * bmp->height;
    for (size_t i = 0; i < size; i++) bmp->data[i] = (unsigned char)~bmp->data[i];
}

/* The cover, or a note in a frame for a book without one (or not loaded yet). */
static void draw_cover(ibitmap *cover, int x, int y, int w, int h)
{
    if (cover != NULL) {
        /* A picture must not become a negative: invert what will be inverted. */
        int dark = is_dark();
        if (dark) invert_bitmap(cover);
        DrawBitmap(x + (w - cover->width) / 2, y + (h - cover->height) / 2, cover);
        if (dark) invert_bitmap(cover);
        return;
    }
    int s = w * 9 / 20;
    DrawRect(x, y, w, h, LGRAY);
    abs_draw_icon(UI_ICON_AUDIO, x + (w - s) / 2, y + (h - s) / 2, s, DGRAY);
}

/*
 * One row of a book list. `dir` is where a downloaded book is, else NULL.
 *
 * It paints nothing outside of its own height, so a cover arriving later can
 * repaint just its row instead of forcing a full-screen refresh, which on
 * e-ink is both slow and visibly flashy.
 */
static void draw_book_row(int y, const char *id, const char *dir,
                          const char *title, const char *author, const char *meta,
                          int downloaded)
{
    char subtitle[ABS_MAX_NAME + 80];
    int x = margin + cover_w + margin * 3 / 4;
    int small = row_h / 3;
    int w = screen_w - x - margin - (downloaded ? small + margin / 2 : 0);

    /* Covers are only drawn from cache here: fetching happens on a timer,
     * never during a paint. */
    ibitmap *cover = dir != NULL
        ? abs_cover_get_saved(&config, id, dir, cover_w, cover_h)
        : abs_cover_get(&config, id, cover_w, cover_h, 0);
    draw_cover(cover, margin, y + (row_h - cover_h) / 2, cover_w, cover_h);

    if (downloaded) {
        abs_draw_icon(UI_ICON_CHECK, screen_w - margin - small,
                      y + (row_h - small) / 2, small, BLACK);
    }

    snprintf(subtitle, sizeof subtitle, "%s%s%s", author, author[0] ? " · " : "", meta);
    draw_row_text(x, y, w, row_h, title, subtitle);
}

static void draw_item_row(int i, int y)
{
    const char *format = format_label(items[i].ebook);
    char meta[64], dur[32];

    abs_format_duration(items[i].duration, dur, sizeof dur);
    if (format[0] && items[i].duration > 0) {
        snprintf(meta, sizeof meta, "%s · %s", dur, format);
    } else {
        snprintf(meta, sizeof meta, "%s", format[0] ? format : dur);
    }
    draw_book_row(y, items[i].id, NULL, items[i].title, items[i].author, meta,
                  abs_manifest_find(&manifest, items[i].id) != NULL ||
                  ebook_find(items[i].id) != NULL);
}

static const char *group_title(abs_group group)
{
    switch (group) {
    case ABS_GROUP_PROGRESS:  return tr("In progress");
    case ABS_GROUP_GENRES:    return tr("Genres");
    case ABS_GROUP_AUTHORS:   return tr("Authors");
    case ABS_GROUP_SERIES:    return tr("Series");
    case ABS_GROUP_NARRATORS: return tr("Narrators");
    case ABS_GROUP_TAGS:      return tr("Tags");
    default:                  return tr("All books");
    }
}

/* What is in a library. Groups the server has nothing in are left out. */
static void draw_categories_screen(void)
{
    static const ui_icon icons[ABS_GROUP_COUNT] = {
        UI_ICON_LIBRARY, UI_ICON_PLAY, UI_ICON_GENRES, UI_ICON_AUTHOR,
        UI_ICON_SERIES, UI_ICON_NARRATOR, UI_ICON_TAG
    };

    ClearScreen();
    row_count = 0;
    draw_header(current_library_name[0] ? current_library_name : tr("Books"), 1, 1);

    int y = header_h;
    for (int g = 0; g < ABS_GROUP_COUNT; g++) {
        char text[16] = "";
        int count = (g == ABS_GROUP_NONE) ? categories.book_count
                                          : categories.groups[g].count;

        if (g >= ABS_GROUP_GENRES && count == 0) continue;
        if (g != ABS_GROUP_PROGRESS && count >= 0) snprintf(text, sizeof text, "%d", count);
        y = draw_menu_row(y, icons[g], group_title(g), text[0] ? text : NULL,
                          ACT_PICK_GROUP_BASE + g);
    }
    add_search();
    finish_screen();
}

/* All genres, all authors and so on. */
static void draw_category_screen(void)
{
    const abs_category_list *list = &categories.groups[open_group];

    ClearScreen();
    row_count = 0;
    draw_header(group_title(open_group), 1, 0);

    int per_page = (screen_h - header_h - footer_h) / footer_h;
    if (per_page < 1) per_page = 1;
    category_pages = (list->count + per_page - 1) / per_page;
    if (category_pages < 1) category_pages = 1;
    if (category_page >= category_pages) category_page = category_pages - 1;

    int y = header_h;
    int first = category_page * per_page;
    for (int i = first; i < list->count && i < first + per_page; i++) {
        draw_row_text(margin, y, screen_w - margin * 2, footer_h, list->items[i].name, NULL);
        add_row(y, footer_h, ACT_PICK_CATEGORY_BASE + i);
        y += footer_h;
    }

    if (category_pages > 1) draw_pager(screen_h - footer_h, category_page, category_pages);
    finish_screen();
}

static int item_pages(void)
{
    int pages = (items_per_page > 0)
        ? (item_total + items_per_page - 1) / items_per_page : 1;
    return (pages < 1) ? 1 : pages;
}

/*
 * Which of `items` are on screen. The library arrives a page at a time, but a
 * search delivers every hit at once and is paged here.
 */
static int first_visible_item(void)
{
    return search_query[0] ? item_page * items_per_page : 0;
}

static int end_visible_item(void)
{
    int end = first_visible_item() + items_per_page;
    return (end < item_count) ? end : item_count;
}


static void draw_items_screen(void)
{
    char title[192];

    ClearScreen();
    row_count = 0;

    if (search_query[0]) {
        snprintf(title, sizeof title, tr("Search: %s"), search_query);
    } else {
        snprintf(title, sizeof title, "%s",
                 current_group == ABS_GROUP_PROGRESS ? tr("In progress")
                 : current_group != ABS_GROUP_NONE   ? category_name
                 : current_library_name[0]           ? current_library_name
                                                     : tr("Books"));
    }
    draw_header(title, 1, 1);

    int y = header_h;

    if (item_count <= 0) {
        draw_lines(font_row, DGRAY, margin, y + margin, screen_w - margin * 2, row_h,
                   tr("No books here."));
    }

    for (int i = first_visible_item(); i < end_visible_item(); i++) {
        item_row_y[i] = y;
        draw_item_row(i, y);
        add_row(y, row_h, ACT_PICK_ITEM_BASE + i);
        y += row_h;
    }

    if (item_pages() > 1) draw_pager(screen_h - footer_h, item_page, item_pages());
    add_search();
    finish_screen();
}

/*
 * How many bytes of `text` fit in a box, ending between words.
 *
 * DrawTextRect does not say how far it got, so measure prefixes instead. Cuts
 * only happen at white space, which also keeps UTF-8 sequences whole.
 * Uses the current font. Returns the whole length when everything fits.
 */
static int text_that_fits(const char *text, int w, int h)
{
    static char part[ABS_MAX_DESC];
    int len = (int)strlen(text);

    if (len >= (int)sizeof part) len = (int)sizeof part - 1;
    if (TextRectHeight(w, text, ALIGN_LEFT) <= h) return len;

    int fits = 0, limit = len;              /* `limit` is known not to fit */
    while (limit - fits > 1) {
        int cut = (fits + limit) / 2;
        while (cut > fits && text[cut] != ' ' && text[cut] != '\n') cut--;
        if (cut == fits) {                  /* no gap below: look above */
            cut = (fits + limit) / 2 + 1;
            while (cut < limit && text[cut] != ' ' && text[cut] != '\n') cut++;
            if (cut >= limit) break;
        }

        memcpy(part, text, (size_t)cut);
        part[cut] = '\0';
        if (TextRectHeight(w, part, ALIGN_LEFT) <= h) fits = cut;
        else limit = cut;
    }
    return fits;
}


/* The cover on the page of a book. */
static int big_cover_w(void) { return screen_w / 3; }
static int big_cover_h(void) { return screen_w * 2 / 5; }

/*
 * The top of the page of a book: the cover, and beside it the title, the
 * author and `count` lines of facts, the last one in black. Empty ones are
 * left out. Returns the y below, where a thin line is drawn.
 */
static int draw_book_head(ibitmap *cover, const char *title,
                          const char *author, char facts[][160], int count)
{
    int top = header_h + margin;
    int cw = cover != NULL ? cover->width : big_cover_w();
    int ch = cover != NULL ? cover->height : big_cover_w();
    int x = margin + cw + margin;
    int w = screen_w - x - margin;
    int y = top;

    draw_cover(cover, margin, y, cw, ch);

    y = draw_lines(font_title, BLACK, x, y, w, screen_h / 6, title) + margin / 4;
    y = draw_lines(font_row, BLACK, x, y, w, screen_h / 13, author) + margin / 2;
    for (int i = 0; i < count; i++) {
        if (facts[i][0] == '\0') continue;
        y = draw_lines(font_sub, i == count - 1 ? BLACK : DGRAY, x, y, w,
                       screen_h / 16, facts[i]) + margin / 6;
    }

    if (y < top + ch) y = top + ch;
    y += margin / 2;
    FillArea(margin, y, screen_w - margin * 2, 1, LGRAY);
    return y + margin / 2;
}

/* Nothing to listen to, only an e-book? */
static int detail_is_ebook(void)
{
    return detail.track_count == 0 && detail.ebook.ino[0] != '\0';
}

static void draw_detail_screen(void)
{
    int only_ebook = detail_is_ebook();
    int with_ebook = !only_ebook && detail.ebook.ino[0] != '\0';
    static char facts[5][160];
    char dur[32], size[32], pos[32];

    ClearScreen();
    row_count = 0;
    draw_header(tr("Book"), 1, 0);

    memset(facts, 0, sizeof facts);
    abs_format_duration(detail.duration, dur, sizeof dur);
    abs_format_size(detail.size, size, sizeof size);
    if (detail.narrator[0]) {
        snprintf(facts[0], sizeof facts[0], tr("Read by: %s"), detail.narrator);
    }
    snprintf(facts[1], sizeof facts[1], "%s", detail.series);
    snprintf(facts[2], sizeof facts[2], "%s · %s%s%s",
             only_ebook ? format_label(detail.ebook_format) : dur, size,
             detail.published_year[0] ? " · " : "", detail.published_year);
    if (!only_ebook) {
        snprintf(facts[3], sizeof facts[3], tr("Files: %d · Chapters: %d"),
                 detail.num_tracks, detail.num_chapters);
    }
    if (server_position == -2) {
        snprintf(facts[4], sizeof facts[4], "%s",
                 only_ebook ? tr("Finished reading") : tr("Finished"));
    } else if (server_position > 0) {
        abs_format_duration(server_position, pos, sizeof pos);
        snprintf(facts[4], sizeof facts[4], tr("Listened: %s of %s"), pos, dur);
    }

    int y = draw_book_head(abs_cover_get(&config, detail.id, big_cover_w(), big_cover_h(), 0),
                           detail.title, detail.subtitle[0] && !detail.author[0]
                               ? detail.subtitle : detail.author,
                           facts, 5);

    /* Description fills whatever is left, a page at a time. */
    int w = screen_w - margin * 2;
    int h = button_y() - margin / 2 - y - (with_ebook ? footer_h : 0);
    desc_next = 0;
    if (h > 0 && detail.description[0]) {
        static char shown[ABS_MAX_DESC];
        const char *text = detail.description + desc_start[desc_page];
        int strip = footer_h * 2 / 3;

        SetFont(font_row, BLACK);
        int n = text_that_fits(text, w, h);
        int paged = desc_page > 0 || text[n] != '\0';
        if (paged) {                        /* make room for the arrows */
            h -= strip;
            n = text_that_fits(text, w, h);
        }
        int next = n;
        while (text[next] == ' ' || text[next] == '\n') next++;

        /* n == 0: not even one word fits, so there is nothing to page by. */
        desc_next = (n > 0 && text[next] != '\0') ? desc_start[desc_page] + next : 0;
        if (n == 0) n = (int)strlen(text);

        snprintf(shown, sizeof shown, "%.*s", n, text);
        DrawTextRect(margin, y, w, h, shown, ALIGN_LEFT);

        if (paged) {
            int s = strip * 2 / 3;
            int sy = y + h;
            abs_draw_icon(UI_ICON_BACK, margin, sy + (strip - s) / 2, s,
                          desc_page > 0 ? BLACK : LGRAY);
            abs_draw_icon(UI_ICON_NEXT, screen_w - margin - s, sy + (strip - s) / 2, s,
                          desc_next > 0 ? BLACK : LGRAY);
            add_row_at(0, y, screen_w / 3, h + strip, ACT_SCROLL_UP);
            add_row_at(screen_w / 3, y, screen_w - screen_w / 3, h + strip, ACT_SCROLL_DOWN);
        }
    } else if (!detail.description[0]) {
        draw_lines(font_sub, DGRAY, margin, y, w, h, tr("No description."));
    }

    /* An audiobook with an e-book beside it: the buttons are for listening. */
    if (with_ebook) {
        char value[64];
        abs_format_size(detail.ebook.size, size, sizeof size);
        snprintf(value, sizeof value, "%s · %s", format_label(detail.ebook_format), size);
        draw_menu_row(button_y() - margin / 2 - footer_h, UI_ICON_EBOOK,
                      ebook_find(detail.id) != NULL ? tr("Read the e-book")
                                                    : tr("Download the e-book"),
                      value, ACT_EBOOK);
    }

    /* Always the same buttons; what cannot be used now is gray. */
    if (only_ebook && ebook_find(detail.id) != NULL) {
        draw_buttons(tr("Read"), ACT_EBOOK, BTN_MAIN, tr("Delete"), ACT_DELETE, BTN_NORMAL);
    } else if (only_ebook) {
        char label[64];
        abs_format_size(detail.ebook.size, size, sizeof size);
        snprintf(label, sizeof label, tr("Download (%s)"), size);
        draw_buttons(label, ACT_EBOOK, BTN_MAIN, tr("Delete"), ACT_NONE, BTN_OFF);
    } else if (abs_manifest_find(&manifest, detail.id) != NULL) {
        draw_buttons(tr("Play"), ACT_PLAY, BTN_MAIN, tr("Delete"), ACT_DELETE, BTN_NORMAL);
    } else {
        char label[64];
        abs_format_size(detail.tracks_total_size, size, sizeof size);
        snprintf(label, sizeof label, tr("Download (%s)"), size);
        draw_buttons(label, ACT_DOWNLOAD, detail.track_count > 0 ? BTN_MAIN : BTN_OFF,
                     tr("Delete"), ACT_NONE, BTN_OFF);
    }
    finish_screen();
}

/*
 * The download screen is split in two.
 *
 * Only the counter, bar and byte total change while a transfer runs, so they
 * live in their own strip that is repainted with PartialUpdate. Repainting
 * the whole screen would mean a full e-ink refresh -- a visible flash -- every
 * second for the length of a 300 MB download.
 */
static int dl_dyn_y, dl_dyn_h;

static void draw_download_dynamic(int flush)
{
    const abs_dl_status *st = abs_dl_status_get();
    char line[ABS_MAX_NAME + 64], done_s[32], total_s[32];

    if (dl_dyn_h <= 0) return;

    FillArea(0, dl_dyn_y, screen_w, dl_dyn_h, WHITE);

    int y = dl_dyn_y;
    int w = screen_w - margin * 2;
    int pct = 0;
    if (st->total_bytes > 0) {
        pct = (int)((st->done_bytes * 100) / st->total_bytes);
        if (pct > 100) pct = 100;
    }

    int bar_h = row_h / 3;
    fill_round(margin, y, w, bar_h, margin / 4, line_width(), BLACK, WHITE);
    if (pct > 0) FillArea(margin + 6, y + 6, (w - 12) * pct / 100, bar_h - 12, BLACK);
    y += bar_h + margin / 2;

    abs_format_size(st->done_bytes, done_s, sizeof done_s);
    abs_format_size(st->total_bytes, total_s, sizeof total_s);
    snprintf(line, sizeof line, tr("%s of %s (%d %%)"), done_s, total_s, pct);
    draw_line(font_row, BLACK, margin, y, w, row_h / 2, line, ALIGN_LEFT);
    y += row_h / 2;

    snprintf(line, sizeof line, tr("File %d of %d · %s"),
             st->track_index + 1, st->track_count, st->current_name);
    draw_line(font_sub, DGRAY, margin, y, w, row_h / 3, line, ALIGN_LEFT);

    if (flush) PartialUpdate(0, dl_dyn_y, screen_w, dl_dyn_h);
}

static void draw_download_screen(void)
{
    const abs_dl_status *st = abs_dl_status_get();
    int w = screen_w - margin * 2;

    ClearScreen();
    row_count = 0;
    draw_header(tr("Downloading"), 1, 0);

    int y = draw_lines(font_title, BLACK, margin, header_h + margin, w, screen_h / 6,
                       dl_entry.title) + margin;

    /* Everything that changes during the transfer lives in this strip. */
    dl_dyn_y = y;
    dl_dyn_h = row_h / 3 + margin / 2 + row_h / 2 + row_h / 3;
    if (st->track_count > 0) draw_download_dynamic(0);
    y += dl_dyn_h + margin;

    int running = st->state == DL_RUNNING;
    draw_lines(running ? font_sub : font_row, running ? DGRAY : BLACK, margin, y, w,
               button_y() - margin - y,
               running ? tr("The reader stays awake while downloading.") : st->message);

    if (running) draw_button(margin, w, tr("Cancel"), ACT_CANCEL_DL, BTN_NORMAL);
    else draw_button(margin, w, tr("Back to the book"), ACT_BACK_TO_ITEMS, BTN_MAIN);
    finish_screen();
}

/* ------------------------------------------------------ downloaded books -- */

/* Where the stock player is in this book, in seconds; 0 if never opened. */
static double local_position(const abs_download *entry)
{
    for (int i = 0; i < pb_count; i++) {
        size_t len = strlen(entry->dir);
        if (strncmp(pb_states[i].path, entry->dir, len) != 0 ||
            pb_states[i].path[len] != '/') continue;

        double duration = (entry->duration > 0) ? entry->duration
                                                : pb_states[i].duration;
        return abs_sync_position_seconds(pb_states[i].raw_loc, duration);
    }
    return 0;
}

static void read_positions(void)
{
    pb_count = abs_pbdb_read_states(pb_states, ABS_MAX_PB_BOOKS);
    if (pb_count < 0) pb_count = 0;
}


static void draw_downloads_screen(void)
{
    char line[160], used[32], room[32];
    long long total = 0;

    ClearScreen();
    row_count = 0;
    draw_header(tr("Downloaded books"), 1, 0);

    int y = header_h;
    int w = screen_w - margin * 2;

    /* Usually the reason for being here instead of in the library. */
    if (status_message[0]) {
        y = draw_lines(font_sub, BLACK, margin, y + margin / 3, w, row_h / 2,
                       status_message);
    }

    for (int i = 0; i < manifest.count; i++) total += manifest.items[i].size;
    abs_format_size(total, used, sizeof used);
    abs_format_size(abs_dl_free_space(), room, sizeof room);
    snprintf(line, sizeof line, tr("Books: %d · %s · Free space: %s"),
             manifest.count, used, room);
    draw_line(font_sub, DGRAY, margin, y, w, row_h * 2 / 5, line, ALIGN_LEFT);
    y += row_h * 2 / 5;
    DrawLine(margin, y - 1, screen_w - margin, y - 1, LGRAY);

    int bottom = screen_h - footer_h;
    int per_page = (bottom - y) / row_h;
    if (manifest.count > per_page) {
        bottom -= footer_h;                 /* the arrows go above the bar */
        per_page = (bottom - y) / row_h;
    }
    if (per_page < 1) per_page = 1;
    downloads_pages = (manifest.count + per_page - 1) / per_page;
    if (downloads_pages < 1) downloads_pages = 1;
    if (downloads_page >= downloads_pages) downloads_page = downloads_pages - 1;

    if (manifest.count == 0) {
        draw_lines(font_row, DGRAY, margin, y + margin, w, row_h, tr("No books here."));
    }

    int first = downloads_page * per_page;
    for (int i = first; i < manifest.count && i < first + per_page; i++) {
        const abs_download *e = &manifest.items[i];
        double pos = local_position(e);
        char meta[64];

        abs_format_size(e->size, used, sizeof used);
        if (pos > 0 && e->duration > 0) {
            snprintf(meta, sizeof meta, "%s · %d %%", used,
                     (int)(pos * 100 / e->duration));
        } else if (abs_is_ebook_path(e->dir)) {
            snprintf(meta, sizeof meta, "%s · %s", file_format(e->dir), used);
        } else {
            snprintf(meta, sizeof meta, "%s", used);
        }
        draw_book_row(y, abs_key_item(e->item_id), e->dir, e->title, e->author, meta, 0);
        add_row(y, row_h, ACT_PICK_LOCAL_BASE + i);
        y += row_h;
    }

    if (downloads_pages > 1) draw_pager(bottom, downloads_page, downloads_pages);

    if (library_count >= 0) {
        draw_bar(UI_ICON_LIBRARY, tr("Libraries"), ACT_SHOW_LIBRARIES,
                 UI_ICON_GEAR, tr("Settings"), ACT_OPEN_SETUP);
    } else {
        draw_bar(UI_ICON_UPDATE, tr("Connect"), ACT_CONNECT,
                 UI_ICON_GEAR, tr("Settings"), ACT_OPEN_SETUP);
    }
    finish_screen();
}

static void draw_local_screen(void)
{
    static char facts[2][160];
    const abs_download *e = abs_manifest_find(&manifest, local_id);
    char dur[32], other[32];

    if (e == NULL) {                        /* deleted meanwhile */
        current_screen = SCREEN_DOWNLOADS;
        draw_downloads_screen();
        return;
    }

    ClearScreen();
    row_count = 0;
    draw_header(tr("Book"), 1, 0);

    int ebook = abs_is_ebook_path(e->dir);
    abs_format_duration(e->duration, dur, sizeof dur);
    abs_format_size(e->size, other, sizeof other);
    snprintf(facts[0], sizeof facts[0], "%s · %s", ebook ? file_format(e->dir) : dur, other);

    double pos = local_position(e);
    if (ebook) {
        facts[1][0] = '\0';
    } else if (pos > 0) {
        abs_format_duration(pos, other, sizeof other);
        snprintf(facts[1], sizeof facts[1], tr("Listened: %s of %s"), other, dur);
    } else {
        snprintf(facts[1], sizeof facts[1], "%s", tr("Not started on this reader"));
    }

    int y = draw_book_head(abs_cover_get_saved(&config, abs_key_item(e->item_id), e->dir,
                                               big_cover_w(), big_cover_h()),
                           e->title, e->author, facts, 2);
    draw_lines(font_sub, DGRAY, margin, y, screen_w - margin * 2, row_h,
               ebook ? tr("This book can be read without Wi-Fi.")
                     : tr("This book plays without Wi-Fi."));

    draw_buttons(ebook ? tr("Read") : tr("Play"), ACT_PLAY_LOCAL, BTN_MAIN,
                 tr("Delete"), ACT_DELETE_LOCAL, BTN_NORMAL);
    finish_screen();
}

static void draw_current_screen(void)
{
    switch (current_screen) {
    case SCREEN_SETUP:     draw_setup_screen();     break;
    case SCREEN_LIBRARIES: draw_libraries_screen(); break;
    case SCREEN_ITEMS:     draw_items_screen();     break;
    case SCREEN_DETAIL:    draw_detail_screen();    break;
    case SCREEN_DOWNLOAD:  draw_download_screen();  break;
    case SCREEN_DOWNLOADS: draw_downloads_screen(); break;
    case SCREEN_LOCAL:     draw_local_screen();     break;
    case SCREEN_CATEGORIES: draw_categories_screen(); break;
    case SCREEN_CATEGORY:  draw_category_screen();  break;
    }
}


/*
 * Paint a full-screen status and flush it before doing something blocking.
 *
 * inkview is single-threaded: anything slow in the event handler freezes the
 * UI and swallows taps. We cannot avoid that for NetConnect (which can take
 * ~30s while the radio wakes and associates), but we can make sure the screen
 * says what is happening instead of looking dead.
 */
static void draw_wait(const char *msg, const char *hint)
{
    ClearScreen();

    /* Drop the previous screen's hit targets: a tap landing while we are
     * blocked would otherwise fire whatever used to be at that spot. */
    row_count = 0;

    draw_header("AudioPocketShelf", 0, 0);

    SetFont(font_row, BLACK);
    DrawTextRect(margin, screen_h / 2 - row_h, screen_w - margin * 2, row_h, msg,
                 ALIGN_CENTER | VALIGN_MIDDLE);
    SetFont(font_sub, DGRAY);
    DrawTextRect(margin, screen_h / 2, screen_w - margin * 2, row_h,
                 hint, ALIGN_CENTER);

    show_screen();
}

static void draw_busy(const char *msg)
{
    draw_wait(msg, tr("The first connection can take up to a minute."));
}

static void fail(const char *msg)
{
    wipe_password();
    snprintf(status_message, sizeof status_message, "%s", msg);
    current_screen = SCREEN_SETUP;
    draw_current_screen();
}

/*
 * Open the list of downloaded books.
 *
 * The stock player can delete books too, so entries whose files are gone are
 * dropped here -- but only if the audiobook folder itself can be read, or a
 * storage hiccup would wipe the whole list.
 */
static void show_downloads(void)
{
    DIR *d = opendir(ABS_APP_DIR);          /* is the storage there at all? */
    if (d != NULL) {
        int dropped = 0;
        closedir(d);
        for (int i = manifest.count - 1; i >= 0; i--) {
            if (download_present(manifest.items[i].dir)) continue;
            abs_log("download vanished, forgetting %s", manifest.items[i].item_id);
            abs_manifest_remove(&manifest, manifest.items[i].item_id);
            dropped = 1;
        }
        if (dropped) manifest_save();
    }

    read_positions();
    current_screen = SCREEN_DOWNLOADS;
    draw_current_screen();
}

/*
 * The server cannot be reached. What is on the device still plays, so that is
 * where to go; the setup screen is only useful when nothing is.
 */
static void fail_offline(const char *msg)
{
    if (manifest.count == 0) { fail(msg); return; }

    wipe_password();
    snprintf(status_message, sizeof status_message, "%s", msg);
    downloads_page = 0;
    show_downloads();
}

/* A bad key can only be fixed in setup; anything else is the server's trouble. */
static void fail_http(long status, const char *msg)
{
    if (status == 401 || status == 403) fail(msg);
    else fail_offline(msg);
}

/* ------------------------------------------------------------- libraries -- */

static void fetch_libraries(void)
{
    char url[ABS_MAX_URL + 64];
    abs_http_response res;

    abs_config_status vs = abs_config_validate(&config);
    if (vs != ABS_CONFIG_OK) {
        fail(abs_config_status_message(vs));
        return;
    }

    char neterr[192];
    unsigned long t0 = abs_now_ms();
    if (!abs_net_connect(neterr, sizeof neterr)) {
        abs_log("net connect FAILED after %lums", abs_now_ms() - t0);
        fail_offline(neterr);
        return;
    }
    abs_log("net connect took %lums", abs_now_ms() - t0);

    draw_busy(tr("Loading libraries..."));

    if (abs_url_libraries(&config, url, sizeof url) == 0) {
        fail(tr("Server address is too long."));
        return;
    }

    t0 = abs_now_ms();
    int ok = abs_http_get(&config, url, &res, RESPONSE_CAP);
    abs_log("libraries request took %lums", abs_now_ms() - t0);

    if (!ok) { fail_offline(res.error); return; }

    const char *status_msg = abs_http_status_message(res.status);
    if (status_msg != NULL) {
        abs_http_free(&res);
        fail_http(res.status, status_msg);
        return;
    }

    int n = abs_parse_libraries(res.data, libraries, MAX_LIBRARIES);
    abs_http_free(&res);

    if (n < 0) {
        fail(tr("Unexpected reply. Is that address an Audiobookshelf server?"));
        return;
    }

    library_count = n;
    status_message[0] = '\0';
    abs_log("fetched %d book libraries", n);

    /* Report anything the stock player recorded while we were not running.
     * Deferred so the list paints first. */
    if (manifest.count > 0 && !config.no_sync) {
        SetWeakTimer("abs_sync", sync_cb, 400);
    }

    /* Carry on into wherever the user was when the app was last closed. */
    if (restoring && restore.library_id[0]) {
        for (int i = 0; i < library_count; i++) {
            if (strcmp(libraries[i].id, restore.library_id) == 0) {
                snprintf(current_library_id, sizeof current_library_id, "%s",
                         restore.library_id);
                snprintf(current_library_name, sizeof current_library_name, "%s",
                         restore.library_name[0] ? restore.library_name
                                                 : libraries[i].name);
                if (restore.screen == SCREEN_CATEGORIES ||
                    restore.screen == SCREEN_CATEGORY) {
                    restoring = 0;
                    show_categories();
                    return;
                }
                item_page = restore.page;
                current_group = (abs_group)restore.group;
                snprintf(category, sizeof category, "%s", restore.category);
                snprintf(category_name, sizeof category_name, "%s", restore.category_name);
                draw_busy(tr("Loading books..."));
                fetch_items();
                return;
            }
        }
        /* The library is gone from the server -- fall back to the list. */
        restoring = 0;
    }

    current_screen = SCREEN_LIBRARIES;
    draw_current_screen();
}

/* -------------------------------------------------------------- browsing -- */

/*
 * Shared prologue for any request made after setup: make sure we have a
 * usable config and a network, painting the reason if not.
 * Returns 1 when it is safe to issue the request.
 */
static int ready_to_request(void)
{
    abs_config_status vs = abs_config_validate(&config);
    if (vs != ABS_CONFIG_OK) {
        fail(abs_config_status_message(vs));
        return 0;
    }

    char neterr[192];
    unsigned long t0 = abs_now_ms();
    if (!abs_net_connect(neterr, sizeof neterr)) {
        abs_log("net connect FAILED after %lums", abs_now_ms() - t0);
        fail_offline(neterr);
        return 0;
    }
    return 1;
}

static void fetch_categories(void)
{
    char url[ABS_MAX_URL + 128];
    abs_http_response res;

    if (!ready_to_request()) return;

    if (abs_url_categories(&config, current_library_id, url, sizeof url) == 0) {
        fail(tr("Server address is too long."));
        return;
    }

    unsigned long t0 = abs_now_ms();
    int ok = abs_http_get(&config, url, &res, RESPONSE_CAP);
    abs_log("categories request took %lums", abs_now_ms() - t0);

    if (!ok) { fail_offline(res.error); return; }
    if (res.status == 401 || res.status == 403) {
        abs_http_free(&res);
        fail(abs_http_status_message(res.status));
        return;
    }

    /* A server that does not know this still has books: the screen then offers
     * just those. */
    abs_categories_free(&categories);
    if (!abs_parse_categories(res.data, &categories)) {
        abs_log("no categories in the reply, HTTP %ld", res.status);
    }
    abs_http_free(&res);

    snprintf(categories_library, sizeof categories_library, "%s", current_library_id);
    category_page = 0;
    current_screen = SCREEN_CATEGORIES;
    draw_current_screen();
}

/* The ways into the current library; loaded once, until it is opened again. */
static void show_categories(void)
{
    if (strcmp(categories_library, current_library_id) != 0) {
        draw_busy(tr("Loading categories..."));
        SetWeakTimer("abs_categories", fetch_categories, 200);
        return;
    }
    current_screen = SCREEN_CATEGORIES;
    draw_current_screen();
}

static void fetch_items(void)
{
    char url[ABS_MAX_URL + ABS_MAX_FILTER + 128];
    char filter[ABS_MAX_FILTER + 64];
    abs_http_response res;

    if (!ready_to_request()) return;

    if (abs_build_filter(current_group, category, filter, sizeof filter) == 0 ||
        abs_url_library_items(&config, current_library_id, item_page,
                              items_per_page, filter, url, sizeof url) == 0) {
        fail(tr("Server address is too long."));
        return;
    }

    unsigned long t0 = abs_now_ms();
    int ok = abs_http_get(&config, url, &res, RESPONSE_CAP);
    abs_log("items request took %lums", abs_now_ms() - t0);

    if (!ok) { fail_offline(res.error); return; }

    const char *status_msg = abs_http_status_message(res.status);
    if (status_msg != NULL) {
        abs_http_free(&res);
        fail_http(res.status, status_msg);
        return;
    }

    int n = abs_parse_items(res.data, items, MAX_ITEMS, &item_total);
    abs_http_free(&res);

    if (n < 0) { fail(tr("Could not read the book list.")); return; }

    /* Server-supplied, and it feeds the page-count arithmetic. */
    if (item_total < 0) item_total = 0;
    if (item_total > 1000000) item_total = 1000000;

    item_count = n;
    abs_log("page %d: %d items of %d total", item_page, n, item_total);

    current_screen = SCREEN_ITEMS;
    draw_current_screen();
    start_cover_loading();

    if (restoring) {
        char wanted[ABS_MAX_ID];
        snprintf(wanted, sizeof wanted, "%s", restore.item_id);
        restoring = 0;                       /* only restore once */
        if (restore.screen == SCREEN_DETAIL && wanted[0]) {
            fetch_detail(wanted);
        }
    }
}

static void fetch_search(void)
{
    char url[ABS_MAX_URL + 640];
    abs_http_response res;

    if (!ready_to_request()) return;

    if (abs_url_search(&config, current_library_id, search_query, MAX_ITEMS,
                       url, sizeof url) == 0) {
        fail(tr("That search is too long."));
        return;
    }

    unsigned long t0 = abs_now_ms();
    int ok = abs_http_get(&config, url, &res, RESPONSE_CAP);
    abs_log("search request took %lums", abs_now_ms() - t0);

    if (!ok) { fail_offline(res.error); return; }

    const char *status_msg = abs_http_status_message(res.status);
    if (status_msg != NULL) {
        abs_http_free(&res);
        fail_http(res.status, status_msg);
        return;
    }

    int n = abs_parse_search_items(res.data, items, MAX_ITEMS);
    abs_http_free(&res);

    if (n < 0) { fail(tr("Could not read the search results.")); return; }

    item_count = n;
    item_total = n;
    item_page = 0;
    abs_log("search \"%s\": %d result(s)", search_query, n);

    current_screen = SCREEN_ITEMS;
    draw_current_screen();
    start_cover_loading();
}

/*
 * Ask the server how far a book has been played.
 * 1 = known, 0 = nothing recorded yet, -1 = could not find out.
 */
static int fetch_server_progress(const char *item_id, double *position,
                                 int *finished)
{
    char url[ABS_MAX_URL + 96];
    abs_http_response res;
    double duration = 0;

    if (abs_url_progress(&config, item_id, url, sizeof url) == 0) return -1;
    if (!abs_http_get(&config, url, &res, 64 * 1024)) return -1;

    int known = -1;
    if (res.status == 404) {
        known = 0;
    } else if (res.status == 200 &&
               abs_parse_progress(res.data, position, &duration, finished)) {
        known = 1;
    }
    abs_http_free(&res);
    return known;
}

static void fetch_detail(const char *item_id)
{
    char url[ABS_MAX_URL + 128];
    abs_http_response res;

    if (!ready_to_request()) return;

    if (abs_url_item(&config, item_id, url, sizeof url) == 0) {
        fail(tr("Server address is too long."));
        return;
    }

    unsigned long t0 = abs_now_ms();
    int ok = abs_http_get(&config, url, &res, RESPONSE_CAP);
    abs_log("detail request took %lums", abs_now_ms() - t0);

    if (!ok) { fail_offline(res.error); return; }

    const char *status_msg = abs_http_status_message(res.status);
    if (status_msg != NULL) {
        abs_http_free(&res);
        fail_http(res.status, status_msg);
        return;
    }

    int parsed = abs_parse_item_detail(res.data, &detail);
    abs_http_free(&res);

    if (!parsed) { fail(tr("Could not read that book's details.")); return; }

    /*
     * Deleting a book is the native player's job, so our record can go stale.
     * Drop it if the files are gone; the screen then offers Download again
     * rather than a Play button that opens nothing.
     */
    const abs_download *known[2] = { ebook_find(detail.id),
                                     abs_manifest_find(&manifest, detail.id) };
    int gone[2];
    for (int i = 0; i < 2; i++) gone[i] = known[i] != NULL && !download_present(known[i]->dir);
    if (gone[0] || gone[1]) {
        char key[ABS_MAX_ID];
        abs_log("download vanished, forgetting %s", detail.id);
        abs_ebook_key(detail.id, key, sizeof key);
        if (gone[0]) abs_manifest_remove(&manifest, key);
        if (gone[1]) abs_manifest_remove(&manifest, detail.id);
        manifest_save();
    }

    desc_page = 0;
    desc_start[0] = 0;
    desc_next = 0;
    server_position = -1;

    /*
     * What does the server think? Cheap, and it is how a reader sees progress
     * made on another device -- we deliberately do not write position back to
     * the firmware, so showing it is the honest half of that.
     */
    double ct = 0;
    int finished = 0;
    if (fetch_server_progress(detail.id, &ct, &finished) > 0) {
        server_position = finished ? -2 : ct;
    }

    /*
     * Warm the cover before the first paint. Fetching between two paints cost
     * a second full-screen refresh for no benefit, since the fetch blocks
     * either way.
     */
    abs_cover_get(&config, detail.id, big_cover_w(), big_cover_h(), 1);

    current_screen = SCREEN_DETAIL;
    draw_current_screen();
}

/* ---------------------------------------------------------------- sign-in -- */

/* Find the id of `username` in the fetched user list. NULL if absent. */
static const char *find_user_id(const char *username, int count)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(users[i].username, username) == 0) return users[i].id;
    }
    /* Usernames are case-sensitive server-side, but a typed capital is a
     * likely slip, so fall back to a case-insensitive match. */
    for (int i = 0; i < count; i++) {
        if (strcasecmp(users[i].username, username) == 0) return users[i].id;
    }
    return NULL;
}

static void do_sign_in(void)
{
    char url[ABS_MAX_URL + 64];
    char body[ABS_MAX_USERNAME + ABS_MAX_PASSWORD + 128];
    char access_token[ABS_MAX_TOKEN];
    char self_id[ABS_MAX_ID];
    abs_http_response res;

    status_message[0] = '\0';

    snprintf(config.server, sizeof config.server, "%s", form_server);
    abs_config_normalize_server(config.server);

    if (config.server[0] == '\0') { fail(tr("Set the server address first.")); return; }
    if (strncmp(config.server, "http://", 7) != 0 &&
        strncmp(config.server, "https://", 8) != 0) {
        fail(tr("Server must start with http:// or https://"));
        return;
    }
    if (form_admin_user[0] == '\0') { fail(tr("Enter the admin name.")); return; }
    if (form_admin_pass[0] == '\0') { fail(tr("Enter the admin password.")); return; }

    /* The caller already painted "Connecting to Wi-Fi...". */
    char neterr[192];
    unsigned long t0 = abs_now_ms();
    if (!abs_net_connect(neterr, sizeof neterr)) {
        abs_log("net connect FAILED after %lums", abs_now_ms() - t0);
        fail(neterr);
        return;
    }
    abs_log("net connect took %lums", abs_now_ms() - t0);

    draw_busy(tr("Signing in..."));

    /* --- 1. log in ------------------------------------------------------- */
    if (abs_url_login(&config, url, sizeof url) == 0 ||
        abs_build_login_body(form_admin_user, form_admin_pass,
                             body, sizeof body) == 0) {
        fail(tr("Out of memory."));
        return;
    }

    int ok = abs_http_post_json(&config, url, body, NULL, &res, RESPONSE_CAP);
    memset(body, 0, sizeof body);       /* held the password */
    wipe_password();

    if (!ok) { fail(res.error); return; }

    if (res.status == 401 || res.status == 403) {
        abs_http_free(&res);
        fail(tr("Server rejected that username or password."));
        return;
    }
    if (res.status >= 400) {
        long st = res.status;
        abs_http_free(&res);
        char msg[128];
        snprintf(msg, sizeof msg, tr("Sign-in failed (HTTP %ld)."), st);
        fail(msg);
        return;
    }

    int parsed = abs_parse_login(res.data, access_token, sizeof access_token,
                                 self_id, sizeof self_id);
    abs_http_free(&res);

    if (!parsed) {
        fail(tr("Signed in, but the reply had no access token."));
        return;
    }
    abs_log("signed in as %s", form_admin_user);
    draw_busy(tr("Creating API key..."));

    /* --- 2. resolve which user the key is for ---------------------------- */
    const char *target_id = self_id;
    int want_other = (form_target_user[0] != '\0' &&
                      strcmp(form_target_user, form_admin_user) != 0);

    if (want_other) {
        if (abs_url_users(&config, url, sizeof url) == 0) {
            fail(tr("Server address is too long."));
            return;
        }

        ok = abs_http_get_auth(&config, url, access_token, &res, RESPONSE_CAP);
        if (!ok) { fail(res.error); return; }

        if (res.status == 403) {
            abs_http_free(&res);
            fail(tr("That account is not an admin, so it cannot create keys for "
                    "other users. Leave the listener empty to use the same account."));
            return;
        }
        if (res.status >= 400) {
            long st = res.status;
            abs_http_free(&res);
            char msg[128];
            snprintf(msg, sizeof msg, tr("Could not list users (HTTP %ld)."), st);
            fail(msg);
            return;
        }

        int n = abs_parse_users(res.data, users, MAX_USERS);
        abs_http_free(&res);

        if (n <= 0) { fail(tr("Could not read the user list.")); return; }

        const char *found = find_user_id(form_target_user, n);
        if (found == NULL) {
            char msg[256];
            snprintf(msg, sizeof msg, tr("No user called \"%s\" on this server."),
                     form_target_user);
            fail(msg);
            return;
        }
        target_id = found;
    }

    /* --- 3. mint the key ------------------------------------------------- */
    char key_name[128];
    const char *model = GetDeviceModel();
    snprintf(key_name, sizeof key_name, "PocketBook %s", model ? model : "reader");

    if (abs_url_api_keys(&config, url, sizeof url) == 0 ||
        abs_build_api_key_body(key_name, target_id, body, sizeof body) == 0) {
        fail(tr("Out of memory."));
        return;
    }

    ok = abs_http_post_json(&config, url, body, access_token, &res, RESPONSE_CAP);
    if (!ok) { fail(res.error); return; }

    if (res.status == 403) {
        abs_http_free(&res);
        fail(tr("Not allowed to create a key for that account. Creating one for "
             "the root user requires signing in as root."));
        return;
    }
    if (res.status >= 400) {
        long st = res.status;
        abs_http_free(&res);
        char msg[160];
        snprintf(msg, sizeof msg,
                 tr("Could not create key (HTTP %ld). Admin rights are required."), st);
        fail(msg);
        return;
    }

    char key[ABS_MAX_TOKEN];
    parsed = abs_parse_api_key(res.data, key, sizeof key);
    abs_http_free(&res);

    if (!parsed) {
        fail(tr("Key created, but the server did not return it. Check the API "
             "Keys page on the server."));
        return;
    }

    snprintf(config.token, sizeof config.token, "%s", key);
    memset(key, 0, sizeof key);
    memset(access_token, 0, sizeof access_token);

    if (!config_save()) {
        fail(tr("Got a key but could not save it to the device."));
        return;
    }

    abs_log("stored new api key");
    fetch_libraries();
}

/*
 * Load one cover per tick, then repaint just that row.
 *
 * Fetch-and-decode is far too slow to do for a whole page inside a paint: the
 * list would sit blank for several seconds. Doing one per timer tick lets the
 * list appear immediately and fill in, and keeps taps responsive between
 * ticks.
 */
static void cover_tick_cb(void)
{
    if (current_screen != SCREEN_ITEMS) return;      /* user moved on */
    if (dialog_open) {
        SetWeakTimer("abs_covers", cover_tick_cb, 500);
        return;
    }
    if (cover_load_index >= end_visible_item()) return;

    int i = cover_load_index++;
    ibitmap *bmp = abs_cover_get(&config, items[i].id, cover_w, cover_h, 1);

    if (bmp != NULL && i < MAX_ITEMS) {
        int y = item_row_y[i];
        FillArea(0, y, screen_w, row_h, WHITE);
        draw_item_row(i, y);
        if (picking) draw_pick(BLACK, 0);
        PartialUpdate(0, y, screen_w, row_h);
    }

    if (cover_load_index < end_visible_item()) {
        SetWeakTimer("abs_covers", cover_tick_cb, 50);
    }
}

static void start_cover_loading(void)
{
    cover_load_index = first_visible_item();
    if (item_count > 0 && cover_w > 0) {
        SetWeakTimer("abs_covers", cover_tick_cb, 250);
    }
}

/*
 * Drive the transfer from a timer, repainting the progress bar as it moves.
 *
 * The pump itself is non-blocking (curl_multi), so the event loop keeps
 * running between ticks -- which is what makes Cancel work at all.
 */
static void dl_pump_cb(void)
{
    static int repaint_counter;

    int still_running = abs_dl_pump();
    const abs_dl_status *st = abs_dl_status_get();

    if (still_running) {
        /* Repaint about once a second: the bar has to move, but a full e-ink
         * refresh every 100ms would make the device unusable. */
        if (++repaint_counter >= 10) {
            repaint_counter = 0;
            if (current_screen == SCREEN_DOWNLOAD && !dialog_open) draw_download_dynamic(1);
        }
        SetWeakTimer("abs_dl", dl_pump_cb, 100);
        return;
    }

    repaint_counter = 0;

    if (st->state == DL_DONE && dl_entry.item_id[0] != '\0') {
        /* Drop the cover in beside the audio. Usually free -- the disk cache
         * is already warm from viewing the book. An e-book has its own, and
         * the firmware's library wants to hear about it. */
        if (abs_is_ebook_path(dl_entry.dir)) BookReady(dl_entry.dir);
        else abs_cover_save_beside(&config, dl_entry.item_id, dl_entry.dir);

        dl_entry.size = st->done_bytes;
        abs_manifest_put(&manifest, &dl_entry);
        manifest_save();
        abs_log("recorded download: %s -> %s", dl_entry.item_id, dl_entry.dir);
    }

    if (current_screen == SCREEN_DOWNLOAD) draw_current_screen();
}

/*
 * Push listening progress to Audiobookshelf.
 *
 * We cannot observe playback as it happens -- the firmware terminates this app
 * when a book opens -- so this runs at launch and reports what the stock
 * player recorded since last time. It therefore also captures listening done
 * entirely outside this app, which live polling never could.
 */
static int push_progress(const char *item_id, double pos, double duration)
{
    char url[ABS_MAX_URL + 96];
    char body[256];
    abs_http_response res;

    if (abs_url_progress(&config, item_id, url, sizeof url) == 0) return 0;
    if (abs_build_progress_body(pos, duration, body, sizeof body) == 0) return 0;

    if (!abs_http_patch_json(&config, url, body, config.token, &res, 64 * 1024)) {
        abs_log("sync: %s failed (%s)", item_id, res.error);
        return 0;
    }

    long st = res.status;
    abs_http_free(&res);
    if (st >= 400) {
        abs_log("sync: %s -> HTTP %ld", item_id, st);
        return 0;
    }
    return 1;
}

/* Record a position as dealt with, so it is not looked at again. */
static void mark_synced(const char *item_id, double pos)
{
    const abs_download *entry = abs_manifest_find(&manifest, item_id);
    if (entry == NULL) return;

    abs_download updated = *entry;
    updated.synced_pos = pos;
    abs_manifest_put(&manifest, &updated);
}

static void sync_progress(void)
{
    read_positions();
    conflict_count = conflict_index = 0;

    int pushed = 0, dirty = 0, checked = 0, failed = 0;

    for (int i = 0; i < pb_count; i++) {
        const abs_download *entry =
            abs_manifest_find_by_path(&manifest, pb_states[i].path);
        if (entry == NULL) continue;      /* not something we downloaded */
        checked++;

        /* Prefer the server's duration: it is authoritative, and the
         * firmware's is derived from the file. */
        double duration = (entry->duration > 0) ? entry->duration
                                                : pb_states[i].duration;
        double pos = abs_sync_position_seconds(pb_states[i].raw_loc, duration);

        if (!abs_sync_should_push(pos, entry->synced_pos)) continue;

        /* Another device may have played on meanwhile. Not knowing counts as
         * a reason to wait: the position is still here at the next launch. */
        double server = 0;
        int finished = 0;
        int known = fetch_server_progress(entry->item_id, &server, &finished);
        if (known < 0) { failed++; continue; }

        abs_sync_action todo = known
            ? abs_sync_decide(pos, entry->synced_pos, server, finished, duration)
            : ABS_SYNC_PUSH;
        abs_log("sync: %s here %.0fs (raw %.0f), last sent %.0fs, server %.0fs%s -> %d",
                entry->title, pos, pb_states[i].raw_loc, entry->synced_pos,
                server, finished ? " finished" : "", (int)todo);

        if (todo == ABS_SYNC_ASK) {
            if (conflict_count < (int)(sizeof conflicts / sizeof conflicts[0])) {
                sync_conflict *c = &conflicts[conflict_count++];
                snprintf(c->item_id, sizeof c->item_id, "%s", entry->item_id);
                snprintf(c->title, sizeof c->title, "%s", entry->title);
                c->local = pos;
                c->server = server;
                c->duration = duration;
                c->finished = finished;
            }
            continue;
        }

        if (todo == ABS_SYNC_PUSH) {
            if (!push_progress(entry->item_id, pos, duration)) { failed++; continue; }
            pushed++;
        }
        mark_synced(entry->item_id, pos);
        dirty = 1;
    }

    if (dirty) manifest_save();

    if (failed > 0) {
        snprintf(status_message, sizeof status_message,
                 tr("Progress not sent, will be next time. Books: %d"), failed);
    } else if (pushed > 0) {
        snprintf(status_message, sizeof status_message,
                 tr("Progress sent. Books: %d"), pushed);
    } else if (checked > 0) {
        snprintf(status_message, sizeof status_message,
                 tr("Progress is up to date. Books: %d"), checked);
    }
}

static void ask_next_conflict(void);

static void conflict_cb(void)
{
    if (conflict_index >= conflict_count) return;
    const sync_conflict *c = &conflicts[conflict_index++];

    if (!conflict_push || push_progress(c->item_id, c->local, c->duration)) {
        mark_synced(c->item_id, c->local);
        manifest_save();
    } else {
        Message(ICON_WARNING, tr("Not sent"),
                tr("The position could not be sent. The app will ask again next time."),
                3000);
    }
    ask_next_conflict();
}

static void conflict_answered(int button)
{
    dialog_open = 0;
    if (button != 1 && button != 2) return;   /* closed: ask at next launch */

    conflict_push = (button == 2);
    /* The request blocks, so not from inside the handler. */
    SetWeakTimer("abs_conflict", conflict_cb, 200);
}

static void ask_next_conflict(void)
{
    static char text[768];

    if (conflict_index >= conflict_count || dialog_open) return;
    const sync_conflict *c = &conflicts[conflict_index];

    char here[32], there[32];
    abs_format_duration(c->local, here, sizeof here);
    abs_format_duration(c->server, there, sizeof there);
    if (c->finished) snprintf(there, sizeof there, "%s", tr("Finished"));

    snprintf(text, sizeof text,
             tr("%s\n\nOn the server: %s\nOn this reader: %s\n\n"
                "Another device is further on. Which position should the server keep?"),
             c->title, there, here);

    dialog_open = 1;
    Dialog(ICON_QUESTION, tr("Listening position"), text, tr("Server"), tr("This reader"),
           conflict_answered);
}

static void sync_cb(void)
{
    if (dialog_open) return;
    sync_progress();

    /*
     * Repaint only the status line. A full redraw here meant two full e-ink
     * refreshes back to back on every launch -- the list, then this -- to
     * change one line of text.
     */
    if (current_screen == SCREEN_LIBRARIES && status_message[0] && row_count > 0) {
        draw_status(1);
    }

    ask_next_conflict();
}

static void autofetch_cb(void)
{
    abs_log("autofetch timer fired");
    fetch_libraries();
}

/*
 * Requests are always kicked off from a timer, never straight from a tap.
 * See the EVT_SHOW comment: work inside a handler leaves the panel stale.
 */
static char pending_item_id[ABS_MAX_ID];

static void fetch_items_cb(void)
{
    fetch_items();
}

static void fetch_detail_cb(void)
{
    fetch_detail(pending_item_id);
}

static void defer_items(const char *busy_message)
{
    draw_busy(busy_message);
    SetWeakTimer("abs_items", fetch_items_cb, 200);
}

static void defer_detail(const char *item_id)
{
    snprintf(pending_item_id, sizeof pending_item_id, "%s", item_id);
    draw_busy(tr("Loading book..."));
    SetWeakTimer("abs_detail", fetch_detail_cb, 200);
}

/* --------------------------------------------------------------- keyboard -- */

/*
 * `text` is the very buffer that was handed to OpenKeyboard, so these
 * callbacks must not copy it onto itself or clear it. (Clearing it here is
 * what previously sent every login with an empty password.)
 */
static void do_sign_in_cb(void)
{
    do_sign_in();
}

static void search_cb(void)
{
    fetch_search();
}

static void search_entered(char *text)
{
    if (text == NULL || text[0] == '\0') return;   /* cancelled or empty */

    if (!search_query[0]) search_from = current_screen;
    snprintf(search_query, sizeof search_query, "%s", search_input);
    draw_busy(tr("Searching..."));
    SetWeakTimer("abs_search", search_cb, 200);
}

static void server_entered(char *text)
{
    if (text == NULL) return;               /* cancelled */
    abs_config_normalize_server(form_server);
    draw_current_screen();
}

static void admin_user_entered(char *text)
{
    if (text == NULL) return;
    draw_current_screen();
}

static void admin_pass_entered(char *text)
{
    if (text == NULL) return;
    draw_current_screen();
}

static void target_user_entered(char *text)
{
    if (text == NULL) return;
    draw_current_screen();
}

/* ------------------------------------------------------------------ input -- */

/*
 * Walk one step up the hierarchy: detail -> list -> libraries -> exit.
 * Reached from both IV_KEY_BACK and the header chevron.
 */
static void go_back(void)
{
    picking = 0;                    /* the page keys turn pages again */

    switch (current_screen) {
    case SCREEN_DOWNLOAD:
        /* Leaving the screen does not stop the transfer; it keeps running on
         * its timer and the manifest is updated when it finishes. */
        current_screen = SCREEN_DETAIL;
        draw_current_screen();
        break;
    case SCREEN_DETAIL:
        current_screen = SCREEN_ITEMS;
        draw_current_screen();
        break;
    case SCREEN_ITEMS:
        if (search_query[0]) {              /* first back to where it began */
            search_query[0] = '\0';
            item_page = 0;
            if (search_from == SCREEN_CATEGORIES) { show_categories(); break; }
            defer_items(tr("Loading books..."));
            break;
        }
        if (current_group >= ABS_GROUP_GENRES &&
            strcmp(categories_library, current_library_id) == 0) {
            open_group = current_group;
            current_screen = SCREEN_CATEGORY;
            draw_current_screen();
            break;
        }
        show_categories();
        break;
    case SCREEN_CATEGORY:
        show_categories();
        break;
    case SCREEN_CATEGORIES:
        current_screen = SCREEN_LIBRARIES;
        draw_current_screen();
        break;
    case SCREEN_LOCAL:
        current_screen = SCREEN_DOWNLOADS;
        draw_current_screen();
        break;
    case SCREEN_DOWNLOADS:
        current_screen = SCREEN_LIBRARIES;
        draw_current_screen();
        break;
    case SCREEN_SETUP:
        if (config.token[0] && library_count >= 0) {
            current_screen = SCREEN_LIBRARIES;
            draw_current_screen();
        } else if (manifest.count > 0) {
            show_downloads();
        } else {
            CloseApp();
        }
        break;
    case SCREEN_LIBRARIES:
    default:
        CloseApp();
        break;
    }
}

/* The book before or after the open one, in the list it was opened from. */
static int turn_book(int step)
{
    for (int i = 0; i < item_count; i++) {
        if (strcmp(items[i].id, detail.id) != 0) continue;
        i += step;
        if (i < 0 || i >= item_count) return 0;
        if (search_query[0]) item_page = i / items_per_page;
        defer_detail(items[i].id);
        return 1;
    }
    return 0;
}

static int turn_local_book(int step)
{
    for (int i = 0; i < manifest.count; i++) {
        if (strcmp(manifest.items[i].item_id, local_id) != 0) continue;
        i += step;
        if (i < 0 || i >= manifest.count) return 0;
        snprintf(local_id, sizeof local_id, "%s", manifest.items[i].item_id);
        draw_current_screen();
        return 1;
    }
    return 0;
}

/* Does the screen have anything for turn_page() to turn? */
static int has_pages(void)
{
    switch (current_screen) {
    case SCREEN_LIBRARIES: return library_pages > 1;
    case SCREEN_ITEMS:     return item_pages() > 1;
    case SCREEN_CATEGORY:  return category_pages > 1;
    case SCREEN_DOWNLOADS: return downloads_pages > 1;
    case SCREEN_DETAIL:    return desc_page > 0 || desc_next > 0 || item_count > 1;
    case SCREEN_LOCAL:     return manifest.count > 1;
    default:               return 0;
    }
}

/*
 * One page forward (1) or back (-1) on whatever is showing. An open book turns
 * its description first and then goes on to the next book.
 *
 * The page keys and the on-screen buttons both end up here, so they cannot
 * disagree about where a list ends. At either end nothing happens, not even a
 * repaint, and the result is 0.
 */
static int turn_page(int step)
{
    /* The busy screen has no targets; a key must not act on what it covers. */
    if (row_count == 0) return 0;

    switch (current_screen) {
    case SCREEN_LIBRARIES:
        if (library_page + step < 0 || library_page + step >= library_pages) return 0;
        library_page += step;
        draw_current_screen();
        return 1;

    case SCREEN_CATEGORY:
        if (category_page + step < 0 || category_page + step >= category_pages) return 0;
        category_page += step;
        draw_current_screen();
        return 1;

    case SCREEN_ITEMS:
        if (item_page + step < 0 || item_page + step >= item_pages()) return 0;
        item_page += step;
        if (search_query[0]) {
            draw_current_screen();
            start_cover_loading();
        } else {
            defer_items(tr("Loading books..."));
        }
        return 1;

    case SCREEN_DETAIL:
        if (step > 0) {
            if (desc_next <= 0) return turn_book(step);
            if (desc_page + 1 >= MAX_DESC_PAGES) return 0;
            desc_start[++desc_page] = desc_next;
        } else {
            if (desc_page == 0) return turn_book(step);
            desc_page--;
        }
        draw_current_screen();
        return 1;

    case SCREEN_DOWNLOADS:
        if (downloads_page + step < 0 || downloads_page + step >= downloads_pages) return 0;
        downloads_page += step;
        draw_current_screen();
        return 1;

    case SCREEN_LOCAL:
        return turn_local_book(step);

    default:
        return 0;                           /* setup and download: one page */
    }
}

/* ------------------------------------------------- choosing with the keys -- */

static void start_picking(void)
{
    int first = next_pick(-1, 1);
    if (first < 0) return;                  /* nothing to choose, or busy */

    picking = 1;
    pick_screen = current_screen;
    pick_row = first;
    draw_pick(BLACK, 1);
}

static void stop_picking(void)
{
    if (!picking) return;
    if (pick_screen == current_screen && row_count > 0) draw_pick(WHITE, 1);
    picking = 0;
}

/* Move the mark; past the end of a list, on to its next page. */
static void move_pick(int step)
{
    if (row_count == 0) return;

    int next = next_pick(pick_row, step);
    if (next < 0) {
        int old = pick_row;
        int is_list = current_screen == SCREEN_LIBRARIES ||
                      current_screen == SCREEN_ITEMS ||
                      current_screen == SCREEN_CATEGORY ||
                      current_screen == SCREEN_DOWNLOADS;

        /* Set before turning: the new page is painted on the way. */
        pick_row = (step > 0) ? PICK_FIRST : PICK_LAST;
        if (is_list && turn_page(step)) return;

        pick_row = old;
        next = (step > 0) ? next_pick(-1, 1) : next_pick(row_count, -1);
    }
    if (next < 0 || next == pick_row) return;

    draw_pick(WHITE, 1);
    pick_row = next;
    draw_pick(BLACK, 1);
}

/*
 * Hand a file to the firmware player. That terminates this app -- it is how
 * the platform works, not a failure -- so save first.
 */
static void play_file(const char *path)
{
    /*
     * OpenBook routes through the firmware's file-handler association, so
     * an .m4b lands in the audiobook app -- at that book, with its
     * chapters and its own saved position. PlayFile goes to the music
     * player instead, which just dropped us on the home screen.
     */
    const char *handler = GetFileHandler(path);
    abs_log("handing off: %s (handler: %s)", path, handler ? handler : "(none)");

    save_state();
    manifest_save();

    int rc = OpenBook(path, NULL, 0);
    abs_log("OpenBook -> %d", rc);

    if (rc <= 0) {
        /* Fall back rather than leaving the user with a dead button. */
        abs_log("OpenBook failed, falling back to PlayFile");
        PlayFile(path);
    }
}

/* ----------------------------------------------------- opening an e-book -- */

#define APP_LAUNCHER  "/mnt/ext1/applications/AudioPocketShelf.app"
#define OPEN_PATH     "/tmp/audiopocketshelf-open"
#define OPEN_PAUSE_MS 3000
#define OPEN_TRIES    20            /* with the pauses about a minute */

/* Start this app anew and close this process. 0 if the firmware cannot. */
static int restart_app(void)
{
    typedef int (*new_task_fn)(const char *, const char *const[], const char *,
                               const char *, const ibitmap *, unsigned int);
    static const char *const args[] = { APP_LAUNCHER, NULL };
    new_task_fn new_task;

    /* Not in every firmware, so it must not be needed to start the program. */
    *(void **)&new_task = dlsym(RTLD_DEFAULT, "NewTask");
    int rc = new_task == NULL ? -1
        : new_task(APP_LAUNCHER, args, "audiopocketshelf", "AudioPocketShelf",
                   NULL, TASK_MAKEACTIVE);
    abs_log("restart: NewTask -> %d", rc);
    if (rc < 0) return 0;
    CloseApp();
    return 1;
}

/*
 * The reader appears only when this app is gone, so it closes on success (0).
 *
 * The firmware refuses a book that this very process has downloaded, however
 * long one waits, and opens it at once for a new one. So a refused book is left
 * in OPEN_PATH for a restarted app, see open_after_restart.
 */
static void open_ebook(const char *path)
{
    save_state();
    manifest_save();

    int rc = OpenBook(path, "", 0);
    abs_log("open %s -> %d", path, rc);
    if (rc == 0) { CloseApp(); return; }

    draw_wait(tr("Opening the book..."), "");
    FILE *f = fopen(OPEN_PATH, "w");
    if (f != NULL) {
        int written = fputs(path, f) >= 0;
        if (fclose(f) == 0 && written && restart_app()) return;
        unlink(OPEN_PATH);
    }

    draw_current_screen();
    Message(ICON_WARNING, tr("Not opened"),
            tr("The book is in the library of the reader. Open it from there."), 5000);
}

/* Left by the process before this one. Once, whatever happens next. */
static void load_opening(void)
{
    FILE *f = fopen(OPEN_PATH, "r");
    if (f == NULL) return;

    size_t n = fread(opening, 1, sizeof opening - 1, f);
    opening[n] = '\0';
    fclose(f);
    unlink(OPEN_PATH);
    if (!abs_is_ebook_path(opening) || !download_present(opening)) opening[0] = '\0';
}

static void start_up(void);

static void open_after_restart(void)
{
    static int tries;

    if (opening[0] == '\0') return;
    int rc = OpenBook(opening, "", 0);
    abs_log("open after restart -> %d, try %d", rc, ++tries);
    if (rc == 0) { CloseApp(); return; }
    if (tries < OPEN_TRIES) {
        SetWeakTimer("abs_open", open_after_restart, OPEN_PAUSE_MS);
        return;
    }

    opening[0] = '\0';
    start_up();
    Message(ICON_WARNING, tr("Not opened"),
            tr("The book is in the library of the reader. Open it from there."), 5000);
}

/*
 * The first audio file of a book, for playing without asking the server.
 * Numbers compare as numbers, so "Part 2" comes before "Part 10".
 */
static int first_audio_file(const char *dir, char *path, size_t path_size)
{
    char best[ABS_MAX_NAME] = "";
    struct dirent *de;
    DIR *d = opendir(dir);

    if (d == NULL) return 0;
    while ((de = readdir(d)) != NULL) {
        if (!abs_is_audio_name(de->d_name) ||
            strlen(de->d_name) >= sizeof best) continue;
        if (best[0] == '\0' || strverscmp(de->d_name, best) < 0) {
            snprintf(best, sizeof best, "%s", de->d_name);
        }
    }
    closedir(d);

    if (best[0] == '\0') return 0;
    int n = snprintf(path, path_size, "%s/%s", dir, best);
    return n > 0 && (size_t)n < path_size;
}

/*
 * Remove a book's files, and its folder if nothing else is left in it.
 * Only files this app creates are touched. Returns 1 if the audio is gone.
 */
static int delete_files(const char *dir)
{
    char path[ABS_MAX_DIR + ABS_MAX_NAME + 8];
    struct dirent *de;
    int left = 0;

    if (abs_is_ebook_path(dir)) return unlink(dir) == 0 || !download_present(dir);

    if (!abs_is_book_dir(dir)) {
        abs_log("refusing to delete %s", dir);
        return 0;
    }

    DIR *d = opendir(dir);
    if (d == NULL) return !download_present(dir);

    while ((de = readdir(d)) != NULL) {
        if (!abs_is_book_file(de->d_name)) continue;
        int n = snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        if (n < 0 || (size_t)n >= sizeof path || unlink(path) != 0) {
            abs_log("could not delete %s", de->d_name);
            if (abs_is_audio_name(de->d_name)) left++;
        }
    }
    closedir(d);

    rmdir(dir);                     /* fails, rightly, if the user added files */
    return left == 0;
}

static void delete_answered(int button)
{
    dialog_open = 0;
    if (button != 2) return;

    const abs_download *e = abs_manifest_find(&manifest, delete_id);
    if (e == NULL) return;

    if (!delete_files(e->dir)) {
        Message(ICON_WARNING, tr("Not deleted"),
                tr("The files of this book could not be deleted."), 3000);
        return;
    }

    abs_log("deleted %s", e->dir);
    abs_manifest_remove(&manifest, delete_id);
    manifest_save();

    if (current_screen == SCREEN_LOCAL) current_screen = SCREEN_DOWNLOADS;
    draw_current_screen();
}

static void ask_delete(const char *item_id)
{
    static char text[768];
    char size[32];

    const abs_download *e = abs_manifest_find(&manifest, item_id);
    if (e == NULL || dialog_open) return;

    if (abs_dl_status_get()->state == DL_RUNNING && strcmp(dl_entry.dir, e->dir) == 0) {
        Message(ICON_WARNING, tr("Not now"), tr("This book is being downloaded."), 3000);
        return;
    }

    snprintf(delete_id, sizeof delete_id, "%s", item_id);
    abs_format_size(e->size, size, sizeof size);

    /* Its position is found through this record, so deleting it before the
     * next sync would lose what was listened to since. */
    read_positions();
    int unsent = !config.no_sync &&
                 abs_sync_should_push(local_position(e), e->synced_pos);

    snprintf(text, sizeof text,
             tr("%s\n\nThis frees %s on the reader. The book stays on the server."),
             e->title, size);
    if (unsent) {
        size_t n = strlen(text);
        snprintf(text + n, sizeof text - n, "\n\n%s",
                 tr("Your latest listening position has not been sent to the "
                    "server yet and would be lost."));
    }

    dialog_open = 1;
    Dialog(ICON_QUESTION, tr("Delete from the reader?"), text, tr("Cancel"), tr("Delete"),
           delete_answered);
}

/* ---------------------------------------------------------------- updates -- */

#define UPDATE_ZIP ABS_APP_DIR "/update.tmp"
#define UPDATE_CA  ABS_APP_DIR "/cacert.pem"

static abs_release release;

static void update_failed(const char *what, const char *why)
{
    abs_log("update: %s: %s", what, why);
    draw_current_screen();
    Message(ICON_WARNING, tr("Update"), what, 5000);
}

static void update_done(int button)
{
    (void)button;
    CloseApp();
}

static void install_update_cb(void)
{
    char error[200] = "", sha[65] = "";

    int loaded = abs_http_fetch_file(release.url, UPDATE_CA, UPDATE_ZIP,
                                     error, sizeof error);
    int right = loaded && abs_sha256_file(UPDATE_ZIP, sha) &&
                strcasecmp(sha, release.sha256) == 0;
    int installed = right && abs_update_install(UPDATE_ZIP, "/mnt/ext1", error,
                                                sizeof error);
    unlink(UPDATE_ZIP);

    if (!loaded) {
        update_failed(tr("The new version could not be downloaded."), error);
    } else if (!right) {
        update_failed(tr("The downloaded file is damaged. Try again later."), sha);
    } else if (!installed) {
        update_failed(tr("The new version could not be installed."), error);
    } else {
        abs_log("update: %s installed", release.version);
        draw_current_screen();
        dialog_open = 1;                    /* for good: the app closes */
        Dialog(ICON_INFORMATION, tr("Update"),
               tr("The new version is installed. The app will close now, "
                  "then open it again."), "OK", NULL, update_done);
    }
}

static void update_answered(int button)
{
    dialog_open = 0;
    if (button != 2) return;
    draw_busy(tr("Downloading the new version..."));
    SetWeakTimer("abs_update", install_update_cb, 200);
}

static void check_update_cb(void)
{
    static char text[200];
    char error[200] = "";

    if (!abs_net_connect(error, sizeof error)) {
        update_failed(tr("There is no connection to the internet."), error);
        return;
    }

    char *json = abs_http_fetch_text(ABS_UPDATE_API, UPDATE_CA, error, sizeof error);
    int found = json != NULL && abs_newest_release(json, &release);
    free(json);

    if (!found) {
        update_failed(tr("The list of versions could not be loaded."),
                      error[0] ? error : "no release in the reply");
        return;
    }

    abs_log("update: newest %s, installed %s", release.version, ABS_CLIENT_VERSION);
    draw_current_screen();
    if (abs_version_compare(release.version, ABS_CLIENT_VERSION) <= 0) {
        Message(ICON_INFORMATION, tr("Update"), tr("You have the newest version."), 5000);
        return;
    }

    snprintf(text, sizeof text, tr("There is a new version: %s\nYou have: %s"),
             release.version, ABS_CLIENT_VERSION);
    dialog_open = 1;
    Dialog(ICON_QUESTION, tr("Update"), text, tr("Later"), tr("Install"), update_answered);
}

/* Running this far means the version works; the previous one can go. */
static void confirm_update_cb(void)
{
    /* Packed up to 1.4.1. The library of the reader showed the text as a book. */
    unlink(ABS_APP_DIR "/miniz-LICENSE.txt");
    unlink(ABS_APP_DIR "/README.md");
    abs_update_confirm(ABS_APP_DIR);
}

/* Download the audio or the e-book of the open book. */
static void start_download(int ebook)
{
    static abs_item_detail item;    /* large for a stack */
    char dir[ABS_MAX_DIR];

    /* Already downloading? Show it rather than starting a second one on
     * top of the first. */
    if (abs_dl_status_get()->state == DL_RUNNING) {
        current_screen = SCREEN_DOWNLOAD;
        draw_current_screen();
        return;
    }

    /* Capture the book now: `detail` may be a different one by the time
     * the transfer finishes. */
    memset(&dl_entry, 0, sizeof dl_entry);
    size_t fits = ebook
        ? abs_manifest_ebook_path(detail.author, detail.title, detail.ebook_format,
                                  dl_entry.dir, sizeof dl_entry.dir)
        : abs_manifest_dir_for(detail.author, detail.title, dl_entry.dir,
                               sizeof dl_entry.dir);
    if (fits == 0) {
        Message(ICON_WARNING, tr("Cannot download"),
                tr("That book's title is too long for a folder name."), 3000);
        return;
    }

    item = detail;
    if (ebook) {
        abs_ebook_key(detail.id, dl_entry.item_id, sizeof dl_entry.item_id);
        item.track_count = 1;
        item.tracks[0] = detail.ebook;
        item.tracks_total_size = detail.ebook.size;
        snprintf(item.tracks[0].filename, sizeof item.tracks[0].filename, "%s",
                 strrchr(dl_entry.dir, '/') + 1);
        snprintf(dir, sizeof dir, "%s", ABS_EBOOK_DIR);
    } else {
        snprintf(dl_entry.item_id, sizeof dl_entry.item_id, "%s", detail.id);
        dl_entry.duration = detail.duration;
        snprintf(dir, sizeof dir, "%s", dl_entry.dir);
    }
    snprintf(dl_entry.title, sizeof dl_entry.title, "%s", detail.title);
    snprintf(dl_entry.author, sizeof dl_entry.author, "%s", detail.author);
    dl_entry.track_count = item.track_count;

    if (abs_dl_start(&config, &item, dir)) {
        SetWeakTimer("abs_dl", dl_pump_cb, 100);
    }
    current_screen = SCREEN_DOWNLOAD;
    draw_current_screen();
}

static void handle_action(int action)
{
    switch (action) {
    case ACT_EDIT_SERVER:
        OpenKeyboard(tr("Server address"), form_server, sizeof form_server - 1,
                     KBD_URL, server_entered);
        break;

    case ACT_EDIT_ADMIN_USER:
        OpenKeyboard(tr("Admin name"), form_admin_user,
                     sizeof form_admin_user - 1, KBD_NORMAL, admin_user_entered);
        break;

    case ACT_EDIT_ADMIN_PASS:
        OpenKeyboard(tr("Admin password"), form_admin_pass,
                     sizeof form_admin_pass - 1, KBD_PASSWORD, admin_pass_entered);
        break;

    case ACT_EDIT_TARGET_USER:
        OpenKeyboard(tr("Listener (empty = the same account)"), form_target_user,
                     sizeof form_target_user - 1, KBD_NORMAL, target_user_entered);
        break;

    case ACT_SIGN_IN:
        /* Same rule as every other request: never from inside a handler. */
        draw_busy(tr("Connecting to Wi-Fi..."));
        SetWeakTimer("abs_signin", do_sign_in_cb, 200);
        break;

    case ACT_SHOW_LIBRARIES:
        current_screen = SCREEN_LIBRARIES;
        draw_current_screen();
        break;

    case ACT_OPEN_SETUP:
        current_screen = SCREEN_SETUP;
        draw_current_screen();
        break;

    case ACT_DOWNLOAD:
        start_download(0);
        break;

    case ACT_CANCEL_DL:
        abs_dl_cancel();
        ClearTimerByName("abs_dl");
        draw_current_screen();
        break;

    case ACT_PLAY: {
        const abs_download *have = abs_manifest_find(&manifest, detail.id);
        if (have == NULL) break;

        if (detail.track_count == 0) {
            Message(ICON_WARNING, tr("Nothing to play"),
                    tr("This book has no audio files."), 3000);
            break;
        }

        char safe_name[ABS_MAX_NAME];
        char path[ABS_MAX_DIR + ABS_MAX_NAME + 8];
        abs_sanitize_component(detail.tracks[0].filename, safe_name, sizeof safe_name);
        snprintf(path, sizeof path, "%s/%s", have->dir, safe_name);
        play_file(path);
        break;
    }

    case ACT_PLAY_LOCAL: {
        const abs_download *have = abs_manifest_find(&manifest, local_id);
        char path[ABS_MAX_DIR + ABS_MAX_NAME + 8];
        if (have == NULL) break;

        if (abs_is_ebook_path(have->dir) && download_present(have->dir)) {
            open_ebook(have->dir);
            break;
        }
        if (!first_audio_file(have->dir, path, sizeof path)) {
            Message(ICON_WARNING, tr("Nothing to play"),
                    tr("The files of this book are gone."), 3000);
            break;
        }
        play_file(path);
        break;
    }

    case ACT_EBOOK: {
        const abs_download *have = ebook_find(detail.id);
        if (have != NULL && download_present(have->dir)) open_ebook(have->dir);
        else start_download(1);
        break;
    }

    case ACT_DELETE: {
        char key[ABS_MAX_ID];
        snprintf(key, sizeof key, "%s", detail.id);
        if (detail_is_ebook()) abs_ebook_key(detail.id, key, sizeof key);
        ask_delete(key);
        break;
    }

    case ACT_DELETE_LOCAL:
        ask_delete(local_id);
        break;

    case ACT_DOWNLOADS:
        downloads_page = 0;
        status_message[0] = '\0';
        show_downloads();
        break;

    case ACT_CONNECT:
        draw_busy(tr("Connecting to Wi-Fi..."));
        SetWeakTimer("abs_autofetch", autofetch_cb, 200);
        break;

    case ACT_TOGGLE_SYNC:
        config.no_sync = !config.no_sync;
        if (!config_save()) {
            config.no_sync = !config.no_sync;
            Message(ICON_WARNING, tr("Not saved"), tr("The setting could not be saved."), 3000);
        }
        draw_current_screen();
        break;

    case ACT_UPDATE:
        if (abs_dl_status_get()->state == DL_RUNNING) {
            Message(ICON_WARNING, tr("Not now"), tr("A book is being downloaded."), 3000);
            break;
        }
        draw_busy(tr("Looking for a new version..."));
        SetWeakTimer("abs_update", check_update_cb, 200);
        break;

    case ACT_SEARCH:
        search_input[0] = '\0';
        OpenKeyboard(tr("Search this library"), search_input,
                     sizeof search_input - 1, KBD_NORMAL, search_entered);
        break;

    case ACT_PREV_PAGE:
    case ACT_SCROLL_UP:
        if (current_screen != SCREEN_DETAIL || desc_page > 0) turn_page(-1);
        break;

    case ACT_NEXT_PAGE:
    case ACT_SCROLL_DOWN:
        if (current_screen != SCREEN_DETAIL || desc_next > 0) turn_page(1);
        break;

    case ACT_BACK_TO_ITEMS:
        current_screen = SCREEN_DETAIL;
        draw_current_screen();
        break;

    case ACT_GO_BACK:
        go_back();
        break;

    case ACT_EXIT:
        CloseApp();
        break;

    default:
        if (action >= ACT_PICK_CATEGORY_BASE) {
            const abs_category_list *list = &categories.groups[open_group];
            int i = action - ACT_PICK_CATEGORY_BASE;
            if (i < list->count) {
                current_group = open_group;
                snprintf(category, sizeof category, "%s", list->items[i].value);
                snprintf(category_name, sizeof category_name, "%s", list->items[i].name);
                item_page = 0;
                defer_items(tr("Loading books..."));
            }
        } else if (action >= ACT_PICK_GROUP_BASE) {
            abs_group group = (abs_group)(action - ACT_PICK_GROUP_BASE);
            if (group >= ABS_GROUP_GENRES) {
                if (group != open_group) category_page = 0;
                open_group = group;
                current_screen = SCREEN_CATEGORY;
                draw_current_screen();
            } else {
                current_group = group;
                category[0] = category_name[0] = '\0';
                item_page = 0;
                defer_items(tr("Loading books..."));
            }
        } else if (action >= ACT_PICK_LOCAL_BASE) {
            int i = action - ACT_PICK_LOCAL_BASE;
            if (i >= 0 && i < manifest.count) {
                snprintf(local_id, sizeof local_id, "%s", manifest.items[i].item_id);
                current_screen = SCREEN_LOCAL;
                draw_current_screen();
            }
        } else if (action >= ACT_PICK_ITEM_BASE) {
            int i = action - ACT_PICK_ITEM_BASE;
            if (i >= 0 && i < item_count) defer_detail(items[i].id);
        } else if (action >= ACT_PICK_LIBRARY_BASE) {
            int i = action - ACT_PICK_LIBRARY_BASE;
            if (i >= 0 && i < library_count) {
                snprintf(current_library_id, sizeof current_library_id, "%s",
                         libraries[i].id);
                snprintf(current_library_name, sizeof current_library_name, "%s",
                         libraries[i].name);
                item_page = 0;
                search_query[0] = '\0';
                current_group = ABS_GROUP_NONE;
                category[0] = category_name[0] = '\0';
                categories_library[0] = '\0';      /* ask again, they change */
                show_categories();
            }
        }
        break;
    }
}

/*
 * Show that the tap was noticed, then act. The picture in memory is put back
 * at once, because a keyboard or a dialog may keep a copy of it.
 */
static void press_row(int i)
{
    const hit_row r = rows[i];              /* a copy: the action may repaint */
    int before = paints;

    if (can_pick(i)) {
        InvertAreaBW(r.x, r.y, r.w, r.h);
        PartialUpdate(r.x, r.y, r.w, r.h);
        InvertAreaBW(r.x, r.y, r.w, r.h);
    }
    handle_action(r.action);
    if (can_pick_action(r.action) && paints == before && r.action != ACT_EXIT) {
        PartialUpdate(r.x, r.y, r.w, r.h);
    }
}

static void handle_tap(int x, int y)
{
    for (int i = 0; i < row_count; i++) {
        if (x >= rows[i].x && x < rows[i].x + rows[i].w &&
            y >= rows[i].y && y < rows[i].y + rows[i].h) {
            press_row(i);
            return;
        }
    }
}

/* ------------------------------------------------------------------- init -- */

static void open_fonts(void)
{
    font_title = OpenFont(DEFAULTFONTB, screen_h / 25, 1);
    font_row   = OpenFont(DEFAULTFONT, screen_h / 34, 1);
    font_sub   = OpenFont(DEFAULTFONT, screen_h / 42, 1);
}

static void close_fonts(void)
{
    if (font_title) { CloseFont(font_title); font_title = NULL; }
    if (font_row)   { CloseFont(font_row);   font_row   = NULL; }
    if (font_sub)   { CloseFont(font_sub);   font_sub   = NULL; }
}

/*
 * 1 for a page-forward key, -1 for page-back, 0 for anything else. Models
 * differ in which codes their keys send; some have a joystick instead.
 */
static int page_key_step(int key)
{
    switch (key) {
    case IV_KEY_NEXT: case IV_KEY_NEXT2: case IV_KEY_RIGHT: case IV_KEY_DOWN:
        return 1;
    case IV_KEY_PREV: case IV_KEY_PREV2: case IV_KEY_LEFT: case IV_KEY_UP:
        return -1;
    default:
        return 0;
    }
}

/* Keys we act on, so we can also swallow their release events. */
static int is_navigation_key(int key)
{
    return key == IV_KEY_BACK || key == IV_KEY_HOME || key == IV_KEY_MENU ||
           page_key_step(key) != 0;
}

/*
 * A short press turns pages, a long one chooses: hold Next to get the mark and
 * again to use the marked item, hold Previous to go back. Where there is
 * nothing to turn, a short press brings the mark at once.
 *
 * Everything here can be tapped as well, as it must be.
 */
#define HOLD_MS 700

static int held_key;                /* a page key that is down, 0 = none */

static void short_press(int step)
{
    if (picking) move_pick(step);
    else if (!turn_page(step) && !has_pages()) start_picking();
}

static void hold_cb(void)
{
    int step = page_key_step(held_key);

    held_key = 0;                   /* its release does nothing more */
    if (step == 0 || dialog_open) return;

    abs_log("held key, step %d, on screen %d", step, current_screen);
    if (step < 0) go_back();
    else if (!picking) start_picking();
    else if (pick_row >= 0 && pick_row < row_count) handle_action(rows[pick_row].action);
}

/*
 * The first paint. Paint, but never work, inside EVT_SHOW.
 *
 * inkview has its own show sequence to finish after this handler
 * returns. Blocking here (NetConnect, HTTP) stops the panel ever
 * flushing what we drew -- the screen sits stale until some later
 * event pumps the loop, which looks exactly like a long hang that
 * "clears when you press a button". So we paint a status, return
 * immediately, and do the real work from a timer on the next turn
 * of the event loop.
 */
static void start_up(void)
{
    if (opening[0]) {
        draw_wait(tr("Opening the book..."), "");
        SetWeakTimer("abs_open", open_after_restart, OPEN_PAUSE_MS);
    } else if (current_screen == SCREEN_LIBRARIES && library_count < 0) {
        draw_busy(tr("Connecting to Wi-Fi..."));
        SetWeakTimer("abs_autofetch", autofetch_cb, 200);
    } else {
        draw_current_screen();
    }
}

/* A tap or a key while waiting for the book: go on without it. */
static int cancel_opening(void)
{
    if (opening[0] == '\0') return 0;
    opening[0] = '\0';
    ClearTimerByName("abs_open");
    start_up();
    return 1;
}

static int main_handler(int type, int par1, int par2)
{
    /*
     * Log every event while diagnostics are on. A key that closes the app
     * without ever reaching EVT_KEYPRESS is invisible otherwise -- which is
     * exactly the situation this is here to resolve.
     */
    if (abs_log_enabled() && type != EVT_POINTERMOVE) {
        abs_log("evt %d par1=0x%02x par2=%d screen=%d", type, par1, par2,
                current_screen);
    }

    switch (type) {
    case EVT_INIT:
        abs_set_language(currentLang());
        allow_dark_mode();
        SetPanelType(PANEL_ENABLED);        /* before anything is measured */
        set_geometry();

        {
            unsigned long t = abs_now_ms();
            open_fonts();
            abs_log_init();
            abs_log("fonts opened in %lums", abs_now_ms() - t);

            t = abs_now_ms();
            abs_log("%s: %dx%d, panel %d, %s, language %s", abs_version_string(),
                    screen_w, screen_h, PanelHeight(), GetDeviceModel(), currentLang());
            adopt_old_data();
            config_load();
            abs_covers_init();
            load_state();
            manifest_load();
            load_opening();
            abs_log("config loaded in %lums", abs_now_ms() - t);
        }

        current_screen = (abs_config_validate(&config) == ABS_CONFIG_OK)
            ? SCREEN_LIBRARIES : SCREEN_SETUP;

        /* Only worth restoring if we got past setup last time. */
        restoring = (current_screen == SCREEN_LIBRARIES &&
                     restore.library_id[0] != '\0');
        break;

    case EVT_SHOW: {
        unsigned long t = abs_now_ms();
        start_up();
        abs_log("first paint in %lums (screen %d)", abs_now_ms() - t, current_screen);

        SetWeakTimer("abs_confirm", confirm_update_cb, 100);
        break;
    }

    /* Dark mode switched in the panel. The covers have to be drawn again. */
    case EVT_SCREEN_INVERSION_MODE_CHANGED:
        if (dialog_open || opening[0] || row_count == 0) FullUpdate();
        else draw_current_screen();
        return 1;

    case EVT_POINTERUP:
        if (cancel_opening()) return 1;
        stop_picking();
        handle_tap(par1, par2);
        return 1;

    /*
     * Claim the release of any key we acted on. Handling only the press
     * leaves the release to fall through to inkview's default, and for the
     * back/home keys that default is "leave the application" -- which looked
     * like our own navigation being ignored.
     */
    case EVT_KEYRELEASE:
        if (held_key != 0 && par1 == held_key) {
            held_key = 0;
            ClearTimerByName("abs_hold");
            short_press(page_key_step(par1));
            return 1;
        }
        if (is_navigation_key(par1)) return 1;
        break;

    case EVT_KEYREPEAT:
        if (is_navigation_key(par1)) return 1;
        break;

    case EVT_KEYPRESS:
        abs_log("key 0x%02x on screen %d", par1, current_screen);
        if (is_navigation_key(par1) && cancel_opening()) return 1;

        /*
         * Treat Back and Home alike: the Verse Pro has few physical keys, and
         * an unhandled key falls through to inkview's default -- which for
         * Home is "leave the app". Returning 1 below says we dealt with it so
         * the framework does not also act on it.
         */
        if (par1 == IV_KEY_BACK || par1 == IV_KEY_HOME) {
            go_back();
            return 1;
        } else if (page_key_step(par1) != 0) {
            /* Acted on when released, or by the timer if that takes long. */
            held_key = par1;
            SetWeakTimer("abs_hold", hold_cb, HOLD_MS);
            return 1;
        } else if (par1 == IV_KEY_MENU) {
            picking = 0;
            current_screen = (current_screen == SCREEN_SETUP)
                ? SCREEN_LIBRARIES : SCREEN_SETUP;
            draw_current_screen();
            return 1;
        }
        break;

    /*
     * The Home key is handled entirely by the firmware: it backgrounds this
     * app and terminates it, and the key never reaches us. Saving here is what
     * makes that lossless.
     */
    case EVT_BACKGROUND:
        save_state();
        break;

    case EVT_EXIT:
        save_state();
        wipe_password();
        abs_covers_free_memory();
        close_fonts();
        break;

    default:
        break;
    }

    return 0;
}

int main(int argc, char **argv)
{
    /* Asked by assets/choose.sh: can this reader load the program at all? */
    if (argc > 1 && strcmp(argv[1], "--check") == 0) return 0;

    InkViewMain(main_handler);
    return 0;
}
