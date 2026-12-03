// Engine hooks: identifies the game exe, takes the engine addresses and field offsets from the resolver (resolve.h) and
// installs MinHook hooks. On a known build (SHA256 in the resolver's table) the values come from the table and the scan
// of the loaded exe runs as a check: a value the scan finds differently is an ERROR in the log and the table value is
// used. On any other exe the engine values stay unavailable and nothing in the game is hooked. Hooks at other addresses
// (D3D11) work anywhere.
#pragma once

#include <cstddef>
#include <cstdint>

#include "resolve.h"

namespace qvfr::hooks {

using resolve::Id;

// Once per process (later calls return the first result): MinHook, exe identification and the values.
// Returns false when MinHook cannot start; EngineAvailable() tells whether the engine values are there.
bool Init();
bool EngineAvailable();
uintptr_t ExeBase();
// Exe base + RVA of a function, code address, vtable or global; 0 when the engine values are not available.
uintptr_t Address(Id id);
// A field offset or constant; 0 when the engine values are not available.
size_t Value(Id id);
// Whether address is the item's value. An item the scan left with several candidates takes the first candidate seen
// here as its value; later calls compare with that one.
bool Matches(Id id, uintptr_t address);
const char* Name(Id id);

// Creates and enables a hook. The trampoline goes to *original. Hooks live until the process exits.
bool Create(Id id, void* detour, void** original);
bool CreateAt(void* target, void* detour, void** original, const char* name);

void DisableAll();  // VR_Shutdown: detours stop; trampolines stay, a thread may still be inside one
void EnableAll();   // a later VR_Init

// Memory range check with VirtualQuery (committed and readable). Its cost grows with the size of the region that
// holds p, about 1 ms per GB, so it is only for small regions (the exe image), never for game heap objects.
bool Readable(const void* p, size_t n);
// Copies n bytes from game memory under SEH; false on an access violation (or a guard page). Cheap: use this for
// game objects.
bool TryRead(const void* p, void* out, size_t n);

}  // namespace qvfr::hooks
