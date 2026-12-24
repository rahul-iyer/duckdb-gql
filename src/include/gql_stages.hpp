#pragma once

#include "gql_ast.hpp"

namespace duckdb {

//! Splits a linear query at its first inline call: the clauses before it return every visible
//! variable, and the rest of the query reads those rows joined with the call's rows.
shared_ptr<GqlStatement> GqlSplitInlineCalls(shared_ptr<GqlMatchStatement> query);

//! Gives an OPTIONAL MATCH whose edges may match in several ways a stage of its own, or returns null when the
//! query has none that needs it. Such a MATCH is lowered to one query per way, and only their union tells
//! whether a row found no match. `has_input` tells that the query reads rows other than those of `previous`.
shared_ptr<GqlMatchStatement> GqlSplitVaryingOptional(const GqlMatchStatement &query, bool has_input);

} // namespace duckdb
