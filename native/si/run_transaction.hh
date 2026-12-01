#ifndef TC_SI_RUN_TRANSACTION_HH
#define TC_SI_RUN_TRANSACTION_HH

#include "run_templates.hh"

#include <cstddef>
#include <functional>
#include <string_view>

namespace tc::si {

// The adapter verifies that these bytes enclose the entire run circuit emission,
// including its symbol and effect boundary with the retained refresh and scaffold.
struct VerifiedRunEnvelope {
    RequestIdentity request;
    std::string prefix;
    std::string suffix;
};

struct RunArtifact {
    std::vector<std::uint8_t> blob;
    std::size_t entry;  // Relative to the first byte after the eight-byte blob header.
};

struct CompiledRunRequest {
    RequestIdentity request;
    std::string source;
    RunArtifact artifact;
};

class RunCompileError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class RunSelection { independent, rejected, compile_failed };

struct RunTransactionResult {
    RunSelection selection;
    CompiledRunRequest compiled;
    std::string diagnostic;
};

using CompileRunCandidate = std::function<RunArtifact(std::string_view)>;
using CompileOriginalRequest = std::function<CompiledRunRequest(const RequestIdentity&)>;

// The candidate compiler keeps its state and output private until it returns.
// RunCompileError means it is safe to start the original request from clean state.
// The original callback runs the full original generation and compilation once;
// its failures propagate. The returned pair is the sole value for publication.
RunTransactionResult transact_run_request(const VerifiedRunEnvelope& envelope, PreparedRequest prepared,
                                          const RunTemplateBindings& bindings,
                                          const CompileRunCandidate& compile_candidate,
                                          const CompileOriginalRequest& compile_original_request);

}  // namespace tc::si

#endif
