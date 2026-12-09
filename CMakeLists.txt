cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(LIBLCEVC_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dec_lcevc.c
        ${CMAKE_CURRENT_SOURCE_DIR}/lcevc_decode.c
        ${CMAKE_CURRENT_SOURCE_DIR}/lcevc_stubs.cpp
)

# liblcevc_dec_*.a: V-Nova's LCEVCdec built with LCEVCdec.patch
# (third_parties/build_thirdparties.sh) - no threads, no SIMD, the C API and
# CPU pipeline as static libraries. libavcodec.a / libavutil.a: an ffmpeg
# subset with the H.264 and HEVC decoders only, for the base layer.
# Order matters: each library before the ones it uses.
SET(LIBLCEVC_LIBS
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_api.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_api_utility.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_pipeline_cpu.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_pipeline.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_pixel_processing.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_enhancement.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_extract.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liblcevc_dec_common.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/libavcodec.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/libavutil.a
)

SET(LIBLCEVC_INC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_filter(liblcevc
        "${LIBLCEVC_SRC}"
        "${LIBLCEVC_LIBS}"
        []
        ""
        "${LIBLCEVC_INC}"
        ""
        "1")
