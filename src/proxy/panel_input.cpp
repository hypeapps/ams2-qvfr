// The settings panel's keys and mouse away from the game: see panel_input.h.
#include "panel_input.h"

#include <windows.h>

#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include "common.h"
#include "hooks.h"

namespace qvfr::panelinput {

namespace {

std::atomic<bool> g_open{false};
std::atomic<int> g_modVk{0}, g_keyDik{0};
std::atomic<int> g_overlayModVk{0}, g_overlayKeyDik{0};  // the performance overlay's hotkey
std::once_flag g_once;
bool g_started = false;

constexpr int kNav[] = {DIK_UP, DIK_DOWN, DIK_LEFT, DIK_RIGHT, DIK_RETURN, DIK_NUMPADENTER, DIK_ESCAPE};

bool Down(int vk) { return !vk || (GetAsyncKeyState(vk) & 0x8000); }
bool ModDown() { return Down(g_modVk.load()); }

// VK -> scan code -> DIK (extended keys have 0x80 in the DIK code).
int Dik(int vk) {
    const UINT sc = vk ? MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC_EX) : 0;
    return sc ? (int)((sc & 0x7F) | ((sc & 0xFF00) ? 0x80 : 0)) : 0;
}

// The panel wants this key now (at its press).
bool Wanted(int dik) {
    if (dik == g_keyDik.load() && ModDown()) return true;
    if (dik == g_overlayKeyDik.load() && Down(g_overlayModVk.load())) return true;
    if (!g_open.load()) return false;
    for (int k : kNav)
        if (k == dik) return true;
    return false;
}

bool Candidate(int dik) {
    if (dik == g_keyDik.load() || dik == g_overlayKeyDik.load()) return true;
    for (int k : kNav)
        if (k == dik) return true;
    return false;
}

// The keys the game lost, separately for the state and the buffered events (a game may read both). The game reads
// its keyboard on one thread.
bool g_stateMasked[256] = {};
bool g_dataMasked[256] = {};

// The kind of the devices that call GetDeviceState or GetDeviceData (wheels, the keyboard and the mouse share the
// implementation).
enum Kind { Other, Keyboard, MouseDev };
struct Known {
    void* dev;
    Kind kind;
};
Known g_known[32] = {};
int g_knownN = 0;
std::mutex g_knownM;

using GetCapsFn = HRESULT(STDMETHODCALLTYPE*)(void*, DIDEVCAPS*);

Kind KindOf(void* dev) {
    std::lock_guard lock(g_knownM);
    for (int i = 0; i < g_knownN; ++i)
        if (g_known[i].dev == dev) return g_known[i].kind;
    DIDEVCAPS caps{};
    caps.dwSize = sizeof(caps);
    auto getCaps = reinterpret_cast<GetCapsFn>((*reinterpret_cast<void***>(dev))[3]);  // GetCapabilities
    Kind kind = Other;
    if (SUCCEEDED(getCaps(dev, &caps))) {
        const DWORD type = GET_DIDEVICE_TYPE(caps.dwDevType);
        kind = type == DI8DEVTYPE_KEYBOARD ? Keyboard : type == DI8DEVTYPE_MOUSE ? MouseDev : Other;
    }
    if (g_knownN < 32) g_known[g_knownN++] = {dev, kind};
    return kind;
}

void FilterState(DWORD cb, void* data) {
    if (cb != 256 || !data) return;  // only the keyboard's state is 256 bytes
    auto* s = static_cast<BYTE*>(data);
    __try {
        for (int k = 0; k < 256; ++k) {
            if (!Candidate(k) && !g_stateMasked[k]) continue;
            if (!(s[k] & 0x80)) {
                g_stateMasked[k] = false;
                continue;
            }
            if (!g_stateMasked[k] && Wanted(k)) g_stateMasked[k] = true;
            if (g_stateMasked[k]) s[k] = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void FilterKeyData(DWORD cb, DIDEVICEOBJECTDATA* rg, DWORD* inOut, DWORD flags) {
    const bool peek = (flags & DIGDD_PEEK) != 0;
    auto* base = reinterpret_cast<BYTE*>(rg);
    DWORD kept = 0;
    __try {
        for (DWORD i = 0; i < *inOut; ++i) {
            BYTE* e = base + (size_t)i * cb;
            const DWORD ofs = *reinterpret_cast<const DWORD*>(e);      // dwOfs: the DIK code
            const DWORD val = *reinterpret_cast<const DWORD*>(e + 4);  // dwData: 0x80 pressed
            bool drop = false;
            if (ofs < 256) {
                if (val & 0x80) {
                    drop = g_dataMasked[ofs] || Wanted((int)ofs);
                    if (drop && !peek) g_dataMasked[ofs] = true;
                } else {
                    drop = g_dataMasked[ofs];
                    if (drop && !peek) g_dataMasked[ofs] = false;
                }
            }
            if (drop) continue;
            if (kept != i) memmove(base + (size_t)kept * cb, e, cb);
            ++kept;
        }
        *inOut = kept;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---------------------------------------------------------------- the mouse

// The movement and the left button from the game's reads while the panel is open (any thread), and what the log says
// at the close.
std::atomic<long> g_dx{0}, g_dy{0};
// The wheel (120 a notch): from the window's messages, and from the game's reads, which count only while the window has
// never got a wheel message (the same notch may come both ways).
std::atomic<long> g_wheelMsg{0}, g_wheelRead{0};
std::atomic<bool> g_wheelMsgSeen{false};
std::atomic<bool> g_diLeft{false}, g_rawLeft{false};
std::atomic<double> g_readMs{0};  // the last DirectInput or WM_INPUT read of the mouse
std::atomic<unsigned> g_nDiState{0}, g_nDiEvents{0}, g_nRaw{0}, g_nMessages{0};
unsigned g_nCursor = 0;

// A mouse state (DIMOUSESTATE, DIMOUSESTATE2): the movement and the left button go to the panel, the game reads the
// mouse as still.
void FilterMouseState(DWORD cb, void* data) {
    if ((cb != sizeof(DIMOUSESTATE) && cb != sizeof(DIMOUSESTATE2)) || !data || !g_open.load()) return;
    __try {
        auto* m = static_cast<DIMOUSESTATE*>(data);
        g_dx += m->lX;
        g_dy += m->lY;
        g_wheelRead += m->lZ;
        g_diLeft = (m->rgbButtons[0] & 0x80) != 0;
        memset(data, 0, cb);
        ++g_nDiState;
        g_readMs = NowMs();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Buffered mouse events: the same, and none reach the game.
void FilterMouseData(DWORD cb, DIDEVICEOBJECTDATA* rg, DWORD* inOut, DWORD flags) {
    if (!g_open.load()) return;
    __try {
        if (!(flags & DIGDD_PEEK)) {
            const auto* base = reinterpret_cast<const BYTE*>(rg);
            for (DWORD i = 0; i < *inOut; ++i) {
                const BYTE* e = base + (size_t)i * cb;
                const DWORD ofs = *reinterpret_cast<const DWORD*>(e);
                const LONG val = *reinterpret_cast<const LONG*>(e + 4);
                if (ofs == DIMOFS_X)
                    g_dx += val;
                else if (ofs == DIMOFS_Y)
                    g_dy += val;
                else if (ofs == DIMOFS_Z)
                    g_wheelRead += val;
                else if (ofs == DIMOFS_BUTTON0)
                    g_diLeft = (val & 0x80) != 0;
            }
            g_nDiEvents += *inOut;
            g_readMs = NowMs();
        }
        *inOut = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void FilterData(void* dev, DWORD cb, DIDEVICEOBJECTDATA* rg, DWORD* inOut, DWORD flags) {
    if (!rg || !inOut || !*inOut || cb < 8) return;
    const Kind kind = KindOf(dev);
    if (kind == Keyboard) FilterKeyData(cb, rg, inOut, flags);
    if (kind == MouseDev) FilterMouseData(cb, rg, inOut, flags);
}

// The game window's messages: with the panel open its mouse messages go nowhere (WM_INPUT of the mouse to
// DefWindowProc, which the system needs for it).
HWND g_wnd = nullptr;
WNDPROC g_wndPrev = nullptr;

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (g_open.load()) {
        if (msg == WM_INPUT) {
            RAWINPUT ri{};
            UINT size = sizeof(ri);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) !=
                    (UINT)-1 &&
                ri.header.dwType == RIM_TYPEMOUSE) {
                const RAWMOUSE& m = ri.data.mouse;
                if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                    g_dx += m.lLastX;
                    g_dy += m.lLastY;
                }
                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) g_rawLeft = true;
                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP) g_rawLeft = false;
                if (m.usButtonFlags & RI_MOUSE_WHEEL) g_wheelRead += (short)m.usButtonData;
                ++g_nRaw;
                g_readMs = NowMs();
                return DefWindowProcW(h, msg, w, l);
            }
        } else if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
                   (msg >= WM_NCMOUSEMOVE && msg <= WM_NCXBUTTONDBLCLK)) {
            if (msg == WM_MOUSEWHEEL) {
                g_wheelMsgSeen = true;
                g_wheelMsg += GET_WHEEL_DELTA_WPARAM(w);
            }
            ++g_nMessages;
            return 0;
        }
    }
    return CallWindowProcW(g_wndPrev, h, msg, w, l);
}

BOOL CALLBACK FindGameWindow(HWND h, LPARAM out) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    *reinterpret_cast<HWND*>(out) = h;
    return FALSE;
}

// Once: the game's top window (the foreground one when it is ours) gets WndProc in front of its own, for the rest of
// the session (taking it out again could cut off a procedure set in front of ours later).
void HookWindow() {
    if (g_wnd) return;
    HWND h = GetForegroundWindow();
    DWORD pid = 0;
    if (h) GetWindowThreadProcessId(h, &pid);
    if (!h || pid != GetCurrentProcessId()) {
        h = nullptr;
        EnumWindows(&FindGameWindow, reinterpret_cast<LPARAM>(&h));
    }
    if (!h) {
        Log("Panel: no game window found; its mouse messages still reach the game");
        return;
    }
    g_wnd = h;
    g_wndPrev = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WndProc)));
    if (!g_wndPrev) {
        Log("Panel: the game window's procedure could not be replaced (%lu); its mouse messages still reach the game",
            GetLastError());
        return;
    }
    Log("Panel: the game window 0x%llX keeps its mouse messages from the game while the panel is open",
        (unsigned long long)(uintptr_t)h);
}

bool g_wasOpen = false;
bool g_clipped = false;
RECT g_prevClip{};
POINT g_centre{};
bool g_haveCentre = false;

// The game window's client area on the screen and its centre; false while the window is not in front.
bool GameArea(POINT& centre, RECT& area) {
    if (!g_wnd || !g_wndPrev || GetForegroundWindow() != g_wnd || !GetClientRect(g_wnd, &area)) return false;
    POINT tl{area.left, area.top}, br{area.right, area.bottom};
    ClientToScreen(g_wnd, &tl);
    ClientToScreen(g_wnd, &br);
    area = {tl.x, tl.y, br.x, br.y};
    centre = {(tl.x + br.x) / 2, (tl.y + br.y) / 2};
    return br.x > tl.x && br.y > tl.y;
}

void Opened() {
    HookWindow();
    g_dx = 0;
    g_dy = 0;
    g_diLeft = false;
    g_rawLeft = false;
    g_nDiState = 0;
    g_nDiEvents = 0;
    g_nRaw = 0;
    g_nMessages = 0;
    g_nCursor = 0;
    g_haveCentre = false;
}

void Closed() {
    if (g_clipped) ClipCursor(&g_prevClip);
    g_clipped = false;
    Log("Panel: mouse while open: %u DirectInput state reads, %u DirectInput events, %u WM_INPUT, %u cursor moves; "
        "%u window mouse messages kept from the game",
        g_nDiState.load(), g_nDiEvents.load(), g_nRaw.load(), g_nCursor, g_nMessages.load());
}

using StateFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void*);
using DataFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
StateFn g_stateW = nullptr, g_stateA = nullptr;
DataFn g_dataW = nullptr, g_dataA = nullptr;

void AfterState(void* dev, DWORD cb, void* data) {
    if (cb == 256)
        FilterState(cb, data);
    else if ((cb == sizeof(DIMOUSESTATE) || cb == sizeof(DIMOUSESTATE2)) && KindOf(dev) == MouseDev)
        FilterMouseState(cb, data);
}

HRESULT STDMETHODCALLTYPE StateW(void* dev, DWORD cb, void* data) {
    const HRESULT hr = g_stateW(dev, cb, data);
    if (SUCCEEDED(hr)) AfterState(dev, cb, data);
    return hr;
}
HRESULT STDMETHODCALLTYPE StateA(void* dev, DWORD cb, void* data) {
    const HRESULT hr = g_stateA(dev, cb, data);
    if (SUCCEEDED(hr)) AfterState(dev, cb, data);
    return hr;
}
HRESULT STDMETHODCALLTYPE DataW(void* dev, DWORD cb, DIDEVICEOBJECTDATA* rg, DWORD* n, DWORD flags) {
    const HRESULT hr = g_dataW(dev, cb, rg, n, flags);
    if (SUCCEEDED(hr)) FilterData(dev, cb, rg, n, flags);
    return hr;
}
HRESULT STDMETHODCALLTYPE DataA(void* dev, DWORD cb, DIDEVICEOBJECTDATA* rg, DWORD* n, DWORD flags) {
    const HRESULT hr = g_dataA(dev, cb, rg, n, flags);
    if (SUCCEEDED(hr)) FilterData(dev, cb, rg, n, flags);
    return hr;
}

// A keyboard device of our own, only for its methods' addresses (the game's devices use the same code).
bool Methods(bool wide, void*& state, void*& data) {
    using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    HMODULE m = LoadLibraryW(L"dinput8.dll");
    auto create = m ? reinterpret_cast<CreateFn>(GetProcAddress(m, "DirectInput8Create")) : nullptr;
    if (!create) return false;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Methods), &self);
    bool ok = false;
    if (wide) {
        IDirectInput8W* di = nullptr;
        if (SUCCEEDED(create(self, DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&di, nullptr)) && di) {
            IDirectInputDevice8W* dev = nullptr;
            if (SUCCEEDED(di->CreateDevice(GUID_SysKeyboard, &dev, nullptr)) && dev) {
                void** vt = *reinterpret_cast<void***>(dev);
                state = vt[9];  // GetDeviceState
                data = vt[10];  // GetDeviceData
                ok = true;
                dev->Release();
            }
            di->Release();
        }
    } else {
        IDirectInput8A* di = nullptr;
        if (SUCCEEDED(create(self, DIRECTINPUT_VERSION, IID_IDirectInput8A, (void**)&di, nullptr)) && di) {
            IDirectInputDevice8A* dev = nullptr;
            if (SUCCEEDED(di->CreateDevice(GUID_SysKeyboard, &dev, nullptr)) && dev) {
                void** vt = *reinterpret_cast<void***>(dev);
                state = vt[9];
                data = vt[10];
                ok = true;
                dev->Release();
            }
            di->Release();
        }
    }
    return ok;
}

}  // namespace

bool Start() {
    std::call_once(g_once, [] {
        if (!hooks::Init()) {
            Log("Panel: no MinHook; the game also gets the panel's keys");
            return;
        }
        void *sw = nullptr, *dw = nullptr, *sa = nullptr, *da = nullptr;
        const bool w = Methods(true, sw, dw), a = Methods(false, sa, da);
        if (!w && !a) {
            Log("Panel: no DirectInput 8 keyboard; the game also gets the panel's keys");
            return;
        }
        int n = 0;
        if (w) {
            n += hooks::CreateAt(sw, (void*)&StateW, (void**)&g_stateW, "IDirectInputDevice8W::GetDeviceState");
            n += hooks::CreateAt(dw, (void*)&DataW, (void**)&g_dataW, "IDirectInputDevice8W::GetDeviceData");
        }
        if (a && sa != sw)
            n += hooks::CreateAt(sa, (void*)&StateA, (void**)&g_stateA, "IDirectInputDevice8A::GetDeviceState");
        if (a && da != dw)
            n += hooks::CreateAt(da, (void*)&DataA, (void**)&g_dataA, "IDirectInputDevice8A::GetDeviceData");
        g_started = n > 0;
        Log("Panel: %d DirectInput methods hooked%s; the panel's keys and mouse go only to the panel", n,
            a && sa == sw ? " (the A and W devices share them)" : "");
    });
    return g_started;
}

void SetOpen(bool open) {
    g_open = open;
    if (open == g_wasOpen) return;
    g_wasOpen = open;
    if (open)
        Opened();
    else
        Closed();
}

void SetHotkey(int modVk, int keyVk) {
    g_modVk = modVk;
    g_keyDik = Dik(keyVk);
}

void SetOverlayHotkey(int modVk, int keyVk) {
    if (g_overlayModVk.load() == modVk && g_overlayKeyDik.load() == Dik(keyVk)) return;
    g_overlayModVk = modVk;
    g_overlayKeyDik = Dik(keyVk);
}

Mouse TakeMouse() {
    Mouse m;
    m.dx = (float)g_dx.exchange(0);
    m.dy = (float)g_dy.exchange(0);
    const long msg = g_wheelMsg.exchange(0), read = g_wheelRead.exchange(0);
    m.wheel = (float)(g_wheelMsgSeen.load() ? msg : read) / 120.0f;
    // The cursor counts only while the game reads the mouse in neither way (then its reads give the movement), and it
    // goes back to the centre of the game window either way, clipped to it.
    POINT p{}, centre{};
    RECT area{};
    if (GameArea(centre, area) && GetCursorPos(&p)) {
        if (g_haveCentre && NowMs() - g_readMs.load() > 500 && (p.x != g_centre.x || p.y != g_centre.y)) {
            m.dx += (float)(p.x - g_centre.x);
            m.dy += (float)(p.y - g_centre.y);
            ++g_nCursor;
        }
        if (!g_clipped) g_clipped = GetClipCursor(&g_prevClip) && ClipCursor(&area);
        g_centre = centre;
        g_haveCentre = true;
        if (p.x != centre.x || p.y != centre.y) SetCursorPos(centre.x, centre.y);
    } else {
        g_haveCentre = false;
        if (g_clipped) ClipCursor(&g_prevClip);  // another window in front: the cursor is free there
        g_clipped = false;
    }
    m.left =g_diLeft.load() || g_rawLeft.load() || (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    return m;
}

}  // namespace qvfr::panelinput
