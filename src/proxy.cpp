#include "common.h"

#include <MinHook.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>

namespace fw {

static std::filesystem::path ExeDir() {
    wchar_t buffer[32768];
    GetModuleFileNameW(nullptr, buffer, 32768);
    return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path DataDir() {
    static const auto dir = [] {
        auto path = ExeDir() / L"fwcache";
        std::error_code error;
        std::filesystem::create_directories(path, error);
        return path;
    }();
    return dir;
}

void Log(const char* format, ...) {
    FILE* file = _wfopen((DataDir() / L"proxy.log").c_str(), L"a");
    if (!file) return;
    va_list args;
    va_start(args, format);
    vfprintf(file, format, args);
    va_end(args);
    fputc('\n', file);
    fclose(file);
}

static bool HasAntiCheat() {
    auto dir = ExeDir();
    std::error_code error;
    for (int level = 0; level < 4; ++level, dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / L"EasyAntiCheat", error) ||
            std::filesystem::exists(dir / L"BattlEye", error))
            return true;
    }
    return false;
}

static void Run() {
    if (HasAntiCheat()) {
        Log("anti-cheat detected, staying passive");
        return;
    }
    if (MH_Initialize() != MH_OK) return;
    InstallFileHooks();
    const bool d3d12 = InstallPsoHooks();
    MH_EnableHook(MH_ALL_HOOKS);

    std::thread(PreloadHotChunks).detach();
    if (d3d12) std::thread(PrewarmPipelines).detach();

    for (;;) {
        Sleep(30000);
        SaveFileStats();
    }
}

static FARPROC Real(const char* name) {
    static const HMODULE module = [] {
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        return LoadLibraryW((std::wstring(path) + L"\\version.dll").c_str());
    }();
    return GetProcAddress(module, name);
}

}

using Forward = uintptr_t(WINAPI*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                   uintptr_t, uintptr_t, uintptr_t, uintptr_t);

#define FORWARD(name)                                                            \
    extern "C" uintptr_t WINAPI Fw_##name(uintptr_t a, uintptr_t b, uintptr_t c, \
                                          uintptr_t d, uintptr_t e, uintptr_t f, \
                                          uintptr_t g, uintptr_t h) {            \
        static const auto real = reinterpret_cast<Forward>(fw::Real(#name));     \
        return real(a, b, c, d, e, f, g, h);                                     \
    }

FORWARD(GetFileVersionInfoA)
FORWARD(GetFileVersionInfoByHandle)
FORWARD(GetFileVersionInfoExA)
FORWARD(GetFileVersionInfoExW)
FORWARD(GetFileVersionInfoSizeA)
FORWARD(GetFileVersionInfoSizeExA)
FORWARD(GetFileVersionInfoSizeExW)
FORWARD(GetFileVersionInfoSizeW)
FORWARD(GetFileVersionInfoW)
FORWARD(VerFindFileA)
FORWARD(VerFindFileW)
FORWARD(VerInstallFileA)
FORWARD(VerInstallFileW)
FORWARD(VerLanguageNameA)
FORWARD(VerLanguageNameW)
FORWARD(VerQueryValueA)
FORWARD(VerQueryValueW)

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        HMODULE pinned;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        std::thread(fw::Run).detach();
    }
    return TRUE;
}