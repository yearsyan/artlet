#pragma once

#include "guest/translate/aapcs64.hpp"
#include <jni.h>
#include <vector>

namespace artlet::guest::translate {

// Helper: decode variadic JNI arguments (either direct registers+stack OR guest va_list*) into
// a jvalue vector matching `shorty.params` (applying C default argument promotions).
inline std::vector<jvalue> decode_jni_variadic_args(const JniShorty& shorty, Aapcs64ArgCursor& cursor) {
    std::vector<jvalue> vals;
    vals.reserve(shorty.params.size());
    for (char p : shorty.params) {
        jvalue jv{};
        switch (p) {
            case 'Z':
                jv.z = static_cast<jboolean>(cursor.next_u32() != 0 ? JNI_TRUE : JNI_FALSE);
                break;
            case 'B':
                jv.b = static_cast<jbyte>(cursor.next_i32());
                break;
            case 'C':
                jv.c = static_cast<jchar>(cursor.next_u32());
                break;
            case 'S':
                jv.s = static_cast<jshort>(cursor.next_i32());
                break;
            case 'I':
                jv.i = static_cast<jint>(cursor.next_i32());
                break;
            case 'J':
                jv.j = static_cast<jlong>(cursor.next_i64());
                break;
            case 'F':
                // C default argument promotion promotes float -> double in variadic calls & va_list!
                jv.f = static_cast<jfloat>(cursor.next_f64());
                break;
            case 'D':
                jv.d = static_cast<jdouble>(cursor.next_f64());
                break;
            case 'L':
            default:
                jv.l = reinterpret_cast<jobject>(cursor.next_u64());
                break;
        }
        vals.push_back(jv);
    }
    return vals;
}

}  // namespace artlet::guest::translate
