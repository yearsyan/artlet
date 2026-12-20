cmake_minimum_required(VERSION 3.24)
project(artlet_darwin_art LANGUAGES C CXX OBJCXX ASM)
if(NOT APPLE OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
  message(FATAL_ERROR "Build on Apple Silicon with native Xcode clang")
endif()
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Private run tree. No dependency on the absolute build directory.
set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
set(CMAKE_INSTALL_RPATH "@loader_path")
set(CMAKE_CXX_FLAGS_RELEASE "-O1 -DNDEBUG")
set(A ${CMAKE_SOURCE_DIR}/aosp)
include_directories(SYSTEM gen)
include_directories(${A}/system/core/libutils/binder/include ${A}/external/tinyxml2 ${A}/art ${A}/art/runtime ${A}/art/libartbase ${A}/art/libdexfile
 ${A}/art/libdexfile/external/include ${A}/art/libprofile ${A}/art/libelffile
 ${A}/art/libartpalette/include ${A}/art/libnativebridge/include ${A}/art/libnativeloader/include
 ${A}/art/sigchainlib ${A}/art/cmdline ${A}/art/tools/cpp-define-generator
 ${A}/libnativehelper/include_jni ${A}/libnativehelper/header_only_include ${A}/libnativehelper/include
 ${A}/libnativehelper/include_platform_header_only ${A}/system/libbase/include ${A}/system/logging/liblog/include
 ${A}/system/libziparchive/include ${A}/system/core/libcutils/include ${A}/system/core/libutils/include
 ${A}/system/core/libsystem/include ${A}/external/fmtlib/include ${A}/external/lz4/lib
 ${A}/external/cpu_features/include ${A}/external/googletest/googletest/include
 ${A}/system/libziparchive/incfs_support/include ${A}/system/unwinding/libunwindstack/include
 ${A}/external/dlmalloc ${A}/art/odrefresh/include)
add_compile_definitions(USE_D8_DESUGAR=1 ART_STATIC_LIBARTBASE=1 ART_PAGE_SIZE_AGNOSTIC=1 ART_DEFAULT_GC_TYPE_IS_SS=1
 ART_STACK_OVERFLOW_GAP_arm=16384 ART_STACK_OVERFLOW_GAP_arm64=16384 ART_STACK_OVERFLOW_GAP_riscv64=16384
 ART_STACK_OVERFLOW_GAP_x86=16384 ART_STACK_OVERFLOW_GAP_x86_64=20480 ART_FRAME_SIZE_LIMIT=1736
 ART_BASE_ADDRESS=0x70000000 ART_BASE_ADDRESS_MIN_DELTA=-0x1000000 ART_BASE_ADDRESS_MAX_DELTA=0x1000000
 ART_DEFAULT_COMPACT_DEX_LEVEL=none)
add_link_options(-Wl,-dead_strip)
function(component name dir)
  set(sources ${ARGN})
  list(TRANSFORM sources PREPEND "${A}/${dir}/")
  if(name STREQUAL "helper17")
    add_library(${name} SHARED ${sources})
    set_target_properties(helper17 PROPERTIES OUTPUT_NAME nativehelper)
  else()
    add_library(${name} STATIC ${sources})
  endif()
endfunction()
component(log17 system/logging/liblog log_event_list.cpp log_event_write.cpp logger_name.cpp logger_read.cpp logger_write.cpp logprint.cpp properties.cpp event_tag_map.cpp)
target_compile_definitions(log17 PRIVATE LIBLOG_LOG_TAG=1006 SNET_EVENT_LOG_TAG=1397638484 ANDROID_DEBUGGABLE=0)
component(fmt17 external/fmtlib src/format.cc src/os.cc)
component(base17 system/libbase chrono_utils.cpp cmsg.cpp file.cpp hex.cpp logging.cpp mapped_file.cpp
 parsebool.cpp parsenetaddress.cpp posix_strerror_r.cpp process.cpp properties.cpp result.cpp
 stringprintf.cpp strings.cpp threads.cpp errors_unix.cpp)
target_link_libraries(base17 PUBLIC log17 fmt17)
component(zip17 system/libziparchive zip_archive.cc zip_archive_stream_entry.cc zip_cd_entry_map.cc zip_error.cpp zip_writer.cc)
target_compile_definitions(zip17 PRIVATE ZLIB_CONST INCFS_SUPPORT_DISABLED=1)
target_link_libraries(zip17 PUBLIC base17 z)
file(GLOB_RECURSE GENBASE gen/libartbase/*.cc)
file(GLOB_RECURSE GENDEX gen/libdexfile/*.cc)
component(artbase17 art/libartbase arch/instruction_set.cc base/allocator.cc base/arena_allocator.cc
 base/arena_bit_vector.cc base/bit_vector.cc base/compiler_filter.cc base/file_magic.cc base/file_utils.cc
 base/flags.cc base/hex_dump.cc base/logging.cc base/calloc_arena_pool.cc base/membarrier.cc base/memfd.cc
 base/memory_region.cc base/mem_map.cc base/metrics/metrics_common.cc base/os_linux.cc base/pointer_size.cc
 base/runtime_debug.cc base/scoped_arena_allocator.cc base/scoped_flock.cc base/socket_peer_is_trusted.cc
 base/time_utils.cc base/unix_file/fd_file.cc base/unix_file/random_access_file_utils.cc base/utils.cc
 base/zip_archive.cc base/globals_unix.cc base/mem_map_unix.cc)
target_sources(artbase17 PRIVATE ${GENBASE})
component(xml17 external/tinyxml2 tinyxml2.cpp)
target_link_libraries(artbase17 PUBLIC zip17 xml17)
component(dex17 art/libdexfile dex/art_dex_file_loader.cc dex/descriptors_names.cc dex/dex_file.cc dex/dex_file_exception_helpers.cc
 dex/dex_file_loader.cc dex/dex_file_tracking_registrar.cc dex/dex_file_verifier.cc dex/dex_instruction.cc
 dex/modifiers.cc dex/primitive.cc dex/signature.cc dex/standard_dex_file.cc dex/type_lookup_table.cc dex/utf.cc
 external/dex_file_ext.cc)
target_sources(dex17 PRIVATE ${GENDEX})
target_link_libraries(dex17 PUBLIC artbase17)
add_executable(dexcheck dexcheck.cc)
target_link_libraries(dexcheck PRIVATE dex17)
target_sources(artbase17 PRIVATE ${A}/art/libartpalette/system/palette_fake.cc)
target_compile_definitions(artbase17 PUBLIC ART_HEAP_BASE_RELATIVE=1)
add_executable(heapcheck heapcheck.cc)
target_link_libraries(heapcheck PRIVATE artbase17)
add_executable(rootscheck rootscheck.cc)
target_link_libraries(rootscheck PRIVATE dex17)
add_library(auxwait STATIC ref/src/platform/darwin/futex_darwin.cc)
target_include_directories(auxwait PUBLIC ref/src/include)
target_link_libraries(rootscheck PRIVATE auxwait)
add_executable(waitcheck ref/tests/native/platform_test.cc ref/src/platform/darwin/futex_darwin.cc)
target_include_directories(waitcheck PRIVATE ref/src/include)
target_compile_definitions(waitcheck PRIVATE ART_APPLE_FUTEX_TESTING)
add_library(layout OBJECT ${A}/art/tools/cpp-define-generator/asm_defines.cc)
target_link_libraries(layout PRIVATE dex17 auxwait)
target_compile_options(layout PRIVATE -S)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
include(gen/runtime.cmake)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/asm_defines.h
 COMMAND ${Python3_EXECUTABLE} "${A}/art/tools/cpp-define-generator/make_header.py" $<TARGET_OBJECTS:layout> > ${CMAKE_CURRENT_BINARY_DIR}/asm_defines.h
 DEPENDS layout $<TARGET_OBJECTS:layout> "${A}/art/tools/cpp-define-generator/make_header.py" VERBATIM COMMAND_EXPAND_LISTS)
add_custom_target(asmheader ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/asm_defines.h)
# Darwin lacks userfaultfd. Exclude that single collector at the source level.
list(REMOVE_ITEM RUNTIME_CC "${A}/art/runtime/gc/collector/mark_compact.cc")
add_library(art_runtime_objects OBJECT EXCLUDE_FROM_ALL ${RUNTIME_CC})
add_dependencies(art_runtime_objects asmheader)
target_link_libraries(art_runtime_objects PRIVATE auxwait dex17)
target_include_directories(art_runtime_objects PRIVATE ${A}/art/compiler/export ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(art_runtime_objects PRIVATE -Wno-invalid-offsetof -ferror-limit=5)
add_executable(cardcheck cardcheck.cc
 ${A}/art/runtime/gc/accounting/card_table.cc ${A}/art/runtime/gc/accounting/space_bitmap.cc)
target_link_libraries(cardcheck PRIVATE dex17 auxwait)

include(gen/lzma.cmake)
component(xz17 external/lzma ${LZ_SRC})
target_compile_definitions(xz17 PRIVATE Z7_ST)
target_include_directories(xz17 PUBLIC ${A}/external/lzma/C)
component(lz417 external/lz4/lib lz4.c lz4hc.c lz4frame.c xxhash.c)
component(elf17 art/libelffile elf/xz_utils.cc stream/buffered_output_stream.cc stream/file_output_stream.cc stream/output_stream.cc stream/vector_output_stream.cc)
target_link_libraries(elf17 PUBLIC artbase17 xz17)
component(helper17 libnativehelper DlHelp.c ExpandableString.c JNIHelp.c JniInvocation.c JNIPlatformHelp.c JniConstants.c file_descriptor_jni.c utf.cpp)
target_include_directories(helper17 PRIVATE ${A}/libnativehelper/include_platform)
target_link_libraries(helper17 PUBLIC log17)
component(loader17 art libnativebridge/native_bridge.cc libnativeloader/native_loader.cpp sigchainlib/sigchain.cc)
target_link_libraries(loader17 PUBLIC base17)
component(profile17 art/libprofile profile/profile_boot_info.cc profile/profile_compilation_info.cc)
target_link_libraries(profile17 PUBLIC dex17)
file(GLOB_RECURSE GENRUNTIME gen/runtime/*.operator_out.cc)
add_library(enum17 STATIC ${GENRUNTIME})
target_link_libraries(enum17 PUBLIC auxwait dex17)
add_executable(abicheck ref/tests/native/native_call_test.cc ref/tests/native/native_call_arm64.S)
target_include_directories(abicheck PRIVATE ref/src/include)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/asm/stamp
 COMMAND bash asm.sh "${CMAKE_CURRENT_BINARY_DIR}"
 COMMAND ${CMAKE_COMMAND} -E touch "${CMAKE_CURRENT_BINARY_DIR}/asm/stamp"
 BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/asm/native_entrypoints_arm64.o ${CMAKE_CURRENT_BINARY_DIR}/asm/quick_entrypoints_arm64.o
            ${CMAKE_CURRENT_BINARY_DIR}/asm/memcmp16_arm64.o ${CMAKE_CURRENT_BINARY_DIR}/asm/jni_entrypoints_arm64.o
 DEPENDS asmheader ${CMAKE_CURRENT_BINARY_DIR}/asm_defines.h asm.sh finish_asm.py ref/tools/build/prepare_apple_asm.py
         ${A}/art/runtime/arch/arm64/native_entrypoints_arm64.S ${A}/art/runtime/arch/arm64/quick_entrypoints_arm64.S
         ${A}/art/runtime/arch/arm64/memcmp16_arm64.S ${A}/art/runtime/arch/arm64/jni_entrypoints_arm64.S
         ${A}/art/runtime/arch/arm64/asm_support_arm64.S ${A}/art/runtime/arch/arm64/asm_support_arm64.h
 WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} VERBATIM)
add_custom_target(asm17 ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/asm/stamp)
add_library(art17 SHARED EXCLUDE_FROM_ALL $<TARGET_OBJECTS:art_runtime_objects>
 ${CMAKE_CURRENT_BINARY_DIR}/asm/native_entrypoints_arm64.o ${CMAKE_CURRENT_BINARY_DIR}/asm/quick_entrypoints_arm64.o
 ${CMAKE_CURRENT_BINARY_DIR}/asm/memcmp16_arm64.o ${CMAKE_CURRENT_BINARY_DIR}/asm/jni_entrypoints_arm64.o)
add_dependencies(art17 asm17)
include(Jit.cmake)
target_link_libraries(art17 PRIVATE enum17 profile17 elf17 helper17 loader17 auxwait lz417 dex17)
target_sources(art17 PRIVATE gen/com_android_art_rw_flags.cc)

add_executable(applecheck applecheck.cc ${CMAKE_CURRENT_BINARY_DIR}/asm/memcmp16_arm64.o)
add_dependencies(applecheck asm17)

include(Core17.cmake)

enable_testing()
foreach(probe heapcheck rootscheck cardcheck applecheck waitcheck abicheck)
  add_test(NAME ${probe} COMMAND ${probe})
endforeach()
file(GLOB BOOT_JARS input/*-hostdex.jar)
add_test(NAME dexcheck COMMAND dexcheck ${BOOT_JARS})
add_test(NAME icucheck COMMAND icucheck)
set_tests_properties(icucheck PROPERTIES ENVIRONMENT
  "ANDROID_I18N_ROOT=${CMAKE_SOURCE_DIR}/input/com.android.i18n;ANDROID_TZDATA_ROOT=${CMAKE_SOURCE_DIR}/input/com.android.tzdata;ANDROID_DATA=${CMAKE_BINARY_DIR}")

# Intentional CHECKs use the test process's failure handler. Require the
# specific diagnostic to avoid accepting an unrelated failure.
add_test(NAME outside_heap_window COMMAND heapcheck --bad-ref)
set_tests_properties(outside_heap_window PROPERTIES
  PASS_REGULAR_EXPRESSION "Check failed: value - base < kHeapReferenceWindowSize")
add_test(NAME invalid_dead_reference COMMAND rootscheck --legacy-dead)
set_tests_properties(invalid_dead_reference PROPERTIES
  PASS_REGULAR_EXPRESSION "Check failed: value >= base . HeapReferencePageSize")
set_tests_properties(icucheck PROPERTIES PASS_REGULAR_EXPRESSION "ICU_DATA_PASS version=78.3 timezone=2026c")

# Framework JNI and the platform crypto provider loaded by Android's boot classes.
add_subdirectory(graphics)
add_subdirectory(framework)
