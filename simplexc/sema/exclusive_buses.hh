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

struct SimplifiedSelectionNetwork {
    Span declaration;
    std::string name;
    std::size_t drivers;
    std::size_t merged_dispatches;
    std::size_t sunk_declarations;
    bool removed_conflict;
};

struct SelectionNetworkReport {
    std::vector<SimplifiedSelectionNetwork> networks;
    std::vector<SimplifiedBus> exclusive_buses;
};

SelectionNetworkReport simplify_selection_networks(Hir& hir, bool exclusive_buses);

}  // namespace simplexc::sema
