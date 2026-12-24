#pragma once

#include "gql_ir.hpp"

#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {

ParserExtensionPlanResult GqlLower(const GqlLogicalPlan &plan);
//! Fills `sources`, when given, with what each result column comes from.
//! What the reader of a query's result reads of one of its columns, when the column holds a node or edge.
struct GqlColumnNeeds {
	//! The value itself, and not only the fields below.
	bool whole = false;
	case_insensitive_set_t fields;
};

//! Lowers a query. `sources`, if given, receives what each result column comes from. `needs`, if given,
//! says what will be read of each, so that nodes and edges carry no other properties.
unique_ptr<SQLStatement> GqlLowerSelect(vector<GqlLogicalPlan> plans, vector<GqlColumnSource> *sources = nullptr,
                                        const vector<GqlColumnNeeds> *needs = nullptr);

} // namespace duckdb
