// Optional render-thread core isolation via Win32 CPU Sets ([cpu] isolate_main_thread).
// Gives the render thread its own dedicated physical core and keeps other process threads on the remaining cores.
// Stays off with fewer than 6 physical cores, and when the game already has CPU sets or a limited affinity.
#pragma once

namespace qvfr::cpu_isolation {

// Render thread, once per frame: applies or clears CPU Set isolation when `enabled` changes.
void Sync(bool enabled);

// Restores default process and thread CPU Sets cleanly on VR_Shutdown.
void OnShutdown();

}  // namespace qvfr::cpu_isolation
