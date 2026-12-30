// Sampling CPU profiler ([debug] cpu_profile_key), ported from Sim-QVFR's: what the render thread and the busiest other
// threads of the game spend their CPU time in, the game's and the driver's code included. About every kSampleMs it pauses
// each thread only to copy its registers and the top of its stack, and walks the copy once the thread runs again.
// The report, x64\qvfr\logs\cpu-profile-*.txt: per thread its load, the modules, and the top functions by self and total
// time. Functions are named by a PDB (openvr_api.pdb beside the DLL names the mod's own), else by the module's exports,
// else as module+offset.
#pragma once

#include <cstdint>
#include <filesystem>

namespace qvfr::cpu_profile {

constexpr unsigned long kSampleMs = 2;  // on average

// Render thread, once per frame: the hotkey starts a capture, or ends the running one early.
void PollHotkey();

// Starts a capture on a thread of its own; false when one is running. An empty path: the log folder.
bool Start(unsigned long renderTid, float seconds, const std::filesystem::path& report = {});

// Waits for the running capture and its report.
void Wait();

// VR_Shutdown: ends a running capture early and waits for its report. Not under a lock the render thread takes.
void OnShutdown();

// The start of the function that contains the address, as the report counts it.
uint64_t FunctionStart(uint64_t address);

}  // namespace qvfr::cpu_profile
