#include <windows.h>

#include <array>
#include <cstdint>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

extern "C" void tc_main();
extern "C" void thread_exit() {}
int fixture_tick = -1;

namespace {

using Byte = std::uint8_t;
using FixturePage = std::array<Byte, 4096>;

// These offsets match the bindings in run_plan_trace.si.
constexpr std::size_t state = 16, cache = 17, first_output = 32, second_output = 33;

void check(bool ok, const char* diagnostic) {
    if (!ok) throw std::runtime_error(diagnostic);
}

void check_ticks(FixturePage& page, bool needs_when_true) {
    constexpr std::array needs{false, true, true, false};
    constexpr std::array<Byte, needs.size()> first_fallback{255, 9, 91, 77};
    constexpr std::array<Byte, needs.size()> second_fallback{213, 83, 37, 29};
    page.fill(0xca);
    Byte expected_state = 17;
    page[state] = expected_state;
    for (std::size_t i = 0; i < needs.size(); ++i) {
        page[0] = Byte(needs[i] == needs_when_true);
        page[1] = first_fallback[i];
        page[3] = second_fallback[i];
        auto expected = page;
        expected[cache] = expected_state;
        const auto incremented = static_cast<Byte>(expected_state + 1);
        expected_state = needs[i] ? incremented : first_fallback[i];
        expected[state] = expected_state;
        expected[first_output] = expected_state;
        expected[second_output] = needs[i] ? incremented : second_fallback[i];

        fixture_tick = static_cast<int>(i);
        tc_main();
        check(page == expected, "fixture page differs from the tick model");
        std::cout << "tick=" << i << " needs=" << needs[i] << " cache=" << +page[cache]
                  << " state=" << +page[state] << " outputs=" << +page[first_output]
                  << ',' << +page[second_output] << '\n';
    }
    std::cout << "PASS fixture bytes at every tick\n";
}

}  // namespace

int main(int argc, char** argv) {
    int status = 1;
    void* memory = nullptr;
    try {
        check(argc == 3, "usage: run_plan_specialize_host BASE false|true");
        const std::string_view polarity = argv[2];
        check(polarity == "false" || polarity == "true", "invalid polarity");
        const auto base = static_cast<std::uintptr_t>(std::stoull(argv[1], nullptr, 0));
        void* const requested = reinterpret_cast<void*>(base);
        memory = VirtualAlloc(requested, sizeof(FixturePage), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        check(memory == requested && memory != nullptr, "cannot allocate offline fixture page");
        auto* const page = new (memory) FixturePage;
        check(page->data() == memory, "fixture bytes are not at the SI base address");
        check_ticks(*page, polarity == "true");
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
