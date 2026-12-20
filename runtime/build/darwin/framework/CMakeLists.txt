# SPDX-License-Identifier: Apache-2.0
set(FW ${A}/frameworks/base)
set(J ${FW}/core/jni)
set(B ${A}/frameworks/native/libs/binder)
set(U ${A}/system/core/libutils)
set(C ${A}/system/core/libcutils)
set(INCFS ${A}/system/incremental_delivery/incfs)

add_library(android_runtime_artlet SHARED host.cpp local_binder.cpp ${A}/../gen/android_content_res.cc)
set(t android_runtime_artlet)
# Export JNI registration and the property setter used by the engine. Keep
# private HWUI types and the internal Parcel ABI out of the global namespace.
target_link_options(${t} PRIVATE -Wl,-exported_symbol,_JNI_OnLoad
  -Wl,-exported_symbol,___system_property_set -Wl,-dead_strip
  "-Wl,-exported_symbol,_artlet_hwui_*" "-Wl,-exported_symbol,_artlet_ANativeWindow_*"
  "-Wl,-exported_symbol,_AInputEvent_*" "-Wl,-exported_symbol,_AInputQueue_*"
  "-Wl,-exported_symbol,_AKeyEvent_*" "-Wl,-exported_symbol,_AMotionEvent_*"
  "-Wl,-exported_symbol,_artlet_ALooper_*")
target_include_directories(${t} PRIVATE
  include ${B} ${FW}/libs/androidfw/include ${FW}/libs/androidfw/include_pathutils
  ${J} ${J}/include ${A}/frameworks/native/include
  ${B}/include ${B}/include_private ${A}/frameworks/native/libs/binderthreadstate/include
  ${A}/libnativehelper/include_platform ${INCFS}/util/include ${INCFS}/include)
target_compile_definitions(${t} PRIVATE ARTLET_HOST_ART INCFS_SUPPORT_DISABLED
  BUILDING_LIBBINDER BINDER_DISABLE_NATIVE_HANDLE)
target_compile_options(${t} PRIVATE -include utils/Compat.h -O1 -ferror-limit=3 -Wno-writable-strings)
target_link_libraries(${t} PRIVATE hwui17 zip17 base17 helper17 fmt17 log17 z
  metal_texture "-framework Foundation" "-framework Metal" "-framework IOSurface")

function(fw_sources dir)
  set(files ${ARGN})
  list(TRANSFORM files PREPEND "${dir}/")
  target_sources(android_runtime_artlet PRIVATE ${files})
endfunction()

fw_sources(${U}/binder Errors.cpp RefBase.cpp SharedBuffer.cpp String16.cpp String8.cpp
  StrongPointer.cpp Unicode.cpp VectorImpl.cpp)
fw_sources(${U} FileMap.cpp JenkinsHash.cpp LightRefBase.cpp Printer.cpp SystemClock.cpp
  Timers.cpp Threads.cpp misc.cpp Looper.cpp)
fw_sources(${C} trace-host.cpp ashmem-host.cpp properties.cpp)
fw_sources(${INCFS}/util map_ptr.cpp)
fw_sources(${FW}/libs/androidfw ApkAssets.cpp Asset.cpp AssetDir.cpp AssetManager.cpp
  AssetManager2.cpp AssetsProvider.cpp AttributeResolution.cpp BigBuffer.cpp ChunkIterator.cpp
  ConfigDescription.cpp Idmap.cpp LoadedArsc.cpp Locale.cpp LocaleData.cpp LocaleDataLookup.cpp
  misc.cpp PathUtils.cpp PosixUtils.cpp ResourceTimer.cpp ResourceTypes.cpp ResourceUtils.cpp
  StreamingZipInflater.cpp StringPool.cpp TypeWrappers.cpp Util.cpp ZipFileRO.cpp ZipUtils.cpp)
fw_sources(${B} Parcel.cpp Binder.cpp BpBinder.cpp IResultReceiver.cpp IInterface.cpp JavaBBinderBase.cpp
  Status.cpp Stability.cpp TextOutput.cpp Utils.cpp OS_unix_base.cpp RpcSession.cpp
  RpcServer.cpp RpcState.cpp RpcTransportRaw.cpp FdTrigger.cpp RecordedTransaction.cpp Debug.cpp file.cpp)
fw_sources(${J} core_jni_helpers.cpp android_os_SystemProperties.cpp android_os_SystemClock.cpp
  android_util_Log.cpp android_util_EventLog.cpp android_os_Parcel.cpp android_os_MessageQueue.cpp
  com_android_internal_os_ApplicationSharedMemory.cpp android_app_PropertyInvalidatedCache.cpp
  com_android_internal_util_VirtualRefBasePtr.cpp android_content_res_ApkAssets.cpp
  android_util_AssetManager.cpp android_util_StringBlock.cpp android_util_XmlBlock.cpp)

include(activity.cmake)

# The NDK and Java must see the same guarded AssetManager2. Keep the two
# images paired and expose only the androidfw dependencies used below.
target_link_options(android_runtime_artlet PRIVATE
  "-Wl,-exported_symbol,__ZN7android20gAssetManagerOffsetsE"
  "-Wl,-exported_symbol,__ZN7android30AssetManagerForNdkAssetManager*"
  "-Wl,-exported_symbol,__ZN7android7String8[CD]1Ev"
  "-Wl,-exported_symbol,__ZN7android7String85setToERKS0_"
  "-Wl,-exported_symbol,__ZNK7android13AssetManager2[47]Open*"
  "-Wl,-exported_symbol,__ZNK7android15ResTable_config4diff*"
  "-Wl,-exported_symbol,__ZNK7android15ResTable_config5match*"
  "-Wl,-exported_symbol,__ZNK7android15ResTable_config12isBetterThan*"
  "-Wl,-exported_symbol,__ZN7android6Looper*"
  "-Wl,-exported_symbol,__ZN7android18WeakMessageHandler*"
  "-Wl,-exported_symbol,__ZN7android14MessageHandler*"
  "-Wl,-exported_symbol,__ZNK7android7RefBase*"
  "-Wl,-exported_symbol,__ZN7android7RefBase*"
  "-Wl,-exported_symbol,__ZTIN7android14MessageHandlerE"
  "-Wl,-exported_symbol,__ZTv*_N7android14MessageHandlerD*"
  "-Wl,-exported_symbol,__ZN7android14sp_report_raceEv"
  "-Wl,-exported_symbol,___android_log_assert"
  "-Wl,-exported_symbol,___android_log_print"
  "-Wl,-exported_symbol,_systemTime")
set(NATIVE_LIBS ${A}/frameworks/native/libs)
add_library(android_artlet SHARED
  ${FW}/native/android/asset_manager.cpp ${FW}/native/android/configuration.cpp
  ${FW}/native/android/looper.cpp ${NATIVE_LIBS}/gui/Choreographer.cpp
  ${NATIVE_LIBS}/nativedisplay/AChoreographer.cpp)
target_include_directories(android_artlet PRIVATE include ${FW}/libs/androidfw/include
  ${NATIVE_LIBS}/gui/include ${NATIVE_LIBS}/nativedisplay/include
  ${NATIVE_LIBS}/nativedisplay/include-private
  ${J}/include ${A}/frameworks/native/include ${A}/libnativehelper/include_platform
  ${INCFS}/util/include ${INCFS}/include)
target_compile_definitions(android_artlet PRIVATE ARTLET_HOST_ART INCFS_SUPPORT_DISABLED
  ARTLET_HOST_CHOREOGRAPHER)
target_compile_options(android_artlet PRIVATE -include utils/Compat.h)
target_link_libraries(android_artlet PRIVATE android_runtime_artlet)
target_link_options(android_artlet PRIVATE
  "-Wl,-exported_symbol,_AAsset*" "-Wl,-exported_symbol,_AConfiguration_*"
  "-Wl,-exported_symbol,_ALooper_*" "-Wl,-exported_symbol,_AChoreographer*"
  "-Wl,-exported_symbol,_artlet_ndk_*")
set_target_properties(android_artlet PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

set_target_properties(android_runtime_artlet PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

set(CONSCRYPT ${A}/external/conscrypt/common/src/jni/main)
set(conscrypt_sources
  ${CONSCRYPT}/cpp/conscrypt/compatibility_close_monitor.cc
  ${CONSCRYPT}/cpp/conscrypt/jniload.cc
  ${CONSCRYPT}/cpp/conscrypt/jniutil.cc
  ${CONSCRYPT}/cpp/conscrypt/native_crypto.cc
  ${CONSCRYPT}/cpp/conscrypt/netutil.cc)
# Select Conscrypt's Android FileDescriptor and JNI ABI, leaving BoringSSL
# on its native Darwin implementation.
set_source_files_properties(${conscrypt_sources} PROPERTIES COMPILE_DEFINITIONS "ANDROID;LOG_NDEBUG=1")
add_library(javacrypto SHARED ${ssl_sources} ${conscrypt_sources})
target_include_directories(javacrypto PRIVATE ${CONSCRYPT}/include ${BORINGSSL_ROOT}src/include)
target_compile_definitions(javacrypto PRIVATE JNI_JARJAR_PREFIX=com/android/
  OPENSSL_SMALL BORINGSSL_IMPLEMENTATION OPENSSL_NO_ASM)
target_compile_options(javacrypto PRIVATE -fvisibility=hidden -Wno-deprecated-declarations)
target_link_libraries(javacrypto PRIVATE corecrypto androidio log17)
set_target_properties(javacrypto PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
