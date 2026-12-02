# JPEGDEC 1.8.5 by Larry Bank (bitbank2), Apache-2.0 (see LICENSE). Copied from the Arduino library so the ESP-IDF build uses
# the same decoder we tuned on the StopWatch (ESP32-S3 SIMD colour conversion via esp-dsp; handles any frame size).
idf_component_register(SRCS "JPEGDEC.cpp" "s3_simd_420.S" "s3_simd_444.S" "s3_simd_dequant.S"
                       INCLUDE_DIRS "."
                       REQUIRES espressif__esp-dsp)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -Wno-unused-function -Wno-maybe-uninitialized
                       -Wno-implicit-fallthrough -Wno-unused-but-set-variable)
