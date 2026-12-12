/**
 * @file view_login.c
 * @brief Login page — Name / Password / Confirm Password / agreement checkbox / Login button
 *
 * Keyboard behavior:
 *   - Tap an input box → pop up the keyboard
 *   - Tap outside the input boxes → the box loses focus → hide the keyboard
 *   - Tap the keyboard's bottom-left mode key → switch keyboard mode
 *   - Tap another input box → keyboard switches to that box
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "view_login.h"
#include "../view.h"
#include "../app.h"
#include "../controller.h"
#include "lv_page.h"
#include "lv_toast.h"
#include "lang.h"

extern PodcastApp g_podcast_app;

/* ── Form context ──────────────────────────────────────────────────────── */

typedef struct {
    lv_obj_t* name_input;
    lv_obj_t* pwd_input;
    lv_obj_t* cpwd_input;
    lv_obj_t* cpwd_label;      /* "Confirm Password" label (hidden in LOGIN mode) */
    lv_obj_t* agree_cb;
    lv_obj_t* kb;
    login_mode_t mode;         /* LOGIN or REGISTER */
} LoginFormCtx;

/* Global context — the indev filter needs access */
static LoginFormCtx *g_active_login_ctx = NULL;

/* ── Keyboard show/hide ────────────────────────────────────────────────── */

static void hide_keyboard(LoginFormCtx *ctx) {
    if (!ctx || !ctx->kb) return;
    lv_obj_add_flag(ctx->kb, LV_OBJ_FLAG_HIDDEN);
}

static void attach_keyboard(LoginFormCtx *ctx, lv_obj_t *ta, lv_obj_t *cont) {
    if (!ctx || !ctx->kb || !ta) return;
    lv_obj_clear_flag(ctx->kb, LV_OBJ_FLAG_HIDDEN);
    lv_keyboard_set_textarea(ctx->kb, ta);
}

/* ── indev touch filter — hides the keyboard, doesn't handle show (show is handled by focus) ── */

static void indev_press_filter(lv_event_t *e) {
    LoginFormCtx *ctx = g_active_login_ctx;
    if (!ctx || !ctx->kb || !lv_obj_is_valid(ctx->kb)) return;
    if (lv_obj_has_flag(ctx->kb, LV_OBJ_FLAG_HIDDEN)) return;

    lv_point_t pt;
    lv_indev_get_point(lv_event_get_target(e), &pt);

    /* Tap inside the keyboard area → check bottom-left and bottom-right */
    lv_area_t kb_area;
    lv_obj_get_coords(ctx->kb, &kb_area);
    if (pt.x >= kb_area.x1 && pt.x <= kb_area.x2 &&
        pt.y >= kb_area.y1 && pt.y <= kb_area.y2) {
        int kb_w = kb_area.x2 - kb_area.x1;
        int kb_h = kb_area.y2 - kb_area.y1;

        /* Bottom-left — hide keyboard */
        if (pt.x < kb_area.x1 + kb_w / 4 && pt.y > kb_area.y2 - kb_h / 4) {
            hide_keyboard(ctx);
        }
        /* Bottom-right ✓ — handled by LV_EVENT_READY, not repeated here */
        return;
    }

    /* Tap on a textarea — handled by the focus event, don't interfere here */
    lv_obj_t *tas[3] = { ctx->name_input, ctx->pwd_input, ctx->cpwd_input };
    for (int i = 0; i < 3; i++) {
        lv_area_t ta_area;
        lv_obj_get_coords(tas[i], &ta_area);
        if (pt.x >= ta_area.x1 && pt.x <= ta_area.x2 &&
            pt.y >= ta_area.y1 && pt.y <= ta_area.y2) return;
    }

    /* Tap anywhere else → hide keyboard */
    hide_keyboard(ctx);
}

/* ── Textarea events ───────────────────────────────────────────────────── */

static void on_ta_focused(lv_event_t *e) {
    LoginFormCtx *ctx = lv_event_get_user_data(e);
    lv_obj_t *ta = lv_event_get_target(e);
    attach_keyboard(ctx, ta, lv_obj_get_parent(ta));
}

static void on_ta_defocused(lv_event_t *e) {
    LoginFormCtx *ctx = lv_event_get_user_data(e);
    if (!ctx || !ctx->kb) return;
    lv_obj_add_flag(ctx->kb, LV_OBJ_FLAG_HIDDEN);
}

/* ── Keyboard OK key → advance to the next input box ───────────────────── */

static void on_ta_ready(lv_event_t *e) {
    LoginFormCtx *ctx = lv_event_get_user_data(e);
    lv_obj_t *ta = lv_event_get_target(e);
    lv_obj_t *next = NULL;
    if (ta == ctx->name_input) {
        next = ctx->pwd_input;
    } else if (ta == ctx->pwd_input && ctx->mode == LOGIN_MODE_REGISTER) {
        next = ctx->cpwd_input;
    }
    if (next) {
        lv_obj_clear_state(ta,   LV_STATE_FOCUSED);
        lv_obj_add_state(next,    LV_STATE_FOCUSED);
        attach_keyboard(ctx, next, lv_obj_get_parent(next));
    }
}

/* ── Login button ──────────────────────────────────────────────────────── */

static void on_login_btn_clicked(lv_event_t* e) {
    LoginFormCtx* ctx = lv_event_get_user_data(e);

    const char* name    = lv_textarea_get_text(ctx->name_input);
    const char* pwd     = lv_textarea_get_text(ctx->pwd_input);
    /* In LOGIN mode, confirm password is the same as password (no check) */
    const char* confirm = (ctx->mode == LOGIN_MODE_REGISTER)
                          ? lv_textarea_get_text(ctx->cpwd_input) : pwd;
    bool agreed = lv_obj_has_state(ctx->agree_cb, LV_STATE_CHECKED);

    const char* err_msg = NULL;
    bool ok = podcast_controller_login(&g_podcast_app,
                                      name, pwd, confirm, ctx->mode == LOGIN_MODE_REGISTER, agreed,
                                      &err_msg);
    if (ok) {
        printf("[INF] %s succeeded\n",
               ctx->mode == LOGIN_MODE_REGISTER ? "Register" : "Login");
        fflush(stdout);
        page_navigator_navigate_pop(&g_podcast_app.view->page_nav, &g_podcast_app);
    } else {
        lv_toast_show(err_msg, 2000);
        printf("[WARN] %s failed: %s\n",
               ctx->mode == LOGIN_MODE_REGISTER ? "Register" : "Login", err_msg);
        fflush(stdout);
    }
}

/* ── Page teardown ─────────────────────────────────────────────────────── */

static void ctx_cleanup(lv_event_t *e) {
    LoginFormCtx *ctx = lv_event_get_user_data(e);
    /* Detach indev filter to prevent use-after-free.
     * remove by matching the callback function pointer (only one was added). */
    lv_indev_t *indev = lv_indev_active();
    if (indev) lv_indev_remove_event_cb_with_user_data(indev, indev_press_filter, NULL);
    g_active_login_ctx = NULL;
    if (ctx) free(ctx);
}

/* ── Single-line input box ─────────────────────────────────────────────── */

static lv_obj_t* create_text_input(lv_obj_t* parent, const char* placeholder,
                                   bool is_password, LoginFormCtx* ctx) {
    lv_obj_t* ta = lv_textarea_create(parent);
    lv_obj_set_size(ta, LV_PCT(100), 40);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_placeholder_text(ta, placeholder);
    lv_obj_set_style_bg_color(ta, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_radius(ta, 4, 0);
    lv_obj_set_style_pad_all(ta, 8, 0);
    lv_obj_set_style_text_font(ta, g_cjk_font, 0);

    if (is_password) {
        lv_textarea_set_password_mode(ta, true);
        lv_textarea_set_password_bullet(ta, "*");
    }

    lv_obj_add_event_cb(ta, on_ta_focused,  LV_EVENT_FOCUSED,   ctx);
    lv_obj_add_event_cb(ta, on_ta_defocused, LV_EVENT_DEFOCUSED, ctx);
    lv_obj_add_event_cb(ta, on_ta_ready,     LV_EVENT_READY,     ctx);
    return ta;
}

/* ── Page build ────────────────────────────────────────────────────────── */

static lv_obj_t* build_login_page(struct PodcastApp* app, void* user_data) {
    login_mode_t mode = (login_mode_t)(uintptr_t)user_data;
    bool is_register = (mode == LOGIN_MODE_REGISTER);

    Page page = lv_page_create(is_register ? tr(STR_REGISTER) : tr(STR_LOGIN),
                               true, page_navigator_navigate_back,
                               &app->view->page_nav);

    lv_obj_set_style_bg_color(page.container, lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_style_pad_all(page.container, 12, 0);
    lv_obj_set_style_pad_row(page.container, 6, 0);
    /* Register mode has more fields and overflows the viewport, so allow vertical scrolling; otherwise the bottom Login button is clipped */
    lv_obj_set_scroll_dir(page.container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(page.container, LV_SCROLLBAR_MODE_AUTO);

    LoginFormCtx* ctx = malloc(sizeof(LoginFormCtx));
    memset(ctx, 0, sizeof(LoginFormCtx));
    ctx->mode = mode;
    lv_obj_add_event_cb(page.screen, ctx_cleanup, LV_EVENT_DELETE, ctx);

    /* Name */
    lv_obj_t* nl = lv_label_create(page.container);
    lv_label_set_text(nl, tr(STR_NAME));
    lv_obj_set_style_text_font(nl, g_cjk_font, 0);
    lv_obj_set_style_text_color(nl, lv_color_hex(0x333333), 0);
    ctx->name_input = create_text_input(page.container, tr(STR_ENTER_YOUR_NAME), false, ctx);

    /* Password */
    lv_obj_t* pl = lv_label_create(page.container);
    lv_label_set_text(pl, tr(STR_PASSWORD));
    lv_obj_set_style_text_font(pl, g_cjk_font, 0);
    lv_obj_set_style_text_color(pl, lv_color_hex(0x333333), 0);
    ctx->pwd_input = create_text_input(page.container, tr(STR_ENTER_PASSWORD), true, ctx);

    /* Confirm Password — visible only in REGISTER mode */
    lv_obj_t* cpl = lv_label_create(page.container);
    lv_label_set_text(cpl, tr(STR_CONFIRM_PASSWORD));
    lv_obj_set_style_text_font(cpl, g_cjk_font, 0);
    lv_obj_set_style_text_color(cpl, lv_color_hex(0x333333), 0);
    ctx->cpwd_label = cpl;
    ctx->cpwd_input = create_text_input(page.container, tr(STR_REENTER_PASSWORD), true, ctx);
    if (!is_register) {
        lv_obj_add_flag(cpl,               LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ctx->cpwd_input,   LV_OBJ_FLAG_HIDDEN);
    }

    /* Agreement checkbox */
    ctx->agree_cb = lv_checkbox_create(page.container);
    lv_checkbox_set_text(ctx->agree_cb, tr(STR_AGREE_TERMS));
    lv_obj_set_style_pad_all(ctx->agree_cb, 0, 0);

    /* Login button */
    lv_obj_t* login_btn = lv_button_create(page.container);
    lv_obj_set_size(login_btn, LV_PCT(100), 48);
    lv_obj_set_style_bg_color(login_btn, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(login_btn, 0, 0);
    lv_obj_set_style_radius(login_btn, 8, 0);
    lv_obj_add_event_cb(login_btn, on_login_btn_clicked, LV_EVENT_CLICKED, ctx);

    lv_obj_t* login_label = lv_label_create(login_btn);
    lv_label_set_text(login_label, tr(STR_LOGIN));
    lv_obj_center(login_label);
    lv_obj_set_style_text_color(login_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(login_label, g_cjk_font, 0);

    /* Keyboard (floating, initially hidden, shared by the three input boxes) */
    lv_obj_t* kb = lv_keyboard_create(page.screen);
    lv_obj_add_flag(kb, LV_OBJ_FLAG_FLOATING);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(kb, LV_OBJ_FLAG_HIDDEN);
    ctx->kb = kb;

    /* indev-level touch filter:
     *   - Tap keyboard bottom-left → hide keyboard
     *   - Tap keyboard bottom-right → advance to the next input box
     *   - Tap outside the keyboard/input boxes → hide keyboard
     * Does not handle show (show is handled by LV_EVENT_FOCUSED) to avoid
     * interfering with keyboard key presses. */
    g_active_login_ctx = ctx;
    lv_indev_t* indev = lv_indev_active();
    if (indev) lv_indev_add_event_cb(indev, indev_press_filter, LV_EVENT_PRESSED, NULL);

    printf("[INF] Login page built\n"); fflush(stdout);
    return page.screen;
}

void podcast_view_login_init_registry(struct PodcastApp* app) {
    PAGE_REGISTE(app, PAGE_LOGIN, build_login_page);
}
