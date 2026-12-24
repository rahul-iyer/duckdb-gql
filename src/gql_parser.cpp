#include "gql_parser.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"

#include "GQLLexer.h"
#include "GQLParser.h"
#include "antlr4-runtime.h"

#include <algorithm>
#include <cmath>
#include <regex>

#ifdef INVALID_INDEX
#undef INVALID_INDEX
#endif

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/simplified_token.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "cypher_transformer.hpp"
#include "gql_binder.hpp"
#include "gql_catalog.hpp"
#include "gql_early_aggregate.hpp"
#include "gql_csr.hpp"
#include "gql_import.hpp"
#include "gql_lowerer.hpp"
#include "gql_mutation.hpp"
#include "gql_sql_utils.hpp"
#include "gql_stages.hpp"
#include "gql_storage.hpp"
#include "gql_transformer.hpp"

#include <cctype>
#include <initializer_list>

namespace duckdb {

using antlr4::BaseErrorListener;
using antlr4::Recognizer;
using antlr4::Token;

static idx_t SkipGqlTrivia(const string &query, idx_t offset = 0) {
	while (offset < query.size()) {
		if (std::isspace(static_cast<unsigned char>(query[offset]))) {
			offset++;
			continue;
		}
		if (offset + 1 < query.size() && ((query[offset] == '-' && query[offset + 1] == '-') ||
		                                  (query[offset] == '/' && query[offset + 1] == '/'))) {
			offset += 2;
			while (offset < query.size() && query[offset] != '\n') {
				offset++;
			}
			continue;
		}
		if (offset + 1 < query.size() && query[offset] == '/' && query[offset + 1] == '*') {
			auto end = query.find("*/", offset + 2);
			if (end == string::npos) {
				return query.size();
			}
			offset = end + 2;
			continue;
		}
		break;
	}
	return offset;
}

static bool ConsumeGqlKeyword(const string &query, idx_t &offset, const string &keyword) {
	offset = SkipGqlTrivia(query, offset);
	if (offset + keyword.size() > query.size() ||
	    !StringUtil::CIEquals(query.substr(offset, keyword.size()), keyword)) {
		return false;
	}
	auto end = offset + keyword.size();
	if (end < query.size() && (std::isalnum(static_cast<unsigned char>(query[end])) || query[end] == '_')) {
		return false;
	}
	offset = end;
	return true;
}

static bool StartsWithGqlKeywords(const string &query, std::initializer_list<const char *> keywords,
                                  idx_t *end_offset = nullptr) {
	idx_t offset = 0;
	for (const auto keyword : keywords) {
		if (!ConsumeGqlKeyword(query, offset, keyword)) {
			return false;
		}
	}
	if (end_offset) {
		*end_offset = offset;
	}
	return true;
}

static bool StartsWithGqlKeywordsAndCharacter(const string &query, std::initializer_list<const char *> keywords,
                                              char character) {
	idx_t offset;
	if (!StartsWithGqlKeywords(query, keywords, &offset)) {
		return false;
	}
	offset = SkipGqlTrivia(query, offset);
	return offset < query.size() && query[offset] == character;
}

static vector<string> SplitGqlOverrideQueries(const string &query) {
	vector<string> queries;
	auto tokens = Parser::Tokenize(query);
	idx_t last_split = 0;
	for (const auto &token : tokens) {
		if (token.type != SimplifiedTokenType::SIMPLIFIED_TOKEN_OPERATOR || query[token.start] != ';') {
			continue;
		}
		auto segment = query.substr(last_split, token.start - last_split);
		StringUtil::Trim(segment);
		if (!segment.empty()) {
			segment.push_back(';');
			queries.push_back(std::move(segment));
		}
		last_split = token.start + 1;
	}
	auto final_segment = query.substr(last_split);
	StringUtil::Trim(final_segment);
	if (!final_segment.empty()) {
		queries.push_back(std::move(final_segment));
	}
	return queries;
}

static bool StartsWithMergePattern(const string &query) {
	idx_t offset;
	if (!StartsWithGqlKeywords(query, {"MERGE"}, &offset)) {
		return false;
	}
	offset = SkipGqlTrivia(query, offset);
	return offset < query.size() && query[offset] == '(';
}

static bool FindAlgorithmCall(const string &query, idx_t &algorithm_offset) {
	idx_t offset;
	if (!StartsWithGqlKeywords(query, {"CALL"}, &offset)) {
		return false;
	}
	offset = SkipGqlTrivia(query, offset);
	if (offset + 5 > query.size() || !StringUtil::CIEquals(query.substr(offset, 5), "algo.")) {
		return false;
	}
	algorithm_offset = offset;
	return true;
}

static bool StartsWithAlgorithmCall(const string &query) {
	idx_t algorithm_offset;
	return FindAlgorithmCall(query, algorithm_offset);
}

static bool ContainsUnquotedKeyword(const string &query, const string &keyword) {
	char quote = '\0';
	bool line_comment = false;
	bool block_comment = false;
	for (idx_t offset = 0; offset < query.size(); offset++) {
		auto character = query[offset];
		auto next = offset + 1 < query.size() ? query[offset + 1] : '\0';
		if (line_comment) {
			line_comment = character != '\n';
			continue;
		}
		if (block_comment) {
			if (character == '*' && next == '/') {
				block_comment = false;
				offset++;
			}
			continue;
		}
		if (quote) {
			if (character != quote) {
				continue;
			}
			if (next == quote) {
				offset++;
				continue;
			}
			quote = '\0';
			continue;
		}
		if (character == '-' && next == '-') {
			line_comment = true;
			offset++;
			continue;
		}
		if (character == '/' && next == '*') {
			block_comment = true;
			offset++;
			continue;
		}
		if (character == '\'' || character == '"' || character == '`') {
			quote = character;
			continue;
		}
		if (!(std::isalpha(static_cast<unsigned char>(character)) || character == '_')) {
			continue;
		}
		auto start = offset++;
		while (offset < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			offset++;
		}
		if (StringUtil::CIEquals(query.substr(start, offset - start), keyword)) {
			return true;
		}
		offset--;
	}
	return false;
}

unique_ptr<ParserExtensionParseData> GqlParseData::Copy() const {
	return make_uniq_base<ParserExtensionParseData, GqlParseData>(*this);
}

string GqlParseData::ToString() const {
	return query;
}

class GqlErrorListener final : public BaseErrorListener {
public:
	explicit GqlErrorListener(const string &query_p) : query(query_p) {
	}

	void syntaxError(Recognizer *recognizer, Token *offending_symbol, size_t line, size_t character_in_line,
	                 const string &message, std::exception_ptr exception) override {
		if (!error.empty()) {
			return;
		}
		error =
		    "GQL parser error at line " + to_string(line) + ", column " + to_string(character_in_line) + ": " + message;
		if (offending_symbol && offending_symbol->getStartIndex() <= query.size()) {
			location = offending_symbol->getStartIndex();
			return;
		}
		location = 0;
		for (idx_t current_line = 1; current_line < line && location < query.size(); current_line++) {
			auto newline = query.find('\n', location);
			if (newline == string::npos) {
				location = query.size();
				break;
			}
			location = newline + 1;
		}
		location = MinValue<idx_t>(query.size(), location + character_in_line);
	}

	const string &query;
	string error;
	idx_t location = 0;
};

// CREATE SCHEMA and DROP SCHEMA are also SQL commands. A GQL schema name is an
// absolute directory path, so it always starts with a solidus.
static bool StartsWithGqlSchemaCommand(const string &query) {
	for (auto verb : {"CREATE", "DROP"}) {
		idx_t offset;
		if (!StartsWithGqlKeywords(query, {verb, "SCHEMA"}, &offset)) {
			continue;
		}
		idx_t conditional_offset = offset;
		if (string(verb) == "CREATE" ? ConsumeGqlKeyword(query, conditional_offset, "IF") &&
		                                   ConsumeGqlKeyword(query, conditional_offset, "NOT") &&
		                                   ConsumeGqlKeyword(query, conditional_offset, "EXISTS")
		                             : ConsumeGqlKeyword(query, conditional_offset, "IF") &&
		                                   ConsumeGqlKeyword(query, conditional_offset, "EXISTS")) {
			offset = conditional_offset;
		}
		offset = SkipGqlTrivia(query, offset);
		return offset < query.size() && query[offset] == '/';
	}
	return false;
}

// A GQL SELECT reads FROM a graph's MATCH. SQL is tried first for any other SELECT.
static bool StartsWithCypherPrefix(const string &query, string &inner_query) {
	idx_t offset = 0;
	if (!StartsWithGqlKeywords(query, {"CYPHER"}, &offset)) {
		return false;
	}
	offset = SkipGqlTrivia(query, offset);
	if (offset >= query.size()) {
		return false;
	}
	inner_query = query.substr(offset);
	return true;
}

static bool IsCypherDialect(const ParserOptions &options) {
	if (!options.context) {
		return false;
	}
	Value setting;
	if (!options.context->TryGetCurrentSetting(Identifier("query_dialect"), setting) || setting.IsNull()) {
		return false;
	}
	return StringUtil::CIEquals(setting.GetValue<string>(), "cypher");
}

static bool StartsWithCypherCommand(const string &query) {
	return StartsWithGqlKeywords(query, {"MATCH"}) || StartsWithGqlKeywords(query, {"OPTIONAL", "MATCH"}) ||
	       StartsWithGqlKeywords(query, {"UNWIND"}) || StartsWithGqlKeywords(query, {"RETURN"}) ||
	       StartsWithGqlKeywords(query, {"WITH"}) || StartsWithGqlKeywordsAndCharacter(query, {"CREATE"}, '(') ||
	       StartsWithMergePattern(query);
}

static bool StartsWithGqlSelect(const string &query) {
	return StartsWithGqlKeywords(query, {"SELECT"}) && ContainsUnquotedKeyword(query, "MATCH");
}

static bool StartsWithGqlCommand(const string &query) {
	return StartsWithGqlKeywords(query, {"CREATE", "GRAPH"}) || StartsWithGqlSchemaCommand(query) ||
	       StartsWithGqlKeywords(query, {"CREATE", "OR", "REPLACE", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"CREATE", "OR", "REPLACE", "PROPERTY", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"SESSION", "SET"}) || StartsWithGqlKeywords(query, {"SESSION", "CLOSE"}) ||
	       StartsWithGqlKeywords(query, {"SESSION", "RESET"}) || StartsWithGqlKeywords(query, {"AT"}) ||
	       // SQL's USE names only a database; a GQL USE clause precedes the statement it focuses.
	       (StartsWithGqlKeywords(query, {"USE"}) &&
	        (ContainsUnquotedKeyword(query, "MATCH") || ContainsUnquotedKeyword(query, "INSERT"))) ||
	       StartsWithGqlSelect(query) ||
	       // Linear queries need not begin with MATCH; none of these words begins a SQL statement.
	       StartsWithGqlKeywords(query, {"RETURN"}) || StartsWithGqlKeywords(query, {"FOR"}) ||
	       StartsWithGqlKeywords(query, {"LET"}) || StartsWithGqlKeywords(query, {"VALUE"}) ||
	       // An inline procedure call; SQL CALL always names a function.
	       StartsWithGqlKeywordsAndCharacter(query, {"CALL"}, '{') ||
	       StartsWithGqlKeywordsAndCharacter(query, {"CALL"}, '(') ||
	       StartsWithGqlKeywords(query, {"OPTIONAL", "CALL"}) ||
	       // A nested query specification; no SQL statement begins with a brace.
	       (SkipGqlTrivia(query) < query.size() && query[SkipGqlTrivia(query)] == '{') ||
	       StartsWithGqlKeywords(query, {"CREATE", "PROPERTY", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"DROP", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"DROP", "PROPERTY", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"SESSION", "SET", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"SESSION", "SET", "PROPERTY", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"SESSION", "RESET", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"SESSION", "RESET", "PROPERTY", "GRAPH"}) ||
	       StartsWithGqlKeywords(query, {"COPY", "GRAPH"}) || StartsWithGqlKeywords(query, {"ANALYZE", "GRAPH"}) ||
	       StartsWithMergePattern(query) || StartsWithGqlKeywords(query, {"MATCH"}) ||
	       StartsWithGqlKeywords(query, {"OPTIONAL", "MATCH"}) ||
	       StartsWithGqlKeywordsAndCharacter(query, {"INSERT"}, '(') || StartsWithAlgorithmCall(query);
}

static bool RewriteAlgorithmCall(const string &query, string &rewritten) {
	idx_t offset;
	if (!FindAlgorithmCall(query, offset) || ContainsUnquotedKeyword(query, "YIELD")) {
		return false;
	}
	rewritten = query;
	rewritten.insert(offset, "system.");
	return true;
}

static string StripTerminator(const string &query) {
	auto trimmed = query;
	StringUtil::Trim(trimmed);
	if (!trimmed.empty() && trimmed.back() == ';') {
		trimmed.pop_back();
		StringUtil::Trim(trimmed);
	}
	return trimmed;
}

// The imported ISO grammar intentionally has no Cypher-style += token. Accept
// this project-owned compatibility form without forking the generated parser:
// blank only the '+' in an unquoted += pair, preserving every source offset.
// The transformer inspects the original query to distinguish merge from
// replacement semantics.
static string RewritePropertyMapMergeSyntax(const string &query) {
	auto result = query;
	char quote = '\0';
	bool line_comment = false;
	bool block_comment = false;
	for (idx_t index = 0; index < result.size(); index++) {
		auto character = result[index];
		auto next = index + 1 < result.size() ? result[index + 1] : '\0';
		if (line_comment) {
			line_comment = character != '\n';
			continue;
		}
		if (block_comment) {
			if (character == '*' && next == '/') {
				block_comment = false;
				index++;
			}
			continue;
		}
		if (quote) {
			if (character != quote) {
				continue;
			}
			if (next == quote) {
				index++;
				continue;
			}
			quote = '\0';
			continue;
		}
		if (character == '-' && next == '-') {
			line_comment = true;
			index++;
			continue;
		}
		if (character == '/' && next == '*') {
			block_comment = true;
			index++;
			continue;
		}
		if (character == '\'' || character == '"' || character == '`') {
			quote = character;
			continue;
		}
		if (character == '+' && next == '=') {
			auto map_offset = index + 2;
			while (map_offset < result.size()) {
				if (std::isspace(static_cast<unsigned char>(result[map_offset]))) {
					map_offset++;
					continue;
				}
				if (map_offset + 1 < result.size() && result[map_offset] == '-' && result[map_offset + 1] == '-') {
					map_offset += 2;
					while (map_offset < result.size() && result[map_offset] != '\n') {
						map_offset++;
					}
					continue;
				}
				if (map_offset + 1 < result.size() && result[map_offset] == '/' && result[map_offset + 1] == '*') {
					auto end = result.find("*/", map_offset + 2);
					if (end == string::npos) {
						break;
					}
					map_offset = end + 2;
					continue;
				}
				break;
			}
			if (map_offset < result.size() &&
			    (result[map_offset] == '{' || result[map_offset] == '`' || result[map_offset] == '"' ||
			     std::isalpha(static_cast<unsigned char>(result[map_offset])) || result[map_offset] == '_')) {
				result[index] = ' ';
				index++;
			}
		}
	}
	return result;
}

// DuckDB-style named arguments are part of the public algo CALL surface, but
// the imported ISO grammar only accepts positional procedure arguments. Blank
// `name :=` outside quotes/comments while preserving byte offsets; the
// transformer recovers the name from the original query using the value's
// unchanged source position.
static string RewriteCallNamedArgumentSyntax(const string &query) {
	if (!StartsWithAlgorithmCall(query) || !ContainsUnquotedKeyword(query, "YIELD")) {
		return query;
	}
	auto result = query;
	char quote = '\0';
	bool line_comment = false;
	bool block_comment = false;
	for (idx_t index = 0; index + 1 < result.size(); index++) {
		auto character = result[index];
		auto next = result[index + 1];
		if (line_comment) {
			line_comment = character != '\n';
			continue;
		}
		if (block_comment) {
			if (character == '*' && next == '/') {
				block_comment = false;
				index++;
			}
			continue;
		}
		if (quote) {
			if (character != quote) {
				continue;
			}
			if (next == quote) {
				index++;
				continue;
			}
			quote = '\0';
			continue;
		}
		if (character == '-' && next == '-') {
			line_comment = true;
			index++;
			continue;
		}
		if (character == '/' && next == '*') {
			block_comment = true;
			index++;
			continue;
		}
		if (character == '\'' || character == '"' || character == '`') {
			quote = character;
			continue;
		}
		if (character != ':' || next != '=') {
			continue;
		}
		auto name_end = index;
		while (name_end > 0 && std::isspace(static_cast<unsigned char>(result[name_end - 1]))) {
			name_end--;
		}
		auto name_start = name_end;
		while (name_start > 0 &&
		       (std::isalnum(static_cast<unsigned char>(result[name_start - 1])) || result[name_start - 1] == '_')) {
			name_start--;
		}
		if (name_start == name_end ||
		    !(std::isalpha(static_cast<unsigned char>(result[name_start])) || result[name_start] == '_')) {
			continue;
		}
		std::fill(result.begin() + name_start, result.begin() + index + 2, ' ');
		index++;
	}
	return result;
}

// The ISO SET grammar accepts only an inline property-map constructor. LET is
// the runtime value-producing seam used by the compiler, so accept a single
// LET variable on the right hand side as a compatibility form. Replace only
// that identifier with an empty map in the parser input; the transformer reads
// the original identifier and the binder expands its record fields into the
// ordinary typed mutation program. The rewritten query retains its byte count.
static string RewritePropertyMapExpressionSyntax(const string &query) {
	auto result = query;
	auto skip_trivia = [&](idx_t offset) -> idx_t {
		while (offset < query.size()) {
			if (std::isspace(static_cast<unsigned char>(query[offset]))) {
				offset++;
				continue;
			}
			if (offset + 1 < query.size() && query[offset] == '-' && query[offset + 1] == '-') {
				offset += 2;
				while (offset < query.size() && query[offset] != '\n') {
					offset++;
				}
				continue;
			}
			if (offset + 1 < query.size() && query[offset] == '/' && query[offset + 1] == '*') {
				auto end = query.find("*/", offset + 2);
				if (end == string::npos) {
					return query.size();
				}
				offset = end + 2;
				continue;
			}
			break;
		}
		return offset;
	};
	auto read_identifier = [&](idx_t offset, idx_t &end) {
		if (offset >= query.size()) {
			return false;
		}
		if (query[offset] == '`' || query[offset] == '"') {
			auto quote = query[offset++];
			while (offset < query.size()) {
				if (query[offset] != quote) {
					offset++;
					continue;
				}
				if (offset + 1 < query.size() && query[offset + 1] == quote) {
					offset += 2;
					continue;
				}
				end = offset + 1;
				return true;
			}
			return false;
		}
		if (!(std::isalpha(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			return false;
		}
		offset++;
		while (offset < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			offset++;
		}
		end = offset;
		return true;
	};
	auto item_end = [&](idx_t offset) -> idx_t {
		idx_t parentheses = 0;
		idx_t brackets = 0;
		idx_t braces = 0;
		char quote = '\0';
		bool line_comment = false;
		bool block_comment = false;
		for (; offset < query.size(); offset++) {
			auto character = query[offset];
			auto next = offset + 1 < query.size() ? query[offset + 1] : '\0';
			if (line_comment) {
				line_comment = character != '\n';
				continue;
			}
			if (block_comment) {
				if (character == '*' && next == '/') {
					block_comment = false;
					offset++;
				}
				continue;
			}
			if (quote) {
				if (character == quote) {
					if (next == quote) {
						offset++;
					} else {
						quote = '\0';
					}
				}
				continue;
			}
			if (character == '-' && next == '-') {
				line_comment = true;
				offset++;
				continue;
			}
			if (character == '/' && next == '*') {
				block_comment = true;
				offset++;
				continue;
			}
			if (character == '\'' || character == '"' || character == '`') {
				quote = character;
				continue;
			}
			switch (character) {
			case '(':
				parentheses++;
				break;
			case ')':
				if (parentheses > 0) {
					parentheses--;
				}
				break;
			case '[':
				brackets++;
				break;
			case ']':
				if (brackets > 0) {
					brackets--;
				}
				break;
			case '{':
				braces++;
				break;
			case '}':
				if (braces > 0) {
					braces--;
				}
				break;
			case ',':
				if (parentheses == 0 && brackets == 0 && braces == 0) {
					return offset;
				}
				break;
			default:
				break;
			}
		}
		return query.size();
	};

	idx_t set_offset = DConstants::INVALID_INDEX;
	char quote = '\0';
	bool line_comment = false;
	bool block_comment = false;
	for (idx_t index = 0; index < query.size(); index++) {
		auto character = query[index];
		auto next = index + 1 < query.size() ? query[index + 1] : '\0';
		if (line_comment) {
			line_comment = character != '\n';
			continue;
		}
		if (block_comment) {
			if (character == '*' && next == '/') {
				block_comment = false;
				index++;
			}
			continue;
		}
		if (quote) {
			if (character == quote) {
				if (next == quote) {
					index++;
				} else {
					quote = '\0';
				}
			}
			continue;
		}
		if (character == '-' && next == '-') {
			line_comment = true;
			index++;
			continue;
		}
		if (character == '/' && next == '*') {
			block_comment = true;
			index++;
			continue;
		}
		if (character == '\'' || character == '"' || character == '`') {
			quote = character;
			continue;
		}
		if (!(std::isalpha(static_cast<unsigned char>(character)) || character == '_')) {
			continue;
		}
		auto word_start = index;
		while (index + 1 < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[index + 1])) || query[index + 1] == '_')) {
			index++;
		}
		if (StringUtil::CIEquals(query.substr(word_start, index - word_start + 1), "SET")) {
			set_offset = index + 1;
			break;
		}
	}
	if (set_offset == DConstants::INVALID_INDEX) {
		return result;
	}

	for (auto item = set_offset; item < query.size();) {
		auto end = item_end(item);
		auto cursor = skip_trivia(item);
		idx_t target_end;
		if (!read_identifier(cursor, target_end)) {
			break;
		}
		cursor = skip_trivia(target_end);
		if (cursor >= end || query[cursor] != '=') {
			item = end < query.size() ? end + 1 : end;
			continue;
		}
		auto rhs_start = skip_trivia(cursor + 1);
		idx_t rhs_end;
		if (rhs_start >= end || query[rhs_start] == '{' || !read_identifier(rhs_start, rhs_end) ||
		    skip_trivia(rhs_end) < end) {
			item = end < query.size() ? end + 1 : end;
			continue;
		}
		auto rewrite_start = rhs_start;
		if (rhs_end - rhs_start < 2) {
			if (rhs_start == cursor + 1 || !std::isspace(static_cast<unsigned char>(query[rhs_start - 1]))) {
				item = end < query.size() ? end + 1 : end;
				continue;
			}
			rewrite_start--;
		}
		for (idx_t offset = rewrite_start; offset < rhs_end; offset++) {
			result[offset] = ' ';
		}
		result[rewrite_start] = '{';
		result[rewrite_start + 1] = '}';
		item = end < query.size() ? end + 1 : end;
	}
	return result;
}

// Compact Cypher-style label chains are a project-owned compatibility form.
// The ISO grammar accepts one label per SET/REMOVE item, so blank the second
// and later suffixes before parsing. The transformer reads those suffixes from
// the untouched original query and emits one typed mutation per label. Keeping
// the rewritten string byte-for-byte the same size preserves source ranges.
// Rewrites [n IN NODES(p) | n.property] to (ELEMENTS(p)).property, which the grammar
// parses. Only this form is understood; other list comprehensions stay syntax errors.
static string RewritePathNodeListSyntax(const string &query) {
	static const std::regex comprehension(
	    R"(\[\s*([A-Za-z_][A-Za-z0-9_]*)\s+[iI][nN]\s+[nN][oO][dD][eE][sS]\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)\s*\|\s*\1\s*\.\s*([A-Za-z_][A-Za-z0-9_]*)\s*\])");
	string result;
	idx_t start = 0;
	// Text between single quotes is a string literal, and stays as written.
	while (start < query.size()) {
		auto quote = query.find('\'', start);
		auto code = query.substr(start, quote == string::npos ? string::npos : quote - start);
		result += std::regex_replace(code, comprehension, "(ELEMENTS($2)).$3");
		if (quote == string::npos) {
			break;
		}
		auto end = quote + 1;
		while (end < query.size()) {
			if (query[end] == '\'') {
				if (end + 1 < query.size() && query[end + 1] == '\'') {
					end += 2;
					continue;
				}
				break;
			}
			end++;
		}
		end = MinValue<idx_t>(end, query.size() - 1);
		result += query.substr(quote, end - quote + 1);
		start = end + 1;
	}
	return result;
}

static string RewriteChainedLabelSyntax(const string &query) {
	auto result = query;
	auto skip_trivia = [&](idx_t offset) -> idx_t {
		while (offset < query.size()) {
			if (std::isspace(static_cast<unsigned char>(query[offset]))) {
				offset++;
				continue;
			}
			if (offset + 1 < query.size() && query[offset] == '-' && query[offset + 1] == '-') {
				offset += 2;
				while (offset < query.size() && query[offset] != '\n') {
					offset++;
				}
				continue;
			}
			if (offset + 1 < query.size() && query[offset] == '/' && query[offset + 1] == '*') {
				auto end = query.find("*/", offset + 2);
				if (end == string::npos) {
					return query.size();
				}
				offset = end + 2;
				continue;
			}
			break;
		}
		return offset;
	};
	auto read_identifier = [&](idx_t offset, idx_t &end) {
		if (offset >= query.size()) {
			return false;
		}
		if (query[offset] == '`' || query[offset] == '"') {
			auto quote = query[offset++];
			while (offset < query.size()) {
				if (query[offset] != quote) {
					offset++;
					continue;
				}
				if (offset + 1 < query.size() && query[offset + 1] == quote) {
					offset += 2;
					continue;
				}
				end = offset + 1;
				return true;
			}
			return false;
		}
		if (!(std::isalpha(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			return false;
		}
		offset++;
		while (offset < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			offset++;
		}
		end = offset;
		return true;
	};
	auto next_item = [&](idx_t offset) -> idx_t {
		idx_t parentheses = 0;
		idx_t brackets = 0;
		idx_t braces = 0;
		char quote = '\0';
		bool line_comment = false;
		bool block_comment = false;
		for (; offset < query.size(); offset++) {
			auto character = query[offset];
			auto next = offset + 1 < query.size() ? query[offset + 1] : '\0';
			if (line_comment) {
				line_comment = character != '\n';
				continue;
			}
			if (block_comment) {
				if (character == '*' && next == '/') {
					block_comment = false;
					offset++;
				}
				continue;
			}
			if (quote) {
				if (character == quote) {
					if (next == quote) {
						offset++;
					} else {
						quote = '\0';
					}
				}
				continue;
			}
			if (character == '-' && next == '-') {
				line_comment = true;
				offset++;
				continue;
			}
			if (character == '/' && next == '*') {
				block_comment = true;
				offset++;
				continue;
			}
			if (character == '\'' || character == '"' || character == '`') {
				quote = character;
				continue;
			}
			switch (character) {
			case '(':
				parentheses++;
				break;
			case ')':
				if (parentheses > 0) {
					parentheses--;
				}
				break;
			case '[':
				brackets++;
				break;
			case ']':
				if (brackets > 0) {
					brackets--;
				}
				break;
			case '{':
				braces++;
				break;
			case '}':
				if (braces > 0) {
					braces--;
				}
				break;
			case ',':
				if (parentheses == 0 && brackets == 0 && braces == 0) {
					return offset + 1;
				}
				break;
			default:
				break;
			}
		}
		return query.size();
	};

	idx_t mutation_offset = DConstants::INVALID_INDEX;
	char quote = '\0';
	bool line_comment = false;
	bool block_comment = false;
	for (idx_t index = 0; index < query.size(); index++) {
		auto character = query[index];
		auto next = index + 1 < query.size() ? query[index + 1] : '\0';
		if (line_comment) {
			line_comment = character != '\n';
			continue;
		}
		if (block_comment) {
			if (character == '*' && next == '/') {
				block_comment = false;
				index++;
			}
			continue;
		}
		if (quote) {
			if (character == quote) {
				if (next == quote) {
					index++;
				} else {
					quote = '\0';
				}
			}
			continue;
		}
		if (character == '-' && next == '-') {
			line_comment = true;
			index++;
			continue;
		}
		if (character == '/' && next == '*') {
			block_comment = true;
			index++;
			continue;
		}
		if (character == '\'' || character == '"' || character == '`') {
			quote = character;
			continue;
		}
		if (!(std::isalpha(static_cast<unsigned char>(character)) || character == '_')) {
			continue;
		}
		auto word_start = index;
		while (index + 1 < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[index + 1])) || query[index + 1] == '_')) {
			index++;
		}
		auto word = query.substr(word_start, index - word_start + 1);
		if (StringUtil::CIEquals(word, "SET") || StringUtil::CIEquals(word, "REMOVE")) {
			mutation_offset = index + 1;
			break;
		}
	}
	if (mutation_offset == DConstants::INVALID_INDEX) {
		return result;
	}

	for (auto item = mutation_offset; item < query.size();) {
		auto cursor = skip_trivia(item);
		idx_t identifier_end;
		if (!read_identifier(cursor, identifier_end)) {
			break;
		}
		cursor = skip_trivia(identifier_end);
		if (cursor >= query.size() || query[cursor] != ':') {
			item = next_item(cursor);
			continue;
		}
		cursor = skip_trivia(cursor + 1);
		if (!read_identifier(cursor, identifier_end)) {
			item = next_item(cursor);
			continue;
		}
		cursor = identifier_end;
		while (true) {
			auto colon = skip_trivia(cursor);
			if (colon >= query.size() || query[colon] != ':') {
				break;
			}
			auto label_start = skip_trivia(colon + 1);
			idx_t label_end;
			if (!read_identifier(label_start, label_end)) {
				break;
			}
			for (idx_t index = colon; index < label_end; index++) {
				if (result[index] != '\n' && result[index] != '\r') {
					result[index] = ' ';
				}
			}
			cursor = label_end;
		}
		item = next_item(cursor);
	}
	return result;
}

static idx_t FindReferencedGraphClause(const string &query) {
	idx_t brace_depth = 0;
	idx_t parenthesis_depth = 0;
	char quote = '\0';
	for (idx_t index = 0; index < query.size(); index++) {
		auto character = query[index];
		if (quote) {
			if (character == quote) {
				if (index + 1 < query.size() && query[index + 1] == quote) {
					index++;
				} else {
					quote = '\0';
				}
			}
			continue;
		}
		if (character == '-' && index + 1 < query.size() && query[index + 1] == '-') {
			auto newline = query.find('\n', index + 2);
			if (newline == string::npos) {
				return DConstants::INVALID_INDEX;
			}
			index = newline;
			continue;
		}
		if (character == '/' && index + 1 < query.size() && query[index + 1] == '*') {
			auto end = query.find("*/", index + 2);
			if (end == string::npos) {
				return DConstants::INVALID_INDEX;
			}
			index = end + 1;
			continue;
		}
		if (character == '\'' || character == '"' || character == '`') {
			quote = character;
			continue;
		}
		if (character == '{') {
			brace_depth++;
			continue;
		}
		if (character == '}') {
			if (brace_depth > 0) {
				brace_depth--;
			}
			continue;
		}
		if (character == '(') {
			parenthesis_depth++;
			continue;
		}
		if (character == ')') {
			if (parenthesis_depth > 0) {
				parenthesis_depth--;
			}
			continue;
		}
		if (brace_depth != 0 || parenthesis_depth != 0 ||
		    !(std::isalpha(static_cast<unsigned char>(character)) || character == '_')) {
			continue;
		}
		auto word_start = index;
		while (index + 1 < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[index + 1])) || query[index + 1] == '_')) {
			index++;
		}
		if (!StringUtil::CIEquals(query.substr(word_start, index - word_start + 1), "FROM")) {
			continue;
		}
		auto cursor = SkipGqlTrivia(query, index + 1);
		if (cursor + 6 <= query.size() && StringUtil::CIEquals(query.substr(cursor, 6), "TABLES") &&
		    (cursor + 6 == query.size() ||
		     !(std::isalnum(static_cast<unsigned char>(query[cursor + 6])) || query[cursor + 6] == '_'))) {
			return word_start;
		}
	}
	return DConstants::INVALID_INDEX;
}

class ReferencedGraphParser {
public:
	ReferencedGraphParser(const string &query_p, idx_t offset_p) : query(query_p), offset(offset_p) {
	}

	GqlReferencedGraphDefinition Parse() {
		GqlReferencedGraphDefinition result;
		result.present = true;
		ExpectKeyword("FROM");
		ExpectKeyword("TABLES");
		ExpectCharacter('(');
		bool has_vertex = false;
		bool has_edge = false;
		while (true) {
			GqlPatternElementType kind;
			if (ConsumeKeyword("VERTEX")) {
				kind = GqlPatternElementType::VERTEX;
				has_vertex = true;
			} else if (ConsumeKeyword("EDGE")) {
				kind = GqlPatternElementType::EDGE;
				has_edge = true;
			} else {
				Error("expected VERTEX or EDGE table mapping");
			}
			result.elements.push_back(ParseElement(kind));
			if (ConsumeCharacter(')')) {
				break;
			}
			ExpectCharacter(',');
		}
		if (!has_vertex || !has_edge) {
			Error("FROM TABLES requires at least one VERTEX and one EDGE table mapping");
		}
		if (ConsumeKeyword("OPTIONS")) {
			ExpectCharacter('(');
			bool first = true;
			while (!ConsumeCharacter(')')) {
				if (!first) {
					ExpectCharacter(',');
				}
				first = false;
				if (ConsumeKeyword("SNAPSHOT_POLICY")) {
					result.snapshot_policy = StringUtil::Upper(ParseString());
					if (result.snapshot_policy != "LIVE" && result.snapshot_policy != "PINNED") {
						Error("SNAPSHOT_POLICY must be 'LIVE' or 'PINNED'");
					}
				} else if (ConsumeKeyword("ACCESS_MODE")) {
					result.access_mode = StringUtil::Upper(ParseString());
					if (result.access_mode != "READ_ONLY" && result.access_mode != "READ_WRITE") {
						Error("ACCESS_MODE must be 'READ_ONLY' or 'READ_WRITE'");
					}
				} else if (ConsumeKeyword("VALIDATE")) {
					result.validate = ParseBoolean();
				} else {
					Error("expected SNAPSHOT_POLICY, ACCESS_MODE, or VALIDATE option");
				}
			}
		}
		if (!AtEnd()) {
			Error("unexpected trailing input");
		}
		return result;
	}

private:
	GqlGraphElementTableMapping ParseElement(GqlPatternElementType expected_kind) {
		GqlGraphElementTableMapping result;
		result.kind = expected_kind;
		ExpectKeyword("TABLE");
		result.qualified_table = ParseQualifiedName();
		ExpectKeyword("MAP");
		ExpectKeyword("TO");
		ExpectKeyword(expected_kind == GqlPatternElementType::VERTEX ? "NODE" : "EDGE");
		ExpectKeyword("TYPE");
		result.schema_type = ParseIdentifier();
		if (expected_kind == GqlPatternElementType::VERTEX || ConsumeKeyword("KEY")) {
			if (expected_kind == GqlPatternElementType::VERTEX) {
				ExpectKeyword("KEY");
			}
			ExpectCharacter('(');
			result.key_column = ParseIdentifier();
			ExpectCharacter(')');
		}
		if (expected_kind == GqlPatternElementType::EDGE) {
			ExpectKeyword("SOURCE");
			ExpectCharacter('(');
			result.source_column = ParseIdentifier();
			ExpectCharacter(')');
			ExpectKeyword("REFERENCES");
			ExpectKeyword("NODE");
			ExpectKeyword("TYPE");
			result.source_schema_type = ParseIdentifier();
			ExpectKeyword("DESTINATION");
			ExpectCharacter('(');
			result.target_column = ParseIdentifier();
			ExpectCharacter(')');
			ExpectKeyword("REFERENCES");
			ExpectKeyword("NODE");
			ExpectKeyword("TYPE");
			result.target_schema_type = ParseIdentifier();
		}
		if (ConsumeKeyword("PROPERTIES")) {
			ExpectCharacter('(');
			if (!ConsumeCharacter(')')) {
				while (true) {
					GqlGraphPropertyColumnMapping property;
					property.source_column = ParseIdentifier();
					ExpectKeyword("AS");
					property.property_name = ParseIdentifier();
					result.properties.push_back(std::move(property));
					if (ConsumeCharacter(')')) {
						break;
					}
					ExpectCharacter(',');
				}
			}
		}
		return result;
	}

	void SkipWhitespace() {
		offset = SkipGqlTrivia(query, offset);
	}

	bool AtEnd() {
		SkipWhitespace();
		return offset == query.size();
	}

	[[noreturn]] void Error(const string &message) const {
		throw ParserException("CREATE GRAPH FROM TABLES parser error at byte %llu: %s",
		                      static_cast<unsigned long long>(offset), message);
	}

	bool ConsumeKeyword(const string &keyword) {
		SkipWhitespace();
		if (offset + keyword.size() > query.size() ||
		    !StringUtil::CIEquals(query.substr(offset, keyword.size()), keyword)) {
			return false;
		}
		auto end = offset + keyword.size();
		if (end < query.size() && (std::isalnum(static_cast<unsigned char>(query[end])) || query[end] == '_')) {
			return false;
		}
		offset = end;
		return true;
	}

	void ExpectKeyword(const string &keyword) {
		if (!ConsumeKeyword(keyword)) {
			Error("expected " + keyword);
		}
	}

	bool ConsumeCharacter(char character) {
		SkipWhitespace();
		if (offset >= query.size() || query[offset] != character) {
			return false;
		}
		offset++;
		return true;
	}

	void ExpectCharacter(char character) {
		if (!ConsumeCharacter(character)) {
			Error("expected '" + string(1, character) + "'");
		}
	}

	GqlIdentifier ParseIdentifier() {
		SkipWhitespace();
		auto start = offset;
		if (offset >= query.size() ||
		    !(std::isalpha(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			Error("expected a regular identifier");
		}
		offset++;
		while (offset < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			offset++;
		}
		GqlIdentifier result;
		result.value = StringUtil::Lower(query.substr(start, offset - start));
		result.source.start_offset = start;
		result.source.end_offset = offset;
		return result;
	}

	string ParseQualifiedName() {
		string result;
		for (idx_t part = 0; part < 3; part++) {
			if (part > 0) {
				ExpectCharacter('.');
				result += ".";
			}
			result += ParseIdentifier().value;
		}
		return result;
	}

	string ParseString() {
		SkipWhitespace();
		if (offset >= query.size() || query[offset] != '\'') {
			Error("expected a single-quoted string");
		}
		offset++;
		string result;
		while (offset < query.size()) {
			auto character = query[offset++];
			if (character != '\'') {
				result += character;
				continue;
			}
			if (offset < query.size() && query[offset] == '\'') {
				result += '\'';
				offset++;
				continue;
			}
			return result;
		}
		Error("unterminated string");
	}

	bool ParseBoolean() {
		if (ConsumeKeyword("TRUE")) {
			return true;
		}
		if (ConsumeKeyword("FALSE")) {
			return false;
		}
		Error("expected TRUE or FALSE");
	}

	const string &query;
	idx_t offset;
};

class GraphMaintenanceParser {
public:
	explicit GraphMaintenanceParser(const string &query_p) : query(query_p) {
	}

	shared_ptr<GqlStatement> Parse() {
		if (ConsumeKeyword("ANALYZE")) {
			command = "ANALYZE GRAPH";
			ExpectKeyword("GRAPH");
			auto name = ParseIdentifier();
			if (!AtEnd()) {
				Error("unexpected trailing input");
			}
			GqlSourceRange source;
			source.end_offset = query.size();
			return make_shared_ptr<GqlAnalyzeGraphStatement>(source, std::move(name));
		}
		ExpectKeyword("COPY");
		ExpectKeyword("GRAPH");
		auto graph_name = ParseIdentifier();
		ExpectKeyword("FROM");
		ExpectCharacter('(');
		ExpectKeyword("VERTICES");
		auto vertex_path = ParseString();
		ExpectCharacter(',');
		ExpectKeyword("EDGES");
		auto edge_path = ParseString();
		ExpectCharacter(')');
		ExpectKeyword("FORMAT");
		ExpectKeyword("GRAPH");
		bool validate = true;
		SkipWhitespace();
		if (!AtEnd()) {
			ExpectKeyword("OPTIONS");
			ExpectCharacter('(');
			ExpectKeyword("VALIDATE");
			validate = ParseBoolean();
			ExpectCharacter(')');
			SkipWhitespace();
		}
		if (!AtEnd()) {
			Error("unexpected trailing input");
		}
		GqlSourceRange source;
		source.end_offset = query.size();
		source.start_line = 1;
		source.end_line = 1;
		source.end_column = query.size();
		return make_shared_ptr<GqlCopyGraphStatement>(source, std::move(graph_name), std::move(vertex_path),
		                                              std::move(edge_path), validate);
	}

private:
	void SkipWhitespace() {
		offset = SkipGqlTrivia(query, offset);
	}

	bool AtEnd() {
		SkipWhitespace();
		return offset == query.size();
	}

	[[noreturn]] void Error(const string &message) const {
		throw ParserException("%s parser error at byte %llu: %s", command, static_cast<unsigned long long>(offset),
		                      message);
	}

	bool ConsumeKeyword(const string &keyword) {
		SkipWhitespace();
		if (offset + keyword.size() > query.size()) {
			return false;
		}
		auto candidate = query.substr(offset, keyword.size());
		if (!StringUtil::CIEquals(candidate, keyword)) {
			return false;
		}
		auto end = offset + keyword.size();
		if (end < query.size() && (std::isalnum(static_cast<unsigned char>(query[end])) || query[end] == '_')) {
			return false;
		}
		offset = end;
		return true;
	}

	void ExpectKeyword(const string &keyword) {
		if (!ConsumeKeyword(keyword)) {
			Error("expected " + keyword);
		}
	}

	void ExpectCharacter(char character) {
		SkipWhitespace();
		if (offset >= query.size() || query[offset] != character) {
			Error("expected '" + string(1, character) + "'");
		}
		offset++;
	}

	GqlIdentifier ParseIdentifier() {
		SkipWhitespace();
		auto start = offset;
		if (offset < query.size() && (query[offset] == '"' || query[offset] == '`')) {
			auto delimiter = query[offset++];
			GqlIdentifier result;
			while (offset < query.size()) {
				auto character = query[offset++];
				if (character != delimiter) {
					result.value += character;
				} else if (offset < query.size() && query[offset] == delimiter) {
					result.value += delimiter;
					offset++;
				} else {
					if (result.value.empty()) {
						Error("graph name cannot be empty");
					}
					result.source.start_offset = start;
					result.source.end_offset = offset;
					return result;
				}
			}
			Error("unterminated graph name");
		}
		if (offset >= query.size() ||
		    !(std::isalpha(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			Error("expected a regular graph name");
		}
		offset++;
		while (offset < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			offset++;
		}
		GqlIdentifier result;
		result.value = StringUtil::Lower(query.substr(start, offset - start));
		result.source.start_offset = start;
		result.source.end_offset = offset;
		result.source.start_line = 1;
		result.source.end_line = 1;
		result.source.start_column = start;
		result.source.end_column = offset;
		return result;
	}

	string ParseString() {
		SkipWhitespace();
		if (offset >= query.size() || query[offset] != '\'') {
			Error("expected a single-quoted file path");
		}
		offset++;
		string result;
		while (offset < query.size()) {
			auto character = query[offset++];
			if (character != '\'') {
				result += character;
				continue;
			}
			if (offset < query.size() && query[offset] == '\'') {
				result += '\'';
				offset++;
				continue;
			}
			if (result.empty()) {
				Error("file paths cannot be empty");
			}
			return result;
		}
		Error("unterminated file path");
	}

	bool ParseBoolean() {
		if (ConsumeKeyword("TRUE")) {
			return true;
		}
		if (ConsumeKeyword("FALSE")) {
			return false;
		}
		Error("expected TRUE or FALSE");
	}

	string command = "COPY GRAPH";
	const string &query;
	idx_t offset = 0;
};

class MergeParser {
public:
	explicit MergeParser(const string &query_p) : query(query_p) {
	}

	shared_ptr<GqlStatement> Parse() {
		ExpectKeyword("MERGE");
		ExpectCharacter('(');
		auto result = make_shared_ptr<GqlMergeStatement>(Range(0, query.size()));
		SkipWhitespace();
		if (PeekIdentifier()) {
			result->vertex.variable = ParseIdentifier();
		}
		SkipWhitespace();
		if (ConsumeCharacter(':')) {
			result->vertex.labels.push_back(ParseIdentifier());
			while (ConsumeCharacter('&')) {
				result->vertex.labels.push_back(ParseIdentifier());
			}
		}
		SkipWhitespace();
		if (ConsumeCharacter('{')) {
			ParseProperties(result->vertex.properties);
		}
		ExpectCharacter(')');
		SkipWhitespace();
		if (!AtEnd()) {
			Error("only a single vertex pattern is supported; ON CREATE, ON MATCH, "
			      "paths, and trailing clauses are not yet supported");
		}
		if (result->vertex.labels.empty() && result->vertex.properties.empty()) {
			Error("MERGE requires a label or at least one property");
		}
		result->vertex.source = Range(pattern_start, offset);
		return result;
	}

private:
	void SkipWhitespace() {
		offset = SkipGqlTrivia(query, offset);
	}

	bool AtEnd() {
		SkipWhitespace();
		return offset == query.size();
	}

	[[noreturn]] void Error(const string &message) const {
		throw ParserException("MERGE parser error at byte %llu: %s", static_cast<unsigned long long>(offset), message);
	}

	bool ConsumeKeyword(const string &keyword) {
		SkipWhitespace();
		if (offset + keyword.size() > query.size() ||
		    !StringUtil::CIEquals(query.substr(offset, keyword.size()), keyword)) {
			return false;
		}
		auto end = offset + keyword.size();
		if (end < query.size() && (std::isalnum(static_cast<unsigned char>(query[end])) || query[end] == '_')) {
			return false;
		}
		offset = end;
		return true;
	}

	void ExpectKeyword(const string &keyword) {
		if (!ConsumeKeyword(keyword)) {
			Error("expected " + keyword);
		}
	}

	bool ConsumeCharacter(char character) {
		SkipWhitespace();
		if (offset >= query.size() || query[offset] != character) {
			return false;
		}
		if (character == '(') {
			pattern_start = offset;
		}
		offset++;
		return true;
	}

	void ExpectCharacter(char character) {
		if (!ConsumeCharacter(character)) {
			Error("expected '" + string(1, character) + "'");
		}
	}

	bool PeekIdentifier() {
		SkipWhitespace();
		return offset < query.size() &&
		       (std::isalpha(static_cast<unsigned char>(query[offset])) || query[offset] == '_');
	}

	GqlIdentifier ParseIdentifier() {
		SkipWhitespace();
		auto start = offset;
		if (!PeekIdentifier()) {
			Error("expected a regular identifier");
		}
		offset++;
		while (offset < query.size() &&
		       (std::isalnum(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
			offset++;
		}
		GqlIdentifier result;
		result.value = StringUtil::Lower(query.substr(start, offset - start));
		result.source = Range(start, offset);
		return result;
	}

	GqlLiteral ParseLiteral() {
		SkipWhitespace();
		auto start = offset;
		GqlLiteral result;
		if (offset < query.size() && query[offset] == '\'') {
			offset++;
			string value;
			while (offset < query.size()) {
				auto character = query[offset++];
				if (character != '\'') {
					value += character;
					continue;
				}
				if (offset < query.size() && query[offset] == '\'') {
					value += '\'';
					offset++;
					continue;
				}
				result.type = GqlLiteralType::STRING;
				result.value = std::move(value);
				result.source = Range(start, offset);
				return result;
			}
			Error("unterminated string literal");
		}
		if (ConsumeKeyword("TRUE") || ConsumeKeyword("FALSE")) {
			result.type = GqlLiteralType::BOOLEAN;
			result.value = StringUtil::Lower(query.substr(start, offset - start));
			result.source = Range(start, offset);
			return result;
		}
		if (ConsumeKeyword("NULL")) {
			Error("NULL properties are not supported in MERGE patterns");
		}
		offset = start;
		if (offset < query.size() && (query[offset] == '+' || query[offset] == '-')) {
			offset++;
		}
		auto digits_start = offset;
		while (offset < query.size() && std::isdigit(static_cast<unsigned char>(query[offset]))) {
			offset++;
		}
		if (digits_start == offset) {
			Error("expected a scalar literal");
		}
		bool decimal = false;
		bool approximate = false;
		if (offset < query.size() && query[offset] == '.') {
			decimal = true;
			offset++;
			auto fraction_start = offset;
			while (offset < query.size() && std::isdigit(static_cast<unsigned char>(query[offset]))) {
				offset++;
			}
			if (fraction_start == offset) {
				Error("expected digits after decimal point");
			}
		}
		if (offset < query.size() && (query[offset] == 'e' || query[offset] == 'E')) {
			approximate = true;
			offset++;
			if (offset < query.size() && (query[offset] == '+' || query[offset] == '-')) {
				offset++;
			}
			auto exponent_start = offset;
			while (offset < query.size() && std::isdigit(static_cast<unsigned char>(query[offset]))) {
				offset++;
			}
			if (exponent_start == offset) {
				Error("expected exponent digits");
			}
		}
		result.type = approximate ? GqlLiteralType::DOUBLE
		              : decimal   ? GqlLiteralType::DECIMAL
		                          : GqlLiteralType::INTEGER;
		result.value = query.substr(start, offset - start);
		result.source = Range(start, offset);
		return result;
	}

	void ParseProperties(vector<GqlPropertyAssignment> &properties) {
		SkipWhitespace();
		if (ConsumeCharacter('}')) {
			Error("MERGE property maps cannot be empty");
		}
		unordered_set<string> names;
		while (true) {
			GqlPropertyAssignment property;
			auto start = offset;
			property.name = ParseIdentifier();
			if (!names.insert(property.name.value).second) {
				Error("duplicate MERGE property '" + property.name.value + "'");
			}
			ExpectCharacter(':');
			property.value = ParseLiteral();
			property.source = Range(start, offset);
			properties.push_back(std::move(property));
			SkipWhitespace();
			if (ConsumeCharacter('}')) {
				return;
			}
			ExpectCharacter(',');
		}
	}

	GqlSourceRange Range(idx_t start, idx_t end) const {
		GqlSourceRange result;
		result.start_offset = start;
		result.end_offset = end;
		result.start_line = 1;
		result.start_column = start;
		result.end_line = 1;
		result.end_column = end;
		for (idx_t index = 0; index < end; index++) {
			if (query[index] != '\n') {
				continue;
			}
			result.end_line++;
			result.end_column = end - index - 1;
			if (index < start) {
				result.start_line++;
				result.start_column = start - index - 1;
			}
		}
		return result;
	}

	const string &query;
	idx_t offset = 0;
	idx_t pattern_start = 0;
};

static void ValidateExecutionHint(const string &query) {
	idx_t offset;
	if (StartsWithGqlKeywords(query, {"OPTIONAL", "MATCH"}, &offset)) {
		// Offset already follows MATCH.
	} else if (StartsWithGqlKeywords(query, {"MATCH"}, &offset)) {
		// Offset already follows MATCH.
	} else {
		return;
	}
	while (offset < query.size() && std::isspace(static_cast<unsigned char>(query[offset]))) {
		offset++;
	}
	if (offset + 3 > query.size() || query.compare(offset, 3, "/*+") != 0) {
		return;
	}
	auto end = query.find("*/", offset + 3);
	if (end == string::npos) {
		throw ParserException("Unterminated GQL execution hint");
	}
	auto hint = query.substr(offset + 3, end - offset - 3);
	StringUtil::Trim(hint);
	hint = StringUtil::Upper(hint);
	if (hint == "CSR" || hint == "GQL_CSR") {
		throw ParserException("CSR is reserved for graph algorithms invoked with "
		                      "CALL; MATCH always uses native execution");
	}
	if (hint == "NATIVE" || hint == "GQL_NATIVE") {
		return;
	}
	throw ParserException("Unknown GQL execution hint '%s'; expected NATIVE", hint);
}

// Full-context LL decisions are never cached in ANTLR's DFA, so they repeat on
// every parse. SLL either returns the same tree as LL or reports an error, so
// only input that fails SLL needs the LL pass, which also words syntax errors.
static GQLParser::GqlProgramContext *ParseProgramTwoStage(GQLParser &parser, antlr4::CommonTokenStream &tokens,
                                                          GqlErrorListener &errors) {
	auto simulator = parser.getInterpreter<antlr4::atn::ParserATNSimulator>();
	auto default_handler = parser.getErrorHandler();
	simulator->setPredictionMode(antlr4::atn::PredictionMode::SLL);
	parser.setErrorHandler(std::make_shared<antlr4::BailErrorStrategy>());
	try {
		return parser.gqlProgram();
	} catch (const antlr4::ParseCancellationException &) {
		tokens.seek(0);
		parser.reset();
		parser.setErrorHandler(default_handler);
		parser.addErrorListener(&errors);
		simulator->setPredictionMode(antlr4::atn::PredictionMode::LL);
		return parser.gqlProgram();
	}
}

// Follows DuckDB: $1 names a position, $name takes the next one, and they do not mix.
static identifier_map_t<idx_t> GqlParameterMap(const GqlStatement &statement) {
	identifier_map_t<idx_t> result;
	if (statement.parameter_names.empty()) {
		return result;
	}
	auto is_position = [](const string &name) {
		return std::all_of(name.begin(), name.end(),
		                   [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
	};
	const bool mutation = statement.type == GqlStatementType::MATCH && statement.Cast<GqlMatchStatement>().has_mutation;
	const bool query = statement.type == GqlStatementType::MATCH || statement.type == GqlStatementType::COMPOSITE_QUERY;
	if (!query || mutation) {
		throw NotImplementedException("GQL parameters are only supported in read-only queries");
	}
	const auto positional = is_position(statement.parameter_names[0]);
	idx_t next = 1;
	for (const auto &name : statement.parameter_names) {
		if (is_position(name) != positional) {
			throw ParserException("Mixing positional and named GQL parameters is not supported");
		}
		result[Identifier(name)] = positional ? NumericCast<idx_t>(std::stoull(name)) : next++;
	}
	return result;
}

//! A parse of one GQL program; the tree lives as long as its parser.
struct GqlParsedProgram {
	explicit GqlParsedProgram(const string &text_p)
	    : text(text_p), input(text), lexer(&input), tokens(&lexer), parser(&tokens), errors(text) {
		lexer.removeErrorListeners();
		parser.removeErrorListeners();
		lexer.addErrorListener(&errors);
		tree = ParseProgramTwoStage(parser, tokens, errors);
	}

	string text;
	antlr4::ANTLRInputStream input;
	GQLLexer lexer;
	antlr4::CommonTokenStream tokens;
	GQLParser parser;
	GqlErrorListener errors;
	GQLParser::GqlProgramContext *tree = nullptr;
};

template <class TARGET>
static void CollectParseContexts(antlr4::tree::ParseTree *tree, vector<TARGET *> &result) {
	if (auto context = dynamic_cast<TARGET *>(tree)) {
		result.push_back(context);
	}
	for (auto child : tree->children) {
		CollectParseContexts(child, result);
	}
}

static string ContextText(const string &text, antlr4::ParserRuleContext *context) {
	auto start = context->getStart()->getStartIndex();
	auto stop = context->getStop()->getStopIndex();
	return text.substr(start, stop + 1 - start);
}

//! Rewrites each SELECT ... FROM <graph> MATCH ... statement as the equivalent linear query
//! USE <graph> MATCH ... FILTER WHERE ... RETURN ... Returns false when there is none.
static bool RewriteSelectStatements(GQLParser::GqlProgramContext &tree, const string &text, string &result) {
	vector<GQLParser::SelectStatementContext *> selects;
	CollectParseContexts(&tree, selects);
	if (selects.empty()) {
		return false;
	}
	result = text;
	// Replaced from the end so earlier offsets stay valid.
	for (idx_t index = selects.size(); index > 0; index--) {
		auto select = selects[index - 1];
		auto body = select->selectStatementBody();
		if (!body) {
			throw NotImplementedException("GQL feature not implemented: SELECT without FROM");
		}
		if (body->selectQuerySpecification()) {
			throw NotImplementedException("GQL feature not implemented: SELECT FROM a nested query");
		}
		if (select->havingClause()) {
			throw NotImplementedException("GQL feature not implemented: SELECT with HAVING");
		}
		string graph;
		string matches;
		for (auto graph_match : body->selectGraphMatchList()->selectGraphMatch()) {
			auto graph_text = ContextText(text, graph_match->graphExpression());
			if (!graph.empty() && !StringUtil::CIEquals(graph, graph_text)) {
				throw NotImplementedException("GQL feature not implemented: SELECT FROM more than one graph");
			}
			graph = graph_text;
			matches += " " + ContextText(text, graph_match->matchStatement());
		}
		string rewritten = "USE " + graph + matches;
		if (auto where = select->whereClause()) {
			rewritten += " FILTER " + ContextText(text, where);
		}
		rewritten += " RETURN ";
		if (auto quantifier = select->setQuantifier()) {
			rewritten += ContextText(text, quantifier) + " ";
		}
		rewritten += select->ASTERISK() ? "*" : ContextText(text, select->selectItemList());
		for (antlr4::ParserRuleContext *clause : std::initializer_list<antlr4::ParserRuleContext *> {
		         select->groupByClause(), select->orderByClause(), select->offsetClause(), select->limitClause()}) {
			if (clause) {
				rewritten += " " + ContextText(text, clause);
			}
		}
		auto start = select->getStart()->getStartIndex();
		auto stop = select->getStop()->getStopIndex();
		result.replace(start, stop + 1 - start, rewritten);
	}
	return true;
}

ParserExtensionParseResult GqlParse(ParserExtensionInfo *, const string &query) {
	if (!StartsWithGqlCommand(query)) {
		return ParserExtensionParseResult();
	}

	auto gql_query = StripTerminator(query);
	auto referenced_offset = StartsWithGqlKeywords(gql_query, {"CREATE"}) || StartsWithGqlKeywords(gql_query, {"AT"})
	                             ? FindReferencedGraphClause(gql_query)
	                             : DConstants::INVALID_INDEX;
	if (referenced_offset != DConstants::INVALID_INDEX) {
		auto schema_query = gql_query.substr(0, referenced_offset);
		StringUtil::RTrim(schema_query);
		antlr4::ANTLRInputStream input(schema_query);
		GQLLexer lexer(&input);
		antlr4::CommonTokenStream tokens(&lexer);
		GQLParser parser(&tokens);
		GqlErrorListener errors(schema_query);
		lexer.removeErrorListeners();
		parser.removeErrorListeners();
		lexer.addErrorListener(&errors);
		parser.addErrorListener(&errors);
		auto tree = parser.gqlProgram();
		if (!errors.error.empty()) {
			ParserExtensionParseResult result(errors.error);
			result.error_location = errors.location;
			return result;
		}
		GqlTransformer transformer(schema_query);
		auto statement = transformer.Transform(*tree);
		if (!statement || statement->type != GqlStatementType::CREATE_GRAPH) {
			throw ParserException("FROM TABLES requires CREATE GRAPH");
		}
		auto create = dynamic_cast<GqlCreateGraphStatement *>(statement.get());
		if (!create || !create->schema.typed) {
			throw ParserException("CREATE GRAPH FROM TABLES requires an inline TYPED graph schema");
		}
		create->referenced = ReferencedGraphParser(gql_query, referenced_offset).Parse();
		auto parse_data = make_uniq<GqlParseData>();
		parse_data->query = gql_query;
		parse_data->statement = std::move(statement);
		return ParserExtensionParseResult(std::move(parse_data));
	}
	if (StartsWithGqlKeywords(gql_query, {"COPY", "GRAPH"}) || StartsWithGqlKeywords(gql_query, {"ANALYZE", "GRAPH"})) {
		auto parse_data = make_uniq<GqlParseData>();
		parse_data->query = gql_query;
		parse_data->statement = GraphMaintenanceParser(gql_query).Parse();
		return ParserExtensionParseResult(std::move(parse_data));
	}
	if (StartsWithMergePattern(gql_query)) {
		auto parse_data = make_uniq<GqlParseData>();
		parse_data->query = gql_query;
		parse_data->statement = MergeParser(gql_query).Parse();
		return ParserExtensionParseResult(std::move(parse_data));
	}
	auto parser_query = RewritePathNodeListSyntax(RewriteCallNamedArgumentSyntax(
	    RewriteChainedLabelSyntax(RewritePropertyMapExpressionSyntax(RewritePropertyMapMergeSyntax(gql_query)))));
	auto program = make_uniq<GqlParsedProgram>(parser_query);
	if (!program->errors.error.empty()) {
		ParserExtensionParseResult result(program->errors.error);
		result.error_location = program->errors.location;
		return result;
	}
	// SELECT statements are parsed again as the linear queries they mean, so the transformer
	// reads offsets in the rewritten text.
	auto transformer_query = gql_query;
	string select_query;
	if (RewriteSelectStatements(*program->tree, parser_query, select_query)) {
		program = make_uniq<GqlParsedProgram>(select_query);
		if (!program->errors.error.empty()) {
			ParserExtensionParseResult result(program->errors.error);
			result.error_location = program->errors.location;
			return result;
		}
		transformer_query = select_query;
	}
	auto tree = program->tree;

	auto parse_data = make_uniq<GqlParseData>();
	parse_data->query = gql_query;
	ValidateExecutionHint(gql_query);
	GqlTransformer transformer(transformer_query);
	parse_data->statement = transformer.Transform(*tree);
	if (!parse_data->statement) {
		throw InternalException("GQL transformer returned no statement");
	}
	parse_data->statement->parameter_names = transformer.ParameterNames();
	return ParserExtensionParseResult(std::move(parse_data));
}

static string QuoteSqlIdentifier(const string &identifier) {
	string result = "\"";
	for (auto character : identifier) {
		if (character == '"') {
			result += '"';
		}
		result += character;
	}
	result += '"';
	return result;
}

static string QuoteSqlString(const string &value) {
	string result = "'";
	for (auto character : value) {
		if (character == '\'') {
			result += '\'';
		}
		result += character;
	}
	result += '\'';
	return result;
}

static void AppendSqlStringList(string &result, const vector<string> &values) {
	result += "[";
	for (idx_t index = 0; index < values.size(); index++) {
		if (index > 0) {
			result += ", ";
		}
		result += QuoteSqlString(values[index]);
	}
	result += "]";
}

static string LowerAlgorithmCall(const GqlCallStatement &call) {
	string result = "SELECT ";
	if (call.distinct) {
		result += "DISTINCT ";
	}
	for (idx_t index = 0; index < call.projections.size(); index++) {
		if (index > 0) {
			result += ", ";
		}
		const auto &projection = call.projections[index];
		result += QuoteSqlIdentifier(projection.expression->variable.value);
		if (!projection.alias.IsEmpty()) {
			result += " AS " + QuoteSqlIdentifier(projection.alias.value);
		}
	}
	result += " FROM (SELECT ";
	for (idx_t index = 0; index < call.yield_items.size(); index++) {
		if (index > 0) {
			result += ", ";
		}
		const auto &yield_item = call.yield_items[index];
		result += QuoteSqlIdentifier(yield_item.field.value);
		if (!yield_item.alias.IsEmpty()) {
			result += " AS " + QuoteSqlIdentifier(yield_item.alias.value);
		}
	}
	result += " FROM gql_algorithm_result(" + QuoteSqlString(call.procedure_name.value) + ", ";
	vector<string> argument_values;
	vector<string> argument_names;
	for (idx_t index = 0; index < call.arguments.size(); index++) {
		argument_values.push_back(call.arguments[index].value);
		argument_names.push_back(index < call.argument_names.size() && !call.argument_names[index].IsEmpty()
		                             ? call.argument_names[index].value
		                             : string());
	}
	AppendSqlStringList(result, argument_values);
	result += ", [";
	for (idx_t index = 0; index < call.arguments.size(); index++) {
		if (index > 0) {
			result += ", ";
		}
		result += to_string(static_cast<uint8_t>(call.arguments[index].type));
	}
	result += "]::UTINYINT[], ";
	AppendSqlStringList(result, argument_names);
	result += ", [";
	for (idx_t index = 0; index < call.yield_items.size(); index++) {
		if (index > 0) {
			result += ", ";
		}
		result += QuoteSqlString(call.yield_items[index].field.value);
	}
	result += "])) AS __gql_yield";
	if (!call.order_by.empty()) {
		result += " ORDER BY ";
		for (idx_t index = 0; index < call.order_by.size(); index++) {
			if (index > 0) {
				result += ", ";
			}
			const auto &order = call.order_by[index];
			result += QuoteSqlIdentifier(order.expression->variable.value);
			result += order.descending ? " DESC" : " ASC";
			if (order.null_order_specified) {
				result += order.nulls_first ? " NULLS FIRST" : " NULLS LAST";
			}
		}
	}
	if (call.has_limit) {
		result += " LIMIT " + to_string(call.limit);
	}
	if (call.has_offset) {
		result += " OFFSET " + to_string(call.offset);
	}
	return result;
}

struct GqlExplainInput {
	string query;
	ExplainType type = ExplainType::EXPLAIN_STANDARD;
	ProfilerPrintFormat format = ProfilerPrintFormat::Default();
};

static idx_t SkipWhitespace(const string &query, idx_t offset) {
	return SkipGqlTrivia(query, offset);
}

static bool ConsumeKeyword(const string &query, idx_t &offset, const string &keyword) {
	if (offset + keyword.size() > query.size()) {
		return false;
	}
	for (idx_t index = 0; index < keyword.size(); index++) {
		auto query_character = query[offset + index];
		auto keyword_character = keyword[index];
		if (query_character >= 'a' && query_character <= 'z') {
			query_character = static_cast<char>(query_character - ('a' - 'A'));
		}
		if (keyword_character >= 'a' && keyword_character <= 'z') {
			keyword_character = static_cast<char>(keyword_character - ('a' - 'A'));
		}
		if (query_character != keyword_character) {
			return false;
		}
	}
	auto end = offset + keyword.size();
	if (end < query.size() && (std::isalnum(static_cast<unsigned char>(query[end])) || query[end] == '_')) {
		return false;
	}
	offset = end;
	return true;
}

static idx_t ExplainOptionsEnd(const string &query, idx_t offset) {
	if (offset >= query.size() || query[offset] != '(') {
		return offset;
	}
	idx_t depth = 0;
	char quote = '\0';
	for (; offset < query.size(); offset++) {
		auto character = query[offset];
		if (quote) {
			if (character != quote) {
				continue;
			}
			if (offset + 1 < query.size() && query[offset + 1] == quote) {
				offset++;
				continue;
			}
			quote = '\0';
			continue;
		}
		if (character == '\'' || character == '"') {
			quote = character;
		} else if (character == '(') {
			depth++;
		} else if (character == ')' && --depth == 0) {
			return offset + 1;
		}
	}
	throw ParserException("Unterminated EXPLAIN options");
}

static bool TryParseGqlExplain(const string &query, ParserOptions &options, GqlExplainInput &result) {
	auto explain_start = SkipWhitespace(query, 0);
	auto inner_offset = explain_start;
	if (!ConsumeKeyword(query, inner_offset, "EXPLAIN")) {
		return false;
	}
	inner_offset = SkipWhitespace(query, inner_offset);
	if (inner_offset < query.size() && query[inner_offset] == '(') {
		inner_offset = ExplainOptionsEnd(query, inner_offset);
	} else {
		if (ConsumeKeyword(query, inner_offset, "ANALYZE")) {
			inner_offset = SkipWhitespace(query, inner_offset);
		}
		if (ConsumeKeyword(query, inner_offset, "VERBOSE")) {
			inner_offset = SkipWhitespace(query, inner_offset);
		}
	}
	inner_offset = SkipWhitespace(query, inner_offset);
	if (inner_offset >= query.size()) {
		throw ParserException("EXPLAIN requires a query");
	}

	auto inner_query = query.substr(inner_offset);
	string cypher_inner;
	auto is_cypher_explain = StartsWithCypherPrefix(inner_query, cypher_inner) ||
	                         (IsCypherDialect(options) && StartsWithCypherCommand(inner_query));
	auto is_match =
	    StartsWithGqlKeywords(inner_query, {"MATCH"}) || StartsWithGqlKeywords(inner_query, {"OPTIONAL", "MATCH"});
	if (!is_match && !is_cypher_explain && !StartsWithAlgorithmCall(inner_query)) {
		if (StartsWithGqlCommand(inner_query)) {
			throw NotImplementedException("DuckGQL EXPLAIN currently supports MATCH and CALL algo.* queries");
		}
		return false;
	}

	Parser parser(options);
	parser.ParseQuery(query.substr(explain_start, inner_offset - explain_start) + "SELECT 1");
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::EXPLAIN_STATEMENT) {
		throw InternalException("DuckGQL failed to parse EXPLAIN options");
	}
	auto &explain = parser.statements[0]->Cast<ExplainStatement>();
	result.query = std::move(inner_query);
	result.type = explain.explain_type;
	result.format = explain.format;
	return true;
}

static const char *SchemaSourceName(GqlGraphSchemaSource source) {
	switch (source) {
	case GqlGraphSchemaSource::DECLARED:
		return "DECLARED";
	case GqlGraphSchemaSource::GRAPH_TYPE:
		return "GRAPH_TYPE";
	case GqlGraphSchemaSource::LIKE_GRAPH:
		return "LIKE_GRAPH";
	case GqlGraphSchemaSource::COPY_OF_GRAPH_TYPE:
		return "COPY_OF_GRAPH_TYPE";
	}
	throw InternalException("Unknown GQL graph schema source");
}

static bool SameLabelSet(const vector<GqlIdentifier> &left, const vector<GqlIdentifier> &right) {
	if (left.size() != right.size()) {
		return false;
	}
	for (const auto &label : left) {
		bool found = false;
		for (const auto &other : right) {
			found = found || other.value == label.value;
		}
		if (!found) {
			return false;
		}
	}
	return true;
}

//! Gives an edge endpoint written as a label set, as in (:Person)-[:KNOWS]->(:Person),
//! the alias of the one node type with exactly those labels, or else those key labels.
static void ResolveEndpointLabels(vector<GqlGraphElementDefinition> &elements) {
	auto resolve = [&](const GqlGraphElementDefinition &edge, const vector<GqlIdentifier> &labels,
	                   GqlIdentifier &alias) {
		if (labels.empty()) {
			return;
		}
		for (bool by_key : {false, true}) {
			const GqlGraphElementDefinition *match = nullptr;
			for (const auto &node : elements) {
				if (node.kind != GqlPatternElementType::VERTEX ||
				    (by_key ? node.key_labels.empty() || !SameLabelSet(node.key_labels, labels)
				            : !SameLabelSet(node.labels, labels))) {
					continue;
				}
				if (match) {
					throw BinderException("Typed graph edge '%s' endpoint labels match more than one node type",
					                      edge.type_name.value);
				}
				match = &node;
			}
			if (match) {
				alias = match->local_alias;
				return;
			}
		}
		throw BinderException("Typed graph edge '%s' endpoint labels match no node type", edge.type_name.value);
	};
	for (auto &element : elements) {
		if (element.kind == GqlPatternElementType::EDGE) {
			resolve(element, element.source_labels, element.source_alias);
			resolve(element, element.target_labels, element.target_alias);
		}
	}
}

//! Encodes element types as the parallel lists gql_create_graph and gql_create_graph_type read.
static void AppendElementPayload(vector<Value> &parameters, const vector<GqlGraphElementDefinition> &elements) {
	vector<Value> element_kinds;
	vector<Value> type_names;
	vector<Value> local_aliases;
	vector<Value> source_aliases;
	vector<Value> target_aliases;
	vector<Value> directions;
	vector<Value> label_element_indices;
	vector<Value> label_names;
	vector<Value> property_element_indices;
	vector<Value> property_names;
	vector<Value> property_types;
	vector<Value> property_nullables;
	for (idx_t element_index = 0; element_index < elements.size(); element_index++) {
		auto &element = elements[element_index];
		element_kinds.emplace_back(element.kind == GqlPatternElementType::VERTEX ? "NODE" : "EDGE");
		type_names.emplace_back(element.type_name.value);
		local_aliases.emplace_back(element.local_alias.value);
		source_aliases.emplace_back(element.source_alias.value);
		target_aliases.emplace_back(element.target_alias.value);
		directions.emplace_back(element.kind == GqlPatternElementType::VERTEX  ? "NONE"
		                        : element.direction == GqlEdgeDirection::RIGHT ? "RIGHT"
		                        : element.direction == GqlEdgeDirection::LEFT  ? "LEFT"
		                                                                       : "ANY");
		for (auto &label : element.labels) {
			label_element_indices.emplace_back(Value::UBIGINT(element_index));
			label_names.emplace_back(label.value);
		}
		for (auto &property : element.properties) {
			property_element_indices.emplace_back(Value::UBIGINT(element_index));
			property_names.emplace_back(property.name.value);
			property_types.emplace_back(property.gql_type);
			property_nullables.emplace_back(property.nullable);
		}
	}
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(element_kinds)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(type_names)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(local_aliases)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(source_aliases)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(target_aliases)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(directions)));
	parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(label_element_indices)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(label_names)));
	parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(property_element_indices)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(property_names)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(property_types)));
	parameters.emplace_back(Value::LIST(LogicalType::BOOLEAN, std::move(property_nullables)));
}

static void AppendKeyLabelPayload(vector<Value> &parameters, const vector<GqlGraphElementDefinition> &elements) {
	vector<Value> indices;
	vector<Value> names;
	for (idx_t element_index = 0; element_index < elements.size(); element_index++) {
		for (auto &label : elements[element_index].key_labels) {
			indices.emplace_back(Value::UBIGINT(element_index));
			names.emplace_back(label.value);
		}
	}
	parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(indices)));
	parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(names)));
}

//! Computes a session parameter's value as the query RETURN <expression> would, cast to its
//! declared type. The value is fixed when it is set.
static Value EvaluateSessionValue(ClientContext &context, const GqlSessionSetValueStatement &set_value) {
	GqlMatchStatement query(set_value.source);
	GqlProjection projection;
	projection.expression = set_value.expression;
	projection.alias.value = "value";
	query.projections.push_back(std::move(projection));
	GqlQueryClause return_clause;
	return_clause.type = GqlQueryClauseType::RETURN;
	return_clause.source = set_value.source;
	query.clauses.push_back(std::move(return_clause));
	GqlBinder binder;
	auto sql = GqlLowerSelect(binder.BindAlternatives(query))->ToString();
	if (!set_value.value_type.empty()) {
		sql = "SELECT CAST(value AS " + GqlTypedPropertyDuckType(StringUtil::Upper(set_value.value_type)) + ") FROM (" +
		      sql + ") __gql_session_value(value)";
	}
	Connection connection(*context.db);
	auto values = GqlQuery(connection, sql);
	if (values->RowCount() != 1) {
		throw InvalidInputException("GQL session parameter value must be a single value");
	}
	return values->GetValue(0, 0);
}

ParserExtensionPlanResult GqlPlan(ParserExtensionInfo *, ClientContext &context,
                                  unique_ptr<ParserExtensionParseData> parse_data) {
	auto gql_ptr = dynamic_cast<GqlParseData *>(parse_data.get());
	if (!gql_ptr || !gql_ptr->statement) {
		throw InternalException("Invalid GQL parser data");
	}
	auto &statement = *gql_ptr->statement;
	// Unqualified catalog names resolve against the statement's AT schema, else the session's.
	auto base_schema = GqlStatementSchema(context, statement.at_schema, statement.has_at_schema);
	auto resolve = [&](const string &schema, const string &name) {
		return GqlCatalogObjectName(GqlResolveSchemaPath(base_schema, schema), name);
	};
	ParserExtensionPlanResult result;
	result.requires_valid_transaction = true;
	result.return_type = StatementReturnType::QUERY_RESULT;

	switch (statement.type) {
	case GqlStatementType::CREATE_GRAPH: {
		auto &create = statement.Cast<GqlCreateGraphStatement>();
		auto elements = create.schema.elements;
		ResolveEndpointLabels(elements);
		result.function = GqlCreateGraphFunction();
		result.parameters.emplace_back(resolve(create.graph_schema, create.graph_name.value));
		result.parameters.emplace_back(create.if_not_exists);
		result.parameters.emplace_back(create.schema.kind == GqlGraphSchemaKind::ANY ? "ANY" : "INLINE");
		result.parameters.emplace_back(create.schema.typed);
		AppendElementPayload(result.parameters, elements);
		result.parameters.emplace_back(create.referenced.present);
		vector<Value> mapping_kinds;
		vector<Value> mapping_tables;
		vector<Value> mapping_schema_types;
		vector<Value> mapping_keys;
		vector<Value> mapping_sources;
		vector<Value> mapping_targets;
		vector<Value> mapping_source_schema_types;
		vector<Value> mapping_target_schema_types;
		vector<Value> mapping_property_indices;
		vector<Value> mapping_property_columns;
		vector<Value> mapping_property_names;
		for (idx_t mapping_index = 0; mapping_index < create.referenced.elements.size(); mapping_index++) {
			const auto &mapping = create.referenced.elements[mapping_index];
			mapping_kinds.emplace_back(mapping.kind == GqlPatternElementType::VERTEX ? "VERTEX" : "EDGE");
			mapping_tables.emplace_back(mapping.qualified_table);
			mapping_schema_types.emplace_back(mapping.schema_type.value);
			mapping_keys.emplace_back(mapping.key_column.value);
			mapping_sources.emplace_back(mapping.source_column.value);
			mapping_targets.emplace_back(mapping.target_column.value);
			mapping_source_schema_types.emplace_back(mapping.source_schema_type.value);
			mapping_target_schema_types.emplace_back(mapping.target_schema_type.value);
			for (const auto &property : mapping.properties) {
				mapping_property_indices.emplace_back(Value::UBIGINT(mapping_index));
				mapping_property_columns.emplace_back(property.source_column.value);
				mapping_property_names.emplace_back(property.property_name.value);
			}
		}
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_kinds)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_tables)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_schema_types)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_keys)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_sources)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_targets)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_source_schema_types)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_target_schema_types)));
		result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(mapping_property_indices)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_property_columns)));
		result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(mapping_property_names)));
		result.parameters.emplace_back(create.referenced.snapshot_policy);
		result.parameters.emplace_back(create.referenced.access_mode);
		result.parameters.emplace_back(create.referenced.validate);
		result.parameters.emplace_back(create.or_replace);
		result.parameters.emplace_back(SchemaSourceName(create.schema.source));
		result.parameters.emplace_back(
		    create.schema.source == GqlGraphSchemaSource::DECLARED
		        ? string()
		        : resolve(create.schema.source_reference.schema, create.schema.source_reference.name.value));
		result.parameters.emplace_back(create.copy_source.IsEmpty()
		                                   ? string()
		                                   : resolve(create.copy_source.schema, create.copy_source.name.value));
		AppendKeyLabelPayload(result.parameters, elements);
		return result;
	}
	case GqlStatementType::CREATE_GRAPH_TYPE: {
		auto &create = statement.Cast<GqlCreateGraphTypeStatement>();
		auto elements = create.schema.elements;
		ResolveEndpointLabels(elements);
		result.function = GqlCreateGraphTypeFunction();
		result.parameters.emplace_back(resolve(create.graph_type.schema, create.graph_type.name.value));
		result.parameters.emplace_back(create.if_not_exists);
		result.parameters.emplace_back(create.or_replace);
		result.parameters.emplace_back(SchemaSourceName(create.schema.source));
		result.parameters.emplace_back(
		    create.schema.source == GqlGraphSchemaSource::DECLARED
		        ? string()
		        : resolve(create.schema.source_reference.schema, create.schema.source_reference.name.value));
		AppendElementPayload(result.parameters, elements);
		AppendKeyLabelPayload(result.parameters, elements);
		return result;
	}
	case GqlStatementType::DROP_GRAPH_TYPE: {
		auto &drop = statement.Cast<GqlDropGraphTypeStatement>();
		result.function = GqlDropGraphTypeFunction();
		result.parameters.emplace_back(resolve(drop.graph_type.schema, drop.graph_type.name.value));
		result.parameters.emplace_back(drop.if_exists);
		return result;
	}
	case GqlStatementType::CREATE_SCHEMA: {
		auto &create = statement.Cast<GqlCreateSchemaStatement>();
		result.function = GqlCreateSchemaFunction();
		result.parameters.emplace_back(GqlResolveSchemaPath(base_schema, create.schema));
		result.parameters.emplace_back(create.if_not_exists);
		return result;
	}
	case GqlStatementType::DROP_SCHEMA: {
		auto &drop = statement.Cast<GqlDropSchemaStatement>();
		result.function = GqlDropSchemaFunction();
		result.parameters.emplace_back(GqlResolveSchemaPath(base_schema, drop.schema));
		result.parameters.emplace_back(drop.if_exists);
		return result;
	}
	case GqlStatementType::SESSION_SET_SCHEMA:
		result.function = GqlSetSchemaFunction();
		result.parameters.emplace_back(
		    GqlResolveSchemaPath(base_schema, statement.Cast<GqlSessionSetSchemaStatement>().schema));
		return result;
	case GqlStatementType::SESSION_RESET_SCHEMA:
		result.function = GqlResetSchemaFunction();
		return result;
	case GqlStatementType::SESSION_RESET_CHARACTERISTICS:
		result.function = GqlResetSessionFunction();
		return result;
	case GqlStatementType::SESSION_SET_VALUE: {
		auto &set_value = statement.Cast<GqlSessionSetValueStatement>();
		result.function = GqlSetSessionValueFunction();
		result.parameters.emplace_back(set_value.name);
		result.parameters.push_back(EvaluateSessionValue(context, set_value));
		result.parameters.emplace_back(set_value.if_not_exists);
		return result;
	}
	case GqlStatementType::SESSION_RESET_PARAMETERS:
		result.function = GqlResetSessionParametersFunction();
		result.parameters.emplace_back(statement.Cast<GqlSessionResetParametersStatement>().name);
		return result;
	case GqlStatementType::SESSION_SET_TIME_ZONE:
	case GqlStatementType::SESSION_RESET_TIME_ZONE:
		throw InternalException("GQL session time zones require DuckDB parser-override lowering");
	case GqlStatementType::ANALYZE_GRAPH:
		result.function = GqlAnalyzeGraphFunction();
		result.parameters.emplace_back(statement.Cast<GqlAnalyzeGraphStatement>().graph_name.value);
		return result;
	case GqlStatementType::COPY_GRAPH: {
		auto &copy = statement.Cast<GqlCopyGraphStatement>();
		result.function = GqlCopyGraphFunction();
		result.parameters.emplace_back(copy.graph_name.value);
		result.parameters.emplace_back(copy.vertex_path);
		result.parameters.emplace_back(copy.edge_path);
		result.parameters.emplace_back(copy.validate);
		return result;
	}
	case GqlStatementType::DROP_GRAPH: {
		auto &drop = statement.Cast<GqlDropGraphStatement>();
		result.function = GqlDropGraphFunction();
		result.parameters.emplace_back(resolve(drop.graph_schema, drop.graph_name.value));
		result.parameters.emplace_back(drop.if_exists);
		return result;
	}
	case GqlStatementType::SESSION_SET_GRAPH: {
		auto &set_graph = statement.Cast<GqlSessionSetGraphStatement>();
		result.function = GqlSetGraphFunction();
		result.parameters.emplace_back(resolve(set_graph.graph_schema, set_graph.graph_name.value));
		return result;
	}
	case GqlStatementType::SESSION_RESET_GRAPH:
		result.function = GqlResetGraphFunction();
		return result;
	case GqlStatementType::INSERT:
		// Default parser override mode can fall back here after a lowering error.
		// Preserve INSERT validation diagnostics in that mode as well.
		GqlLowerInsert(statement.Cast<GqlInsertStatement>());
		throw NotImplementedException("GQL INSERT requires DuckDB parser-override lowering");
	case GqlStatementType::MERGE:
		throw InternalException("MERGE requires DuckDB parser-override lowering");
	case GqlStatementType::CALL:
		throw InternalException("GQL CALL pipeline requires DuckDB parser-override lowering");
	case GqlStatementType::COMPOSITE_QUERY:
		throw InternalException("GQL composite queries require DuckDB parser-override lowering");
	case GqlStatementType::MATCH: {
		GqlBinder binder;
		auto &match = statement.Cast<GqlMatchStatement>();
		auto alternatives = binder.BindAlternatives(match);
		if (match.has_mutation) {
			throw NotImplementedException("SET, REMOVE, and DELETE on native graph "
			                              "tables are not implemented yet");
		}
		if (alternatives.size() != 1) {
			throw NotImplementedException("Finite ranged GQL MATCH requires DuckDB parser-override lowering");
		}
		return GqlLower(alternatives[0]);
	}
	case GqlStatementType::UNSUPPORTED: {
		auto &unsupported = statement.Cast<GqlUnsupportedStatement>();
		auto message = unsupported.feature + " (line " + to_string(unsupported.source.start_line) + ", column " +
		               to_string(unsupported.source.start_column) + ")";
		throw NotImplementedException("GQL feature not implemented: %s", message);
	}
	}
	throw InternalException("Unknown GQL statement type");
}

//! Wraps a query node as SELECT * FROM (node), so its ORDER BY and LIMIT stay inside it.
static unique_ptr<QueryNode> WrapQueryNode(unique_ptr<QueryNode> node, const string &alias) {
	auto subquery = make_uniq<SelectStatement>();
	subquery->node = std::move(node);
	auto select = make_uniq<SelectNode>();
	select->select_list.push_back(make_uniq<StarExpression>());
	select->from_table = make_uniq<SubqueryRef>(std::move(subquery), Identifier(alias));
	return std::move(select);
}

//! Replaces the table reference named placeholder in a parsed template with a subquery over node.
static bool SpliceQueryNode(QueryNode &target, const string &placeholder, unique_ptr<QueryNode> &node);

static bool SpliceTableRef(unique_ptr<TableRef> &table, const string &placeholder, unique_ptr<QueryNode> &node) {
	if (!table) {
		return false;
	}
	if (table->type == TableReferenceType::BASE_TABLE) {
		auto &base = table->Cast<BaseTableRef>();
		if (base.GetQualifiedName().Name().GetIdentifierName() != placeholder) {
			return false;
		}
		auto subquery = make_uniq<SelectStatement>();
		subquery->node = std::move(node);
		table = make_uniq<SubqueryRef>(std::move(subquery), Identifier(placeholder));
		return true;
	}
	if (table->type == TableReferenceType::SUBQUERY) {
		return SpliceQueryNode(*table->Cast<SubqueryRef>().subquery->node, placeholder, node);
	}
	return false;
}

static bool SpliceQueryNode(QueryNode &target, const string &placeholder, unique_ptr<QueryNode> &node) {
	if (target.type == QueryNodeType::SELECT_NODE) {
		return SpliceTableRef(target.Cast<SelectNode>().from_table, placeholder, node);
	}
	if (target.type == QueryNodeType::SET_OPERATION_NODE) {
		for (auto &child : target.Cast<SetOperationNode>().children) {
			if (SpliceQueryNode(*child, placeholder, node)) {
				return true;
			}
		}
	}
	return false;
}

static unique_ptr<SQLStatement> LowerCompositeQuery(const GqlCompositeQueryStatement &composite,
                                                    ParserOptions &options);

//! Rows a query reads that no query before it returns.
struct GqlQueryInput {
	shared_ptr<SQLStatement> rows;
	vector<pair<string, GqlType>> columns;
};

//! Binds a MATCH statement, first lowering the query a NEXT statement reads.
static vector<GqlLogicalPlan> BindQueryPlans(const GqlMatchStatement &match, ParserOptions &options,
                                             const GqlQueryInput *input = nullptr);

//! Lowers a query statement and reports its result columns.
static unique_ptr<SQLStatement> LowerQueryStatement(const GqlStatement &statement, ParserOptions &options,
                                                    vector<pair<string, GqlType>> &columns,
                                                    vector<GqlColumnSource> *sources = nullptr) {
	if (statement.type == GqlStatementType::COMPOSITE_QUERY) {
		auto &composite = statement.Cast<GqlCompositeQueryStatement>();
		columns =
		    GqlBinder::ResultColumns(BindQueryPlans(composite.branches[0]->Cast<GqlMatchStatement>(), options)[0]);
		return LowerCompositeQuery(composite, options);
	}
	auto plans = BindQueryPlans(statement.Cast<GqlMatchStatement>(), options);
	columns = GqlBinder::ResultColumns(plans[0]);
	return GqlLowerSelect(std::move(plans), sources);
}

static unique_ptr<SelectStatement> AsSelectStatement(unique_ptr<QueryNode> node) {
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	return statement;
}

//! The edge types of the graph a statement reads, which decide what directed and undirected edge patterns match.
static GqlEdgeTypes ReadEdgeTypes(ParserOptions &options) {
	GqlEdgeTypes result;
	if (options.context) {
		auto graph_name = GqlGetSelectedGraph(*options.context);
		result.undirected = GqlEdgeTypeDirections(*options.context, graph_name);
		if (!graph_name.empty()) {
			try {
				GqlTableGraphBinding binding;
				if (GqlTryLoadTableGraph(*options.context, graph_name, binding) &&
				    binding.vertex.IsPartitionedManaged() && binding.edge.IsPartitionedManaged()) {
					result.vertex_partitions.reserve(binding.vertex.managed_partitions.size());
					for (const auto &vp : binding.vertex.managed_partitions) {
						result.vertex_partitions.push_back({vp.element_table_id, vp.static_labels});
					}
					for (const auto &ep : binding.edge.managed_partitions) {
						if (ep.static_labels.size() == 1 && ep.source_table_id != 0 && ep.target_table_id != 0) {
							result.edge_partition_endpoints[ep.static_labels[0]].push_back(
							    {ep.source_table_id, ep.target_table_id});
						}
					}
				}
			} catch (...) {
				// Leave partition metadata empty when the catalog or graph is not yet available.
			}
		}
	}
	return result;
}

static void CollectReferencedVariables(const shared_ptr<GqlExpression> &expression, unordered_set<string> &names) {
	if (!expression) {
		return;
	}
	if (!expression->variable.value.empty()) {
		names.insert(expression->variable.value);
	}
	CollectReferencedVariables(expression->left, names);
	CollectReferencedVariables(expression->right, names);
	for (const auto &argument : expression->arguments) {
		CollectReferencedVariables(argument, names);
	}
}

//! The variables an EXISTS body names in its patterns and predicates. Over-approximates: a body
//! variable that shadows nothing is harmless because only names of incoming columns are kept.
static unordered_set<string> ExistsBodyVariables(const GqlMatchStatement &body) {
	unordered_set<string> names;
	for (const auto &pattern : body.patterns) {
		if (!pattern.variable.value.empty()) {
			names.insert(pattern.variable.value);
		}
		for (const auto &element : pattern.elements) {
			if (!element.variable.value.empty()) {
				names.insert(element.variable.value);
			}
			CollectReferencedVariables(element.label_expression, names);
		}
	}
	for (const auto &predicate : body.predicates) {
		CollectReferencedVariables(predicate, names);
	}
	for (const auto &projection : body.projections) {
		CollectReferencedVariables(projection.expression, names);
	}
	return names;
}

//! An EXISTS predicate's body: one linear query of patterns and predicates that returns only its
//! match count (see GqlTransformer::TransformExists), so ExistsBodyVariables sees every name in it.
static bool IsExistsBody(const GqlInlineCall &call) {
	if (call.optional || call.has_scope || !call.body || call.body->type != GqlStatementType::MATCH) {
		return false;
	}
	const auto &body = call.body->Cast<GqlMatchStatement>();
	if (body.projections.size() != 1 || !StringUtil::StartsWith(body.projections[0].alias.value, "__gql_exists_")) {
		return false;
	}
	const auto &count = body.projections[0].expression;
	if (!count || count->type != GqlExpressionType::FUNCTION || !count->aggregate) {
		return false;
	}
	return !body.previous && !body.input_call && body.let_bindings.empty() && body.for_items.empty() &&
	       body.procedure_calls.empty() && body.inline_calls.empty() && body.mutations.empty() && !body.insertion &&
	       !body.has_mutation && body.order_by.empty() && body.group_by_variables.empty() && !body.distinct &&
	       !body.has_offset && !body.has_limit && !body.return_all;
}

//! An EXISTS body with no OPTIONAL MATCH or quantified/shortest paths, which depend on incoming
//! bindings being pre-anchored.
static bool IsPlainExistsBody(const GqlInlineCall &call) {
	if (!IsExistsBody(call)) {
		return false;
	}
	for (const auto &pattern : call.body->Cast<GqlMatchStatement>().patterns) {
		if (pattern.optional) {
			return false;
		}
		for (const auto &element : pattern.elements) {
			if (element.quantified || element.shortest != 0) {
				return false;
			}
		}
	}
	return true;
}

static unique_ptr<ParsedExpression> ElementKey(const string &table, const string &column, GqlTypeId type) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(make_uniq<ColumnRefExpression>(Identifier(column), Identifier(table)));
	arguments.push_back(ConstantExpression::FromValue(Value(type == GqlTypeId::NODE ? "vertex_id" : "edge_id")));
	return make_uniq<FunctionExpression>("struct_extract", std::move(arguments));
}

//! EXISTS as a LEFT JOIN against distinct element-id keys instead of a lateral call per incoming
//! row. The body binds the referenced incoming node/edge variables afresh, returns their distinct
//! element ids, and left-joins back on those ids:
//!
//!   SELECT outer.*, CASE WHEN body.__gql_exists_present IS NOT NULL THEN 1 ELSE 0 END
//!   FROM (<previous rows with extracted key ids>) outer
//!   LEFT JOIN (SELECT DISTINCT k1, ..., 1 AS __gql_exists_present FROM body) body ON ids
//!
//! Avoiding both a lateral call over element structs and a correlated scalar count(*) subquery
//! prevents DuckDB from materializing and grouping the entire outer stream in LEFT_DELIM_JOIN.
//! Returns null when the call is not a plain EXISTS over incoming nodes and edges.
static unique_ptr<SQLStatement> TryLowerExistsCall(const GqlInlineCall &call, unique_ptr<SQLStatement> &outer,
                                                   const vector<pair<string, GqlType>> &outer_columns,
                                                   ParserOptions &options, vector<pair<string, GqlType>> &columns) {
	if (!outer || !IsPlainExistsBody(call)) {
		return nullptr;
	}
	const auto &body_match = call.body->Cast<GqlMatchStatement>();
	auto referenced = ExistsBodyVariables(body_match);
	vector<idx_t> keys;
	for (idx_t column = 0; column < outer_columns.size(); column++) {
		const auto &name = outer_columns[column].first;
		if (StringUtil::StartsWith(name, "__gql_") || referenced.find(name) == referenced.end()) {
			continue;
		}
		auto type = outer_columns[column].second.id;
		if (type != GqlTypeId::NODE && type != GqlTypeId::EDGE) {
			return nullptr;
		}
		// Every pattern occurrence of this variable in the body must have the same element kind
		// (node vs edge) as the incoming column, and it must actually appear in a pattern.
		const auto expected_kind =
		    type == GqlTypeId::NODE ? GqlPatternElementType::VERTEX : GqlPatternElementType::EDGE;
		bool matched_in_pattern = false;
		for (const auto &pattern : body_match.patterns) {
			if (pattern.variable.value == name) {
				return nullptr;
			}
			for (const auto &element : pattern.elements) {
				if (element.variable.value == name) {
					if (element.type != expected_kind) {
						return nullptr;
					}
					matched_in_pattern = true;
				}
			}
		}
		if (!matched_in_pattern) {
			return nullptr;
		}
		keys.push_back(column);
	}
	if (keys.empty()) {
		return nullptr;
	}

	const string outer_alias = "__gql_call_outer";
	auto outer_column = [&](idx_t column) {
		return "__gql_outer_" + to_string(column);
	};

	// Fast path: single-edge existence probe `(v0)-[e]->(v1)` (or `<-` / `-`) between two
	// incoming outer nodes with no extra filters, lowered directly to a vectorized CSR probe
	// instead of materializing `SELECT DISTINCT` + a full-table LEFT/ANTI hash join.
	if (options.context && body_match.predicates.empty() && body_match.patterns.size() == 1 &&
	    body_match.patterns[0].elements.size() == 3) {
		const auto &elems = body_match.patterns[0].elements;
		const auto &v0 = elems[0];
		const auto &e = elems[1];
		const auto &v1 = elems[2];
		const bool simple_direction = e.edge_direction == GqlEdgeDirection::RIGHT ||
		                              e.edge_direction == GqlEdgeDirection::LEFT ||
		                              e.edge_direction == GqlEdgeDirection::ANY;
		if (v0.type == GqlPatternElementType::VERTEX && e.type == GqlPatternElementType::EDGE &&
		    v1.type == GqlPatternElementType::VERTEX && simple_direction && v0.labels.empty() && !v0.label_expression &&
		    v1.labels.empty() && !v1.label_expression && e.labels.size() <= 1 && !e.label_expression &&
		    !v0.variable.IsEmpty() && !v1.variable.IsEmpty()) {
			idx_t v0_col = DConstants::INVALID_INDEX;
			idx_t v1_col = DConstants::INVALID_INDEX;
			for (auto key : keys) {
				if (outer_columns[key].second.id != GqlTypeId::NODE) {
					continue;
				}
				if (outer_columns[key].first == v0.variable.value) {
					v0_col = key;
				}
				if (outer_columns[key].first == v1.variable.value) {
					v1_col = key;
				}
			}
			const idx_t expected_keys = v0_col == v1_col ? 1 : 2;
			if (v0_col != DConstants::INVALID_INDEX && v1_col != DConstants::INVALID_INDEX &&
			    keys.size() == expected_keys) {
				bool direction_compatible = true;
				if (e.edge_direction != GqlEdgeDirection::ANY) {
					auto edge_types = ReadEdgeTypes(options);
					if (e.labels.size() == 1) {
						auto it = edge_types.undirected.find(e.labels[0].value);
						if (it != edge_types.undirected.end() && it->second) {
							direction_compatible = false;
						}
					} else {
						for (const auto &entry : edge_types.undirected) {
							if (entry.second) {
								direction_compatible = false;
								break;
							}
						}
					}
				}
				auto graph_name = GqlGetSelectedGraph(*options.context);
				auto snapshot = direction_compatible && !graph_name.empty()
				                    ? GqlTryGetCsrSnapshot(*options.context, graph_name)
				                    : nullptr;
				// The outer rows are unknown here, and may be every vertex.
				if (snapshot && GqlCsrFitsMemory(*options.context, *snapshot)) {
					const string direction = e.edge_direction == GqlEdgeDirection::RIGHT  ? "out"
					                         : e.edge_direction == GqlEdgeDirection::LEFT ? "in"
					                                                                      : "any";
					const string edge_label = e.labels.empty() ? string() : e.labels[0].value;
					const string incoming_alias = "__gql_exists_incoming";
					auto incoming = make_uniq<SubqueryRef>(
					    unique_ptr_cast<SQLStatement, SelectStatement>(std::move(outer)), Identifier(incoming_alias));
					for (idx_t column = 0; column < outer_columns.size(); column++) {
						incoming->column_name_alias.emplace_back(outer_column(column));
					}
					vector<unique_ptr<ParsedExpression>> probe_args;
					probe_args.push_back(ConstantExpression::FromValue(Value(graph_name)));
					probe_args.push_back(ElementKey(incoming_alias, outer_column(v0_col), GqlTypeId::NODE));
					probe_args.push_back(ElementKey(incoming_alias, outer_column(v1_col), GqlTypeId::NODE));
					probe_args.push_back(ConstantExpression::FromValue(Value(edge_label)));
					probe_args.push_back(ConstantExpression::FromValue(Value(direction)));
					auto has_edge = make_uniq<FunctionExpression>("gql_csr_has_edge", std::move(probe_args));

					auto count = make_uniq<CaseExpression>();
					CaseCheck check;
					check.when_expr = std::move(has_edge);
					check.then_expr = ConstantExpression::FromValue(Value::BIGINT(1));
					count->CaseChecksMutable().push_back(std::move(check));
					count->ElseMutable() = ConstantExpression::FromValue(Value::BIGINT(0));

					auto probed = make_uniq<SelectNode>();
					for (idx_t column = 0; column < outer_columns.size(); column++) {
						probed->select_list.push_back(make_uniq<ColumnRefExpression>(Identifier(outer_column(column)),
						                                                             Identifier(incoming_alias)));
					}
					probed->select_list.push_back(std::move(count));
					probed->from_table = std::move(incoming);

					pair<string, GqlType> count_column {body_match.projections[0].alias.value,
					                                    {GqlTypeId::INTEGER, false}};
					columns = outer_columns;
					columns.push_back(count_column);
					return AsSelectStatement(std::move(probed));
				}
			}
		}
	}

	// The body on its own, its key variables bound afresh: RETURN element_id(k1), ... per match.
	// Matching a key afresh and keeping the matches with its incoming id equals matching it bound,
	// since an element is its id; label tests and property predicates on it still apply.
	auto unbound = make_shared_ptr<GqlMatchStatement>(body_match);
	auto count_projection = unbound->projections[0];
	unbound->projections.clear();
	pair<string, GqlType> count_column {count_projection.alias.value, {GqlTypeId::INTEGER, false}};
	for (idx_t index = 0; index < keys.size(); index++) {
		GqlProjection projection;
		projection.expression = make_shared_ptr<GqlExpression>();
		projection.expression->type = GqlExpressionType::ELEMENT_ID;
		projection.expression->source = count_projection.source;
		projection.expression->left = make_shared_ptr<GqlExpression>();
		projection.expression->left->type = GqlExpressionType::VARIABLE_REFERENCE;
		projection.expression->left->variable.value = outer_columns[keys[index]].first;
		projection.expression->left->source = count_projection.source;
		projection.alias.value = "__gql_exists_key_" + to_string(index);
		projection.source = count_projection.source;
		unbound->projections.push_back(std::move(projection));
	}

	vector<pair<string, GqlType>> body_columns;
	unique_ptr<SQLStatement> body;
	try {
		GqlBinder binder;
		binder.SetEdgeTypes(ReadEdgeTypes(options));
		auto plans = binder.BindAlternatives(*unbound);
		body_columns = GqlBinder::ResultColumns(plans[0]);
		if (body_columns.size() != keys.size()) {
			return nullptr;
		}
		body = GqlLowerSelect(std::move(plans));
	} catch (std::exception &) {
		// This form is an optimization; anything it cannot bind keeps the lateral call.
		return nullptr;
	}

	// LEFT JOIN (SELECT DISTINCT k1, ..., 1 AS __gql_exists_present FROM body) ON ids:
	// avoids LEFT_DELIM_JOIN materializing and grouping the entire outer stream, lets DuckDB
	// build a compact id hash table on the body, and turns NOT EXISTS / EXISTS filters into
	// direct ANTI / SEMI hash joins.
	auto body_rows = make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(body)),
	                                        Identifier("__gql_exists_raw"));
	for (idx_t column = 0; column < body_columns.size(); column++) {
		body_rows->column_name_alias.emplace_back("__gql_body_" + to_string(column));
	}
	auto distinct_body = make_uniq<SelectNode>();
	distinct_body->from_table = std::move(body_rows);
	distinct_body->modifiers.push_back(make_uniq<DistinctModifier>());
	for (idx_t index = 0; index < keys.size(); index++) {
		distinct_body->select_list.push_back(make_uniq<ColumnRefExpression>(
		    Identifier("__gql_body_" + to_string(index)), Identifier("__gql_exists_raw")));
	}
	auto present_literal = ConstantExpression::FromValue(Value::BIGINT(1));
	present_literal->SetAlias(Identifier("__gql_exists_present"));
	distinct_body->select_list.push_back(std::move(present_literal));

	auto right_ref =
	    make_uniq<SubqueryRef>(AsSelectStatement(std::move(distinct_body)), Identifier("__gql_exists_body"));

	// The incoming rows with each key's id as a column of its own, which the join correlates on.
	auto with_ids = make_uniq<SelectNode>();
	with_ids->select_list.push_back(make_uniq<StarExpression>());
	auto incoming = make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(outer)),
	                                       Identifier("__gql_exists_incoming"));
	for (idx_t column = 0; column < outer_columns.size(); column++) {
		incoming->column_name_alias.emplace_back(outer_column(column));
	}
	with_ids->from_table = std::move(incoming);
	for (idx_t index = 0; index < keys.size(); index++) {
		auto id = ElementKey("__gql_exists_incoming", outer_column(keys[index]), outer_columns[keys[index]].second.id);
		id->SetAlias(Identifier("__gql_exists_id_" + to_string(index)));
		with_ids->select_list.push_back(std::move(id));
	}

	auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
	join->type = JoinType::LEFT;
	join->left = make_uniq<SubqueryRef>(AsSelectStatement(std::move(with_ids)), Identifier(outer_alias));
	join->right = std::move(right_ref);
	unique_ptr<ParsedExpression> condition;
	for (idx_t index = 0; index < keys.size(); index++) {
		unique_ptr<ParsedExpression> equal = make_uniq<ComparisonExpression>(
		    ExpressionType::COMPARE_EQUAL,
		    make_uniq<ColumnRefExpression>(Identifier("__gql_exists_id_" + to_string(index)), Identifier(outer_alias)),
		    make_uniq<ColumnRefExpression>(Identifier("__gql_body_" + to_string(index)),
		                                   Identifier("__gql_exists_body")));
		if (condition) {
			condition = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(condition),
			                                             std::move(equal));
		} else {
			condition = std::move(equal);
		}
	}
	join->condition = std::move(condition);

	auto present_not_null = make_uniq<OperatorExpression>(
	    ExpressionType::OPERATOR_IS_NOT_NULL,
	    make_uniq<ColumnRefExpression>(Identifier("__gql_exists_present"), Identifier("__gql_exists_body")));
	auto count = make_uniq<CaseExpression>();
	CaseCheck check;
	check.when_expr = std::move(present_not_null);
	check.then_expr = ConstantExpression::FromValue(Value::BIGINT(1));
	count->CaseChecksMutable().push_back(std::move(check));
	count->ElseMutable() = ConstantExpression::FromValue(Value::BIGINT(0));

	auto joined = make_uniq<SelectNode>();
	for (idx_t column = 0; column < outer_columns.size(); column++) {
		joined->select_list.push_back(
		    make_uniq<ColumnRefExpression>(Identifier(outer_column(column)), Identifier(outer_alias)));
	}
	joined->select_list.push_back(std::move(count));
	joined->from_table = std::move(join);

	columns = outer_columns;
	columns.push_back(count_column);
	return AsSelectStatement(std::move(joined));
}

//! The rows a statement after an inline call reads: each previous row joined with the rows
//! the call's body yields for it. The body sees the imported variables through one
//! correlated row, so DuckDB runs it as a lateral join.
static unique_ptr<SQLStatement> LowerInlineCallInput(const GqlMatchStatement &match, ParserOptions &options,
                                                     vector<pair<string, GqlType>> &columns,
                                                     vector<GqlColumnSource> &sources) {
	const auto &call = *match.input_call;
	vector<pair<string, GqlType>> outer_columns;
	unique_ptr<SQLStatement> outer;
	if (match.previous) {
		// The previous rows' columns come first; the call may repeat a row, never add a value.
		outer = LowerQueryStatement(*match.previous, options, outer_columns, &sources);
	}
	vector<idx_t> imported;
	if (call.has_scope) {
		for (const auto &name : call.scope) {
			idx_t column = 0;
			while (column < outer_columns.size() && outer_columns[column].first != name.value) {
				column++;
			}
			if (column == outer_columns.size()) {
				throw BinderException("GQL inline procedure call imports '%s', which is not defined", name.value);
			}
			imported.push_back(column);
		}
	} else {
		// An EXISTS body runs once per distinct combination of what it imports, so it imports only
		// the variables it names.
		const bool names_known = IsExistsBody(call);
		auto referenced =
		    names_known ? ExistsBodyVariables(call.body->Cast<GqlMatchStatement>()) : unordered_set<string>();
		for (idx_t column = 0; column < outer_columns.size(); column++) {
			if (!names_known || referenced.find(outer_columns[column].first) != referenced.end()) {
				imported.push_back(column);
			}
		}
	}

	if (auto exists = TryLowerExistsCall(call, outer, outer_columns, options, columns)) {
		return exists;
	}

	vector<pair<string, GqlType>> body_columns;
	unique_ptr<SQLStatement> body;
	if (imported.empty()) {
		body = LowerQueryStatement(*call.body, options, body_columns);
	} else {
		if (call.body->type != GqlStatementType::MATCH) {
			throw NotImplementedException("GQL inline procedure body that imports variables must be one linear query");
		}
		auto &body_match = call.body->Cast<GqlMatchStatement>();
		if (body_match.previous || body_match.input_call) {
			throw NotImplementedException("GQL inline procedure body with NEXT or inline calls that imports variables");
		}
		GqlQueryInput input;
		auto row = make_uniq<SelectNode>();
		row->from_table = make_uniq<EmptyTableRef>();
		for (auto column : imported) {
			input.columns.push_back(outer_columns[column]);
			row->select_list.push_back(make_uniq<ColumnRefExpression>(Identifier("__gql_outer_" + to_string(column)),
			                                                          Identifier("__gql_call_outer")));
		}
		input.rows = AsSelectStatement(std::move(row));
		auto plans = BindQueryPlans(body_match, options, &input);
		body_columns = GqlBinder::ResultColumns(plans[0]);
		body = GqlLowerSelect(std::move(plans));
	}
	if (!outer && !call.optional) {
		columns = std::move(body_columns);
		return body;
	}
	// OPTIONAL CALL keeps its one incoming row even when the body yields none.
	const bool unit_outer = !outer;
	if (unit_outer) {
		auto row = make_uniq<SelectNode>();
		row->from_table = make_uniq<EmptyTableRef>();
		row->select_list.push_back(ConstantExpression::FromValue(Value::INTEGER(1)));
		outer = AsSelectStatement(std::move(row));
	}

	columns = outer_columns;
	for (const auto &column : body_columns) {
		for (const auto &existing : outer_columns) {
			if (existing.first == column.first) {
				throw BinderException("GQL inline procedure call returns '%s', which is already defined", column.first);
			}
		}
		columns.push_back(column);
	}
	auto outer_rows = make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(outer)),
	                                         Identifier("__gql_call_outer"));
	for (idx_t column = 0; column < outer_columns.size(); column++) {
		outer_rows->column_name_alias.emplace_back("__gql_outer_" + to_string(column));
	}
	if (unit_outer) {
		outer_rows->column_name_alias.emplace_back("__gql_outer_row");
	}
	auto body_rows = make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(body)),
	                                        Identifier("__gql_call_body"));
	for (idx_t column = 0; column < body_columns.size(); column++) {
		body_rows->column_name_alias.emplace_back("__gql_body_" + to_string(column));
	}
	auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
	join->type = call.optional ? JoinType::LEFT : JoinType::INNER;
	join->left = std::move(outer_rows);
	join->right = std::move(body_rows);
	join->condition = ConstantExpression::FromValue(Value::BOOLEAN(true));
	auto joined = make_uniq<SelectNode>();
	if (unit_outer) {
		joined->select_list.push_back(make_uniq<StarExpression>(Identifier("__gql_call_body")));
	} else {
		joined->select_list.push_back(make_uniq<StarExpression>());
	}
	joined->from_table = std::move(join);
	return AsSelectStatement(std::move(joined));
}

static vector<GqlLogicalPlan> BindQueryPlans(const GqlMatchStatement &match, ParserOptions &options,
                                             const GqlQueryInput *input) {
	if (auto split = GqlSplitVaryingOptional(match, input != nullptr)) {
		return BindQueryPlans(*split, options, input);
	}
	if (options.context && !input) {
		if (auto stages = GqlAggregateEarly(*options.context, match)) {
			try {
				return BindQueryPlans(*stages, options);
			} catch (const std::exception &) {
				// The query as written either binds or says what is wrong with it.
			}
		}
	}
	GqlBinder binder;
	binder.SetEdgeTypes(ReadEdgeTypes(options));
	shared_ptr<SQLStatement> previous;
	shared_ptr<vector<GqlLogicalPlan>> previous_plans;
	vector<GqlColumnSource> sources;
	if (match.input_call) {
		vector<pair<string, GqlType>> columns;
		previous = LowerInlineCallInput(match, options, columns, sources);
		binder.SetInputColumns(std::move(columns));
	} else if (match.previous && match.previous->type == GqlStatementType::MATCH) {
		auto plans = BindQueryPlans(match.previous->Cast<GqlMatchStatement>(), options, input);
		binder.SetInputColumns(GqlBinder::ResultColumns(plans[0]));
		previous_plans = make_shared_ptr<vector<GqlLogicalPlan>>(std::move(plans));
	} else if (match.previous) {
		vector<pair<string, GqlType>> columns;
		previous = LowerQueryStatement(*match.previous, options, columns, &sources);
		binder.SetInputColumns(std::move(columns));
	} else if (input) {
		previous = input->rows;
		binder.SetInputColumns(input->columns);
	}
	auto plans = binder.BindAlternatives(match);
	for (auto &plan : plans) {
		if (previous_plans) {
			plan.for_lowering->previous_plans = previous_plans;
		}
		if (previous) {
			plan.for_lowering->previous = previous;
			plan.for_lowering->next_sources = sources;
		}
	}
	return plans;
}

//! Lowers each linear query and combines them left to right. OTHERWISE keeps the left
//! result when it has rows and the right result otherwise, evaluating each once.
static unique_ptr<SQLStatement> LowerCompositeQuery(const GqlCompositeQueryStatement &composite,
                                                    ParserOptions &options) {
	unique_ptr<QueryNode> result;
	for (idx_t index = 0; index < composite.branches.size(); index++) {
		auto plans = BindQueryPlans(composite.branches[index]->Cast<GqlMatchStatement>(), options);
		auto lowered = GqlLowerSelect(std::move(plans));
		auto node = WrapQueryNode(std::move(lowered->Cast<SelectStatement>().node), "__gql_branch_" + to_string(index));
		if (!result) {
			result = std::move(node);
			continue;
		}
		auto conjunction = composite.conjunctions[index - 1];
		if (conjunction == GqlQueryConjunction::OTHERWISE) {
			Parser parser(options);
			parser.ParseQuery("SELECT * EXCLUDE (__gql_otherwise_branch) FROM (SELECT *, 0 AS __gql_otherwise_branch "
			                  "FROM __gql_otherwise_left UNION ALL SELECT *, 1 AS __gql_otherwise_branch FROM "
			                  "__gql_otherwise_right) __gql_otherwise QUALIFY __gql_otherwise_branch = "
			                  "min(__gql_otherwise_branch) OVER ()");
			auto combined = std::move(parser.statements[0]->Cast<SelectStatement>().node);
			if (!SpliceQueryNode(*combined, "__gql_otherwise_left", result) ||
			    !SpliceQueryNode(*combined, "__gql_otherwise_right", node)) {
				throw InternalException("Invalid GQL OTHERWISE template");
			}
			result = std::move(combined);
			continue;
		}
		auto set_operation = make_uniq<SetOperationNode>();
		set_operation->setop_type = conjunction == GqlQueryConjunction::UNION    ? SetOperationType::UNION
		                            : conjunction == GqlQueryConjunction::EXCEPT ? SetOperationType::EXCEPT
		                                                                         : SetOperationType::INTERSECT;
		set_operation->setop_all = composite.all[index - 1];
		set_operation->children.push_back(std::move(result));
		set_operation->children.push_back(std::move(node));
		result = std::move(set_operation);
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(result);
	return std::move(statement);
}

//! Writes a session parameter's value as a GQL literal.
static string SessionValueLiteral(const Value &value) {
	if (value.IsNull()) {
		return "NULL";
	}
	switch (value.type().id()) {
	case LogicalTypeId::BOOLEAN:
		return value.GetValue<bool>() ? "TRUE" : "FALSE";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::DECIMAL:
		return value.ToString();
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		auto number = value.GetValue<double>();
		if (std::isnan(number) || std::isinf(number)) {
			break;
		}
		// An approximate numeric literal has an exponent; 7.0 alone would be exact.
		auto text = value.ToString();
		if (text.find_first_of("eE") == string::npos) {
			text += "E0";
		}
		return text;
	}
	case LogicalTypeId::VARCHAR:
		return "'" + StringUtil::Replace(value.GetValue<string>(), "'", "''") + "'";
	case LogicalTypeId::LIST: {
		vector<string> elements;
		for (const auto &element : ListValue::GetChildren(value)) {
			elements.push_back(SessionValueLiteral(element));
		}
		return "[" + StringUtil::Join(elements, ", ") + "]";
	}
	default:
		break;
	}
	throw NotImplementedException("GQL session parameter values of type %s are not supported", value.type().ToString());
}

//! Replaces each $name that names a session parameter with its value. A SESSION command's
//! own parameter, the first one it names, is the target and keeps its name.
static string SubstituteSessionParameters(const string &query, const unordered_map<string, Value> &parameters) {
	if (parameters.empty() || query.find('$') == string::npos) {
		return query;
	}
	bool skip_target = StartsWithGqlKeywords(query, {"SESSION"});
	string result;
	char quote = '\0';
	for (idx_t index = 0; index < query.size(); index++) {
		auto character = query[index];
		auto next = index + 1 < query.size() ? query[index + 1] : '\0';
		if (quote) {
			result += character;
			if (character == quote) {
				quote = '\0';
			}
			continue;
		}
		if (character == '\'' || character == '"' || character == '`') {
			quote = character;
			result += character;
			continue;
		}
		if (character == '-' && next == '-') {
			auto end = query.find('\n', index);
			end = end == string::npos ? query.size() : end;
			result += query.substr(index, end - index);
			index = end - 1;
			continue;
		}
		if (character == '/' && next == '*') {
			auto end = query.find("*/", index + 2);
			end = end == string::npos ? query.size() : end + 2;
			result += query.substr(index, end - index);
			index = end - 1;
			continue;
		}
		if (character != '$' || next == '$') {
			result += character;
			continue;
		}
		auto end = index + 1;
		while (end < query.size() && (std::isalnum(static_cast<unsigned char>(query[end])) || query[end] == '_')) {
			end++;
		}
		auto name = query.substr(index + 1, end - index - 1);
		auto entry = parameters.find(name);
		if (name.empty() || skip_target || entry == parameters.end()) {
			skip_target = skip_target && name.empty();
			result += query.substr(index, end - index);
		} else {
			result += "(" + SessionValueLiteral(entry->second) + ")";
		}
		index = end - 1;
	}
	return result;
}

ParserOverrideResult GqlParserOverride(ParserExtensionInfo *, const string &query, ParserOptions &options) {
	auto queries = SplitGqlOverrideQueries(query);
	if (queries.size() > 1) {
		try {
			vector<unique_ptr<SQLStatement>> statements;
			for (const auto &single_query : queries) {
				Parser parser(options);
				parser.ParseQuery(single_query);
				for (auto &statement : parser.statements) {
					statements.push_back(std::move(statement));
				}
			}
			return ParserOverrideResult(std::move(statements));
		} catch (std::exception &error) {
			throw;
		}
	}

	// These prefixes also name valid SQL commands on a table called "graph", or SQL WITH CTEs.
	// Preserve native SQL dispatch before claiming the raw query as GQL/Cypher.
	const bool cypher_dialect = IsCypherDialect(options);
	if (StartsWithGqlKeywords(query, {"ANALYZE", "GRAPH"}) || StartsWithGqlKeywords(query, {"COPY", "GRAPH"}) ||
	    StartsWithGqlSelect(query) || (cypher_dialect && StartsWithGqlKeywords(query, {"WITH"}))) {
		try {
			auto parser = Parser::GetBuiltinParser();
			parser.ParseQuery(query);
			return ParserOverrideResult();
		} catch (const ParserException &) {
			// A graph lifecycle command or Cypher WITH query failed SQL parsing; continue to graph parser.
		}
	}

	try {
		GqlExplainInput explain;
		if (TryParseGqlExplain(query, options, explain)) {
			auto lowered = GqlParserOverride(nullptr, explain.query, options);
			if (lowered.type != ParserExtensionResultType::PARSE_SUCCESSFUL) {
				return lowered;
			}
			if (lowered.statements.size() != 1 || lowered.statements[0]->type != StatementType::SELECT_STATEMENT) {
				throw NotImplementedException("DuckGQL EXPLAIN requires one read-only query");
			}
			vector<unique_ptr<SQLStatement>> statements;
			auto named_parameters = lowered.statements[0]->named_param_map;
			auto statement =
			    make_uniq<ExplainStatement>(std::move(lowered.statements[0]), explain.type, explain.format);
			statement->named_param_map = std::move(named_parameters);
			statement->query = query;
			statement->stmt_location = QueryLocation(0, query.size());
			statements.push_back(std::move(statement));
			return ParserOverrideResult(std::move(statements));
		}
	} catch (std::exception &error) {
		throw;
	}

	string rewritten;
	if (RewriteAlgorithmCall(query, rewritten)) {
		Parser parser(options);
		parser.ParseQuery(rewritten);
		for (auto &statement : parser.statements) {
			statement->query = query;
			statement->stmt_location = QueryLocation(0, query.size());
		}
		return ParserOverrideResult(std::move(parser.statements));
	}
	string cypher_query;
	const bool explicit_cypher = StartsWithCypherPrefix(query, cypher_query);
	const bool use_cypher = explicit_cypher || (cypher_dialect && StartsWithCypherCommand(query));
	if (!use_cypher && !StartsWithGqlCommand(query)) {
		return ParserOverrideResult();
	}
	const string &parse_input = explicit_cypher ? cypher_query : query;
	auto substituted = options.context
	                       ? SubstituteSessionParameters(parse_input, GqlGetSessionParameters(*options.context))
	                       : parse_input;
	auto parsed = use_cypher ? CypherParse(substituted) : GqlParse(nullptr, substituted);
	if (parsed.type == ParserExtensionResultType::DISPLAY_EXTENSION_ERROR) {
		throw ParserException::SyntaxError(parse_input, parsed.error, parsed.error_location);
	}
	if (parsed.type != ParserExtensionResultType::PARSE_SUCCESSFUL) {
		return ParserOverrideResult();
	}
	auto gql_ptr = dynamic_cast<GqlParseData *>(parsed.parse_data.get());
	if (!gql_ptr || !gql_ptr->statement) {
		return ParserOverrideResult();
	}

	// USE focuses this statement on a graph. Lowering reads the focused graph, and a
	// leading gql_focus_graph statement focuses the lowered statements as they run.
	string focus_graph;
	unique_ptr<GqlGraphFocus> lowering_focus;
	if (!gql_ptr->statement->use_graph.IsEmpty()) {
		if (!options.context) {
			throw NotImplementedException("GQL USE requires a client context");
		}
		auto &focused = *gql_ptr->statement;
		auto base_schema = GqlStatementSchema(*options.context, focused.at_schema, focused.has_at_schema);
		focus_graph = GqlCatalogObjectName(GqlResolveSchemaPath(base_schema, focused.use_graph.schema),
		                                   focused.use_graph.name.value);
		// A graph created earlier in the same batch does not exist yet while it is parsed;
		// gql_focus_graph checks again when the statements run.
		if (GqlGraphExists(*options.context, focus_graph)) {
			lowering_focus = make_uniq<GqlGraphFocus>(*options.context, focus_graph);
		}
	}
	auto focus = [&](vector<unique_ptr<SQLStatement>> statements) {
		if (focus_graph.empty()) {
			return ParserOverrideResult(std::move(statements));
		}
		// The focus statement returns no rows, so the statement's own result stays its result.
		auto table = GqlQuoteIdentifier("_gql_focus_" +
		                                StringUtil::Replace(UUID::ToString(UUID::GenerateRandomUUID()), "-", ""));
		Parser parser(options);
		parser.ParseQuery("CREATE TEMP TABLE " + table + " AS SELECT success FROM gql_focus_graph(" +
		                  GqlQuoteLiteral(focus_graph) + ", " + to_string(statements.size()) +
		                  "::UBIGINT); DROP TABLE temp.main." + table);
		for (idx_t index = parser.statements.size(); index > 0; index--) {
			auto &focus_statement = parser.statements[index - 1];
			focus_statement->query = query;
			focus_statement->stmt_location = QueryLocation(0, query.size());
			statements.insert(statements.begin(), std::move(focus_statement));
		}
		return ParserOverrideResult(std::move(statements));
	};

	try {
		const auto parameter_map = GqlParameterMap(*gql_ptr->statement);
		// Writes to a referenced graph go to its source tables, which only the selected graph names.
		GqlTableGraphBinding referenced_graph;
		const bool writes = gql_ptr->statement->type == GqlStatementType::INSERT ||
		                    gql_ptr->statement->type == GqlStatementType::MERGE ||
		                    (gql_ptr->statement->type == GqlStatementType::MATCH &&
		                     gql_ptr->statement->Cast<GqlMatchStatement>().has_mutation);
		const bool referenced_write =
		    writes && options.context && GqlLoadReferencedWriteGraph(*options.context, referenced_graph);
		GqlTableGraphBinding partitioned_graph;
		const bool partitioned_write = !referenced_write && writes && options.context &&
		                               GqlLoadPartitionedWriteGraph(*options.context, partitioned_graph);
		if (referenced_write && gql_ptr->statement->type == GqlStatementType::MERGE) {
			throw NotImplementedException("MERGE is not supported for referenced graphs");
		}
		if (gql_ptr->statement->type == GqlStatementType::INSERT) {
			auto &insert = gql_ptr->statement->Cast<GqlInsertStatement>();
			auto statements = referenced_write    ? GqlLowerReferencedInsert(referenced_graph, insert)
			                  : partitioned_write ? GqlLowerPartitionedInsert(partitioned_graph, insert)
			                                      : GqlLowerInsert(insert);
			for (auto &statement : statements) {
				statement->query = query;
				statement->stmt_location = QueryLocation(0, query.size());
			}
			return focus(std::move(statements));
		}
		if (gql_ptr->statement->type == GqlStatementType::MERGE) {
			auto &merge = gql_ptr->statement->Cast<GqlMergeStatement>();
			auto statements =
			    partitioned_write ? GqlLowerPartitionedMerge(partitioned_graph, merge) : GqlLowerMerge(merge);
			for (auto &statement : statements) {
				statement->query = query;
				statement->stmt_location = QueryLocation(0, query.size());
			}
			return focus(std::move(statements));
		}
		if (gql_ptr->statement->type == GqlStatementType::CALL) {
			auto &call = gql_ptr->statement->Cast<GqlCallStatement>();
			Parser parser(options);
			parser.ParseQuery(LowerAlgorithmCall(call));
			for (auto &statement : parser.statements) {
				statement->query = query;
				statement->stmt_location = QueryLocation(0, query.size());
			}
			return focus(std::move(parser.statements));
		}
		// The session time zone is DuckDB's TimeZone setting.
		auto type = gql_ptr->statement->type;
		// Resetting every characteristic leaves the time zone alone when there is no TimeZone setting.
		Value time_zone;
		const bool has_time_zone =
		    options.context && options.context->TryGetCurrentSetting(Identifier("TimeZone"), time_zone);
		if (type == GqlStatementType::SESSION_SET_TIME_ZONE || type == GqlStatementType::SESSION_RESET_TIME_ZONE ||
		    (type == GqlStatementType::SESSION_RESET_CHARACTERISTICS && has_time_zone)) {
			Parser parser(options);
			parser.ParseQuery(
			    type == GqlStatementType::SESSION_SET_TIME_ZONE
			        ? "SET TimeZone = " +
			              GqlQuoteLiteral(gql_ptr->statement->Cast<GqlSessionSetTimeZoneStatement>().time_zone)
			        : "RESET TimeZone");
			vector<unique_ptr<SQLStatement>> statements;
			statements.push_back(std::move(parser.statements[0]));
			if (type == GqlStatementType::SESSION_RESET_CHARACTERISTICS) {
				statements.push_back(make_uniq<ExtensionStatement>(GqlParserExtension(), std::move(parsed.parse_data)));
			}
			for (auto &statement : statements) {
				statement->query = query;
				statement->stmt_location = QueryLocation(0, query.size());
			}
			return ParserOverrideResult(std::move(statements));
		}
		if (gql_ptr->statement->type == GqlStatementType::COMPOSITE_QUERY) {
			auto statement = LowerCompositeQuery(gql_ptr->statement->Cast<GqlCompositeQueryStatement>(), options);
			statement->query = query;
			statement->stmt_location = QueryLocation(0, query.size());
			statement->named_param_map = parameter_map;
			vector<unique_ptr<SQLStatement>> statements;
			statements.push_back(std::move(statement));
			return focus(std::move(statements));
		}
		if (gql_ptr->statement->type != GqlStatementType::MATCH) {
			vector<unique_ptr<SQLStatement>> statements;
			auto statement = make_uniq<ExtensionStatement>(GqlParserExtension(), std::move(parsed.parse_data));
			statement->query = query;
			statement->stmt_location = QueryLocation(0, query.size());
			statements.push_back(std::move(statement));
			return focus(std::move(statements));
		}
		auto &match = gql_ptr->statement->Cast<GqlMatchStatement>();
		auto plans = BindQueryPlans(match, options);
		vector<unique_ptr<SQLStatement>> statements;
		if (match.has_mutation) {
			if (referenced_write) {
				statements = match.insertion ? GqlLowerReferencedMatchInsert(referenced_graph, plans)
				                             : GqlLowerReferencedMutation(referenced_graph, plans);
			} else if (partitioned_write) {
				statements = match.insertion ? GqlLowerPartitionedMatchInsert(partitioned_graph, plans)
				                             : GqlLowerPartitionedMutation(partitioned_graph, plans);
			} else {
				statements = match.insertion ? GqlLowerMatchInsert(plans) : GqlLowerMutation(plans);
			}
		} else {
			statements.push_back(GqlLowerSelect(std::move(plans)));
		}
		for (auto &statement : statements) {
			statement->query = query;
			statement->stmt_location = QueryLocation(0, query.size());
			statement->named_param_map = parameter_map;
		}
		return focus(std::move(statements));
	} catch (std::exception &error) {
		throw;
	}
}

GqlParserExtension::GqlParserExtension() : ParserExtension() {
	// Use the raw-query override to preserve GQL whitespace, comments and operators.
	// DuckDB 2.0's parse_function receives only SQL-tokenized input.
	plan_function = GqlPlan;
	parser_override = GqlParserOverride;
	parser_info = make_shared_ptr<GqlParserExtensionInfo>();
}

} // namespace duckdb
