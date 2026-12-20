# SPDX-License-Identifier: Apache-2.0
# The Android 17 JIT compiler is statically linked into libart.
include(gen/compiler.cmake)
file(GLOB VIXL_SOURCES ${A}/external/vixl/src/*.cc ${A}/external/vixl/src/aarch64/*.cc)
list(FILTER VIXL_SOURCES EXCLUDE REGEX "(simulator|debugger)-aarch64.cc$")
add_library(vixl17 STATIC ${VIXL_SOURCES})
target_include_directories(vixl17 SYSTEM PUBLIC ${A}/external/vixl/src)
target_compile_definitions(vixl17 PUBLIC VIXL_CODE_BUFFER_MALLOC VIXL_INCLUDE_TARGET_A64
                                       VIXL_GENERATE_SIMULATOR_INSTRUCTIONS_VALUE=0)
file(GLOB COMPILER_ENUMS gen/compiler/linker/*.cc gen/compiler/optimizing/*.cc)
add_library(compiler17 STATIC ${COMPILER_CC} ${COMPILER_ENUMS}
  ${A}/art/compiler/optimizing/nodes_shared.cc
  ${A}/art/compiler/optimizing/instruction_simplifier_shared.cc
  ${A}/art/disassembler/disassembler.cc ${A}/art/disassembler/disassembler_arm64.cc)
target_compile_definitions(compiler17 PRIVATE ART_ENABLE_CODEGEN_arm64)
target_include_directories(compiler17 PRIVATE ${A}/art/compiler ${A}/art/disassembler ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(compiler17 PRIVATE -Wno-invalid-offsetof -Wno-deprecated-declarations -ferror-limit=4)
target_link_libraries(compiler17 PRIVATE vixl17 auxwait dex17 elf17)
add_dependencies(compiler17 asmheader)
target_link_libraries(art17 PRIVATE compiler17)
