/*
 *  Modern Native AddIn
 *  Copyright (C) 2018  Infactum
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU Affero General Public License as
 *  published by the Free Software Foundation, either version 3 of the
 *  License, or (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Affero General Public License for more details.
 *
 *  You should have received a copy of the GNU Affero General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 */

#include "stdafx.h"
#include <ComponentBase.h>
#include <types.h>

#include "SimpleKafka1C.h"

#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#pragma warning (disable : 4311 4302)
#endif

#if !defined(SIMPLEKAFKA_NO_OWNER) && (defined(_WIN32) || defined(__linux__))
#define SIMPLEKAFKA_OWNER 1
#endif

#if defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#include <cstdlib>
#endif

namespace {
long localGetClassObject(const WCHAR_T *clsName, IComponentBase **pInterface);
long localDestroyObject(IComponentBase **pInterface);
}

#ifdef _WIN32
// One copy per process. A non-isolated 1C connection loads a NEW copy of the dll into rphost for every session
// (template unpacked to Temp under a new name) and never unloads it. Each copy that starts librdkafka/OpenSSL takes
// its own TLS slots, and the process has 1088: after a few hundred sessions a new connection fails
// (SSL_CTX_new failed / "object not created"). So every later copy of the SAME build hands object creation
// to the first copy and never starts anything itself (measured on a Native add-in with librdkafka: ~155 -> ~2000 sessions).
namespace {
using GetClassObjectFn = long (*)(const WCHAR_T *, IComponentBase **);
using DestroyObjectFn = long (*)(IComponentBase **);
using BuildFn = const char *(*)();

HMODULE selfModule() {
    HMODULE h = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&selfModule), &h);
    return h;
}

const char *buildId() {
    static const std::string id = std::string(SimpleKafka1C::Version) + "|" __DATE__ " " __TIME__;
    return id.c_str();
}

// The first loaded copy of this build in this process. Registered in a process environment variable named with the
// pid (a child process inherits the variable but looks up its own pid), checked to be a loaded module of the same build.
HMODULE ownerModule() {
    static const HMODULE owner = [] {
        const HMODULE self = selfModule();
        const std::wstring pid = std::to_wstring(GetCurrentProcessId());
        const std::wstring var = L"SIMPLEKAFKA1C_OWNER_" + pid;
        HANDLE mtx = CreateMutexW(nullptr, FALSE, (L"Local\\SimpleKafka1COwner-" + pid).c_str());
        if (mtx) WaitForSingleObject(mtx, 10000);
        HMODULE found = nullptr;
        wchar_t buf[32] = {};
        if (GetEnvironmentVariableW(var.c_str(), buf, 32)) {
            auto h = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(_wcstoui64(buf, nullptr, 16)));
            HMODULE check = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(h), &check) && check == h) {
                auto build = reinterpret_cast<BuildFn>(GetProcAddress(h, "SimpleKafka1CBuild"));
                if (build && std::strcmp(build(), buildId()) == 0) found = h;
            }
        }
        if (!found) {
            // Pinned: objects created here may be used through later copies, so this copy must never unload.
            HMODULE pinned = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               reinterpret_cast<LPCWSTR>(&selfModule), &pinned);
            wchar_t hex[32];
            swprintf(hex, 32, L"%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self)));
            SetEnvironmentVariableW(var.c_str(), hex);
            found = self;
        }
        if (mtx) {
            ReleaseMutex(mtx);
            CloseHandle(mtx);
        }
        return found;
    }();
    return owner;
}
}  // namespace

// FORK: one-copy-per-process — see docs/FORK_DIVERGENCE.md#one-copy-per-process
extern "C" const char *SimpleKafka1CBuild() { return buildId(); }

namespace {
long ownerGetClassObject(const WCHAR_T *clsName, IComponentBase **pInterface) {
    const HMODULE owner = ownerModule();
    if (owner != selfModule())
        return reinterpret_cast<GetClassObjectFn>(GetProcAddress(owner, "GetClassObject"))(clsName, pInterface);
    return localGetClassObject(clsName, pInterface);
}
long ownerDestroyObject(IComponentBase **pInterface) {
    const HMODULE owner = ownerModule();  // the object was made by the owner copy: freed by its code and heap
    if (owner != selfModule())
        return reinterpret_cast<DestroyObjectFn>(GetProcAddress(owner, "DestroyObject"))(pInterface);
    return localDestroyObject(pInterface);
}
}  // namespace
#elif defined(__linux__)
// Same on Linux: every copy of the .so brings its own OpenSSL/librdkafka, which take pthread keys (1024 per
// process, ~4 per copy) — measured by tests/owner-copy: 40 copies took 161 keys. Later copies of the same build
// call the first copy through a table whose address is kept in a process environment variable named with the pid.
namespace {
const char *buildId() {
    static const std::string id = std::string(SimpleKafka1C::Version) + "|" __DATE__ " " __TIME__;
    return id.c_str();
}

struct OwnerTable {
    const char *(*build)();
    long (*get)(const WCHAR_T *, IComponentBase **);
    long (*destroy)(IComponentBase **);
};
const OwnerTable selfTable{&buildId, &localGetClassObject, &localDestroyObject};

// shortcut: no cross-copy lock — two copies loaded at the same instant may both become owners (one extra set of
// keys, nothing breaks); add a lock file if that is ever seen.
const OwnerTable *ownerTable() {
    static const OwnerTable *owner = [] {
        const std::string var = "SIMPLEKAFKA1C_OWNER_" + std::to_string(getpid());
        if (const char *v = std::getenv(var.c_str())) {
            auto *t = reinterpret_cast<const OwnerTable *>(static_cast<uintptr_t>(std::strtoull(v, nullptr, 16)));
            Dl_info info{};
            // dladdr: the address still belongs to a loaded module (the owner may have been unloaded)
            if (t && dladdr(t, &info) && info.dli_fbase && std::strcmp(t->build(), buildId()) == 0) return t;
        }
        // Pinned: objects created here may be used through later copies, so this copy must never unload.
        Dl_info self{};
        if (dladdr(&selfTable, &self) && self.dli_fname) dlopen(self.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
        char hex[32];
        std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&selfTable)));
        setenv(var.c_str(), hex, 1);
        return &selfTable;
    }();
    return owner;
}
long ownerGetClassObject(const WCHAR_T *clsName, IComponentBase **pInterface) { return ownerTable()->get(clsName, pInterface); }
long ownerDestroyObject(IComponentBase **pInterface) { return ownerTable()->destroy(pInterface); }
}  // namespace
#endif

const WCHAR_T *GetClassNames() {
    // Might contain multiple class names seperated by |
    static char16_t cls_names[] = u"simpleKafka1C";
    return reinterpret_cast<WCHAR_T *>(cls_names);
}

long GetClassObject(const WCHAR_T *clsName, IComponentBase **pInterface) {
#ifdef SIMPLEKAFKA_OWNER
    return ownerGetClassObject(clsName, pInterface);
#else
    return localGetClassObject(clsName, pInterface);
#endif
}

long DestroyObject(IComponentBase **pInterface) {
#ifdef SIMPLEKAFKA_OWNER
    return ownerDestroyObject(pInterface);
#else
    return localDestroyObject(pInterface);
#endif
}

namespace {
long localGetClassObject(const WCHAR_T *clsName, IComponentBase **pInterface) {
    if (!*pInterface) {
        auto cls_name = std::u16string(reinterpret_cast<const char16_t *>(clsName));
        if (cls_name == u"simpleKafka1C") {
            *pInterface = new SimpleKafka1C;
        }
        return (long) *pInterface;
    }
    return 0;
}

long localDestroyObject(IComponentBase **pInterface) {
    if (!*pInterface) {
        return -1;
    }

    delete *pInterface;
    *pInterface = nullptr;
    return 0;
}
}  // namespace

AppCapabilities SetPlatformCapabilities(const AppCapabilities capabilities) {
    return eAppCapabilitiesLast;
}

AttachType GetAttachType() {
#if defined(__ANDROID__)
    // The mobile platform has no isolated attach mode: the component always
    // runs in the process of the mobile application.
    return eCanAttachNotIsolated;
#else
    // The component works both in the platform process and in a separate host
    // process, so the platform may choose either.
    return eCanAttachAny;
#endif
}
