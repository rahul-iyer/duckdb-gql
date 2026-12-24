#pragma once

#include "gql_ast.hpp"

#include "duckdb/common/optional_ptr.hpp"

namespace duckdb {

class ClientContext;

//! Rewrites a query that aggregates or removes duplicates over a fixed-length pattern into stages. Each stage matches
//! part of the pattern and keeps one row per combination of the vertices that the rest of the query still reads, with
//! the number of matches it stands for:
//!
//!   MATCH (a)-[:R]->(b)-[:S]->(c) RETURN c, count(*)
//!   MATCH (a)-[:R]->(b) RETURN b, count(*) AS w NEXT MATCH (b)-[:S]->(c) RETURN c, sum(w)
//!
//! Returns null when the query has another shape, or when the graph's counts do not promise fewer rows that way.
shared_ptr<GqlMatchStatement> GqlAggregateEarly(ClientContext &context, const GqlMatchStatement &query);

} // namespace duckdb
