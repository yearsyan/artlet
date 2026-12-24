#include "platform/app_paths.hpp"
#include "runtime/virtual_files_jni.hpp"

#include <algorithm>
#include <cstring>
#include <strings.h>
#include <string_view>
#include <vector>

namespace artlet::runtime::art {
namespace {
namespace paths = vfs::paths;
using OpenDatabase =
    jlong (*)(JNIEnv*, jclass, jstring, jint, jstring, jboolean, jboolean, jint, jint);
using LoadAssets = jlong (*)(JNIEnv*, jclass, jint, jstring, jint, jobject);
using AssetName = jstring (*)(JNIEnv*, jclass, jlong);
OpenDatabase open_database;
LoadAssets load_assets;
AssetName asset_path, asset_debug_name;

// ApkAssets stores the path used by the native loader. PackageParser and
// AssetManager.findCookieForPath must see the same name used to request it.
template <AssetName& getter>
jstring guest_asset_name(JNIEnv* env, jclass type, jlong handle) {
    auto value = getter(env, type, handle);
    if (!value || !paths::installed()) return value;
    const char* name = env->GetStringUTFChars(value, nullptr);
    if (!name) return nullptr;
    const auto guest = paths::guest_asset_path(name);
    env->ReleaseStringUTFChars(value, name);
    return guest.empty() ? value : env->NewStringUTF(guest.data());
}

jstring
allowed(JNIEnv* env, jstring value, paths::Intent intent, const char* exception, bool database) {
    if (!paths::installed()) return value;  // Framework bootstrap has no guest code.
    const char* text = value ? env->GetStringUTFChars(value, nullptr) : nullptr;
    if (!text) return nullptr;
    std::string path(text);
    env->ReleaseStringUTFChars(value, text);
    if (database && path == ":memory:") return value;
    auto host = paths::resolve(AT_FDCWD, path.c_str(), intent, !database);
    if (host.empty()) {
        env->ThrowNew(env->FindClass(exception), "Path outside application mounts");
        return nullptr;
    }
    return host == path ? value : env->NewStringUTF(host.c_str());
}

jlong checked_database(JNIEnv* env,
                       jclass type,
                       jstring file,
                       jint flags,
                       jstring label,
                       jboolean trace,
                       jboolean profile,
                       jint size,
                       jint count) {
    // A writable SQLite connection may also create journals and WAL sidecars.
    auto path = allowed(env, file, (flags & 1) ? paths::Intent::Read : paths::Intent::Mutate,
                        "android/database/sqlite/SQLiteCantOpenDatabaseException", true);
    return path ? open_database(env, type, path, flags, label, trace, profile, size, count) : 0;
}

jlong checked_assets(
    JNIEnv* env, jclass type, jint format, jstring file, jint flags, jobject provider) {
    auto path = allowed(env, file, paths::Intent::Read, "java/io/IOException", false);
    return path ? load_assets(env, type, format, path, flags, provider) : 0;
}

// The framework can open another database after nativeOpen. Only authorize
// literal, already resolved paths here. A parameter or SQL expression has no
// known filename at prepare time and needs a SQLite VFS to authorize later.
using Prepare = jlong (*)(JNIEnv*, jclass, jlong, jstring);
Prepare prepare;

void skip_space(std::string_view& sql) {
    for (;;) {
        auto pos = sql.find_first_not_of(" \r\n\t\f\v");
        sql.remove_prefix(std::min(pos, sql.size()));
        if (sql.starts_with("--")) {
            sql.remove_prefix(std::min(sql.find('\n'), sql.size()));
        } else if (sql.starts_with("/*")) {
            auto end = sql.find("*/", 2);
            sql.remove_prefix(end == sql.npos ? sql.size() : end + 2);
        } else if (sql.starts_with("\xef\xbb\xbf")) {
            sql.remove_prefix(3);
        } else {
            return;
        }
    }
}

bool keyword(std::string_view& sql, std::string_view word) {
    skip_space(sql);
    if (sql.size() < word.size() || strncasecmp(sql.data(), word.data(), word.size())) return false;
    sql.remove_prefix(word.size());
    return true;
}

bool authorize_statement(std::string_view original, std::string& rewritten) {
    std::string_view sql = original;
    skip_space(sql);
    while (sql.starts_with(';')) {
        sql.remove_prefix(1);
        skip_space(sql);
    }
    bool attach = keyword(sql, "ATTACH");
    if (attach) {
        keyword(sql, "DATABASE");
    } else if (keyword(sql, "VACUUM")) {
        if (!keyword(sql, "MAIN")) keyword(sql, "TEMP");
        skip_space(sql);
        if (sql.empty() || sql.front() == ';') return true;
        if (!keyword(sql, "INTO")) return false;
    } else {
        return true;
    }

    skip_space(sql);
    if (!sql.starts_with('\'')) return false;
    sql.remove_prefix(1);
    const size_t literal_start = static_cast<size_t>(sql.data() - original.data());
    size_t end = sql.find('\'');
    if (end == sql.npos) return false;
    const size_t literal_end = literal_start + end;
    std::string path(sql.substr(0, end));
    sql.remove_prefix(end + 1);
    skip_space(sql);
    if (attach ? !keyword(sql, "AS") : !sql.empty() && sql.front() != ';') return false;
    if (attach && path == ":memory:") return true;
    if (!path.starts_with('/')) return false;
    auto host = paths::resolve(AT_FDCWD, path.c_str(), paths::Intent::Mutate);
    if (host.empty()) return false;
    if (host != path) {
        rewritten.reserve(original.size() + host.size());
        rewritten.append(original.substr(0, literal_start));
        for (char ch : host) {
            if (ch == '\'') rewritten.push_back('\'');
            rewritten.push_back(ch);
        }
        rewritten.append(original.substr(literal_end));
    }
    return true;
}

jlong checked_prepare(JNIEnv* env, jclass cls, jlong connection, jstring sql) {
    jstring effective = sql;
    jstring owned = nullptr;
    if (paths::installed() && sql) {
        auto text = env->GetStringUTFChars(sql, nullptr);
        if (!text) return 0;
        std::string rewritten;
        bool ok = authorize_statement(text, rewritten);
        env->ReleaseStringUTFChars(sql, text);
        if (!ok) {
            env->ThrowNew(env->FindClass("android/database/sqlite/SQLiteException"),
                          "Cannot authorize a secondary database path");
            return 0;
        }
        if (!rewritten.empty()) {
            owned = env->NewStringUTF(rewritten.c_str());
            if (!owned) return 0;
            effective = owned;
        }
    }
    jlong stmt = prepare(env, cls, connection, effective);
    if (owned) env->DeleteLocalRef(owned);
    return stmt;
}

// The framework registers these functions by address. They are private symbols
// and cannot be looked up with dlsym. Decorate only known signatures
// during the synchronous JNI_OnLoad on this thread, preserving the real ABI.
thread_local decltype(JNIEnv::functions) original;
jint JNICALL register_paths(JNIEnv* env, jclass type, const JNINativeMethod* methods, jint count) {
    std::vector<JNINativeMethod> copy;
    for (int i = 0; i < count; ++i) {
        std::string_view key = methods[i].name, sig = methods[i].signature;
        void* replacement = nullptr;
        if (key == "nativeOpen" && sig == "(Ljava/lang/String;ILjava/lang/String;ZZII)J") {
            open_database = reinterpret_cast<OpenDatabase>(methods[i].fnPtr);
            replacement = reinterpret_cast<void*>(&checked_database);
        } else if (key == "nativePrepareStatement" && sig == "(JLjava/lang/String;)J") {
            prepare = reinterpret_cast<Prepare>(methods[i].fnPtr);
            replacement = reinterpret_cast<void*>(&checked_prepare);
        } else if (key == "nativeLoad" &&
                   sig == "(ILjava/lang/String;ILandroid/content/res/loader/AssetsProvider;)J") {
            load_assets = reinterpret_cast<LoadAssets>(methods[i].fnPtr);
            replacement = reinterpret_cast<void*>(&checked_assets);
        } else if (key == "nativeGetAssetPath" && sig == "(J)Ljava/lang/String;") {
            asset_path = reinterpret_cast<AssetName>(methods[i].fnPtr);
            replacement = reinterpret_cast<void*>(&guest_asset_name<asset_path>);
        } else if (key == "nativeGetDebugName" && sig == "(J)Ljava/lang/String;") {
            asset_debug_name = reinterpret_cast<AssetName>(methods[i].fnPtr);
            replacement = reinterpret_cast<void*>(&guest_asset_name<asset_debug_name>);
        }
        if (replacement) {
            if (copy.empty()) copy.assign(methods, methods + count);
            copy[i].fnPtr = replacement;
        }
    }
    return original->RegisterNatives(env, type, copy.empty() ? methods : copy.data(), count);
}
}  // namespace

jint load_framework_paths(JNIEnv* env, JavaVM* vm, jint (*on_load)(JavaVM*, void*)) {
    auto table = *env->functions;
    table.RegisterNatives = &register_paths;
    original = env->functions;
    env->functions = &table;
    auto version = on_load(vm, nullptr);
    env->functions = original;
    original = nullptr;
    return version;
}
}  // namespace artlet::runtime::art
