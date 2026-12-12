#include <windows.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <new>
#include <string_view>

extern "C" void tc_main();
extern "C" void thread_exit() {}

int main(int argc, char** argv) {
    const bool paired = argc == 3 && std::string_view(argv[2]) == "--paired-pages";
    if (!paired && argc != 2) return 2;
    using Word = std::uint64_t;
    using Page = std::array<Word, 512>;
    auto* const address = reinterpret_cast<void*>(std::uintptr_t{0x18000000000});
    auto* const memory = VirtualAlloc(address, sizeof(Page), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (memory != address) return 2;
    auto* const page = new (memory) Page;
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) return 2;
    std::size_t count = 0;
    Page expected;
    while (input.read(reinterpret_cast<char*>(expected.data()), sizeof(Page))) {
        if (paired) {
            *page = expected;
            if (!input.read(reinterpret_cast<char*>(expected.data()), sizeof(Page))) return 2;
        } else {
            page->fill(0xca06b477728d0bdf);
            for (std::size_t i = 0; i < 4; ++i) (*page)[i] = expected[i];
        }
        tc_main();
        for (std::size_t i = 0; i < page->size(); ++i) {
            if ((*page)[i] == expected[i]) continue;
            std::cerr << "vector=" << count << " slot=" << i << " got=" << (*page)[i]
                      << " expected=" << expected[i] << '\n';
            return 1;
        }
        ++count;
    }
    if (!input.eof() || input.gcount() != 0 || count == 0) return 2;
    if (!VirtualFree(memory, 0, MEM_RELEASE)) return 2;
    std::cout << "PASS " << count << " whole-page comparisons\n";
}
