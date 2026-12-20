# SPDX-License-Identifier: Apache-2.0
set(SQLITE ${A}/external/sqlite)
set(DIST ${SQLITE}/dist/sqlite-autoconf-3530400)
add_library(sqlite17 STATIC ${DIST}/sqlite3.c)
target_include_directories(sqlite17 PUBLIC ${DIST} ${SQLITE}/android)
# Use the host build's SQLite switches, including the FTS and memory APIs used by Room.
target_compile_definitions(sqlite17 PRIVATE SQLITE_HAVE_ISNAN SQLITE_THREADSAFE=2 SQLITE_TEMP_STORE=3
  SQLITE_DEFAULT_JOURNAL_SIZE_LIMIT=1048576 SQLITE_POWERSAFE_OVERWRITE=1
  SQLITE_DEFAULT_FILE_FORMAT=4 SQLITE_DEFAULT_AUTOVACUUM=1 SQLITE_ENABLE_DBSTAT_VTAB
  SQLITE_ENABLE_MEMORY_MANAGEMENT=1 SQLITE_ENABLE_FTS3 SQLITE_ENABLE_FTS3_BACKWARDS
  SQLITE_ENABLE_FTS4 SQLITE_OMIT_BUILTIN_TEST SQLITE_OMIT_COMPILEOPTION_DIAGS
  SQLITE_OMIT_LOAD_EXTENSION SQLITE_DEFAULT_FILE_PERMISSIONS=0600 SQLITE_SECURE_DELETE
  SQLITE_ENABLE_BATCH_ATOMIC_WRITE SQLITE_DEFAULT_LEGACY_ALTER_TABLE SQLITE_ALLOW_ROWID_IN_VIEW
  SQLITE_ENABLE_BYTECODE_VTAB)
target_link_libraries(${t} PRIVATE sqlite17 skia17 icui18n)
fw_sources(${SQLITE}/android sqlite3_android.cpp PhoneNumberUtils.cpp OldPhoneNumberUtils.cpp)
set_source_files_properties(${SQLITE}/android/sqlite3_android.cpp
  PROPERTIES COMPILE_DEFINITIONS SQLITE_ENABLE_ICU)
fw_sources(${FW}/libs/androidfw CursorWindow.cpp)
fw_sources(${J} android_database_CursorWindow.cpp android_database_SQLiteCommon.cpp
  android_database_SQLiteConnection.cpp android_database_SQLiteGlobal.cpp
  android_database_SQLiteDebug.cpp android_database_SQLiteRawStatement.cpp)

# Only the Linux input constants are needed to decode Android key codes. Omit
# device ioctl structures and Linux kernel types from the Darwin translation units.
set(INPUT_HEADERS ${CMAKE_CURRENT_BINARY_DIR}/input)
file(MAKE_DIRECTORY ${INPUT_HEADERS}/linux)
set(UAPI ${A}/bionic/libc/kernel/uapi/linux)
configure_file(${UAPI}/input-event-codes.h ${INPUT_HEADERS}/linux/input-event-codes.h COPYONLY)
file(STRINGS ${UAPI}/input.h input_defs REGEX "^#define (EV_VERSION|FF_|MT_)")
list(JOIN input_defs "\n" input_defs)
file(WRITE ${INPUT_HEADERS}/linux/input.h "#pragma once\n#include <linux/input-event-codes.h>\n${input_defs}\n")
set(L ${A}/frameworks/native/libs)
target_include_directories(${t} PRIVATE ${INPUT_HEADERS} ${A}/../gen/input
  ${L}/ui/include ${L}/ui/include_types ${L}/ui/include_private ${L}/math/include ${L}/arect/include
  ${L}/nativebase/include ${L}/nativewindow/include ${FW}/libs/hwui/apex/include
  ${A}/external/skia/include)
fw_sources(${U} Tokenizer.cpp)
fw_sources(${L}/ui Transform.cpp Region.cpp)
# Keep KeyCharacterMap's meta-key transitions without the unused Linux
# device discovery code in Keyboard.cpp.
target_link_options(${t} PRIVATE -Wl,-dead_strip)
fw_sources(${L}/input Keyboard.cpp Input.cpp KeyCharacterMap.cpp InputEventLabels.cpp VelocityTracker.cpp PrintTools.cpp)
fw_sources(${J} android_view_KeyEvent.cpp android_view_KeyCharacterMap.cpp
  android_view_MotionEvent.cpp android_view_VelocityTracker.cpp android_view_InputQueue.cpp)
fw_sources(${FW}/native/android input.cpp)
