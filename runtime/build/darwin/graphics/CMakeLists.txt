# SPDX-License-Identifier: Apache-2.0
set(E ${A}/external)
set(K ${E}/skia)
set(N ${A}/frameworks/minikin)
set(G ${A}/frameworks/base/libs/hwui)
set(PNG ${E}/libpng)
set(FT ${E}/freetype)
set(HB ${E}/harfbuzz_ng/src)
set(JPEG ${E}/libjpeg-turbo)
set(WEBP ${E}/webp)

# Select the plain source list from a pinned AOSP filegroup. Platform-specific
# additions are listed separately below. Fail early if upstream changes format.
function(bp_sources result root file name)
  file(READ "${root}/${file}" bp)
  string(FIND "${bp}" "name: \"${name}\"," start)
  if(start EQUAL -1)
    message(FATAL_ERROR "No ${name} in ${file}")
  endif()
  string(SUBSTRING "${bp}" ${start} -1 selection)
  string(REGEX MATCH "srcs: \\[[^]]+\\]" srcs "${selection}")
  string(REGEX MATCHALL "\"[A-Za-z0-9_./-]+\\.(c|cc|cpp)\"" files "${srcs}")
  if(NOT files)
    message(FATAL_ERROR "Missing source group ${name} in ${file}")
  endif()
  list(TRANSFORM files REPLACE "\"" "")
  list(TRANSFORM files PREPEND "${root}/")
  set(${result} ${files} PARENT_SCOPE)
endfunction()

file(GLOB png_src ${PNG}/png*.c)
list(REMOVE_ITEM png_src ${PNG}/pngtest.c)
add_library(png17 STATIC ${png_src})
target_include_directories(png17 PUBLIC ${PNG})
target_compile_definitions(png17 PRIVATE PNG_ARM_NEON_OPT=0)
target_link_libraries(png17 PUBLIC z)

bp_sources(jpeg_src ${JPEG} Android.bp libjpeg-defaults)
add_library(jpeg17 STATIC ${jpeg_src} ${JPEG}/jsimd_none.c)
target_include_directories(jpeg17 PUBLIC ${JPEG})

file(GLOB webp_src ${WEBP}/src/dec/*.c ${WEBP}/src/dsp/*.c ${WEBP}/src/enc/*.c
  ${WEBP}/src/utils/*.c ${WEBP}/src/demux/*.c ${WEBP}/src/mux/*.c ${WEBP}/sharpyuv/*.c)
add_library(webp17 STATIC ${webp_src})
target_include_directories(webp17 PUBLIC ${WEBP} ${WEBP}/src)
target_compile_definitions(webp17 PRIVATE WEBP_USE_THREAD WEBP_SWAP_16BIT_CSP=1)

add_library(wuffs17 STATIC wuffs.c)
target_include_directories(wuffs17 PUBLIC ${E}/wuffs-mirror-release-c/release/c)

bp_sources(ft_src ${FT} Android.bp libft2_defaults)
add_library(ft17 STATIC ${ft_src} ${FT}/src/pfr/pfr.c ${FT}/src/type42/type42.c
  ${FT}/src/winfonts/winfnt.c ${FT}/src/pcf/pcf.c ${FT}/src/bdf/bdf.c)
target_compile_definitions(ft17 PRIVATE FT2_BUILD_LIBRARY DARWIN_NO_CARBON
  FT_CONFIG_OPTION_USE_PNG FT_CONFIG_OPTION_USE_ZLIB FT_CONFIG_OPTION_SYSTEM_ZLIB)
target_include_directories(ft17 PUBLIC ${FT}/include)
target_link_libraries(ft17 PRIVATE png17)

bp_sources(skia_src ${K} Android.gen.bp libskia_srcs)
list(FILTER skia_src EXCLUDE REGEX "/(rust|pdf|svg|tools)/|[Ff]ontations|PngRust")
bp_sources(ganesh_src ${K} Artlet.bp libskia_artlet_ganesh_gl_srcs)
add_library(skia17 STATIC ${skia_src} ${ganesh_src} ${K}/tools/SkSharingProc.cpp
  ${K}/src/ports/SkLog_stdio.cpp ${K}/src/ports/SkOSFile_posix.cpp)
target_compile_definitions(skia17 PUBLIC SK_BUILD_FOR_UNIX SK_USER_CONFIG_HEADER="skia_darwin.h"
  SK_GANESH SK_GL SK_DISABLE_LEGACY_GL_MAKE_NATIVE_INTERFACE
  PRIVATE SKIA_IMPLEMENTATION=1)
target_include_directories(skia17 PUBLIC include ${K} ${K}/modules/skcms ${K}/client_utils/android
  ${K}/include/android ${K}/include/codec ${K}/include/config ${K}/include/core ${K}/include/docs
  ${K}/include/effects ${K}/include/encode ${K}/include/gpu ${K}/include/pathops ${K}/include/ports
  ${K}/include/utils ${K}/include/svg)
target_link_libraries(skia17 PRIVATE ft17 jpeg17 png17 wuffs17 webp17 coreexpat)
target_compile_options(skia17 PRIVATE -fvisibility=hidden -Wno-deprecated-declarations)

add_library(hb17 STATIC ${HB}/harfbuzz.cc)
target_include_directories(hb17 PUBLIC ${HB})
target_compile_definitions(hb17 PRIVATE HAVE_PTHREAD HAVE_MMAP HAVE_UNISTD_H HAVE_SYS_MMAN_H)

bp_sources(minikin_src ${N}/libs/minikin Android.bp libminikin)
add_library(minikin17 STATIC ${minikin_src} ${A}/../gen/com_android_text_flags.cc)
target_include_directories(minikin17 PUBLIC ${N}/include)
target_link_libraries(minikin17 PUBLIC hb17 icui18n icuuc log17)

include(Hwui.cmake)
