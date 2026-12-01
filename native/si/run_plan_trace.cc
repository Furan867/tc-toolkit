#include <windows.h>

#include <array>
#include <cstdint>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

extern "C" void tc_main();
extern "C" void thread_exit() {}  // The compiled fixture returns to this host after one tick.

namespace {

using Byte = std::uint8_t;
using Event = std::array<Byte, 2>;
using FixturePage = std::array<Byte, 4096>;

// These offsets match the bindings in run_plan_trace.si.
constexpr std::size_t input_offset = 0;
constexpr std::size_t state_offset = 16;
constexpr std::size_t output_offset = 32;
constexpr std::size_t trace_offset = 48;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Case {
    Byte set;
    Byte value;
    Byte old;
    Byte cache;
    Byte committed;
    Byte output;
};

void check_events(const FixturePage& page, const std::vector<Event>& expected, bool traced) {
    require(page[trace_offset] == expected.size(), "wrong event count");
    unsigned evaluations = 0;
    constexpr std::array names{"", "cache", "increment", "commit", "output", "second-output"};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const Byte kind = page[trace_offset + 1 + i * 2];
        const Byte value = page[trace_offset + 2 + i * 2];
        require(Event{kind, value} == expected[i], "wrong event order or value");
        if (kind == 2) ++evaluations;
        std::cout << ' ' << names.at(kind) << ':' << +value;
    }
    if (traced) std::cout << " evaluations=" << evaluations;
    std::cout << '\n';
}

void check_tick(FixturePage& page, bool demand, bool traced, const Case& tick) {
    page.fill(Byte{0xca});
    page[input_offset] = tick.set;
    page[input_offset + 1] = tick.value;
    page[state_offset] = tick.old;
    page[trace_offset] = 0;
    tc_main();

    require(page[state_offset + 1] == tick.cache, "wrong old cache");
    require(page[state_offset] == tick.committed, "wrong committed state");
    require(page[output_offset] == tick.output, "wrong output");
    require(page[input_offset] == tick.set && page[input_offset + 1] == tick.value, "input was overwritten");
    std::cout << (demand ? "demand" : "original") << (traced ? " trace" : " plain")
              << " Set=" << +tick.set << " Value=" << +tick.value << " old=" << +tick.old
              << " -> cache=" << +page[state_offset + 1] << " committed=" << +page[state_offset]
              << " output=" << +page[output_offset];

    std::vector<Event> expected;
    if (traced) {
        expected.push_back({1, tick.cache});
        if (!demand || tick.set == 0) expected.push_back({2, static_cast<Byte>(tick.old + 1)});
        expected.push_back({3, tick.committed});
        expected.push_back({4, tick.output});
    }
    check_events(page, expected, traced);
}

void check_shared_tick(FixturePage& page, bool demand, bool traced, std::string_view polarity,
                       bool first_needs, bool second_needs) {
    const Byte old = first_needs ? 127 : 255;
    const Byte incremented = static_cast<Byte>(old + 1);
    const Byte first_fallback = first_needs ? 3 : 9;
    const Byte second_fallback = second_needs ? 42 : 203;
    const std::array<Byte, 4> inputs{
        Byte(first_needs == (polarity[0] == 't')), first_fallback,
        Byte(second_needs == (polarity[1] == 't')), second_fallback
    };
    page.fill(Byte{0xca});
    for (std::size_t i = 0; i < inputs.size(); ++i) page[input_offset + i] = inputs[i];
    page[state_offset] = old;
    page[trace_offset] = 0;
    tc_main();

    const Byte first = first_needs ? incremented : first_fallback;
    const Byte second = second_needs ? incremented : second_fallback;
    require(page[state_offset + 1] == old, "wrong shared old cache");
    require(page[state_offset] == first, "wrong shared committed state");
    require(page[output_offset] == first, "wrong first selector output");
    require(page[output_offset + 1] == second, "wrong second selector output");
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        require(page[input_offset + i] == inputs[i], "shared input was overwritten");
    }
    std::cout << (demand ? "demand" : "original") << (traced ? " trace" : " plain")
              << " polarity=" << polarity << " p=" << +inputs[0] << " q=" << +inputs[2]
              << " needs=" << first_needs << second_needs
              << " -> outputs=" << +page[output_offset] << ',' << +page[output_offset + 1];
    std::vector<Event> expected;
    if (traced) {
        expected.push_back({1, old});
        if (!demand || first_needs || second_needs) expected.push_back({2, incremented});
        expected.push_back({3, first});
        expected.push_back({4, first});
        expected.push_back({5, second});
    }
    check_events(page, expected, traced);
}

}  // namespace

int main(int argc, char** argv) {
    int status = 1;
    void* memory = nullptr;
    try {
        require(argc == 4 || argc == 5, "usage: PROGRAM BASE original|demand plain|trace [ff|ft|tf|tt]");
        const std::string_view arm = argv[2];
        const std::string_view mode = argv[3];
        require((arm == "original" || arm == "demand") && (mode == "plain" || mode == "trace"),
                "unknown test arm or mode");
        const auto address = static_cast<std::uintptr_t>(std::stoull(argv[1], nullptr, 0));
        auto* const requested = reinterpret_cast<void*>(address);
        memory = VirtualAlloc(requested, sizeof(FixturePage), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        require(memory == requested && memory != nullptr, "cannot allocate offline fixture page");
        auto* const page = new (memory) FixturePage;
        require(page->data() == memory, "fixture bytes are not at the SI base address");
        if (argc == 5) {
            const std::string_view polarity = argv[4];
            require(polarity.size() == 2 && polarity.find_first_not_of("ft") == std::string_view::npos,
                    "invalid polarity");
            for (bool first_needs : {false, true}) {
                for (bool second_needs : {false, true}) {
                    check_shared_tick(*page, arm == "demand", mode == "trace", polarity, first_needs, second_needs);
                }
            }
        } else {
            for (const auto& tick : {Case{0, 9, 255, 255, 0, 255}, Case{1, 3, 127, 127, 3, 127}}) {
                check_tick(*page, arm == "demand", mode == "trace", tick);
            }
        }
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
