// Hook CPU profile (mvr_optimizations O1 step 0, [debug] hook_profile): the proxy's own time in its D3D11 detours and in
// the task hook, without the original call, per eye group and kind, measured with the TSC. Off by default: then every
// scope, Orig and Count is one inline relaxed load and predicted-not-taken branch (no call, no TLS lookup, no zeroing).
//
// Scope: the whole detour (the outermost one on the thread counts; a detour called by the proxy inside it is the
// outer one's work). Orig: the original call inside a detour; its time is taken out, and detours the original calls
// (the task's Execute) count on their own. Sub: a part measured inclusive (nested in the scopes), with its calls.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace qvfr::hookprof {

enum Kind : uint8_t {
    KDraw,       // Draw*, DrawIndexed* (sun_fx, mvr_pass, dlaa)
    KPsShader,   // PSSetShader (sun_fx)
    KVsShader,   // VSSetShader (mvr_pass)
    KVsCb,       // VSSetConstantBuffers(1) (mvr_pass)
    KPsCb,       // PSSetConstantBuffers(1) (mvr_pass)
    KPsSrv,      // PSSetShaderResources (clones)
    KOtherSrv,   // VS/GS/CSSetShaderResources (clones)
    KTargets,    // OMSetRenderTargets (quad), OMSetRenderTargetsAndUnorderedAccessViews (clones)
    KCsUav,      // CSSetUnorderedAccessViews (clones)
    KViewports,  // RSSetViewports (clones)
    KCopy,       // CopyResource, CopySubresourceRegion, ResolveSubresource, GenerateMips (clones)
    KClear,      // Clear*View (clones)
    KTask,       // RunTask (quad) without the task's Execute and the early focus run
    kKinds
};

enum Sub : uint8_t {
    SForwardDraw,   // mvr_pass ForwardDraw (per draw of a forward pass)
    SGbufDraw,      // mvr_pass GbufDraw (per draw of a G-buffer pass with two views)
    SSetViews,      // NvAPI_D3D_SetMultiViewMode
    SPsInfo,        // mvrps::InfoOf
    SVsPatched,     // mvrvs::IsPatched in VSSetShader
    SCloneMap,      // clones MapViews / MapRes past the live check (the mutex and the lookups)
    STaaDraw,       // taaviews::OnDraw
    SDlss,          // DLAA's check of a DrawIndexed for the TAA resolve (and its DLSS evaluation)
    kSubs
};

enum Counter : uint8_t {
    CPsSlot3Rebind,  // MVR forward or G-buffer draw: PS slot 3 rebound
    CTexBind,        // MVR forward draw: t21..t26 bound
    CTexBindSame,    //   of them with the same six views as the previous bind in this pass
    CPsGet,          // PSGetShader + PSGetShaderResources + PSGetConstantBuffers calls in MVR draws (O1 step 3: only
                     // those the hooks' state could not answer)
    kCounters
};

extern std::atomic<bool> g_on;
__forceinline bool On() noexcept { return g_on.load(std::memory_order_relaxed); }
// [debug] hook_fast (live): the shader memos (MemoSlot) spread addresses by a Fibonacci hash.
extern std::atomic<bool> g_fast;
inline bool Fast() { return g_fast.load(std::memory_order_relaxed); }
void SetFast(bool on);
// A memo slot of 2^bits for an object address: by its bits from 4 up, or (Fast) Fibonacci-hashed.
inline size_t MemoSlot(const void* p, unsigned bits) {
    if (Fast()) return (size_t)(((uintptr_t)p * 0x9E3779B97F4A7C15ull) >> (64 - bits));
    return ((uintptr_t)p >> 4) & ((size_t(1) << bits) - 1);
}

struct Scope {
    uint64_t t0;
    uint64_t orig;   // cycles in the original call
    uint32_t subs;   // Sub scopes inside (their own overhead is taken out)
    Kind kind;
    bool active;
    bool top;

    __declspec(noinline) void Enter(Kind k) noexcept;
    __declspec(noinline) void Exit() noexcept;

    __forceinline explicit Scope(Kind k) noexcept {
        if (!On()) [[likely]] {
            active = false;
            return;
        }
        Enter(k);
    }
    __forceinline ~Scope() noexcept {
        if (active) [[unlikely]] Exit();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

struct Orig {
    Scope* owner;
    uint64_t t0;

    __declspec(noinline) void Enter() noexcept;
    __declspec(noinline) void Exit() noexcept;

    __forceinline Orig() noexcept {
        if (!On()) [[likely]] {
            owner = nullptr;
            return;
        }
        Enter();
    }
    __forceinline ~Orig() noexcept {
        if (owner) [[unlikely]] Exit();
    }
    Orig(const Orig&) = delete;
    Orig& operator=(const Orig&) = delete;
};

struct SubScope {
    uint64_t t0;
    Sub sub;
    bool active;

    __declspec(noinline) void Enter(Sub s) noexcept;
    __declspec(noinline) void Exit() noexcept;

    __forceinline explicit SubScope(Sub s) noexcept {
        if (!On()) [[likely]] {
            active = false;
            return;
        }
        Enter(s);
    }
    __forceinline ~SubScope() noexcept {
        if (active) [[unlikely]] Exit();
    }
    SubScope(const SubScope&) = delete;
    SubScope& operator=(const SubScope&) = delete;
};

__declspec(noinline) void CountSlow(Counter c, uint32_t n) noexcept;
__forceinline void Count(Counter c, uint32_t n = 1) noexcept {
    if (On()) [[unlikely]] CountSlow(c, n);
}

// Render thread: an eye group begins (0..3: outer L, outer R, focus L, focus R) or ends (-1).
void SetGroup(int group);
// [debug] hook_profile (live): on resets the counters and measures the profile's own cost per scope.
void SetOn(bool on);
// One line per bucket (eye groups, the render thread outside them, other threads), counters reset. groupMs: the eye
// groups' CPU per frame from quad's stats (0: unknown), for the share.
void LogStats(const double groupMs[4]);

// The proxy's ms per frame per bucket (outer L, outer R, focus L, focus R, outside, other threads) of the latest
// LogStats; false: the profile was off or measured nothing.
bool LastTotals(double ms[6]);

// qvfr_proxy_smoke --hook-profile: outermost scopes recorded since SetOn (all buckets), this thread's scope depth.
uint64_t TestCalls();
int TestDepth();

}  // namespace qvfr::hookprof
