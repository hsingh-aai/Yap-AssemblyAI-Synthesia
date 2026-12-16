# Keenan's faces: main/faces/*.jpg become C arrays (see faces/faces.cmake). Not during ESP-IDF's early expansion
# pass, which only collects requirements.
set(YAP_FACES_SRC "")
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include(${CMAKE_CURRENT_LIST_DIR}/faces/faces.cmake)
    set(YAP_FACES_SRC ${CMAKE_CURRENT_BINARY_DIR}/yap_faces.c)
    yap_faces_source(${YAP_FACES_SRC})
endif()

idf_component_register(SRCS "main.c" "example.c" "board.c" "media.c" "video.cpp"
                            "app.c" "input.c" "ui.cpp" "mode_avatar.c" "mode_info.c"
                            "audio.c" "mode_blurt.c" "wifi.c" "wifi_known.c" "keyboard.cpp" "mode_wifi.cpp" "stt.c" "llm.c" "mode_notes.c" "notes_sync.c"
                            "face.c" "keenan_fonts.c" ${YAP_FACES_SRC}
                       INCLUDE_DIRS "."
                       REQUIRES livekit__livekit espressif__esp_codec_dev espressif__es8311 espressif__esp_capture
                                tempotian__av_render espressif__esp_audio_codec espressif__esp_audio_effects
                                esp_driver_i2c esp_driver_i2s esp_driver_gpio
                                esp_wifi esp_netif esp_event nvs_flash esp_timer lwip esp_lcd m5stack__m5gfx jpegdec
                                espressif__esp_websocket_client esp_http_client json mbedtls)
