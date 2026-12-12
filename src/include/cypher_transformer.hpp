#pragma once

#include "duckdb/parser/parser_extension.hpp"
#include "gql_ast.hpp"

namespace duckdb {

//! Parses an openCypher query string using the official openCypher ANTLR4 grammar and
//! lowers it directly into DuckGQL's shared GqlStatement AST so that binding, logical
//! planning, cost optimization, statistics, CSR execution, and relational lowering are
//! 100% shared with ISO GQL.
ParserExtensionParseResult CypherParse(const string &query);

} // namespace duckdb
