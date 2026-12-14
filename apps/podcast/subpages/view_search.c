/**
 * @file view_search.c
 * @brief Search page — triggers async backend search, navigates to results
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "view_search.h"
#include "../view.h"
#include "../app.h"
#include "../model.h"
#include "../controller.h"
#include "lv_page.h"
#include "lv_toast.h"
#include "lang.h"
#include "pinyin_zh_cn.h"

extern PodcastApp g_podcast_app;

typedef struct {
    lv_obj_t *textarea;
    lv_obj_t *kb;
    lv_obj_t *ime;
    lv_obj_t *cand;
    lv_obj_t *history;
} SearchPageCtx;

static SearchPageCtx *g_active_search_ctx = NULL;

static void do_search(const char *query) {
    if (!query || !query[0]) return;
    podcast_model_add_search_history(&g_podcast_app, query);
    /* Initiate async search */
    podcast_controller_search(&g_podcast_app, query);
    /* Navigate to results — results page will poll for completion */
    PAGE_NAVIGATE_TO((&g_podcast_app), PAGE_SEARCH, PAGE_SEARCH_RESULTS, NULL);
}

static void on_enter(lv_event_t *e) {
    SearchPageCtx *ctx = lv_event_get_user_data(e);
    const char *query = lv_textarea_get_text(ctx->textarea);
    do_search(query);
}

static void on_history_clicked(lv_event_t *e) {
    const char *query = (const char *)lv_event_get_user_data(e);
    if (query) do_search(query);
}

/* ── Keyboard show/hide: tap outside to dismiss, tap the search bar to pop up ── */

static bool pt_in_area(const lv_point_t *pt, const lv_area_t *a) {
    return pt->x >= a->x1 && pt->x <= a->x2 && pt->y >= a->y1 && pt->y <= a->y2;
}

static void show_keyboard(SearchPageCtx *ctx) {
    if (!ctx || !ctx->kb || !ctx->textarea) return;
    lv_obj_clear_flag(ctx->kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_state(ctx->textarea, LV_STATE_FOCUSED);
    lv_keyboard_set_textarea(ctx->kb, ctx->textarea);
}

static void hide_keyboard(SearchPageCtx *ctx) {
    if (!ctx || !ctx->kb) return;
    lv_obj_add_flag(ctx->kb, LV_OBJ_FLAG_HIDDEN);
    if (ctx->textarea) lv_obj_clear_state(ctx->textarea, LV_STATE_FOCUSED);
    if (ctx->cand) lv_obj_add_flag(ctx->cand, LV_OBJ_FLAG_HIDDEN);
}

static void indev_press_filter(lv_event_t *e) {
    SearchPageCtx *ctx = g_active_search_ctx;
    if (!ctx || !ctx->kb || !ctx->textarea) return;

    lv_indev_t *indev = lv_event_get_target(e);
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    bool kb_visible = !lv_obj_has_flag(ctx->kb, LV_OBJ_FLAG_HIDDEN);

    /* Tap search bar → pop up keyboard */
    lv_area_t ta_area;
    lv_obj_get_coords(ctx->textarea, &ta_area);
    if (pt_in_area(&pt, &ta_area)) {
        if (!kb_visible) show_keyboard(ctx);
        return;
    }

    if (!kb_visible) return;   /* keyboard already dismissed, nothing to do */

    /* Tap keyboard area → let the keyboard handle it (bottom-left is 中/EN, not the dismiss key) */
    lv_area_t kb_area;
    lv_obj_get_coords(ctx->kb, &kb_area);
    if (pt_in_area(&pt, &kb_area)) return;

    /* Tap candidate bar (when visible) → let the IME handle it, don't dismiss */
    if (ctx->cand && !lv_obj_has_flag(ctx->cand, LV_OBJ_FLAG_HIDDEN)) {
        lv_area_t cand_area;
        lv_obj_get_coords(ctx->cand, &cand_area);
        if (pt_in_area(&pt, &cand_area)) return;
    }

    /* Anywhere else → dismiss keyboard */
    hide_keyboard(ctx);
}

/* ── Clear history ────────────────────────────────────────────────────── */

static void on_clear_history(lv_event_t *e) {
    SearchPageCtx *ctx = lv_event_get_user_data(e);
    podcast_model_clear_search_history(&g_podcast_app);
    if (ctx && ctx->history) lv_obj_clean(ctx->history);
    lv_toast_show(tr(STR_SEARCH_HISTORY_CLEARED), 1500);
}

static void ctx_cleanup_cb(lv_event_t *e) {
    SearchPageCtx *ctx = lv_event_get_user_data(e);
    /* Detach the indev filter to avoid use-after-free (matched by callback function pointer) */
    lv_indev_t *indev = lv_indev_active();
    if (indev) lv_indev_remove_event_cb_with_user_data(indev, indev_press_filter, NULL);
    g_active_search_ctx = NULL;
    if (ctx) free(ctx);
}

/* ── Keyboard Chinese/English toggle (bottom-left 中/EN key) ─────────────────
 * Replace the default lowercase keyboard's bottom-left "dismiss keyboard" key
 * with "中/EN":
 *   中 (default) = show pinyin candidates, type Chinese; EN = hide candidates, English only.
 * lv_keyboard_set_map is a global override that case toggling also reuses, so
 * the custom map stays in effect; after the rename lv_ime_pinyin no longer
 * treats it as the K9 toggle key, and the default handler no longer treats it
 * as the "dismiss" key. */
#define KB_LANG_BTN "中/EN"
#define KB_POP(w)   (LV_BUTTONMATRIX_CTRL_POPOVER | (w))

static bool s_kb_en_mode = false;   /* false=Chinese (candidates on), true=English (candidates off) */

/* Copied from LVGL's default lowercase keyboard map, with only the bottom-left LV_SYMBOL_KEYBOARD → 中/EN */
static const char *const s_kb_map_lc[] = {
    "1#", "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", LV_SYMBOL_BACKSPACE, "\n",
    "ABC", "a", "s", "d", "f", "g", "h", "j", "k", "l", LV_SYMBOL_NEW_LINE, "\n",
    "_", "-", "z", "x", "c", "v", "b", "n", "m", ".", ",", ":", "\n",
    KB_LANG_BTN, LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, ""
};
static const lv_buttonmatrix_ctrl_t s_kb_ctrl_lc[] = {
    LV_KEYBOARD_CTRL_BUTTON_FLAGS | 5, KB_POP(4), KB_POP(4), KB_POP(4), KB_POP(4), KB_POP(4), KB_POP(4), KB_POP(4), KB_POP(4), KB_POP(4), KB_POP(4), LV_BUTTONMATRIX_CTRL_CHECKED | 7,
    LV_KEYBOARD_CTRL_BUTTON_FLAGS | 6, KB_POP(3), KB_POP(3), KB_POP(3), KB_POP(3), KB_POP(3), KB_POP(3), KB_POP(3), KB_POP(3), KB_POP(3), LV_BUTTONMATRIX_CTRL_CHECKED | 7,
    LV_BUTTONMATRIX_CTRL_CHECKED | KB_POP(1), LV_BUTTONMATRIX_CTRL_CHECKED | KB_POP(1), KB_POP(1), KB_POP(1), KB_POP(1), KB_POP(1), KB_POP(1), KB_POP(1), KB_POP(1), LV_BUTTONMATRIX_CTRL_CHECKED | KB_POP(1), LV_BUTTONMATRIX_CTRL_CHECKED | KB_POP(1), LV_BUTTONMATRIX_CTRL_CHECKED | KB_POP(1),
    LV_KEYBOARD_CTRL_BUTTON_FLAGS | 4, LV_BUTTONMATRIX_CTRL_CHECKED | 2, 6, LV_BUTTONMATRIX_CTRL_CHECKED | 2, LV_KEYBOARD_CTRL_BUTTON_FLAGS | 2
};

/* Take over keyboard keys: the 中/EN key toggles mode; everything else goes to
 * the default handler; English mode suppresses the candidate bar.
 * (Replaces the default lv_keyboard_def_event_cb, so order becomes ime cb → this callback) */
static void on_kb_lang(lv_event_t *e) {
    lv_obj_t *kb  = lv_event_get_current_target(e);
    lv_obj_t *ime = lv_event_get_user_data(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(kb);
    const char *txt = (id == LV_BUTTONMATRIX_BUTTON_NONE)
                      ? NULL : lv_buttonmatrix_get_button_text(kb, id);

    if (txt && strcmp(txt, KB_LANG_BTN) == 0) {
        s_kb_en_mode = !s_kb_en_mode;
        lv_obj_t *cand = lv_ime_pinyin_get_cand_panel(ime);
        if (cand && s_kb_en_mode) lv_obj_add_flag(cand, LV_OBJ_FLAG_HIDDEN);
        return;   /* don't fall through to default handling → "中/EN" never types into the textarea */
    }

    lv_keyboard_def_event_cb(e);   /* default keyboard behavior: input/backspace/case toggle/OK etc. */

    if (s_kb_en_mode) {            /* English mode: hide candidates immediately even if the IME popped them */
        lv_obj_t *cand = lv_ime_pinyin_get_cand_panel(ime);
        if (cand) lv_obj_add_flag(cand, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *build_search_page(struct PodcastApp *app, void *user_data) {
    (void)user_data;
    Page page = lv_page_create(tr(STR_SEARCH), true, page_navigator_navigate_back, &app->view->page_nav);

    SearchPageCtx *ctx = (SearchPageCtx *)calloc(1, sizeof(SearchPageCtx));
    lv_obj_add_event_cb(page.screen, ctx_cleanup_cb, LV_EVENT_DELETE, ctx);

    /* Search bar */
    lv_obj_t *search_bar = lv_obj_create(page.container);
    lv_obj_set_size(search_bar, LV_PCT(100), 44);
    lv_obj_set_style_border_width(search_bar, 0, 0);
    lv_obj_set_style_pad_all(search_bar, 6, 0);

    lv_obj_t *ta = lv_textarea_create(search_bar);
    lv_obj_set_size(ta, LV_PCT(100), 32);
    lv_textarea_set_placeholder_text(ta, tr(STR_SEARCH_PODCASTS));
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0xCCCCCC), 0);
    lv_obj_set_style_radius(ta, 4, 0);
    lv_obj_set_style_pad_all(ta, 4, 0);
    lv_textarea_set_one_line(ta, true);
    ctx->textarea = ta;
    lv_obj_add_event_cb(ta, on_enter, LV_EVENT_READY, ctx);

    /* Candidate-panel slot — a transparent 40px spacer reserves the band right
     * below the search bar. The pinyin candidate bar floats over it, so the
     * suggestions sit above the history instead of covering it. */
    lv_obj_t *cand_slot = lv_obj_create(page.container);
    lv_obj_remove_style_all(cand_slot);
    lv_obj_set_size(cand_slot, LV_PCT(100), 40);

    /* History — one row only (no wrap): 44px = pad_top(8) + chip(28) + pad_bottom(8).
     * Extra chips scroll horizontally instead of wrapping into a second row. */
    lv_obj_t *history = lv_obj_create(page.container);
    lv_obj_set_size(history, LV_PCT(100), 44);
    lv_obj_set_flex_flow(history, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(history, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_set_style_border_width(history, 0, 0);
    lv_obj_set_style_pad_all(history, 8, 0);
    lv_obj_set_style_pad_column(history, 6, 0);
    lv_obj_set_scrollbar_mode(history, LV_SCROLLBAR_MODE_OFF);
    ctx->history = history;

    int hist_count = podcast_model_get_search_history_count(app);
    for (int i = 0; i < hist_count && i < 10; i++) {
        const char *item = podcast_model_get_search_history_item(app, i);
        if (!item) continue;

        lv_obj_t *btn = lv_button_create(history);
        lv_obj_set_width(btn, LV_SIZE_CONTENT);
        lv_obj_set_height(btn, 28);
        lv_obj_set_style_pad_hor(btn, 12, 0);
        lv_obj_set_style_pad_ver(btn, 2, 0);
        lv_obj_set_style_radius(btn, 14, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0xEEEEEE), 0);
        lv_obj_set_style_border_width(btn, 0, 0);

        lv_obj_t *label = lv_label_create(btn);
        lv_label_set_text(label, item);
        lv_obj_center(label);
        lv_obj_set_style_text_color(label, lv_color_hex(0x333333), 0);
        lv_obj_set_style_text_font(label, g_cjk_font, 0);

        lv_obj_add_event_cb(btn, on_history_clicked, LV_EVENT_CLICKED, (void *)item);
    }

    /* Bottom "clear history" button */
    lv_obj_t *clear_btn = lv_button_create(page.container);
    lv_obj_set_size(clear_btn, LV_PCT(100), 40);
    lv_obj_set_style_bg_color(clear_btn, lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_style_border_width(clear_btn, 0, 0);
    lv_obj_set_style_radius(clear_btn, 8, 0);
    lv_obj_add_event_cb(clear_btn, on_clear_history, LV_EVENT_CLICKED, ctx);

    lv_obj_t *clear_label = lv_label_create(clear_btn);
    lv_label_set_text(clear_label, tr(STR_CLEAR_SEARCH_HISTORY));
    lv_obj_center(clear_label);
    lv_obj_set_style_text_color(clear_label, lv_color_hex(0x999999), 0);
    lv_obj_set_style_text_font(clear_label, g_cjk_font, 0);

    /* Keyboard (floating, detached from the flex layout to avoid overflow).
     * Height reduced to 100px so it ends right below the content above it
     * (search 44 + candidate 40 + history 44 + clear 40 = 168, starting at
     * status 24 + header 28 = 52 → content ends at y=220). The default 50%
     * (160px) keyboard would otherwise cover the history and the clear button. */
    lv_obj_t *kb = lv_keyboard_create(page.screen);
    lv_obj_add_flag(kb, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(kb, LV_PCT(100), 100);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(kb, 0, 0);

    /* Pinyin IME: type letter pinyin → the candidate bar floats above the
     * keyboard showing Han characters, tap to commit. Candidates render with
     * the CJK font (English search skips candidates — space/enter is enough). */
    lv_obj_t *ime = lv_ime_pinyin_create(page.screen);
    if (g_cjk_font) lv_obj_set_style_text_font(ime, g_cjk_font, 0);
    lv_ime_pinyin_set_keyboard(ime, kb);
    lv_ime_pinyin_set_dict(ime, (lv_pinyin_dict_t *)g_pinyin_zh_cn_dict);   /* Simplified Chinese preferred */

    lv_keyboard_set_textarea(kb, ta);

    /* The candidate bar defaults to 5% of screen height and follows the parent
     * layout → enlarge to 40px and float below the search bar (over the reserved
     * cand_slot), above the one-row history, so pinyin suggestions never cover the
     * history (get_cand_panel must be called after set_keyboard). */
    lv_obj_t *cand = lv_ime_pinyin_get_cand_panel(ime);
    lv_obj_add_flag(cand, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(cand, LV_PCT(100), 40);
    lv_obj_align(cand, LV_ALIGN_TOP_MID, 0, LV_STATUS_BAR_HEIGHT + LV_PAGE_HEADER_HEIGHT + 44);

    /* Change the bottom-left key to "中/EN" and take over the keyboard callback (after set_keyboard, so this callback runs after ime) */
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_TEXT_LOWER, s_kb_map_lc, s_kb_ctrl_lc);
    lv_obj_remove_event_cb(kb, lv_keyboard_def_event_cb);
    lv_obj_add_event_cb(kb, on_kb_lang, LV_EVENT_VALUE_CHANGED, ime);
    s_kb_en_mode = false;   /* default to Chinese on each page entry */

    ctx->kb   = kb;
    ctx->ime  = ime;
    ctx->cand = cand;

    /* Keyboard shows immediately on page entry → activate the cursor directly (no default group needed) */
    lv_obj_add_state(ta, LV_STATE_FOCUSED);

    /* indev-level touch filter: tap the search bar to pop up the keyboard, tap outside to dismiss */
    g_active_search_ctx = ctx;
    lv_indev_t *indev = lv_indev_active();
    if (indev) lv_indev_add_event_cb(indev, indev_press_filter, LV_EVENT_PRESSED, NULL);

    return page.screen;
}

void podcast_view_search_init_registry(struct PodcastApp *app) {
    PAGE_REGISTE(app, PAGE_SEARCH, build_search_page);
}
