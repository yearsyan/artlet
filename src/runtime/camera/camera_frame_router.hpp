#pragma once

#include <jni.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace artlet::runtime::art::camera {

// Registers SurfaceUtils (6 natives) and CameraDeviceImpl FMQ bypass (3 natives).
bool register_camera_surface_and_device_jni(JNIEnv* env, std::string* error);

// Frame delivery result codes for deliver_camera_frame_to_surface():
//   0  -> delivered (SurfaceView/SurfaceTexture RGBA or ImageReader YUV/RGBA/PRIVATE)
//   1  -> target is JPEG/BLOB ImageReader (caller should encode JPEG and call deliver_camera_jpeg)
//  -1  -> target surface is invalid or abandoned
//  -2  -> enqueue / buffer allocation failure
int32_t deliver_camera_frame_to_surface(JNIEnv* env,
                                        jobject surface,
                                        int32_t camera_id,
                                        int32_t target_w,
                                        int32_t target_h,
                                        int32_t crop_l,
                                        int32_t crop_t,
                                        int32_t crop_r,
                                        int32_t crop_b,
                                        int32_t sensor_w,
                                        int32_t sensor_h,
                                        int64_t timestamp_ns);

// Crops and scales the camera's current static/source RGBA frame into tightly packed
// RGBA8888 (dst_w x dst_h) for Java JPEG encoding (Bitmap.compress).
bool copy_camera_cropped_rgba(int32_t camera_id,
                              int32_t dst_w,
                              int32_t dst_h,
                              int32_t crop_l,
                              int32_t crop_t,
                              int32_t crop_r,
                              int32_t crop_b,
                              int32_t sensor_w,
                              int32_t sensor_h,
                              std::vector<uint8_t>* out_rgba);

// Enqueues an already-encoded JPEG payload directly into an ImageReader BLOB surface.
bool deliver_camera_jpeg_to_surface(JNIEnv* env,
                                    jobject surface,
                                    const uint8_t* jpeg_bytes,
                                    size_t jpeg_len,
                                    int32_t width,
                                    int32_t height,
                                    int64_t timestamp_ns);

// Resolves a Java Surface to its stable surface_id and fills:
//   out_info[0] = width
//   out_info[1] = height
//   out_info[2] = hal_format
//   out_info[3] = dataspace
//   out_info[4] = is_image_reader (1 or 0)
uint64_t resolve_camera_surface_info(JNIEnv* env, jobject surface, int32_t out_info[5]);

}  // namespace artlet::runtime::art::camera
