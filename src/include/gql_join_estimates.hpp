#pragma once

#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

//! Tells the optimizer how many vertices the endpoint columns of keyed edge tables can refer to.
//! DuckLake keeps no distinct counts, and DuckDB then assumes that every edge has its own endpoints.
void GqlAddEndpointEstimates(ClientContext &context, LogicalOperator &plan);

//! Gives the scans their own statistics functions back.
void GqlRemoveEndpointEstimates(ClientContext &context, LogicalOperator &plan);

} // namespace duckdb
