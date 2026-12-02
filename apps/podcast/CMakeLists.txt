# Full podcast component — all subpages, MVC layers
idf_component_register(
    SRCS
        "app.c"
        "model.c"
        "controller.c"
        "view.c"
        "backend.c"
        "http_esp.c"
        "cache.c"
        "local_cache.c"
        "task_store.c"
        "mp4_remux.c"
        "subpages/view_channel.c"
        "subpages/view_download_task.c"
        "subpages/view_local.c"
        "subpages/view_login.c"
        "subpages/view_network.c"
        "subpages/view_player.c"
        "subpages/view_profile.c"
        "subpages/view_recently_played.c"
        "subpages/view_search.c"
        "subpages/view_search_results.c"
        "subpages/view_settings.c"
        "subpages/view_tab_bar.c"
        "lv_channel_card.c"
    INCLUDE_DIRS "."
    REQUIRES wifi lvgl app_manager launcher uilv flash_store events lang esp_http_client mbedtls audio_player fatfs sleep_monitor esp_wifi json
)
