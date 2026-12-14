#include "cypher_transformer.hpp"

#include "CypherLexer.h"
#include "CypherParser.h"
#include "antlr4-runtime.h"

#ifdef INVALID_INDEX
#undef INVALID_INDEX
#endif

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "gql_parser.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {

using antlr4::BaseErrorListener;
using antlr4::Recognizer;
using antlr4::Token;
using namespace cypher_parser;

namespace {

static constexpr idx_t CYPHER_MAX_FINITE_PATH_BOUND = 64;

class CypherErrorListener final : public BaseErrorListener {
public:
	explicit CypherErrorListener(const string &query_p) : query(query_p) {
	}

	void syntaxError(Recognizer *, Token *offending_symbol, size_t line, size_t character_in_line,
	                 const string &message, std::exception_ptr) override {
		if (!error.empty()) {
			return;
		}
		error = "Cypher parser error at line " + to_string(line) + ", column " + to_string(character_in_line) + ": " +
		        message;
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

static GqlSourceRange SourceRange(antlr4::ParserRuleContext &context) {
	GqlSourceRange result;
	auto *start = context.getStart();
	auto *stop = context.getStop();
	if (!start || !stop) {
		return result;
	}
	result.start_offset = start->getStartIndex();
	result.end_offset = stop->getStopIndex() + 1;
	result.start_line = start->getLine();
	result.start_column = start->getCharPositionInLine();
	result.end_line = stop->getLine();
	result.end_column = stop->getCharPositionInLine() + stop->getText().size();
	return result;
}

static string UnquoteBackticks(const string &text) {
	if (text.size() < 2 || text.front() != '`' || text.back() != '`') {
		return text;
	}
	string result;
	result.reserve(text.size() - 2);
	for (idx_t i = 1; i + 1 < text.size(); i++) {
		if (text[i] == '`' && i + 2 < text.size() && text[i + 1] == '`') {
			result.push_back('`');
			i++;
		} else {
			result.push_back(text[i]);
		}
	}
	return result;
}

static void AppendUtf8(string &out, uint32_t cp) {
	if (cp <= 0x7F) {
		out.push_back(static_cast<char>(cp));
	} else if (cp <= 0x7FF) {
		out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else if (cp <= 0xFFFF) {
		out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else if (cp <= 0x10FFFF) {
		out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	}
}

static string UnescapeCypherString(const string &text) {
	if (text.size() < 2) {
		return text;
	}
	string result;
	result.reserve(text.size() - 2);
	for (idx_t i = 1; i + 1 < text.size(); i++) {
		if (text[i] == '\\' && i + 2 < text.size()) {
			char next = text[++i];
			switch (next) {
			case '\\':
				result.push_back('\\');
				break;
			case '\'':
				result.push_back('\'');
				break;
			case '"':
				result.push_back('"');
				break;
			case 'n':
			case 'N':
				result.push_back('\n');
				break;
			case 'r':
			case 'R':
				result.push_back('\r');
				break;
			case 't':
			case 'T':
				result.push_back('\t');
				break;
			case 'b':
			case 'B':
				result.push_back('\b');
				break;
			case 'f':
			case 'F':
				result.push_back('\f');
				break;
			case 'u':
			case 'U': {
				idx_t digits = (next == 'u') ? 4 : 8;
				if (i + digits < text.size()) {
					auto hex = text.substr(i + 1, digits);
					uint32_t cp = static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16));
					AppendUtf8(result, cp);
					i += digits;
				} else {
					result.push_back(next);
				}
				break;
			}
			default:
				result.push_back(next);
				break;
			}
		} else {
			result.push_back(text[i]);
		}
	}
	return result;
}

static GqlIdentifier TransformIdentifier(antlr4::ParserRuleContext &context) {
	GqlIdentifier result;
	auto text = context.getText();
	result.delimited = !text.empty() && text.front() == '`';
	result.value = result.delimited ? UnquoteBackticks(text) : StringUtil::Lower(text);
	result.source = SourceRange(context);
	return result;
}

static string ParseIntegerLiteralText(CypherParser::OC_IntegerLiteralContext &ctx) {
	auto text = ctx.getText();
	if (ctx.HexInteger()) {
		auto val = std::strtoull(text.c_str() + 2, nullptr, 16);
		return to_string(val);
	}
	if (ctx.OctalInteger()) {
		auto val = std::strtoull(text.c_str() + 2, nullptr, 8);
		return to_string(val);
	}
	return text;
}

static shared_ptr<GqlExpression> MakeLiteralExpr(GqlLiteralType type, string value, const GqlSourceRange &source) {
	auto expr = make_shared_ptr<GqlExpression>();
	expr->type = GqlExpressionType::LITERAL;
	expr->literal = {type, std::move(value), source};
	expr->source = source;
	return expr;
}

static shared_ptr<GqlExpression> MakeVarRefExpr(const GqlIdentifier &var) {
	auto expr = make_shared_ptr<GqlExpression>();
	expr->type = GqlExpressionType::VARIABLE_REFERENCE;
	expr->variable = var;
	expr->source = var.source;
	return expr;
}

static shared_ptr<GqlExpression> MakeBinaryExpr(GqlBinaryOperator op, shared_ptr<GqlExpression> left,
                                                shared_ptr<GqlExpression> right, const GqlSourceRange &source) {
	auto expr = make_shared_ptr<GqlExpression>();
	expr->type = GqlExpressionType::BINARY;
	expr->binary_operator = op;
	expr->left = std::move(left);
	expr->right = std::move(right);
	expr->source = source;
	return expr;
}

static shared_ptr<GqlExpression> MakeUnaryExpr(GqlUnaryOperator op, shared_ptr<GqlExpression> operand,
                                               const GqlSourceRange &source) {
	auto expr = make_shared_ptr<GqlExpression>();
	expr->type = GqlExpressionType::UNARY;
	expr->unary_operator = op;
	expr->left = std::move(operand);
	expr->source = source;
	return expr;
}

static shared_ptr<GqlExpression> MakeFuncExpr(string name, vector<shared_ptr<GqlExpression>> args,
                                              const GqlSourceRange &source, bool aggregate = false,
                                              bool distinct = false) {
	auto expr = make_shared_ptr<GqlExpression>();
	expr->type = GqlExpressionType::FUNCTION;
	expr->function_name = std::move(name);
	expr->arguments = std::move(args);
	expr->aggregate = aggregate;
	expr->distinct = distinct;
	expr->source = source;
	return expr;
}

static shared_ptr<GqlMatchStatement> CopyClauses(const GqlMatchStatement &source, idx_t begin, idx_t end) {
	auto result = make_shared_ptr<GqlMatchStatement>(source.source);
	for (idx_t index = begin; index < end; index++) {
		auto clause = source.clauses[index];
		switch (clause.type) {
		case GqlQueryClauseType::MATCH: {
			auto pattern_begin = result->patterns.size();
			for (idx_t pattern = 0; pattern < clause.pattern_count; pattern++) {
				result->patterns.push_back(source.patterns[clause.pattern_begin + pattern]);
			}
			clause.pattern_begin = pattern_begin;
			for (auto &predicate : clause.predicate_indices) {
				result->predicates.push_back(source.predicates[predicate]);
				predicate = result->predicates.size() - 1;
			}
			break;
		}
		case GqlQueryClauseType::FILTER:
			result->predicates.push_back(source.predicates[clause.predicate_index]);
			clause.predicate_index = result->predicates.size() - 1;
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

static shared_ptr<GqlStatement> SplitInlineCalls(shared_ptr<GqlMatchStatement> query) {
	idx_t call = 0;
	while (call < query->clauses.size() && query->clauses[call].type != GqlQueryClauseType::INLINE_CALL) {
		call++;
	}
	if (call == query->clauses.size()) {
		return std::move(query);
	}
	shared_ptr<GqlMatchStatement> prefix;
	if (call > 0 || query->previous || query->input_call) {
		prefix = CopyClauses(*query, 0, call);
		prefix->previous = query->previous;
		prefix->previous_yield = query->previous_yield;
		prefix->input_call = query->input_call;
		prefix->return_all = true;
		prefix->return_hidden = true;
		GqlQueryClause return_clause;
		return_clause.type = GqlQueryClauseType::RETURN;
		return_clause.source = query->clauses[call].source;
		prefix->clauses.push_back(std::move(return_clause));
	}
	auto suffix = CopyClauses(*query, call + 1, query->clauses.size());
	for (const auto &clause : query->clauses) {
		if (clause.type == GqlQueryClauseType::RETURN) {
			suffix->clauses.push_back(clause);
		}
	}
	suffix->projections = query->projections;
	suffix->order_by = query->order_by;
	suffix->group_by_variables = query->group_by_variables;
	suffix->return_all = query->return_all;
	suffix->return_hidden = query->return_hidden;
	suffix->distinct = query->distinct;
	suffix->has_offset = query->has_offset;
	suffix->has_limit = query->has_limit;
	suffix->offset = query->offset;
	suffix->limit = query->limit;
	suffix->has_mutation = query->has_mutation;
	suffix->mutations = query->mutations;
	suffix->insertion = query->insertion;
	suffix->previous = std::move(prefix);
	suffix->input_call = make_shared_ptr<GqlInlineCall>(query->inline_calls[query->clauses[call].inline_call_index]);
	return SplitInlineCalls(std::move(suffix));
}

static void AppendInsert(GqlInsertStatement &target, const GqlInsertStatement &addition) {
	const auto vertex_offset = target.vertices.size();
	for (const auto &vertex : addition.vertices) {
		target.vertices.push_back(vertex);
	}
	for (auto edge : addition.edges) {
		edge.source_vertex += vertex_offset;
		edge.target_vertex += vertex_offset;
		target.edges.push_back(std::move(edge));
	}
}

class CypherAstBuilder {
public:
	explicit CypherAstBuilder(const string &query_p) : query(query_p) {
	}

	shared_ptr<GqlStatement> Transform(CypherParser::OC_CypherContext &root) {
		auto *stmt = root.oC_Statement();
		if (!stmt || !stmt->oC_Query()) {
			throw ParserException("Empty Cypher statement");
		}
		auto result = TransformQuery(*stmt->oC_Query());
		if (result) {
			result->parameter_names = parameter_names;
		}
		return result;
	}

private:
	const string &query;
	vector<string> parameter_names;
	vector<shared_ptr<GqlStatement>> pending_exists;
	idx_t exists_count = 0;
	idx_t synth_count = 0;

	void RecordParameter(const string &name) {
		if (std::find(parameter_names.begin(), parameter_names.end(), name) == parameter_names.end()) {
			parameter_names.push_back(name);
		}
	}

	GqlIdentifier SynthesizeElementVar(const GqlSourceRange &source) {
		GqlIdentifier id;
		id.value = "__gql_cypher_elem_" + to_string(synth_count++);
		id.source = source;
		return id;
	}

	shared_ptr<GqlStatement> TransformQuery(CypherParser::OC_QueryContext &ctx) {
		if (auto *regular = ctx.oC_RegularQuery()) {
			return TransformRegularQuery(*regular);
		}
		if (auto *call = ctx.oC_StandaloneCall()) {
			return TransformStandaloneCall(*call);
		}
		throw NotImplementedException("Unsupported Cypher query form");
	}

	shared_ptr<GqlStatement> TransformStandaloneCall(CypherParser::OC_StandaloneCallContext &ctx) {
		auto *explicit_inv = ctx.oC_ExplicitProcedureInvocation();
		auto *implicit_inv = ctx.oC_ImplicitProcedureInvocation();
		auto *proc_name = explicit_inv ? explicit_inv->oC_ProcedureName()
		                               : (implicit_inv ? implicit_inv->oC_ProcedureName() : nullptr);
		if (!proc_name) {
			throw NotImplementedException("Unsupported Cypher standalone CALL");
		}
		auto *ns = proc_name->oC_Namespace();
		auto ns_parts = ns ? ns->oC_SymbolicName() : std::vector<CypherParser::OC_SymbolicNameContext *> {};
		if (ns_parts.size() != 1) {
			throw NotImplementedException("Cypher CALL currently supports only algo.<procedure>(...)");
		}
		auto ns_ident = TransformIdentifier(*ns_parts[0]);
		if (ns_ident.value != "algo") {
			throw NotImplementedException("Cypher CALL procedure namespace '%s' is not supported", ns_ident.value);
		}
		auto call = make_shared_ptr<GqlCallStatement>(SourceRange(ctx));
		call->procedure_namespace = std::move(ns_ident);
		call->procedure_name = TransformIdentifier(*proc_name->oC_SymbolicName());
		if (explicit_inv) {
			for (auto *arg : explicit_inv->oC_Expression()) {
				GqlLiteral lit;
				if (!TryExtractLiteral(*arg, lit)) {
					throw NotImplementedException("Cypher standalone CALL requires literal arguments");
				}
				call->arguments.push_back(std::move(lit));
				call->argument_names.emplace_back();
			}
		}
		if (auto *yield_items = ctx.oC_YieldItems()) {
			for (auto *item : yield_items->oC_YieldItem()) {
				GqlYieldItem yi;
				yi.source = SourceRange(*item);
				if (auto *field = item->oC_ProcedureResultField()) {
					yi.field = TransformIdentifier(*field);
					yi.alias = TransformIdentifier(*item->oC_Variable());
				} else {
					yi.field = TransformIdentifier(*item->oC_Variable());
				}
				call->yield_items.push_back(std::move(yi));
			}
		}
		return call;
	}

	shared_ptr<GqlStatement> TransformRegularQuery(CypherParser::OC_RegularQueryContext &ctx) {
		auto first = TransformSingleQuery(*ctx.oC_SingleQuery());
		auto unions = ctx.oC_Union();
		if (unions.empty()) {
			return first;
		}
		auto composite = make_shared_ptr<GqlCompositeQueryStatement>(SourceRange(ctx));
		composite->branches.push_back(std::move(first));
		for (auto *u : unions) {
			composite->conjunctions.push_back(GqlQueryConjunction::UNION);
			composite->all.push_back(u->ALL() != nullptr);
			composite->branches.push_back(TransformSingleQuery(*u->oC_SingleQuery()));
		}
		return composite;
	}

	shared_ptr<GqlStatement> TransformSingleQuery(CypherParser::OC_SingleQueryContext &ctx) {
		if (auto *single = ctx.oC_SinglePartQuery()) {
			return TransformSinglePartQuery(*single, nullptr, {}, nullptr);
		}
		if (auto *multi = ctx.oC_MultiPartQuery()) {
			return TransformMultiPartQuery(*multi);
		}
		throw InternalException("Invalid Cypher single query");
	}

	static unordered_set<string> ExportedProjectionNames(const GqlMatchStatement &stage) {
		unordered_set<string> names;
		for (const auto &proj : stage.projections) {
			if (!proj.alias.IsEmpty()) {
				names.insert(proj.alias.value);
			} else if (proj.expression && proj.expression->type == GqlExpressionType::VARIABLE_REFERENCE) {
				names.insert(proj.expression->variable.value);
			}
		}
		return names;
	}

	shared_ptr<GqlStatement> TransformMultiPartQuery(CypherParser::OC_MultiPartQueryContext &ctx) {
		shared_ptr<GqlStatement> previous;
		unordered_set<string> previous_exports;
		CypherParser::OC_WhereContext *pending_where = nullptr;

		std::vector<CypherParser::OC_ReadingClauseContext *> stage_reads;
		std::vector<CypherParser::OC_UpdatingClauseContext *> stage_updates;

		for (auto *child : ctx.children) {
			if (auto *read = dynamic_cast<CypherParser::OC_ReadingClauseContext *>(child)) {
				stage_reads.push_back(read);
			} else if (auto *upd = dynamic_cast<CypherParser::OC_UpdatingClauseContext *>(child)) {
				stage_updates.push_back(upd);
			} else if (auto *with_ctx = dynamic_cast<CypherParser::OC_WithContext *>(child)) {
				if (!stage_updates.empty()) {
					throw NotImplementedException("Cypher data modification before WITH is not supported");
				}
				auto stage = BuildMatchStage(SourceRange(*with_ctx), stage_reads, {}, with_ctx->oC_ProjectionBody(),
				                             previous, previous_exports, pending_where, false);
				if (stage->type == GqlStatementType::MATCH) {
					previous_exports = ExportedProjectionNames(stage->Cast<GqlMatchStatement>());
				} else {
					previous_exports.clear();
				}
				previous = std::move(stage);
				pending_where = with_ctx->oC_Where();
				stage_reads.clear();
				stage_updates.clear();
			} else if (auto *final_part = dynamic_cast<CypherParser::OC_SinglePartQueryContext *>(child)) {
				return TransformSinglePartQuery(*final_part, std::move(previous), previous_exports, pending_where);
			}
		}
		throw InternalException("Cypher multi-part query missing final single-part query");
	}

	shared_ptr<GqlStatement> TransformSinglePartQuery(CypherParser::OC_SinglePartQueryContext &ctx,
	                                                  shared_ptr<GqlStatement> previous,
	                                                  const unordered_set<string> &previous_exports,
	                                                  CypherParser::OC_WhereContext *leading_where) {
		auto reads = ctx.oC_ReadingClause();
		auto updates = ctx.oC_UpdatingClause();
		auto *ret = ctx.oC_Return();

		// Standalone CREATE [RETURN ...] or MERGE without prior reading clauses or WITH.
		if (!previous && reads.empty() && !leading_where && !updates.empty()) {
			if (updates.size() == 1 && updates[0]->oC_Merge()) {
				return TransformStandaloneMerge(ctx, *updates[0]->oC_Merge(), ret);
			}
			bool all_create = true;
			for (auto *u : updates) {
				if (u->oC_Merge()) {
					throw NotImplementedException("Cypher MERGE combined with other update clauses");
				}
				if (!u->oC_Create()) {
					all_create = false;
					break;
				}
			}
			if (all_create) {
				return TransformStandaloneCreates(ctx, updates, ret);
			}
		}

		return BuildMatchStage(SourceRange(ctx), reads, updates, ret ? ret->oC_ProjectionBody() : nullptr,
		                       std::move(previous), previous_exports, leading_where, true);
	}

	shared_ptr<GqlStatement> TransformStandaloneMerge(CypherParser::OC_SinglePartQueryContext &ctx,
	                                                  CypherParser::OC_MergeContext &merge_ctx,
	                                                  CypherParser::OC_ReturnContext *ret) {
		if (ret) {
			throw NotImplementedException("Cypher MERGE ... RETURN is not yet supported");
		}
		auto *part = merge_ctx.oC_PatternPart();
		if (!part || part->oC_Variable()) {
			throw NotImplementedException("Path variable assignment in Cypher MERGE");
		}
		auto *elem = part->oC_AnonymousPatternPart()->oC_PatternElement();
		while (elem && elem->oC_PatternElement()) {
			elem = elem->oC_PatternElement();
		}
		if (!elem || !elem->oC_PatternElementChain().empty()) {
			throw NotImplementedException("Cypher MERGE currently supports single-node patterns");
		}
		auto *node = elem->oC_NodePattern();
		auto merge = make_shared_ptr<GqlMergeStatement>(SourceRange(ctx));
		merge->vertex.source = SourceRange(*node);
		if (auto *var = node->oC_Variable()) {
			merge->vertex.variable = TransformIdentifier(*var);
		}
		if (auto *labels = node->oC_NodeLabels()) {
			for (auto *label : labels->oC_NodeLabel()) {
				merge->vertex.labels.push_back(TransformIdentifier(*label->oC_LabelName()));
			}
		}
		if (auto *props = node->oC_Properties()) {
			ExtractInsertProperties(*props, merge->vertex.properties, false);
		}
		if (merge->vertex.labels.empty() && merge->vertex.properties.empty()) {
			throw BinderException("Cypher MERGE requires at least one label or property");
		}
		for (auto *action : merge_ctx.oC_MergeAction()) {
			auto &target = action->CREATE() ? merge->on_create_properties : merge->on_match_properties;
			for (auto *item : action->oC_Set()->oC_SetItem()) {
				auto *prop_expr = item->oC_PropertyExpression();
				if (!prop_expr || prop_expr->oC_PropertyLookup().size() != 1 || !item->oC_Expression()) {
					throw NotImplementedException("Cypher MERGE ON CREATE/ON MATCH SET requires variable.property = literal");
				}
				auto *atom = prop_expr->oC_Atom();
				if (!atom || !atom->oC_Variable()) {
					throw NotImplementedException("Cypher MERGE ON CREATE/ON MATCH SET requires variable.property = literal");
				}
				auto var_name = TransformIdentifier(*atom->oC_Variable()).value;
				if (!merge->vertex.variable.IsEmpty() && var_name != merge->vertex.variable.value) {
					throw BinderException("Cypher MERGE action references unknown variable '%s'", var_name);
				}
				GqlPropertyAssignment assign;
				assign.source = SourceRange(*item);
				assign.name = TransformIdentifier(*prop_expr->oC_PropertyLookup(0)->oC_PropertyKeyName());
				if (!TryExtractLiteral(*item->oC_Expression(), assign.value)) {
					throw NotImplementedException("Cypher MERGE ON CREATE/ON MATCH SET currently requires literal values");
				}
				target.push_back(std::move(assign));
			}
		}
		return merge;
	}

	shared_ptr<GqlStatement> TransformStandaloneCreates(CypherParser::OC_SinglePartQueryContext &ctx,
	                                                    const std::vector<CypherParser::OC_UpdatingClauseContext *> &updates,
	                                                    CypherParser::OC_ReturnContext *ret) {
		auto insert = make_shared_ptr<GqlInsertStatement>(SourceRange(ctx));
		unordered_map<string, idx_t> vertex_map;
		unordered_map<string, idx_t> edge_map;
		for (auto *u : updates) {
			TransformCreatePattern(*u->oC_Create()->oC_Pattern(), *insert, vertex_map, edge_map, false);
		}
		if (ret && ret->oC_ProjectionBody()) {
			auto *body = ret->oC_ProjectionBody();
			if (body->DISTINCT() || body->oC_Order() || body->oC_Skip() || body->oC_Limit()) {
				throw NotImplementedException("Cypher CREATE ... RETURN with DISTINCT/ORDER BY/SKIP/LIMIT");
			}
			auto *items = body->oC_ProjectionItems();
			if (items->oC_ProjectionItem().empty()) {
				throw NotImplementedException("Cypher CREATE ... RETURN *");
			}
			for (auto *item : items->oC_ProjectionItem()) {
				auto expr = TransformExpression(*item->oC_Expression());
				if (expr->type != GqlExpressionType::VARIABLE_REFERENCE) {
					throw NotImplementedException("Cypher CREATE ... RETURN currently supports returning created variables");
				}
				const auto &var_name = expr->variable.value;
				string out_name = item->oC_Variable() ? TransformIdentifier(*item->oC_Variable()).value : var_name;
				auto vit = vertex_map.find(var_name);
				if (vit != vertex_map.end()) {
					insert->return_projections.push_back({GqlPatternElementType::VERTEX, vit->second, std::move(out_name)});
					continue;
				}
				auto eit = edge_map.find(var_name);
				if (eit != edge_map.end()) {
					insert->return_projections.push_back({GqlPatternElementType::EDGE, eit->second, std::move(out_name)});
					continue;
				}
				throw BinderException("Cypher CREATE RETURN variable '%s' is not defined", var_name);
			}
		}
		return insert;
	}

	void AddPendingExistsCalls(GqlMatchStatement &match, idx_t first_exists, const GqlSourceRange &source) {
		for (idx_t index = first_exists; index < pending_exists.size(); index++) {
			GqlInlineCall call;
			call.body = pending_exists[index];
			call.source = source;
			GqlQueryClause clause;
			clause.type = GqlQueryClauseType::INLINE_CALL;
			clause.source = source;
			clause.inline_call_index = match.inline_calls.size();
			match.inline_calls.push_back(std::move(call));
			match.clauses.push_back(std::move(clause));
		}
		pending_exists.resize(first_exists);
	}

	shared_ptr<GqlStatement> BuildMatchStage(const GqlSourceRange &stage_source,
	                                         const std::vector<CypherParser::OC_ReadingClauseContext *> &reads,
	                                         const std::vector<CypherParser::OC_UpdatingClauseContext *> &updates,
	                                         CypherParser::OC_ProjectionBodyContext *proj_body,
	                                         shared_ptr<GqlStatement> previous,
	                                         const unordered_set<string> &previous_exports,
	                                         CypherParser::OC_WhereContext *leading_where, bool is_final_stage,
	                                         bool allow_missing_projection = false) {
		auto match = make_shared_ptr<GqlMatchStatement>(stage_source);
		match->previous = std::move(previous);

		// Leading WHERE attached to the preceding WITH clause becomes a FILTER clause at the start of this stage.
		if (leading_where) {
			auto where_source = SourceRange(*leading_where);
			auto first_exists = pending_exists.size();
			auto predicate = TransformExpression(*leading_where->oC_Expression());
			AddPendingExistsCalls(*match, first_exists, where_source);
			GqlQueryClause filter_clause;
			filter_clause.type = GqlQueryClauseType::FILTER;
			filter_clause.source = where_source;
			filter_clause.predicate_index = match->predicates.size();
			match->predicates.push_back(std::move(predicate));
			match->clauses.push_back(std::move(filter_clause));
		}

		bool has_match_clause = false;
		idx_t optional_stage_counter = 0;
		idx_t match_read_count = 0;
		for (auto *read : reads) {
			if (read->oC_Match()) {
				match_read_count++;
			}
		}

		for (auto *read : reads) {
			if (auto *match_ctx = read->oC_Match()) {
				const bool optional = match_ctx->OPTIONAL() != nullptr;
				auto match_source = SourceRange(*match_ctx);

				// If a stage after WITH has multiple MATCH/OPTIONAL MATCH clauses and starts with
				// OPTIONAL MATCH referencing an incoming node variable from WITH, anchor that node
				// with a non-optional MATCH (v) first so later LEFT_APPLY stages share the anchor.
				// A single OPTIONAL MATCH after WITH is lowered directly via LEFT JOIN in the binder.
				if (optional && match_read_count > 1 && !has_match_clause && match->previous &&
				    !previous_exports.empty()) {
					vector<GqlIdentifier> anchor_nodes;
					unordered_set<string> seen_anchors;
					CollectIncomingAnchorNodes(*match_ctx->oC_Pattern(), previous_exports, seen_anchors, anchor_nodes);
					if (!anchor_nodes.empty()) {
						GqlQueryClause anchor_clause;
						anchor_clause.type = GqlQueryClauseType::MATCH;
						anchor_clause.source = match_source;
						anchor_clause.pattern_begin = match->patterns.size();
						anchor_clause.optional = false;
						anchor_clause.optional_stage = 0;
						for (const auto &anchor : anchor_nodes) {
							GqlPattern pat;
							pat.optional = false;
							pat.optional_stage = 0;
							pat.source = match_source;
							GqlPatternElement elem;
							elem.type = GqlPatternElementType::VERTEX;
							elem.variable = anchor;
							elem.source = anchor.source;
							pat.elements.push_back(std::move(elem));
							match->patterns.push_back(std::move(pat));
						}
						anchor_clause.pattern_count = match->patterns.size() - anchor_clause.pattern_begin;
						match->clauses.push_back(std::move(anchor_clause));
						has_match_clause = true;
					}
				}

				const idx_t stage_id = optional && has_match_clause ? ++optional_stage_counter : 0;

				vector<GqlPattern> parsed_patterns;
				vector<shared_ptr<GqlExpression>> inline_predicates;
				TransformMatchPattern(*match_ctx->oC_Pattern(), optional, stage_id, parsed_patterns, inline_predicates);

				auto has_all_shortest = [](const GqlPattern &pat) {
					for (const auto &e : pat.elements) {
						if (e.shortest == GQL_PATH_SEARCH_ALL) {
							return true;
						}
					}
					return false;
				};

				bool any_all_shortest = false;
				bool any_non_all_shortest = false;
				if (!optional) {
					for (const auto &pat : parsed_patterns) {
						if (has_all_shortest(pat)) {
							any_all_shortest = true;
						} else {
							any_non_all_shortest = true;
						}
					}
				}
				const bool split_all_shortest = !optional && any_all_shortest && any_non_all_shortest;

				vector<GqlPattern> all_shortest_patterns;
				GqlQueryClause clause;
				clause.type = GqlQueryClauseType::MATCH;
				clause.source = match_source;
				clause.pattern_begin = match->patterns.size();
				clause.optional = optional;
				clause.optional_stage = stage_id;

				if (split_all_shortest) {
					for (auto &pat : parsed_patterns) {
						if (has_all_shortest(pat)) {
							all_shortest_patterns.push_back(std::move(pat));
						} else {
							match->patterns.push_back(std::move(pat));
						}
					}
				} else {
					for (auto &pat : parsed_patterns) {
						match->patterns.push_back(std::move(pat));
					}
				}
				clause.pattern_count = match->patterns.size() - clause.pattern_begin;

				for (auto &pred : inline_predicates) {
					clause.predicate_indices.push_back(match->predicates.size());
					match->predicates.push_back(std::move(pred));
				}

				shared_ptr<GqlExpression> deferred_filter;
				GqlSourceRange deferred_where_source;
				idx_t first_exists = pending_exists.size();
				if (auto *where = match_ctx->oC_Where()) {
					deferred_where_source = SourceRange(*where);
					auto pred = TransformExpression(*where->oC_Expression());
					if (pending_exists.size() == first_exists && !split_all_shortest) {
						clause.predicate_indices.push_back(match->predicates.size());
						match->predicates.push_back(std::move(pred));
					} else {
						if (optional) {
							throw NotImplementedException("Cypher EXISTS or pattern predicate in OPTIONAL MATCH WHERE");
						}
						deferred_filter = std::move(pred);
					}
				}

				match->clauses.push_back(std::move(clause));
				has_match_clause = true;

				if (split_all_shortest) {
					GqlQueryClause shortest_clause;
					shortest_clause.type = GqlQueryClauseType::MATCH;
					shortest_clause.source = match_source;
					shortest_clause.pattern_begin = match->patterns.size();
					shortest_clause.optional = false;
					shortest_clause.optional_stage = 0;
					for (auto &pat : all_shortest_patterns) {
						match->patterns.push_back(std::move(pat));
					}
					shortest_clause.pattern_count = match->patterns.size() - shortest_clause.pattern_begin;
					match->clauses.push_back(std::move(shortest_clause));
				}

				if (deferred_filter) {
					AddPendingExistsCalls(*match, first_exists, deferred_where_source);
					GqlQueryClause filter_clause;
					filter_clause.type = GqlQueryClauseType::FILTER;
					filter_clause.source = deferred_where_source;
					filter_clause.predicate_index = match->predicates.size();
					match->predicates.push_back(std::move(deferred_filter));
					match->clauses.push_back(std::move(filter_clause));
				}
			} else if (auto *unwind = read->oC_Unwind()) {
				GqlForItem item;
				item.source = SourceRange(*unwind);
				item.variable = TransformIdentifier(*unwind->oC_Variable());
				item.list = TransformExpression(*unwind->oC_Expression());
				GqlQueryClause clause;
				clause.type = GqlQueryClauseType::FOR;
				clause.source = item.source;
				clause.for_index = match->for_items.size();
				match->for_items.push_back(std::move(item));
				match->clauses.push_back(std::move(clause));
			} else if (auto *in_call = read->oC_InQueryCall()) {
				TransformInQueryCall(*in_call, *match);
			}
		}

		// Handle updating clauses (CREATE / SET / REMOVE / DELETE).
		if (!updates.empty()) {
			if (proj_body) {
				throw NotImplementedException("Cypher RETURN after data modification is currently supported only for standalone CREATE");
			}
			int mod_kind = -1; // 0 = CREATE, 1 = SET/REMOVE, 2 = DELETE
			for (auto *u : updates) {
				if (u->oC_Merge()) {
					throw NotImplementedException("Cypher MERGE is not supported; use CREATE, SET, REMOVE, or DELETE");
				}
				int kind = u->oC_Create() ? 0 : (u->oC_Delete() ? 2 : 1);
				if (mod_kind != -1 && mod_kind != kind) {
					throw NotImplementedException("Mixing CREATE, SET/REMOVE, and DELETE in one Cypher statement");
				}
				mod_kind = kind;
				if (auto *create = u->oC_Create()) {
					auto insert = make_shared_ptr<GqlInsertStatement>(SourceRange(*create));
					unordered_map<string, idx_t> vertex_map;
					unordered_map<string, idx_t> edge_map;
					TransformCreatePattern(*create->oC_Pattern(), *insert, vertex_map, edge_map, true);
					if (match->insertion) {
						AppendInsert(*match->insertion, *insert);
					} else {
						match->insertion = std::move(insert);
					}
				} else if (auto *set = u->oC_Set()) {
					TransformSetClause(*set, *match);
				} else if (auto *rem = u->oC_Remove()) {
					TransformRemoveClause(*rem, *match);
				} else if (auto *del = u->oC_Delete()) {
					TransformDeleteClause(*del, *match);
				}
			}
			match->has_mutation = true;
			return SplitInlineCalls(std::move(match));
		}

		if (!proj_body) {
			if (allow_missing_projection) {
				return SplitInlineCalls(std::move(match));
			}
			if (is_final_stage) {
				throw ParserException("Cypher read query must end with RETURN");
			}
			throw InternalException("Cypher WITH clause missing projection body");
		}

		ApplyProjectionBody(*proj_body, *match);
		return SplitInlineCalls(std::move(match));
	}

	void CollectIncomingAnchorNodes(CypherParser::OC_PatternContext &pattern,
	                                const unordered_set<string> &previous_exports, unordered_set<string> &seen,
	                                vector<GqlIdentifier> &anchors) {
		for (auto *part : pattern.oC_PatternPart()) {
			auto *anon = part->oC_AnonymousPatternPart();
			if (!anon) {
				continue;
			}
			CypherParser::OC_PatternElementContext *elem =
			    anon->oC_ShortestPathPattern() ? anon->oC_ShortestPathPattern()->oC_PatternElement()
			                                   : anon->oC_PatternElement();
			while (elem && !elem->oC_NodePattern() && elem->oC_PatternElement()) {
				elem = elem->oC_PatternElement();
			}
			if (!elem) {
				continue;
			}
			auto check_node = [&](CypherParser::OC_NodePatternContext *node) {
				if (!node || !node->oC_Variable()) {
					return;
				}
				auto id = TransformIdentifier(*node->oC_Variable());
				if (previous_exports.count(id.value) && seen.insert(id.value).second) {
					anchors.push_back(std::move(id));
				}
			};
			check_node(elem->oC_NodePattern());
			for (auto *chain : elem->oC_PatternElementChain()) {
				check_node(chain->oC_NodePattern());
			}
		}
	}

	void TransformInQueryCall(CypherParser::OC_InQueryCallContext &ctx, GqlMatchStatement &match) {
		auto *inv = ctx.oC_ExplicitProcedureInvocation();
		auto *proc_name = inv ? inv->oC_ProcedureName() : nullptr;
		auto *ns = proc_name ? proc_name->oC_Namespace() : nullptr;
		auto ns_parts = ns ? ns->oC_SymbolicName() : std::vector<CypherParser::OC_SymbolicNameContext *> {};
		if (ns_parts.size() != 1) {
			throw NotImplementedException("Cypher in-query CALL currently supports only algo.<procedure>(...)");
		}
		auto ns_ident = TransformIdentifier(*ns_parts[0]);
		if (ns_ident.value != "algo") {
			throw NotImplementedException("Cypher CALL namespace '%s' is not supported", ns_ident.value);
		}
		GqlProcedureCall call;
		call.source = SourceRange(ctx);
		call.procedure_namespace = std::move(ns_ident);
		call.procedure_name = TransformIdentifier(*proc_name->oC_SymbolicName());
		for (auto *arg : inv->oC_Expression()) {
			call.arguments.push_back(TransformExpression(*arg));
		}
		auto *yield_items = ctx.oC_YieldItems();
		if (!yield_items) {
			throw ParserException("Cypher in-query CALL requires YIELD");
		}
		for (auto *item : yield_items->oC_YieldItem()) {
			GqlYieldItem yi;
			yi.source = SourceRange(*item);
			if (auto *field = item->oC_ProcedureResultField()) {
				yi.field = TransformIdentifier(*field);
				yi.alias = TransformIdentifier(*item->oC_Variable());
			} else {
				yi.field = TransformIdentifier(*item->oC_Variable());
			}
			call.yield_items.push_back(std::move(yi));
		}
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::CALL;
		clause.source = call.source;
		clause.procedure_call_index = match.procedure_calls.size();
		match.procedure_calls.push_back(std::move(call));
		match.clauses.push_back(std::move(clause));

		if (auto *where = yield_items->oC_Where()) {
			auto where_source = SourceRange(*where);
			auto first_exists = pending_exists.size();
			auto pred = TransformExpression(*where->oC_Expression());
			AddPendingExistsCalls(match, first_exists, where_source);
			GqlQueryClause filter_clause;
			filter_clause.type = GqlQueryClauseType::FILTER;
			filter_clause.source = where_source;
			filter_clause.predicate_index = match.predicates.size();
			match.predicates.push_back(std::move(pred));
			match.clauses.push_back(std::move(filter_clause));
		}
	}

	void ApplyProjectionBody(CypherParser::OC_ProjectionBodyContext &body, GqlMatchStatement &match) {
		auto body_source = SourceRange(body);
		match.distinct = body.DISTINCT() != nullptr;
		auto *items = body.oC_ProjectionItems();
		if (!items) {
			throw ParserException("Missing projection items in Cypher RETURN/WITH");
		}
		auto first_exists = pending_exists.size();
		for (auto *child : items->children) {
			if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(child)) {
				if (term->getText() == "*") {
					match.return_all = true;
				}
			}
		}
		for (auto *item : items->oC_ProjectionItem()) {
			GqlProjection proj;
			proj.source = SourceRange(*item);
			proj.expression = TransformExpression(*item->oC_Expression());
			if (auto *alias = item->oC_Variable()) {
				proj.alias = TransformIdentifier(*alias);
			}
			match.projections.push_back(std::move(proj));
		}
		AddPendingExistsCalls(match, first_exists, body_source);

		if (auto *order_ctx = body.oC_Order()) {
			for (auto *sort_item : order_ctx->oC_SortItem()) {
				GqlOrderBy order;
				order.source = SourceRange(*sort_item);
				order.expression = TransformExpression(*sort_item->oC_Expression());
				if (order.expression->type == GqlExpressionType::VARIABLE_REFERENCE) {
					for (const auto &proj : match.projections) {
						if (!proj.alias.IsEmpty() && proj.alias.value == order.expression->variable.value) {
							order.expression = proj.expression;
							break;
						}
					}
				}
				order.descending = sort_item->DESC() != nullptr || sort_item->DESCENDING() != nullptr;
				match.order_by.push_back(std::move(order));
			}
		}
		if (auto *skip_ctx = body.oC_Skip()) {
			match.offset = ExtractNonNegativeInteger(*skip_ctx->oC_Expression(), "SKIP");
			match.has_offset = true;
		}
		if (auto *limit_ctx = body.oC_Limit()) {
			match.limit = ExtractNonNegativeInteger(*limit_ctx->oC_Expression(), "LIMIT");
			match.has_limit = true;
		}

		GqlQueryClause ret_clause;
		ret_clause.type = GqlQueryClauseType::RETURN;
		ret_clause.source = body_source;
		match.clauses.push_back(std::move(ret_clause));
	}

	idx_t ExtractNonNegativeInteger(CypherParser::OC_ExpressionContext &ctx, const char *clause_name) {
		GqlLiteral lit;
		if (!TryExtractLiteral(ctx, lit) || lit.type != GqlLiteralType::INTEGER) {
			throw NotImplementedException("Cypher %s requires a non-negative integer literal", clause_name);
		}
		if (!lit.value.empty() && lit.value[0] == '-') {
			throw ParserException("Cypher %s must be non-negative", clause_name);
		}
		return static_cast<idx_t>(std::strtoull(lit.value.c_str(), nullptr, 10));
	}

	void TransformMatchPattern(CypherParser::OC_PatternContext &ctx, bool optional, idx_t optional_stage,
	                           vector<GqlPattern> &out_patterns,
	                           vector<shared_ptr<GqlExpression>> &inline_predicates) {
		for (auto *part : ctx.oC_PatternPart()) {
			TransformPatternPart(*part, optional, optional_stage, out_patterns, inline_predicates);
		}
	}

	void TransformPatternPart(CypherParser::OC_PatternPartContext &part, bool optional, idx_t optional_stage,
	                          vector<GqlPattern> &out_patterns,
	                          vector<shared_ptr<GqlExpression>> &inline_predicates) {
		GqlPattern ast_pattern;
		ast_pattern.optional = optional;
		ast_pattern.optional_stage = optional_stage;
		ast_pattern.source = SourceRange(part);
		if (auto *var = part.oC_Variable()) {
			ast_pattern.variable = TransformIdentifier(*var);
		}
		auto *anon = part.oC_AnonymousPatternPart();
		if (!anon) {
			throw ParserException("Empty Cypher pattern part");
		}
		uint8_t path_search = 0;
		CypherParser::OC_PatternElementContext *elem = nullptr;
		if (auto *sp = anon->oC_ShortestPathPattern()) {
			path_search = sp->SHORTESTPATH() ? GQL_PATH_SEARCH_ANY : GQL_PATH_SEARCH_ALL;
			elem = sp->oC_PatternElement();
		} else {
			elem = anon->oC_PatternElement();
		}
		while (elem && !elem->oC_NodePattern() && elem->oC_PatternElement()) {
			elem = elem->oC_PatternElement();
		}
		if (!elem || !elem->oC_NodePattern()) {
			throw ParserException("Invalid Cypher pattern element");
		}
		auto chains = elem->oC_PatternElementChain();
		if (path_search != 0 && chains.size() != 1) {
			throw NotImplementedException("Cypher shortestPath/allShortestPaths requires a single relationship pattern");
		}

		ast_pattern.elements.push_back(TransformNodePattern(*elem->oC_NodePattern(), inline_predicates));
		for (auto *chain : chains) {
			auto edge = TransformRelationshipPattern(*chain->oC_RelationshipPattern(), path_search, inline_predicates);
			ast_pattern.elements.push_back(std::move(edge));
			ast_pattern.elements.push_back(TransformNodePattern(*chain->oC_NodePattern(), inline_predicates));
		}
		out_patterns.push_back(std::move(ast_pattern));
	}

	void AppendInlineProperties(CypherParser::OC_PropertiesContext *props, GqlPatternElement &element,
	                            vector<shared_ptr<GqlExpression>> &inline_predicates) {
		if (!props) {
			return;
		}
		auto *map = props->oC_MapLiteral();
		if (!map) {
			throw NotImplementedException("Cypher parameter property maps in MATCH patterns");
		}
		auto keys = map->oC_PropertyKeyName();
		auto values = map->oC_Expression();
		if (keys.empty()) {
			return;
		}
		if (element.variable.IsEmpty()) {
			element.variable = SynthesizeElementVar(element.source);
		}
		for (idx_t i = 0; i < keys.size(); i++) {
			auto prop_source = SourceRange(*keys[i]);
			auto prop_ref = make_shared_ptr<GqlExpression>();
			prop_ref->type = GqlExpressionType::PROPERTY_REFERENCE;
			prop_ref->left = MakeVarRefExpr(element.variable);
			prop_ref->property = TransformIdentifier(*keys[i]);
			prop_ref->source = prop_source;
			auto rhs = TransformExpression(*values[i]);
			inline_predicates.push_back(
			    MakeBinaryExpr(GqlBinaryOperator::EQUAL, std::move(prop_ref), std::move(rhs), prop_source));
		}
	}

	GqlPatternElement TransformNodePattern(CypherParser::OC_NodePatternContext &node,
	                                       vector<shared_ptr<GqlExpression>> &inline_predicates) {
		GqlPatternElement elem;
		elem.type = GqlPatternElementType::VERTEX;
		elem.source = SourceRange(node);
		if (auto *var = node.oC_Variable()) {
			elem.variable = TransformIdentifier(*var);
		}
		if (auto *labels = node.oC_NodeLabels()) {
			for (auto *label : labels->oC_NodeLabel()) {
				elem.labels.push_back(TransformIdentifier(*label->oC_LabelName()));
			}
		}
		AppendInlineProperties(node.oC_Properties(), elem, inline_predicates);
		return elem;
	}

	GqlPatternElement TransformRelationshipPattern(CypherParser::OC_RelationshipPatternContext &rel, uint8_t path_search,
	                                               vector<shared_ptr<GqlExpression>> &inline_predicates) {
		GqlPatternElement elem;
		elem.type = GqlPatternElementType::EDGE;
		elem.source = SourceRange(rel);

		const bool has_left = rel.oC_LeftArrowHead() != nullptr;
		const bool has_right = rel.oC_RightArrowHead() != nullptr;
		if (has_left && has_right) {
			elem.edge_direction = GqlEdgeDirection::LEFT_OR_RIGHT;
		} else if (has_left) {
			elem.edge_direction = GqlEdgeDirection::LEFT;
		} else if (has_right) {
			elem.edge_direction = GqlEdgeDirection::RIGHT;
		} else {
			elem.edge_direction = GqlEdgeDirection::ANY;
		}

		if (auto *detail = rel.oC_RelationshipDetail()) {
			if (auto *var = detail->oC_Variable()) {
				elem.variable = TransformIdentifier(*var);
			}
			if (auto *types = detail->oC_RelationshipTypes()) {
				auto names = types->oC_RelTypeName();
				if (names.size() == 1) {
					elem.labels.push_back(TransformIdentifier(*names[0]));
				} else if (names.size() > 1) {
					shared_ptr<GqlExpression> disj;
					for (auto *t : names) {
						auto leaf = make_shared_ptr<GqlExpression>();
						leaf->type = GqlExpressionType::LABELED;
						leaf->property = TransformIdentifier(*t);
						leaf->source = leaf->property.source;
						disj = disj ? MakeBinaryExpr(GqlBinaryOperator::OR, std::move(disj), std::move(leaf),
						                             SourceRange(*types))
						            : std::move(leaf);
					}
					elem.label_expression = std::move(disj);
				}
			}
			if (auto *range = detail->oC_RangeLiteral()) {
				ApplyRangeLiteral(*range, elem, path_search);
			}
			AppendInlineProperties(detail->oC_Properties(), elem, inline_predicates);
		}

		if (path_search != 0 && !elem.quantified) {
			elem.quantified = true;
			elem.unbounded = false;
			elem.minimum_repetitions = 1;
			elem.maximum_repetitions = 1;
			elem.shortest = path_search;
			elem.quantifier_source = elem.source;
		}
		return elem;
	}

	void ApplyRangeLiteral(CypherParser::OC_RangeLiteralContext &range, GqlPatternElement &elem, uint8_t path_search) {
		if (!elem.variable.IsEmpty() && path_search != GQL_PATH_SEARCH_ALL) {
			throw NotImplementedException("Cypher variable-length relationship variables outside allShortestPaths");
		}
		bool has_dots = false;
		idx_t dots_pos = DConstants::INVALID_INDEX;
		for (auto *child : range.children) {
			if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(child)) {
				if (term->getText() == "..") {
					has_dots = true;
					dots_pos = term->getSymbol()->getStartIndex();
					break;
				}
			}
		}
		auto ints = range.oC_IntegerLiteral();
		auto parse_bound = [&](CypherParser::OC_IntegerLiteralContext *lit) -> idx_t {
			auto s = ParseIntegerLiteralText(*lit);
			return static_cast<idx_t>(std::strtoull(s.c_str(), nullptr, 10));
		};

		idx_t min_rep = 1;
		idx_t max_rep = 1;
		bool unbounded = false;

		if (!has_dots) {
			if (ints.empty()) {
				// *  => 1..unbounded
				min_rep = 1;
				max_rep = 1;
				unbounded = true;
			} else {
				// *k => exact k hops
				min_rep = parse_bound(ints[0]);
				max_rep = min_rep;
				unbounded = false;
			}
		} else {
			CypherParser::OC_IntegerLiteralContext *lower = nullptr;
			CypherParser::OC_IntegerLiteralContext *upper = nullptr;
			for (auto *lit : ints) {
				if (lit->getStart()->getStartIndex() < dots_pos) {
					lower = lit;
				} else {
					upper = lit;
				}
			}
			min_rep = lower ? parse_bound(lower) : 1;
			if (upper) {
				max_rep = parse_bound(upper);
				unbounded = false;
			} else {
				max_rep = min_rep;
				unbounded = true;
			}
		}

		if (!unbounded) {
			if (min_rep == 0 || max_rep == 0 || min_rep > max_rep || max_rep > CYPHER_MAX_FINITE_PATH_BOUND) {
				throw NotImplementedException("Cypher finite path length bounds must satisfy 1 <= min <= max <= 64");
			}
		} else if (min_rep > CYPHER_MAX_FINITE_PATH_BOUND) {
			throw NotImplementedException("Cypher path lower bound exceeds supported maximum 64");
		}

		elem.quantified = true;
		elem.unbounded = unbounded;
		elem.minimum_repetitions = min_rep;
		elem.maximum_repetitions = max_rep;
		elem.shortest = path_search;
		elem.quantifier_source = SourceRange(range);
	}

	void TransformCreatePattern(CypherParser::OC_PatternContext &ctx, GqlInsertStatement &insert,
	                            unordered_map<string, idx_t> &vertex_map, unordered_map<string, idx_t> &edge_map,
	                            bool allow_expressions) {
		for (auto *part : ctx.oC_PatternPart()) {
			if (part->oC_Variable()) {
				throw NotImplementedException("Path variable assignment in Cypher CREATE");
			}
			auto *anon = part->oC_AnonymousPatternPart();
			if (!anon || anon->oC_ShortestPathPattern()) {
				throw ParserException("shortestPath is not valid in Cypher CREATE");
			}
			auto *elem = anon->oC_PatternElement();
			while (elem && !elem->oC_NodePattern() && elem->oC_PatternElement()) {
				elem = elem->oC_PatternElement();
			}
			if (!elem || !elem->oC_NodePattern()) {
				throw ParserException("Invalid node pattern in Cypher CREATE");
			}

			auto add_or_reuse_node = [&](CypherParser::OC_NodePatternContext &node) -> idx_t {
				GqlInsertElement v;
				v.source = SourceRange(node);
				if (auto *var = node.oC_Variable()) {
					v.variable = TransformIdentifier(*var);
				}
				if (auto *labels = node.oC_NodeLabels()) {
					for (auto *label : labels->oC_NodeLabel()) {
						v.labels.push_back(TransformIdentifier(*label->oC_LabelName()));
					}
				}
				if (auto *props = node.oC_Properties()) {
					ExtractInsertProperties(*props, v.properties, allow_expressions);
				}
				if (!v.variable.IsEmpty()) {
					auto it = vertex_map.find(v.variable.value);
					if (it != vertex_map.end()) {
						if (!v.labels.empty() || !v.properties.empty()) {
							throw BinderException("Cypher CREATE cannot redeclare labels or properties on variable '%s'",
							                      v.variable.value);
						}
						return it->second;
					}
					idx_t idx = insert.vertices.size();
					vertex_map.emplace(v.variable.value, idx);
					insert.vertices.push_back(std::move(v));
					return idx;
				}
				idx_t idx = insert.vertices.size();
				insert.vertices.push_back(std::move(v));
				return idx;
			};

			idx_t left_vertex = add_or_reuse_node(*elem->oC_NodePattern());
			for (auto *chain : elem->oC_PatternElementChain()) {
				idx_t right_vertex = add_or_reuse_node(*chain->oC_NodePattern());
				auto *rel = chain->oC_RelationshipPattern();
				const bool has_left = rel->oC_LeftArrowHead() != nullptr;
				const bool has_right = rel->oC_RightArrowHead() != nullptr;
				if (has_left == has_right) {
					throw ParserException("Cypher CREATE relationships must be directed (-[...]-> or <-[...]-)");
				}
				GqlInsertEdge edge;
				edge.source = SourceRange(*rel);
				edge.source_vertex = has_right ? left_vertex : right_vertex;
				edge.target_vertex = has_right ? right_vertex : left_vertex;
				if (auto *detail = rel->oC_RelationshipDetail()) {
					if (detail->oC_RangeLiteral()) {
						throw ParserException("Variable-length relationships are not valid in Cypher CREATE");
					}
					if (auto *var = detail->oC_Variable()) {
						edge.variable = TransformIdentifier(*var);
					}
					if (auto *types = detail->oC_RelationshipTypes()) {
						auto names = types->oC_RelTypeName();
						if (names.size() != 1) {
							throw ParserException("Cypher CREATE relationships must specify exactly one type");
						}
						edge.labels.push_back(TransformIdentifier(*names[0]));
					}
					if (auto *props = detail->oC_Properties()) {
						ExtractInsertProperties(*props, edge.properties, allow_expressions);
					}
				}
				idx_t edge_idx = insert.edges.size();
				if (!edge.variable.IsEmpty()) {
					edge_map.emplace(edge.variable.value, edge_idx);
				}
				insert.edges.push_back(std::move(edge));
				left_vertex = right_vertex;
			}
		}
	}

	void ExtractInsertProperties(CypherParser::OC_PropertiesContext &props, vector<GqlPropertyAssignment> &out,
	                             bool allow_expressions) {
		auto *map = props.oC_MapLiteral();
		if (!map) {
			throw NotImplementedException("Cypher parameter property maps in CREATE");
		}
		auto keys = map->oC_PropertyKeyName();
		auto values = map->oC_Expression();
		for (idx_t i = 0; i < keys.size(); i++) {
			GqlPropertyAssignment assign;
			assign.source = SourceRange(*keys[i]);
			assign.name = TransformIdentifier(*keys[i]);
			if (allow_expressions) {
				assign.expression = TransformExpression(*values[i]);
			} else if (!TryExtractLiteral(*values[i], assign.value)) {
				throw NotImplementedException("Non-literal property expressions in standalone Cypher CREATE");
			}
			out.push_back(std::move(assign));
		}
	}

	void TransformSetClause(CypherParser::OC_SetContext &set_ctx, GqlMatchStatement &match) {
		for (auto *item : set_ctx.oC_SetItem()) {
			auto item_source = SourceRange(*item);
			if (auto *prop_expr = item->oC_PropertyExpression()) {
				auto lookups = prop_expr->oC_PropertyLookup();
				if (lookups.size() != 1 || !prop_expr->oC_Atom()->oC_Variable()) {
					throw NotImplementedException("Cypher SET requires simple variable.property target");
				}
				GqlMutation mut;
				mut.type = GqlMutationType::SET_PROPERTY;
				mut.variable = TransformIdentifier(*prop_expr->oC_Atom()->oC_Variable());
				mut.name = TransformIdentifier(*lookups[0]->oC_PropertyKeyName());
				mut.value = TransformExpression(*item->oC_Expression());
				mut.source = item_source;
				match.mutations.push_back(std::move(mut));
			} else if (auto *labels = item->oC_NodeLabels()) {
				auto var = TransformIdentifier(*item->oC_Variable());
				for (auto *label : labels->oC_NodeLabel()) {
					GqlMutation mut;
					mut.type = GqlMutationType::SET_LABEL;
					mut.variable = var;
					mut.name = TransformIdentifier(*label->oC_LabelName());
					mut.source = mut.name.source;
					match.mutations.push_back(std::move(mut));
				}
			} else if (auto *var_ctx = item->oC_Variable()) {
				auto var = TransformIdentifier(*var_ctx);
				bool is_merge = false;
				for (auto *child : item->children) {
					if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(child)) {
						if (term->getText() == "+=") {
							is_merge = true;
							break;
						}
					}
				}
				// Check if RHS is a map literal `{k: v, ...}`.
				if (auto *map = TryExtractMapLiteral(*item->oC_Expression())) {
					if (!is_merge) {
						GqlMutation clear_mut;
						clear_mut.type = GqlMutationType::CLEAR_PROPERTIES;
						clear_mut.variable = var;
						clear_mut.source = item_source;
						match.mutations.push_back(std::move(clear_mut));
					}
					auto keys = map->oC_PropertyKeyName();
					auto vals = map->oC_Expression();
					if (keys.empty() && is_merge) {
						GqlMutation merge_mut;
						merge_mut.type = GqlMutationType::MERGE_PROPERTIES;
						merge_mut.variable = var;
						merge_mut.source = item_source;
						match.mutations.push_back(std::move(merge_mut));
					}
					for (idx_t i = 0; i < keys.size(); i++) {
						GqlMutation prop_mut;
						prop_mut.type = GqlMutationType::SET_PROPERTY;
						prop_mut.variable = var;
						prop_mut.name = TransformIdentifier(*keys[i]);
						prop_mut.value = TransformExpression(*vals[i]);
						prop_mut.source = SourceRange(*keys[i]);
						match.mutations.push_back(std::move(prop_mut));
					}
				} else {
					GqlMutation mut;
					mut.type = is_merge ? GqlMutationType::MERGE_PROPERTIES : GqlMutationType::SET_PROPERTIES;
					mut.variable = std::move(var);
					mut.value = TransformExpression(*item->oC_Expression());
					mut.source = item_source;
					match.mutations.push_back(std::move(mut));
				}
			}
		}
	}

	void TransformRemoveClause(CypherParser::OC_RemoveContext &rem_ctx, GqlMatchStatement &match) {
		for (auto *item : rem_ctx.oC_RemoveItem()) {
			if (auto *labels = item->oC_NodeLabels()) {
				auto var = TransformIdentifier(*item->oC_Variable());
				for (auto *label : labels->oC_NodeLabel()) {
					GqlMutation mut;
					mut.type = GqlMutationType::REMOVE_LABEL;
					mut.variable = var;
					mut.name = TransformIdentifier(*label->oC_LabelName());
					mut.source = mut.name.source;
					match.mutations.push_back(std::move(mut));
				}
			} else if (auto *prop_expr = item->oC_PropertyExpression()) {
				auto lookups = prop_expr->oC_PropertyLookup();
				if (lookups.size() != 1 || !prop_expr->oC_Atom()->oC_Variable()) {
					throw NotImplementedException("Cypher REMOVE requires simple variable.property target");
				}
				GqlMutation mut;
				mut.type = GqlMutationType::REMOVE_PROPERTY;
				mut.variable = TransformIdentifier(*prop_expr->oC_Atom()->oC_Variable());
				mut.name = TransformIdentifier(*lookups[0]->oC_PropertyKeyName());
				mut.source = SourceRange(*item);
				match.mutations.push_back(std::move(mut));
			}
		}
	}

	void TransformDeleteClause(CypherParser::OC_DeleteContext &del_ctx, GqlMatchStatement &match) {
		const bool detach = del_ctx.DETACH() != nullptr;
		for (auto *expr : del_ctx.oC_Expression()) {
			GqlMutation mut;
			mut.type = GqlMutationType::DELETE_ELEMENT;
			mut.detach = detach;
			mut.source = SourceRange(*expr);
			auto target = TransformExpression(*expr);
			if (target->type == GqlExpressionType::VARIABLE_REFERENCE) {
				mut.variable = target->variable;
			}
			mut.target = std::move(target);
			match.mutations.push_back(std::move(mut));
		}
	}

	CypherParser::OC_MapLiteralContext *TryExtractMapLiteral(CypherParser::OC_ExpressionContext &ctx) {
		auto *or_e = ctx.oC_OrExpression();
		if (!or_e || or_e->oC_XorExpression().size() != 1) {
			return nullptr;
		}
		auto *xor_e = or_e->oC_XorExpression(0);
		if (xor_e->oC_AndExpression().size() != 1) {
			return nullptr;
		}
		auto *and_e = xor_e->oC_AndExpression(0);
		if (and_e->oC_NotExpression().size() != 1) {
			return nullptr;
		}
		auto *not_e = and_e->oC_NotExpression(0);
		if (!not_e->NOT().empty()) {
			return nullptr;
		}
		auto *cmp = not_e->oC_ComparisonExpression();
		if (!cmp->oC_PartialComparisonExpression().empty()) {
			return nullptr;
		}
		auto *sln = cmp->oC_StringListNullPredicateExpression();
		if (!sln->oC_StringPredicateExpression().empty() || !sln->oC_ListPredicateExpression().empty() ||
		    !sln->oC_NullPredicateExpression().empty()) {
			return nullptr;
		}
		auto *add = sln->oC_AddOrSubtractExpression();
		if (add->oC_MultiplyDivideModuloExpression().size() != 1) {
			return nullptr;
		}
		auto *mul = add->oC_MultiplyDivideModuloExpression(0);
		if (mul->oC_PowerOfExpression().size() != 1) {
			return nullptr;
		}
		auto *pow = mul->oC_PowerOfExpression(0);
		if (pow->oC_UnaryAddOrSubtractExpression().size() != 1) {
			return nullptr;
		}
		auto *un = pow->oC_UnaryAddOrSubtractExpression(0);
		if (un->children.size() != 1) {
			return nullptr;
		}
		auto *na = un->oC_NonArithmeticOperatorExpression();
		if (!na->oC_ListOperatorExpression().empty() || !na->oC_PropertyLookup().empty() || na->oC_NodeLabels()) {
			return nullptr;
		}
		auto *atom = na->oC_Atom();
		if (auto *lit = atom->oC_Literal()) {
			return lit->oC_MapLiteral();
		}
		return nullptr;
	}

	bool TryExtractLiteral(CypherParser::OC_ExpressionContext &ctx, GqlLiteral &out) {
		auto expr = TransformExpression(ctx);
		if (expr->type == GqlExpressionType::LITERAL) {
			out = expr->literal;
			return true;
		}
		if (expr->type == GqlExpressionType::UNARY && expr->left && expr->left->type == GqlExpressionType::LITERAL &&
		    (expr->left->literal.type == GqlLiteralType::INTEGER ||
		     expr->left->literal.type == GqlLiteralType::DOUBLE ||
		     expr->left->literal.type == GqlLiteralType::DECIMAL)) {
			out = expr->left->literal;
			if (expr->unary_operator == GqlUnaryOperator::MINUS) {
				out.value = "-" + out.value;
			}
			out.source = expr->source;
			return true;
		}
		return false;
	}

	shared_ptr<GqlExpression> TransformExpression(CypherParser::OC_ExpressionContext &ctx) {
		return TransformOr(*ctx.oC_OrExpression());
	}

	shared_ptr<GqlExpression> TransformOr(CypherParser::OC_OrExpressionContext &ctx) {
		auto parts = ctx.oC_XorExpression();
		auto acc = TransformXor(*parts[0]);
		for (idx_t i = 1; i < parts.size(); i++) {
			acc = MakeBinaryExpr(GqlBinaryOperator::OR, std::move(acc), TransformXor(*parts[i]), SourceRange(ctx));
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformXor(CypherParser::OC_XorExpressionContext &ctx) {
		auto parts = ctx.oC_AndExpression();
		auto acc = TransformAnd(*parts[0]);
		for (idx_t i = 1; i < parts.size(); i++) {
			acc = MakeBinaryExpr(GqlBinaryOperator::XOR, std::move(acc), TransformAnd(*parts[i]), SourceRange(ctx));
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformAnd(CypherParser::OC_AndExpressionContext &ctx) {
		auto parts = ctx.oC_NotExpression();
		auto acc = TransformNot(*parts[0]);
		for (idx_t i = 1; i < parts.size(); i++) {
			acc = MakeBinaryExpr(GqlBinaryOperator::AND, std::move(acc), TransformNot(*parts[i]), SourceRange(ctx));
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformNot(CypherParser::OC_NotExpressionContext &ctx) {
		auto acc = TransformComparison(*ctx.oC_ComparisonExpression());
		const auto not_count = ctx.NOT().size();
		if (not_count % 2 == 1) {
			acc = MakeUnaryExpr(GqlUnaryOperator::NOT, std::move(acc), SourceRange(ctx));
		}
		return acc;
	}

	static GqlBinaryOperator PartialComparisonOp(CypherParser::OC_PartialComparisonExpressionContext &part) {
		for (auto *child : part.children) {
			if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(child)) {
				auto t = term->getText();
				if (t == "=") {
					return GqlBinaryOperator::EQUAL;
				}
				if (t == "<>") {
					return GqlBinaryOperator::NOT_EQUAL;
				}
				if (t == "<") {
					return GqlBinaryOperator::LESS_THAN;
				}
				if (t == ">") {
					return GqlBinaryOperator::GREATER_THAN;
				}
				if (t == "<=") {
					return GqlBinaryOperator::LESS_THAN_OR_EQUAL;
				}
				if (t == ">=") {
					return GqlBinaryOperator::GREATER_THAN_OR_EQUAL;
				}
			}
		}
		throw InternalException("Unknown Cypher comparison operator");
	}

	shared_ptr<GqlExpression> TransformComparison(CypherParser::OC_ComparisonExpressionContext &ctx) {
		auto lhs = TransformStringListNull(*ctx.oC_StringListNullPredicateExpression());
		auto partials = ctx.oC_PartialComparisonExpression();
		if (partials.empty()) {
			return lhs;
		}
		shared_ptr<GqlExpression> result;
		auto prev = std::move(lhs);
		for (auto *part : partials) {
			auto op = PartialComparisonOp(*part);
			auto rhs = TransformStringListNull(*part->oC_StringListNullPredicateExpression());
			auto cmp = MakeBinaryExpr(op, prev, rhs, SourceRange(*part));
			result = result ? MakeBinaryExpr(GqlBinaryOperator::AND, std::move(result), std::move(cmp), SourceRange(ctx))
			                : std::move(cmp);
			prev = std::move(rhs);
		}
		return result;
	}

	shared_ptr<GqlExpression> TransformStringListNull(CypherParser::OC_StringListNullPredicateExpressionContext &ctx) {
		auto acc = TransformAddSub(*ctx.oC_AddOrSubtractExpression());
		for (auto *child : ctx.children) {
			if (auto *sp = dynamic_cast<CypherParser::OC_StringPredicateExpressionContext *>(child)) {
				auto rhs = TransformAddSub(*sp->oC_AddOrSubtractExpression());
				string fn = sp->STARTS() ? "starts_with" : (sp->ENDS() ? "ends_with" : "contains");
				acc = MakeFuncExpr(std::move(fn), {std::move(acc), std::move(rhs)}, SourceRange(*sp));
			} else if (auto *lp = dynamic_cast<CypherParser::OC_ListPredicateExpressionContext *>(child)) {
				auto list_expr = TransformAddSub(*lp->oC_AddOrSubtractExpression());
				// DuckDB list_contains(list, element) takes the list first, element second.
				acc = MakeFuncExpr("list_contains", {std::move(list_expr), std::move(acc)}, SourceRange(*lp));
			} else if (auto *np = dynamic_cast<CypherParser::OC_NullPredicateExpressionContext *>(child)) {
				auto expr = make_shared_ptr<GqlExpression>();
				expr->type = GqlExpressionType::IS_NULL;
				expr->negated = np->NOT() != nullptr;
				expr->left = std::move(acc);
				expr->source = SourceRange(*np);
				acc = std::move(expr);
			}
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformAddSub(CypherParser::OC_AddOrSubtractExpressionContext &ctx) {
		shared_ptr<GqlExpression> acc;
		GqlBinaryOperator pending_op = GqlBinaryOperator::ADD;
		for (auto *child : ctx.children) {
			if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(child)) {
				auto t = term->getText();
				if (t == "+") {
					pending_op = GqlBinaryOperator::ADD;
				} else if (t == "-") {
					pending_op = GqlBinaryOperator::SUBTRACT;
				}
			} else if (auto *mul = dynamic_cast<CypherParser::OC_MultiplyDivideModuloExpressionContext *>(child)) {
				auto rhs = TransformMulDivMod(*mul);
				acc = acc ? MakeBinaryExpr(pending_op, std::move(acc), std::move(rhs), SourceRange(ctx))
				          : std::move(rhs);
			}
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformMulDivMod(CypherParser::OC_MultiplyDivideModuloExpressionContext &ctx) {
		shared_ptr<GqlExpression> acc;
		char pending_op = '*';
		for (auto *child : ctx.children) {
			if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(child)) {
				auto t = term->getText();
				if (t == "*" || t == "/" || t == "%") {
					pending_op = t[0];
				}
			} else if (auto *pow_ctx = dynamic_cast<CypherParser::OC_PowerOfExpressionContext *>(child)) {
				auto rhs = TransformPower(*pow_ctx);
				if (!acc) {
					acc = std::move(rhs);
				} else if (pending_op == '%') {
					acc = MakeFuncExpr("mod", {std::move(acc), std::move(rhs)}, SourceRange(ctx));
				} else {
					acc = MakeBinaryExpr(pending_op == '*' ? GqlBinaryOperator::MULTIPLY : GqlBinaryOperator::DIVIDE,
					                     std::move(acc), std::move(rhs), SourceRange(ctx));
				}
			}
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformPower(CypherParser::OC_PowerOfExpressionContext &ctx) {
		auto parts = ctx.oC_UnaryAddOrSubtractExpression();
		auto acc = TransformUnary(*parts[0]);
		for (idx_t i = 1; i < parts.size(); i++) {
			acc = MakeFuncExpr("pow", {std::move(acc), TransformUnary(*parts[i])}, SourceRange(ctx));
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformUnary(CypherParser::OC_UnaryAddOrSubtractExpressionContext &ctx) {
		auto inner = TransformNonArithmetic(*ctx.oC_NonArithmeticOperatorExpression());
		for (auto *child : ctx.children) {
			if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(child)) {
				auto t = term->getText();
				if (t == "-") {
					return MakeUnaryExpr(GqlUnaryOperator::MINUS, std::move(inner), SourceRange(ctx));
				}
				if (t == "+") {
					return MakeUnaryExpr(GqlUnaryOperator::PLUS, std::move(inner), SourceRange(ctx));
				}
			}
		}
		return inner;
	}

	shared_ptr<GqlExpression> TransformNonArithmetic(CypherParser::OC_NonArithmeticOperatorExpressionContext &ctx) {
		auto acc = TransformAtom(*ctx.oC_Atom());
		for (auto *child : ctx.children) {
			if (auto *prop = dynamic_cast<CypherParser::OC_PropertyLookupContext *>(child)) {
				auto expr = make_shared_ptr<GqlExpression>();
				expr->type = GqlExpressionType::PROPERTY_REFERENCE;
				expr->left = std::move(acc);
				expr->property = TransformIdentifier(*prop->oC_PropertyKeyName());
				expr->source = SourceRange(*prop);
				acc = std::move(expr);
			} else if (auto *list_op = dynamic_cast<CypherParser::OC_ListOperatorExpressionContext *>(child)) {
				auto op_source = SourceRange(*list_op);
				bool is_slice = false;
				CypherParser::OC_ExpressionContext *start_ctx = nullptr;
				CypherParser::OC_ExpressionContext *end_ctx = nullptr;
				for (auto *lchild : list_op->children) {
					if (auto *term = dynamic_cast<antlr4::tree::TerminalNode *>(lchild)) {
						if (term->getText() == "..") {
							is_slice = true;
						}
					} else if (auto *expr_child = dynamic_cast<CypherParser::OC_ExpressionContext *>(lchild)) {
						if (!is_slice) {
							start_ctx = expr_child;
						} else {
							end_ctx = expr_child;
						}
					}
				}
				if (is_slice) {
					auto zero = MakeLiteralExpr(GqlLiteralType::INTEGER, "0", op_source);
					auto one = MakeLiteralExpr(GqlLiteralType::INTEGER, "1", op_source);
					shared_ptr<GqlExpression> begin_expr;
					if (start_ctx) {
						auto raw_s = TransformExpression(*start_ctx);
						auto is_neg = MakeBinaryExpr(GqlBinaryOperator::LESS_THAN, raw_s, zero, op_source);
						auto plus_one = MakeBinaryExpr(GqlBinaryOperator::ADD, raw_s, one, op_source);
						begin_expr = MakeFuncExpr("__gql_case", {std::move(is_neg), raw_s, std::move(plus_one)}, op_source);
					} else {
						begin_expr = one;
					}
					shared_ptr<GqlExpression> end_expr;
					if (end_ctx) {
						auto raw_e = TransformExpression(*end_ctx);
						auto is_neg = MakeBinaryExpr(GqlBinaryOperator::LESS_THAN, raw_e, zero, op_source);
						auto len_e = MakeFuncExpr("len", {acc}, op_source);
						auto from_end = MakeBinaryExpr(GqlBinaryOperator::ADD, std::move(len_e), raw_e, op_source);
						end_expr = MakeFuncExpr("__gql_case", {std::move(is_neg), std::move(from_end), raw_e}, op_source);
					} else {
						end_expr = MakeFuncExpr("len", {acc}, op_source);
					}
					acc = MakeFuncExpr("list_slice", {std::move(acc), std::move(begin_expr), std::move(end_expr)}, op_source);
				} else {
					auto raw_idx = TransformExpression(*list_op->oC_Expression(0));
					// Cypher list subscript is 0-based (with negative indices from the end);
					// DuckDB list_extract is 1-based (with negative indices from the end).
					auto zero = MakeLiteralExpr(GqlLiteralType::INTEGER, "0", op_source);
					auto one = MakeLiteralExpr(GqlLiteralType::INTEGER, "1", op_source);
					auto is_neg = MakeBinaryExpr(GqlBinaryOperator::LESS_THAN, raw_idx, zero, op_source);
					auto plus_one = MakeBinaryExpr(GqlBinaryOperator::ADD, raw_idx, one, op_source);
					auto adjusted = MakeFuncExpr("__gql_case", {std::move(is_neg), raw_idx, std::move(plus_one)}, op_source);
					acc = MakeFuncExpr("list_extract", {std::move(acc), std::move(adjusted)}, op_source);
				}
			} else if (auto *labels = dynamic_cast<CypherParser::OC_NodeLabelsContext *>(child)) {
				shared_ptr<GqlExpression> label_pred;
				for (auto *label : labels->oC_NodeLabel()) {
					auto pred = make_shared_ptr<GqlExpression>();
					pred->type = GqlExpressionType::LABELED;
					pred->left = acc;
					pred->property = TransformIdentifier(*label->oC_LabelName());
					pred->source = SourceRange(*label);
					label_pred = label_pred ? MakeBinaryExpr(GqlBinaryOperator::AND, std::move(label_pred),
					                                         std::move(pred), SourceRange(*labels))
					                        : std::move(pred);
				}
				acc = std::move(label_pred);
			}
		}
		return acc;
	}

	shared_ptr<GqlExpression> TransformAtom(CypherParser::OC_AtomContext &ctx) {
		if (auto *lit = ctx.oC_Literal()) {
			return TransformLiteral(*lit);
		}
		if (auto *param = ctx.oC_Parameter()) {
			return TransformParameter(*param);
		}
		if (auto *case_ctx = ctx.oC_CaseExpression()) {
			return TransformCase(*case_ctx);
		}
		if (ctx.COUNT()) {
			return MakeFuncExpr("count", {}, SourceRange(ctx), true, false);
		}
		if (auto *lc = ctx.oC_ListComprehension()) {
			return TransformListComprehension(*lc);
		}
		if (ctx.oC_PatternComprehension()) {
			throw NotImplementedException("Cypher pattern comprehensions [(a)-[:R]->(b) | expr]");
		}
		if (auto *q = ctx.oC_Quantifier()) {
			return TransformQuantifier(*q);
		}
		if (auto *pat_pred = ctx.oC_PatternPredicate()) {
			return TransformPatternPredicate(*pat_pred);
		}
		if (auto *paren = ctx.oC_ParenthesizedExpression()) {
			return TransformExpression(*paren->oC_Expression());
		}
		if (auto *fn = ctx.oC_FunctionInvocation()) {
			return TransformFunctionInvocation(*fn);
		}
		if (auto *exists = ctx.oC_ExistentialSubquery()) {
			return TransformExistentialSubquery(*exists);
		}
		if (auto *var = ctx.oC_Variable()) {
			return MakeVarRefExpr(TransformIdentifier(*var));
		}
		throw InternalException("Unhandled Cypher atom expression");
	}

	shared_ptr<GqlExpression> TransformLiteral(CypherParser::OC_LiteralContext &ctx) {
		auto src = SourceRange(ctx);
		if (auto *b = ctx.oC_BooleanLiteral()) {
			return MakeLiteralExpr(GqlLiteralType::BOOLEAN, b->TRUE() ? "true" : "false", src);
		}
		if (ctx.NULL_()) {
			return MakeLiteralExpr(GqlLiteralType::NULL_VALUE, "", src);
		}
		if (auto *num = ctx.oC_NumberLiteral()) {
			if (auto *dbl = num->oC_DoubleLiteral()) {
				return MakeLiteralExpr(GqlLiteralType::DOUBLE, dbl->getText(), src);
			}
			if (auto *integer = num->oC_IntegerLiteral()) {
				return MakeLiteralExpr(GqlLiteralType::INTEGER, ParseIntegerLiteralText(*integer), src);
			}
		}
		if (auto *str = ctx.StringLiteral()) {
			return MakeLiteralExpr(GqlLiteralType::STRING, UnescapeCypherString(str->getText()), src);
		}
		if (auto *list = ctx.oC_ListLiteral()) {
			auto expr = make_shared_ptr<GqlExpression>();
			expr->type = GqlExpressionType::LIST_CONSTRUCTOR;
			expr->source = src;
			for (auto *elem : list->oC_Expression()) {
				expr->arguments.push_back(TransformExpression(*elem));
			}
			return expr;
		}
		if (auto *map = ctx.oC_MapLiteral()) {
			auto expr = make_shared_ptr<GqlExpression>();
			expr->type = GqlExpressionType::RECORD_CONSTRUCTOR;
			expr->source = src;
			auto keys = map->oC_PropertyKeyName();
			auto vals = map->oC_Expression();
			for (idx_t i = 0; i < keys.size(); i++) {
				expr->field_names.push_back(TransformIdentifier(*keys[i]));
				expr->arguments.push_back(TransformExpression(*vals[i]));
			}
			return expr;
		}
		throw InternalException("Unhandled Cypher literal");
	}

	shared_ptr<GqlExpression> TransformParameter(CypherParser::OC_ParameterContext &ctx) {
		auto src = SourceRange(ctx);
		string name;
		if (auto *sym = ctx.oC_SymbolicName()) {
			name = TransformIdentifier(*sym).value;
		} else if (auto *num = ctx.DecimalInteger()) {
			name = num->getText();
		} else {
			throw ParserException("Invalid Cypher parameter");
		}
		RecordParameter(name);
		return MakeLiteralExpr(GqlLiteralType::PARAMETER, std::move(name), src);
	}

	shared_ptr<GqlExpression> TransformCase(CypherParser::OC_CaseExpressionContext &ctx) {
		auto src = SourceRange(ctx);
		auto exprs = ctx.oC_Expression();
		const bool has_else = ctx.ELSE() != nullptr;
		shared_ptr<GqlExpression> test_expr;
		shared_ptr<GqlExpression> else_expr;
		if (has_else && exprs.size() == 2) {
			test_expr = TransformExpression(*exprs[0]);
			else_expr = TransformExpression(*exprs[1]);
		} else if (has_else && exprs.size() == 1) {
			else_expr = TransformExpression(*exprs[0]);
		} else if (!has_else && exprs.size() == 1) {
			test_expr = TransformExpression(*exprs[0]);
		}

		vector<shared_ptr<GqlExpression>> args;
		for (auto *alt : ctx.oC_CaseAlternative()) {
			auto when_expr = TransformExpression(*alt->oC_Expression(0));
			if (test_expr) {
				when_expr = MakeBinaryExpr(GqlBinaryOperator::EQUAL, test_expr, std::move(when_expr), SourceRange(*alt));
			}
			auto then_expr = TransformExpression(*alt->oC_Expression(1));
			args.push_back(std::move(when_expr));
			args.push_back(std::move(then_expr));
		}
		if (else_expr) {
			args.push_back(std::move(else_expr));
		}
		return MakeFuncExpr("__gql_case", std::move(args), src);
	}

	shared_ptr<GqlExpression> TransformListComprehension(CypherParser::OC_ListComprehensionContext &ctx) {
		auto src = SourceRange(ctx);
		auto *filter = ctx.oC_FilterExpression();
		if (!filter || !filter->oC_IdInColl()) {
			throw InternalException("Invalid Cypher list comprehension");
		}
		auto *id_in_coll = filter->oC_IdInColl();
		auto loop_var = TransformIdentifier(*id_in_coll->oC_Variable());
		auto *coll_expr = id_in_coll->oC_Expression();

		// Fast path: `[n IN nodes(p) | n.prop]` -> `__gql_path_values(p, 'prop')`
		if (!filter->oC_Where() && ctx.oC_Expression()) {
			if (auto *fn = TryExtractFunctionInvocation(*coll_expr)) {
				auto fn_name = LowerFunctionName(*fn->oC_FunctionName());
				if (fn_name == "nodes" && fn->oC_Expression().size() == 1 && !fn->DISTINCT()) {
					auto path_expr = TransformExpression(*fn->oC_Expression(0));
					auto map_expr = TransformExpression(*ctx.oC_Expression());
					if (path_expr->type == GqlExpressionType::VARIABLE_REFERENCE &&
					    map_expr->type == GqlExpressionType::PROPERTY_REFERENCE && map_expr->left &&
					    map_expr->left->type == GqlExpressionType::VARIABLE_REFERENCE &&
					    map_expr->left->variable.value == loop_var.value) {
						auto prop_lit =
						    MakeLiteralExpr(GqlLiteralType::STRING, map_expr->property.value, map_expr->property.source);
						return MakeFuncExpr("__gql_path_values", {std::move(path_expr), std::move(prop_lit)}, src);
					}
				}
			}
		}

		auto list_expr = TransformExpression(*coll_expr);
		auto var_lit = MakeLiteralExpr(GqlLiteralType::STRING, loop_var.value, loop_var.source);
		if (auto *where = filter->oC_Where()) {
			auto pred = TransformExpression(*where->oC_Expression());
			list_expr = MakeFuncExpr("__gql_list_filter", {std::move(list_expr), var_lit, std::move(pred)}, src);
		}
		if (auto *map_ctx = ctx.oC_Expression()) {
			auto map_expr = TransformExpression(*map_ctx);
			list_expr = MakeFuncExpr("__gql_list_transform", {std::move(list_expr), var_lit, std::move(map_expr)}, src);
		}
		return list_expr;
	}

	shared_ptr<GqlExpression> TransformQuantifier(CypherParser::OC_QuantifierContext &ctx) {
		auto src = SourceRange(ctx);
		auto *filter = ctx.oC_FilterExpression();
		if (!filter || !filter->oC_IdInColl()) {
			throw InternalException("Invalid Cypher quantifier");
		}
		auto *id_in_coll = filter->oC_IdInColl();
		auto loop_var = TransformIdentifier(*id_in_coll->oC_Variable());
		auto list_expr = TransformExpression(*id_in_coll->oC_Expression());
		auto var_lit = MakeLiteralExpr(GqlLiteralType::STRING, loop_var.value, loop_var.source);
		auto pred = filter->oC_Where() ? TransformExpression(*filter->oC_Where()->oC_Expression())
		                               : MakeLiteralExpr(GqlLiteralType::BOOLEAN, "true", src);

		auto is_null = make_shared_ptr<GqlExpression>();
		is_null->type = GqlExpressionType::IS_NULL;
		is_null->left = list_expr;
		is_null->source = src;
		auto null_lit = MakeLiteralExpr(GqlLiteralType::NULL_VALUE, "", src);

		shared_ptr<GqlExpression> result_expr;
		if (ctx.ALL()) {
			auto mapped = MakeFuncExpr("__gql_list_transform", {list_expr, var_lit, std::move(pred)}, src);
			auto agg = MakeFuncExpr("list_bool_and", {std::move(mapped)}, src);
			result_expr = MakeFuncExpr("coalesce", {std::move(agg), MakeLiteralExpr(GqlLiteralType::BOOLEAN, "true", src)}, src);
		} else if (ctx.ANY()) {
			auto mapped = MakeFuncExpr("__gql_list_transform", {list_expr, var_lit, std::move(pred)}, src);
			auto agg = MakeFuncExpr("list_bool_or", {std::move(mapped)}, src);
			result_expr = MakeFuncExpr("coalesce", {std::move(agg), MakeLiteralExpr(GqlLiteralType::BOOLEAN, "false", src)}, src);
		} else if (ctx.NONE()) {
			auto mapped = MakeFuncExpr("__gql_list_transform", {list_expr, var_lit, std::move(pred)}, src);
			auto agg = MakeFuncExpr("list_bool_or", {std::move(mapped)}, src);
			auto any_val = MakeFuncExpr("coalesce", {std::move(agg), MakeLiteralExpr(GqlLiteralType::BOOLEAN, "false", src)}, src);
			result_expr = MakeUnaryExpr(GqlUnaryOperator::NOT, std::move(any_val), src);
		} else {
			// SINGLE
			auto filtered = MakeFuncExpr("__gql_list_filter", {list_expr, var_lit, std::move(pred)}, src);
			auto count = MakeFuncExpr("len", {std::move(filtered)}, src);
			result_expr = MakeBinaryExpr(GqlBinaryOperator::EQUAL, std::move(count),
			                             MakeLiteralExpr(GqlLiteralType::INTEGER, "1", src), src);
		}
		return MakeFuncExpr("__gql_case", {std::move(is_null), std::move(null_lit), std::move(result_expr)}, src);
	}

	CypherParser::OC_FunctionInvocationContext *TryExtractFunctionInvocation(CypherParser::OC_ExpressionContext &ctx) {
		auto *or_e = ctx.oC_OrExpression();
		if (!or_e || or_e->oC_XorExpression().size() != 1) {
			return nullptr;
		}
		auto *xor_e = or_e->oC_XorExpression(0);
		if (xor_e->oC_AndExpression().size() != 1) {
			return nullptr;
		}
		auto *and_e = xor_e->oC_AndExpression(0);
		if (and_e->oC_NotExpression().size() != 1) {
			return nullptr;
		}
		auto *not_e = and_e->oC_NotExpression(0);
		if (!not_e->NOT().empty()) {
			return nullptr;
		}
		auto *cmp = not_e->oC_ComparisonExpression();
		if (!cmp->oC_PartialComparisonExpression().empty()) {
			return nullptr;
		}
		auto *sln = cmp->oC_StringListNullPredicateExpression();
		if (!sln->oC_StringPredicateExpression().empty() || !sln->oC_ListPredicateExpression().empty() ||
		    !sln->oC_NullPredicateExpression().empty()) {
			return nullptr;
		}
		auto *add = sln->oC_AddOrSubtractExpression();
		if (add->oC_MultiplyDivideModuloExpression().size() != 1) {
			return nullptr;
		}
		auto *mul = add->oC_MultiplyDivideModuloExpression(0);
		if (mul->oC_PowerOfExpression().size() != 1) {
			return nullptr;
		}
		auto *pow = mul->oC_PowerOfExpression(0);
		if (pow->oC_UnaryAddOrSubtractExpression().size() != 1) {
			return nullptr;
		}
		auto *un = pow->oC_UnaryAddOrSubtractExpression(0);
		if (un->children.size() != 1) {
			return nullptr;
		}
		auto *na = un->oC_NonArithmeticOperatorExpression();
		if (!na->oC_ListOperatorExpression().empty() || !na->oC_PropertyLookup().empty() || na->oC_NodeLabels()) {
			return nullptr;
		}
		return na->oC_Atom()->oC_FunctionInvocation();
	}

	CypherParser::OC_PatternPredicateContext *TryExtractPatternPredicate(CypherParser::OC_ExpressionContext &ctx) {
		auto *or_e = ctx.oC_OrExpression();
		if (!or_e || or_e->oC_XorExpression().size() != 1) {
			return nullptr;
		}
		auto *xor_e = or_e->oC_XorExpression(0);
		if (xor_e->oC_AndExpression().size() != 1) {
			return nullptr;
		}
		auto *and_e = xor_e->oC_AndExpression(0);
		if (and_e->oC_NotExpression().size() != 1) {
			return nullptr;
		}
		auto *not_e = and_e->oC_NotExpression(0);
		if (!not_e->NOT().empty()) {
			return nullptr;
		}
		auto *cmp = not_e->oC_ComparisonExpression();
		if (!cmp->oC_PartialComparisonExpression().empty()) {
			return nullptr;
		}
		auto *sln = cmp->oC_StringListNullPredicateExpression();
		if (!sln->oC_StringPredicateExpression().empty() || !sln->oC_ListPredicateExpression().empty() ||
		    !sln->oC_NullPredicateExpression().empty()) {
			return nullptr;
		}
		auto *add = sln->oC_AddOrSubtractExpression();
		if (add->oC_MultiplyDivideModuloExpression().size() != 1) {
			return nullptr;
		}
		auto *mul = add->oC_MultiplyDivideModuloExpression(0);
		if (mul->oC_PowerOfExpression().size() != 1) {
			return nullptr;
		}
		auto *pow = mul->oC_PowerOfExpression(0);
		if (pow->oC_UnaryAddOrSubtractExpression().size() != 1) {
			return nullptr;
		}
		auto *un = pow->oC_UnaryAddOrSubtractExpression(0);
		if (un->children.size() != 1) {
			return nullptr;
		}
		auto *na = un->oC_NonArithmeticOperatorExpression();
		if (!na->oC_ListOperatorExpression().empty() || !na->oC_PropertyLookup().empty() || na->oC_NodeLabels()) {
			return nullptr;
		}
		return na->oC_Atom()->oC_PatternPredicate();
	}

	static string LowerFunctionName(CypherParser::OC_FunctionNameContext &ctx) {
		string full;
		if (auto *ns = ctx.oC_Namespace()) {
			for (auto *part : ns->oC_SymbolicName()) {
				full += TransformIdentifier(*part).value + ".";
			}
		}
		full += TransformIdentifier(*ctx.oC_SymbolicName()).value;
		return full;
	}

	shared_ptr<GqlExpression> TransformFunctionInvocation(CypherParser::OC_FunctionInvocationContext &ctx) {
		auto src = SourceRange(ctx);
		auto name = LowerFunctionName(*ctx.oC_FunctionName());
		const bool distinct = ctx.DISTINCT() != nullptr;
		auto raw_args = ctx.oC_Expression();

		// Legacy Cypher `exists((a)-[:R]->(b))` or `exists(n.prop)`
		if (name == "exists" && raw_args.size() == 1 && !distinct) {
			if (auto *pat = TryExtractPatternPredicate(*raw_args[0])) {
				return TransformPatternPredicate(*pat);
			}
			auto arg = TransformExpression(*raw_args[0]);
			auto expr = make_shared_ptr<GqlExpression>();
			expr->type = GqlExpressionType::IS_NULL;
			expr->negated = true;
			expr->left = std::move(arg);
			expr->source = src;
			return expr;
		}

		vector<shared_ptr<GqlExpression>> args;
		args.reserve(raw_args.size());
		for (auto *a : raw_args) {
			args.push_back(TransformExpression(*a));
		}

		// Element ID
		if (name == "id" || name == "elementid" || name == "element_id") {
			if (args.size() != 1 || distinct) {
				throw BinderException("Cypher function '%s' requires one argument", name);
			}
			auto expr = make_shared_ptr<GqlExpression>();
			expr->type = GqlExpressionType::ELEMENT_ID;
			expr->left = std::move(args[0]);
			expr->source = src;
			return expr;
		}

		// Aggregates
		if (name == "count" || name == "sum" || name == "avg" || name == "min" || name == "max" ||
		    name == "string_agg" || name == "bool_and" || name == "bool_or" || name == "any_value") {
			return MakeFuncExpr(name, std::move(args), src, true, distinct);
		}
		if (name == "collect") {
			return MakeFuncExpr("collect_list", std::move(args), src, true, distinct);
		}
		if (name == "stdev" || name == "stddev" || name == "stddev_samp") {
			return MakeFuncExpr("stddev_samp", std::move(args), src, true, distinct);
		}
		if (name == "stdevp" || name == "stddev_pop") {
			return MakeFuncExpr("stddev_pop", std::move(args), src, true, distinct);
		}
		if (name == "percentilecont" || name == "percentile_cont" || name == "quantile_cont") {
			return MakeFuncExpr("quantile_cont", std::move(args), src, true, distinct);
		}
		if (name == "percentiledisc" || name == "percentile_disc" || name == "quantile_disc") {
			return MakeFuncExpr("quantile_disc", std::move(args), src, true, distinct);
		}
		if (distinct) {
			throw BinderException("Cypher DISTINCT is only valid on aggregate functions");
		}

		// Type casts & temporal constructors
		if (name == "tointeger" || name == "toint") {
			return MakeFuncExpr("__gql_cast_integer", std::move(args), src);
		}
		if (name == "tofloat") {
			return MakeFuncExpr("__gql_cast_float", std::move(args), src);
		}
		if (name == "tostring") {
			return MakeFuncExpr("__gql_cast_string", std::move(args), src);
		}
		if (name == "toboolean") {
			return MakeFuncExpr("__gql_cast_boolean", std::move(args), src);
		}
		if (name == "date") {
			if (args.empty()) {
				return MakeFuncExpr("current_date", {}, src);
			}
			return MakeFuncExpr("__gql_cast_date", std::move(args), src);
		}
		if (name == "datetime" || name == "localdatetime") {
			if (args.empty()) {
				return MakeFuncExpr("current_timestamp", {}, src);
			}
			return MakeFuncExpr("__gql_cast_timestamp", std::move(args), src);
		}
		if (name == "time" || name == "localtime") {
			return MakeFuncExpr("__gql_cast_time", std::move(args), src);
		}

		// String / list / math aliases
		if (name == "tolower") {
			return MakeFuncExpr("lower", std::move(args), src);
		}
		if (name == "toupper") {
			return MakeFuncExpr("upper", std::move(args), src);
		}
		if (name == "split") {
			return MakeFuncExpr("string_split", std::move(args), src);
		}
		if (name == "substring") {
			if (args.size() < 2 || args.size() > 3) {
				throw BinderException("Cypher substring() requires 2 or 3 arguments");
			}
			// Cypher substring(s, start[, len]) is 0-based; DuckDB substr is 1-based.
			auto start_src = args[1]->source;
			auto one = MakeLiteralExpr(GqlLiteralType::INTEGER, "1", start_src);
			args[1] = MakeBinaryExpr(GqlBinaryOperator::ADD, std::move(args[1]), std::move(one), start_src);
			return MakeFuncExpr("substr", std::move(args), src);
		}
		if (name == "size") {
			return MakeFuncExpr("len", std::move(args), src);
		}
		if (name == "head") {
			if (args.size() != 1) {
				throw BinderException("Cypher head() requires one list argument");
			}
			auto one = MakeLiteralExpr(GqlLiteralType::INTEGER, "1", src);
			return MakeFuncExpr("list_extract", {std::move(args[0]), std::move(one)}, src);
		}
		if (name == "last") {
			if (args.size() != 1) {
				throw BinderException("Cypher last() requires one list argument");
			}
			auto neg_one = MakeUnaryExpr(GqlUnaryOperator::MINUS, MakeLiteralExpr(GqlLiteralType::INTEGER, "1", src), src);
			return MakeFuncExpr("list_extract", {std::move(args[0]), std::move(neg_one)}, src);
		}
		if (name == "tail") {
			if (args.size() != 1) {
				throw BinderException("Cypher tail() requires one list argument");
			}
			auto two = MakeLiteralExpr(GqlLiteralType::INTEGER, "2", src);
			auto list_len = MakeFuncExpr("len", {args[0]}, src);
			return MakeFuncExpr("list_slice", {std::move(args[0]), std::move(two), std::move(list_len)}, src);
		}
		if (name == "log") {
			return MakeFuncExpr("ln", std::move(args), src);
		}
		if (name == "rand") {
			return MakeFuncExpr("random", std::move(args), src);
		}
		if (name == "e") {
			if (!args.empty()) {
				throw BinderException("Cypher e() takes no arguments");
			}
			return MakeFuncExpr("exp", {MakeLiteralExpr(GqlLiteralType::DOUBLE, "1.0", src)}, src);
		}
		if (name == "range") {
			return MakeFuncExpr("generate_series", std::move(args), src);
		}

		return MakeFuncExpr(std::move(name), std::move(args), src);
	}

	shared_ptr<GqlExpression> BuildExistsCall(shared_ptr<GqlMatchStatement> body, const GqlSourceRange &src) {
		auto count_name = "__gql_exists_" + to_string(exists_count++);
		GqlProjection proj;
		proj.source = src;
		proj.expression = MakeFuncExpr("count", {}, src, true, false);
		proj.alias.value = count_name;
		proj.alias.source = src;
		body->projections.clear();
		body->projections.push_back(std::move(proj));
		body->return_all = false;
		body->distinct = false;
		body->order_by.clear();
		body->has_offset = false;
		body->has_limit = false;

		GqlQueryClause ret;
		ret.type = GqlQueryClauseType::RETURN;
		ret.source = body->clauses.empty() ? src : body->clauses.back().source;
		body->clauses.push_back(std::move(ret));

		pending_exists.push_back(SplitInlineCalls(std::move(body)));

		GqlIdentifier count_id;
		count_id.value = count_name;
		count_id.source = src;
		auto zero = MakeLiteralExpr(GqlLiteralType::INTEGER, "0", src);
		return MakeBinaryExpr(GqlBinaryOperator::GREATER_THAN, MakeVarRefExpr(count_id), std::move(zero), src);
	}

	shared_ptr<GqlExpression> TransformPatternPredicate(CypherParser::OC_PatternPredicateContext &ctx) {
		auto src = SourceRange(ctx);
		auto *rel_pat = ctx.oC_RelationshipsPattern();
		auto body = make_shared_ptr<GqlMatchStatement>(src);
		GqlPattern pat;
		pat.source = src;
		vector<shared_ptr<GqlExpression>> inline_predicates;
		pat.elements.push_back(TransformNodePattern(*rel_pat->oC_NodePattern(), inline_predicates));
		for (auto *chain : rel_pat->oC_PatternElementChain()) {
			pat.elements.push_back(TransformRelationshipPattern(*chain->oC_RelationshipPattern(), 0, inline_predicates));
			pat.elements.push_back(TransformNodePattern(*chain->oC_NodePattern(), inline_predicates));
		}

		GqlQueryClause match_clause;
		match_clause.type = GqlQueryClauseType::MATCH;
		match_clause.source = src;
		match_clause.pattern_begin = 0;
		match_clause.pattern_count = 1;
		body->patterns.push_back(std::move(pat));
		for (auto &pred : inline_predicates) {
			match_clause.predicate_indices.push_back(body->predicates.size());
			body->predicates.push_back(std::move(pred));
		}
		body->clauses.push_back(std::move(match_clause));
		return BuildExistsCall(std::move(body), src);
	}

	shared_ptr<GqlExpression> TransformExistentialSubquery(CypherParser::OC_ExistentialSubqueryContext &ctx) {
		auto src = SourceRange(ctx);
		if (auto *pat = ctx.oC_Pattern()) {
			auto body = make_shared_ptr<GqlMatchStatement>(src);
			GqlQueryClause match_clause;
			match_clause.type = GqlQueryClauseType::MATCH;
			match_clause.source = src;
			match_clause.pattern_begin = 0;
			vector<shared_ptr<GqlExpression>> inline_predicates;
			TransformMatchPattern(*pat, false, 0, body->patterns, inline_predicates);
			match_clause.pattern_count = body->patterns.size();
			for (auto &pred : inline_predicates) {
				match_clause.predicate_indices.push_back(body->predicates.size());
				body->predicates.push_back(std::move(pred));
			}
			if (auto *where = ctx.oC_Where()) {
				auto first_nested = pending_exists.size();
				auto pred = TransformExpression(*where->oC_Expression());
				if (pending_exists.size() == first_nested) {
					match_clause.predicate_indices.push_back(body->predicates.size());
					body->predicates.push_back(std::move(pred));
					body->clauses.push_back(std::move(match_clause));
				} else {
					body->clauses.push_back(std::move(match_clause));
					AddPendingExistsCalls(*body, first_nested, SourceRange(*where));
					GqlQueryClause filter;
					filter.type = GqlQueryClauseType::FILTER;
					filter.source = SourceRange(*where);
					filter.predicate_index = body->predicates.size();
					body->predicates.push_back(std::move(pred));
					body->clauses.push_back(std::move(filter));
				}
			} else {
				body->clauses.push_back(std::move(match_clause));
			}
			return BuildExistsCall(std::move(body), src);
		}
		if (!ctx.oC_ReadingClause().empty()) {
			auto sub = BuildMatchStage(src, ctx.oC_ReadingClause(), {}, nullptr, nullptr, {}, nullptr, false, true);
			auto body = shared_ptr_cast<GqlStatement, GqlMatchStatement>(std::move(sub));
			return BuildExistsCall(std::move(body), src);
		}
		if (auto *reg = ctx.oC_RegularQuery()) {
			auto sub = TransformRegularQuery(*reg);
			if (sub->type != GqlStatementType::MATCH) {
				throw NotImplementedException("Cypher EXISTS { ... } with UNION subquery");
			}
			// Wrap the subquery as a previous stage and count its rows.
			auto wrapper = make_shared_ptr<GqlMatchStatement>(src);
			wrapper->previous = std::move(sub);
			return BuildExistsCall(std::move(wrapper), src);
		}
		throw ParserException("Empty Cypher EXISTS subquery");
	}
};

} // namespace

ParserExtensionParseResult CypherParse(const string &query) {
	antlr4::ANTLRInputStream input(query);
	CypherLexer lexer(&input);
	antlr4::CommonTokenStream tokens(&lexer);
	CypherParser parser(&tokens);
	CypherErrorListener errors(query);
	lexer.removeErrorListeners();
	parser.removeErrorListeners();
	lexer.addErrorListener(&errors);
	parser.addErrorListener(&errors);

	auto *tree = parser.oC_Cypher();
	if (!errors.error.empty()) {
		ParserExtensionParseResult result(errors.error);
		result.error_location = errors.location;
		return result;
	}

	CypherAstBuilder builder(query);
	auto statement = builder.Transform(*tree);
	auto parse_data = make_uniq<GqlParseData>();
	parse_data->query = query;
	parse_data->statement = std::move(statement);
	return ParserExtensionParseResult(std::move(parse_data));
}

} // namespace duckdb
