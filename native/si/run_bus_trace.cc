#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

extern "C" void tc_main();
extern "C" void thread_exit() {}

namespace {

using Byte = std::uint8_t;
using FixturePage = std::array<Byte, 4096>;
using Tick = std::array<Byte, 5>;

constexpr std::size_t replay_offset = 8;
constexpr std::size_t halt_count_offset = 16;
constexpr std::size_t halt_cycle_offset = 17;
constexpr std::size_t output_at_halt_offset = 18;
constexpr std::size_t cycle_count_offset = 19;
constexpr std::size_t first_tick_offset = 32;
constexpr std::size_t second_tick_offset = 40;
constexpr Byte untouched = 0xca;
constexpr Byte unwritten_output = 0xd6;

struct Case {
    Byte controls;
    std::string_view name;
    Tick tick;  // OR, AND, valid, level output, level output_is_z.
    Byte halts;
};

// Counter request 4, lines 1249, 1333–1338 and 1547–1555, and TC-SI §5 / evidence F.
// The input nibble is B data, B enable, A data, A enable, most significant bit first.
constexpr std::array cases{
    Case{0x0, "off-00", {0, 1, 0, 0xa0, 0}, 0},
    Case{0x2, "off-10", {0, 1, 0, 0xa0, 0}, 0},
    Case{0x8, "off-01", {0, 1, 0, 0xa0, 0}, 0},
    Case{0xa, "off-11", {0, 1, 0, 0xa0, 0}, 0},
    Case{0x1, "A0", {0, 0, 1, 0xa0, 0}, 0},
    Case{0x9, "A0-B-disabled-1", {0, 0, 1, 0xa0, 0}, 0},
    Case{0x3, "A1", {1, 1, 1, 0xa1, 0}, 0},
    Case{0xb, "A1-B-disabled-1", {1, 1, 1, 0xa1, 0}, 0},
    Case{0x4, "B0", {0, 0, 1, 0xa0, 0}, 0},
    Case{0x6, "B0-A-disabled-1", {0, 0, 1, 0xa0, 0}, 0},
    Case{0xc, "B1", {1, 1, 1, 0xa1, 0}, 0},
    Case{0xe, "B1-A-disabled-1", {1, 1, 1, 0xa1, 0}, 0},
    Case{0x5, "both-0", {0, 0, 1, 0xa0, 0}, 0},
    Case{0xf, "both-1", {1, 1, 1, 0xa1, 0}, 0},
    Case{0x7, "conflict-10", {1, 0, 1, 0xa1, 0}, 1},
    Case{0xd, "conflict-01", {1, 0, 1, 0xa1, 0}, 1},
};

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void print_tick(const Tick& tick) {
    std::cout << +tick[0] << ',' << +tick[1] << ',' << +tick[2] << ','
              << +tick[3] << ',' << +tick[4];
}

void check_case(FixturePage& page, const Case& test) {
    page.fill(untouched);
    const auto input = static_cast<Byte>(0xa0u + test.controls);
    page[0] = input;
    page[halt_count_offset] = 0;
    tc_main();

    std::uint64_t replay;
    std::memcpy(&replay, page.data() + replay_offset, sizeof(replay));
    Tick first;
    Tick second;
    std::copy_n(page.begin() + first_tick_offset, first.size(), first.begin());
    std::copy_n(page.begin() + second_tick_offset, second.size(), second.begin());
    const Byte expected_cycles = test.halts ? 1 : 2;
    const Tick expected_second = test.halts ? Tick{untouched, untouched, untouched, untouched, untouched} : test.tick;
    const Byte expected_halt_cycle = test.halts ? 0 : untouched;
    const Byte expected_output_at_halt = test.halts ? unwritten_output : untouched;
    const Byte halt_cycle = page[halt_cycle_offset];
    const Byte output_at_halt = page[output_at_halt_offset];

    std::cout << test.name << " input=0x" << std::hex << +input << std::dec << " expected tick0=";
    print_tick(test.tick);
    std::cout << " tick1=";
    print_tick(expected_second);
    std::cout << " halt=" << +test.halts << '@' << +expected_halt_cycle << " cycles=" << +expected_cycles
              << " output_at_halt=" << +expected_output_at_halt << " actual tick0=";
    print_tick(first);
    std::cout << " tick1=";
    print_tick(second);
    std::cout << " halt=" << +page[halt_count_offset] << '@' << +halt_cycle
              << " cycles=" << +page[cycle_count_offset] << " output_at_halt=" << +output_at_halt
              << " replay=" << replay << '\n';

    require(first == test.tick, "wrong first-tick bus report or level output");
    require(second == expected_second, "wrong second-tick report or burst did not stop");
    require(page[halt_count_offset] == test.halts && halt_cycle == expected_halt_cycle,
            "wrong Halt count or cycle");
    require(page[cycle_count_offset] == expected_cycles, "wrong completed cycle count");
    require(output_at_halt == expected_output_at_halt, "wrong output witness at Halt");
    require(page[0] == input && replay == input, "wrong input or replay write");
}

}  // namespace

int main(int argc, char** argv) {
    int status = 1;
    void* memory = nullptr;
    try {
        require(argc == 2, "usage: PROGRAM BASE");
        const auto address = static_cast<std::uintptr_t>(std::stoull(argv[1], nullptr, 0));
        auto* const requested = reinterpret_cast<void*>(address);
        memory = VirtualAlloc(requested, sizeof(FixturePage), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        require(memory == requested && memory != nullptr, "cannot allocate offline fixture page");
        auto* const page = new (memory) FixturePage;
        require(page->data() == memory, "fixture bytes are not at the SI base address");
        std::cout << "tick fields = OR, AND, valid, output, output_is_z\n";
        for (const auto& test : cases) check_case(*page, test);
        std::cout << "PASS U1 bus: " << cases.size() << " rows\n";
        status = 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
    }
    if (memory && !VirtualFree(memory, 0, MEM_RELEASE)) {
        std::cerr << "FAIL cannot free offline fixture page\n";
        status = 1;
    }
    return status;
}
