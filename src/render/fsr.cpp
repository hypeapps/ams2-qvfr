// AMD FSR on our own D3D12 device (fsr.h), on the bridge of d3d12_bridge.h.
#include "fsr.h"

#include <windows.h>

#include <d3d11_4.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "common.h"

using Microsoft::WRL::ComPtr;

namespace qvfr::fsr {

unsigned AdapterVendor(ID3D11Device* device) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&desc)))
        return 0;
    return desc.VendorId;
}

}  // namespace qvfr::fsr

#ifdef QVFR_HAVE_FSR
#include <bcrypt.h>
#include <d3d12.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <vector>

#include <dx12/ffx_api_dx12.h>
#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_upscale.h>

#include "d3d12_bridge.h"
#include "sysinfo.h"

#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

namespace qvfr::fsr {

struct View : BridgeView {
    unsigned width = 0, height = 0, outWidth = 0, outHeight = 0;
    ffxContext context = nullptr;
};

namespace {

// AMD's runtime: loaded once, kept for the process.
struct Runtime {
    HMODULE loader = nullptr, upscaler = nullptr;
    std::wstring folder;
    ffxFunctions ffx{};
} rt;

void Destroy(BridgeView* bv) {
    auto* v = static_cast<View*>(bv);
    if (v->context && rt.ffx.DestroyContext) rt.ffx.DestroyContext(&v->context, nullptr);
    delete v;
}

D3D12Bridge bridge("FSR", "FSR's output", Destroy);

struct State {
    Provider provider = Provider::Newest;
    uint64_t overrideId = 0;  // the provider asked for (0: the runtime's own choice, the newest)
    std::string providers, inUse;
} s;

std::atomic<int> messagesLogged{0};

// The runtime's own warnings and errors, the first few dozen a session.
void OnMessage(uint32_t type, const wchar_t* message) {
    if (messagesLogged.fetch_add(1) >= 40) return;
    std::wstring line = message ? message : L"";
    while (!line.empty() && (line.back() == L'\n' || line.back() == L'\r')) line.pop_back();
    Log("FSR: the runtime says (%s): %s", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", Narrow(line).c_str());
}

constexpr const wchar_t* kUpscalerDll = L"amd_fidelityfx_upscaler_dx12.dll";
constexpr const wchar_t* kLoaderDll = L"amd_fidelityfx_loader_dx12.dll";

std::wstring ExeFolder() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n == MAX_PATH) return {};
    return fs::path(std::wstring(path, n)).parent_path().wstring();
}

bool HasBoth(const std::wstring& folder) {
    return !folder.empty() && GetFileAttributesW((folder + L"\\" + kUpscalerDll).c_str()) != INVALID_FILE_ATTRIBUTES &&
           GetFileAttributesW((folder + L"\\" + kLoaderDll).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Opens `path` without write or delete sharing (so it can't be swapped between this check and the load) and checks
// its Authenticode signature is valid and AMD's. No UI, revocation from the cache only (no network stall).
// INVALID_HANDLE_VALUE (and `why`) when it isn't; the caller closes the handle once the DLL is loaded.
HANDLE OpenSignedByAmd(const std::wstring& path, std::string& why) {
    const HANDLE file =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        why = "couldn't be opened (error " + std::to_string(GetLastError()) + ")";
        return file;
    }
    WINTRUST_FILE_INFO info{sizeof(info)};
    info.pcwszFilePath = path.c_str();
    info.hFile = file;
    WINTRUST_DATA data{sizeof(data)};
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG trust = WinVerifyTrust(nullptr, &action, &data);
    wchar_t signer[256] = L"";
    if (trust == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(data.hWVTStateData);
        CRYPT_PROVIDER_SGNR* sgnr = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        if (sgnr && sgnr->csCertChain && sgnr->pasCertChain && sgnr->pasCertChain[0].pCert)
            CertGetNameStringW(sgnr->pasCertChain[0].pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, signer, 256);
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &data);
    if (trust == ERROR_SUCCESS && std::wcsstr(signer, L"Advanced Micro Devices")) return file;
    CloseHandle(file);
    char text[160];
    if (trust != ERROR_SUCCESS)
        std::snprintf(text, sizeof(text), "has no valid signature (WinVerifyTrust 0x%08lx)", static_cast<unsigned long>(trust));
    else
        std::snprintf(text, sizeof(text), "isn't signed by AMD (signer \"%s\")", Narrow(signer).c_str());
    why = text;
    return INVALID_HANDLE_VALUE;
}

// AMD's two DLLs from the first folder holding both, signed by AMD: the upscaler first and by its full path, so the
// loader finds it already loaded and takes no other copy.
bool LoadRuntime(const std::wstring& dllFolder, std::string& why) {
    std::vector<std::wstring> folders;
    if (!dllFolder.empty()) folders.push_back(dllFolder);
    const std::wstring spare = FsrSpareDir().wstring();
    if (!spare.empty()) folders.push_back(spare);
    folders.push_back(ExeFolder());
    std::string refused;  // the last unsigned pair's reason, if no folder had a signed one
    for (const std::wstring& f : folders) {
        if (!HasBoth(f)) continue;
        const std::wstring upscalerPath = f + L"\\" + kUpscalerDll, loaderPath = f + L"\\" + kLoaderDll;
        std::string bad;
        const HANDLE upscalerFile = OpenSignedByAmd(upscalerPath, bad);
        const HANDLE loaderFile =
            upscalerFile != INVALID_HANDLE_VALUE ? OpenSignedByAmd(loaderPath, bad) : INVALID_HANDLE_VALUE;
        if (loaderFile == INVALID_HANDLE_VALUE) {
            if (upscalerFile != INVALID_HANDLE_VALUE) CloseHandle(upscalerFile);
            refused = std::string(upscalerFile != INVALID_HANDLE_VALUE ? "amd_fidelityfx_loader_dx12.dll "
                                                                       : "amd_fidelityfx_upscaler_dx12.dll ") +
                      bad;
            Log("FSR: refused AMD's FSR DLLs in %s: %s", Narrow(f).c_str(), refused.c_str());
            continue;
        }
        // The handles, shared for reading only, keep both files as checked until loaded.
        const DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
        rt.upscaler = LoadLibraryExW(upscalerPath.c_str(), nullptr, flags);
        rt.loader = rt.upscaler ? LoadLibraryExW(loaderPath.c_str(), nullptr, flags) : nullptr;
        const DWORD error = GetLastError();
        CloseHandle(upscalerFile);
        CloseHandle(loaderFile);
        if (!rt.loader) {
            if (rt.upscaler) FreeLibrary(rt.upscaler);
            rt.upscaler = nullptr;
            char text[200];
            std::snprintf(text, sizeof(text), "AMD's FSR DLLs in the folder found couldn't be loaded (error %lu)", error);
            why = bridge.failure = text;
            return false;
        }
        ffxLoadFunctions(&rt.ffx, rt.loader);
        if (!rt.ffx.CreateContext || !rt.ffx.DestroyContext || !rt.ffx.Query || !rt.ffx.Dispatch) {
            FreeLibrary(rt.loader);
            FreeLibrary(rt.upscaler);
            rt.loader = rt.upscaler = nullptr;
            rt.ffx = {};
            why = bridge.failure = "amd_fidelityfx_loader_dx12.dll lacks the FSR API's functions";
            return false;
        }
        rt.folder = f;
        Log("FSR: AMD's runtime loaded from %s", Narrow(f).c_str());
        if (f == spare) {
            // Not our copy: say whether it is the build the package pins (tools/package.ps1, AMD FSR SDK 2.4.0).
            const std::string sha = sysinfo::HashFile(upscalerPath, BCRYPT_SHA256_ALGORITHM);
            const bool tested = sha == "aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace";
            Log("FSR: %s SHA256 %s (%s)", Narrow(kUpscalerDll).c_str(), sha.c_str(),
                tested ? "the tested build" : "an untested build");
        }
        return true;
    }
    if (!refused.empty()) {
        why = bridge.failure = "AMD's FSR DLLs weren't loaded: " + refused;
        return false;
    }
    why = bridge.failure = "amd_fidelityfx_upscaler_dx12.dll and amd_fidelityfx_loader_dx12.dll aren't both in " +
                           RuntimeDirName() + (spare.empty() ? "" : ", in " + Narrow(spare)) + " or beside the game";
    return false;
}

// "FSR 3.1.5" -> 3, 1, 5 (missing parts 0).
void VersionOf(const char* name, int (&v)[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!name) return;
    const char* p = name;
    while (*p && (*p < '0' || *p > '9')) ++p;
    for (int i = 0; i < 3 && *p; ++i) {
        v[i] = std::atoi(p);
        while (*p >= '0' && *p <= '9') ++p;
        if (*p != '.') break;
        ++p;
    }
}

// The runtime's providers on this device, logged by name; the one Provider asks for chosen (0: no override).
void ChooseProvider() {
    uint64_t count = 0;
    ffxQueryDescGetVersions q{};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = bridge.device();
    q.outputCount = &count;
    if (rt.ffx.Query(nullptr, &q.header) != FFX_API_RETURN_OK || count == 0 || count > 64) {
        s.providers = "(the runtime lists none)";
        return;
    }
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    q.versionIds = ids.data();
    q.versionNames = names.data();
    if (rt.ffx.Query(nullptr, &q.header) != FFX_API_RETURN_OK) {
        s.providers = "(the runtime's list couldn't be read)";
        return;
    }
    s.providers.clear();
    int best[3] = {-1, 0, 0};
    for (uint64_t i = 0; i < count; ++i) {
        const char* name = names[i] ? names[i] : "?";
        if (!s.providers.empty()) s.providers += ", ";
        s.providers += name;
        int v[3];
        VersionOf(name, v);
        if (s.provider == Provider::Fsr3 && v[0] == 3 &&
            (v[0] > best[0] || (v[0] == best[0] && (v[1] > best[1] || (v[1] == best[1] && v[2] > best[2]))))) {
            best[0] = v[0], best[1] = v[1], best[2] = v[2];
            s.overrideId = ids[i];
        }
    }
    if (s.provider == Provider::Fsr3 && !s.overrideId)
        Log("FSR: FSR 3.x asked for, but the runtime offers none on this GPU (%s): its newest instead", s.providers.c_str());
}

}  // namespace

bool Built() { return true; }

bool Start(ID3D11Device* device, const std::wstring& dllFolder, Provider provider, std::string& why) {
    if (bridge.tried) {
        why = bridge.failure;
        return bridge.started;
    }
    bridge.tried = true;
    s.provider = provider;
    ComPtr<IDXGIAdapter> adapter;
    if (!bridge.open_game_device(device, adapter, why)) return false;
    // AMD's DLLs before our device: checked and loaded first.
    if (!rt.upscaler && !LoadRuntime(dllFolder, why)) return false;
    if (!bridge.create_device(adapter.Get(), why)) return false;
    ChooseProvider();
    Log("FSR: ready; the runtime offers %s on this GPU", s.providers.c_str());
    bridge.started = true;
    return true;
}

std::string Providers() { return s.providers; }
std::string ProviderInUse() { return s.inUse; }

View* Create(const CreateInfo& info, unsigned& result) {
    result = FFX_API_RETURN_ERROR;
    if (!bridge.started || !info.width || !info.height || !info.outWidth || !info.outHeight) return nullptr;
    auto* v = new View;
    v->width = info.width, v->height = info.height, v->outWidth = info.outWidth, v->outHeight = info.outHeight;
    HRESULT hr = S_OK;
    if (!bridge.make_view(v, info.width, info.height, info.colour, info.outWidth, info.outHeight, info.output, hr)) {
        result = static_cast<unsigned>(hr);
        bridge.discard(v);
        return nullptr;
    }
    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    // HDR linear colour (the scene before the game's tone mapping), FSR's own exposure, reversed depth with an infinite
    // far plane, vectors at the render size.
    desc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE |
                 FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
                 (info.mvJittered ? FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0u);
    desc.maxRenderSize = {info.width, info.height};
    desc.maxUpscaleSize = {info.outWidth, info.outHeight};
    desc.fpMessage = &OnMessage;
    ffxCreateContextDescUpscaleVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    version.version = FFX_UPSCALER_VERSION;
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = bridge.device();
    ffxOverrideVersion over{};
    over.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    over.versionId = s.overrideId;
    desc.header.pNext = &version.header;
    version.header.pNext = &backend.header;
    backend.header.pNext = s.overrideId ? &over.header : nullptr;
    ffxReturnCode_t r = rt.ffx.CreateContext(&v->context, &desc.header, nullptr);
    if (r != FFX_API_RETURN_OK) {  // an older runtime than these headers: without the version this build was made with
        v->context = nullptr;
        desc.header.pNext = &backend.header;
        const ffxReturnCode_t again = rt.ffx.CreateContext(&v->context, &desc.header, nullptr);
        if (again == FFX_API_RETURN_OK)
            Log("FSR: the runtime refused this build's FSR API version (%u.%u.%u, result %u): made without it",
                FFX_UPSCALER_VERSION_MAJOR, FFX_UPSCALER_VERSION_MINOR, FFX_UPSCALER_VERSION_PATCH, r);
        r = again;
    }
    result = r;
    if (r != FFX_API_RETURN_OK || !v->context) {
        v->context = nullptr;
        bridge.discard(v);
        return nullptr;
    }
    if (s.inUse.empty()) {
        ffxQueryGetProviderVersion pv{};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (rt.ffx.Query(&v->context, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
            s.inUse = pv.versionName;
        else
            s.inUse = "(not named)";
    }
    return v;
}

Textures TexturesOf(View* v) {
    Textures t;
    if (v) {
        t.colour = v->colour11.Get();
        t.depth = v->depth11.Get();
        t.vectors = v->vectors11.Get();
        t.output = v->output11.Get();
    }
    return t;
}

bool Evaluate(ID3D11DeviceContext* context, View* v, const Evaluation& e, unsigned& result) {
    result = FFX_API_RETURN_ERROR;
    if (!bridge.started || !context || !v || !v->context) return false;
    D3D12Bridge::Evaluating ev;
    if (!bridge.begin_evaluation(context, v, kBacklog, kBehind, result, ev)) return false;
    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = bridge.list();
    d.color = ffxApiGetResourceDX12(v->colour.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.depth = ffxApiGetResourceDX12(v->depth.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = ffxApiGetResourceDX12(v->vectors.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.output = ffxApiGetResourceDX12(v->output.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    d.motionVectorScale = {e.mvScaleX, e.mvScaleY};
    d.jitterOffset = {e.jitterX, e.jitterY};
    d.renderSize = {e.width ? e.width : v->width, e.height ? e.height : v->height};
    d.upscaleSize = {v->outWidth, v->outHeight};
    d.enableSharpening = e.sharpness > 0;
    d.sharpness = e.sharpness;
    d.frameTimeDelta = e.frameMs;
    d.preExposure = 1.0f;
    d.reset = e.reset;
    d.cameraNear = e.cameraNear;
    d.cameraFar = e.cameraFar;
    d.cameraFovAngleVertical = e.fovY;
    d.viewSpaceToMetersFactor = 1.0f;
    const ffxReturnCode_t r = rt.ffx.Dispatch(&v->context, &d.header);
    // Submitted whatever FSR answered.
    if (!bridge.end_evaluation(v, ev)) return false;
    result = r;
    return r == FFX_API_RETURN_OK;
}

void Release(ID3D11DeviceContext* context, View* v, IUnknown* const* keep, unsigned count) {
    bridge.release(context, v, keep, count);
}

void Collect() { bridge.collect(); }

unsigned PendingReleases() { return bridge.released(); }

bool DeviceLost() { return bridge.device_lost(); }

double TakeGpuMs(View* v) { return bridge.take_gpu_ms(v); }

void Shutdown(ID3D11DeviceContext* context) {
    // AMD's DLLs stay loaded for the process (a later session takes them again; unloading a runtime that may keep
    // threads or callbacks is not ours to risk).
    if (bridge.shutdown(context, "FSR")) bridge.reset();
    s = State{};
    messagesLogged = 0;
}

}  // namespace qvfr::fsr

#else  // no FSR SDK headers in this build

namespace qvfr::fsr {

struct View {};

bool Built() { return false; }
bool Start(ID3D11Device*, const std::wstring&, Provider, std::string& why) {
    why = "this build has no AMD FSR SDK (tools/fetch_fsr_sdk.ps1)";
    return false;
}
std::string Providers() { return {}; }
std::string ProviderInUse() { return {}; }
View* Create(const CreateInfo&, unsigned& result) {
    result = 0;
    return nullptr;
}
Textures TexturesOf(View*) { return {}; }
bool Evaluate(ID3D11DeviceContext*, View*, const Evaluation&, unsigned& result) {
    result = 0;
    return false;
}
void Release(ID3D11DeviceContext*, View*, IUnknown* const*, unsigned) {}
void Collect() {}
unsigned PendingReleases() { return 0; }
bool DeviceLost() { return false; }
double TakeGpuMs(View*) { return 0; }
void Shutdown(ID3D11DeviceContext*) {}

}  // namespace qvfr::fsr

#endif
