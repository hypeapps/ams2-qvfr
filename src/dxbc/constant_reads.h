// Which constants a compiled shader reads (shader model 4/5), for diagnosis.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qvfr::dxbc {

struct ConstantRead {
    uint32_t slot = 0;           // constant buffer
    uint32_t at = 0, bytes = 0;  // components of one register next to each other, or a whole variable read by index
    std::string name;            // from the reflection chunk, empty: unknown
};

// Sorted by slot and offset. False: the program cannot be read.
bool ReadConstants(const void* code, size_t size, std::vector<ConstantRead>& out);

}  // namespace qvfr::dxbc
