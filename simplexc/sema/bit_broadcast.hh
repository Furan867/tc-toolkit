#pragma once

#include <vector>

#include "hir.hh"

namespace simplexc::sema {

std::vector<Span> fold_bit_broadcasts(Hir& hir);

}  // namespace simplexc::sema
