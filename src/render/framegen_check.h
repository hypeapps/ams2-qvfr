// Check of the frame generation inputs against the game's images (dev setting [debug] framegen_inputs, shot key): the
// frame before, read where this frame's vectors point, must look like this frame. Pure CPU code on read-back pixels, so
// the smoke test runs it on made-up images.
//
// The pixels that move on their own (other cars) are told apart by a fit: the vectors of a still world under a moving
// camera follow from the pixel's place and 1 / distance by one 3 x 4 matrix. The fit also checks the depth: with wrong
// distances the still world does not follow it.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qvfr::fgcheck {

struct Image {
    uint32_t w = 0, h = 0;
    std::vector<float> light;   // linear brightness
    std::vector<float> mx, my;  // fginputs::View::motion (empty for the frame before)
    std::vector<float> dist;    // metres from fginputs::View::depth (empty for the frame before)
    float jitter[2] = {};
};

// Mean brightness differences, in % of the full range (0 the same, 100 black against white).
struct Errors {
    uint64_t n = 0;
    double still = 0;      // the frame before at the same pixel (no vectors)
    double vectors = 0;    // where the vectors point, the jitter of both frames taken into account
    double noJitter = 0;   // ... the jitter ignored
    double badJitter = 0;  // ... the jitter with the other sign
    double camera = 0;     // where a still point would come from (the fit alone)
};

struct Result {
    bool ok = false;
    Errors moving;  // pixels with detail that moved by half a pixel or more
    Errors own;     // of them: not following the camera, between 1.5 m and 200 m
    Errors all;     // every pixel with detail
    double meanPx = 0, maxPx = 0;                // the vectors' lengths
    double fitMedianPx = 0, fitP90Px = 0;        // the still world's distance from the fit
    double nearM = 0, medianM = 0;               // the closest (1st percentile) and the median distance
    uint64_t fitted = 0;
};

Result Compare(const Image& cur, const Image& prev, std::vector<uint8_t>* ownMask = nullptr);
std::string Describe(const Errors& e, bool camera);

}  // namespace qvfr::fgcheck
