#include <windows.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string_view>

extern "C" void tc_main();
extern "C" void thread_exit() {}
extern "C" {
volatile int fixture_tick = -1;
}

namespace {
using Page = std::array<std::uint8_t, 4096>;
constexpr std::uintptr_t base = 0x18000000000;
constexpr std::size_t divisor_offset = 3;
constexpr std::size_t state_offset = 17, cache_offset = 21;
constexpr std::size_t first_offset = 33, second_offset = 37, strict_offset = 41;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void store(Page& page, std::size_t offset, std::uint32_t value) {
    std::memcpy(page.data() + offset, &value, sizeof(value));
}

std::uint32_t load(const Page& page, std::size_t offset) {
    std::uint32_t value;
    std::memcpy(&value, page.data() + offset, sizeof(value));
    return value;
}

struct TruthRow {
    std::uint32_t dividend;
    std::uint32_t divisor;
    std::uint32_t quotient;
    std::uint32_t remainder;
};

constexpr TruthRow truth[] = {
    {97, 7, 13, 6},
    {0x80000001, 0, 0, 0x80000001},
    {0, 0, 0, 0},
    {0xffffffff, 2, 0x7fffffff, 1},
    {0x80000005, 0x80000000, 1, 5},
    {1, 0x80000000, 0, 1},
    {0xffffffff, 0xffffffff, 1, 0},
};

void check_shared_tick(Page& page, bool quotient, bool strict, const TruthRow& row, bool p, bool q) {
    page.fill(0xca);
    page[0] = p;
    page[1] = q;
    store(page, divisor_offset, row.divisor);
    store(page, state_offset, row.dividend);
    auto expected = page;
    const auto result = quotient ? row.quotient : row.remainder;
    store(expected, cache_offset, row.dividend);
    store(expected, state_offset, p ? result : 100);
    store(expected, first_offset, p ? result : 100);
    store(expected, second_offset, q ? result : 200);
    if (strict) store(expected, strict_offset, result);
    tc_main();
    std::cout << "TICK " << fixture_tick << " p=" << p << " q=" << q
              << " x=" << row.dividend << " d=" << row.divisor
              << " cache=" << load(page, cache_offset) << " state=" << load(page, state_offset)
              << " outputs=" << load(page, first_offset) << ',' << load(page, second_offset);
    if (strict) std::cout << ',' << load(page, strict_offset);
    std::cout << '\n';
    require(page == expected, "wrong shared state, output, input or surrounding bytes");
}

void check_cascade(Page& page) {
    for (std::uint32_t old : {0u, 1u, 97u, 0xffffffffu}) {
        page.fill(0xca);
        store(page, state_offset, old);
        auto expected = page;
        store(expected, cache_offset, old);
        store(expected, state_offset, old > 1 ? 1 : 0);
        tc_main();
        std::cout << "CASCADE old=" << old << " cache=" << load(page, cache_offset)
                  << " state=" << load(page, state_offset) << '\n';
        require(page == expected, "wrong cascade state, cache or surrounding bytes");
    }
}
void check_word_cascade(Page& page) {
    constexpr TruthRow rows[] = {
        {0, 0, 0, 0},
        {0x80000000, 0x80000000, 1, 0},
        {0xffffffff, 1, 0xffffffff, 0},
        {0x80000001, 0x7fffffff, 1, 2},
        {97, 0xffffff9f, 0, 97},
    };
    for (const auto& row : rows) {
        for (bool select : {false, true}) {
            page.fill(0xca);
            page[0] = select;
            store(page, state_offset, row.dividend);
            auto expected = page;
            const auto q = select ? 0u - row.quotient : row.quotient;
            const auto r = select ? 0u - row.remainder : row.remainder;
            store(expected, cache_offset, row.dividend);
            store(expected, state_offset, select ? r : q);
            store(expected, first_offset, row.divisor);
            store(expected, second_offset, q);
            store(expected, strict_offset, r);
            store(expected, 64, select);
            store(expected, 68, 0);
            tc_main();
            std::cout << "WORD x=0x" << std::hex << row.dividend << " select=" << select
                      << " neg=0x" << load(page, first_offset) << " quotient=0x" << load(page, second_offset)
                      << " remainder=0x" << load(page, strict_offset) << " state=0x" << load(page, state_offset)
                      << std::dec << '\n';
            require(page == expected, "wrong word cascade state, outputs, replay or surrounding bytes");
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    void* const requested = reinterpret_cast<void*>(base);
    void* const memory = VirtualAlloc(requested, sizeof(Page), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    int status = 1;
    try {
        require(memory == requested, "cannot allocate offline fixture page");
        auto& page = *new (memory) Page;
        const std::string_view operation = argc > 1 ? argv[1] : "";
        if (argc == 2 && operation == "cascade") {
            check_cascade(page);
        } else if (argc == 2 && operation == "word-cascade") {
            check_word_cascade(page);
        } else {
            require(argc == 3 && (operation == "quotient" || operation == "remainder"), "unknown fixture");
            const std::string_view arm = argv[2];
            require(arm == "original" || arm == "demand" || arm == "strict", "unknown arm");
            for (int tick = 0; tick < 4; ++tick) {
                fixture_tick = tick;
                check_shared_tick(page, operation == "quotient", arm == "strict", truth[0],
                                  (tick & 2) != 0, (tick & 1) != 0);
            }
            fixture_tick = -1;
            for (const auto& row : truth) {
                check_shared_tick(page, operation == "quotient", arm == "strict", row, true, true);
            }
        }
        std::cout << "PASS fixture bytes\n";
        status = 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL U32 fixture: " << error.what() << '\n';
    }
    if (memory && !VirtualFree(memory, 0, MEM_RELEASE)) {
        std::cerr << "FAIL cannot free offline fixture page\n";
        status = 1;
    }
    return status;
}
