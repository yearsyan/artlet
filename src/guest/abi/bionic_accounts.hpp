#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace artlet::guest::process {

// Bionic LP64, independent of Darwin's passwd fields and the host account database.
struct Passwd {
    char* name;
    char* password;
    uint32_t uid, gid;
    char* gecos;
    char* directory;
    char* shell;
};
struct Group {
    char* name;
    char* password;
    uint32_t gid;
    char** members;
};
static_assert(sizeof(Passwd) == 48 && sizeof(Group) == 32);

std::string account_name(uint32_t id, bool group = false);
int account_id(std::string_view name, bool group = false);
int passwd_for_uid(uint32_t, Passwd*, char*, size_t, Passwd**);
int group_for_gid(uint32_t, Group*, char*, size_t, Group**);
int passwd_for_name(const char*, Passwd*, char*, size_t, Passwd**);
int group_for_name(const char*, Group*, char*, size_t, Group**);
int group_list(const char*, uint32_t, uint32_t*, int*);
int next_id(bool group, unsigned& cursor);
uint32_t app_uid();
int supplementary_groups(int size, void* list);

template <class Record, auto SetError>
struct Account {
    static inline thread_local Record entry{};
    static inline thread_local unsigned cursor = 0;
    static Record* find(uint32_t id) {
        alignas(void*) thread_local char buffer[192];
        Record* out = nullptr;
        int error;
        if constexpr (std::is_same_v<Record, Passwd>)
            error = passwd_for_uid(id, &entry, buffer, sizeof(buffer), &out);
        else
            error = group_for_gid(id, &entry, buffer, sizeof(buffer), &out);
        if (error) SetError(error);
        return out;
    }
    static Record* named(const char* name) {
        return find(name ? account_id(name, std::is_same_v<Record, Group>) : -1);
    }
    static Record* next() {
        int id = next_id(std::is_same_v<Record, Group>, cursor);
        return id < 0 ? nullptr : find(id);
    }
    static void reset() { cursor = 0; }
};

template <auto SetError, class Register>
void install_accounts(Register reg) {
    using Users = Account<Passwd, SetError>;
    using Groups = Account<Group, SetError>;
    reg("getpwuid", &Users::find);
    reg("getpwnam", &Users::named);
    reg("getpwuid_r", &passwd_for_uid);
    reg("getpwnam_r", &passwd_for_name);
    reg("getpwent", &Users::next);
    reg("setpwent", &Users::reset);
    reg("endpwent", &Users::reset);
    reg("getgrgid", &Groups::find);
    reg("getgrnam", &Groups::named);
    reg("getgrgid_r", &group_for_gid);
    reg("getgrnam_r", &group_for_name);
    reg("getgrent", &Groups::next);
    reg("setgrent", &Groups::reset);
    reg("endgrent", &Groups::reset);
    reg("getgrouplist", &group_list);
    reg(
        "getgroups", +[](int n, uint32_t* ids) {
            int count = supplementary_groups(n, ids);
            if (count >= 0) return count;
            SetError(-count);
            return -1;
        });
    reg(
        "getlogin", +[]() -> char* {
            auto* user = Users::find(app_uid());
            return user ? user->name : nullptr;
        });
    reg(
        "getlogin_r", +[](char* buf, size_t size) {
            auto name = account_name(app_uid());
            if (name.empty()) return ENOENT;
            if (!buf || size <= name.size()) return ERANGE;
            std::memcpy(buf, name.c_str(), name.size() + 1);
            return 0;
        });
}
}  // namespace artlet::guest::process
