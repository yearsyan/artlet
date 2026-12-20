/*
 * Copyright (c) 2007-2009 The Khronos Group Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and /or associated documentation files (the "Materials "), to
 * deal in the Materials without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Materials, and to permit persons to whom the Materials are
 * furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Materials.
 *
 * THE MATERIALS ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE MATERIALS OR THE USE OR OTHER DEALINGS IN THE
 * MATERIALS.
 *
 * OpenSLES_IID.c - OpenSL ES version 1.0
 *
 */
#include "guest/ndk/opensl.hpp"

#include <cstring>

namespace artlet::guest::sl {
namespace {
// UUID values from frameworks/wilhelm/src/OpenSLES_IID.cpp. Exporting the
// identity allows optional feature negotiation even if no device provides it.
struct Export {
    const char* name;
    Uuid uuid;
    Id id = Count;
    Iid value = &uuid;
};
Export interfaces[] = {
    {"SL_IID_3DCOMMIT", {0x3564ad80, 0xdd0f, 0x11db, 0x9e19}},
    {"SL_IID_3DDOPPLER", {0xb45c9a80, 0xddd2, 0x11db, 0xb028}},
    {"SL_IID_3DGROUPING", {0xebe844e0, 0xddd2, 0x11db, 0xb510}},
    {"SL_IID_3DLOCATION", {0x2b878020, 0xddd3, 0x11db, 0x8a01}},
    {"SL_IID_3DMACROSCOPIC", {0x5089aec0, 0xddd3, 0x11db, 0x9ad3}},
    {"SL_IID_3DSOURCE", {0x70bc7b00, 0xddd3, 0x11db, 0xa873}},
    {"SL_IID_ANDROIDACOUSTICECHOCANCELLATION", {0x7b491460, 0x8d4d, 0x11e0, 0xbd61}},
    {"SL_IID_ANDROIDAUTOMATICGAINCONTROL", {0x0a8abfe0, 0x654c, 0x11e0, 0xba26}},
    {"SL_IID_ANDROIDBUFFERQUEUESOURCE", {0x7fc1a460, 0xeec1, 0x11df, 0xa306}, Compressed},
    {"SL_IID_ANDROIDCONFIGURATION", {0x89f6a7e0, 0xbeac, 0x11df, 0x8b5c}, Config},
    {"SL_IID_ANDROIDEFFECT", {0xae12da60, 0x99ac, 0x11df, 0xb456}},
    {"SL_IID_ANDROIDEFFECTCAPABILITIES", {0x6a4f6d60, 0xb5e6, 0x11df, 0xbb3b}},
    {"SL_IID_ANDROIDEFFECTSEND", {0x7be462c0, 0xbc43, 0x11df, 0x8670}},
    {"SL_IID_ANDROIDNOISESUPPRESSION", {0x58b4b260, 0x8e06, 0x11e0, 0xaa8e}},
    {"SL_IID_ANDROIDSIMPLEBUFFERQUEUE", {0x198e4940, 0xc5d7, 0x11df, 0xa2a6}, Simple},
    {"SL_IID_AUDIODECODERCAPABILITIES", {0x3fe5a3a0, 0xfcc6, 0x11db, 0x94ac}},
    {"SL_IID_AUDIOENCODER", {0xd7d5af7a, 0x351c, 0x41a6, 0x94ec, {0x1a, 0xc9, 0x5c, 0x71, 0x82, 0x2c}}},
    {"SL_IID_AUDIOENCODERCAPABILITIES", {0x0f52a340, 0xfcd1, 0x11db, 0xa993}},
    {"SL_IID_AUDIOIODEVICECAPABILITIES", {0xb2564dc0, 0xddd3, 0x11db, 0xbd62}},
    {"SL_IID_BASSBOOST", {0x0634f220, 0xddd4, 0x11db, 0xa0fc}},
    {"SL_IID_BUFFERQUEUE", {0x2bc99cc0, 0xddd4, 0x11db, 0x8d99}, Queue},
    {"SL_IID_DEVICEVOLUME", {0xe1634760, 0xf3e2, 0x11db, 0x9ca9}},
    {"SL_IID_DYNAMICINTERFACEMANAGEMENT", {0x63936540, 0xf775, 0x11db, 0x9cc4}, Dynamic},
    {"SL_IID_DYNAMICSOURCE", {0xc55cc100, 0x038b, 0x11dc, 0xbb45}},
    {"SL_IID_EFFECTSEND", {0x56e7d200, 0xddd4, 0x11db, 0xaefb}},
    {"SL_IID_ENGINE", {0x8d97c260, 0xddd4, 0x11db, 0x958f}, Engine},
    {"SL_IID_ENGINECAPABILITIES", {0x8320d0a0, 0xddd5, 0x11db, 0xa1b1}},
    {"SL_IID_ENVIRONMENTALREVERB", {0xc2e5d5f0, 0x94bd, 0x4763, 0x9cac, {0x4e, 0x23, 0x4d, 0x6, 0x83, 0x9e}}},
    {"SL_IID_EQUALIZER", {0x0bed4300, 0xddd6, 0x11db, 0x8f34}},
    {"SL_IID_LED", {0x2cc1cd80, 0xddd6, 0x11db, 0x807e}},
    {"SL_IID_METADATAEXTRACTION", {0xaa5b1f80, 0xddd6, 0x11db, 0xac8e}, Metadata},
    {"SL_IID_METADATATRAVERSAL", {0xc43662c0, 0xddd6, 0x11db, 0xa7ab}},
    {"SL_IID_MIDIMESSAGE", {0xddf4a820, 0xddd6, 0x11db, 0xb174}},
    {"SL_IID_MIDIMUTESOLO", {0x039eaf80, 0xddd7, 0x11db, 0x9a02}},
    {"SL_IID_MIDITEMPO", {0x1f347400, 0xddd7, 0x11db, 0xa7ce}},
    {"SL_IID_MIDITIME", {0x3da51de0, 0xddd7, 0x11db, 0xaf70}},
    {"SL_IID_MUTESOLO", {0x5a28ebe0, 0xddd7, 0x11db, 0x8220}, MuteSolo},
    {"SL_IID_NULL", {0xec7178ec, 0xe5e1, 0x4432, 0xa3f4, {0x46, 0x57, 0xe6, 0x79, 0x52, 0x10}}},
    {"SL_IID_OBJECT", {0x79216360, 0xddd7, 0x11db, 0xac16}, Object},
    {"SL_IID_OUTPUTMIX", {0x97750f60, 0xddd7, 0x11db, 0x92b1}, Mix},
    {"SL_IID_PITCH", {0xc7e8ee00, 0xddd7, 0x11db, 0xa42c}},
    {"SL_IID_PLAY", {0xef0bd9c0, 0xddd7, 0x11db, 0xbf49}, Play},
    {"SL_IID_PLAYBACKRATE", {0x2e3b2a40, 0xddda, 0x11db, 0xa349}, Rate},
    {"SL_IID_PREFETCHSTATUS", {0x2a41ee80, 0xddd8, 0x11db, 0xa41f}, Prefetch},
    {"SL_IID_PRESETREVERB", {0x47382d60, 0xddd8, 0x11db, 0xbf3a}},
    {"SL_IID_RATEPITCH", {0x61b62e60, 0xddda, 0x11db, 0x9eb8}},
    {"SL_IID_RECORD", {0xc5657aa0, 0xdddb, 0x11db, 0x82f7}, Record},
    {"SL_IID_SEEK", {0xd43135a0, 0xdddc, 0x11db, 0xb458}, Seek},
    {"SL_IID_THREADSYNC", {0xf6ac6b40, 0xdddc, 0x11db, 0xa62e}},
    {"SL_IID_VIBRA", {0x169a8d60, 0xdddd, 0x11db, 0x923d}},
    {"SL_IID_VIRTUALIZER", {0x37cc2c00, 0xdddd, 0x11db, 0x8577}},
    {"SL_IID_VISUALIZATION", {0xe46b26a0, 0xdddd, 0x11db, 0x8afd}},
    {"SL_IID_VOLUME", {0x09e8ede0, 0xddde, 0x11db, 0xb4f6}, Volume},
};
static_assert(std::size(interfaces) == 53);
} // namespace

Id identify(Iid iid) {
    for (auto& item : interfaces)
        if (iid == item.value || !std::memcmp(iid, item.value, sizeof(Uuid))) return item.id;
    return Count;
}

Iid identifier(Id id) {
    for (auto& item : interfaces) if (id == item.id) return item.value;
    return nullptr;
}

void export_ids(const std::function<void(const char*, void*)>& data) {
    for (auto& item : interfaces) data(item.name, &item.value);
}
} // namespace artlet::guest::sl
