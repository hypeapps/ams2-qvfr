// Which constants a compiled shader reads (shader model 4/5), for diagnosis.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qvfr::dxbc {

struct ConstantRead {
    uint32_t slot = 0;           // constant buffer
    uint32_t at = 0, bytes = 0;  // components of one register next to each other, or a whole variable
    std::string name;            // from the reflection chunk, empty: unknown
    bool indexed = false;        // read by index: any part of the variable
    uint32_t lanes = 0;          // indexed: the components read, bit 4 * r + c for component c of the register `index + r`
};

// Sorted by slot and offset. False: the program cannot be read.
bool ReadConstants(const void* code, size_t size, std::vector<ConstantRead>& out);

}  // namespace qvfr::dxbc
