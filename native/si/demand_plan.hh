#ifndef TC_SI_DEMAND_PLAN_HH
#define TC_SI_DEMAND_PLAN_HH

#include "run_plan.hh"

#include <cstddef>
#include <functional>
#include <optional>

namespace tc::si {

ExecutionPlan plan_single_demand(const SemanticGraph& graph);

struct DemandPlanCost {
    double lower;
    double upper;
};

// Costs are comparable per-tick bounds. Missing or invalid bounds provide no evidence.
using DemandPlanCostModel = std::function<std::optional<DemandPlanCost>(
    const SemanticGraph&, const ExecutionPlan&)>;

// The original is scored outside the budget. Each nomination, even if invalid, uses one slot.
// A unique lowest upper bound must beat the original's lower bound to change the plan.
ExecutionPlan search_demand_plan(const SemanticGraph& graph, std::size_t nomination_budget,
                                 const DemandPlanCostModel& cost);

}  // namespace tc::si

#endif
