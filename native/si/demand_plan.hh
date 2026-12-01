#ifndef TC_SI_DEMAND_PLAN_HH
#define TC_SI_DEMAND_PLAN_HH

#include "run_plan.hh"

namespace tc::si {

ExecutionPlan plan_single_demand(const SemanticGraph& graph);

}  // namespace tc::si

#endif
