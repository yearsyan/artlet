#include "guest/ndk/opensl.hpp"
#include "platform/app_paths.hpp"
#include "platform/resource_limits.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <strings.h>
#include <unistd.h>

namespace artlet::guest::sl {
namespace {
struct Uri { uint32_t type; const char* text; };
struct AndroidFd { uint32_t type; int fd; int64_t offset, length; };
static_assert(sizeof(Uri) == 16 && sizeof(AndroidFd) == 24);

int hex(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

Result open_uri(Media& media, const char* text) {
    if (!text || !*text || strnlen(text, 8193) > 8192) return Invalid;
    std::string_view uri(text);
    if (!strncasecmp(text, "http://", 7)) {
        media.url = uri;
        return Ok;
    }
    std::string path;
    if (uri.front() == '/') {
        path = uri; // Raw Android paths may contain literal '%' and '#'.
    } else {
        if (strncasecmp(text, "file:", 5)) return Content;
        uri.remove_prefix(5);
        if (uri.starts_with("//")) {
            uri.remove_prefix(2);
            auto authority = uri.substr(0, uri.find('/'));
            if (!authority.empty() && (authority.size() != 9 ||
                strncasecmp(authority.data(), "localhost", 9))) return Denied;
            uri.remove_prefix(authority.size());
        }
        if (uri.empty() || uri.front() != '/') return Invalid;
        uri = uri.substr(0, uri.find_first_of("?#"));
        for (size_t i = 0; i < uri.size(); ++i) {
            if (uri[i] != '%') path += uri[i];
            else {
                if (i + 2 >= uri.size()) return Invalid;
                int hi = hex(uri[i + 1]), lo = hex(uri[i + 2]);
                if (hi < 0 || lo < 0 || !(hi | lo)) return Invalid;
                path += char(hi * 16 + lo);
                i += 2;
            }
        }
    }
    media.fd = vfs::open_at(AT_FDCWD, path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK, 0);
    if (media.fd < 0) {
        if (errno == EACCES || errno == EPERM) return Denied;
        return errno == ENOENT ? NotFound : Io;
    }
    return Ok;
}

Result set_position(Handle self, uint32_t ms, uint32_t mode) {
    if ((mode != 1 && mode != 2) || ms == Unknown) return Invalid;
    auto& a = *self->owner;
    Lock lock(a.mutex);
    if (a.closing || a.lost) return Lost;
    a.seek(std::min(ms, a.media->duration));
    return Ok;
}

Result set_loop(Handle self, uint32_t on, uint32_t start, uint32_t end) {
    if (start >= end) return Invalid;
    auto& a = *self->owner;
    if (a.decode_only() || start || end != Unknown) return Unsupported;
    Lock lock(a.mutex);
    a.media->loop = !!on;
    return Ok;
}

Result get_loop(Handle self, uint32_t* on, uint32_t* start, uint32_t* end) {
    if (!on || !start || !end) return Invalid;
    auto& a = *self->owner;
    Lock lock(a.mutex);
    *on = a.media->loop;
    *start = 0;
    *end = Unknown;
    return Ok;
}
} // namespace

Media::~Media() {
    decoder.reset();
    if (fd >= 0) ::close(fd);
}

Result AudioObject::configure_media(const Data& source, const Data* sink) {
    if (!ARTLET_AUDIO_DECODING) return Unsupported;
    if (!source.pcm || source.pcm->type != 1) return Content; // SL_DATAFORMAT_MIME
    media = std::make_unique<Media>();
    auto& m = *media;
    if (sink) {
        if (auto error = configure(*sink)) return error;
        m.decode_only = true;
        m.sink = *sink->pcm;
    } else {
        hz = 48000;
        channels = 2;
        frame_bytes = device_bytes = 4;
    }

    if (source.locator->type == CompressedLocator) {
        struct Mime { uint32_t type; const char* name; uint32_t container; };
        const auto& mime = *reinterpret_cast<const Mime*>(source.pcm);
        if (!sink || !mime.name || strcasecmp(mime.name, "audio/vnd.android.aac-adts") ||
            mime.container != 2) return Content;
        if (!source.locator->count || source.locator->count > 255) return Invalid;
        m.encoded = std::make_unique<EncodedQueue>();
        m.encoded->capacity = source.locator->count;
        return Ok;
    }
    if (source.locator->type == UriLocator) {
        if (auto error = open_uri(m, reinterpret_cast<const Uri*>(source.locator)->text))
            return error;
        if (!m.url.empty()) return Ok;
    } else {
        auto& loc = *reinterpret_cast<const AndroidFd*>(source.locator);
        if (loc.offset < 0 || loc.length < -1 || loc.length == 0) return Invalid;
        m.start = loc.offset;
        m.length = loc.length;
        m.fd = resource_limits::control(loc.fd, F_DUPFD_CLOEXEC, 3);
        if (m.fd < 0) return errno == EBADF ? Invalid : Resource;
    }
    // Validate the duplicated handle, including its inode, before the caller
    // can close/reuse the original. Never consume the shared file position.
    struct stat st{};
    int mode = fcntl(m.fd, F_GETFL);
    if (mode < 0 || (mode & O_ACCMODE) == O_WRONLY ||
        vfs::paths::readable_file_path(m.fd, false).empty()) return Denied;
    if (fstat(m.fd, &st) != 0) return Io;
    if (m.start > st.st_size || m.length > st.st_size - m.start) return Invalid;
    if (m.length == -1) m.length = st.st_size - m.start;
    return m.length ? Ok : Corrupt;
}

void AudioObject::seek(uint32_t ms) {
    // Streaming input is not rewindable. Stop freezes the input queue;
    // Clear on the Android source queue starts a new decoder.
    if (!media->encoded) media->seek_to = ms;
    media->ended = false;
    if (output) output->clear();
    if (!decode_only()) {
        buffers.clear();
        pending = 0;
    } else if (!buffers.empty()) {
        // Keep ownership of empty destination buffers across Stop/Seek.
        pending += buffers.front().offset;
        buffers.front().offset = 0;
    }
    position = uint64_t(ms) * hz / 1000;
    moving = false;
    ++generation;
    cv.notify_one();
}

Result Media::read(const AudioObject& a, uint32_t seek) {
    try {
        if (!decoder) {
            if (!url.empty()) {
                if (fd < 0) fd = fetch_audio(url);
                struct stat st{};
                if (fd < 0) return fd == -2 ? Denied : Io;
                if (fstat(fd, &st) || !S_ISREG(st.st_mode) || !st.st_size) return Io;
                length = st.st_size;
            }
            pcm.resize(size_t(4096) * a.device_bytes);
            decoder = audio::Decoder::open(fd, start, length, a.hz, a.channels, a.format);
            if (!decoder) return Content;
            if (seek == 0) seek = Unknown;
        }
        if (seek != Unknown && !decoder->seek(seek)) return Io;
        int n = decoder->read(pcm.data(), 4096);
        if (n < 0) return Corrupt;
        available = uint32_t(n);
        offset = 0;
        eof = !n;
        return Ok;
    } catch (const std::bad_alloc&) {
        return NoMemory;
    }
}

void install_seek(Dispatch& dispatch, const AudioMethod& method) {
    auto& t = dispatch.tables[Seek];
    t[0] = method(reinterpret_cast<void*>(&set_position));
    t[1] = method(reinterpret_cast<void*>(&set_loop));
    t[2] = method(reinterpret_cast<void*>(&get_loop));
}
} // namespace artlet::guest::sl
