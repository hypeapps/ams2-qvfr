// Live track section meshes without the game's fill-in outside the track ([debug] live_track_fix).
// The game draws the live track (rubber, dirt, water) into a screen-size map from its own meshes and the road reads the
// map at its pixel. Each track section is a regular grid over the section's whole rectangle. A vertex without live
// track data (grass, behind a barrier) gets default values and the average height of the nearest track points up to 64
// cells away in four directions. On a hilly track that average can hang above the road, and the map has no barriers, so
// the fill-in hides the real live track: the rubber ends at a straight edge in the air.
// The fix, when the game makes a section (track load): triangles with no data at any corner go (the map is cleared to
// the same default values), and the vertices without data next to the track take the height of their lowest neighbour.
//
// Testers ([debug] test_key set at track load): every section is made twice, fixed and as the game has it, and
// live_track_fix picks the one that is drawn, so the test hotkey switches between them on the spot. This takes the
// memory of the meshes once more; without test_key nothing of it runs.
#pragma once

#include <cstddef>
#include <cstdint>

namespace qvfr::ltmesh {

// Removes the triangles whose three vertices are all without data (valid[i] = 0) and keeps the order of the rest.
// Returns the new index count; a list that would end up empty keeps one triangle without area, so that the buffer can
// still be made. A list with an index past `vertices` stays as it is.
size_t DropFill(uint16_t* indices, size_t count, const uint8_t* valid, size_t vertices);

// Gives the vertices without data the height of their lowest neighbour (of 8), ring by ring outwards from the vertices
// with data; `pos` is x, y, z per vertex, `rows` x `columns`. Vertices further than `rings` keep the game's height.
// Returns the number of heights changed.
size_t LowerFill(float* pos, const uint8_t* valid, int rows, int columns, int rings);

// The coarsest level of detail takes every 4th vertex and its last cell up to 7, so a kept triangle can have a corner
// this far from the vertices with data.
constexpr int kRings = 7;

// VR_Init, once per process. Guards itself.
void Install();
// The smoke test: the same hooks on fake engine functions.
bool TestInstall(void* sectionCtor, void* indices, void* createVertexBuffer, void* draw, void* update, void* release);
// Sections with a second mesh now.
size_t TestTwins();
// Stats interval: the sections made since the last call, if any.
void LogStats();

}  // namespace qvfr::ltmesh
