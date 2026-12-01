#include "run_transaction.hh"

#include <utility>

namespace tc::si {
namespace {

void validate_artifact(const RunArtifact& artifact) {
    constexpr std::size_t header_size = 8;
    constexpr std::uint64_t retained_by_compiler = std::uint64_t{1} << 62;
    if (artifact.blob.size() <= header_size || artifact.entry >= artifact.blob.size() - header_size) {
        throw RunCompileError("missing compiled code or entry outside code");
    }
    std::uint64_t header = 0;
    for (std::size_t i = 0; i < header_size; ++i) {
        header |= std::uint64_t{artifact.blob[i]} << (8 * i);
    }
    if ((header & ~retained_by_compiler) != artifact.blob.size()) {
        throw RunCompileError("compiled blob length does not match header");
    }
}

std::string emit_candidate(const VerifiedRunEnvelope& envelope, PreparedRequest prepared,
                           const RunTemplateBindings& bindings) {
    if (envelope.request != prepared.identity || envelope.request != bindings.request) {
        throw RunPlanError("run envelope request identity mismatch");
    }
    if (envelope.prefix.empty() || envelope.suffix.empty()) {
        throw RunPlanError("incomplete run envelope");
    }
    if (!bindings.static_indexer_external_nets.empty() || !bindings.external_input_nets.empty()) {
        throw RunPlanError("slice inputs cannot be published as a whole run");
    }
    const auto graph = build_run_graph(std::move(prepared), bindings);
    const auto region = emit_run(graph, original_plan(graph));
    if (region.empty()) throw RunPlanError("empty independent run emission");
    return envelope.prefix + region + envelope.suffix;
}

}  // namespace

RunTransactionResult transact_run_request(const VerifiedRunEnvelope& envelope, PreparedRequest prepared,
                                          const RunTemplateBindings& bindings,
                                          const CompileRunCandidate& compile_candidate,
                                          const CompileOriginalRequest& compile_original_request) {
    RunSelection failure = RunSelection::rejected;
    std::string diagnostic;
    try {
        auto source = emit_candidate(envelope, std::move(prepared), bindings);
        failure = RunSelection::compile_failed;
        auto artifact = compile_candidate(source);
        validate_artifact(artifact);
        return {RunSelection::independent, {envelope.request, std::move(source), std::move(artifact)}, {}};
    } catch (const RunPlanError& error) {
        if (failure != RunSelection::rejected) throw;
        diagnostic = error.what();
    } catch (const RunCompileError& error) {
        if (failure != RunSelection::compile_failed) throw;
        diagnostic = error.what();
    }

    auto original = compile_original_request(envelope.request);
    if (original.request != envelope.request || original.source.empty()) {
        throw RunCompileError("original callback did not return the complete current request");
    }
    validate_artifact(original.artifact);
    return {failure, std::move(original), std::move(diagnostic)};
}

}  // namespace tc::si
