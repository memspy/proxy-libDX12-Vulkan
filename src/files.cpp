#include "common.h"

#include <MinHook.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <fstream>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fw {
namespace {

constexpr uint64_t kChunk = 1 << 20;
using Key = std::pair<std::wstring, uint64_t>;

struct State {
    std::shared_mutex handlesLock;
    std::unordered_map<HANDLE, std::wstring> handles;
    std::mutex statsLock;
    std::map<Key, uint64_t> stats;
};

State& S() {
    static State* state = new State;
    return *state;
}

decltype(&CreateFileW) realCreateFileW;
decltype(&ReadFile) realReadFile;
decltype(&CloseHandle) realCloseHandle;

bool IsAsset(const std::wstring& path) {
    auto extension = std::filesystem::path(path).extension().wstring();
    for (auto& c : extension) c = towlower(c);
    for (auto* known : {L".pak", L".dds", L".ktx2", L".ucas", L".bsa", L".ba2", L".archive", L".forge"})
        if (extension == known) return true;
    return false;
}

HANDLE WINAPI HookCreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                              DWORD disposition, DWORD flags, HANDLE templateFile) {
    HANDLE handle = realCreateFileW(name, access, share, security, disposition, flags, templateFile);
    const DWORD error = GetLastError();
    if (handle != INVALID_HANDLE_VALUE && name && IsAsset(name)) {
        std::error_code code;
        auto full = std::filesystem::absolute(name, code).wstring();
        if (flags & FILE_FLAG_NO_BUFFERING)
            Log("unbuffered, preload has no effect: %s", std::filesystem::path(full).u8string().c_str());
        else if (!code) {
            std::unique_lock lock(S().handlesLock);
            S().handles[handle] = std::move(full);
        }
    }
    SetLastError(error);
    return handle;
}

BOOL WINAPI HookReadFile(HANDLE file, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED overlapped) {
    std::wstring path;
    {
        std::shared_lock lock(S().handlesLock);
        auto it = S().handles.find(file);
        if (it != S().handles.end()) path = it->second;
    }
    if (!path.empty() && size) {
        uint64_t offset = 0;
        if (overlapped) {
            offset = (uint64_t(overlapped->OffsetHigh) << 32) | overlapped->Offset;
        } else {
            LARGE_INTEGER zero{}, position{};
            if (SetFilePointerEx(file, zero, &position, FILE_CURRENT)) offset = position.QuadPart;
        }
        std::lock_guard lock(S().statsLock);
        for (uint64_t chunk = offset / kChunk; chunk <= (offset + size - 1) / kChunk; ++chunk)
            ++S().stats[{path, chunk}];
    }
    return realReadFile(file, buffer, size, read, overlapped);
}

BOOL WINAPI HookCloseHandle(HANDLE handle) {
    bool tracked;
    {
        std::shared_lock lock(S().handlesLock);
        tracked = S().handles.count(handle) != 0;
    }
    if (tracked) {
        std::unique_lock lock(S().handlesLock);
        S().handles.erase(handle);
    }
    return realCloseHandle(handle);
}

template <typename T>
void Hook(const char* name, T detour, T* original) {
    if (MH_CreateHookApi(L"kernelbase", name, reinterpret_cast<void*>(detour),
                         reinterpret_cast<void**>(original)) != MH_OK)
        Log("hook failed: %s", name);
}

void LoadStats() {
    std::ifstream in(DataDir() / L"files.tsv");
    uint64_t score, chunk;
    std::string path;
    std::lock_guard lock(S().statsLock);
    while (in >> score >> chunk && in.get() && std::getline(in, path))
        if (score / 2) S().stats[{std::filesystem::u8path(path).wstring(), chunk}] += score / 2;
}

}

void InstallFileHooks() {
    LoadStats();
    Hook("CreateFileW", &HookCreateFileW, &realCreateFileW);
    Hook("ReadFile", &HookReadFile, &realReadFile);
    Hook("CloseHandle", &HookCloseHandle, &realCloseHandle);
}

void SaveFileStats() {
    std::map<Key, uint64_t> snapshot;
    {
        std::lock_guard lock(S().statsLock);
        snapshot = S().stats;
    }
    const auto target = DataDir() / L"files.tsv";
    const auto temp = DataDir() / L"files.tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        for (auto& [key, score] : snapshot)
            out << score << '\t' << key.second << '\t' << std::filesystem::path(key.first).u8string() << '\n';
    }
    MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void PreloadHotChunks() {
    std::vector<std::pair<Key, uint64_t>> ranked;
    {
        std::lock_guard lock(S().statsLock);
        ranked.assign(S().stats.begin(), S().stats.end());
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](auto& a, auto& b) { return a.second > b.second; });

    MEMORYSTATUSEX memory{sizeof(memory)};
    GlobalMemoryStatusEx(&memory);
    const size_t budget = static_cast<size_t>(memory.ullAvailPhys / 3 / kChunk);

    std::map<std::wstring, std::vector<uint64_t>> selected;
    for (size_t i = 0; i < ranked.size() && i < budget; ++i)
        selected[ranked[i].first.first].push_back(ranked[i].first.second);

    uint64_t total = 0;
    for (auto& [path, chunks] : selected) {
        HANDLE file = realCreateFileW(path.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        LARGE_INTEGER size{};
        GetFileSizeEx(file, &size);
        HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping) {
            std::sort(chunks.begin(), chunks.end());
            for (uint64_t chunk : chunks) {
                const uint64_t offset = chunk * kChunk;
                if (offset >= uint64_t(size.QuadPart)) continue;
                const size_t length = static_cast<size_t>(std::min<uint64_t>(kChunk, size.QuadPart - offset));
                void* view = MapViewOfFile(mapping, FILE_MAP_READ, DWORD(offset >> 32), DWORD(offset), length);
                if (!view) continue;
                WIN32_MEMORY_RANGE_ENTRY range{view, length};
                if (PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0)) total += length;
                UnmapViewOfFile(view);
            }
            realCloseHandle(mapping);
        }
        realCloseHandle(file);
    }
    Log("preloaded %llu MiB", static_cast<unsigned long long>(total >> 20));
}

}