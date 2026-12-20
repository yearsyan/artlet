# Only build file/packet decoders. No sound device, URL or TLS backends.
include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set(license_dir "${CMAKE_BINARY_DIR}/audio-licenses")
file(MAKE_DIRECTORY "${license_dir}")

function(artlet_audio_source name repo ref hash license)
    # Keep dependencies local to this directory and allow offline SOURCE_DIR overrides.
    FetchContent_Declare(artlet_${name}
        URL "https://codeload.github.com/${repo}/tar.gz/${ref}"
        URL_HASH "SHA256=${hash}"
        SOURCE_SUBDIR artlet-sources-only)
    FetchContent_MakeAvailable(artlet_${name})
    set(root "${artlet_${name}_SOURCE_DIR}")
    configure_file("${root}/${license}" "${license_dir}/${name}.txt" COPYONLY)
    set(${name} "${root}" PARENT_SCOPE)
endfunction()

artlet_audio_source(miniaudio mackron/miniaudio 0.11.24
    3fdeb62a9387a3164e901475c663f5ab5c8318de268fd2c64af937c6a65980bd LICENSE)
artlet_audio_source(opus xiph/opus v1.5.2
    9480e329e989f70d69886ded470c7f8cfe6c0667cc4196d4837ac9e668fb7404 COPYING)
artlet_audio_source(opusfile xiph/opusfile v0.12
    a20a1dff1cdf0719d1e995112915e9966debf1470ee26bb31b2f510ccf00ef40 COPYING)
artlet_audio_source(ogg xiph/ogg v1.3.6
    95b643da661155d79db9de2fca55daed3a8d491039829def246aacb3d9201c81 COPYING)
artlet_audio_source(vorbis xiph/vorbis v1.3.7
    270c76933d0934e42c5ee0a54a36280e2d87af1de3cc3e584806357e237afd13 COPYING)
artlet_audio_source(nestegg mozilla/nestegg 767aab25013acefbdcc6d68a2a7a2c9081303e3f
    bd597e86e5a7c00171aa56d914501e3f597ea46dbc7d432324e97da94a8a4b5e LICENSE)

set(OPUS_PACKAGE_VERSION "1.5.2")
set(OPUS_BUILD_TESTING OFF)
set(OPUS_BUILD_PROGRAMS OFF)
set(OPUS_BUILD_SHARED_LIBRARY OFF)
add_subdirectory("${opus}" opus-build EXCLUDE_FROM_ALL)
set(INCLUDE_INTTYPES_H 1)
set(INCLUDE_STDINT_H 1)
set(INCLUDE_SYS_TYPES_H 1)
foreach(bits 16 32 64)
    set(SIZE${bits} int${bits}_t)
    set(USIZE${bits} uint${bits}_t)
endforeach()
configure_file("${ogg}/include/ogg/config_types.h.in" ogg/config_types.h @ONLY)

add_library(artlet_audio_codecs STATIC
    codecs.c "${nestegg}/src/nestegg.c"
    "${ogg}/src/bitwise.c" "${ogg}/src/framing.c"
    "${opusfile}/src/info.c" "${opusfile}/src/internal.c" "${opusfile}/src/opusfile.c"
    "${opusfile}/src/stream.c")
foreach(file mdct smallft block envelope window lsp lpc analysis synthesis psy
             info floor1 floor0 res0 mapping0 registry codebook sharedbook lookup bitrate vorbisfile)
    target_sources(artlet_audio_codecs PRIVATE "${vorbis}/lib/${file}.c")
endforeach()
target_include_directories(artlet_audio_codecs PRIVATE "${vorbis}/lib")
target_include_directories(artlet_audio_codecs SYSTEM PUBLIC
    "${miniaudio}" "${nestegg}/include" "${CMAKE_CURRENT_BINARY_DIR}"
    "${ogg}/include" "${vorbis}/include" "${opusfile}/include" "${opus}/include")
target_compile_definitions(artlet_audio_codecs PUBLIC MA_NO_DEVICE_IO MA_NO_ENGINE
    MA_NO_THREADING MA_NO_RESOURCE_MANAGER MA_NO_NODE_GRAPH MA_NO_ENCODING MA_NO_GENERATION)
target_link_libraries(artlet_audio_codecs PUBLIC opus)
if(APPLE)
    # Both Opus libraries mark their API visible even in static builds.
    target_link_options(artlet_audio_codecs INTERFACE
        "LINKER:-unexported_symbol,_op_*" "LINKER:-unexported_symbol,_opus_*")
    target_compile_definitions(artlet_audio_codecs PUBLIC MA_NO_DECODING)
    target_link_libraries(artlet_audio_codecs PUBLIC "-framework AudioToolbox" "-framework CoreFoundation")
else()
    artlet_audio_source(xaac ittiam-systems/libxaac 2fbadd57bca46693b7a077bcf1513131106d960c
        9154b93812a11ea9352c609077fc0c276914dd1fbaf0173f0d859529763f8844 LICENSE)
    artlet_audio_source(minimp4 lieff/minimp4 06f20cb7a5bb6efd3899eb7e1ff920782cb98392
        0e56f4de5d7a9c279c2ea5cc260d438171466b656fff5bf8ac023507a0bbecc1 LICENSE)
    configure_file("${xaac}/NOTICE" "${license_dir}/xaac-NOTICE.txt" COPYONLY)
    set(XAAC_ROOT "${xaac}")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        set(CMAKE_SYSTEM_PROCESSOR aarch64)
        enable_language(ASM)
        set(xaac_arch ARMV8)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        set(xaac_arch _X86_ X86_64 _X86_64_)
    else()
        message(FATAL_ERROR "Unsupported libxaac architecture. Configure with -DARTLET_AUDIO_DECODING=OFF.")
    endif()
    include("${xaac}/common/common.cmake")
    include("${xaac}/decoder/libxaacdec.cmake")
    target_compile_definitions(libxaacdec PRIVATE ${xaac_arch} LOUDNESS_LEVELING_SUPPORT)
    target_compile_options(libxaacdec PRIVATE -fwrapv)
    target_include_directories(artlet_audio_codecs SYSTEM PUBLIC "${xaac}/common" "${xaac}/decoder" "${minimp4}")
    target_link_libraries(artlet_audio_codecs PUBLIC libxaacdec)
    target_link_options(artlet_audio_codecs INTERFACE
        "LINKER:--exclude-libs,libartlet_audio_codecs.a:libopus.a:liblibxaacdec.a")
endif()
