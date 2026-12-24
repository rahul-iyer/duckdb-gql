#pragma once

#include "gql_algorithms.hpp"

namespace duckdb {

//! The algorithms described by a table in gql_analytics.cpp: how CALL sees them, and as table functions.
const vector<GqlProcedureDefinition> &GqlAnalyticsProcedures();
vector<TableFunction> GqlAnalyticsFunctions();

//! The type of the vectors that algorithms write. Counts and orders are never negative, so an INTEGER is a UBIGINT.
LogicalType GqlAlgorithmOutputType(GqlTypeId type);

//! For CALL inside a query: whether such an algorithm has this name, and running it with its default options.
bool GqlIsAnalyticsProcedure(const string &name);
unique_ptr<FunctionData> GqlAnalyticsCallBind(const string &name, const string &graph_name, const string &vertex_label);
unique_ptr<GlobalTableFunctionState> GqlAnalyticsCallState();
void GqlAnalyticsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output);

} // namespace duckdb
