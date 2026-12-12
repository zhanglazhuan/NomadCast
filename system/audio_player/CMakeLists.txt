idf_component_register(
    SRCS "audio_player.c"
         "aac_adts_decoder.c"
         "http_source.c"
         "m4a_stream.c"
         "play_history.c"
         "stream_decoder.c"
    INCLUDE_DIRS "."
                "../../vendor/esp-adf/components/audio_board/include"
    REQUIRES esp_extractor esp_audio_codec esp_http_client media_db audio_pipeline audio_stream esp-adf-libs mbedtls es8156 events flash_store driver
    PRIV_REQUIRES esp_timer
)
