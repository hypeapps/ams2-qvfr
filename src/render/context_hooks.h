// Hooks on ID3D11DeviceContext's methods that keep seeing the game's calls when Direct3D's multithread protection
// (ID3D11Multithread) goes on. d3d11.dll then writes other functions into the context's vtable, the ones that take the
// device's lock, and hooks on the functions without the lock miss the game's calls. Another mod in the game can turn it
// on, also without asking for it: Windows Graphics Capture does it on the device it captures with.
// - Without the protection every hook is on the function in the context's vtable, and Follow costs one query per frame.
// - With it each method gets a second hook, on its function with the lock, with the same detour. Both stay on: the
//   first call after a Flush still goes through the function without the lock, so each call reaches the detour once.
//   *original then takes the lock and calls the function without it.
// The methods the modules hook are listed in context_methods.h.
#pragma once

#include <d3d11.h>

namespace qvfr::ctxhooks {

// Creates and enables a hook on the method in vtable slot `slot` of `ctx` (d3d11.h order, ID3D11DeviceContext1's from
// 115). *original changes with the protection: a detour reads it at each call.
bool Create(ID3D11DeviceContext* ctx, int slot, void* detour, void** original, const char* name);
// The same in two steps: the function to hook now, the hook later.
void* Function(ID3D11DeviceContext* ctx, int slot);
bool CreateOn(void* function, int slot, void* detour, void** original, const char* name);
// The hook on `slot` sees this context's calls.
bool Sees(ID3D11DeviceContext* ctx, int slot);
// Frame start, the thread that renders: the second hooks go on or off with the protection of the game's context.
void Follow(ID3D11DeviceContext* ctx);
// hooks::DisableAll and EnableAll switched every hook: off, Follow leaves them all alone; on, the next Follow sets the
// second ones again.
void OnAllSwitched(bool on);

struct TestState {
    size_t hooks = 0;    // created with Create
    size_t second = 0;   // of them with a second hook
    bool on = false;     // the second hooks are on
};
TestState TestGet();

}  // namespace qvfr::ctxhooks
