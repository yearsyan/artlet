// SPDX-License-Identifier: Apache-2.0
#pragma once

// Match the Android host raster configuration. Choose the portable libpng and
// FreeType backends. No GPU, PDF, RAW camera decoder or Rust bridge in this target.
#include "include/config/SkUserConfigManual.h"
#define SK_CODEC_DECODES_BMP
#define SK_CODEC_DECODES_GIF
#define SK_CODEC_DECODES_ICO
#define SK_CODEC_DECODES_JPEG
#define SK_CODEC_DECODES_JPEG_GAINMAPS
#define SK_CODEC_DECODES_PNG
#define SK_CODEC_DECODES_PNG_WITH_LIBPNG
#define SK_CODEC_DECODES_WBMP
#define SK_CODEC_DECODES_WEBP
#define SK_CODEC_ENCODES_JPEG
#define SK_CODEC_ENCODES_PNG
#define SK_CODEC_ENCODES_PNG_WITH_LIBPNG
#define SK_CODEC_ENCODES_WEBP
#define SK_ENABLE_ANDROID_UTILS
#define SK_FONTMGR_FREETYPE_EMPTY_AVAILABLE
#define SK_GAMMA_APPLY_TO_A8
#define SK_GAMMA_CONTRAST 0.0
#define SK_GAMMA_EXPONENT 1.4
#define SK_HAS_WUFFS_LIBRARY
#define SK_R32_SHIFT 16
#define SK_TYPEFACE_FACTORY_FREETYPE
#define SK_XML
