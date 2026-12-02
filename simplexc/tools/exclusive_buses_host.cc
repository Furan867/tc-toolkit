#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <new>
#include <string_view>
#include <utility>

extern "C" void tc_main();
extern "C" void thread_exit() {}

namespace {

using Byte = std::uint8_t;
using Word = std::uint16_t;
using Page = std::array<Byte, 4096>;
constexpr Byte untouched = 0xca;

void put_word(Page& page, std::size_t offset, Word value) {
    std::memcpy(page.data() + offset, &value, sizeof(value));
}

bool check(Page& memory, std::string_view scenario, Byte selector, Word left, Word right) {
    Page expected;
    expected.fill(untouched);
    expected[0] = selector;
    expected[10] = 0;
    put_word(expected, 2, left);
    put_word(expected, 4, right);
    memory = expected;

    const bool use_left = selector == 1;
    const bool use_right = scenario == "overlap" ? selector != 0 :
                           scenario == "guard-version" || scenario == "aliased-guard" || selector == 2;
    const bool unknown_write = scenario == "unknown-write" && selector == 3;
    const Word first = use_left ? left : 0;
    const Word value = first | (use_right ? right : 0) | (unknown_write ? 0x8000 : 0);
    const Word intersection = (use_left ? left : 0xffff) & (use_right ? right : 0xffff);
    const bool conflict = value > intersection;
    const bool driven = value >= intersection;
    const Byte cycles = conflict ? 1 : 2;
    expected[8] = cycles;
    expected[9] = selector;
    if (conflict) {
        expected[10] = 1;
        expected[11] = 0;
        put_word(expected, 12, 0xcaca);
    }
    put_word(expected, 16, value);
    put_word(expected, 18, value);
    expected[20] = driven;
    expected[22] = driven;
    for (Byte tick = 0; tick < cycles; ++tick) {
        const std::size_t record = 24 + std::size_t{tick} * 8;
        put_word(expected, record, first);
        put_word(expected, record + 2, value);
        expected[record + 4] = driven;
        if (!conflict) expected[record + 5] = 0x71;
    }
    if (scenario == "unknown-reader") put_word(expected, 40, intersection);

    tc_main();
    for (std::size_t i = 0; i < expected.size(); ++i) {
        if (memory[i] == expected[i]) continue;
        std::cerr << scenario << " input=" << +selector << ',' << left << ',' << right <<
                     " offset=" << i << " got=" << +memory[i] << " want=" << +expected[i] << '\n';
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    void* const address = reinterpret_cast<void*>(std::uintptr_t{0x18000000000});
    void* const mapping = VirtualAlloc(address, sizeof(Page), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (mapping != address) {
        std::cerr << "cannot allocate offline fixture page\n";
        return 1;
    }
    auto* const page = new (mapping) Page;
    const std::array<std::pair<Word, Word>, 4> data{{
        {0, 0}, {0, 0xffff}, {0x5a5a, 0x5a5a}, {0x12, 0x80},
    }};
    bool passed = true;
    for (Byte selector = 0; selector < 4 && passed; ++selector) {
        for (const auto& [left, right] : data) {
            if (!check(*page, argv[1], selector, left, right)) {
                passed = false;
                break;
            }
        }
    }
    if (!VirtualFree(mapping, 0, MEM_RELEASE)) return 1;
    if (!passed) return 1;
    std::cout << "PASS " << argv[1] << " 16 whole-page comparisons\n";
}
