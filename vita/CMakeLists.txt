cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(NOT DEFINED ENV{VITASDK})
        message(FATAL_ERROR "Set VITASDK to your SDK installation")
    endif()
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
endif()
project(LumenCam C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

add_executable(lumen src/main.c src/ui.c src/settings.c src/gallery.c src/camera.c src/util.c
    src/image.c src/enhance.c src/merge.c src/pano.c src/cloud.c src/worker.c)
target_compile_options(lumen PRIVATE -O2 -Wall -Wextra)
target_compile_options(lumen PRIVATE -fno-pic -fno-pie)
target_link_options(lumen PRIVATE -no-pie)

# libcurl (vdpm "curl") is built against OpenSSL 1.1.1, so it carries its own TLS instead of
# Sony's 2014 stack. Ask pkg-config for its exact static dependency list; fall back to a known set.
execute_process(
    COMMAND "$ENV{VITASDK}/bin/arm-vita-eabi-pkg-config" --dont-define-prefix --static --libs libcurl
    OUTPUT_VARIABLE CURL_LIBS OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE CURL_PC_RESULT ERROR_QUIET)
if(CURL_PC_RESULT EQUAL 0 AND CURL_LIBS)
    separate_arguments(CURL_LIBS UNIX_COMMAND "${CURL_LIBS}")
else()
    set(CURL_LIBS curl ssl crypto zstd z pthread)
endif()

target_link_libraries(lumen PRIVATE
    -Wl,--start-group
    vita2d jpeg webp png jansson freetype ${CURL_LIBS} z m
    SceCamera_stub SceCtrl_stub SceTouch_stub SceRtc_stub SceDisplay_stub
    SceGxm_stub ScePgf_stub ScePvf_stub SceCommonDialog_stub SceIme_stub SceSysmodule_stub
    SceNet_stub SceNetCtl_stub SceProcessmgr_stub SceKernelThreadMgr_stub SceIofilemgr_stub
    SceAppMgr_stub
    -Wl,--end-group)

vita_create_self(eboot.bin lumen)
# The CA bundle ships inside the VPK so HTTPS works with no setup (app0:resources/cacert.pem).
vita_create_vpk(LumenCam.vpk LUMENCAM1 eboot.bin
    VERSION "01.00" NAME "Lumen Cam"
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/assets/cacert.pem" resources/cacert.pem)
