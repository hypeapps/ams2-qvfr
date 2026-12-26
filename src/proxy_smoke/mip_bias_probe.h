// The texture mip bias (samplers.h) at the draws of the MVR module tests. The test binds one scene sampler as the game
// does: at kBefore before outer's pass (the pass has to rebind it) and at kInside among its draws (the bind has to be
// mapped). The test's draws note the MipLODBias both slots hold.
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>
#include <vector>

#include "context_hooks.h"
#include "samplers.h"

struct MipBiasProbe {
    static constexpr UINT kBefore = 8, kInside = 9;  // no test shader reads them
    static constexpr float kNone = 99.0f;            // the slots differ, or hold no sampler

    bool on = false;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> game;
    std::vector<float> draws, tail;  // per draw of the MVR part; per draw of the pass after it

    // The hooks on `dev` and its context, and a sampler the bias applies to.
    bool Install(ID3D11Device* dev) {
        if (!qvfr::samplers::TestInstall(dev)) return false;
        // With --protect the protection is on already: the new hook gets its second one, as at a frame start.
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> c;
        dev->GetImmediateContext(&c);
        qvfr::ctxhooks::Follow(c.Get());
        D3D11_SAMPLER_DESC d{};
        d.Filter = D3D11_FILTER_ANISOTROPIC;
        d.AddressU = d.AddressV = d.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        d.MaxAnisotropy = 16;
        d.ComparisonFunc = D3D11_COMPARISON_NEVER;
        d.MinLOD = -D3D11_FLOAT32_MAX;
        d.MaxLOD = D3D11_FLOAT32_MAX;
        const size_t before = qvfr::samplers::TestSceneSamplers();
        return SUCCEEDED(dev->CreateSamplerState(&d, &game)) && qvfr::samplers::TestSceneSamplers() == before + 1;
    }
    void Bind(ID3D11DeviceContext* c, UINT slot) const {
        if (on) c->PSSetSamplers(slot, 1, game.GetAddressOf());
    }
    // The bias of both slots now (kNone unless they agree).
    static float Now(ID3D11DeviceContext* c) {
        ID3D11SamplerState* s[2] = {};
        c->PSGetSamplers(kBefore, 2, s);
        float bias[2] = {kNone, -kNone};
        for (int i = 0; i < 2; ++i)
            if (s[i]) {
                D3D11_SAMPLER_DESC d{};
                s[i]->GetDesc(&d);
                bias[i] = d.MipLODBias;
                s[i]->Release();
            }
        return bias[0] == bias[1] ? bias[0] : kNone;
    }
    void Draw(ID3D11DeviceContext* c) {
        if (on) draws.push_back(Now(c));
    }
    void Tail(ID3D11DeviceContext* c) {
        if (on) tail.push_back(Now(c));
    }

    static bool All(const std::vector<float>& v, size_t n, float want) {
        if (v.size() != n) return false;
        for (float b : v)
            if (b != want) return false;
        return true;
    }
    static std::string Text(const std::vector<float>& v) {
        std::string s;
        for (float b : v) {
            char t[16];
            snprintf(t, sizeof(t), "%s%.3f", s.empty() ? "" : " ", b);
            s += t;
        }
        return s.empty() ? "none" : s;
    }
};
