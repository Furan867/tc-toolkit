#include "counter_run_test_input.hh"
#include "run_transaction.hh"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <process.h>
#include <utility>

namespace {
using namespace tc::si;
using namespace tc::si::test_input;
namespace fs = std::filesystem;

std::string read_bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input), "cannot read " + path.string());
    std::string bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    require(!input.bad(), "failed reading " + path.string());
    return bytes;
}

void write_bytes(const fs::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary);
    output << bytes;
    output.close();
    require(static_cast<bool>(output), "cannot write " + path.string());
}

// _wspawnv joins the argument strings before launching the Windows child.
std::wstring quoted_path(const fs::path& path) {
    return L"\"" + path.wstring() + L"\"";
}

void run_compiler(const fs::path& executable, const std::vector<std::wstring>& arguments) {
    const auto argv0 = quoted_path(executable);
    std::vector<const wchar_t*> argv{argv0.c_str()};
    for (const auto& argument : arguments) argv.push_back(argument.c_str());
    argv.push_back(nullptr);
    std::cout << std::flush;
    const auto status = _wspawnv(_P_WAIT, executable.c_str(), argv.data());
    if (status != 0) throw RunCompileError("compiler exit " + std::to_string(status));
}

struct Compilers {
    fs::path cli;
    fs::path stdlib;
    fs::path objects;
    fs::path python;
    fs::path checker;
};

struct Fixture {
    PreparedRequest prepared;
    RunTemplateBindings bindings;
    VerifiedRunEnvelope envelope;
    fs::path archive;
};

Fixture load_fixture(const fs::path& dir, fs::path archive, bool counter) {
    std::ifstream packet(dir / "prepared.txt");
    PreparedRequest prepared;
    RunTemplateBindings bindings;
    if (counter) {
        auto data = read_counter_request(packet);
        prepared = std::move(data.request);
        bindings = std::move(data.bindings);
    } else {
        prepared = read_prepared_request(packet, 1024);
        bindings.request = prepared.identity;
        finish(packet);
    }
    VerifiedRunEnvelope envelope{prepared.identity, read_bytes(dir / "prefix.si"),
                                 read_bytes(dir / "suffix.si")};
    return {std::move(prepared), std::move(bindings), std::move(envelope), std::move(archive)};
}

RunArtifact read_artifact(const fs::path& blob) {
    const auto code = read_bytes(blob);
    const auto entry_text = read_bytes(blob.string() + ".entry");
    return {{code.begin(), code.end()}, static_cast<std::size_t>(std::stoull(entry_text, nullptr, 16))};
}

enum class Injection { none, compiler_error, invalid_entry, wrong_request };

struct Trial {
    RunSelection selection;
    Injection injection = Injection::none;
};

void check_transaction(const Compilers& compilers, const Fixture& fixture,
                       const fs::path& work, const Trial& trial) {
    require(fs::create_directory(work), "trial directory already exists");
    unsigned candidate_count = 0;
    unsigned original_count = 0;
    auto prepared = fixture.prepared;
    if (trial.injection == Injection::wrong_request) ++prepared.identity.request_index;
    const auto result = transact_run_request(
        fixture.envelope, std::move(prepared), fixture.bindings,
        [&](std::string_view candidate) {
            ++candidate_count;
            std::cout << "CANDIDATE " << work.filename().string() << '\n';
            const auto source = work / "candidate.si";
            const auto blob = work / "candidate.bin";
            write_bytes(source, candidate);
            auto stdlib = compilers.stdlib;
            if (trial.injection == Injection::compiler_error) {
                stdlib = work / "invalid-stdlib.si";
                write_bytes(stdlib, "def {\n");
            }
            run_compiler(compilers.cli, {
                L"--src", quoted_path(source), L"--stdlib", quoted_path(stdlib),
                L"--objs-dir", quoted_path(compilers.objects), L"--out", quoted_path(blob), L"--timing",
            });
            auto artifact = read_artifact(blob);
            if (trial.injection == Injection::invalid_entry) artifact.entry = artifact.blob.size();
            return artifact;
        },
        [&](const RequestIdentity& request) {
            ++original_count;
            std::cout << "ORIGINAL_REPLAY " << work.filename().string() << '\n';
            require(request == fixture.prepared.identity, "fallback received another request identity");
            const auto source = work / "original.si";
            const auto blob = work / "original.bin";
            auto original = read_bytes(fixture.archive);
            write_bytes(source, original);
            run_compiler(compilers.python, {
                L"-X", L"utf8", L"-B", quoted_path(compilers.checker), L"--compile-reference",
                quoted_path(source), quoted_path(blob),
                quoted_path(fixture.archive.parent_path().parent_path() / "game" / "compile_real.dll"),
            });
            return CompiledRunRequest{request, std::move(original), read_artifact(blob)};
        });
    require(result.selection == trial.selection, result.diagnostic);
    require(result.compiled.request == fixture.envelope.request, "published another request identity");
    require(result.diagnostic.empty() == (trial.selection == RunSelection::independent),
            "diagnostic and publication disagree");
    require(candidate_count == (trial.selection == RunSelection::rejected ? 0u : 1u),
            "wrong candidate compile count");
    require(original_count == (trial.selection == RunSelection::independent ? 0u : 1u),
            "wrong original request replay count");
    const auto& blob = result.compiled.artifact.blob;
    write_bytes(work / "published.si", result.compiled.source);
    write_bytes(work / "published.bin", {reinterpret_cast<const char*>(blob.data()), blob.size()});
    std::ofstream entry(work / "published.bin.entry");
    entry << std::hex << result.compiled.artifact.entry << '\n';
    entry.close();
    require(static_cast<bool>(entry), "cannot write published entry");
    std::cout << "PASS " << work.filename().string() << " candidate_compiles=" << candidate_count
              << " original_request_replays=" << original_count << " diagnostic=" << result.diagnostic << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 9, "usage: run_transaction_test WORK COUNTER_SI RV32IM_SI CLI STDLIB OBJS PYTHON CHECKER");
        const fs::path work = argv[1];
        const auto counter = load_fixture(work / "counter", argv[2], true);
        const auto rv32 = load_fixture(work / "rv32im", argv[3], false);
        const Compilers compilers{argv[4], argv[5], argv[6], argv[7], argv[8]};
        check_transaction(compilers, counter, work / "success", {RunSelection::independent});
        check_transaction(compilers, rv32, work / "coverage", {RunSelection::rejected});
        check_transaction(compilers, counter, work / "compile-failure",
                          {RunSelection::compile_failed, Injection::compiler_error});
        check_transaction(compilers, rv32, work / "after-failure-rv32im", {RunSelection::rejected});
        check_transaction(compilers, counter, work / "invalid-entry",
                          {RunSelection::compile_failed, Injection::invalid_entry});
        check_transaction(compilers, counter, work / "wrong-request",
                          {RunSelection::rejected, Injection::wrong_request});
        check_transaction(compilers, counter, work / "after-failure-counter", {RunSelection::independent});
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL run transaction: " << error.what() << '\n';
        return 1;
    }
}
