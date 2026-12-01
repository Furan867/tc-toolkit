#include <windows.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <new>
#include <stdexcept>

extern "C" void tc_main();
extern "C" void thread_exit() {}

namespace {
using Page = std::array<std::uint8_t, 4096>;
constexpr std::uintptr_t base = 0x18000000000;
constexpr std::size_t state_a = 3239, cache_a = 3243, state_b = 3271, cache_b = 3275;

void store(Page& page, std::size_t offset, std::uint32_t value) {
    std::memcpy(page.data() + offset, &value, sizeof(value));
}

std::uint32_t load(const Page& page, std::size_t offset) {
    std::uint32_t value;
    std::memcpy(&value, page.data() + offset, sizeof(value));
    return value;
}

void check_ticks(Page& page, std::uint32_t initial_a, std::uint32_t initial_b) {
    page.fill(0xa5);
    store(page, state_a, initial_a);
    store(page, state_b, initial_b);
    store(page, cache_a, 0x12345678);
    store(page, cache_b, 0x9abcdef0);
    auto expected = page;
    auto old_a = initial_a;
    auto old_b = initial_b;
    for (int tick = 1; tick <= 3; ++tick) {
        const auto next_a = std::uint32_t{0} - old_b;
        const auto next_b = std::uint32_t{0} - old_a;
        store(expected, cache_a, old_a);
        store(expected, cache_b, old_b);
        store(expected, state_a, next_a);
        store(expected, state_b, next_b);
        tc_main();
        std::cout << "TICK " << tick << std::hex
                  << " A(cache,state)=" << load(page, cache_a) << ',' << load(page, state_a)
                  << " B(cache,state)=" << load(page, cache_b) << ',' << load(page, state_b)
                  << std::dec << '\n';
        if (page != expected) throw std::runtime_error("incorrect delay cache, state or surrounding bytes");
        old_a = next_a;
        old_b = next_b;
    }
}
}  // namespace

int main() {
    void* const address = reinterpret_cast<void*>(base);
    void* const memory = VirtualAlloc(address, sizeof(Page), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    int status = 1;
    try {
        if (memory != address) throw std::runtime_error("cannot allocate offline fixture page");
        auto& page = *new (memory) Page;
        check_ticks(page, 0x01020304, 0x9abcdef1);
        check_ticks(page, 0x80000000, 0xffffffff);
        std::cout << "PASS delay pair caches, commits and surrounding bytes over six ticks\n";
        status = 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL delay pairs runtime: " << error.what() << '\n';
    }
    if (memory && !VirtualFree(memory, 0, MEM_RELEASE)) {
        std::cerr << "FAIL cannot free offline fixture page\n";
        status = 1;
    }
    return status;
}
