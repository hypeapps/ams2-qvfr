// Names of the keys of a shortcut (Windows virtual-key codes, as qvfr.ini has them), and which keys the settings app
// accepts. Shared by the settings app and the settings panel in the headset.
#pragma once

#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

namespace qvfr::keys {

// "" for a key without a name here.
inline std::string NameOrEmpty(int vk) {
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, (char)vk);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Num " + std::to_string(vk - VK_NUMPAD0);
    switch (vk) {
        case VK_CONTROL: return "Ctrl";
        case VK_LCONTROL: return "Left Ctrl";
        case VK_RCONTROL: return "Right Ctrl";
        case VK_SHIFT: return "Shift";
        case VK_LSHIFT: return "Left Shift";
        case VK_RSHIFT: return "Right Shift";
        case VK_MENU: return "Alt";
        case VK_LMENU: return "Left Alt";
        case VK_RMENU: return "Right Alt";
        case VK_MULTIPLY: return "Num *";
        case VK_ADD: return "Num +";
        case VK_SUBTRACT: return "Num -";
        case VK_DECIMAL: return "Num .";
        case VK_DIVIDE: return "Num /";
        case VK_SPACE: return "Space";
        case VK_INSERT: return "Insert";
        case VK_DELETE: return "Delete";
        case VK_HOME: return "Home";
        case VK_END: return "End";
        case VK_PRIOR: return "Page Up";
        case VK_NEXT: return "Page Down";
        default: return {};
    }
}

inline std::string Name(int vk) {
    std::string n = NameOrEmpty(vk);
    if (!n.empty()) return n;
    char b[16];
    snprintf(b, sizeof(b), "Key 0x%02X", vk);
    return b;
}

inline bool IsModifier(int vk) {
    return (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU;
}

// The keycaps of a shortcut: the modifier (none with 0) and the key.
inline std::vector<std::string> Caps(int modifier, int key) {
    if (!key) return {};
    if (!modifier) return {Name(key)};
    return {Name(modifier), Name(key)};
}

inline std::string Text(int modifier, int key) {
    std::string s;
    for (const std::string& c : Caps(modifier, key)) s += (s.empty() ? "" : " + ") + c;
    return s;
}

// Whether two shortcuts fire at the same press. Without a modifier the key fires whatever else is held.
inline bool Overlap(int modA, int keyA, int modB, int keyB) {
    if (!keyA || keyA != keyB) return false;
    auto within = [](int any, int mod) {
        return (any == VK_CONTROL && (mod == VK_LCONTROL || mod == VK_RCONTROL)) ||
               (any == VK_SHIFT && (mod == VK_LSHIFT || mod == VK_RSHIFT)) ||
               (any == VK_MENU && (mod == VK_LMENU || mod == VK_RMENU));
    };
    return !modA || !modB || modA == modB || within(modA, modB) || within(modB, modA);
}

// Why a pressed combination cannot be a shortcut, "" when it can. The panel in the headset uses the arrow keys, Enter
// and Esc itself, so those have no name above.
inline std::string Refusal(int modifier, int key) {
    if (IsModifier(key) || NameOrEmpty(key).empty())
        return "This key does not work as a shortcut. Use F1 to F24, a letter, a number or a key like Home.";
    if (!modifier && !(key >= VK_F1 && key <= VK_F24))
        return "Hold Ctrl, Shift or Alt with " + Name(key) + ". Only F1 to F24 work alone.";
    if (key == VK_F4 && (modifier == VK_LMENU || modifier == VK_RMENU || modifier == VK_MENU))
        return "Alt + F4 closes the game. Press another combination.";
    return {};
}

}  // namespace qvfr::keys
