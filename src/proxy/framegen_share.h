// Two D3D11 devices on one graphics card: the game's, and one of ours for the OpenXR session, with textures both can use.
// Frame generation (framegen.h) presents from the second one, so its work neither waits for the game's nor holds it up.
//
// The two sides never touch a texture at once: the CPU sees when the game's work up to a value is done (GameDone) before
// ours reads, and the game's GPU waits for our reads (GameWaits) before it writes again.
//
// Only D3D11 and the standard library here.
#pragma once

#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdint>

namespace qvfr::fgshare {

struct Texture {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> game, ours;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;  // ours; none for a typeless texture
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t bytes = 0;
    uint64_t read = 0;  // the value of our last work that reads it (OursSignal)
};

class Devices {
public:
    ~Devices() { Close(); }
    // False, with the reason: the device is not the game's card's, or it cannot share.
    bool Open(ID3D11Device* game, const char*& why);
    void Close();
    ID3D11Device* Ours() const { return ours_.Get(); }
    ID3D11DeviceContext* OursContext() const { return oursContext_.Get(); }
    ID3D11DeviceContext* GameContext() const { return gameContext_.Get(); }

    // One mip, one slice, for shaders and render targets on both. A typeless format where the card shares one, else the
    // format as it is.
    bool Make(uint32_t w, uint32_t h, DXGI_FORMAT format, bool typeless, Texture& out);

    // On the thread of the game's immediate context.
    uint64_t GameSignal();           // the value its work so far has when done; sends the work off
    void GameWaits(uint64_t ours);   // its work from here on waits for ours
    // Any thread.
    uint64_t GameDone() const;       // UINT64_MAX once the device is gone
    bool GameEvent(uint64_t value, HANDLE event);  // set when that value is done
    // On the presenter's thread.
    uint64_t OursSignal();

private:
    Microsoft::WRL::ComPtr<ID3D11Device> ours_;
    Microsoft::WRL::ComPtr<ID3D11Device5> game_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> oursContext_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> gameContext_, oursContext4_;
    Microsoft::WRL::ComPtr<ID3D11Fence> gameFence_, oursFence_, oursFenceInGame_;
    uint64_t gameValue_ = 0, oursValue_ = 0;
};

DXGI_FORMAT TypelessOf(DXGI_FORMAT format);  // the format's typeless family, or the format itself

}  // namespace qvfr::fgshare
