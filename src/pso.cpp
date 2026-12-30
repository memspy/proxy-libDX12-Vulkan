#include "common.h"

#include <MinHook.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fw {
namespace {

enum Type : uint32_t { RootSignature = 1, Graphics = 2, Compute = 3 };
struct Header { uint32_t type; uint32_t size; uint64_t hash; };
struct Record { Header header; std::vector<uint8_t> data; };

struct State {
    std::mutex lock;
    std::set<std::pair<uint32_t, uint64_t>> seen;
    std::unordered_map<void*, uint64_t> roots;
    std::vector<Record> loaded;
    std::ofstream out;
    ID3D12Device* device = nullptr;
    std::string driver;
};

State& S() {
    static State* state = new State;
    return *state;
}

using GraphicsFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using ComputeFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using RootFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);

GraphicsFn realGraphics;
ComputeFn realCompute;
RootFn realRoot;

uint64_t Hash(const void* data, size_t size) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ull;
    return hash;
}

struct Writer {
    std::vector<uint8_t> data;
    void Put(const void* source, size_t size) {
        auto* bytes = static_cast<const uint8_t*>(source);
        if (size) data.insert(data.end(), bytes, bytes + size);
    }
    template <typename T> void Value(const T& value) { Put(&value, sizeof(T)); }
};

struct Reader {
    const uint8_t* cursor;
    size_t left;
    bool ok = true;
    const uint8_t* Take(size_t size) {
        if (!ok || size > left) { ok = false; return nullptr; }
        auto* result = cursor;
        cursor += size;
        left -= size;
        return result;
    }
    template <typename T> T Value() {
        T value{};
        if (auto* p = Take(sizeof(T))) memcpy(&value, p, sizeof(T));
        return value;
    }
};

void Store(Type type, uint64_t hash, const std::vector<uint8_t>& data) {
    std::lock_guard lock(S().lock);
    if (!S().seen.insert({type, hash}).second) return;
    const Header header{type, static_cast<uint32_t>(data.size()), hash};
    S().out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    S().out.write(reinterpret_cast<const char*>(data.data()), data.size());
    S().out.flush();
}

bool RootHash(ID3D12RootSignature* root, uint64_t& hash) {
    hash = 0;
    if (!root) return true;
    std::lock_guard lock(S().lock);
    auto it = S().roots.find(root);
    if (it == S().roots.end()) return false;
    hash = it->second;
    return true;
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC Normalize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& s) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
    memset(&d, 0, sizeof(d));
    d.BlendState.AlphaToCoverageEnable = s.BlendState.AlphaToCoverageEnable;
    d.BlendState.IndependentBlendEnable = s.BlendState.IndependentBlendEnable;
    for (int i = 0; i < 8; ++i) {
        auto& t = d.BlendState.RenderTarget[i];
        auto& f = s.BlendState.RenderTarget[i];
        t.BlendEnable = f.BlendEnable;
        t.LogicOpEnable = f.LogicOpEnable;
        t.SrcBlend = f.SrcBlend;
        t.DestBlend = f.DestBlend;
        t.BlendOp = f.BlendOp;
        t.SrcBlendAlpha = f.SrcBlendAlpha;
        t.DestBlendAlpha = f.DestBlendAlpha;
        t.BlendOpAlpha = f.BlendOpAlpha;
        t.LogicOp = f.LogicOp;
        t.RenderTargetWriteMask = f.RenderTargetWriteMask;
        d.RTVFormats[i] = s.RTVFormats[i];
    }
    d.SampleMask = s.SampleMask;
    d.RasterizerState = s.RasterizerState;
    d.DepthStencilState.DepthEnable = s.DepthStencilState.DepthEnable;
    d.DepthStencilState.DepthWriteMask = s.DepthStencilState.DepthWriteMask;
    d.DepthStencilState.DepthFunc = s.DepthStencilState.DepthFunc;
    d.DepthStencilState.StencilEnable = s.DepthStencilState.StencilEnable;
    d.DepthStencilState.StencilReadMask = s.DepthStencilState.StencilReadMask;
    d.DepthStencilState.StencilWriteMask = s.DepthStencilState.StencilWriteMask;
    d.DepthStencilState.FrontFace = s.DepthStencilState.FrontFace;
    d.DepthStencilState.BackFace = s.DepthStencilState.BackFace;
    d.IBStripCutValue = s.IBStripCutValue;
    d.PrimitiveTopologyType = s.PrimitiveTopologyType;
    d.NumRenderTargets = s.NumRenderTargets;
    d.DSVFormat = s.DSVFormat;
    d.SampleDesc = s.SampleDesc;
    d.NodeMask = s.NodeMask;
    d.Flags = s.Flags;
    d.InputLayout.NumElements = s.InputLayout.NumElements;
    d.VS.BytecodeLength = s.VS.BytecodeLength;
    d.PS.BytecodeLength = s.PS.BytecodeLength;
    d.DS.BytecodeLength = s.DS.BytecodeLength;
    d.HS.BytecodeLength = s.HS.BytecodeLength;
    d.GS.BytecodeLength = s.GS.BytecodeLength;
    return d;
}

void RecordGraphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    uint64_t root;
    if (desc.StreamOutput.NumEntries || desc.StreamOutput.NumStrides || !RootHash(desc.pRootSignature, root)) return;
    Writer writer;
    writer.Value(Normalize(desc));
    writer.Value(root);
    for (auto* shader : {&desc.VS, &desc.PS, &desc.DS, &desc.HS, &desc.GS})
        writer.Put(shader->pShaderBytecode, shader->BytecodeLength);
    for (UINT i = 0; i < desc.InputLayout.NumElements; ++i) {
        auto element = desc.InputLayout.pInputElementDescs[i];
        const std::string name = element.SemanticName;
        element.SemanticName = nullptr;
        writer.Value(element);
        writer.Value(static_cast<uint32_t>(name.size()));
        writer.Put(name.data(), name.size());
    }
    Store(Graphics, Hash(writer.data.data(), writer.data.size()), writer.data);
}

void RecordCompute(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) {
    uint64_t root;
    if (!RootHash(desc.pRootSignature, root)) return;
    Writer writer;
    writer.Value(root);
    writer.Value(desc.NodeMask);
    writer.Value(desc.Flags);
    writer.Value(static_cast<uint64_t>(desc.CS.BytecodeLength));
    writer.Put(desc.CS.pShaderBytecode, desc.CS.BytecodeLength);
    Store(Compute, Hash(writer.data.data(), writer.data.size()), writer.data);
}

HRESULT STDMETHODCALLTYPE HookGraphics(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                       REFIID iid, void** out) {
    const HRESULT result = realGraphics(device, desc, iid, out);
    if (SUCCEEDED(result) && desc && out) RecordGraphics(*desc);
    return result;
}

HRESULT STDMETHODCALLTYPE HookCompute(ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                      REFIID iid, void** out) {
    const HRESULT result = realCompute(device, desc, iid, out);
    if (SUCCEEDED(result) && desc && out) RecordCompute(*desc);
    return result;
}

HRESULT STDMETHODCALLTYPE HookRoot(ID3D12Device* device, UINT node, const void* blob, SIZE_T size,
                                   REFIID iid, void** out) {
    const HRESULT result = realRoot(device, node, blob, size, iid, out);
    if (SUCCEEDED(result) && out && *out) {
        const uint64_t hash = Hash(blob, size);
        auto* bytes = static_cast<const uint8_t*>(blob);
        Store(RootSignature, hash, {bytes, bytes + size});
        std::lock_guard lock(S().lock);
        S().roots[*out] = hash;
    }
    return result;
}

void LoadDatabase() {
    const auto path = DataDir() / L"pso.bin";
    uintmax_t valid = 0;
    {
        std::ifstream in(path, std::ios::binary);
        Header header;
        while (in.read(reinterpret_cast<char*>(&header), sizeof(header))) {
            if (header.type < RootSignature || header.type > Compute || header.size > (64u << 20)) break;
            Record record{header, std::vector<uint8_t>(header.size)};
            if (!in.read(reinterpret_cast<char*>(record.data.data()), header.size)) break;
            valid += sizeof(header) + header.size;
            S().seen.insert({header.type, header.hash});
            S().loaded.push_back(std::move(record));
        }
    }
    std::error_code error;
    if (std::filesystem::exists(path, error)) std::filesystem::resize_file(path, valid, error);
    S().out.open(path, std::ios::binary | std::ios::app);
}

template <typename T>
T Export(const wchar_t* dll, const char* name) {
    HMODULE module = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return module ? reinterpret_cast<T>(GetProcAddress(module, name)) : nullptr;
}

bool CreateDevice() {
    auto createFactory = Export<decltype(&CreateDXGIFactory1)>(L"dxgi.dll", "CreateDXGIFactory1");
    auto createDevice = Export<PFN_D3D12_CREATE_DEVICE>(L"d3d12.dll", "D3D12CreateDevice");
    IDXGIFactory6* factory = nullptr;
    if (!createFactory || !createDevice || FAILED(createFactory(IID_PPV_ARGS(&factory)))) return false;
    IDXGIAdapter1* adapter = nullptr;
    if (SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                      IID_PPV_ARGS(&adapter)))) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        LARGE_INTEGER version{};
        adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version);
        S().driver = std::to_string(desc.VendorId) + ':' + std::to_string(desc.DeviceId) + ':' +
                     std::to_string(version.QuadPart);
        createDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&S().device));
        adapter->Release();
    }
    factory->Release();
    return S().device != nullptr;
}

bool Replay(const Record& record, const std::unordered_map<uint64_t, ID3D12RootSignature*>& roots) {
    Reader reader{record.data.data(), record.data.size()};
    ID3D12PipelineState* pipeline = nullptr;
    HRESULT result = E_FAIL;
    auto find = [&](uint64_t hash) -> ID3D12RootSignature* {
        auto it = roots.find(hash);
        return it == roots.end() ? nullptr : it->second;
    };

    if (record.header.type == Graphics) {
        auto desc = reader.Value<D3D12_GRAPHICS_PIPELINE_STATE_DESC>();
        const auto root = reader.Value<uint64_t>();
        desc.pRootSignature = find(root);
        for (auto* shader : {&desc.VS, &desc.PS, &desc.DS, &desc.HS, &desc.GS})
            shader->pShaderBytecode = shader->BytecodeLength ? reader.Take(shader->BytecodeLength) : nullptr;
        if (!reader.ok || desc.InputLayout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT) return false;
        std::vector<D3D12_INPUT_ELEMENT_DESC> elements(desc.InputLayout.NumElements);
        std::vector<std::string> names(elements.size());
        for (size_t i = 0; i < elements.size(); ++i) {
            elements[i] = reader.Value<D3D12_INPUT_ELEMENT_DESC>();
            const auto length = reader.Value<uint32_t>();
            if (auto* text = reader.Take(length)) names[i].assign(reinterpret_cast<const char*>(text), length);
            elements[i].SemanticName = names[i].c_str();
        }
        desc.InputLayout.pInputElementDescs = elements.data();
        if (reader.ok && (!root || desc.pRootSignature))
            result = realGraphics(S().device, &desc, IID_PPV_ARGS(&pipeline));
    } else {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        const auto root = reader.Value<uint64_t>();
        desc.pRootSignature = find(root);
        desc.NodeMask = reader.Value<UINT>();
        desc.Flags = reader.Value<D3D12_PIPELINE_STATE_FLAGS>();
        desc.CS.BytecodeLength = reader.Value<uint64_t>();
        desc.CS.pShaderBytecode = reader.Take(desc.CS.BytecodeLength);
        if (reader.ok && (!root || desc.pRootSignature))
            result = realCompute(S().device, &desc, IID_PPV_ARGS(&pipeline));
    }
    if (pipeline) pipeline->Release();
    return SUCCEEDED(result);
}

}

bool InstallPsoHooks() {
    LoadDatabase();
    if (!CreateDevice()) return false;
    void** table = *reinterpret_cast<void***>(S().device);
    auto hook = [&](int index, auto detour, auto* original) {
        return MH_CreateHook(table[index], reinterpret_cast<void*>(detour),
                             reinterpret_cast<void**>(original)) == MH_OK;
    };
    const bool ok = hook(10, &HookGraphics, &realGraphics) && hook(11, &HookCompute, &realCompute) &&
                    hook(16, &HookRoot, &realRoot);
    if (!ok) Log("d3d12 hooks failed");
    return ok;
}

void PrewarmPipelines() {
    const auto marker = DataDir() / L"driver.txt";
    std::string previous;
    std::ifstream(marker) >> previous;
    if (previous == S().driver) return;

    std::unordered_map<uint64_t, ID3D12RootSignature*> roots;
    std::vector<const Record*> pipelines;
    for (const auto& record : S().loaded) {
        if (record.header.type != RootSignature) {
            pipelines.push_back(&record);
            continue;
        }
        ID3D12RootSignature* root = nullptr;
        if (SUCCEEDED(realRoot(S().device, 0, record.data.data(), record.data.size(), IID_PPV_ARGS(&root))))
            roots[record.header.hash] = root;
    }

    std::atomic<size_t> next{0}, compiled{0};
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < std::max(1u, std::thread::hardware_concurrency() / 4); ++i)
        workers.emplace_back([&] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (size_t job; (job = next++) < pipelines.size();)
                if (Replay(*pipelines[job], roots)) ++compiled;
        });
    for (auto& worker : workers) worker.join();
    for (auto& [hash, root] : roots) root->Release();

    std::ofstream(marker, std::ios::trunc) << S().driver;
    Log("prewarmed %zu of %zu pipelines", compiled.load(), pipelines.size());
}

}