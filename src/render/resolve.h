// Finds the engine addresses, vtables and field offsets the proxy needs in an image of the game exe, without fixed RVAs:
// task classes by the engine's own class name function, functions by byte patterns with wildcards, values from the
// operands of the matched instructions, vtables by pointers to known functions. Every value is checked for being the
// only candidate and, where two ways exist, for both ways agreeing.
// No dependency on the game process: the proxy passes the loaded exe, qvfr_resolve_test a file it lays out by hand.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qvfr::resolve {

enum class Kind : uint8_t { Func, Code, Vtable, Global, Offset, Value };

// The part of the mod that cannot work without the item. Check: only a consistency check, nothing depends on it.
// Core: quad views; Watchdog: the quad <-> outer only switch; LiveTrack: MVR's early live track step; LiveTrackMesh:
// the live track section mesh fix; Probe: [quad] mode=probe.
enum class Module : uint8_t { Core, Watchdog, Clones, Cull, Taa, Mvr, Fwd, LiveTrack, LiveTrackMesh, Probe, Check };
constexpr int kModules = (int)Module::Check + 1;

// Raised when the items, the rules or a check in the game change: failures remembered on an unverified build count
// only for the revision they were found with.
constexpr int kSpecRevision = 2;

enum class Id : int {
#define QVFR_RESOLVE_ITEM(id, kind, module, desc) id,
#include "resolve_items.inc"
#undef QVFR_RESOLVE_ITEM
    Count
};
constexpr size_t kCount = (size_t)Id::Count;

enum class Status : uint8_t {
    Ok,
    Missing,    // no candidate
    Ambiguous,  // more than one candidate
    Mismatch,   // two ways to the value disagree, or the value fails a check
    Blocked,    // an item it is derived from failed
    Runtime,    // several candidates in the file; the proxy picks one in the game (Item::candidates)
};

struct Item {
    Status status = Status::Blocked;
    uint64_t value = 0;  // RVA for Func, Code, Vtable and Global; the number for Offset and Value
    uint32_t hits = 0;   // candidates found (before the checks that pick one)
    std::string how;     // the way it was found
    std::string note;    // why it failed, or what a check found
    std::vector<uint64_t> candidates;  // Status::Runtime
    double ms = 0;       // time since the previous item was settled (the cost of finding this one)
};

// A PE image laid out by section RVAs. pointerBase is what absolute pointers in the image are relative to: the load
// address in the game, the header's ImageBase in a file laid out without relocations.
struct Image {
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint64_t pointerBase = 0;
};

struct Result {
    Item items[kCount];
    double ms = 0;            // time of the whole run
    std::string imageError;   // the image is not a usable PE (no .text, .rdata or .pdata)
    bool Ok(Id id) const { return items[(int)id].status == Status::Ok; }
    uint64_t Get(Id id) const { return items[(int)id].value; }
};

// fail: items that fail as missing whatever the image holds (a test of what goes off without them); the items found
// from them come out blocked.
Result Run(const Image& image, const std::vector<Id>& fail = {});

// Whether module m cannot work without item id: the module's own items and those of the modules it runs on.
bool Needs(Module m, Id id);
bool Find(const std::string& name, Id* out);

const char* Name(Id id);
const char* Describe(Id id);
Kind KindOf(Id id);
Module ModuleOf(Id id);
const char* Name(Status s);
const char* Name(Module m);

// Values of the builds the proxy was checked on (the fast path, and the reference for the scan).
struct KnownValue {
    Id id;
    uint64_t value;
};
struct KnownBuild {
    const char* file;
    const char* sha256;  // lower case hex
    uint64_t size;
    const KnownValue* values;
    size_t count;
};
const KnownBuild* FindKnownBuild(const std::string& sha256);
const KnownBuild* KnownBuilds(size_t* count);
// The known build of this exe file name whose table has every item and whose every value the scan finds the same (an
// Ok item with the table's value, a Runtime item with it among the candidates): the same code under another SHA256, as
// after a game update that changed only other bytes. An empty file takes builds of any name. nullptr when there is
// none.
const KnownBuild* MatchKnownBuild(const std::string& file, const Result& r);

}  // namespace qvfr::resolve
