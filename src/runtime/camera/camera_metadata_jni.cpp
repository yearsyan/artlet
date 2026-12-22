#include "runtime/camera/camera_metadata.hpp"

#include "runtime/capability_jni.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace artlet::runtime::art::camera {
namespace {

constexpr uint32_t kMetadataParcelMagic = 0x434d5031u;  // "CMP1"
constexpr uint32_t kMetadataParcelVersion = 1u;
constexpr uint32_t kMaxParcelEntries = 4096u;
constexpr size_t kMaxParcelEntryBytes = 4u * 1024u * 1024u;
constexpr size_t kMaxParcelTotalBytes = 16u * 1024u * 1024u;

struct ManagedStore {
    std::mutex mu;
    MetadataStore store;
};

std::mutex g_registry_mu;
std::unordered_map<jlong, std::shared_ptr<ManagedStore>> g_stores;
std::atomic<uint64_t> g_next_handle{1};

jlong register_store(std::shared_ptr<ManagedStore> store) {
    const jlong handle = static_cast<jlong>(g_next_handle.fetch_add(1, std::memory_order_relaxed));
    std::lock_guard<std::mutex> lock(g_registry_mu);
    g_stores.emplace(handle, std::move(store));
    return handle;
}

std::shared_ptr<ManagedStore> find_store(jlong handle) {
    if (handle <= 0) return nullptr;
    std::lock_guard<std::mutex> lock(g_registry_mu);
    auto it = g_stores.find(handle);
    return it != g_stores.end() ? it->second : nullptr;
}

void throw_exception(JNIEnv* env, const char* cls_name, const char* msg) {
    if (!env) return;
    jclass cls = env->FindClass(cls_name);
    if (cls) {
        env->ThrowNew(cls, msg ? msg : "");
        env->DeleteLocalRef(cls);
    }
}

void throw_illegal_arg(JNIEnv* env, const char* msg) {
    throw_exception(env, "java/lang/IllegalArgumentException", msg);
}

void throw_illegal_state(JNIEnv* env, const char* msg) {
    throw_exception(env, "java/lang/IllegalStateException", msg);
}

std::string jstring_to_std(JNIEnv* env, jstring s) {
    if (!env || !s) return {};
    const char* utf = env->GetStringUTFChars(s, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(s, utf);
    return out;
}

jlong native_allocate(JNIEnv*, jclass) {
    return register_store(std::make_shared<ManagedStore>());
}

jlong native_allocate_copy(JNIEnv* env, jclass, jlong src_ptr) {
    auto src = find_store(src_ptr);
    if (!src) {
        throw_illegal_state(env, "CameraMetadataNative source pointer is closed");
        return 0;
    }
    auto copy = std::make_shared<ManagedStore>();
    {
        std::lock_guard<std::mutex> lock(src->mu);
        copy->store = src->store;
    }
    return register_store(std::move(copy));
}

void native_close(JNIEnv*, jclass, jlong ptr) {
    if (ptr <= 0) return;
    std::shared_ptr<ManagedStore> removed;
    {
        std::lock_guard<std::mutex> lock(g_registry_mu);
        auto it = g_stores.find(ptr);
        if (it != g_stores.end()) {
            removed = std::move(it->second);
            g_stores.erase(it);
        }
    }
}

void native_swap(JNIEnv* env, jclass, jlong a_ptr, jlong b_ptr) {
    if (a_ptr == b_ptr) return;
    auto a = find_store(a_ptr);
    auto b = find_store(b_ptr);
    if (!a || !b) {
        throw_illegal_state(env, "CameraMetadataNative pointer is closed");
        return;
    }
    std::scoped_lock lock(a->mu, b->mu);
    std::swap(a->store, b->store);
}

void native_update(JNIEnv* env, jclass, jlong dst_ptr, jlong src_ptr) {
    if (dst_ptr == src_ptr) return;
    auto dst = find_store(dst_ptr);
    auto src = find_store(src_ptr);
    if (!dst || !src) {
        throw_illegal_state(env, "CameraMetadataNative pointer is closed");
        return;
    }
    std::scoped_lock lock(dst->mu, src->mu);
    for (const auto& [tag, bytes] : src->store.entries) {
        dst->store.entries[tag] = bytes;
    }
}

jboolean native_is_empty(JNIEnv*, jclass, jlong ptr) {
    auto s = find_store(ptr);
    if (!s) return JNI_TRUE;
    std::lock_guard<std::mutex> lock(s->mu);
    return s->store.entries.empty() ? JNI_TRUE : JNI_FALSE;
}

jint native_get_entry_count(JNIEnv*, jclass, jlong ptr) {
    auto s = find_store(ptr);
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(s->mu);
    return static_cast<jint>(s->store.entries.size());
}

jlong native_get_buffer_size(JNIEnv*, jclass, jlong ptr) {
    auto s = find_store(ptr);
    if (!s) return 0;
    std::lock_guard<std::mutex> lock(s->mu);
    return static_cast<jlong>(s->store.estimated_buffer_size());
}

jint lookup_tag_impl(JNIEnv* env, jstring key_name) {
    if (!key_name) {
        throw_exception(env, "java/lang/NullPointerException", "keyName was null");
        return 0;
    }
    const std::string name = jstring_to_std(env, key_name);
    const TagDefinition* def = find_tag_by_name(name);
    if (!def) {
        const std::string msg = "Could not find tag for key '" + name + "'";
        throw_illegal_arg(env, msg.c_str());
        return 0;
    }
    return static_cast<jint>(def->tag);
}

jint native_get_tag_from_key(JNIEnv* env, jclass, jstring key_name, jlong /*vendor_id*/) {
    return lookup_tag_impl(env, key_name);
}

jint native_get_tag_from_key_local(JNIEnv* env, jclass, jlong /*ptr*/, jstring key_name) {
    return lookup_tag_impl(env, key_name);
}

jint lookup_type_impl(JNIEnv* env, jint tag) {
    const TagDefinition* def = find_tag_by_id(static_cast<uint32_t>(tag));
    if (!def) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Tag 0x%08x has unknown type", static_cast<uint32_t>(tag));
        throw_illegal_arg(env, buf);
        return -1;
    }
    return static_cast<jint>(def->type);
}

jint native_get_type_from_tag(JNIEnv* env, jclass, jint tag, jlong /*vendor_id*/) {
    return lookup_type_impl(env, tag);
}

jint native_get_type_from_tag_local(JNIEnv* env, jclass, jlong /*ptr*/, jint tag) {
    return lookup_type_impl(env, tag);
}

jbyteArray native_read_values(JNIEnv* env, jclass, jint tag, jlong ptr) {
    auto s = find_store(ptr);
    if (!s) {
        throw_illegal_state(env, "CameraMetadataNative pointer is closed");
        return nullptr;
    }
    std::vector<uint8_t> bytes;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        auto it = s->store.entries.find(static_cast<uint32_t>(tag));
        if (it == s->store.entries.end()) {
            return nullptr;
        }
        bytes = it->second;
    }
    jbyteArray out = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (!out) return nullptr;
    if (!bytes.empty()) {
        env->SetByteArrayRegion(out, 0, static_cast<jsize>(bytes.size()),
                                reinterpret_cast<const jbyte*>(bytes.data()));
    }
    return out;
}

void native_write_values(JNIEnv* env, jclass, jint tag, jbyteArray src, jlong ptr) {
    auto s = find_store(ptr);
    if (!s) {
        throw_illegal_state(env, "CameraMetadataNative pointer is closed");
        return;
    }
    const uint32_t utag = static_cast<uint32_t>(tag);
    if (!src) {
        std::lock_guard<std::mutex> lock(s->mu);
        s->store.entries.erase(utag);
        return;
    }
    const TagDefinition* def = find_tag_by_id(utag);
    if (!def) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Cannot write unknown metadata tag 0x%08x", utag);
        throw_illegal_arg(env, buf);
        return;
    }
    const jsize len = env->GetArrayLength(src);
    if (len < 0) {
        throw_illegal_arg(env, "Negative metadata byte length");
        return;
    }
    const size_t elem_size = metadata_type_element_size(def->type);
    if (elem_size == 0 || (static_cast<size_t>(len) % elem_size) != 0) {
        throw_illegal_arg(env, "Metadata byte length is not aligned to native tag type");
        return;
    }
    if (static_cast<size_t>(len) > kMaxParcelEntryBytes) {
        throw_illegal_arg(env, "Metadata entry exceeds maximum size");
        return;
    }
    std::vector<uint8_t> copy(static_cast<size_t>(len));
    if (len > 0) {
        env->GetByteArrayRegion(src, 0, len, reinterpret_cast<jbyte*>(copy.data()));
        if (env->ExceptionCheck()) return;
    }
    std::lock_guard<std::mutex> lock(s->mu);
    s->store.entries[utag] = std::move(copy);
}

void native_set_vendor_id(JNIEnv*, jclass, jlong ptr, jlong vendor_id) {
    auto s = find_store(ptr);
    if (!s) return;
    std::lock_guard<std::mutex> lock(s->mu);
    s->store.vendor_id = static_cast<int64_t>(vendor_id);
}

jobject native_get_all_vendor_keys(JNIEnv* env, jclass, jlong /*ptr*/, jclass key_cls) {
    if (!key_cls) {
        throw_exception(env, "java/lang/NullPointerException", "keyClass must not be null");
        return nullptr;
    }
    jclass list_cls = env->FindClass("java/util/ArrayList");
    if (!list_cls) return nullptr;
    jmethodID ctor = env->GetMethodID(list_cls, "<init>", "()V");
    jobject list = ctor ? env->NewObject(list_cls, ctor) : nullptr;
    env->DeleteLocalRef(list_cls);
    return list;
}

jint native_setup_global_vendor_tag_descriptor(JNIEnv*, jclass) {
    return 0;  // OK; no vendor tags on virtual camera.
}

void native_write_to_parcel(JNIEnv* env, jclass, jobject parcel, jlong ptr) {
    if (!parcel) {
        throw_exception(env, "java/lang/NullPointerException", "dest parcel must not be null");
        return;
    }
    auto s = find_store(ptr);
    if (!s) {
        throw_illegal_state(env, "CameraMetadataNative pointer is closed");
        return;
    }
    MetadataStore snapshot;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        snapshot = s->store;
    }
    jclass p_cls = env->GetObjectClass(parcel);
    if (!p_cls) return;
    jmethodID write_int = env->GetMethodID(p_cls, "writeInt", "(I)V");
    jmethodID write_long = env->GetMethodID(p_cls, "writeLong", "(J)V");
    jmethodID write_bytes = env->GetMethodID(p_cls, "writeByteArray", "([B)V");
    env->DeleteLocalRef(p_cls);
    if (!write_int || !write_long || !write_bytes) return;

    env->CallVoidMethod(parcel, write_int, static_cast<jint>(kMetadataParcelMagic));
    env->CallVoidMethod(parcel, write_int, static_cast<jint>(kMetadataParcelVersion));
    env->CallVoidMethod(parcel, write_long, static_cast<jlong>(snapshot.vendor_id));
    env->CallVoidMethod(parcel, write_int, static_cast<jint>(snapshot.entries.size()));
    if (env->ExceptionCheck()) return;

    for (const auto& [tag, bytes] : snapshot.entries) {
        env->CallVoidMethod(parcel, write_int, static_cast<jint>(tag));
        jbyteArray arr = env->NewByteArray(static_cast<jsize>(bytes.size()));
        if (!arr) return;
        if (!bytes.empty()) {
            env->SetByteArrayRegion(arr, 0, static_cast<jsize>(bytes.size()),
                                    reinterpret_cast<const jbyte*>(bytes.data()));
        }
        env->CallVoidMethod(parcel, write_bytes, arr);
        env->DeleteLocalRef(arr);
        if (env->ExceptionCheck()) return;
    }
}

void native_read_from_parcel(JNIEnv* env, jclass, jobject parcel, jlong ptr) {
    if (!parcel) {
        throw_exception(env, "java/lang/NullPointerException", "source parcel must not be null");
        return;
    }
    auto s = find_store(ptr);
    if (!s) {
        throw_illegal_state(env, "CameraMetadataNative pointer is closed");
        return;
    }
    jclass p_cls = env->GetObjectClass(parcel);
    if (!p_cls) return;
    jmethodID read_int = env->GetMethodID(p_cls, "readInt", "()I");
    jmethodID read_long = env->GetMethodID(p_cls, "readLong", "()J");
    jmethodID read_bytes = env->GetMethodID(p_cls, "createByteArray", "()[B");
    env->DeleteLocalRef(p_cls);
    if (!read_int || !read_long || !read_bytes) return;

    const uint32_t magic = static_cast<uint32_t>(env->CallIntMethod(parcel, read_int));
    const uint32_t version = static_cast<uint32_t>(env->CallIntMethod(parcel, read_int));
    if (env->ExceptionCheck()) return;
    if (magic != kMetadataParcelMagic || version != kMetadataParcelVersion) {
        throw_exception(env, "android/os/BadParcelableException",
                        "Invalid CameraMetadataNative parcel header");
        return;
    }
    const int64_t vendor_id = static_cast<int64_t>(env->CallLongMethod(parcel, read_long));
    const jint raw_count = env->CallIntMethod(parcel, read_int);
    if (env->ExceptionCheck()) return;
    if (raw_count < 0 || static_cast<uint32_t>(raw_count) > kMaxParcelEntries) {
        throw_exception(env, "android/os/BadParcelableException",
                        "CameraMetadataNative parcel entry count out of bounds");
        return;
    }

    MetadataStore parsed;
    parsed.vendor_id = vendor_id;
    size_t total_bytes = 0;
    for (jint i = 0; i < raw_count; ++i) {
        const uint32_t tag = static_cast<uint32_t>(env->CallIntMethod(parcel, read_int));
        auto arr = static_cast<jbyteArray>(env->CallObjectMethod(parcel, read_bytes));
        if (env->ExceptionCheck()) return;
        const TagDefinition* def = find_tag_by_id(tag);
        if (!def || !arr) {
            if (arr) env->DeleteLocalRef(arr);
            throw_exception(env, "android/os/BadParcelableException",
                            "CameraMetadataNative parcel contains unknown or null tag entry");
            return;
        }
        const jsize len = env->GetArrayLength(arr);
        const size_t elem_size = metadata_type_element_size(def->type);
        if (len < 0 || static_cast<size_t>(len) > kMaxParcelEntryBytes ||
            elem_size == 0 || (static_cast<size_t>(len) % elem_size) != 0 ||
            total_bytes + static_cast<size_t>(len) > kMaxParcelTotalBytes) {
            env->DeleteLocalRef(arr);
            throw_exception(env, "android/os/BadParcelableException",
                            "CameraMetadataNative parcel entry size invalid");
            return;
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(len));
        if (len > 0) {
            env->GetByteArrayRegion(arr, 0, len, reinterpret_cast<jbyte*>(bytes.data()));
        }
        env->DeleteLocalRef(arr);
        if (env->ExceptionCheck()) return;
        total_bytes += bytes.size();
        parsed.entries[tag] = std::move(bytes);
    }

    std::lock_guard<std::mutex> lock(s->mu);
    s->store = std::move(parsed);
}

void native_dump(JNIEnv*, jclass, jlong ptr) {
    auto s = find_store(ptr);
    if (!s) return;
    std::lock_guard<std::mutex> lock(s->mu);
    std::fprintf(stderr, "[Artlet][CameraMetadata] entries=%zu\n", s->store.entries.size());
}

}  // namespace

bool register_camera_metadata_jni(JNIEnv* env, std::string* error) {
    using capabilities::install;
    using capabilities::method;
    const JNINativeMethod methods[] = {
        method("nativeAllocate", "()J", native_allocate),
        method("nativeAllocateCopy", "(J)J", native_allocate_copy),
        method("nativeClose", "(J)V", native_close),
        method("nativeDump", "(J)V", native_dump),
        method("nativeGetAllVendorKeys", "(JLjava/lang/Class;)Ljava/util/ArrayList;",
               native_get_all_vendor_keys),
        method("nativeGetBufferSize", "(J)J", native_get_buffer_size),
        method("nativeGetEntryCount", "(J)I", native_get_entry_count),
        method("nativeGetTagFromKey", "(Ljava/lang/String;J)I", native_get_tag_from_key),
        method("nativeGetTagFromKeyLocal", "(JLjava/lang/String;)I", native_get_tag_from_key_local),
        method("nativeGetTypeFromTag", "(IJ)I", native_get_type_from_tag),
        method("nativeGetTypeFromTagLocal", "(JI)I", native_get_type_from_tag_local),
        method("nativeIsEmpty", "(J)Z", native_is_empty),
        method("nativeReadFromParcel", "(Landroid/os/Parcel;J)V", native_read_from_parcel),
        method("nativeReadValues", "(IJ)[B", native_read_values),
        method("nativeSetVendorId", "(JJ)V", native_set_vendor_id),
        method("nativeSetupGlobalVendorTagDescriptor", "()I",
               native_setup_global_vendor_tag_descriptor),
        method("nativeSwap", "(JJ)V", native_swap),
        method("nativeUpdate", "(JJ)V", native_update),
        method("nativeWriteToParcel", "(Landroid/os/Parcel;J)V", native_write_to_parcel),
        method("nativeWriteValues", "(I[BJ)V", native_write_values),
    };
    return install(env, error, "android/hardware/camera2/impl/CameraMetadataNative", methods);
}

void shutdown_camera_metadata_jni() {
    std::lock_guard<std::mutex> lock(g_registry_mu);
    g_stores.clear();
}

}  // namespace artlet::runtime::art::camera
