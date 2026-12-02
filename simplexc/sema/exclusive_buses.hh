#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "hir.hh"

namespace simplexc::sema {

struct SimplifiedBus {
    Span declaration;
    std::string name;
    std::size_t drivers;
};

std::vector<SimplifiedBus> simplify_exclusive_buses(Hir& hir);

}  // namespace simplexc::sema
