#pragma once

#include <llvm-c/Types.h>

#include <cstddef>
#include <optional>

namespace simplexc::codegen {

struct DecoderDispatchReport {
    std::size_t cases;
    std::size_t controls;
    std::size_t duplicated_instructions;
};

std::optional<DecoderDispatchReport> version_decoder_dispatch(LLVMModuleRef module);

}  // namespace simplexc::codegen
