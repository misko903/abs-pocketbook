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
#include <dirent.h>
#include <string.h>
#include <unistd.h>

#include "core/abs_api.h"
#include "core/config.h"
#include "core/paths.h"
#include "core/manifest.h"
#include "core/state.h"
#include "core/sync.h"
#include "core/version.h"
#include "ui/covers.h"
#include "ui/downloader.h"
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
    SCREEN_LOCAL                    /* one of them */
} screen_id;

typedef struct {
    int x, y, w, h, action;
} hit_row;

#define MAX_ROWS 24

static ifont *font_title;
static ifont *font_body;
static ifont *font_hint;

static int screen_w, screen_h;
static int margin, row_h, header_h;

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
       ACT_SEARCH, ACT_CLEAR_SEARCH,
       ACT_DOWNLOADS, ACT_CONNECT, ACT_TOGGLE_SYNC,
       ACT_PLAY_LOCAL, ACT_DELETE, ACT_DELETE_LOCAL, ACT_UPDATE,
       ACT_PICK_LIBRARY_BASE = 1000,     /* + index into `libraries` */
       ACT_PICK_ITEM_BASE    = 2000,     /* + index into `items` */
       ACT_PICK_LOCAL_BASE   = 3000 };   /* + index into `manifest` */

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
    abs_state st;
    char buf[1024];

    memset(&st, 0, sizeof st);
    st.screen = (int)current_screen;
    st.page = search_query[0] ? 0 : item_page;   /* a search is not restored */
    snprintf(st.library_id, sizeof st.library_id, "%s", current_library_id);
    snprintf(st.library_name, sizeof st.library_name, "%s", current_library_name);
    if (current_screen == SCREEN_DETAIL) {
        snprintf(st.item_id, sizeof st.item_id, "%s", detail.id);
    }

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
    if (dir == NULL || dir[0] == '\0') return 0;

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

static void load_state(void)
{
    memset(&restore, 0, sizeof restore);

    FILE *f = fopen(ABS_STATE_PATH, "r");
    if (f == NULL) return;

    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    fclose(f);

    abs_state_parse(buf, &restore);
    abs_log("state loaded: screen=%d lib=%s page=%d item=%s",
            restore.screen, restore.library_id, restore.page, restore.item_id);
}

static void wipe_password(void)
{
    memset(form_admin_pass, 0, sizeof form_admin_pass);
}

/* ---------------------------------------------------------------- drawing -- */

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
 * `back` draws a tappable chevron on the left.
 *
 * There is no way to ask a PocketBook whether it has page/back keys --
 * inkview offers QueryTouchpanel() but nothing for hardware keys, and keys are
 * user-remappable anyway. So every key action must also have a touch route.
 */
static void draw_header_ex(const char *title, int back)
{
    int text_x = margin;

    if (back) {
        int size = header_h * 3 / 8;
        int cy = header_h / 2;

        /* A plain chevron, stacked from short bars so it stays solid. */
        for (int i = 0; i <= size / 2; i++) {
            int thick = line_width() + 2;
            FillArea(margin + i, cy - i - 1, thick, 2, BLACK);
            FillArea(margin + i, cy + i - 1, thick, 2, BLACK);
        }
        add_row(0, header_h, ACT_GO_BACK);

        text_x = margin * 2 + size / 2;
    }

    SetFont(font_title, BLACK);
    DrawTextRect(text_x, header_h / 4, screen_w - text_x - margin, header_h / 2,
                 title, ALIGN_LEFT | DOTS);
    DrawLine(0, header_h, screen_w, header_h, DGRAY);
}

static int can_pick(int row)
{
    switch (rows[row].action) {
    case ACT_GO_BACK: case ACT_PREV_PAGE: case ACT_NEXT_PAGE:
    case ACT_SCROLL_UP: case ACT_SCROLL_DOWN:
        return 0;                           /* the keys do these already */
    default:
        return 1;
    }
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
 * The mark is a bar in the margin, where nothing else is drawn. So it can be
 * moved by repainting two small strips instead of the screen.
 */
static void draw_pick(int color, int flush)
{
    if (pick_row < 0 || pick_row >= row_count) return;

    const hit_row *r = &rows[pick_row];
    int x = (r->x > 0 ? r->x : margin) - margin * 2 / 5;
    int w = margin / 4;
    int y = r->y + r->h / 8;
    int h = r->h * 3 / 4;

    FillArea(x, y, w, h, color);
    if (flush) PartialUpdate(x, y, w, h);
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
    FullUpdate();
}

static void draw_header(const char *title)
{
    draw_header_ex(title, 0);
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

    SetFont(font_hint, BLACK);
    DrawTextRect(margin, y, screen_w - margin * 2, row_h / 2,
                 "! Certificate checking is off (insecure=1)",
                 ALIGN_CENTER | DOTS);
    return y + row_h / 2 + row_h / 8;
}

static void draw_footer(const char *hint)
{
    SetFont(font_hint, DGRAY);
    /* A gap above, because the buttons at the bottom end exactly there. */
    DrawTextRect(margin, screen_h - row_h * 3 / 4, screen_w - margin * 2, row_h / 2,
                 hint, ALIGN_CENTER | DOTS);
}

static int draw_field(int y, const char *label, const char *value, int action)
{
    int label_w = (screen_w - margin * 2) * 2 / 5;

    SetFont(font_body, BLACK);
    DrawTextRect(margin, y + row_h / 4, label_w, row_h / 2, label, ALIGN_LEFT | DOTS);
    DrawTextRect(margin + label_w, y + row_h / 4, screen_w - margin * 2 - label_w,
                 row_h / 2, value, ALIGN_RIGHT | DOTS);
    DrawLine(margin, y + row_h, screen_w - margin, y + row_h, LGRAY);

    add_row(y, row_h, action);
    return y + row_h;
}

/*
 * The button styles of the PocketBook firmware: nearly square corners, black
 * with white text for the main action on a screen, a black outline for the
 * others, gray for what is not available right now.
 */
typedef enum { BTN_NORMAL, BTN_MAIN, BTN_OFF } btn_style;

static void draw_button_style(int x, int y, int w, const char *text, int action,
                              btn_style style)
{
    int frame = (style == BTN_OFF) ? LGRAY : BLACK;

    fill_round(x, y, w, row_h, screen_w / 100, line_width(), frame,
               (style == BTN_MAIN) ? BLACK : WHITE);
    SetFont(font_body, (style == BTN_MAIN) ? WHITE : frame);
    DrawTextRect(x, y, w, row_h, text, ALIGN_CENTER | VALIGN_MIDDLE);

    if (style != BTN_OFF) add_row_at(x, y, w, row_h, action);
}

static void draw_button_at(int x, int y, int w, const char *text, int action)
{
    draw_button_style(x, y, w, text, action, BTN_NORMAL);
}

static int draw_button(int y, const char *text, int action)
{
    draw_button_at(margin, y, screen_w - margin * 2, text, action);
    return y + row_h;
}

/* Two buttons side by side, the first one being the main action. */
static void draw_button_pair(int y, const char *main_text, int main_action,
                             const char *text, int action)
{
    int w = (screen_w - margin * 2 - margin / 2) / 2;

    draw_button_style(margin, y, w, main_text, main_action, BTN_MAIN);
    draw_button_at(margin + w + margin / 2, y, w, text, action);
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
    int sy = y + (row_h - h) / 2;
    int pill = w * 65 / 100;
    int color = on ? BLACK : 0x777777;
    int px = on ? x + w - pill : x;

    SetFont(font_body, BLACK);
    DrawTextRect(margin, y, x - margin * 2, row_h, label,
                 ALIGN_LEFT | VALIGN_MIDDLE | DOTS);

    fill_round(x, sy, w, h, h / 2, line_width(), color, WHITE);
    fill_round(px, sy, pill, h, h / 2, line_width(), color, color);
    /* The pill's inner end sits inside the oval: its corners were blended with
     * white, which is what is there, so only the outline needs restoring. */
    FillArea(x + h / 2, sy, w - h, line_width(), color);
    FillArea(x + h / 2, sy + h - line_width(), w - h, line_width(), color);

    SetFont(font_hint, WHITE);
    DrawTextRect(px, sy, pill, h, on ? "on" : "off", ALIGN_CENTER | VALIGN_MIDDLE);
    DrawLine(margin, y + row_h, screen_w - margin, y + row_h, LGRAY);

    add_row(y, row_h, action);
    return y + row_h;
}

/* Bottom row of a paged list: previous, one action of its own, next. */
static void draw_pager(int page, int pages, const char *text, int action)
{
    int py = screen_h - row_h * 2;
    int third = (screen_w - margin * 2 - margin) / 3;

    draw_button_style(margin, py, third, "< Prev", ACT_PREV_PAGE,
                      page > 0 ? BTN_NORMAL : BTN_OFF);
    draw_button_at(margin + third + margin / 2, py, third, text, action);
    draw_button_style(margin + (third + margin / 2) * 2, py, third,
                      "Next >", ACT_NEXT_PAGE,
                      page + 1 < pages ? BTN_NORMAL : BTN_OFF);
}

static void draw_setup_screen(void)
{
    ClearScreen();
    row_count = 0;

    draw_header("AudioPocketShelf");

    int y = header_h + row_h / 3;

    y = draw_insecure_banner(y);

    SetFont(font_hint, DGRAY);
    DrawTextRect(margin, y, screen_w - margin * 2, row_h,
                 "Sign in once as an admin. This device gets its own API key; "
                 "your password is not saved.", ALIGN_LEFT);
    y += row_h + row_h / 4;

    y = draw_field(y, "Server",
                   form_server[0] ? form_server : "(tap to set)",
                   ACT_EDIT_SERVER);
    y = draw_field(y, "Admin username",
                   form_admin_user[0] ? form_admin_user : "(tap to set)",
                   ACT_EDIT_ADMIN_USER);
    y = draw_field(y, "Admin password",
                   form_admin_pass[0] ? "(entered)" : "(tap to set)",
                   ACT_EDIT_ADMIN_PASS);
    y = draw_field(y, "Create key for",
                   form_target_user[0] ? form_target_user
                                       : (form_admin_user[0] ? form_admin_user
                                                             : "(same as admin)"),
                   ACT_EDIT_TARGET_USER);
    y = draw_switch(y, "Send listening progress", !config.no_sync, ACT_TOGGLE_SYNC);
    char version[32];
    snprintf(version, sizeof version, "Version %s", ABS_CLIENT_VERSION);
    y = draw_field(y, version, "Check for updates", ACT_UPDATE);

    y += row_h / 2;
    draw_button_style(margin, y, screen_w - margin * 2, "Sign in and create key",
                      ACT_SIGN_IN, BTN_MAIN);
    y += row_h + row_h / 3;

    if (status_message[0]) {
        SetFont(font_hint, BLACK);
        DrawTextRect(margin, y, screen_w - margin * 2, row_h * 3 / 2,
                     status_message, ALIGN_LEFT);
        y += row_h * 3 / 2;
    }

    int half = (screen_w - margin * 2 - margin / 2) / 2;
    int x = margin;
    if (config.token[0] && library_count >= 0) {
        draw_button_at(x, y, half, "Show libraries", ACT_SHOW_LIBRARIES);
        x += half + margin / 2;
    }
    if (manifest.count > 0) {
        draw_button_at(x, y, half, "Downloaded books", ACT_DOWNLOADS);
    }

    draw_footer(abs_version_string());

    finish_screen();
}

static void draw_libraries_screen(void)
{
    ClearScreen();
    row_count = 0;

    draw_header("Libraries");

    int y = header_h + row_h / 3;
    y = draw_insecure_banner(y);

    /*
     * Sync reports here, not on the setup screen: this is where the app lands
     * on launch, and the result was previously written to status_message and
     * never drawn.
     */
    status_y = y;
    if (status_message[0] || manifest.count > 0) {
        /* With downloads a sync may still report, so keep its place free. */
        SetFont(font_hint, DGRAY);
        DrawTextRect(margin, y, screen_w - margin * 2, row_h / 2,
                     status_message, ALIGN_LEFT | DOTS);
        y += row_h / 2 + row_h / 6;
        DrawLine(margin, y, screen_w - margin, y, LGRAY);
        y += row_h / 6;
    }

    if (manifest.count > 0) {
        char count[16];
        snprintf(count, sizeof count, "%d", manifest.count);
        y = draw_field(y, "Downloaded books", count, ACT_DOWNLOADS);
    }

    library_pages = 1;
    if (library_count > 0) {
        int per_page = (screen_h - row_h * 5 / 2 - y) / row_h;
        if (per_page < 1) per_page = 1;
        library_pages = (library_count + per_page - 1) / per_page;
        if (library_page >= library_pages) library_page = library_pages - 1;

        int first = library_page * per_page;
        SetFont(font_body, BLACK);
        for (int i = first; i < library_count && i < first + per_page; i++) {
            DrawTextRect(margin, y + row_h / 4, screen_w - margin * 2, row_h / 2,
                         libraries[i].name, ALIGN_LEFT | DOTS);
            DrawLine(margin, y + row_h, screen_w - margin, y + row_h, LGRAY);
            add_row(y, row_h, ACT_PICK_LIBRARY_BASE + i);
            y += row_h;
        }
    } else {
        SetFont(font_body, DGRAY);
        DrawTextRect(margin, y, screen_w - margin * 2, row_h * 2,
                     (library_count == 0) ? "No book libraries on this server."
                                          : "Not connected yet.",
                     ALIGN_LEFT);
        y += row_h * 2;
    }

    if (library_pages > 1) {
        draw_pager(library_page, library_pages, "Setup", ACT_OPEN_SETUP);
    } else {
        y += row_h / 2;
        draw_button(y, "Setup", ACT_OPEN_SETUP);
    }

    draw_footer("Hold Next to select  |  Hold Previous to go back");
    finish_screen();
}

/*
 * One row of a book list. `dir` is where a downloaded book is, else NULL. Cover on the left, title above author and length.
 *
 * Split out so a cover arriving later can repaint just its own row instead of
 * forcing a full-screen refresh, which on e-ink is both slow and visibly
 * flashy.
 */
static void draw_book_row(int y, const char *id, const char *dir,
                          const char *title, const char *author, const char *meta)
{
    int text_x = margin;
    int author_w;

    if (cover_w > 0) {
        int cy = y + (row_h - cover_h) / 2;

        /* Covers are only drawn from cache here: fetching happens on a timer,
         * never during a paint. */
        ibitmap *bmp = dir != NULL
            ? abs_cover_get_saved(&config, id, dir, cover_w, cover_h)
            : abs_cover_get(&config, id, cover_w, cover_h, 0);
        if (bmp != NULL) {
            DrawBitmap(margin + (cover_w - bmp->width) / 2,
                       y + (row_h - bmp->height) / 2, bmp);
        } else {
            /* Placeholder keeps the text aligned while covers load. */
            DrawRect(margin, cy, cover_w, cover_h, LGRAY);
        }
        text_x = margin + cover_w + margin / 2;
    }

    SetFont(font_body, BLACK);
    DrawTextRect(text_x, y + row_h / 8, screen_w - text_x - margin, row_h / 2,
                 title, ALIGN_LEFT | DOTS);

    SetFont(font_hint, DGRAY);
    author_w = screen_w - text_x - margin * 3 / 2 - StringWidth(meta);
    DrawTextRect(text_x, y + row_h / 2, author_w, row_h / 3, author,
                 ALIGN_LEFT | DOTS);
    DrawTextRect(text_x, y + row_h / 2, screen_w - text_x - margin, row_h / 3,
                 meta, ALIGN_RIGHT | DOTS);

    DrawLine(margin, y + row_h, screen_w - margin, y + row_h, LGRAY);
}

static void draw_item_row(int i, int y)
{
    char meta[64];

    abs_format_duration(items[i].duration, meta, sizeof meta);
    draw_book_row(y, items[i].id, NULL, items[i].title, items[i].author, meta);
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
    char counter[192];

    ClearScreen();
    row_count = 0;

    draw_header_ex(search_query[0] ? search_query
                                   : (current_library_name[0] ? current_library_name
                                                              : "Books"), 1);

    int y = header_h + row_h / 4;

    if (item_count <= 0) {
        SetFont(font_body, DGRAY);
        DrawTextRect(margin, y, screen_w - margin * 2, row_h * 2,
                     "No books on this page.", ALIGN_LEFT);
    }

    for (int i = first_visible_item(); i < end_visible_item(); i++) {
        item_row_y[i] = y;
        draw_item_row(i, y);
        add_row(y, row_h, ACT_PICK_ITEM_BASE + i);
        y += row_h;
    }

    int pages = item_pages();

    if (!search_query[0]) {
        draw_pager(item_page, pages, "Search", ACT_SEARCH);
    } else if (pages > 1) {
        draw_pager(item_page, pages, "Clear search", ACT_CLEAR_SEARCH);
    } else {
        draw_button(screen_h - row_h * 2, "Clear search", ACT_CLEAR_SEARCH);
    }

    if (search_query[0] && pages > 1) {
        snprintf(counter, sizeof counter, "Page %d of %d  -  %d results for \"%s\"",
                 item_page + 1, pages, item_count, search_query);
    } else if (search_query[0]) {
        snprintf(counter, sizeof counter, "%d result%s for \"%s\"",
                 item_count, item_count == 1 ? "" : "s", search_query);
    } else {
        snprintf(counter, sizeof counter, "Page %d of %d  -  %d books  -  %s",
                 item_page + 1, pages, item_total, abs_version_string());
    }
    draw_footer(counter);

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

static void draw_detail_screen(void)
{
    char line[512];
    char dur[32], size[32];

    ClearScreen();
    row_count = 0;

    draw_header_ex(current_library_name[0] ? current_library_name : "Book", 1);

    int y = header_h + row_h / 3;

    int text_x = margin;
    int big_w = screen_w / 3;
    int big_h = big_w * 3 / 2;

    ibitmap *cover = abs_cover_get(&config, detail.id, big_w, big_h, 0);
    if (cover != NULL) {
        DrawBitmap(margin, y, cover);
        text_x = margin + cover->width + margin;
    }

    SetFont(font_title, BLACK);
    int title_h = row_h;
    DrawTextRect(text_x, y, screen_w - text_x - margin, title_h * 2,
                 detail.title, ALIGN_LEFT);
    y += title_h * 2;

    if (detail.subtitle[0]) {
        SetFont(font_hint, DGRAY);
        DrawTextRect(text_x, y, screen_w - text_x - margin, row_h / 2,
                     detail.subtitle, ALIGN_LEFT | DOTS);
        y += row_h / 2;
    }

    SetFont(font_body, BLACK);
    if (detail.author[0]) {
        DrawTextRect(text_x, y, screen_w - text_x - margin, row_h / 2,
                     detail.author, ALIGN_LEFT | DOTS);
        y += row_h / 2;
    }

    SetFont(font_hint, DGRAY);
    if (detail.narrator[0]) {
        snprintf(line, sizeof line, "Read by %s", detail.narrator);
        DrawTextRect(text_x, y, screen_w - text_x - margin, row_h / 3, line,
                     ALIGN_LEFT | DOTS);
        y += row_h / 3;
    }
    if (detail.series[0]) {
        DrawTextRect(text_x, y, screen_w - text_x - margin, row_h / 3,
                     detail.series, ALIGN_LEFT | DOTS);
        y += row_h / 3;
    }

    /* Push past the cover before the stats line and description. */
    if (cover != NULL && y < header_h + row_h / 3 + cover->height) {
        y = header_h + row_h / 3 + cover->height + row_h / 6;
    }

    abs_format_duration(detail.duration, dur, sizeof dur);
    abs_format_size(detail.size, size, sizeof size);
    snprintf(line, sizeof line, "%s  -  %d file%s  -  %d chapters  -  %s%s%s",
             dur, detail.num_tracks, detail.num_tracks == 1 ? "" : "s",
             detail.num_chapters, size,
             detail.published_year[0] ? "  -  " : "", detail.published_year);
    DrawTextRect(margin, y, screen_w - margin * 2, row_h / 3, line,
                 ALIGN_LEFT | DOTS);
    y += row_h / 2;

    if (server_position >= 0 || server_position == -2) {
        char pos_s[64];
        SetFont(font_hint, BLACK);
        if (server_position == -2) {
            snprintf(line, sizeof line, "Audiobookshelf: finished");
        } else {
            abs_format_duration(server_position, pos_s, sizeof pos_s);
            snprintf(line, sizeof line, "Audiobookshelf: %s of %s", pos_s, dur);
        }
        DrawTextRect(text_x, y, screen_w - text_x - margin, row_h / 3, line,
                     ALIGN_LEFT | DOTS);
        y += row_h / 3;
    }

    DrawLine(margin, y, screen_w - margin, y, LGRAY);
    y += row_h / 4;

    /* Description fills whatever is left, a page at a time. */
    int desc_top = y;
    int desc_h = screen_h - row_h * 3 - desc_top;
    if (desc_h > 0 && detail.description[0]) {
        static char shown[ABS_MAX_DESC];
        const char *text = detail.description + desc_start[desc_page];

        SetFont(font_body, BLACK);
        int n = text_that_fits(text, screen_w - margin * 2, desc_h);
        int next = n;
        while (text[next] == ' ' || text[next] == '\n') next++;

        /* n == 0: not even one word fits, so there is nothing to page by. */
        desc_next = (n > 0 && text[next] != '\0') ? desc_start[desc_page] + next : 0;
        if (n == 0) n = (int)strlen(text);

        snprintf(shown, sizeof shown, "%.*s", n, text);
        DrawTextRect(margin, desc_top, screen_w - margin * 2, desc_h, shown, ALIGN_LEFT);
    } else if (!detail.description[0]) {
        SetFont(font_hint, DGRAY);
        DrawTextRect(margin, desc_top, screen_w - margin * 2, row_h,
                     "No description.", ALIGN_LEFT);
    }

    /* Tap the lower part of the description to go down, the upper part to go
     * back up -- the usual e-reader idiom, and it needs no extra chrome. */
    if (desc_h > row_h) {
        int split = desc_top + desc_h / 3;
        add_row(desc_top, split - desc_top, ACT_SCROLL_UP);
        add_row(split, desc_top + desc_h - split, ACT_SCROLL_DOWN);
    }

    /* Actions sit above the description so they are always reachable without
     * scrolling. */
    int act_y = screen_h - row_h * 2;
    const abs_download *have = abs_manifest_find(&manifest, detail.id);

    if (have != NULL) {
        draw_button_pair(act_y, "Play", ACT_PLAY, "Delete", ACT_DELETE);
    } else if (detail.track_count > 0) {
        char label[64], sz[32];
        abs_format_size(detail.tracks_total_size, sz, sizeof sz);
        snprintf(label, sizeof label, "Download  (%s)", sz);
        draw_button_style(margin, act_y, screen_w - margin * 2, label,
                          ACT_DOWNLOAD, BTN_MAIN);
    }

    draw_footer("Hold Next to select  |  Hold Previous to go back");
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
    char line[256], done_s[32], total_s[32];

    if (dl_dyn_h <= 0) return;

    FillArea(0, dl_dyn_y, screen_w, dl_dyn_h, WHITE);

    int y = dl_dyn_y;

    SetFont(font_hint, DGRAY);
    snprintf(line, sizeof line, "File %d of %d  -  %s",
             st->track_index + 1, st->track_count, st->current_name);
    DrawTextRect(margin, y, screen_w - margin * 2, row_h / 2, line,
                 ALIGN_CENTER | DOTS);
    y += row_h;

    int bar_w = screen_w - margin * 2;
    int bar_h = row_h / 2;
    int pct = 0;
    if (st->total_bytes > 0) {
        pct = (int)((st->done_bytes * 100) / st->total_bytes);
        if (pct > 100) pct = 100;
    }

    DrawRect(margin, y, bar_w, bar_h, BLACK);
    if (pct > 0) FillArea(margin + 2, y + 2, (bar_w - 4) * pct / 100, bar_h - 4, BLACK);
    y += bar_h + row_h / 3;

    abs_format_size(st->done_bytes, done_s, sizeof done_s);
    abs_format_size(st->total_bytes, total_s, sizeof total_s);
    snprintf(line, sizeof line, "%s of %s  (%d%%)", done_s, total_s, pct);
    SetFont(font_body, BLACK);
    DrawTextRect(margin, y, screen_w - margin * 2, row_h / 2, line, ALIGN_CENTER);

    if (flush) PartialUpdate(0, dl_dyn_y, screen_w, dl_dyn_h);
}

static void draw_download_screen(void)
{
    const abs_dl_status *st = abs_dl_status_get();

    ClearScreen();
    row_count = 0;

    draw_header("Downloading");

    int y = header_h + row_h;

    SetFont(font_body, BLACK);
    DrawTextRect(margin, y, screen_w - margin * 2, row_h, detail.title,
                 ALIGN_CENTER | DOTS);
    y += row_h;

    /* Everything that changes during the transfer lives in this strip. */
    dl_dyn_y = y;
    dl_dyn_h = row_h * 2 + row_h / 2;
    draw_download_dynamic(0);
    y += dl_dyn_h + row_h / 3;

    if (st->state == DL_RUNNING) {
        draw_button(y, "Cancel", ACT_CANCEL_DL);
    } else {
        SetFont(font_hint, BLACK);
        DrawTextRect(margin, y, screen_w - margin * 2, row_h * 2,
                     st->message, ALIGN_CENTER);
        y += row_h * 2;

        draw_button_at(margin, y, screen_w - margin * 2, "Back to book",
                       ACT_BACK_TO_ITEMS);
    }

    draw_footer("Sleep is held off while downloading");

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

    draw_header_ex("Downloaded books", library_count >= 0);

    int y = header_h + row_h / 4;

    for (int i = 0; i < manifest.count; i++) total += manifest.items[i].size;
    abs_format_size(total, used, sizeof used);
    abs_format_size(abs_dl_free_space(), room, sizeof room);
    snprintf(line, sizeof line, "%d book%s, %s  -  %s free", manifest.count,
             manifest.count == 1 ? "" : "s", used, room);

    SetFont(font_hint, DGRAY);
    DrawTextRect(margin, y, screen_w - margin * 2, row_h / 2, line, ALIGN_LEFT | DOTS);
    y += row_h / 2;

    /* Usually the reason for being here instead of in the library. */
    if (status_message[0]) {
        SetFont(font_hint, BLACK);
        DrawTextRect(margin, y, screen_w - margin * 2, row_h / 2,
                     status_message, ALIGN_LEFT | DOTS);
        y += row_h / 2;
    }
    DrawLine(margin, y, screen_w - margin, y, LGRAY);

    /* One row of buttons, two when there is something to page. */
    int bottom = screen_h - row_h * 9 / 4;
    int per_page = (bottom - y) / row_h;
    if (per_page < 1) per_page = 1;
    if (manifest.count > per_page) {
        per_page = (bottom - row_h * 5 / 4 - y) / row_h;
        if (per_page < 1) per_page = 1;
    }
    downloads_pages = (manifest.count + per_page - 1) / per_page;
    if (downloads_pages < 1) downloads_pages = 1;
    if (downloads_page >= downloads_pages) downloads_page = downloads_pages - 1;

    if (manifest.count == 0) {
        SetFont(font_body, DGRAY);
        DrawTextRect(margin, y + row_h / 2, screen_w - margin * 2, row_h * 2,
                     "No downloaded books.", ALIGN_LEFT);
    }

    int first = downloads_page * per_page;
    for (int i = first; i < manifest.count && i < first + per_page; i++) {
        const abs_download *e = &manifest.items[i];
        double pos = local_position(e);
        char meta[64];

        abs_format_size(e->size, used, sizeof used);
        if (pos > 0 && e->duration > 0) {
            snprintf(meta, sizeof meta, "%d%%  -  %s",
                     (int)(pos * 100 / e->duration), used);
        } else {
            snprintf(meta, sizeof meta, "%s", used);
        }
        draw_book_row(y, e->item_id, e->dir, e->title, e->author, meta);
        add_row(y, row_h, ACT_PICK_LOCAL_BASE + i);
        y += row_h;
    }

    int by = screen_h - row_h * 2;
    const char *go = (library_count >= 0) ? "Libraries" : "Connect";
    int go_action = (library_count >= 0) ? ACT_SHOW_LIBRARIES : ACT_CONNECT;

    if (downloads_pages > 1) {
        int w = (screen_w - margin * 2 - margin / 2) / 2;
        draw_button_pair(by - row_h * 5 / 4, go, go_action, "Setup", ACT_OPEN_SETUP);
        draw_button_style(margin, by, w, "< Prev", ACT_PREV_PAGE,
                          downloads_page > 0 ? BTN_NORMAL : BTN_OFF);
        draw_button_style(margin + w + margin / 2, by, w, "Next >", ACT_NEXT_PAGE,
                          downloads_page + 1 < downloads_pages ? BTN_NORMAL : BTN_OFF);
        snprintf(line, sizeof line, "Page %d of %d", downloads_page + 1, downloads_pages);
    } else {
        draw_button_pair(by, go, go_action, "Setup", ACT_OPEN_SETUP);
        snprintf(line, sizeof line, "These books play without Wi-Fi");
    }
    draw_footer(line);
    finish_screen();
}

static void draw_local_screen(void)
{
    const abs_download *e = abs_manifest_find(&manifest, local_id);
    char line[160], a[32], b[32];

    if (e == NULL) {                        /* deleted meanwhile */
        current_screen = SCREEN_DOWNLOADS;
        draw_downloads_screen();
        return;
    }

    ClearScreen();
    row_count = 0;
    draw_header_ex("Downloaded books", 1);

    int y = header_h + row_h / 3;
    int text_x = margin;
    int big_w = screen_w / 3;

    ibitmap *cover = abs_cover_get_saved(&config, e->item_id, e->dir, big_w, big_w * 3 / 2);
    if (cover != NULL) {
        DrawBitmap(margin, y, cover);
        text_x = margin + cover->width + margin;
    }
    int text_w = screen_w - text_x - margin;

    SetFont(font_title, BLACK);
    DrawTextRect(text_x, y, text_w, row_h * 2, e->title, ALIGN_LEFT);
    y += row_h * 2;
    SetFont(font_body, BLACK);
    DrawTextRect(text_x, y, text_w, row_h / 2, e->author, ALIGN_LEFT | DOTS);
    y += row_h * 3 / 4;

    SetFont(font_hint, DGRAY);
    abs_format_duration(e->duration, a, sizeof a);
    abs_format_size(e->size, b, sizeof b);
    snprintf(line, sizeof line, "%s  -  %s", a, b);
    DrawTextRect(text_x, y, text_w, row_h / 3, line, ALIGN_LEFT | DOTS);
    y += row_h / 2;

    double pos = local_position(e);
    if (pos > 0) {
        abs_format_duration(pos, b, sizeof b);
        snprintf(line, sizeof line, "Listened on this reader: %s of %s", b, a);
    } else {
        snprintf(line, sizeof line, "Not started on this reader");
    }
    SetFont(font_hint, BLACK);
    DrawTextRect(text_x, y, text_w, row_h, line, ALIGN_LEFT);

    draw_button_pair(screen_h - row_h * 2, "Play", ACT_PLAY_LOCAL,
                     "Delete", ACT_DELETE_LOCAL);
    draw_footer("Hold Next to select  |  Hold Previous to go back");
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
static void draw_busy(const char *msg)
{
    ClearScreen();

    /* Drop the previous screen's hit targets: a tap landing while we are
     * blocked would otherwise fire whatever used to be at that spot. */
    row_count = 0;

    draw_header("AudioPocketShelf");

    SetFont(font_body, BLACK);
    DrawTextRect(margin, screen_h / 2 - row_h, screen_w - margin * 2, row_h * 2,
                 msg, ALIGN_CENTER);

    SetFont(font_hint, DGRAY);
    DrawTextRect(margin, screen_h / 2 + row_h, screen_w - margin * 2, row_h,
                 "This can take up to a minute on the first connection.",
                 ALIGN_CENTER | DOTS);

    FullUpdate();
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
    DIR *d = opendir(ABS_AUDIO_DIR);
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

    draw_busy("Loading libraries...");

    if (abs_url_libraries(&config, url, sizeof url) == 0) {
        fail("Server address is too long.");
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
        fail("Unexpected reply. Is that address an Audiobookshelf server?");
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
                item_page = restore.page;
                draw_busy("Restoring...");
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

static void fetch_items(void)
{
    char url[ABS_MAX_URL + 128];
    abs_http_response res;

    if (!ready_to_request()) return;

    if (abs_url_library_items(&config, current_library_id, item_page,
                              items_per_page, url, sizeof url) == 0) {
        fail("Server address is too long.");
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

    if (n < 0) { fail("Could not read the book list."); return; }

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
        fail("That search is too long.");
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

    if (n < 0) { fail("Could not read the search results."); return; }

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
        fail("Server address is too long.");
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

    if (!parsed) { fail("Could not read that book's details."); return; }

    /*
     * Deleting a book is the native player's job, so our record can go stale.
     * Drop it if the files are gone; the screen then offers Download again
     * rather than a Play button that opens nothing.
     */
    const abs_download *known = abs_manifest_find(&manifest, detail.id);
    if (known != NULL && !download_present(known->dir)) {
        abs_log("download vanished, forgetting %s", known->item_id);
        abs_manifest_remove(&manifest, detail.id);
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
    int big_w = screen_w / 3;
    abs_cover_get(&config, detail.id, big_w, big_w * 3 / 2, 1);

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

    if (config.server[0] == '\0') { fail("Set the server address first."); return; }
    if (strncmp(config.server, "http://", 7) != 0 &&
        strncmp(config.server, "https://", 8) != 0) {
        fail("Server must start with http:// or https://");
        return;
    }
    if (form_admin_user[0] == '\0') { fail("Enter the admin username."); return; }
    if (form_admin_pass[0] == '\0') { fail("Enter the admin password."); return; }

    /* The caller already painted "Connecting to Wi-Fi...". */
    char neterr[192];
    unsigned long t0 = abs_now_ms();
    if (!abs_net_connect(neterr, sizeof neterr)) {
        abs_log("net connect FAILED after %lums", abs_now_ms() - t0);
        fail(neterr);
        return;
    }
    abs_log("net connect took %lums", abs_now_ms() - t0);

    draw_busy("Signing in...");

    /* --- 1. log in ------------------------------------------------------- */
    if (abs_url_login(&config, url, sizeof url) == 0 ||
        abs_build_login_body(form_admin_user, form_admin_pass,
                             body, sizeof body) == 0) {
        fail("Could not build the sign-in request.");
        return;
    }

    int ok = abs_http_post_json(&config, url, body, NULL, &res, RESPONSE_CAP);
    memset(body, 0, sizeof body);       /* held the password */
    wipe_password();

    if (!ok) { fail(res.error); return; }

    if (res.status == 401 || res.status == 403) {
        abs_http_free(&res);
        fail("Server rejected that username or password.");
        return;
    }
    if (res.status >= 400) {
        long st = res.status;
        abs_http_free(&res);
        char msg[128];
        snprintf(msg, sizeof msg, "Sign-in failed (HTTP %ld).", st);
        fail(msg);
        return;
    }

    int parsed = abs_parse_login(res.data, access_token, sizeof access_token,
                                 self_id, sizeof self_id);
    abs_http_free(&res);

    if (!parsed) {
        fail("Signed in, but the reply had no access token.");
        return;
    }
    abs_log("signed in as %s", form_admin_user);
    draw_busy("Creating API key...");

    /* --- 2. resolve which user the key is for ---------------------------- */
    const char *target_id = self_id;
    int want_other = (form_target_user[0] != '\0' &&
                      strcmp(form_target_user, form_admin_user) != 0);

    if (want_other) {
        if (abs_url_users(&config, url, sizeof url) == 0) {
            fail("Server address is too long.");
            return;
        }

        ok = abs_http_get_auth(&config, url, access_token, &res, RESPONSE_CAP);
        if (!ok) { fail(res.error); return; }

        if (res.status == 403) {
            abs_http_free(&res);
            fail("That account is not an admin, so it cannot create keys for "
                 "other users. Leave 'Create key for' blank to make one for "
                 "yourself.");
            return;
        }
        if (res.status >= 400) {
            long st = res.status;
            abs_http_free(&res);
            char msg[128];
            snprintf(msg, sizeof msg, "Could not list users (HTTP %ld).", st);
            fail(msg);
            return;
        }

        int n = abs_parse_users(res.data, users, MAX_USERS);
        abs_http_free(&res);

        if (n <= 0) { fail("Could not read the user list."); return; }

        const char *found = find_user_id(form_target_user, n);
        if (found == NULL) {
            char msg[256];
            snprintf(msg, sizeof msg, "No user called \"%s\" on this server.",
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
        fail("Could not build the key request.");
        return;
    }

    ok = abs_http_post_json(&config, url, body, access_token, &res, RESPONSE_CAP);
    if (!ok) { fail(res.error); return; }

    if (res.status == 403) {
        abs_http_free(&res);
        fail("Not allowed to create a key for that account. Creating one for "
             "the root user requires signing in as root.");
        return;
    }
    if (res.status >= 400) {
        long st = res.status;
        abs_http_free(&res);
        char msg[160];
        snprintf(msg, sizeof msg,
                 "Could not create key (HTTP %ld). Admin rights are required.", st);
        fail(msg);
        return;
    }

    char key[ABS_MAX_TOKEN];
    parsed = abs_parse_api_key(res.data, key, sizeof key);
    abs_http_free(&res);

    if (!parsed) {
        fail("Key created, but the server did not return it. Check the API "
             "Keys page on the server.");
        return;
    }

    snprintf(config.token, sizeof config.token, "%s", key);
    memset(key, 0, sizeof key);
    memset(access_token, 0, sizeof access_token);

    if (!config_save()) {
        fail("Got a key but could not save it to the device.");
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
         * is already warm from viewing the book. */
        abs_cover_save_beside(&config, dl_entry.item_id, dl_entry.dir);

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
                 "Progress for %d book%s could not be sent. Next time.",
                 failed, failed == 1 ? "" : "s");
    } else if (pushed > 0) {
        snprintf(status_message, sizeof status_message,
                 "Synced progress for %d book%s.", pushed, pushed == 1 ? "" : "s");
    } else if (checked > 0) {
        snprintf(status_message, sizeof status_message,
                 "Progress up to date (%d book%s checked).",
                 checked, checked == 1 ? "" : "s");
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
        Message(ICON_WARNING, "Not sent",
                "The position could not be sent. The app will ask again next time.",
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
    if (c->finished) snprintf(there, sizeof there, "finished");

    snprintf(text, sizeof text,
             "%s\n\nOn the server: %s\nOn this reader: %s\n\n"
             "Another device is further on. Which position should the server keep?",
             c->title, there, here);

    dialog_open = 1;
    Dialog(ICON_QUESTION, "Listening position", text, "Server", "This reader",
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
        FillArea(0, status_y, screen_w, row_h / 2, WHITE);
        SetFont(font_hint, DGRAY);
        DrawTextRect(margin, status_y, screen_w - margin * 2, row_h / 2,
                     status_message, ALIGN_LEFT | DOTS);
        PartialUpdate(0, status_y, screen_w, row_h / 2);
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
    draw_busy("Loading book...");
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

    snprintf(search_query, sizeof search_query, "%s", search_input);
    draw_busy("Searching...");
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
        current_screen = SCREEN_LIBRARIES;
        draw_current_screen();
        break;
    case SCREEN_LOCAL:
        current_screen = SCREEN_DOWNLOADS;
        draw_current_screen();
        break;
    case SCREEN_DOWNLOADS:
        if (library_count < 0) { CloseApp(); break; }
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

    case SCREEN_ITEMS:
        if (item_page + step < 0 || item_page + step >= item_pages()) return 0;
        item_page += step;
        if (search_query[0]) {
            draw_current_screen();
            start_cover_loading();
        } else {
            defer_items("Loading...");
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
        Message(ICON_WARNING, "Not deleted",
                "The files of this book could not be deleted.", 3000);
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
        Message(ICON_WARNING, "Not now", "This book is being downloaded.", 3000);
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
             "%s\n\nThis frees %s on the reader. The book stays on the server.%s",
             e->title, size,
             unsent ? "\n\nYour latest listening position has not been sent to "
                      "the server yet and would be lost." : "");

    dialog_open = 1;
    Dialog(ICON_QUESTION, "Delete from the reader?", text, "Cancel", "Delete",
           delete_answered);
}

/* ---------------------------------------------------------------- updates -- */

#define UPDATE_ZIP ABS_APP_DIR "/update.zip"
#define UPDATE_CA  ABS_APP_DIR "/cacert.pem"

static abs_release release;

static void update_failed(const char *what, const char *why)
{
    abs_log("update: %s: %s", what, why);
    draw_current_screen();
    Message(ICON_WARNING, "Update", what, 5000);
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
        update_failed("The new version could not be downloaded.", error);
    } else if (!right) {
        update_failed("The downloaded file is damaged. Try again later.", sha);
    } else if (!installed) {
        update_failed("The new version could not be installed.", error);
    } else {
        abs_log("update: %s installed", release.version);
        draw_current_screen();
        dialog_open = 1;                    /* for good: the app closes */
        Dialog(ICON_INFORMATION, "Update",
               "The new version is installed. The app will close now, "
               "then open it again.", "OK", NULL, update_done);
    }
}

static void update_answered(int button)
{
    dialog_open = 0;
    if (button != 2) return;
    draw_busy("Downloading the new version...");
    SetWeakTimer("abs_update", install_update_cb, 200);
}

static void check_update_cb(void)
{
    static char text[200];
    char error[200] = "";

    if (!abs_net_connect(error, sizeof error)) {
        update_failed("There is no connection to the internet.", error);
        return;
    }

    char *json = abs_http_fetch_text(ABS_UPDATE_API, UPDATE_CA, error, sizeof error);
    int found = json != NULL && abs_newest_release(json, &release);
    free(json);

    if (!found) {
        update_failed("The list of versions could not be loaded.",
                      error[0] ? error : "no release in the reply");
        return;
    }

    abs_log("update: newest %s, installed %s", release.version, ABS_CLIENT_VERSION);
    draw_current_screen();
    if (abs_version_compare(release.version, ABS_CLIENT_VERSION) <= 0) {
        Message(ICON_INFORMATION, "Update", "You have the newest version.", 5000);
        return;
    }

    snprintf(text, sizeof text, "There is a new version: %s\nYou have: %s",
             release.version, ABS_CLIENT_VERSION);
    dialog_open = 1;
    Dialog(ICON_QUESTION, "Update", text, "Later", "Install", update_answered);
}

/* Running this far means the version works; the previous one can go. */
static void confirm_update_cb(void)
{
    abs_update_confirm(ABS_APP_DIR);
}

static void handle_action(int action)
{
    switch (action) {
    case ACT_EDIT_SERVER:
        OpenKeyboard("Server address", form_server, sizeof form_server - 1,
                     KBD_URL, server_entered);
        break;

    case ACT_EDIT_ADMIN_USER:
        OpenKeyboard("Admin username", form_admin_user,
                     sizeof form_admin_user - 1, KBD_NORMAL, admin_user_entered);
        break;

    case ACT_EDIT_ADMIN_PASS:
        OpenKeyboard("Admin password", form_admin_pass,
                     sizeof form_admin_pass - 1, KBD_PASSWORD, admin_pass_entered);
        break;

    case ACT_EDIT_TARGET_USER:
        OpenKeyboard("Create key for (blank = yourself)", form_target_user,
                     sizeof form_target_user - 1, KBD_NORMAL, target_user_entered);
        break;

    case ACT_SIGN_IN:
        /* Same rule as every other request: never from inside a handler. */
        draw_busy("Connecting to Wi-Fi...");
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

    case ACT_DOWNLOAD: {
        /* Already downloading? Show it rather than starting a second one on
         * top of the first. */
        if (abs_dl_status_get()->state == DL_RUNNING) {
            current_screen = SCREEN_DOWNLOAD;
            draw_current_screen();
            break;
        }

        char dir[ABS_MAX_DIR];
        if (abs_manifest_dir_for(detail.author, detail.title, dir, sizeof dir) == 0) {
            Message(ICON_WARNING, "Cannot download",
                    "That book's title is too long for a folder name.", 3000);
            break;
        }

        /* Capture the book now: `detail` may be a different one by the time
         * the transfer finishes. */
        memset(&dl_entry, 0, sizeof dl_entry);
        snprintf(dl_entry.item_id, sizeof dl_entry.item_id, "%s", detail.id);
        snprintf(dl_entry.dir, sizeof dl_entry.dir, "%s", dir);
        snprintf(dl_entry.title, sizeof dl_entry.title, "%s", detail.title);
        snprintf(dl_entry.author, sizeof dl_entry.author, "%s", detail.author);
        dl_entry.duration = detail.duration;
        dl_entry.track_count = detail.track_count;

        if (abs_dl_start(&config, &detail, dir)) {
            SetWeakTimer("abs_dl", dl_pump_cb, 100);
        }
        current_screen = SCREEN_DOWNLOAD;
        draw_current_screen();
        break;
    }

    case ACT_CANCEL_DL:
        abs_dl_cancel();
        ClearTimerByName("abs_dl");
        draw_current_screen();
        break;

    case ACT_PLAY: {
        const abs_download *have = abs_manifest_find(&manifest, detail.id);
        if (have == NULL) break;

        if (detail.track_count == 0) {
            Message(ICON_WARNING, "Nothing to play",
                    "This book has no audio files.", 3000);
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

        if (!first_audio_file(have->dir, path, sizeof path)) {
            Message(ICON_WARNING, "Nothing to play",
                    "The files of this book are gone.", 3000);
            break;
        }
        play_file(path);
        break;
    }

    case ACT_DELETE:
        ask_delete(detail.id);
        break;

    case ACT_DELETE_LOCAL:
        ask_delete(local_id);
        break;

    case ACT_DOWNLOADS:
        downloads_page = 0;
        status_message[0] = '\0';
        show_downloads();
        break;

    case ACT_CONNECT:
        draw_busy("Connecting to Wi-Fi...");
        SetWeakTimer("abs_autofetch", autofetch_cb, 200);
        break;

    case ACT_TOGGLE_SYNC:
        config.no_sync = !config.no_sync;
        if (!config_save()) {
            config.no_sync = !config.no_sync;
            Message(ICON_WARNING, "Not saved", "The setting could not be saved.", 3000);
        }
        draw_current_screen();
        break;

    case ACT_UPDATE:
        if (abs_dl_status_get()->state == DL_RUNNING) {
            Message(ICON_WARNING, "Not now", "A book is being downloaded.", 3000);
            break;
        }
        draw_busy("Looking for a new version...");
        SetWeakTimer("abs_update", check_update_cb, 200);
        break;

    case ACT_SEARCH:
        search_input[0] = '\0';
        OpenKeyboard("Search this library", search_input,
                     sizeof search_input - 1, KBD_NORMAL, search_entered);
        break;

    case ACT_CLEAR_SEARCH:
        search_query[0] = '\0';
        item_page = 0;
        defer_items("Loading books...");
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

    default:
        if (action >= ACT_PICK_LOCAL_BASE) {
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
                defer_items("Loading books...");
            }
        }
        break;
    }
}

static void handle_tap(int x, int y)
{
    for (int i = 0; i < row_count; i++) {
        if (x >= rows[i].x && x < rows[i].x + rows[i].w &&
            y >= rows[i].y && y < rows[i].y + rows[i].h) {
            handle_action(rows[i].action);
            return;
        }
    }
}

/* ------------------------------------------------------------------- init -- */

static void open_fonts(void)
{
    font_title = OpenFont("default", screen_h / 30, 1);
    font_body  = OpenFont("default", screen_h / 40, 1);
    font_hint  = OpenFont("default", screen_h / 52, 1);
}

static void close_fonts(void)
{
    if (font_title) { CloseFont(font_title); font_title = NULL; }
    if (font_body)  { CloseFont(font_body);  font_body  = NULL; }
    if (font_hint)  { CloseFont(font_hint);  font_hint  = NULL; }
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
        screen_w = ScreenWidth();
        screen_h = ScreenHeight();
        margin   = screen_w / 20;
        row_h    = screen_h / 15;
        header_h = screen_h / 12;

        /* Fill the space between header and pager, leaving room for both.
         * Must be non-zero: the server treats limit=0 as "no limit" and would
         * return the entire library in one response. */
        items_per_page = (screen_h - header_h - row_h * 3) / row_h;
        if (items_per_page < 4) items_per_page = 4;
        if (items_per_page > MAX_ITEMS) items_per_page = MAX_ITEMS;

        /* Cover thumbnails sit inside a list row, at book proportions.
         * These were previously left at zero, which disabled list covers and
         * the whole progressive-loading path along with them. */
        cover_h = row_h - row_h / 8;
        cover_w = cover_h * 2 / 3;

        {
            unsigned long t = abs_now_ms();
            open_fonts();
            abs_log_init();
            abs_log("fonts opened in %lums", abs_now_ms() - t);

            t = abs_now_ms();
            abs_log("start: %dx%d, %s", screen_w, screen_h, GetDeviceModel());
            adopt_old_data();
            config_load();
            abs_covers_init();
            load_state();
            manifest_load();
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
        int autofetch = (current_screen == SCREEN_LIBRARIES && library_count < 0);

        /* Paint, but never work, inside EVT_SHOW.
         *
         * inkview has its own show sequence to finish after this handler
         * returns. Blocking here (NetConnect, HTTP) stops the panel ever
         * flushing what we drew -- the screen sits stale until some later
         * event pumps the loop, which looks exactly like a long hang that
         * "clears when you press a button". So we paint a status, return
         * immediately, and do the real work from a timer on the next turn
         * of the event loop. */
        if (autofetch) {
            draw_busy("Connecting to Wi-Fi...");
        } else {
            draw_current_screen();
        }
        abs_log("first paint in %lums (screen %d)", abs_now_ms() - t, current_screen);

        SetWeakTimer("abs_confirm", confirm_update_cb, 100);
        if (autofetch) {
            SetWeakTimer("abs_autofetch", autofetch_cb, 200);
        }
        break;
    }

    case EVT_POINTERUP:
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
