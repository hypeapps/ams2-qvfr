#include "context_hooks.h"

#include <windows.h>

#include <MinHook.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>

#include "common.h"
#include "context_methods.h"
#include "diag.h"
#include "hooks.h"

namespace qvfr::ctxhooks {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kSlots = 134;  // ID3D11DeviceContext1's methods

struct Hook {
    int slot;
    const char* name;
    void* detour;
    void** original;
    void* target;                 // the function without the lock
    void* trampoline;
    void* second = nullptr;       // the function with the lock; null: none, or not created yet
};

// d3d11.dll's functions per slot. After a Flush the vtable holds other ones up to the next draw or bind; those call
// the function without the lock.
struct Tables {
    void* plain[kSlots];
    void* plainFlushed[kSlots];
    void* lockedFirst[kSlots];
    void* locked[kSlots];
    void* lockedFlushed[kSlots];
};

std::mutex g_m;
std::vector<Hook> g_hooks;
Tables g_tables;
int g_tablesState = 0;  // 0 not read yet, 1 there, -1 not available
int g_on = 0;           // the second hooks: 1 on, 0 off, -1 not known (OnAllSwitched)
bool g_allOff = false;  // hooks::DisableAll, and no hook created since
bool g_failed = false;  // a second hook could not be made: they stay off
bool g_foreign = false;

void** Vtable(ID3D11DeviceContext* ctx) { return *(void***)ctx; }

bool Protected(ID3D11DeviceContext* ctx) {
    ComPtr<ID3D11Multithread> mt;
    return SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&mt))) && mt->GetMultithreadProtected();
}

// Reads both sets of functions from a device of our own.
bool TablesLocked() {
    if (g_tablesState) return g_tablesState > 0;
    g_tablesState = -1;
    HMODULE d3d = LoadLibraryW(L"d3d11.dll");
    auto create = d3d ? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d, "D3D11CreateDevice") : nullptr;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const HRESULT hr = create ? create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                       nullptr, &ctx)
                              : E_NOINTERFACE;
    ComPtr<ID3D11DeviceContext1> ctx1;
    ComPtr<ID3D11Multithread> mt;
    if (FAILED(hr) || FAILED(ctx.As(&ctx1)) || FAILED(ctx.As(&mt))) {
        Log("Context hooks: no device to read Direct3D's functions from (0x%08lX)", (unsigned long)hr);
        return false;
    }
    auto read = [&](void** out) { memcpy(out, Vtable(ctx1.Get()), sizeof(void*) * kSlots); };
    read(g_tables.plain);
    ctx->Flush();
    read(g_tables.plainFlushed);
    mt->SetMultithreadProtected(TRUE);
    read(g_tables.lockedFirst);
    ctx->ClearState();  // no module hooks it, unlike the draws
    read(g_tables.locked);
    ctx->Flush();
    read(g_tables.lockedFlushed);
    g_tablesState = 1;
    return true;
}

bool KnownLocked(int slot, const void* fn) {
    const Tables& t = g_tables;
    return fn == t.plain[slot] || fn == t.plainFlushed[slot] || fn == t.lockedFirst[slot] || fn == t.locked[slot] ||
           fn == t.lockedFlushed[slot];
}

// Direct3D's own function (not another mod's wrapper) whose twin with the lock is not the same one.
bool HasTwinLocked(const Hook& h) {
    const Tables& t = g_tables;
    return (h.target == t.plain[h.slot] || h.target == t.plainFlushed[h.slot]) && t.locked[h.slot] != h.target;
}

// The originals while the protection is on: the function without the lock, with the lock taken here. Never d3d11.dll's
// own function with the lock: when the context's state must be set again (SwapDeviceContextState, another thread's
// work) that one goes through the hooked function without the lock, whose detour would call it again without end.
void* g_plain[kSlots];  // the trampolines to the functions without the lock
ComPtr<ID3D11Multithread> g_lock;             // of g_lockCtx, the game's context
std::atomic<ID3D11Multithread*> g_lockNow{nullptr};
std::atomic<ID3D11DeviceContext*> g_lockCtx{nullptr};
thread_local bool t_settling = false;

ID3D11Multithread* LockOf(ID3D11DeviceContext* c, bool& release) {
    release = false;
    if (c == g_lockCtx.load(std::memory_order_acquire)) return g_lockNow.load(std::memory_order_relaxed);
    ID3D11Multithread* m = nullptr;  // another device's context
    release = SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&m)));
    return m;
}

void Unlock(ID3D11Multithread* m, bool release) {
    if (m) m->Leave();
    if (release) m->Release();
}

// With state still to be set again the functions without the lock would work on the old one. Any call through the
// vtable sets it; this one changes nothing and no module hooks it. Its own calls into the detours do not come here
// again.
__declspec(noinline) void Settle(ID3D11DeviceContext* c) {
    if (t_settling) return;
    t_settling = true;
    __try {
        D3D11_PRIMITIVE_TOPOLOGY t;
        c->IAGetPrimitiveTopology(&t);
    } __finally {
        t_settling = false;
    }
}

template <int Slot, class R, class... A>
R STDMETHODCALLTYPE Locked(ID3D11DeviceContext* c, A... a) {
    const auto plain = (R(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, A...))g_plain[Slot];
    bool release;
    ID3D11Multithread* const m = LockOf(c, release);
    // No return inside __try: leaving it that way unwinds the stack, 300 ns per call.
    if constexpr (std::is_void_v<R>) {
        if (m) m->Enter();
        __try {
            if (Vtable(c)[Slot] != g_tables.locked[Slot]) Settle(c);
            plain(c, a...);
        } __finally {
            Unlock(m, release);
        }
    } else {
        R r{};
        if (m) m->Enter();
        __try {
            if (Vtable(c)[Slot] != g_tables.locked[Slot]) Settle(c);
            r = plain(c, a...);
        } __finally {
            Unlock(m, release);
        }
        return r;
    }
}

template <int Slot, class R, class C, class... A>
void* LockedFor(R (STDMETHODCALLTYPE C::*)(A...)) {
    return (void*)&Locked<Slot, R, A...>;
}

// Null: a method context_methods.h does not list.
void* LockedOriginal(int slot) {
    switch (slot) {
#define X(s, name) \
    case s: return LockedFor<s>(&ID3D11DeviceContext1::name);
        QVFR_CONTEXT_METHODS(X)
#undef X
    }
    return nullptr;
}

void SetLock(ID3D11DeviceContext* ctx) {
    if (g_lockCtx.load(std::memory_order_relaxed) == ctx) return;
    ComPtr<ID3D11Multithread> m;
    if (ctx) ctx->QueryInterface(IID_PPV_ARGS(&m));
    g_lockCtx.store(nullptr, std::memory_order_release);
    g_lockNow.store(m.Get(), std::memory_order_relaxed);
    g_lockCtx.store(m ? ctx : nullptr, std::memory_order_release);
    g_lock = m;
}

// The second hooks of every method that has none yet, enabled in one step: MinHook stops all threads for each one.
bool SwitchLocked(bool on) {
    int made = 0;
    if (on) {
        for (Hook& h : g_hooks) {
            if (h.second || !HasTwinLocked(h)) continue;
            void* fn = g_tables.locked[h.slot];
            if (!LockedOriginal(h.slot)) {
                Log("Context hooks: ERROR: no original with the lock for %s (slot %d)", h.name, h.slot);
                return false;
            }
            const MH_STATUS st = MH_CreateHook(fn, h.detour, nullptr);
            if (st != MH_OK) {
                Log("Context hooks: cannot hook %s with the lock at %p (%s)", h.name, fn, MH_StatusToString(st));
                return false;
            }
            h.second = fn;
            g_plain[h.slot] = h.trampoline;
            ++made;
        }
    }
    for (Hook& h : g_hooks) {
        if (!h.second) continue;
        const MH_STATUS st = on ? MH_QueueEnableHook(h.second) : MH_QueueDisableHook(h.second);
        if (st != MH_OK) return false;
    }
    // On: the originals first, as the game's device already needs the lock. Off: last, after the detours left them.
    if (on)
        for (Hook& h : g_hooks)
            if (h.second) *h.original = LockedOriginal(h.slot);
    const MH_STATUS st = MH_ApplyQueued();
    if (!on)
        for (Hook& h : g_hooks) *h.original = h.trampoline;
    if (st != MH_OK) {
        Log("Context hooks: switching failed (%s)", MH_StatusToString(st));
        return false;
    }
    if (!on || made)
        Log("Context hooks: Direct3D's multithread protection is %s; %d of %zu methods hooked on their functions with "
            "the lock too",
            on ? "on" : "off again", (int)std::count_if(g_hooks.begin(), g_hooks.end(), [&](const Hook& h) {
                return on && h.second;
            }),
            g_hooks.size());
    return true;
}

void ReportFailure() {
    diag::Report(diag::Level::Warning, "d3d11-lock",
                 "Another mod in the game turned on Direct3D's multithread protection and this mod could not follow "
                 "it. The headset image may be blurry or wrong. If you use Zero to Apex, turn off its VR panel and "
                 "start the game again.");
}

}  // namespace

void* Function(ID3D11DeviceContext* ctx, int slot) {
    if (!ctx || slot < 0 || slot >= kSlots) return nullptr;
    Settle(ctx);  // right after the protection or the state changed the vtable holds other functions for one call
    std::lock_guard lock(g_m);
    void* fn = Vtable(ctx)[slot];
    // With the protection on the vtable holds the functions with the lock: Follow hooks those at the frame start.
    if (Protected(ctx) && TablesLocked() && KnownLocked(slot, fn)) fn = g_tables.plain[slot];
    return fn;
}

bool CreateOn(void* function, int slot, void* detour, void** original, const char* name) {
    if (!function || slot < 0 || slot >= kSlots) return false;
    std::lock_guard lock(g_m);
    if (!hooks::CreateAt(function, detour, original, name)) return false;
    g_hooks.push_back({slot, name, detour, original, function, *original});
    g_allOff = false;
    return true;
}

bool Create(ID3D11DeviceContext* ctx, int slot, void* detour, void** original, const char* name) {
    return CreateOn(Function(ctx, slot), slot, detour, original, name);
}

bool Sees(ID3D11DeviceContext* ctx, int slot) {
    if (!ctx || slot < 0 || slot >= kSlots) return false;
    Settle(ctx);
    std::lock_guard lock(g_m);
    const void* now = Vtable(ctx)[slot];
    for (const Hook& h : g_hooks) {
        if (h.slot != slot) continue;
        if (now == h.target) return true;
        return g_on == 1 && g_tablesState > 0 && HasTwinLocked(h) && KnownLocked(slot, now);
    }
    return false;
}

void Follow(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    std::lock_guard lock(g_m);
    if (g_failed || g_allOff || g_hooks.empty()) return;
    const bool on = Protected(ctx);
    if (!on && g_on == 0) return;
    if (on) SetLock(ctx);
    // On: hooks created since the last frame still need their second one.
    if (on && g_on == 1 && std::none_of(g_hooks.begin(), g_hooks.end(), [](const Hook& h) {
            return !h.second && HasTwinLocked(h);
        }))
        return;
    if (!on && g_tablesState <= 0) {
        g_on = 0;
        return;
    }
    const bool tables = TablesLocked();
    if (tables && on && !g_foreign) {
        for (const Hook& h : g_hooks) {
            const void* now = Vtable(ctx)[h.slot];
            if (now == h.target || KnownLocked(h.slot, now)) continue;
            g_foreign = true;
            Log("Context hooks: ERROR: the game's context calls %s at %p, not one of Direct3D's known functions",
                h.name, now);
            ReportFailure();
            break;
        }
    }
    if (!tables || !SwitchLocked(on)) {
        g_failed = true;
        for (Hook& h : g_hooks) {
            if (h.second) MH_DisableHook(h.second);
            *h.original = h.trampoline;
        }
        g_on = 0;
        ReportFailure();
        return;
    }
    if (!on) SetLock(nullptr);
    const bool first = on && g_on != 1;
    g_on = on ? 1 : 0;
    diag::Set("Direct3D", on ? "multithread protection on (turned on by another mod), hooks follow it"
                             : "multithread protection off again");
    if (first)
        diag::Report(diag::Level::Info, "d3d11-lock-on",
                     "Another mod in the game turned on Direct3D's multithread protection (Zero to Apex does it when "
                     "its VR panel opens). This mod follows it; the protection itself costs a little CPU time.");
}

void OnAllSwitched(bool on) {
    std::lock_guard lock(g_m);
    g_allOff = !on;
    if (!on || g_tablesState <= 0) return;
    if (!g_failed) {
        g_on = -1;
        return;
    }
    for (Hook& h : g_hooks)
        if (h.second) MH_DisableHook(h.second);
}

TestState TestGet() {
    std::lock_guard lock(g_m);
    TestState t;
    t.hooks = g_hooks.size();
    t.second = std::count_if(g_hooks.begin(), g_hooks.end(), [](const Hook& h) { return h.second != nullptr; });
    t.on = g_on == 1;
    return t;
}

}  // namespace qvfr::ctxhooks
