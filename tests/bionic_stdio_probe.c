#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <locale.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) return "stdio: " #expr;                                                       \
    } while (0)
#define INDIRECT(name, decl, call)                                                                 \
    static int name decl {                                                                         \
        va_list ap;                                                                                \
        va_start(ap, fmt);                                                                         \
        int rc = call;                                                                             \
        va_end(ap);                                                                                \
        return rc;                                                                                 \
    }
INDIRECT(scan_in, (const char* fmt, ...), vscanf(fmt, ap))
INDIRECT(scan_win, (const wchar_t* fmt, ...), vwscanf(fmt, ap))
INDIRECT(scan_file, (FILE * f, const char* fmt, ...), vfscanf(f, fmt, ap))
INDIRECT(scan_wfile, (FILE * f, const wchar_t* fmt, ...), vfwscanf(f, fmt, ap))
INDIRECT(scan_string, (const wchar_t* s, const wchar_t* fmt, ...), vswscanf(s, fmt, ap))
INDIRECT(print_string, (wchar_t * s, size_t n, const wchar_t* fmt, ...), vswprintf(s, n, fmt, ap))
INDIRECT(print_out, (const wchar_t* fmt, ...), vwprintf(fmt, ap))
INDIRECT(print_file, (FILE * f, const wchar_t* fmt, ...), vfwprintf(f, fmt, ap))

typedef struct {
    char bytes[96];
    off64_t pos, size;
    int reads, writes, closes;
} Cookie;
static int read_data(void* cookie, char* out, int n) {
    Cookie* c = cookie;
    ++c->reads;
    if (c->pos >= c->size) return 0;
    if (n > c->size - c->pos) n = (int)(c->size - c->pos);
    if (n > 3) n = 3;
    memcpy(out, c->bytes + c->pos, n);
    c->pos += n;
    return n;
}
static int write_data(void* cookie, const char* in, int n) {
    Cookie* c = cookie;
    ++c->writes;
    if (n > 3) n = 3;
    if (c->pos + n > (off64_t)sizeof(c->bytes)) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(c->bytes + c->pos, in, n);
    c->pos += n;
    if (c->pos > c->size) c->size = c->pos;
    return n;
}
static off64_t seek_data(void* cookie, off64_t off, int whence) {
    Cookie* c = cookie;
    off64_t next = off + (whence == SEEK_END ? c->size : whence == SEEK_CUR ? c->pos : 0);
    if (next < 0) {
        errno = EINVAL;
        return -1;
    }
    return c->pos = next;
}
static int close_data(void* cookie) {
    ++((Cookie*)cookie)->closes;
    return 0;
}

static const char* lines(void) {
    char large[8201], other[] = "two\n";
    memset(large, 'x', sizeof(large));
    large[2] = '\0';
    large[8199] = '\n';
    FILE* a = fmemopen(large, sizeof(large), "r");
    FILE* b = fmemopen(other, sizeof(other) - 1, "r");
    CHECK(a && b);
    size_t na, nb;
    const char* first = fgetln(a, &na);
    const char* second = fgetln(b, &nb);
    CHECK(first && na == 8200 && !memcmp(first, large, na));
    CHECK(second && nb == 4 && !memcmp(second, other, nb));
    CHECK(fgetc(a) == 'x' && fgetc(a) == EOF);
    char copy[8];
    rewind(b);
    CHECK(__fgets_chk(copy, 8, b, sizeof(copy)) == copy && !strcmp(copy, other));
    CHECK(!fclose(a) && !fclose(b));
    return NULL;
}

static const char* callbacks(void) {
    Cookie c = {0};
    errno = 0;
    FILE* f = funopen(&c, NULL, NULL, NULL, close_data);
    CHECK(!f && errno == EINVAL && !c.closes);
    f = funopen64(&c, read_data, write_data, seek_data, close_data);
    CHECK(f);
    CHECK(fputs("12 34\nlast", f) >= 0 && fflush(f) == 0 && c.writes && c.size == 10);
    CHECK(!fseeko64(f, 0, SEEK_SET));
    int x = 0, y = 0;
    CHECK(fscanf(f, "%d", &x) == 1 && x == 12);
    CHECK(scan_file(f, "%d", &y) == 1 && y == 34);
    CHECK(fgetc(f) == '\n');
    size_t n = 88;
    char* line = fgetln(f, &n);
    CHECK(n == 4 && line && !memcmp(line, "last", 4));
    CHECK(!fgetln(f, &n) && n == 4 && feof(f));
    CHECK(!fseeko64(f, -4, SEEK_END) && fgetc(f) == 'l');
    const off64_t far = (1LL << 34) + 17;
    CHECK(!fseeko64(f, far, SEEK_SET) && ftello64(f) == far);
    CHECK(!fclose(f) && c.closes == 1 && c.reads);
    Cookie d = {0};
    f = funopen(&d, NULL, write_data, NULL, close_data);
    CHECK(f && fwrite("abc", 1, 3, f) == 3);
    CHECK(!fclose(f) && d.closes == 1 && d.size == 3 && !memcmp(d.bytes, "abc", 3));
    Cookie full = {.pos = sizeof(full.bytes)};
    f = funopen(&full, NULL, write_data, NULL, close_data);
    CHECK(f && fputc('x', f) != EOF);
    CHECK(fflush(f) == EOF && ferror(f));
    fclose(f);
    CHECK(full.writes && full.closes == 1);
    return NULL;
}

static const char* wide(void) {
    wchar_t buf[128], token[16];
    CHECK(iswalpha(L'字') && iswctype(L'Q', wctype("alpha")));
    CHECK(towlower(L'A') == L'a' && towupper(L'a') == L'A');
    const struct tm stamp = {.tm_year = 124, .tm_mon = 7, .tm_mday = 1};
    CHECK(wcsftime(buf, 128, L"%Y-%m-%d", &stamp) == 10 && !wcscmp(buf, L"2024-08-01"));
    CHECK(swprintf(buf, 128, L"中文 %ls %lc %*.*f", L"宽", L'字', 5, 2, 3.5) == 12);
    CHECK(!wcscmp(buf, L"中文 宽 字  3.50"));
    CHECK(print_string(buf, 128, L"%ls/%d/%lld/%.1f", L"汉字", 3, 1234567890123LL, 2.5) == 22);
    CHECK(!wcscmp(buf, L"汉字/3/1234567890123/2.5"));
    CHECK(swprintf(buf, 3, L"%ls", L"abcd") < 0);
    CHECK(print_string(buf, 128, L"%2$d/%1$d/%2$d", 12, 34) == 8);
    CHECK(!wcscmp(buf, L"34/12/34"));
    int x = 0, y = 0, used = 0;
    CHECK(swscanf(L"忽略 42 hello!", L"%*ls%d %15l[a-z]%n", &x, token, &used) == 2);
    CHECK(x == 42 && !wcscmp(token, L"hello") && used == 11);
    CHECK(scan_string(L"15/29", L"%d/%d", &x, &y) == 2 && x == 15 && y == 29);
    CHECK(swprintf(buf, 128, L"%d%d%d%d%d%d%d%d%d%d:%.1f", 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1.5) ==
          14);
    CHECK(!wcscmp(buf, L"0123456789:1.5"));
    int values[17] = {0};
    CHECK(sscanf("12345678901234567", "%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d%1d", values,
                 values + 1, values + 2, values + 3, values + 4, values + 5, values + 6, values + 7,
                 values + 8, values + 9, values + 10, values + 11, values + 12, values + 13,
                 values + 14, values + 15, values + 16) == 17);
    CHECK(values[16] == 7);
    long double ld = 0;
    CHECK(swscanf(L"2.125", L"%Lf", &ld) == 1 && ld == 2.125L);
    CHECK(swprintf(buf, 128, L"%.3Lf", ld) == 5 && !wcscmp(buf, L"2.125"));
    locale_t locale = newlocale(LC_ALL_MASK, "C", NULL);
    wchar_t* end = NULL;
    CHECK(locale && wcstold_l(L"3.25!", &end, locale) == 3.25L && end && *end == '!');
    freelocale(locale);

    wchar_t* out = NULL;
    size_t len = 0;
    FILE* mem = open_wmemstream(&out, &len);
    CHECK(mem);
    CHECK(fwprintf(mem, L"%ls=%d", L"项目", 7) == 4);
    CHECK(fflush(mem) == 0 && len == 4 && !wmemcmp(out, L"项目=7", 4));
    CHECK(print_file(mem, L"/%.1f", 1.5) == 4);
    CHECK(fputwc(L'文', mem) == L'文' && fputws(L"字", mem) >= 0);
    CHECK(!fclose(mem) && len == 10 && !wcscmp(out, L"项目=7/1.5文字"));
    free(out);

    FILE* f = fopen("wide977.txt", "w+");
    CHECK(f && fwprintf(f, L"31 47\n59") == 8);
    CHECK(putwc(L'测', f) == L'测' && fputws(L"试行\n", f) >= 0);
    rewind(f);
    CHECK(fwscanf(f, L"%d", &x) == 1 && x == 31);
    CHECK(scan_wfile(f, L"%d%d", &x, &y) == 2 && x == 47 && y == 59);
    CHECK(getwc(f) == L'测' && ungetwc(L'测', f) == L'测' && fgetwc(f) == L'测');
    CHECK(fgetws(token, 16, f) == token && !wcscmp(token, L"试行\n"));
    CHECK(!fclose(f));
    CHECK(wprintf(L"stdio977-%d\n", 3) == 11 && print_out(L"vstdio977-%d\n", 4) == 12);
    return NULL;
}

// Wide and byte-oriented stdin must be exercised in different processes.
JNIEXPORT jboolean JNICALL Java_dev_artlet_factorytest_MainActivity_nativeWideStdin(JNIEnv* env,
                                                                                    jclass cls) {
    (void)env;
    (void)cls;
    int a = 0, b = 0;
    return wscanf(L"%d", &a) == 1 && scan_win(L"%d", &b) == 1 && a == 61 && b == 79;
}

const char* probe_bionic_stdio(void) {
    char tty[L_ctermid];
    // LLVM models ctermid's argument as nocapture and can fold the
    // return-pointer comparison to false. Exercise the actual ABI.
    char* (*volatile term)(char*) = ctermid;
    CHECK(term(tty) == tty && !strcmp(tty, "/dev/tty"));
    CHECK(!strcmp(ctermid(NULL), "/dev/tty"));
    const char* failure = lines();
    if (failure) return failure;
    failure = callbacks();
    if (failure) return failure;
    failure = wide();
    if (failure) return failure;
    void* libc = dlopen("libc.so", RTLD_NOW);
    CHECK(libc);
    static const char* const exports[] = {
#include "stdio_exports.inc"
    };
    for (size_t i = 0; i < sizeof(exports) / sizeof(exports[0]); ++i) {
        if (!dlsym(libc, exports[i])) return exports[i];
    }
    char* (*read_legacy)(char*) = dlsym(libc, "gets");
    int a = 0, b = 0;
    CHECK(scanf("%d", &a) == 1 && scan_in("%d", &b) == 1 && a == 13 && b == 57);
    char tail[32];
    CHECK(read_legacy && read_legacy(tail) == tail && !strcmp(tail, " tail"));
    dlclose(libc);
    return NULL;
}
