#pragma once

#include <llvm-c/Types.h>

#include <cstddef>
#include <optional>

namespace simplexc::codegen {

enum class DecoderDispatchMode { Off, Single, Clustered, Field };

struct DecoderDispatchReport {
    std::size_t cases;
    std::size_t controls;
    std::size_t duplicated_instructions;
    std::size_t clustered_tests;
};

std::optional<DecoderDispatchReport> version_decoder_dispatch(
    LLVMModuleRef module, DecoderDispatchMode mode = DecoderDispatchMode::Single);

}  // namespace simplexc::codegen
