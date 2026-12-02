#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <new>

extern "C" void tc_main();
extern "C" void thread_exit() {}

namespace {

using Byte = std::uint8_t;
using Word = std::uint16_t;
using Page = std::array<Byte, 4096>;

constexpr Byte untouched = 0xca;

using Banks = std::array<Word, 3>;

template <typename T>
void put(Page& page, std::size_t offset, T value) {
    std::memcpy(page.data() + offset, &value, sizeof(value));
}

bool check(Page& memory, std::uint32_t selector, Byte flags, const Banks& banks) {
    const auto [a, b, c] = banks;
    Page expected;
    expected.fill(untouched);
    put(expected, 0, selector);
    expected[4] = flags;
    put(expected, 6, a);
    put(expected, 8, b);
    put(expected, 10, c);
    memory = expected;

    const auto mixed = static_cast<Word>((std::uint32_t{b} << 2) ^ c);
    const auto shifted = static_cast<Word>(mixed >> 3);
    const Word read = selector == 1 ? a : selector == 0x80000001u ? shifted : selector == 3 ? c : 0;
    put(expected, 18, read);
    expected[20] = selector == 1 || selector == 0x80000001u || selector == 3;

    const bool use_a = (flags & 3) != 0;
    const bool use_b = (flags & 4) != 0;
    const bool use_both = (flags & 8) != 0;
    expected[22] = use_a && (a & 1) != 0;
    expected[23] = use_a;
    put<Word>(expected, 24, use_a ? a : 0);
    const auto partial = static_cast<Word>((use_a ? a : 0) | (use_b ? b : 0));
    put(expected, 26, partial);
    if (use_a && use_b && a != b) expected[28] = 1;
    expected[29] = use_a || use_b;

    expected[31] = selector == 1 || selector == 0x80000001u;
    put<Word>(expected, 32, selector == 1 ? a : 0);
    put<Word>(expected, 34, selector == 1 ? a : 0xffff);
    put<Word>(expected, 36, selector == 1 ? a : selector == 0x80000001u ? b : 0);

    if (use_both && a != b) expected[40] = 1;
    expected[41] = use_both;
    put<Word>(expected, 42, use_both ? static_cast<Word>(a | b) : 0);
    put(expected, 44, partial);
    expected[46] = expected[28];
    put(expected, 48, b);

    tc_main();
    for (std::size_t i = 0; i < expected.size(); ++i) {
        if (memory[i] == expected[i]) continue;
        std::cerr << "selector=" << selector << " flags=" << +flags << " offset=" << i
                  << " got=" << +memory[i] << " expected=" << +expected[i] << '\n';
        return false;
    }
    return true;
}

}  // namespace

int main() {
    void* const address = reinterpret_cast<void*>(std::uintptr_t{0x18000000000});
    void* const mapping = VirtualAlloc(address, sizeof(Page), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (mapping != address) {
        std::cerr << "cannot allocate offline fixture page\n";
        return 1;
    }
    auto* const page = new (mapping) Page;
    constexpr std::array<std::uint32_t, 5> selectors{0, 1, 3, 0x80000001u, 0xffffffffu};
    constexpr std::array<Banks, 4> banks{{{0, 0, 0}, {0xffff, 0xffff, 0xffff},
                                          {0x53, 0x8080, 0xa57d}, {0xca, 1, 0x80}}};
    for (auto selector : selectors) {
        for (Byte flags = 0; flags < 16; ++flags) {
            for (const auto& words : banks) {
                if (!check(*page, selector, flags, words)) return 1;
            }
        }
    }
    if (!VirtualFree(mapping, 0, MEM_RELEASE)) return 1;
    std::cout << "PASS 320 whole-page comparisons\n";
}
