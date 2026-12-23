# SPDX-License-Identifier: Apache-2.0
# The same Skia build backs bitmap Canvas and the host Ganesh RenderThread.
set(FW ${A}/frameworks/base)
set(J ${FW}/core/jni)
set(L ${A}/frameworks/native/libs)
set(B ${L}/binder)
add_library(metal_texture OBJECT metal_texture.mm)
target_compile_options(metal_texture PRIVATE -fobjc-arc -fvisibility=hidden)
set_target_properties(metal_texture PROPERTIES OBJCXX_STANDARD 20)
add_library(hwui17 OBJECT register.cpp native_window.cpp metal_target.cpp
  ${A}/../gen/com_android_graphics_libgui_flags.cc
  ${A}/../gen/com_android_graphics_hwui_flags.cc)
target_link_libraries(hwui17 PUBLIC skia17 minikin17 jpeg17 webp17)
target_include_directories(hwui17 PRIVATE
  ${G}/platform/artlet ${G}/apex/include ${A}/../framework/include
  ${G}/platform/host ${G} ${G}/jni ${G}/include ${FW}/libs/hostgraphics/include
  ${K}/include/private ${K}/src/core ${K}/src/utils ${G}/hwui
  ${FW}/libs/androidfw/include ${J} ${J}/include ${A}/frameworks/native/include ${A}/frameworks/native/include/private
  ${L}/arect/include ${L}/nativewindow/include ${L}/nativebase/include ${L}/nativedisplay/include
  ${L}/math/include ${L}/ui/include ${L}/ui/include_types ${L}/gui/include ${L}/ipcrenderbuffer/include
  ${A}/frameworks/native/opengl/include ${A}/external/vulkan-headers/include
  ${A}/frameworks/av/media/ndk/include ${A}/hardware/libhardware/include_all
  ${B}/include ${B}/include_private ${B}/ndk/include_ndk ${B}/ndk/include_platform
  ${B}/ndk/include_cpp ${L}/binderthreadstate/include ${A}/libnativehelper/include_platform
  ${A}/system/incremental_delivery/incfs/util/include ${A}/system/incremental_delivery/incfs/include)
target_compile_definitions(hwui17 PRIVATE ARTLET_HOST_ART INCFS_SUPPORT_DISABLED
  LOG_TAG="HWUI" ATRACE_TAG=ATRACE_TAG_VIEW HWUI_NULL_GPU NULL_GPU_MAX_TEXTURE_SIZE=4096
  EGL_EGLEXT_PROTOTYPES GL_GLEXT_PROTOTYPES)
target_compile_options(hwui17 PRIVATE -fvisibility=hidden -include utils/Compat.h -Wno-writable-strings -Wno-conversion-null
  -Wno-deprecated-declarations -Wno-deprecated-enum-enum-conversion "-D__INTRODUCED_IN(n)=")
function(hwui_sources dir)
  set(files ${ARGN})
  list(TRANSFORM files PREPEND "${dir}/")
  target_sources(hwui17 PRIVATE ${files})
endfunction()
hwui_sources(${L}/ui ColorSpace.cpp Rect.cpp)
hwui_sources(${FW}/libs/hostgraphics ADisplay.cpp)
hwui_sources(${J} android_view_Surface.cpp platform/host/native_window_jni.cpp
  android_text_AndroidCharacter.cpp android_text_Hyphenator.cpp
  android_animation_PropertyValuesHolder.cpp)
hwui_sources(${G}
  AnimationContext.cpp Animator.cpp AnimatorManager.cpp CanvasTransform.cpp ColorArea.cpp
  DamageAccumulator.cpp DeviceInfo.cpp FrameInfo.cpp FrameInfoVisualizer.cpp FrameMetricsReporter.cpp
  Gainmap.cpp Interpolator.cpp JankTracker.cpp Layer.cpp LayerUpdateQueue.cpp LightingInfo.cpp
  Matrix.cpp MemoryPolicy.cpp Mesh.cpp PathParser.cpp ProfileData.cpp Properties.cpp
  PropertyValuesAnimatorSet.cpp PropertyValuesHolder.cpp RecordingCanvas.cpp RenderNode.cpp
  RenderProperties.cpp RootRenderNode.cpp SkiaCanvas.cpp SkiaInterpolator.cpp Tonemapper.cpp
  TreeInfo.cpp VectorDrawable.cpp apex/android_canvas.cpp
  apex/android_matrix.cpp apex/android_paint.cpp apex/android_region.cpp apex/properties.cpp
  canvas/CanvasFrontend.cpp canvas/CanvasOpBuffer.cpp canvas/CanvasOpRasterizer.cpp
  effects/GainmapRenderer.cpp effects/StretchEffect.cpp hwui/AnimatedImageDrawable.cpp
  hwui/AnimatedImageThread.cpp hwui/Bitmap.cpp hwui/BlurDrawLooper.cpp hwui/Canvas.cpp
  hwui/CodecRegistration.cpp hwui/ImageDecoder.cpp hwui/ImageDecoderCommon.cpp hwui/MinikinSkia.cpp
  hwui/MinikinUtils.cpp hwui/NinePatchPeeker.cpp hwui/PaintImpl.cpp hwui/Typeface.cpp
  jni/AnimatedImageDrawable.cpp jni/Bitmap.cpp jni/BitmapFactory.cpp jni/BitmapRegionDecoder.cpp
  jni/BufferUtils.cpp jni/ByteBufferStreamAdaptor.cpp jni/Camera.cpp jni/CanvasProperty.cpp
  jni/ColorFilter.cpp jni/CreateJavaOutputStreamAdaptor.cpp jni/FontFamily.cpp jni/FontUtils.cpp
  jni/Gainmap.cpp jni/Graphics.cpp jni/HardwareBufferHelpers.cpp jni/ImageDecoder.cpp
  jni/Interpolator.cpp jni/MaskFilter.cpp jni/MeshSpecification.cpp jni/NinePatchPeeker.cpp
  jni/Paint.cpp jni/PaintFilter.cpp jni/Path.cpp jni/PathEffect.cpp jni/PathIterator.cpp
  jni/PathMeasure.cpp jni/Picture.cpp jni/Region.cpp jni/RenderEffect.cpp jni/RuntimeEffectUtils.cpp
  jni/RuntimeXfermode.cpp jni/ScopedParcel.cpp jni/Shader.cpp jni/Typeface.cpp jni/Utils.cpp
  jni/android_graphics_Canvas.cpp jni/android_graphics_Color.cpp jni/android_graphics_ColorSpace.cpp
  jni/android_graphics_DisplayListCanvas.cpp jni/android_graphics_HardwareBufferRenderer.cpp
  jni/android_graphics_HardwareRenderer.cpp jni/android_graphics_HardwareRendererObserver.cpp
  jni/android_graphics_Matrix.cpp jni/android_graphics_Mesh.cpp jni/android_graphics_Picture.cpp
  jni/android_graphics_RenderNode.cpp jni/android_graphics_animation_NativeInterpolatorFactory.cpp
  jni/android_graphics_animation_RenderNodeAnimator.cpp
  jni/android_graphics_drawable_AnimatedVectorDrawable.cpp
  jni/android_graphics_drawable_VectorDrawable.cpp jni/android_nio_utils.cpp
  jni/android_util_PathParser.cpp jni/fonts/Font.cpp jni/fonts/FontFamily.cpp
  jni/text/GraphemeBreak.cpp jni/text/LineBreaker.cpp jni/text/MeasuredText.cpp jni/text/TextShaper.cpp
  pipeline/skia/BackdropFilterDrawable.cpp pipeline/skia/HolePunch.cpp
  pipeline/skia/RenderNodeDrawable.cpp pipeline/skia/ReorderBarrierDrawables.cpp
  pipeline/skia/SkiaCpuPipeline.cpp pipeline/skia/SkiaDisplayList.cpp pipeline/skia/SkiaPipeline.cpp
  pipeline/skia/SkiaRecordingCanvas.cpp pipeline/skia/StretchMask.cpp pipeline/skia/TransformCanvas.cpp
  platform/artlet/HostEglManager.cpp platform/artlet/HostGraphicsBridge.cpp
  platform/artlet/HardwareBufferDrawable.cpp
  platform/artlet/HostSkiaOpenGLPipeline.cpp platform/artlet/renderthread/RenderThread.cpp
  platform/host/ProfileDataContainer.cpp platform/host/Readback.cpp
  platform/host/WebViewFunctorManager.cpp platform/host/renderthread/CacheManager.cpp
  platform/host/renderthread/HintSessionWrapper.cpp platform/host/renderthread/ReliableSurface.cpp
  renderstate/RenderState.cpp renderthread/CanvasContext.cpp renderthread/DrawFrameTask.cpp
  renderthread/Frame.cpp renderthread/RenderEffectCapabilityQuery.cpp renderthread/RenderProxy.cpp
  renderthread/RenderTask.cpp renderthread/TimeLord.cpp thread/CommonPool.cpp utils/Blur.cpp
  utils/Color.cpp utils/LinearAllocator.cpp utils/MimeType.cpp utils/StatsUtils.cpp
  utils/StringUtils.cpp utils/TypefaceUtils.cpp utils/VectorDrawableUtils.cpp)
