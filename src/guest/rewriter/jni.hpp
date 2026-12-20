#pragma once
#include "guest/rewriter/rewriter.hpp"
#include <map>
#include <mutex>
#include <tuple>

namespace artlet::guest::a64 {

class Jni {
public:
    static void* current_env();
    static void* guest_vm_for(void* vm);
    static void wrap(void* env, void* vm, void** out_env, void** out_vm);
    explicit Jni(Rewriter& rewriter);
    void* entry(uintptr_t pc, std::string_view shorty, std::string& error, bool critical = false);
    struct Binding {
        Rewriter* engine;
        uintptr_t pc;
        std::string signature;
        bool critical = false;
        void* address = nullptr;
    };
private:
    Rewriter& engine_;
    std::mutex mu_;
    std::map<std::tuple<uintptr_t, std::string, bool>, Binding> bindings_;
};

}  // namespace artlet::guest::a64
