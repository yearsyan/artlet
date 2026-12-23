#include "graphics/host_gles_dispatch.hpp"
#if defined(__APPLE__) || defined(__linux__)
#include "graphics/host_egl.hpp"
#endif
#if defined(__APPLE__)
#include <cstring>
#endif

#if !defined(_WIN32)
#include <dlfcn.h>
#endif
#if defined(__linux__)
#include <algorithm>
#include <cstdlib>
#include <link.h>
#endif

#include <string_view>
#include <unordered_set>
#include <vector>

namespace artlet::gfx {

namespace {

#if defined(__APPLE__)
using ShaderSource = void (*)(GLuint, GLsizei, const GLchar* const*, const GLint*);

// A shader can be split anywhere (including within an identifier), and each
// part can have its own explicit length. Preserve #version and line numbers.
void external_shader(ShaderSource submit, GLuint id, GLsizei count, const GLchar* const* parts,
                     const GLint* lengths) {
    if (count <= 0 || !parts || !HostGlesDispatch::emulate_external_texture())
        return submit(id, count, parts, lengths);
    std::string source;
    for (int i = 0; i < count; ++i) {
        if (!parts[i]) return submit(id, count, parts, lengths);
        source.append(parts[i], lengths && lengths[i] >= 0 ? static_cast<size_t>(lengths[i])
                                                           : std::strlen(parts[i]));
    }
    constexpr std::string_view sampler = "samplerExternalOES";
    constexpr std::string_view ext = "GL_OES_EGL_image_external";
    if (source.find(sampler) == std::string::npos && source.find(ext) == std::string::npos)
        return submit(id, count, parts, lengths);
    for (size_t pos = 0; pos < source.size();) {
        auto end = source.find('\n', pos);
        if (end == std::string::npos) end = source.size();
        std::string_view line(source.data() + pos, end - pos);
        auto token = line.find_first_not_of(" \t\r");
        if (token != line.npos && line[token] == '#' &&
            line.find("extension", token) != line.npos && line.find(ext) != line.npos) {
            source.replace(pos, line.size(), line.size(), ' ');
        }
        pos = end + 1;
    }
    auto ident = [](char c) {
        return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9');
    };
    for (size_t p = 0; (p = source.find(sampler, p)) != source.npos; ++p) {
        size_t after = p + sampler.size();
        if ((p == 0 || !ident(source[p - 1])) &&
            (after == source.size() || !ident(source[after])))
            source.replace(p, sampler.size(), "sampler2D");
    }
    const char* s = source.data();
    const GLint length = static_cast<GLint>(source.size());
    submit(id, 1, &s, &length);
}

// Each entry point needs a distinct function slot even when signatures match.
template <int Slot, typename... Args>
void* map_external_target(void* raw) {
    static auto fn = reinterpret_cast<void (*)(GLenum, Args...)>(raw);
    return reinterpret_cast<void*>(+[](GLenum target, Args... args) {
        if (target == kGlTextureExternalOes && HostGlesDispatch::emulate_external_texture())
            target = kGlTexture2D;
        fn(target, args...);
    });
}

void* external_texture_proc(std::string_view name, void* raw) {
    if (name == "glShaderSource") {
        static const auto submit = reinterpret_cast<ShaderSource>(raw);
        return reinterpret_cast<void*>(+[](GLuint id, GLsizei n, const GLchar* const* s, const GLint* l) {
            external_shader(submit, id, n, s, l);
        });
    }
    if (name == "glBindTexture") return map_external_target<0, GLuint>(raw);
    if (name == "glTexParameteri") return map_external_target<1, GLenum, GLint>(raw);
    if (name == "glTexParameterf") return map_external_target<2, GLenum, GLfloat>(raw);
    if (name == "glTexParameteriv") return map_external_target<3, GLenum, const GLint*>(raw);
    if (name == "glTexParameterfv") return map_external_target<4, GLenum, const GLfloat*>(raw);
    if (name == "glGetTexParameteriv") return map_external_target<5, GLenum, GLint*>(raw);
    if (name == "glGetTexParameterfv") return map_external_target<6, GLenum, GLfloat*>(raw);
    if (name == "glGetIntegerv") {
        static const auto query = reinterpret_cast<HostGlesDispatch::FnGetIntegerv>(raw);
        return reinterpret_cast<void*>(+[](GLenum key, GLint* result) {
            if (key == kGlTextureBindingExternalOes && HostGlesDispatch::emulate_external_texture())
                key = kGlTextureBinding2D;
            query(key, result);
        });
    }
    return raw;
}
#endif

#if defined(__linux__)
using ShaderSource = void (*)(GLuint, GLsizei, const GLchar* const*, const GLint*);

std::string_view mesa_d3d12_version() {
    const auto get = HostGlesDispatch::instance().core().getString;
    if (!get) return {};
    const auto* renderer = reinterpret_cast<const char*>(get(0x1f01));  // GL_RENDERER
    if (!renderer || !std::string_view(renderer).starts_with("D3D12 (")) return {};
    const auto* version = reinterpret_cast<const char*>(get(0x1f02));   // GL_VERSION
    if (!version) return {};
    constexpr std::string_view marker = "Mesa ";
    const std::string_view value(version);
    const auto pos = value.find(marker);
    return pos == value.npos ? std::string_view{} : value.substr(pos + marker.size());
}

// Mesa D3D12 lowers explicit-LOD shadow comparisons to point samples. For
// level-zero reads of single-level shadow maps, an implicit lookup lets the
// hardware apply the sampler's comparison filter. Leave other samplers and
// computed LODs alone. Blank tokens in place to retain source locations.
bool filter_shadow_lookups(std::string& source) {
    using View = std::string_view;
    if (source.find("sampler2DShadow") == std::string::npos ||
        source.find("textureLod") == std::string::npos) return false;
    const View src(source);
    std::vector<View> tokens;
    for (size_t i = 0; i < src.size();) {
        if (src[i] == '#' || src.substr(i, 2) == "//") {
            i = src.find('\n', i);
        } else if (src.substr(i, 2) == "/*") {
            auto end = src.find("*/", i + 2);
            if (end == View::npos) return false;
            i = end + 2;
        } else if (View(" \r\n\t\f\v").find(src[i]) != View::npos) {
            ++i;
        } else {
            constexpr View word = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.";
            auto end = src.find_first_not_of(word, i);
            if (end == i) ++end;
            tokens.push_back(src.substr(i, end - i));
            i = end;
        }
    }
    std::unordered_set<View> shadows;
    bool changed = false;
    for (size_t i = 0; i + 3 < tokens.size(); ++i) {
        if (tokens[i] == "uniform") {
            auto j = i + 1;
            if (tokens[j] == "lowp" || tokens[j] == "mediump" || tokens[j] == "highp") ++j;
            if (j + 2 < tokens.size() && tokens[j] == "sampler2DShadow" && tokens[j + 2] == ";")
                shadows.insert(tokens[j + 1]);
        }
        if (tokens[i] != "textureLod" || tokens[i + 1] != "(" ||
            !shadows.contains(tokens[i + 2]) || tokens[i + 3] != ",") continue;
        size_t j = i + 4;
        int depth = 0;
        for (; j < tokens.size(); ++j) {
            if (tokens[j] == "(") ++depth;
            if (tokens[j] == ")") {
                if (!depth) break;
                --depth;
            }
            if (tokens[j] == "," && !depth) break;
        }
        if (j + 2 >= tokens.size() || tokens[j] != "," || tokens[j + 2] != ")") continue;
        const auto lod = tokens[j + 1];
        if (lod != "0.0" && lod != "0." && lod != "0" && lod != "0.0f") continue;
        for (auto token : {tokens[i].substr(View("texture").size()), tokens[j], lod})
            std::fill_n(source.data() + (token.data() - src.data()), token.size(), ' ');
        changed = true;
    }
    return changed;
}

// Some Mesa GLSL preprocessors merge a macro's final token with the next
// identifier, e.g. OUT(vec2)value becomes "out vec2value". Preserve source
// indices, explicit lengths and line numbers while separating those tokens.
void submit_shader(ShaderSource submit, GLuint id, GLsizei count, const GLchar* const* parts,
                   const GLint* lengths) {
    if (count <= 0 || !parts) return submit(id, count, parts, lengths);
    std::vector<std::string> storage(count);
    std::vector<const GLchar*> strings(parts, parts + count);
    std::vector<GLint> sizes(count);
    bool after_paren = false;
    for (int i = 0; i < count; ++i) {
        if (!parts[i]) return submit(id, count, parts, lengths);
        const auto src = lengths && lengths[i] >= 0 ? std::string_view(parts[i], lengths[i])
                                                    : std::string_view(parts[i]);
        size_t begin = 0;
        bool changed = false;
        for (size_t j = 0; j < src.size(); ++j) {
            const char c = src[j];
            if (after_paren && (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
                storage[i].append(src.substr(begin, j - begin)).push_back(' ');
                begin = j;
                changed = true;
            }
            after_paren = c == ')';
        }
        if (changed) {
            storage[i].append(src.substr(begin));
            strings[i] = storage[i].c_str();
        }
        sizes[i] = static_cast<GLint>(changed ? storage[i].size() : src.size());
    }
    std::string joined;
    if (const auto mesa = mesa_d3d12_version(); !mesa.empty()) {
        for (int i = 0; i < count; ++i) joined.append(strings[i], sizes[i]);
        if (filter_shadow_lookups(joined)) {
            // Independently of filtering, the Mesa 23.2 D3D12 path can lose
            // geometry in multi-pass shadow scenes with shared presentation.
            if (mesa.starts_with("23.2.")) HostEglLayer::instance().prefer_pixel_swaps();
            const auto* filter = std::getenv("ARTLET_D3D12_SHADOW_FILTER");
            if (filter && std::string_view(filter) == "0")
                return submit(id, count, strings.data(), sizes.data());
            size_t offset = 0;
            for (int i = 0; i < count; ++i) {
                strings[i] = joined.data() + offset;
                offset += sizes[i];
            }
        }
    }
    submit(id, count, strings.data(), sizes.data());
}

std::unordered_set<std::string> snapshot_loaded_dsos() {
    std::unordered_set<std::string> paths;
    dl_iterate_phdr(
        [](struct dl_phdr_info* info, size_t /*size*/, void* data) -> int {
            if (info && info->dlpi_name && info->dlpi_name[0] != '\0') {
                static_cast<std::unordered_set<std::string>*>(data)->emplace(info->dlpi_name);
            }
            return 0;
        },
        &paths);
    return paths;
}

void pin_newly_loaded_dsos(const std::unordered_set<std::string>& before) {
    const auto after = snapshot_loaded_dsos();
    for (const auto& path : after) {
        if (before.find(path) != before.end()) continue;
        if (void* h = dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD | RTLD_NODELETE)) {
            dlclose(h);
        }
    }
}
#endif

}  // namespace

HostGlesDispatch& HostGlesDispatch::instance() {
    static HostGlesDispatch* s = new HostGlesDispatch();
    return *s;
}

bool HostGlesDispatch::is_loaded() const {
    std::lock_guard<std::mutex> lock(mu_);
    return loaded_;
}

bool HostGlesDispatch::ensure_loaded(std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    return load_locked(error);
}

#if defined(__APPLE__)
bool HostGlesDispatch::emulate_external_texture() {
    const auto ctx = HostEglLayer::instance().current_logical_context();
    if (!ctx) return false;
    static thread_local void* cached_context = nullptr;
    static thread_local bool fallback = false;
    if (cached_context != ctx) {
        const auto get = instance().core().getString;
        const auto* exts = get ? reinterpret_cast<const char*>(get(0x1F03)) : nullptr;
        if (!exts) return false;
        fallback = !std::strstr(exts, "GL_OES_EGL_image_external");
        cached_context = ctx;
    }
    return fallback;
}

void HostGlesDispatch::set_driver_directory(std::string directory) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!loaded_) driver_directory_ = std::move(directory);
}
#endif

bool HostGlesDispatch::load_locked(std::string* error) {
    if (loaded_) return true;
#if defined(__linux__)
    const auto before = snapshot_loaded_dsos();
    const int flags = RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE;
    egl_lib_ = dlopen("libEGL.so.1", flags);
    if (!egl_lib_) egl_lib_ = dlopen("libEGL.so", flags);
    if (!egl_lib_) {
        if (error) {
            const char* err = dlerror();
            *error = std::string("Failed to load host libEGL.so.1: ") + (err ? err : "unknown");
        }
        return false;
    }
    gles_lib_ = dlopen("libGLESv2.so.2", flags);
    if (!gles_lib_) gles_lib_ = dlopen("libGLESv2.so", flags);
    if (!gles_lib_) {
        if (error) {
            const char* err = dlerror();
            *error = std::string("Failed to load host libGLESv2.so.2: ") + (err ? err : "unknown");
        }
        return false;
    }
    pin_newly_loaded_dsos(before);
#elif defined(__APPLE__)
    if (driver_directory_.empty()) return false;
    constexpr int flags = RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE;
    egl_lib_ = dlopen((driver_directory_ + "/libEGL.dylib").c_str(), flags);
    if (egl_lib_) gles_lib_ = dlopen((driver_directory_ + "/libGLESv2.dylib").c_str(), flags);
    if (!egl_lib_ || !gles_lib_) {
        if (error) *error = dlerror();
        return false;
    }
#else
    if (error) *error = "Host EGL/GLES unavailable";
    return false;
#endif

    egl_get_proc_address_ =
        reinterpret_cast<void* (*)(const char*)>(dlsym(egl_lib_, "eglGetProcAddress"));

    auto load_gl = [&](const char* name) -> void* {
        if (void* sym = dlsym(gles_lib_, name)) return sym;
        if (egl_get_proc_address_) return egl_get_proc_address_(name);
        return nullptr;
    };

    core_.getError = reinterpret_cast<FnGetError>(load_gl("glGetError"));
    core_.getIntegerv = reinterpret_cast<FnGetIntegerv>(load_gl("glGetIntegerv"));
    core_.pixelStorei = reinterpret_cast<FnPixelStorei>(load_gl("glPixelStorei"));
    core_.bindFramebuffer = reinterpret_cast<FnBindFramebuffer>(load_gl("glBindFramebuffer"));
    core_.bindBuffer = reinterpret_cast<FnBindBuffer>(load_gl("glBindBuffer"));
    core_.getString = reinterpret_cast<FnGetString>(load_gl("glGetString"));
#if defined(__APPLE__)
    core_.genBuffers = reinterpret_cast<FnGenBuffers>(load_gl("glGenBuffers"));
    core_.deleteBuffers = reinterpret_cast<FnDeleteBuffers>(load_gl("glDeleteBuffers"));
    core_.bufferData = reinterpret_cast<FnBufferData>(load_gl("glBufferData"));
    core_.mapBufferRange = reinterpret_cast<FnMapBufferRange>(load_gl("glMapBufferRange"));
    core_.unmapBuffer = reinterpret_cast<FnUnmapBuffer>(load_gl("glUnmapBuffer"));
#endif
    core_.readBuffer = reinterpret_cast<FnReadBuffer>(load_gl("glReadBuffer"));
    core_.readPixels = reinterpret_cast<FnReadPixels>(load_gl("glReadPixels"));
    core_.finish = reinterpret_cast<FnFinish>(load_gl("glFinish"));
    core_.flush = reinterpret_cast<FnFlush>(load_gl("glFlush"));
    core_.genTextures = reinterpret_cast<FnGenTextures>(load_gl("glGenTextures"));
    core_.deleteTextures = reinterpret_cast<FnDeleteTextures>(load_gl("glDeleteTextures"));
    core_.bindTexture = reinterpret_cast<FnBindTexture>(load_gl("glBindTexture"));
    core_.texParameteri = reinterpret_cast<FnTexParameteri>(load_gl("glTexParameteri"));
    core_.texImage2D = reinterpret_cast<FnTexImage2D>(load_gl("glTexImage2D"));
    core_.texSubImage2D = reinterpret_cast<FnTexSubImage2D>(load_gl("glTexSubImage2D"));
    core_.eglImageTargetTexture2DOES = reinterpret_cast<FnEglImageTargetTexture2DOES>(
        load_gl("glEGLImageTargetTexture2DOES"));

    loaded_ = true;
    return true;

}

void* HostGlesDispatch::resolve_proc(const char* name) {
    if (!name || name[0] == '\0') return nullptr;
    std::lock_guard<std::mutex> lock(mu_);
    if (!loaded_ && !load_locked(nullptr)) {
        return nullptr;
    }
    auto it = proc_cache_.find(name);
    if (it != proc_cache_.end()) {
        return it->second;
    }
    void* sym = nullptr;
#if defined(__linux__) || defined(__APPLE__)
    if (gles_lib_) {
        sym = dlsym(gles_lib_, name);
    }
    if (!sym && egl_get_proc_address_) {
        sym = egl_get_proc_address_(name);
    }
#endif
#if defined(__linux__)
    if (sym && std::string_view(name) == "glShaderSource") {
        static const auto submit = reinterpret_cast<ShaderSource>(sym);
        sym = reinterpret_cast<void*>(+[](GLuint id, GLsizei n, const GLchar* const* s, const GLint* l) {
            submit_shader(submit, id, n, s, l);
        });
    }
#endif
#if defined(__APPLE__)
    if (sym) sym = external_texture_proc(name, sym);
#endif
    proc_cache_.emplace(name, sym);
    return sym;
}

void* HostGlesDispatch::egl_lib_handle() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!loaded_) load_locked(nullptr);
    return egl_lib_;
}

void* HostGlesDispatch::gles_lib_handle() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!loaded_) load_locked(nullptr);
    return gles_lib_;
}

const HostGlesDispatch::CoreFns& HostGlesDispatch::core() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!loaded_) load_locked(nullptr);
    return core_;
}

}  // namespace artlet::gfx
