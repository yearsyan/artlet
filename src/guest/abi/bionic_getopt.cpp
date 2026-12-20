#include "guest/abi/bionic_getopt.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace artlet::guest::options {
struct Option {
    const char* name;
    int argument;
    int* flag;
    int value;
};
static_assert(sizeof(Option) == 32 && offsetof(Option, flag) == 16);

namespace {
// Android exposes these as writable process globals. Do not borrow the
// launcher's getopt state, or pass a Bionic option table into host getopt.
Variables state;
struct Cursor {
    char* const* argv = nullptr;
    int expected = 1;
    size_t offset = 0;
    int first = -1, last = -1;
    bool posix = false;

    // Rotate only completed options, keeping their separate arguments attached.
    void exchange(char* const* args) {
        if (first < 0 || last < 0 || state.index <= last) return;
        char** a = const_cast<char**>(args);
        std::rotate(a + first, a + last, a + state.index);
        first += state.index - last;
        last = state.index;
    }

    int finish(char* const* args) {
        exchange(args);
        if (first >= 0) state.index = first;
        first = last = -1;
        offset = 0;
        return -1;
    }
} cursor;

struct Parser {
    int argc;
    char* const* argv;
    const char* spec;
    const Option* table;
    int* out;
    bool only;
    bool permute;

    int error(int code, const char* reason, const char* item, bool missing = false) const {
        state.option = code;
        if (state.diagnostics && *spec != ':')
            std::fprintf(stderr, "%s: %s -- %s\n", argv[0] ? argv[0] : "", reason, item);
        return missing && *spec == ':' ? ':' : '?';
    }

    // On a short-option fallback leave optind untouched. Every int,
    // including a negative value, is a legal user-defined option value.
    int named(char* text, bool allow_short) const {
        char* equals = std::strchr(text, '=');
        std::string_view key(text, equals ? size_t(equals - text) : std::strlen(text));
        int match = -1;
        bool ambiguous = false;
        for (int i = 0; table && table[i].name; ++i) {
            std::string_view candidate(table[i].name);
            if (key.empty() || !candidate.starts_with(key)) continue;
            if (candidate == key) {
                match = i;
                ambiguous = false;
                break;
            }
            if (allow_short && key.size() == 1) continue;
            if (match < 0) {
                match = i;
            } else if (only || table[match].argument != table[i].argument ||
                       table[match].flag != table[i].flag || table[match].value != table[i].value) {
                // getopt_long accepts aliases for the same action.
                ambiguous = true;
            }
        }
        if (allow_short && match < 0) return 0;
        ++state.index;
        if (ambiguous) return error(0, "ambiguous option", text);
        if (match < 0) return error(0, "unknown option", text);
        const Option& option = table[match];
        int code = option.flag ? 0 : option.value;
        if (equals) {
            if (option.argument == 0) return error(code, "option does not take an argument", text);
            state.argument = equals + 1;
        } else if (option.argument == 1) {
            if (state.index >= argc || !argv[state.index])
                return error(code, "missing argument", text, true);
            state.argument = argv[state.index++];
        }
        if (out) *out = match;
        if (option.flag) *option.flag = option.value;
        return code;
    }

    int next() {
        bool in_order = *spec == '-';
        if (*spec == '+' || cursor.posix) permute = false;
        if (in_order || *spec == '+') ++spec;
        if (!cursor.offset) {
            if (permute) cursor.exchange(argv);
            while (state.index < argc && argv[state.index]) {
                char* word = argv[state.index];
                if (word[0] == '-' && word[1]) break;
                if (in_order) {
                    state.argument = argv[state.index++];
                    return 1;
                }
                if (!permute) return -1;
                if (cursor.first < 0) cursor.first = state.index;
                cursor.last = ++state.index;
            }
            if (state.index >= argc || !argv[state.index]) return cursor.finish(argv);
            auto* word = argv[state.index];
            if (!std::strcmp(word, "--")) {
                ++state.index;
                return cursor.finish(argv);
            }
            if (table && word[1] == '-') return named(word + 2, false);
            if (only && table) {
                bool is_short = word[1] != ':' && std::strchr(spec, word[1]) != nullptr;
                int before = state.index;
                int code = named(word + 1, is_short);
                if (state.index != before) return code;
            }
            cursor.offset = 1;
        }

        char* word = argv[state.index];
        const unsigned char letter = word[cursor.offset++];
        char spelling[] = {char(letter), 0};
        const char* def = std::strchr(spec, letter);
        bool more = word[cursor.offset] != 0;
        if (!more) {
            cursor.offset = 0;
            ++state.index;
        }
        if (!def || letter == ':' || (letter == '-' && more))
            return error(letter, "unknown option", spelling);
        bool long_w = letter == 'W' && def[1] == ';' && table;
        if (def[1] != ':' && !long_w) return letter;
        if (more) {
            char* rest = word + cursor.offset;
            cursor.offset = 0;
            if (long_w) return named(rest, false);
            state.argument = rest;
            ++state.index;
        } else if (long_w || def[2] != ':') {
            if (state.index >= argc || !argv[state.index])
                return error(letter, "missing argument", spelling, true);
            if (long_w) return named(argv[state.index], false);
            state.argument = argv[state.index++];
        }
        return letter;
    }
};

int parse(Parser parser) {
    state.argument = nullptr;
    if (!parser.argv || !parser.spec || parser.argc <= 0) return -1;
    if (state.index <= 0) state.index = state.reset = 1;
    if (state.reset || cursor.argv != parser.argv || cursor.expected != state.index ||
        state.index > parser.argc ||
        (cursor.offset && (state.index == parser.argc || !parser.argv[state.index] ||
                           std::strlen(parser.argv[state.index]) <= cursor.offset))) {
        cursor = {};
        cursor.argv = parser.argv;
        cursor.posix = std::getenv("POSIXLY_CORRECT") != nullptr;
        state.reset = 0;
    }
    int result = parser.next();
    cursor.expected = state.index;
    return result;
}
}  // namespace

Variables& variables() {
    return state;
}
int short_options(int argc, char* const* argv, const char* spec) {
    return parse({argc, argv, spec, nullptr, nullptr, false, false});
}
int long_options(int argc, char* const* argv, const char* spec, const Option* table, int* index) {
    return parse({argc, argv, spec, table, index, false, true});
}
int long_only(int argc, char* const* argv, const char* spec, const Option* table, int* index) {
    return parse({argc, argv, spec, table, index, true, true});
}
}  // namespace artlet::guest::options
