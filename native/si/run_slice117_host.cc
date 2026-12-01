#include <windows.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string_view>

extern "C" void tc_main();
extern "C" void thread_exit() {}

namespace {
using Page = std::array<std::uint8_t, 4096>;
constexpr std::uintptr_t base = 0x18000000000;
constexpr std::size_t case_count = 13;
constexpr std::size_t vector_count = 3;
constexpr std::size_t output_base = 128;

struct Vector { std::uint64_t input, expected; };
struct Case { unsigned record; std::array<Vector, vector_count> vectors; };

void store(Page& page, std::size_t offset, std::uint64_t value) {
    std::memcpy(page.data() + offset, &value, sizeof(value));
}

std::uint64_t load(const Page& page, std::size_t offset) {
    std::uint64_t value;
    std::memcpy(&value, page.data() + offset, sizeof(value));
    return value;
}

void check(Page& page, const char* vectors_path, bool cross_record) {
    std::ifstream input(vectors_path);
    std::array<Case, case_count> cases{};
    for (std::size_t i = 0; i < cases.size(); ++i) {
        for (auto& vec : cases[i].vectors) {
            std::size_t index;
            unsigned record;
            if (!(input >> index >> record >> vec.input >> vec.expected) || index != i ||
                (cases[i].record != 0 && cases[i].record != record)) {
                throw std::runtime_error("invalid slice vectors");
            }
            cases[i].record = record;
        }
    }
    for (std::size_t sample = 0; sample < vector_count; ++sample) {
        page.fill(0xa5);
        for (std::size_t i = 0; i < cases.size(); ++i) {
            store(page, 8 * i, cases[i].vectors[sample].input);
        }
        auto expected = page;
        tc_main();
        for (std::size_t i = 0; i < cases.size(); ++i) {
            const auto& row = cases[i];
            const auto want = row.vectors[sample].expected;
            const auto actual = load(page, output_base + 8 * i);
            const bool substituted = cross_record && row.record == 249 && sample != 0;
            const auto result = substituted ? 1 - want : want;
            std::cout << "record=" << row.record << " vector=" << sample << std::hex
                      << " input=" << row.vectors[sample].input << " expected=" << want
                      << " actual=" << actual << std::dec << (substituted ? " cross-record mismatch" : "") << '\n';
            if (actual != result) throw std::runtime_error("unexpected slice result");
            store(expected, output_base + 8 * i, result);
        }
        if (page != expected) throw std::runtime_error("slice changed surrounding bytes");
    }
}
}  // namespace

int main(int argc, char** argv) {
    void* const address = reinterpret_cast<void*>(base);
    void* const memory = VirtualAlloc(address, sizeof(Page), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    int status = 1;
    try {
        if (argc != 3) throw std::runtime_error("usage: run_slice117_host VECTORS ARM");
        if (memory != address) throw std::runtime_error("cannot allocate offline fixture page");
        auto& page = *new (memory) Page;
        check(page, argv[1], std::string_view(argv[2]) == "cross-record");
        std::cout << "PASS " << argv[2] << " all 39 vectors and surrounding bytes\n";
        status = 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL slice fixture runtime: " << error.what() << '\n';
    }
    if (memory && !VirtualFree(memory, 0, MEM_RELEASE)) status = 1;
    return status;
}
