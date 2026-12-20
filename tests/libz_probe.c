// Compiled as Android guest code by verify_app_component_factory.py.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <zlib.h>

static const char* const exports[] = {
#include "libz_exports.inc"
};

static unsigned input(void* desc, z_const unsigned char** buf) {
    static unsigned char raw[] = {203, 72, 205, 201, 201, 7, 0};  // raw DEFLATE "hello"
    unsigned* offset = desc;
    if (*offset == sizeof(raw)) return 0;
    *buf = raw + (*offset)++;
    return 1;
}

static int output(void* desc, unsigned char* buf, unsigned size) {
    int* result = desc;
    if (size != 5 || memcmp(buf, "hello", 5)) return 1;
    return (*result)++ != 0;
}

static const char* probe_inflate(void) {
    z_stream stream = {0};
    if (inflateInit(&stream) != Z_OK) return "INFLATE_INIT";
    // Permissive distance checking is optional in zlib builds.
    int rc = inflateUndermine(&stream, 0);
    if (rc != Z_OK && rc != Z_DATA_ERROR) return "INFLATE_UNDERMINE";
    stream.total_out = 42;
    if (inflateResetKeep(&stream) != Z_OK || stream.total_out != 0) return "INFLATE_RESET_KEEP";
    if (inflateEnd(&stream) != Z_OK) return "INFLATE_END";

    unsigned char window[1 << 15];
    for (int fail = 0; fail <= 1; ++fail) {
        unsigned consumed = 0;
        int outputs = fail;
        stream.next_in = NULL;
        if (inflateBackInit(&stream, 15, window) != Z_OK) return "BACK_INIT";
        rc = inflateBack(&stream, input, &consumed, output, &outputs);
        if (inflateBackEnd(&stream) != Z_OK) return "BACK_END";
        if (rc != (fail ? Z_BUF_ERROR : Z_STREAM_END) || consumed != 7 || outputs != fail + 1)
            return "BACK_CALLBACKS";
    }
    return NULL;
}

static int print_v(gzFile file, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int written = gzvprintf(file, fmt, ap);
    va_end(ap);
    return written;
}

static const char* probe_gzip(void* lib) {
    // The NDK exports the alias even when zlib.h hides it on LP64.
    gzFile (*open64_fn)(const char*, const char*) = dlsym(lib, "gzopen64");
    if (!open64_fn) return "GZ_OPEN64";
    const char* path = "/data/user/0/dev.artlet.factorytest/test.gz";
    const char* alias = "/data/data/dev.artlet.factorytest/test.gz";
    static const char direct[] = "ndk 4294967297 1.25 % 12345";
    static const char indirect[] = " 3.50 0017\0%s\0end";
    char buf[128];

    gzFile f = gzopen(path, "wb6xe");
    if (!f || gzbuffer(f, 64)) return "GZ_CREATE";
    if (gzprintf(f, "%s %lld %.2f %% %d%d%d%d%d", "ndk", 4294967297LL, 1.25, 1, 2, 3, 4, 5)
        != sizeof(direct) - 1) return "GZ_PRINTF";
    if (gzprintf(f, "%080d", 1) != 0) return "GZ_BUFFER_LIMIT";
    if (print_v(f, "%c%063d", 0, 1) != 0) return "GZ_VBUFFER_LIMIT";
    if (gzclose_w(f) != Z_OK) return "GZ_CLOSE";
    if (open64_fn(alias, "wbx") || errno != EEXIST) return "GZ_EXCLUSIVE";
    if (gzopen(path, "w+")) return "GZ_INVALID_MODE";
    f = open64_fn(alias, "ab");
    if (!f || print_v(f, " %.*f %04d%c%%s%cend", 2, 3.5, 17, 0, 0) != sizeof(indirect) - 1)
        return "GZ_VPRINTF";
    if (gzclose(f) != Z_OK) return "GZ_APPEND";

    f = gzopen(path, "rb");
    if (!f || gzread(f, buf, sizeof(buf)) != sizeof(direct) + sizeof(indirect) - 2 ||
        memcmp(buf, direct, sizeof(direct) - 1) ||
        memcmp(buf + sizeof(direct) - 1, indirect, sizeof(indirect) - 1) ||
        gzclose_r(f) != Z_OK) return "GZ_ROUND_TRIP";

    f = open64_fn("/proc/self/cmdline", "rb");
    if (!f || gzread(f, buf, sizeof(buf)) != sizeof("dev.artlet.factorytest") ||
        memcmp(buf, "dev.artlet.factorytest", sizeof("dev.artlet.factorytest")) ||
        gzclose(f) != Z_OK) return "GZ_PROCFS";
    if (gzopen("/proc/self/status", "wb") || errno != EACCES) return "GZ_PROC_WRITE";
    if (open64_fn("/usr/bin/env", "rb") || errno != EACCES) return "GZ_HOST_PATH";
    return NULL;
}

const char* probe_libz(void) {
    void* lib = dlopen("libz.so", RTLD_NOW);
    if (!lib) return "LIBZ_DLOPEN";
    for (size_t i = 0; i < sizeof(exports) / sizeof(*exports); ++i) {
        if (!dlsym(lib, exports[i])) return exports[i];
    }
    const char* failure = probe_inflate();
    if (!failure) failure = probe_gzip(lib);
    dlclose(lib);
    return failure;
}
