# Standalone ARM64 (AArch64) -> x86_64 Dynarmic binary translation library.
# Keeps Dynarmic & Xbyak headers private so the rest of Artlet stays decoupled.

find_package(Boost REQUIRED)
find_package(ZLIB REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(mcl CONFIG REQUIRED)
find_package(tsl-robin-map CONFIG REQUIRED)
find_package(xbyak CONFIG REQUIRED)
find_package(Zydis CONFIG REQUIRED)
find_package(dynarmic CONFIG REQUIRED)

add_library(artlet_translate STATIC
    aapcs64.cpp
    stub_arena.cpp
    ndk_call.S
    lse_fallback.cpp
    raw_syscall_aarch64.cpp
    dynarmic_engine.cpp
    host_closure.cpp
    jni_bridge.cpp
    abi_bindings.cpp
    aarch64_elf_loader.cpp
    ../elf/aarch64_image.cpp
)

target_include_directories(artlet_translate
    PUBLIC
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
)

if(JNI_FOUND)
    target_include_directories(artlet_translate PUBLIC ${JNI_INCLUDE_DIRS})
elseif(ARTLET_JDK_HOME AND EXISTS "${ARTLET_JDK_HOME}/include/jni.h")
    target_include_directories(artlet_translate PUBLIC
        "${ARTLET_JDK_HOME}/include"
        "${ARTLET_JDK_HOME}/include/linux"
    )
endif()

target_compile_options(artlet_translate PRIVATE -mcx16)
# Match dynarmic's Xbyak ABI to prevent ODR mismatch on inline Xbyak::CodeGenerator methods.
target_compile_definitions(artlet_translate PRIVATE XBYAK_STRICT_CHECK_MEM_REG_SIZE=0)

# dynarmicTargets.cmake references the static archive and its bundled dependencies.
target_link_libraries(artlet_translate
    PUBLIC
        artlet_guest
        artlet_warnings
        Threads::Threads
        ${CMAKE_DL_LIBS}
    PRIVATE
        ZLIB::ZLIB
        dynarmic::dynarmic
        xbyak::xbyak
)

if(ARTLET_BUILD_TESTS)
    add_executable(artlet_translate_tests
        ${CMAKE_SOURCE_DIR}/tests/translate/test_arm64_translate.cpp
    )
    target_link_libraries(artlet_translate_tests PRIVATE
        artlet_translate
        artlet_core
    )
    add_test(NAME artlet_translate_tests COMMAND artlet_translate_tests)
endif()
