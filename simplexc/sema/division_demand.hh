#pragma once

#include <string>
#include <vector>

#include "hir.hh"

namespace simplexc::sema {

std::vector<std::string> gate_shared_division(Hir& hir);

}  // namespace simplexc::sema
