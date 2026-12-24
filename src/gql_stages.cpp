#include "gql_stages.hpp"

#include "duckdb/common/optional_idx.hpp"

namespace duckdb {

//! Some clauses of a query as a query of their own, whose optional stages are numbered from its first MATCH.
static shared_ptr<GqlMatchStatement> CopyClauses(const GqlMatchStatement &source, idx_t begin, idx_t end) {
	auto result = make_shared_ptr<GqlMatchStatement>(source.source);
	optional_idx last_match;
	idx_t optional_stages = 0;
	for (idx_t index = begin; index < end; index++) {
		auto clause = source.clauses[index];
		switch (clause.type) {
		case GqlQueryClauseType::MATCH: {
			clause.optional_stage = clause.optional && last_match.IsValid() ? ++optional_stages : 0;
			auto pattern_begin = result->patterns.size();
			for (idx_t pattern = 0; pattern < clause.pattern_count; pattern++) {
				result->patterns.push_back(source.patterns[clause.pattern_begin + pattern]);
				result->patterns.back().optional_stage = clause.optional_stage;
			}
			clause.pattern_begin = pattern_begin;
			for (auto &predicate : clause.predicate_indices) {
				result->predicates.push_back(source.predicates[predicate]);
				predicate = result->predicates.size() - 1;
			}
			last_match = result->clauses.size();
			break;
		}
		case GqlQueryClauseType::FILTER:
			result->predicates.push_back(source.predicates[clause.predicate_index]);
			clause.predicate_index = result->predicates.size() - 1;
			if (clause.optional_stage > 0 && last_match.IsValid()) {
				// A condition of the OPTIONAL MATCH before it.
				result->clauses[last_match.GetIndex()].predicate_indices.push_back(clause.predicate_index);
				continue;
			}
			break;
		case GqlQueryClauseType::LET: {
			auto let_begin = result->let_bindings.size();
			for (idx_t let = 0; let < clause.let_count; let++) {
				result->let_bindings.push_back(source.let_bindings[clause.let_begin + let]);
			}
			clause.let_begin = let_begin;
			break;
		}
		case GqlQueryClauseType::FOR:
			result->for_items.push_back(source.for_items[clause.for_index]);
			clause.for_index = result->for_items.size() - 1;
			break;
		case GqlQueryClauseType::CALL:
			result->procedure_calls.push_back(source.procedure_calls[clause.procedure_call_index]);
			clause.procedure_call_index = result->procedure_calls.size() - 1;
			break;
		case GqlQueryClauseType::INLINE_CALL:
			result->inline_calls.push_back(source.inline_calls[clause.inline_call_index]);
			clause.inline_call_index = result->inline_calls.size() - 1;
			break;
		case GqlQueryClauseType::RETURN:
			continue;
		}
		result->clauses.push_back(std::move(clause));
	}
	return result;
}

//! The query as two: its clauses before `prefix_end`, which return every visible variable, and those from
//! `suffix_begin` on, which read those rows. An empty prefix without rows to pass on is left out.
static shared_ptr<GqlMatchStatement> SplitQuery(const GqlMatchStatement &query, idx_t prefix_end, idx_t suffix_begin) {
	shared_ptr<GqlMatchStatement> prefix;
	if (prefix_end > 0 || query.previous || query.input_call) {
		prefix = CopyClauses(query, 0, prefix_end);
		prefix->previous = query.previous;
		prefix->previous_yield = query.previous_yield;
		prefix->input_call = query.input_call;
		prefix->return_all = true;
		prefix->return_hidden = true;
		GqlQueryClause return_clause;
		return_clause.type = GqlQueryClauseType::RETURN;
		return_clause.source = query.clauses[prefix_end].source;
		prefix->clauses.push_back(std::move(return_clause));
	}
	auto suffix = CopyClauses(query, suffix_begin, query.clauses.size());
	for (const auto &clause : query.clauses) {
		if (clause.type == GqlQueryClauseType::RETURN) {
			suffix->clauses.push_back(clause);
		}
	}
	suffix->projections = query.projections;
	suffix->order_by = query.order_by;
	suffix->group_by_variables = query.group_by_variables;
	suffix->return_all = query.return_all;
	suffix->return_hidden = query.return_hidden;
	suffix->distinct = query.distinct;
	suffix->has_offset = query.has_offset;
	suffix->has_limit = query.has_limit;
	suffix->offset = query.offset;
	suffix->limit = query.limit;
	suffix->has_mutation = query.has_mutation;
	suffix->mutations = query.mutations;
	suffix->insertion = query.insertion;
	suffix->previous = std::move(prefix);
	return suffix;
}

shared_ptr<GqlStatement> GqlSplitInlineCalls(shared_ptr<GqlMatchStatement> query) {
	idx_t call = 0;
	while (call < query->clauses.size() && query->clauses[call].type != GqlQueryClauseType::INLINE_CALL) {
		call++;
	}
	if (call == query->clauses.size()) {
		return std::move(query);
	}
	auto suffix = SplitQuery(*query, call, call + 1);
	suffix->input_call = make_shared_ptr<GqlInlineCall>(query->inline_calls[query->clauses[call].inline_call_index]);
	return GqlSplitInlineCalls(std::move(suffix));
}

//! Whether an edge pattern of a MATCH may run in either direction or over one of several edge types.
static bool HasVaryingEdge(const GqlMatchStatement &query, const GqlQueryClause &clause) {
	for (idx_t index = 0; index < clause.pattern_count; index++) {
		for (const auto &element : query.patterns[clause.pattern_begin + index].elements) {
			if (element.type == GqlPatternElementType::EDGE &&
			    (element.label_expression || (element.edge_direction != GqlEdgeDirection::LEFT &&
			                                  element.edge_direction != GqlEdgeDirection::RIGHT))) {
				return true;
			}
		}
	}
	return false;
}

shared_ptr<GqlMatchStatement> GqlSplitVaryingOptional(const GqlMatchStatement &query, bool has_input) {
	const auto &clauses = query.clauses;
	idx_t optional = 0;
	while (optional < clauses.size() && !(clauses[optional].type == GqlQueryClauseType::MATCH &&
	                                      clauses[optional].optional && HasVaryingEdge(query, clauses[optional]))) {
		optional++;
	}
	if (optional == clauses.size()) {
		return nullptr;
	}
	for (idx_t next = optional + 1; next < clauses.size(); next++) {
		if (clauses[next].type == GqlQueryClauseType::MATCH) {
			return SplitQuery(query, next, next);
		}
	}
	if (optional > 0) {
		return SplitQuery(query, optional, optional);
	}
	if (query.previous || query.input_call || has_input) {
		return nullptr;
	}
	// Without rows before it, the MATCH is optional to one row: LET __gql_unit = 1.
	GqlMatchStatement with_row(query);
	GqlLetBinding unit;
	unit.variable.value = "__gql_unit";
	unit.expression = make_shared_ptr<GqlExpression>();
	unit.expression->literal.type = GqlLiteralType::INTEGER;
	unit.expression->literal.value = "1";
	GqlQueryClause let;
	let.type = GqlQueryClauseType::LET;
	let.source = query.source;
	let.let_begin = with_row.let_bindings.size();
	let.let_count = 1;
	with_row.let_bindings.push_back(std::move(unit));
	with_row.clauses.insert(with_row.clauses.begin(), std::move(let));
	return SplitQuery(with_row, 1, 1);
}

} // namespace duckdb
