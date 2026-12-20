#pragma once

namespace artlet::guest::options {
struct Option;
struct Variables {
    char* argument = nullptr;
    int index = 1, diagnostics = 1, option = '?', reset = 0;
};
Variables& variables();
int short_options(int argc, char* const* argv, const char* spec);
int long_options(int argc, char* const* argv, const char* spec, const Option* options, int* index);
int long_only(int argc, char* const* argv, const char* spec, const Option* options, int* index);

template <class Add, class Data>
void install(Add add, Data data) {
    auto& v = variables();
    data("optarg", &v.argument);
    data("optind", &v.index);
    data("opterr", &v.diagnostics);
    data("optopt", &v.option);
    data("optreset", &v.reset);
    add("getopt", reinterpret_cast<void*>(&short_options));
    add("getopt_long", reinterpret_cast<void*>(&long_options));
    add("getopt_long_only", reinterpret_cast<void*>(&long_only));
}
}  // namespace artlet::guest::options
