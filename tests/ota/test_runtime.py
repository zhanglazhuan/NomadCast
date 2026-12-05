"""Exercise actual main-thread OTA teardown hooks with asynchronous owners."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
main = (ROOT / "main/NomadCast.cpp").read_text(encoding="utf-8")
start = main.index("typedef struct {\n    bool started, storage_blocked")
end = main.index('extern "C" void app_main', start)

mock = r'''
#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "ota.h"
typedef struct { int unused; } lv_obj_t;
static lv_obj_t object;
static void *g_cjk_font;
#define LV_PCT(n) (n)
#define LV_OPA_COVER 255
#define LV_ALIGN_CENTER 0
#define LV_ANIM_OFF 0
#define STR_UPGRADING 0
#define STR_UPDATE_FAILED 1
static bool critical, shutting_down, usb_enabled, usb_busy, app_running, audio_active, tone_stopped=true;
static bool handles_idle, db_suspend_ok=true, blocked, db_suspended, uploader_paused, inhibited, busy=true;
static int percent=80, starts, restores, stops, deletes, log_shutdowns, log_inits, toasts, cancellations;
static inline bool battery_shutdown_active(void) { return shutting_down; }
static inline bool battery_is_critical(void) { return critical; }
static inline int battery_get_percent(void) { return percent; }
static inline bool usb_storage_enabled(void) { return usb_enabled; }
static inline bool usb_storage_busy(void) { return usb_busy; }
static inline bool app_manager_is_app_running(void) { return app_running; }
static inline bool audio_player_is_active(void) { return audio_active; }
static inline bool alarm_tone_is_stopped(void) { return tone_stopped; }
static inline void sleep_monitor_set_inhibited(bool on) { inhibited=on; }
static inline void sleep_monitor_wake(void) {}
static inline lv_obj_t *lv_layer_sys(void) { return &object; }
static inline lv_obj_t *lv_obj_create(lv_obj_t *p) { assert(p); return &object; }
static inline lv_obj_t *lv_label_create(lv_obj_t *p) { assert(p); return &object; }
static inline lv_obj_t *lv_bar_create(lv_obj_t *p) { assert(p); return &object; }
static inline void lv_obj_delete(lv_obj_t *p) { assert(p); ++deletes; }
static inline const char *tr(int id) { (void)id; return "text"; }
#define lv_obj_set_size(o,x,y) ((void)(o),(void)(x),(void)(y))
#define lv_obj_set_width(o,x) ((void)(o),(void)(x))
#define lv_obj_set_style_bg_opa(o,x,s) ((void)(o),(void)(x),(void)(s))
#define lv_obj_set_style_text_font(o,x,s) ((void)(o),(void)(x),(void)(s))
#define lv_label_set_recolor(o,x) ((void)(o),(void)(x))
#define lv_label_set_text(o,x) ((void)(o),(void)(x))
#define lv_obj_align(o,a,x,y) ((void)(o),(void)(a),(void)(x),(void)(y))
#define lv_bar_set_value(o,x,a) ((void)(o),(void)(x),(void)(a))
static inline void alarm_service_dismiss(void) {}
static inline void log_uploader_pause(bool p) { uploader_paused=p; }
static inline void podcast_controller_suspend_storage(void) { ++starts; }
static inline void podcast_controller_restore_storage(void) { ++restores; }
static inline void app_manager_delete(void) { ++stops; }
static inline void audio_player_stop(void) { ++stops; }
static inline bool media_db_suspend(void) { assert(!app_running && !audio_active && tone_stopped); db_suspended=true; return db_suspend_ok; }
static inline void media_db_resume(void) { assert(!blocked); db_suspended=false; }
static inline void log_system_shutdown(void) { assert(db_suspended); ++log_shutdowns; }
static inline void log_system_init(void) { assert(!blocked && !db_suspended); ++log_inits; }
static inline void lv_image_cache_drop(void *p) { assert(!p); }
static inline void lv_image_header_cache_drop(void *p) { assert(!p); }
static inline void sd_access_guard_block(bool on) { if (on) assert(log_shutdowns && db_suspended); blocked=on; }
static inline bool sd_access_guard_idle(void) { return handles_idle; }
static inline void lv_toast_show(const char *text, int ms) { assert(text && ms==3000); ++toasts; }
bool ota_is_busy(void) { return busy; }
bool ota_boot_verifying(void) { return false; }
int ota_get_progress(void) { return 70; }
void ota_cancel(void) { ++cancellations; }
'''

tests = r'''
static void reset(void) {
    memset(&s_ota_runtime_ctx, 0, sizeof(s_ota_runtime_ctx));
    critical=shutting_down=usb_enabled=usb_busy=app_running=audio_active=false;
    handles_idle=blocked=db_suspended=uploader_paused=inhibited=false;
    tone_stopped=db_suspend_ok=busy=true; percent=80;
    starts=restores=stops=deletes=log_shutdowns=log_inits=toasts=cancellations=0;
}
static void assert_rejected(void) {
    assert(ota_runtime_prepare()==OTA_PREPARE_REJECT);
    assert(!starts && !stops && !blocked && !db_suspended);
    ota_runtime_release(); assert(toasts==1 && !log_inits && !restores);
}
int main(void) {
    reset(); percent=-1; assert_rejected();
    reset(); percent=29; assert_rejected();
    reset(); usb_enabled=true; assert_rejected();
    reset(); usb_busy=true; assert_rejected();
    reset(); critical=true; assert_rejected();
    reset(); shutting_down=true; assert_rejected();
    reset(); app_running=true;
    assert(ota_runtime_prepare()==OTA_PREPARE_WAIT);
    assert(starts==1 && stops==2 && uploader_paused && inhibited && !blocked && !db_suspended);
    assert(ota_runtime_prepare()==OTA_PREPARE_WAIT); assert(starts==1 && stops==2);
    app_running=false; audio_active=true;
    assert(ota_runtime_prepare()==OTA_PREPARE_WAIT && !db_suspended);
    audio_active=false; tone_stopped=false;
    assert(ota_runtime_prepare()==OTA_PREPARE_WAIT && !db_suspended);
    tone_stopped=true;
    assert(ota_runtime_prepare()==OTA_PREPARE_WAIT);
    assert(db_suspended && blocked && log_shutdowns==1);
    assert(ota_runtime_prepare()==OTA_PREPARE_WAIT && log_shutdowns==1);
    handles_idle=true; assert(ota_runtime_prepare()==OTA_PREPARE_READY);
    ota_runtime_render(); critical=true; ota_runtime_render(); assert(cancellations==1);
    ota_runtime_release();
    assert(!blocked && !db_suspended && !uploader_paused && !inhibited);
    assert(log_inits==1 && restores==1 && deletes==1 && toasts==1);
    reset(); db_suspend_ok=false;
    assert(ota_runtime_prepare()==OTA_PREPARE_REJECT && db_suspended && !blocked);
    ota_runtime_release(); assert(!db_suspended && !uploader_paused && restores==1 && !log_inits);
    reset(); app_running=true; assert(ota_runtime_prepare()==OTA_PREPARE_WAIT);
    ota_runtime_release(); assert(app_running && !blocked && restores==1); /* owner remains alive */
    puts("OTA owner hooks: battery/USB admission, async app/audio/alarm acknowledgements, SD drain, partial failure restoration, cancellation passed");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="nomadcast-ota-runtime-") as temp:
    work = Path(temp)
    source = work / "test.c"
    source.write_text(mock + main[start:end] + tests, encoding="utf-8")
    binary = work / ("test.exe" if os.name == "nt" else "test")
    subprocess.run([shutil.which("gcc") or "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(ROOT / "system/ota"), "-I", str(ROOT / "config"),
                    str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
