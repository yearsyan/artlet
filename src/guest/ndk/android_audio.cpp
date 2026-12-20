#include "guest/ndk/opensl.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <new>

namespace artlet::guest::sl {
namespace {
// Registration for a second guest ABI must not retarget live handles.
std::mutex registry_mutex;
std::shared_ptr<const Dispatch> registry[2];

constexpr uint32_t bit(Id id) { return 1u << id; }
uint32_t implicit(Kind kind) {
    uint32_t common = bit(Object) | bit(Dynamic);
    switch (kind) {
        case Kind::Engine: return common | bit(Engine);
        case Kind::Mix: return common | bit(Mix);
        case Kind::Player: return common | bit(Play);
        case Kind::Recorder: return common | bit(Record);
    }
    return 0;
}

uint32_t supported(Kind kind) {
    auto mask = implicit(kind);
    if (kind == Kind::Player)
        mask |= bit(Queue) | bit(Simple) | bit(Config) | bit(Volume) | bit(MuteSolo) |
                bit(Rate) | bit(Prefetch);
#if ARTLET_AUDIO_DECODING
    if (kind == Kind::Player) mask |= bit(Seek) | bit(Metadata) | bit(Compressed);
#endif
    if (kind == Kind::Recorder) mask |= bit(Simple) | bit(Config);
    return mask;
}

Result num_interfaces(Handle, Kind kind, uint32_t* count) {
    if (!count) return Invalid;
    *count = std::popcount(supported(kind));
    return *count ? Ok : Unsupported;
}
Result nth_interface(Handle, Kind kind, uint32_t index, Iid* out) {
    if (!out) return Invalid;
    *out = nullptr;
    uint32_t mask = supported(kind);
    if (!mask) return Unsupported;
    if (index >= uint32_t(std::popcount(mask))) return Invalid;
    for (uint32_t i = 0; i < index; ++i) mask &= mask - 1;
    *out = identifier(Id(std::countr_zero(mask)));
    return Ok;
}

Result publish(Handle* out, const std::shared_ptr<const Dispatch>& dispatch, Kind kind,
               uint32_t n, const Iid* ids, const uint32_t* required, const Data* queue = nullptr,
               const Data* media = nullptr) {
    if (n && (!ids || !required)) return Invalid;
    auto enabled = implicit(kind);
    auto allowed = supported(kind);
    bool encoded = media && media->locator->type == CompressedLocator;
    if (!media || !queue) allowed &= ~bit(Metadata);
    if (!encoded) allowed &= ~bit(Compressed);
    if (!media || encoded) allowed &= ~bit(Seek);
    if (media && queue) allowed &= ~(bit(Queue) | bit(Volume) | bit(MuteSolo) | bit(Rate));
    if (media && !queue) allowed &= ~(bit(Simple) | bit(Queue));
    for (uint32_t i = 0; i < n; ++i) {
        if (!ids[i]) return Invalid;
        auto id = identify(ids[i]);
        if (allowed & bit(id)) enabled |= bit(id);
        else if (required[i]) return Unsupported;
    }
    // Android exposes both names for a PCM player's buffer queue.
    if (!media && kind == Kind::Player && (enabled & (bit(Simple) | bit(Queue))))
        enabled |= bit(Simple) | bit(Queue);
    try {
        auto obj = std::make_unique<AudioObject>(kind, dispatch);
        obj->enabled = enabled;
        if (media) {
            if (Result result = obj->configure_media(*media, queue)) return result;
        } else if (queue) {
            if (Result result = obj->configure(*queue)) return result;
        }
        *out = &obj.release()->handles[Object];
        return Ok;
    } catch (const std::bad_alloc&) {
        return NoMemory;
    }
}

struct Option { uint32_t feature, value; };
template<AudioAbi Abi>
Result create_engine(Handle* out, uint32_t count, const Option* options,
                     uint32_t n, const Iid* ids, const uint32_t* required) {
    if (!out) return Invalid;
    *out = nullptr;
    if (count && !options) return Invalid;
    for (uint32_t i = 0; i < count; ++i) {
        if (options[i].feature != 1 && options[i].feature != 2) return Invalid;
    }
    std::lock_guard lock(registry_mutex);
    return publish(out, registry[unsigned(Abi)], Kind::Engine, n, ids, required);
}

Result create_mix(Handle self, Handle* out, uint32_t n, const Iid* ids, const uint32_t* required) {
    if (!out) return Invalid;
    *out = nullptr;
    return publish(out, self->owner->dispatch, Kind::Mix, n, ids, required);
}

template<Kind K>
Result create_stream(Handle self, Handle* out, const Data* source, const Data* sink,
                     uint32_t n, const Iid* ids, const uint32_t* required) {
    if (!out) return Invalid;
    *out = nullptr;
    if (!source || !source->locator || !sink || !sink->locator) return Invalid;
    if constexpr (K == Kind::Player) {
        bool media = source->locator->type == UriLocator || source->locator->type == FdLocator ||
                     source->locator->type == CompressedLocator;
        if (media && sink->locator->type == SimpleLocator)
            return publish(out, self->owner->dispatch, K, n, ids, required, sink, source);
        if (sink->locator->type != 4) return Unsupported; // OUTPUTMIX
        struct MixLocator { uint32_t type; Handle object; };
        auto mix = reinterpret_cast<const MixLocator*>(sink->locator)->object;
        if (!mix || mix->owner->kind != Kind::Mix) return Invalid;
        if (!mix->owner->realized) return Precondition;
        if (media) return publish(out, self->owner->dispatch, K, n, ids, required, nullptr, source);
    } else {
        if (source->locator->type != 3) return Unsupported; // IODEVICE
        struct Device { uint32_t type, device, id; Handle object; };
        const auto& mic = *reinterpret_cast<const Device*>(source->locator);
        if (mic.device != 1 || mic.id != UINT32_MAX || mic.object) return Content;
    }
    return publish(out, self->owner->dispatch, K, n, ids, required,
                   K == Kind::Player ? source : sink);
}

Result realize(Handle self, uint32_t async) {
    if (async) return Unsupported;
    auto& a = *self->owner;
    Lock lock(a.mutex);
    if (a.realized) return a.kind == Kind::Engine ? Ok : Precondition;
    if (a.kind == Kind::Player || a.recorder()) {
        if (auto result = a.open()) return result;
    }
    a.realized = true;
    return Ok;
}

Result query(Handle self, Iid iid, Handle* out) {
    if (!out) return Invalid;
    *out = nullptr;
    if (!iid) return Invalid;
    auto& a = *self->owner;
    auto id = identify(iid);
    Lock lock(a.mutex);
    if (!(supported(a.kind) & bit(id))) return Unsupported;
    if (!a.realized && id != Object && id != Config) return Precondition;
    if (!(a.enabled & bit(id)) || (id == MuteSolo && a.channels == 1)) return Unsupported;
    *out = &a.handles[id];
    return Ok;
}

void destroy(Handle self) {
    auto* a = self->owner;
    {
        Lock lock(a->mutex);
        if (a->closing) return;
        a->closing = true;
        a->cv.notify_one();
    }
    // The worker owns one reference through the return of the last callback.
    if (a->worker.joinable()) {
        if (a->worker.get_id() == std::this_thread::get_id()) a->worker.detach();
        else a->worker.join();
    }
    a->release();
}

Result add_interface(Handle self, Iid iid, uint32_t async) {
    if (!iid) return Invalid;
    auto& a = *self->owner;
    auto id = identify(iid);
    if (async || id != Rate || a.kind != Kind::Player || a.decode_only()) return Unsupported;
    Lock lock(a.mutex);
    if (a.enabled & bit(id)) return Precondition;
    a.enabled |= bit(id);
    return Ok;
}

Result extension(Handle, uint32_t index, char* name, int16_t* length) {
    if (!length) return Invalid;
    if (index) { *length = 0; return Invalid; }
    const auto& ext = sdk_extension();
    const auto available = name ? *length : 0;
    *length = int16_t(ext.size() + 1);
    if (!name) return Ok;
    if (available <= 0) return Insufficient;
    const size_t n = std::min<size_t>(available - 1, ext.size());
    std::memcpy(name, ext.data(), n);
    name[n] = 0;
    return available < *length ? Insufficient : Ok;
}

Result destination(Handle, int32_t* count, uint32_t* ids) {
    if (!count) return Invalid;
    const bool short_buffer = ids && *count < 1;
    *count = 1;
    if (short_buffer) return Insufficient;
    if (ids) ids[0] = 0xfffffffe; // SL_DEFAULTDEVICEID_AUDIOOUTPUT
    return Ok;
}
Result reroute(Handle, int32_t count, const uint32_t* ids) {
    if (count <= 0 || !ids) return Invalid;
    return count == 1 && ids[0] == 0xfffffffe ? Ok : Unsupported;
}
} // namespace

AudioObject::AudioObject(Kind k, std::shared_ptr<const Dispatch> d)
        : kind(k), dispatch(std::move(d)) {
    for (unsigned i = 0; i < Count; ++i) handles[i] = {dispatch->tables[i], this};
}

} // namespace artlet::guest::sl

namespace artlet::guest {

void register_ndk_audio_symbols(const std::function<void(const char*, void*)>& add,
                                const std::function<void(const char*, void*)>& data,
                                AudioAbi abi, const AudioMethod& method, AudioInvoke call) {
    using namespace sl;
    auto dispatch = std::make_shared<Dispatch>();
    dispatch->invoke = call;
    auto& methods = dispatch->tables;
    auto token = [&](auto fn) { return method(reinterpret_cast<void*>(fn)); };
    auto missing = token(+[]() -> Result { return Unsupported; });
    for (auto& table : methods) std::fill_n(table, std::size(table), missing);
    methods[Object][0] = token(&realize);
    methods[Object][1] = token(+[](Handle, uint32_t) { return Precondition; });
    methods[Object][2] = token(+[](Handle s, uint32_t* out) {
        if (!out) return Invalid;
        Lock lock(s->owner->mutex);
        *out = s->owner->realized ? 2 : 1;
        return Ok;
    });
    methods[Object][3] = token(&query);
    methods[Object][5] = token(+[](Handle) {}); // No pending asynchronous Realize.
    methods[Object][6] = token(&destroy);
    methods[Object][7] = token(+[](Handle s, int32_t priority, uint32_t preemptable) {
        Lock lock(s->owner->mutex);
        s->owner->priority = priority;
        s->owner->preemptable = !!preemptable;
        return Ok;
    });
    methods[Object][8] = token(+[](Handle s, int32_t* priority, uint32_t* preemptable) {
        if (!priority || !preemptable) return Invalid;
        Lock lock(s->owner->mutex);
        *priority = s->owner->priority;
        *preemptable = s->owner->preemptable;
        return Ok;
    });
    methods[Dynamic][0] = token(&add_interface);
    methods[Engine][2] = token(&create_stream<Kind::Player>);
    methods[Engine][3] = token(&create_stream<Kind::Recorder>);
    methods[Engine][7] = token(&create_mix);
    methods[Engine][10] = token(&num_interfaces);
    methods[Engine][11] = token(&nth_interface);
    methods[Engine][12] = token(+[](Handle, uint32_t* count) {
        if (!count) return Invalid;
        *count = 1;
        return Ok;
    });
    methods[Engine][13] = token(&extension);
    methods[Engine][14] = token(+[](Handle, const char* name, uint32_t* out) {
        if (!name || !out) return Invalid;
        *out = sdk_extension() == name;
        return Ok;
    });
    methods[Mix][0] = token(&destination);
    methods[Mix][2] = token(&reroute);
    install_configuration(*dispatch, method);
    install_stream(*dispatch, method);
    install_seek(*dispatch, method);
    install_encoded(*dispatch, method);
    {
        std::lock_guard lock(registry_mutex);
        registry[unsigned(abi)] = std::move(dispatch);
    }
    auto create = abi == AudioAbi::Native ? &create_engine<AudioAbi::Native> :
                                           &create_engine<AudioAbi::Arm64>;
    add("slCreateEngine", reinterpret_cast<void*>(create));
    add("slQueryNumSupportedEngineInterfaces", reinterpret_cast<void*>(+[](uint32_t* count) {
        return num_interfaces(nullptr, Kind::Engine, count);
    }));
    add("slQuerySupportedEngineInterfaces", reinterpret_cast<void*>(+[](uint32_t index, Iid* out) {
        return nth_interface(nullptr, Kind::Engine, index, out);
    }));
    export_ids(data);
}

} // namespace artlet::guest
