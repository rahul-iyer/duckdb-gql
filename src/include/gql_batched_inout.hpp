#pragma once

#include "duckdb/optimizer/optimizer_extension.hpp"

namespace duckdb {

//! Pre-optimizer rule propagating generic graph-operator cardinalities (from CSR
//! statistics and 1:1 fetch semantics) to DuckDB's join-order and CTE optimizers.
void GqlPreOptimizeMatchPlan(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan);

//! Post-optimizer rule giving lateral CSR expansion and element fetch whole input chunks.
void GqlBatchInOutFunctions(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan);

//! Post-optimizer rules for statements that contain a MATCH: removes lowering's fences, then batches.
void GqlOptimizeMatchPlan(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan);

} // namespace duckdb
