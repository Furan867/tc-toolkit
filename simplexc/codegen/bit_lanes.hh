#pragma once

#include <llvm-c/Types.h>

#include <cstddef>

namespace simplexc::codegen {

struct BitLaneReport {
    std::size_t roots = 0;
    std::size_t removed = 0;
    std::size_t inserted = 0;
};

BitLaneReport recover_bit_lanes(LLVMModuleRef module);

}  // namespace simplexc::codegen
