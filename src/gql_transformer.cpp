#include "gql_transformer.hpp"

#include "GQLLexer.h"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/string_util.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace duckdb {

static constexpr idx_t GQL_MAX_UNROLLED_PATH_REPETITIONS = 64;

GqlIdentifier GqlTransformer::TransformCallArgumentName(GQLParser::ProcedureArgumentContext &context) const {
	GqlIdentifier result;
	auto source = SourceRange(context);
	auto value_start = source.start_offset;
	if (value_start == 0 || value_start > query.size()) {
		return result;
	}
	auto offset = value_start;
	while (offset > 0 && std::isspace(static_cast<unsigned char>(query[offset - 1]))) {
		offset--;
	}
	if (offset < 2 || query[offset - 1] != '=' || query[offset - 2] != ':') {
		return result;
	}
	auto name_end = offset - 2;
	while (name_end > 0 && std::isspace(static_cast<unsigned char>(query[name_end - 1]))) {
		name_end--;
	}
	auto name_start = name_end;
	while (name_start > 0 &&
	       (std::isalnum(static_cast<unsigned char>(query[name_start - 1])) || query[name_start - 1] == '_')) {
		name_start--;
	}
	if (name_start == name_end ||
	    !(std::isalpha(static_cast<unsigned char>(query[name_start])) || query[name_start] == '_')) {
		return result;
	}
	result.value = StringUtil::Lower(query.substr(name_start, name_end - name_start));
	result.source = SourceRange(name_start, name_end);
	return result;
}

static bool TransformPathBound(GQLParser::UnsignedIntegerContext *integer, idx_t &result) {
	if (!integer || !integer->UNSIGNED_DECIMAL_INTEGER()) {
		return false;
	}
	try {
		auto parsed = std::stoull(integer->getText());
		if (parsed > GQL_MAX_UNROLLED_PATH_REPETITIONS) {
			return false;
		}
		result = static_cast<idx_t>(parsed);
		return true;
	} catch (...) {
		return false;
	}
}

static bool TransformNonNegativeInteger(GQLParser::NonNegativeIntegerSpecificationContext *specification,
                                        idx_t &result) {
	if (!specification || !specification->unsignedInteger() ||
	    !specification->unsignedInteger()->UNSIGNED_DECIMAL_INTEGER()) {
		return false;
	}
	try {
		auto parsed = std::stoull(specification->unsignedInteger()->getText());
		result = NumericCast<idx_t>(parsed);
		return true;
	} catch (...) {
		return false;
	}
}

//! Collects contexts of one type under tree, in source order. An inline procedure call's
//! body is a statement of its own, so the search does not enter one below tree. Neither is an EXISTS body.
template <class TARGET>
static void CollectContexts(antlr4::tree::ParseTree *tree, vector<TARGET *> &result) {
	if (auto context = dynamic_cast<TARGET *>(tree)) {
		result.push_back(context);
	}
	for (auto child : tree->children) {
		if (!dynamic_cast<GQLParser::InlineProcedureCallContext *>(child) &&
		    !dynamic_cast<GQLParser::ExistsPredicateContext *>(child)) {
			CollectContexts(child, result);
		}
	}
}

//! Copies clauses [begin, end) of a linear query, with the patterns, predicates, and other
//! payloads they own, renumbering their payload indices. RETURN clauses are not copied.
//! Adds a later INSERT's paths to an earlier one; a node variable a later path names again is the same node.
static void AppendInsert(GqlInsertStatement &into, const GqlInsertStatement &next) {
	auto vertex_offset = into.vertices.size();
	for (const auto &vertex : next.vertices) {
		into.vertices.push_back(vertex);
	}
	for (auto edge : next.edges) {
		edge.source_vertex += vertex_offset;
		edge.target_vertex += vertex_offset;
		into.edges.push_back(std::move(edge));
	}
}

//! What earlier data-modifying statements of a query changed: properties by variable, and variables whose
//! labels or whole property set changed.
struct GqlChangedElements {
	unordered_map<string, unordered_set<string>> properties;
	unordered_set<string> elements;

	void Add(const GqlMutation &mutation) {
		if (mutation.type == GqlMutationType::SET_PROPERTY || mutation.type == GqlMutationType::REMOVE_PROPERTY) {
			properties[mutation.variable.value].insert(mutation.name.value);
		} else {
			elements.insert(mutation.variable.value);
		}
	}

	bool ReadBy(const shared_ptr<GqlExpression> &expression) const {
		if (!expression) {
			return false;
		}
		if (expression->type == GqlExpressionType::PROPERTY_REFERENCE && expression->left &&
		    expression->left->type == GqlExpressionType::VARIABLE_REFERENCE) {
			auto &variable = expression->left->variable.value;
			auto changed = properties.find(variable);
			return elements.count(variable) ||
			       (changed != properties.end() && changed->second.count(expression->property.value));
		}
		if (expression->type == GqlExpressionType::VARIABLE_REFERENCE) {
			return elements.count(expression->variable.value) || properties.count(expression->variable.value);
		}
		if (ReadBy(expression->left) || ReadBy(expression->right)) {
			return true;
		}
		for (const auto &argument : expression->arguments) {
			if (ReadBy(argument)) {
				return true;
			}
		}
		return false;
	}
};

//! Data-modifying statements that run as one command: all INSERT, all SET or REMOVE, or all DELETE.
static bool CompatibleModifications(const vector<GQLParser::PrimitiveDataModifyingStatementContext *> &statements) {
	auto kind = [](GQLParser::PrimitiveDataModifyingStatementContext *statement) {
		return statement->insertStatement() ? 0 : statement->deleteStatement() ? 2 : 1;
	};
	for (auto statement : statements) {
		if (kind(statement) != kind(statements[0])) {
			return false;
		}
	}
	return true;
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

//! Splits a linear query at its first inline call: the clauses before it return every visible
//! variable, and the rest of the query reads those rows joined with the call's rows.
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

shared_ptr<GqlStatement> GqlTransformer::Transform(GQLParser::GqlProgramContext &root) {
	auto result = TransformStatement(root);
	if (misplaced_exists && result && result->type != GqlStatementType::UNSUPPORTED) {
		Unsupported(root, "EXISTS outside WHERE, FILTER, and RETURN");
		return statement;
	}
	if (!result || result->type == GqlStatementType::UNSUPPORTED) {
		return result;
	}
	vector<GQLParser::AtSchemaClauseContext *> at_schemas;
	vector<GQLParser::UseGraphClauseContext *> use_graphs;
	CollectContexts(&root, at_schemas);
	CollectContexts(&root, use_graphs);
	if (at_schemas.size() > 1) {
		Unsupported(*at_schemas[1], "nested AT schema clauses");
		return statement;
	}
	if (!at_schemas.empty()) {
		auto reference = at_schemas[0]->schemaReference();
		if (!reference || reference->referenceParameterSpecification() ||
		    !TransformSchemaText(reference->getText(), result->at_schema)) {
			Unsupported(*at_schemas[0], "AT schema reference form");
			return statement;
		}
		result->has_at_schema = true;
	}
	if (!use_graphs.empty()) {
		GqlCatalogReference graph;
		bool current = false;
		for (idx_t index = 0; index < use_graphs.size(); index++) {
			GqlCatalogReference candidate;
			bool candidate_current = false;
			if (!TransformGraphExpression(use_graphs[index]->graphExpression(), candidate, candidate_current)) {
				Unsupported(*use_graphs[index], "USE graph expression form");
				return statement;
			}
			if (index > 0 && (candidate_current != current || candidate.schema != graph.schema ||
			                  candidate.name.value != graph.name.value)) {
				Unsupported(*use_graphs[index], "USE of more than one graph in a statement");
				return statement;
			}
			graph = std::move(candidate);
			current = candidate_current;
		}
		switch (result->type) {
		case GqlStatementType::COMPOSITE_QUERY:
			// One focus serves the whole statement, so each operand must name the same graph.
			if (use_graphs.size() != result->Cast<GqlCompositeQueryStatement>().branches.size()) {
				Unsupported(*use_graphs[0], "USE on only some operands of a composite query");
				return statement;
			}
			break;
		case GqlStatementType::MATCH:
		case GqlStatementType::INSERT:
		case GqlStatementType::CALL:
			break;
		default:
			Unsupported(*use_graphs[0], "USE on a catalog or session statement");
			return statement;
		}
		result->use_graph = std::move(graph);
		result->use_current_graph = current;
	}
	return result;
}

shared_ptr<GqlStatement> GqlTransformer::TransformStatement(GQLParser::GqlProgramContext &root) {
	statement.reset();
	vector<GQLParser::StatementBlockContext *> blocks;
	CollectContexts(&root, blocks);
	if (!blocks.empty() && !blocks[0]->nextStatement().empty()) {
		TransformNext(*blocks[0]);
		if (!statement) {
			Unsupported(*blocks[0], "NEXT statement form");
		}
		return statement;
	}
	vector<GQLParser::CompositeQueryExpressionContext *> composites;
	CollectContexts(&root, composites);
	// The outermost expression comes first; it has a conjunction when queries are combined.
	if (!composites.empty() && composites[0]->queryConjunction()) {
		TransformComposite(*composites[0]);
		if (!statement) {
			Unsupported(*composites[0], "composite query form");
		}
		return statement;
	}
	vector<GQLParser::NamedProcedureCallContext *> procedure_calls;
	vector<GQLParser::SimpleMatchStatementContext *> match_statements;
	vector<GQLParser::PrimitiveDataModifyingStatementContext *> modifying_statements;
	vector<GQLParser::ReturnStatementContext *> return_statements;
	vector<GQLParser::OrderByAndPageStatementContext *> order_statements;
	CollectContexts(&root, procedure_calls);
	CollectContexts(&root, match_statements);
	CollectContexts(&root, modifying_statements);
	CollectContexts(&root, return_statements);
	CollectContexts(&root, order_statements);
	if (!procedure_calls.empty() && match_statements.empty()) {
		TransformCall(root);
		if (!statement) {
			Unsupported(root, "CALL procedure pipeline");
		}
		return statement;
	}
	vector<GQLParser::PrimitiveQueryStatementContext *> query_statements;
	vector<GQLParser::CallProcedureStatementContext *> call_statements;
	CollectContexts(&root, query_statements);
	CollectContexts(&root, call_statements);
	if (!modifying_statements.empty() &&
	    (!match_statements.empty() || !query_statements.empty() || !call_statements.empty())) {
		TransformMatch(root);
		if (!statement) {
			Unsupported(root, "MATCH with data modification pipeline");
		}
		return statement;
	}
	if (modifying_statements.size() > 1) {
		vector<GQLParser::InsertStatementContext *> insert_statements;
		CollectContexts(&root, insert_statements);
		if (insert_statements.size() != modifying_statements.size()) {
			Unsupported(*modifying_statements[1], "data-modifying statements of different kinds without MATCH");
			return statement;
		}
		auto insert = TransformInsert(*insert_statements[0], false);
		for (idx_t index = 1; insert && index < insert_statements.size(); index++) {
			auto next = TransformInsert(*insert_statements[index], false);
			if (!next) {
				return statement;
			}
			AppendInsert(*insert, *next);
		}
		if (insert) {
			statement = std::move(insert);
		}
	} else {
		visit(&root);
	}
	if (statement && statement->type == GqlStatementType::INSERT && !return_statements.empty()) {
		auto insert = dynamic_cast<GqlInsertStatement *>(statement.get());
		if (!insert) {
			throw InternalException("Invalid GQL INSERT statement");
		}
		auto unsupported = [&](const string &feature) {
			Unsupported(root, feature);
			return statement;
		};
		if (return_statements.size() != 1 || !order_statements.empty()) {
			return unsupported("INSERT RETURN with multiple result clauses or ordering");
		}
		auto body = return_statements[0]->returnStatementBody();
		if (!body || body->ASTERISK() || body->setQuantifier() || body->groupByClause() || !body->returnItemList()) {
			return unsupported("INSERT RETURN form other than directly inserted graph element variables");
		}
		for (auto item : body->returnItemList()->returnItem()) {
			GqlProjection projection;
			if (!TransformProjection(item, projection) || !projection.expression ||
			    projection.expression->type != GqlExpressionType::VARIABLE_REFERENCE) {
				return unsupported("INSERT RETURN expression other than a graph element variable");
			}
			auto &variable = projection.expression->variable.value;
			GqlPatternElementType element_type = GqlPatternElementType::VERTEX;
			idx_t element_index = DConstants::INVALID_INDEX;
			auto resolve = [&](GqlPatternElementType type, idx_t index) {
				if (element_index != DConstants::INVALID_INDEX) {
					throw BinderException("GQL INSERT RETURN variable '%s' is ambiguous", variable);
				}
				element_type = type;
				element_index = index;
			};
			for (idx_t index = 0; index < insert->vertices.size(); index++) {
				if (insert->vertices[index].variable.value != variable) {
					continue;
				}
				resolve(GqlPatternElementType::VERTEX, index);
			}
			for (idx_t index = 0; index < insert->edges.size(); index++) {
				if (insert->edges[index].variable.value == variable) {
					resolve(GqlPatternElementType::EDGE, index);
				}
			}
			if (element_index == DConstants::INVALID_INDEX) {
				throw BinderException("GQL INSERT RETURN variable '%s' is not a directly inserted node", variable);
			}
			insert->return_projections.push_back(
			    {element_type, element_index, projection.alias.IsEmpty() ? variable : projection.alias.value});
		}
	}
	if (!statement) {
		TransformMatch(root);
	}
	if (!statement) {
		Unsupported(root, "statement form");
	}
	return statement;
}

// Normalizes a schema reference or catalog object parent as written, such as "/a/b/",
// "../x", "CURRENT_SCHEMA" or ".", into the form GqlCatalogReference documents.
// Returns false for parameterized references and names that cannot be paths.
bool GqlTransformer::TransformSchemaText(const string &text, string &result) {
	vector<string> segments;
	string current;
	bool quoted_segment = false;
	char quote = '\0';
	for (idx_t index = 0; index < text.size(); index++) {
		auto character = text[index];
		if (quote) {
			if (character == quote) {
				if (index + 1 < text.size() && text[index + 1] == quote) {
					current += character;
					index++;
				} else {
					quote = '\0';
				}
			} else {
				current += character;
			}
			continue;
		}
		if (character == '"' || character == '`') {
			quote = character;
			quoted_segment = true;
			continue;
		}
		if (character == '/') {
			segments.push_back(quoted_segment ? current : StringUtil::Lower(current));
			current.clear();
			quoted_segment = false;
			continue;
		}
		current += character;
	}
	if (quote) {
		return false;
	}
	segments.push_back(quoted_segment ? current : StringUtil::Lower(current));
	// A trailing solidus separates the parent from the object name.
	while (segments.size() > 1 && segments.back().empty()) {
		segments.pop_back();
	}
	if (segments.empty()) {
		return false;
	}
	auto &first = segments[0];
	if (segments.size() == 1) {
		if (first == "home_schema") {
			result = "/";
			return true;
		}
		if (first == "current_schema" || first == ".") {
			result = ".";
			return true;
		}
	}
	string normalized;
	idx_t start = 0;
	if (first.empty()) {
		normalized = "/";
		start = 1;
	} else if (first == "..") {
		normalized = "..";
		start = 1;
		while (start < segments.size() && segments[start] == "..") {
			normalized += "/..";
			start++;
		}
		normalized += "/";
	} else {
		return false;
	}
	for (idx_t index = start; index < segments.size(); index++) {
		auto &segment = segments[index];
		if (segment.empty() || segment == "." || segment == ".." || (segment[0] == '$')) {
			return false;
		}
		if (index > start) {
			normalized += "/";
		}
		normalized += segment;
	}
	if (normalized.size() > 1 && normalized.back() == '/') {
		normalized.pop_back();
	}
	result = std::move(normalized);
	return true;
}

bool GqlTransformer::TransformObjectParent(GQLParser::CatalogObjectParentReferenceContext *parent, string &schema) {
	if (!parent) {
		schema.clear();
		return true;
	}
	if (!parent->objectName().empty() || !parent->schemaReference()) {
		return false;
	}
	if (parent->schemaReference()->referenceParameterSpecification()) {
		return false;
	}
	return TransformSchemaText(parent->getText(), schema);
}

bool GqlTransformer::TransformGraphName(antlr4::ParserRuleContext &name, GqlIdentifier &result) {
	result = TransformIdentifier(name);
	return !result.value.empty() && result.value.find('/') == string::npos;
}

bool GqlTransformer::TransformGraphExpression(GQLParser::GraphExpressionContext *expression,
                                              GqlCatalogReference &result, bool &current) {
	current = false;
	if (!expression) {
		return false;
	}
	if (expression->currentGraph()) {
		current = true;
		return true;
	}
	if (auto name = expression->objectNameOrBindingVariable()) {
		return TransformGraphName(*name, result.name);
	}
	auto reference = expression->graphReference();
	if (!reference) {
		// A bare regular identifier can also parse as a value expression primary.
		if (IsRegularIdentifier(expression->getText())) {
			return TransformGraphName(*expression, result.name);
		}
		return false;
	}
	if (auto delimited = reference->delimitedGraphName()) {
		return TransformGraphName(*delimited, result.name);
	}
	if (!reference->catalogObjectParentReference() || !reference->graphName()) {
		return false;
	}
	return TransformObjectParent(reference->catalogObjectParentReference(), result.schema) &&
	       TransformGraphName(*reference->graphName(), result.name);
}

bool GqlTransformer::TransformGraphTypeReference(GQLParser::GraphTypeReferenceContext *reference,
                                                 GqlCatalogReference &result) {
	if (!reference || !reference->catalogGraphTypeParentAndName()) {
		return false;
	}
	auto parent_and_name = reference->catalogGraphTypeParentAndName();
	return TransformObjectParent(parent_and_name->catalogObjectParentReference(), result.schema) &&
	       TransformGraphName(*parent_and_name->graphTypeName(), result.name);
}

std::any GqlTransformer::visitCreateGraphStatement(GQLParser::CreateGraphStatementContext *context) {
	auto parent_and_name = context->catalogGraphParentAndName();
	GqlCatalogReference graph;
	if (!parent_and_name || !parent_and_name->graphName() ||
	    !TransformObjectParent(parent_and_name->catalogObjectParentReference(), graph.schema) ||
	    !TransformGraphName(*parent_and_name->graphName(), graph.name)) {
		Unsupported(*context, "graph name form");
		return {};
	}
	// TYPE is not reserved, so "CREATE GRAPH TYPE t AS COPY OF s" also parses as a graph
	// named TYPE of graph type t copied from graph s. It is the graph type statement.
	auto of_type_reference = context->ofGraphType() ? context->ofGraphType()->graphTypeReference() : nullptr;
	if (!context->IF() && !graph.name.delimited && graph.name.value == "type" && graph.schema.empty() &&
	    of_type_reference && !context->ofGraphType()->typed() && context->graphSource()) {
		GqlCatalogReference graph_type;
		GqlGraphSchemaDefinition schema;
		schema.kind = GqlGraphSchemaKind::INLINE;
		schema.typed = true;
		schema.source = GqlGraphSchemaSource::COPY_OF_GRAPH_TYPE;
		bool current = false;
		if (!TransformGraphTypeReference(of_type_reference, graph_type) ||
		    !TransformGraphExpression(context->graphSource()->graphExpression(), schema.source_reference, current) ||
		    current) {
			Unsupported(*context, "graph type reference form");
			return {};
		}
		statement = make_shared_ptr<GqlCreateGraphTypeStatement>(SourceRange(*context), std::move(graph_type), false,
		                                                         context->OR() != nullptr, std::move(schema));
		return {};
	}
	GqlGraphSchemaDefinition schema;
	if (context->openGraphType()) {
		// ANY, ::ANY and TYPED ANY all describe an open graph.
		schema.kind = GqlGraphSchemaKind::ANY;
	} else if (auto of_type = context->ofGraphType()) {
		schema.kind = GqlGraphSchemaKind::INLINE;
		schema.typed = true;
		bool current = false;
		if (auto like = of_type->graphTypeLikeGraph()) {
			schema.source = GqlGraphSchemaSource::LIKE_GRAPH;
			if (!TransformGraphExpression(like->graphExpression(), schema.source_reference, current) || current) {
				Unsupported(*context, "LIKE graph expression form");
				return {};
			}
		} else if (auto reference = of_type->graphTypeReference()) {
			schema.source = GqlGraphSchemaSource::GRAPH_TYPE;
			if (!TransformGraphTypeReference(reference, schema.source_reference)) {
				Unsupported(*context, "graph type reference form");
				return {};
			}
		} else if (!of_type->nestedGraphTypeSpecification() ||
		           !TransformInlineGraphSchema(*of_type->nestedGraphTypeSpecification(), schema)) {
			Unsupported(*context, "typed inline graph schema form");
			return {};
		}
	} else {
		Unsupported(*context, "graph schema");
		return {};
	}
	auto create = make_shared_ptr<GqlCreateGraphStatement>(SourceRange(*context), std::move(graph.name),
	                                                       context->IF() != nullptr, std::move(schema));
	create->graph_schema = std::move(graph.schema);
	create->or_replace = context->OR() != nullptr;
	if (auto source = context->graphSource()) {
		bool current = false;
		if (!TransformGraphExpression(source->graphExpression(), create->copy_source, current) || current) {
			Unsupported(*context, "AS COPY OF graph expression form");
			return {};
		}
	}
	statement = std::move(create);
	return {};
}

std::any GqlTransformer::visitCreateGraphTypeStatement(GQLParser::CreateGraphTypeStatementContext *context) {
	auto parent_and_name = context->catalogGraphTypeParentAndName();
	GqlCatalogReference graph_type;
	if (!parent_and_name || !parent_and_name->graphTypeName() ||
	    !TransformObjectParent(parent_and_name->catalogObjectParentReference(), graph_type.schema) ||
	    !TransformGraphName(*parent_and_name->graphTypeName(), graph_type.name)) {
		Unsupported(*context, "graph type name form");
		return {};
	}
	auto source = context->graphTypeSource();
	GqlGraphSchemaDefinition schema;
	schema.kind = GqlGraphSchemaKind::INLINE;
	schema.typed = true;
	bool current = false;
	if (!source) {
		Unsupported(*context, "graph type source");
		return {};
	}
	if (auto copy = source->copyOfGraphType()) {
		schema.source = GqlGraphSchemaSource::COPY_OF_GRAPH_TYPE;
		if (!TransformGraphTypeReference(copy->graphTypeReference(), schema.source_reference)) {
			Unsupported(*context, "graph type reference form");
			return {};
		}
	} else if (auto like = source->graphTypeLikeGraph()) {
		schema.source = GqlGraphSchemaSource::LIKE_GRAPH;
		if (!TransformGraphExpression(like->graphExpression(), schema.source_reference, current) || current) {
			Unsupported(*context, "LIKE graph expression form");
			return {};
		}
	} else if (!source->nestedGraphTypeSpecification() ||
	           !TransformInlineGraphSchema(*source->nestedGraphTypeSpecification(), schema)) {
		Unsupported(*context, "graph type specification form");
		return {};
	}
	statement = make_shared_ptr<GqlCreateGraphTypeStatement>(SourceRange(*context), std::move(graph_type),
	                                                         context->IF() != nullptr, context->OR() != nullptr,
	                                                         std::move(schema));
	return {};
}

std::any GqlTransformer::visitDropGraphTypeStatement(GQLParser::DropGraphTypeStatementContext *context) {
	auto parent_and_name = context->catalogGraphTypeParentAndName();
	GqlCatalogReference graph_type;
	if (!parent_and_name || !parent_and_name->graphTypeName() ||
	    !TransformObjectParent(parent_and_name->catalogObjectParentReference(), graph_type.schema) ||
	    !TransformGraphName(*parent_and_name->graphTypeName(), graph_type.name)) {
		Unsupported(*context, "graph type name form");
		return {};
	}
	statement = make_shared_ptr<GqlDropGraphTypeStatement>(SourceRange(*context), std::move(graph_type),
	                                                       context->IF() != nullptr);
	return {};
}

std::any GqlTransformer::visitCreateSchemaStatement(GQLParser::CreateSchemaStatementContext *context) {
	string schema;
	if (!context->catalogSchemaParentAndName() ||
	    !TransformSchemaText(context->catalogSchemaParentAndName()->getText(), schema) || schema == "/") {
		Unsupported(*context, "schema name form");
		return {};
	}
	statement =
	    make_shared_ptr<GqlCreateSchemaStatement>(SourceRange(*context), std::move(schema), context->IF() != nullptr);
	return {};
}

std::any GqlTransformer::visitDropSchemaStatement(GQLParser::DropSchemaStatementContext *context) {
	string schema;
	if (!context->catalogSchemaParentAndName() ||
	    !TransformSchemaText(context->catalogSchemaParentAndName()->getText(), schema) || schema == "/") {
		Unsupported(*context, "schema name form");
		return {};
	}
	statement =
	    make_shared_ptr<GqlDropSchemaStatement>(SourceRange(*context), std::move(schema), context->IF() != nullptr);
	return {};
}

std::any GqlTransformer::visitSessionSetSchemaClause(GQLParser::SessionSetSchemaClauseContext *context) {
	string schema;
	auto reference = context->schemaReference();
	if (!reference || reference->referenceParameterSpecification() ||
	    !TransformSchemaText(reference->getText(), schema)) {
		Unsupported(*context, "schema reference form");
		return {};
	}
	statement = make_shared_ptr<GqlSessionSetSchemaStatement>(SourceRange(*context), std::move(schema));
	return {};
}

bool GqlTransformer::TransformInlineGraphSchema(GQLParser::NestedGraphTypeSpecificationContext &context,
                                                GqlGraphSchemaDefinition &result) {
	auto body = context.graphTypeSpecificationBody();
	if (!body || !body->elementTypeList()) {
		return false;
	}
	for (auto specification : body->elementTypeList()->elementTypeSpecification()) {
		GqlGraphElementDefinition element;
		element.source = SourceRange(*specification);
		if (auto node = specification->nodeTypeSpecification()) {
			if (!TransformNodeType(*node, element)) {
				return false;
			}
		} else if (auto edge = specification->edgeTypeSpecification()) {
			if (!TransformEdgeType(*edge, element)) {
				return false;
			}
		} else {
			return false;
		}
		result.elements.push_back(std::move(element));
	}
	return !result.elements.empty();
}

bool GqlTransformer::TransformNodeType(GQLParser::NodeTypeSpecificationContext &context,
                                       GqlGraphElementDefinition &result) {
	result.kind = GqlPatternElementType::VERTEX;
	GQLParser::NodeTypeFillerContext *filler = nullptr;
	GQLParser::LocalNodeTypeAliasContext *alias = nullptr;
	if (auto pattern = context.nodeTypePattern()) {
		if (auto name = pattern->nodeTypeName()) {
			result.type_name = TransformIdentifier(*name);
		}
		alias = pattern->localNodeTypeAlias();
		filler = pattern->nodeTypeFiller();
	} else if (auto phrase = context.nodeTypePhrase()) {
		auto phrase_filler = phrase->nodeTypePhraseFiller();
		if (!phrase_filler) {
			return false;
		}
		if (auto name = phrase_filler->nodeTypeName()) {
			result.type_name = TransformIdentifier(*name);
		}
		alias = phrase->localNodeTypeAlias();
		filler = phrase_filler->nodeTypeFiller();
	} else {
		return false;
	}
	if (alias) {
		if (!IsRegularIdentifier(alias->getText())) {
			return false;
		}
		result.local_alias = TransformIdentifier(*alias);
	}
	if (!TransformNodeTypeFiller(filler, result)) {
		return false;
	}
	if (result.type_name.IsEmpty()) {
		if (!result.local_alias.IsEmpty()) {
			result.type_name = result.local_alias;
		} else if (!result.key_labels.empty()) {
			result.type_name = result.key_labels[0];
		} else if (!result.labels.empty()) {
			result.type_name = result.labels[0];
		}
	}
	if (result.local_alias.IsEmpty()) {
		result.local_alias = result.type_name;
	}
	return !result.type_name.IsEmpty();
}

bool GqlTransformer::TransformEndpointType(antlr4::ParserRuleContext *alias, GQLParser::NodeTypeFillerContext *filler,
                                           GqlIdentifier &result_alias, vector<GqlIdentifier> &result_labels) {
	if (alias) {
		if (!IsRegularIdentifier(alias->getText())) {
			return false;
		}
		result_alias = TransformIdentifier(*alias);
		return true;
	}
	// An endpoint written as a filler names the node type that has those labels.
	GqlGraphElementDefinition endpoint;
	if (!filler || !TransformNodeTypeFiller(filler, endpoint) || !endpoint.properties.empty()) {
		return false;
	}
	result_labels = endpoint.labels;
	return !result_labels.empty();
}

bool GqlTransformer::TransformEdgeType(GQLParser::EdgeTypeSpecificationContext &context,
                                       GqlGraphElementDefinition &result) {
	result.kind = GqlPatternElementType::EDGE;
	if (auto phrase = context.edgeTypePhrase()) {
		auto phrase_filler = phrase->edgeTypePhraseFiller();
		auto pair_phrase = phrase->endpointPairPhrase();
		if (!phrase_filler || !pair_phrase || !pair_phrase->endpointPair()) {
			return false;
		}
		if (auto name = phrase_filler->edgeTypeName()) {
			result.type_name = TransformIdentifier(*name);
		}
		auto pair = pair_phrase->endpointPair();
		antlr4::ParserRuleContext *source = nullptr;
		antlr4::ParserRuleContext *target = nullptr;
		if (auto directed = pair->endpointPairDirected()) {
			if (auto right = directed->endpointPairPointingRight()) {
				source = right->sourceNodeTypeAlias();
				target = right->destinationNodeTypeAlias();
				result.direction = GqlEdgeDirection::RIGHT;
			} else if (auto left = directed->endpointPairPointingLeft()) {
				source = left->sourceNodeTypeAlias();
				target = left->destinationNodeTypeAlias();
				result.direction = GqlEdgeDirection::LEFT;
			}
		} else if (auto undirected = pair->endpointPairUndirected()) {
			source = undirected->sourceNodeTypeAlias();
			target = undirected->destinationNodeTypeAlias();
			result.direction = GqlEdgeDirection::ANY;
		}
		if (phrase->edgeKind() &&
		    (phrase->edgeKind()->UNDIRECTED() != nullptr) != (result.direction == GqlEdgeDirection::ANY)) {
			return false;
		}
		if (!TransformEndpointType(source, nullptr, result.source_alias, result.source_labels) ||
		    !TransformEndpointType(target, nullptr, result.target_alias, result.target_labels) ||
		    !TransformEdgeTypeFiller(phrase_filler->edgeTypeFiller(), result)) {
			return false;
		}
	} else if (auto pattern = context.edgeTypePattern()) {
		if (auto name = pattern->edgeTypeName()) {
			result.type_name = TransformIdentifier(*name);
		}
		GQLParser::SourceNodeTypeReferenceContext *source = nullptr;
		GQLParser::DestinationNodeTypeReferenceContext *target = nullptr;
		GQLParser::EdgeTypeFillerContext *filler = nullptr;
		if (auto directed = pattern->edgeTypePatternDirected()) {
			if (auto right = directed->edgeTypePatternPointingRight()) {
				source = right->sourceNodeTypeReference();
				target = right->destinationNodeTypeReference();
				filler = right->arcTypePointingRight()->edgeTypeFiller();
				result.direction = GqlEdgeDirection::RIGHT;
			} else if (auto left = directed->edgeTypePatternPointingLeft()) {
				source = left->sourceNodeTypeReference();
				target = left->destinationNodeTypeReference();
				filler = left->arcTypePointingLeft()->edgeTypeFiller();
				result.direction = GqlEdgeDirection::LEFT;
			} else {
				return false;
			}
		} else if (auto undirected = pattern->edgeTypePatternUndirected()) {
			source = undirected->sourceNodeTypeReference();
			target = undirected->destinationNodeTypeReference();
			filler = undirected->arcTypeUndirected()->edgeTypeFiller();
			result.direction = GqlEdgeDirection::ANY;
		} else {
			return false;
		}
		if (pattern->edgeKind() &&
		    (pattern->edgeKind()->UNDIRECTED() != nullptr) != (result.direction == GqlEdgeDirection::ANY)) {
			return false;
		}
		if (!source || !target ||
		    !TransformEndpointType(source->sourceNodeTypeAlias(), source->nodeTypeFiller(), result.source_alias,
		                           result.source_labels) ||
		    !TransformEndpointType(target->destinationNodeTypeAlias(), target->nodeTypeFiller(), result.target_alias,
		                           result.target_labels) ||
		    !TransformEdgeTypeFiller(filler, result)) {
			return false;
		}
	} else {
		return false;
	}
	if (result.type_name.IsEmpty()) {
		if (!result.key_labels.empty()) {
			result.type_name = result.key_labels[0];
		} else if (!result.labels.empty()) {
			result.type_name = result.labels[0];
		}
	}
	return !result.type_name.IsEmpty();
}

// A key label set's labels identify the element type; every element of the type
// also carries them, so they lead the full label set.
static bool MergeKeyLabels(GqlGraphElementDefinition &result) {
	vector<GqlIdentifier> labels = result.key_labels;
	for (auto &label : result.labels) {
		bool duplicate = false;
		for (auto &key : result.key_labels) {
			duplicate = duplicate || key.value == label.value;
		}
		if (!duplicate) {
			labels.push_back(label);
		}
	}
	result.labels = std::move(labels);
	return true;
}

bool GqlTransformer::TransformNodeTypeFiller(GQLParser::NodeTypeFillerContext *filler,
                                             GqlGraphElementDefinition &result) {
	if (!filler) {
		return true;
	}
	if (auto key = filler->nodeTypeKeyLabelSet()) {
		if (!key->labelSetPhrase() || !TransformGraphTypeLabels(key->labelSetPhrase(), result.key_labels)) {
			return false;
		}
	}
	auto content = filler->nodeTypeImpliedContent();
	if (content) {
		if (auto labels = content->nodeTypeLabelSet()) {
			if (!TransformGraphTypeLabels(labels->labelSetPhrase(), result.labels)) {
				return false;
			}
		}
		if (auto properties = content->nodeTypePropertyTypes()) {
			if (!TransformGraphTypeProperties(properties->propertyTypesSpecification(), result.properties)) {
				return false;
			}
		}
	}
	return MergeKeyLabels(result);
}

bool GqlTransformer::TransformEdgeTypeFiller(GQLParser::EdgeTypeFillerContext *filler,
                                             GqlGraphElementDefinition &result) {
	if (!filler) {
		return true;
	}
	if (auto key = filler->edgeTypeKeyLabelSet()) {
		if (!key->labelSetPhrase() || !TransformGraphTypeLabels(key->labelSetPhrase(), result.key_labels)) {
			return false;
		}
	}
	auto content = filler->edgeTypeImpliedContent();
	if (content) {
		if (auto labels = content->edgeTypeLabelSet()) {
			if (!TransformGraphTypeLabels(labels->labelSetPhrase(), result.labels)) {
				return false;
			}
		}
		if (auto properties = content->edgeTypePropertyTypes()) {
			if (!TransformGraphTypeProperties(properties->propertyTypesSpecification(), result.properties)) {
				return false;
			}
		}
	}
	return MergeKeyLabels(result);
}

bool GqlTransformer::TransformGraphTypeLabels(GQLParser::LabelSetPhraseContext *phrase, vector<GqlIdentifier> &result) {
	if (!phrase) {
		return true;
	}
	if (auto label = phrase->labelName()) {
		result.push_back(TransformIdentifier(*label));
		return true;
	}
	auto specification = phrase->labelSetSpecification();
	if (!specification) {
		return false;
	}
	for (auto label : specification->labelName()) {
		result.push_back(TransformIdentifier(*label));
	}
	return !result.empty();
}

bool GqlTransformer::TransformGraphTypeProperties(GQLParser::PropertyTypesSpecificationContext *specification,
                                                  vector<GqlGraphPropertyDefinition> &result) {
	if (!specification || !specification->propertyTypeList()) {
		return true;
	}
	for (auto property : specification->propertyTypeList()->propertyType()) {
		if (!property->propertyName() || !property->propertyValueType() ||
		    !property->propertyValueType()->valueType()) {
			return false;
		}
		GqlGraphPropertyDefinition definition;
		definition.name = TransformIdentifier(*property->propertyName());
		definition.source = SourceRange(*property);
		definition.gql_type = StringUtil::Upper(property->propertyValueType()->valueType()->getText());
		definition.nullable = !StringUtil::EndsWith(definition.gql_type, "NOTNULL") ||
		                      dynamic_cast<GQLParser::ClosedDynamicUnionTypeAtl2Context *>(
		                          property->propertyValueType()->valueType()) != nullptr;
		if (!definition.nullable && StringUtil::EndsWith(definition.gql_type, "NOTNULL")) {
			definition.gql_type.resize(definition.gql_type.size() - 7);
		}
		result.push_back(std::move(definition));
	}
	return true;
}

std::any GqlTransformer::visitDropGraphStatement(GQLParser::DropGraphStatementContext *context) {
	auto parent_and_name = context->catalogGraphParentAndName();
	GqlCatalogReference graph;
	if (!parent_and_name || !parent_and_name->graphName() ||
	    !TransformObjectParent(parent_and_name->catalogObjectParentReference(), graph.schema) ||
	    !TransformGraphName(*parent_and_name->graphName(), graph.name)) {
		Unsupported(*context, "graph name form");
		return {};
	}
	auto drop =
	    make_shared_ptr<GqlDropGraphStatement>(SourceRange(*context), std::move(graph.name), context->IF() != nullptr);
	drop->graph_schema = std::move(graph.schema);
	statement = std::move(drop);
	return {};
}

std::any GqlTransformer::visitSessionSetGraphClause(GQLParser::SessionSetGraphClauseContext *context) {
	GqlCatalogReference graph;
	bool current = false;
	if (!TransformGraphExpression(context->graphExpression(), graph, current) || current) {
		Unsupported(*context, "non-simple graph expressions");
		return {};
	}
	auto set_graph = make_shared_ptr<GqlSessionSetGraphStatement>(SourceRange(*context), std::move(graph.name));
	set_graph->graph_schema = std::move(graph.schema);
	statement = std::move(set_graph);
	return {};
}

std::any GqlTransformer::visitSessionResetCommand(GQLParser::SessionResetCommandContext *context) {
	auto arguments = context->sessionResetArguments();
	if (arguments && arguments->GRAPH()) {
		statement = make_shared_ptr<GqlSessionResetGraphStatement>(SourceRange(*context));
	} else if (arguments && arguments->SCHEMA()) {
		statement =
		    make_shared_ptr<GqlSessionResetStatement>(GqlStatementType::SESSION_RESET_SCHEMA, SourceRange(*context));
	} else if (arguments && arguments->TIME()) {
		statement =
		    make_shared_ptr<GqlSessionResetStatement>(GqlStatementType::SESSION_RESET_TIME_ZONE, SourceRange(*context));
	} else if (arguments && arguments->PARAMETERS()) {
		statement = make_shared_ptr<GqlSessionResetParametersStatement>(SourceRange(*context), string());
	} else if (arguments && arguments->sessionParameterSpecification()) {
		statement = make_shared_ptr<GqlSessionResetParametersStatement>(
		    SourceRange(*context), arguments->sessionParameterSpecification()->getText().substr(1));
	} else {
		// With no arguments, SESSION RESET resets every session characteristic.
		statement = make_shared_ptr<GqlSessionResetStatement>(GqlStatementType::SESSION_RESET_CHARACTERISTICS,
		                                                      SourceRange(*context));
	}
	return {};
}

std::any GqlTransformer::visitSessionCloseCommand(GQLParser::SessionCloseCommandContext *context) {
	// A session cannot end its own connection, so closing it resets its characteristics.
	statement = make_shared_ptr<GqlSessionResetStatement>(GqlStatementType::SESSION_RESET_CHARACTERISTICS,
	                                                      SourceRange(*context));
	return {};
}

std::any GqlTransformer::visitSessionSetTimeZoneClause(GQLParser::SessionSetTimeZoneClauseContext *context) {
	auto value = context->setTimeZoneValue();
	if (!value || !value->timeZoneString()) {
		Unsupported(*context, "time zone value");
		return {};
	}
	statement = make_shared_ptr<GqlSessionSetTimeZoneStatement>(SourceRange(*context),
	                                                            UnquoteString(value->timeZoneString()->getText()));
	return {};
}

std::any
GqlTransformer::visitSessionSetValueParameterClause(GQLParser::SessionSetValueParameterClauseContext *context) {
	auto name = context->sessionSetParameterName();
	auto initializer = context->optTypedValueInitializer();
	if (!name || !name->sessionParameterSpecification() || !initializer || !initializer->valueInitializer()) {
		Unsupported(*context, "session parameter form");
		return {};
	}
	shared_ptr<GqlExpression> expression;
	if (!TransformExpression(*initializer->valueInitializer()->valueExpression(), expression)) {
		if (!statement) {
			Unsupported(*context, "session parameter value");
		}
		return {};
	}
	auto set_value = make_shared_ptr<GqlSessionSetValueStatement>(
	    SourceRange(*context), name->sessionParameterSpecification()->getText().substr(1), std::move(expression));
	set_value->if_not_exists = name->IF() != nullptr;
	if (auto type = initializer->valueType()) {
		set_value->value_type = type->getText();
	}
	statement = std::move(set_value);
	return {};
}

std::any GqlTransformer::visitInsertStatement(GQLParser::InsertStatementContext *context) {
	auto insert = TransformInsert(*context, false);
	if (insert) {
		statement = std::move(insert);
	}
	return {};
}

shared_ptr<GqlInsertStatement> GqlTransformer::TransformInsert(GQLParser::InsertStatementContext &context,
                                                               bool allow_expressions) {
	auto pattern = context.insertGraphPattern();
	if (!pattern || !pattern->insertPathPatternList()) {
		Unsupported(context, "empty INSERT pattern");
		return nullptr;
	}
	auto paths = pattern->insertPathPatternList()->insertPathPattern();
	if (paths.empty()) {
		Unsupported(context, "empty INSERT path list");
		return nullptr;
	}
	auto insert = make_shared_ptr<GqlInsertStatement>(SourceRange(context));
	for (auto path : paths) {
		auto nodes = path->insertNodePattern();
		auto edge_patterns = path->insertEdgePattern();
		if (nodes.empty() || edge_patterns.size() + 1 != nodes.size()) {
			Unsupported(context, "invalid INSERT path topology");
			return nullptr;
		}
		auto vertex_offset = insert->vertices.size();
		for (auto node : nodes) {
			GqlInsertElement element;
			element.source = SourceRange(*node);
			if (!TransformInsertElement(node->insertElementPatternFiller(), element, allow_expressions)) {
				return nullptr;
			}
			insert->vertices.push_back(std::move(element));
		}
		for (idx_t index = 0; index < edge_patterns.size(); index++) {
			GqlInsertEdge edge;
			edge.source = SourceRange(*edge_patterns[index]);
			GQLParser::InsertElementPatternFillerContext *filler = nullptr;
			if (auto pointing_right = edge_patterns[index]->insertEdgePointingRight()) {
				edge.source_vertex = vertex_offset + index;
				edge.target_vertex = vertex_offset + index + 1;
				filler = pointing_right->insertElementPatternFiller();
			} else if (auto pointing_left = edge_patterns[index]->insertEdgePointingLeft()) {
				edge.source_vertex = vertex_offset + index + 1;
				edge.target_vertex = vertex_offset + index;
				filler = pointing_left->insertElementPatternFiller();
			} else if (auto undirected = edge_patterns[index]->insertEdgeUndirected()) {
				edge.source_vertex = vertex_offset + index;
				edge.target_vertex = vertex_offset + index + 1;
				edge.undirected = true;
				filler = undirected->insertElementPatternFiller();
			} else {
				Unsupported(context, "INSERT edge pattern");
				return nullptr;
			}
			if (!TransformInsertElement(filler, edge, allow_expressions)) {
				return nullptr;
			}
			insert->edges.push_back(std::move(edge));
		}
	}
	return insert;
}

bool GqlTransformer::TransformInsertElement(GQLParser::InsertElementPatternFillerContext *filler,
                                            GqlInsertElement &element, bool allow_expressions) {
	if (!filler) {
		return true;
	}
	if (auto declaration = filler->elementVariableDeclaration()) {
		auto text = declaration->getText();
		if (!IsRegularIdentifier(text)) {
			Unsupported(*filler, "delimited variables in INSERT");
			return false;
		}
		element.variable = TransformIdentifier(*declaration);
	}
	auto specification = filler->labelAndPropertySetSpecification();
	if (!specification) {
		return true;
	}
	if (auto labels = specification->labelSetSpecification()) {
		for (auto label : labels->labelName()) {
			element.labels.push_back(TransformIdentifier(*label));
		}
	}
	auto property_specification = specification->elementPropertySpecification();
	if (!property_specification) {
		return true;
	}
	for (auto property : property_specification->propertyKeyValuePairList()->propertyKeyValuePair()) {
		GqlPropertyAssignment assignment;
		assignment.source = SourceRange(*property);
		assignment.name = TransformIdentifier(*property->propertyName());
		if (allow_expressions) {
			if (!TransformExpression(*property->valueExpression(), assignment.expression)) {
				Unsupported(*property, "INSERT property expression");
				return false;
			}
		} else if (!TransformLiteral(*property->valueExpression(), assignment.value)) {
			Unsupported(*property, "non-scalar literal property values in INSERT");
			return false;
		}
		element.properties.push_back(std::move(assignment));
	}
	return true;
}

bool GqlTransformer::TransformCall(GQLParser::GqlProgramContext &root) {
	vector<GQLParser::NamedProcedureCallContext *> procedure_calls;
	vector<GQLParser::ReturnStatementContext *> return_statements;
	vector<GQLParser::OrderByAndPageStatementContext *> order_statements;
	CollectContexts(&root, procedure_calls);
	CollectContexts(&root, return_statements);
	CollectContexts(&root, order_statements);
	auto fail = [&]() {
		if (!statement) {
			Unsupported(root, "CALL/YIELD/RETURN procedure pipeline");
		}
		return false;
	};
	if (procedure_calls.size() != 1 || return_statements.size() != 1 || order_statements.size() > 1) {
		return fail();
	}

	auto procedure = procedure_calls[0];
	auto reference = procedure->procedureReference();
	if (!reference) {
		return fail();
	}
	auto reference_text = reference->getText();
	auto separator = reference_text.find('.');
	auto namespace_text = reference_text.substr(0, separator);
	auto procedure_name_text = separator == string::npos ? string() : reference_text.substr(separator + 1);
	if (separator == string::npos || separator != reference_text.rfind('.') || namespace_text.empty() ||
	    procedure_name_text.empty() || namespace_text.front() == '"' || namespace_text.front() == '`' ||
	    procedure_name_text.front() == '"' || procedure_name_text.front() == '`' ||
	    !IsRegularIdentifier(namespace_text) || !IsRegularIdentifier(procedure_name_text) ||
	    !StringUtil::CIEquals(namespace_text, "algo")) {
		return fail();
	}

	auto call = make_shared_ptr<GqlCallStatement>(SourceRange(root));
	call->procedure_namespace.value = StringUtil::Lower(namespace_text);
	call->procedure_namespace.source = SourceRange(*reference);
	call->procedure_name.value = StringUtil::Lower(procedure_name_text);
	call->procedure_name.source = SourceRange(*reference);
	if (auto arguments = procedure->procedureArgumentList()) {
		for (auto argument : arguments->procedureArgument()) {
			GqlLiteral literal;
			if (!argument->valueExpression() || !TransformLiteral(*argument->valueExpression(), literal)) {
				return fail();
			}
			call->arguments.push_back(std::move(literal));
			call->argument_names.push_back(TransformCallArgumentName(*argument));
		}
	}

	auto yield = procedure->yieldClause();
	if (!yield || !yield->yieldItemList()) {
		return fail();
	}
	std::unordered_set<string> yielded_names;
	for (auto item : yield->yieldItemList()->yieldItem()) {
		if (!item->yieldItemName() || !item->yieldItemName()->fieldName() ||
		    !IsRegularIdentifier(item->yieldItemName()->fieldName()->getText())) {
			return fail();
		}
		GqlYieldItem yield_item;
		yield_item.field = TransformIdentifier(*item->yieldItemName()->fieldName());
		yield_item.source = SourceRange(*item);
		if (auto alias = item->yieldItemAlias()) {
			if (!alias->bindingVariable() || !IsRegularIdentifier(alias->bindingVariable()->getText())) {
				return fail();
			}
			yield_item.alias = TransformIdentifier(*alias->bindingVariable());
		}
		auto output_name = yield_item.alias.IsEmpty() ? yield_item.field.value : yield_item.alias.value;
		if (!yielded_names.insert(output_name).second) {
			return fail();
		}
		call->yield_items.push_back(std::move(yield_item));
	}
	if (call->yield_items.empty()) {
		return fail();
	}

	auto body = return_statements[0]->returnStatementBody();
	if (!body || body->groupByClause() || (!body->ASTERISK() && !body->returnItemList())) {
		return fail();
	}
	if (body->setQuantifier()) {
		call->distinct = body->setQuantifier()->DISTINCT() != nullptr;
	}
	std::unordered_set<string> projection_names;
	if (body->ASTERISK()) {
		vector<const GqlYieldItem *> sorted_yields;
		for (const auto &yield_item : call->yield_items) {
			sorted_yields.push_back(&yield_item);
		}
		std::sort(sorted_yields.begin(), sorted_yields.end(), [](const GqlYieldItem *left, const GqlYieldItem *right) {
			auto left_name = left->alias.IsEmpty() ? left->field.value : left->alias.value;
			auto right_name = right->alias.IsEmpty() ? right->field.value : right->alias.value;
			return left_name < right_name;
		});
		for (const auto yield_item : sorted_yields) {
			auto output_name = yield_item->alias.IsEmpty() ? yield_item->field.value : yield_item->alias.value;
			GqlProjection projection;
			projection.expression = make_shared_ptr<GqlExpression>();
			projection.expression->type = GqlExpressionType::VARIABLE_REFERENCE;
			projection.expression->variable.value = output_name;
			projection.expression->variable.source = yield_item->source;
			projection.expression->source = yield_item->source;
			projection.source = yield_item->source;
			call->projections.push_back(std::move(projection));
		}
	} else {
		for (auto item : body->returnItemList()->returnItem()) {
			GqlProjection projection;
			if (!TransformProjection(item, projection) ||
			    projection.expression->type != GqlExpressionType::VARIABLE_REFERENCE ||
			    yielded_names.find(projection.expression->variable.value) == yielded_names.end()) {
				return fail();
			}
			auto output_name =
			    projection.alias.IsEmpty() ? projection.expression->variable.value : projection.alias.value;
			if (!projection_names.insert(output_name).second) {
				return fail();
			}
			call->projections.push_back(std::move(projection));
		}
	}
	if (call->projections.empty()) {
		return fail();
	}

	if (!order_statements.empty()) {
		auto order_page = order_statements[0];
		if (auto order_clause = order_page->orderByClause()) {
			for (auto specification : order_clause->sortSpecificationList()->sortSpecification()) {
				GqlOrderBy order;
				order.source = SourceRange(*specification);
				auto expression = specification->sortKey()->aggregatingValueExpression()->valueExpression();
				if (!TransformExpression(*expression, order.expression) ||
				    order.expression->type != GqlExpressionType::VARIABLE_REFERENCE) {
					return fail();
				}
				auto name = order.expression->variable.value;
				if (yielded_names.find(name) == yielded_names.end() &&
				    projection_names.find(name) == projection_names.end()) {
					return fail();
				}
				if (auto ordering = specification->orderingSpecification()) {
					order.descending = ordering->DESC() || ordering->DESCENDING();
				}
				if (auto null_order = specification->nullOrdering()) {
					order.null_order_specified = true;
					order.nulls_first = null_order->FIRST() != nullptr;
				}
				call->order_by.push_back(std::move(order));
			}
		}
		if (auto offset = order_page->offsetClause()) {
			if (!TransformNonNegativeInteger(offset->nonNegativeIntegerSpecification(), call->offset)) {
				return fail();
			}
			call->has_offset = true;
		}
		if (auto limit = order_page->limitClause()) {
			if (!TransformNonNegativeInteger(limit->nonNegativeIntegerSpecification(), call->limit)) {
				return fail();
			}
			call->has_limit = true;
		}
	}
	statement = std::move(call);
	return true;
}

shared_ptr<GqlStatement> GqlTransformer::TransformQueryOperand(antlr4::ParserRuleContext &operand) {
	statement.reset();
	vector<GQLParser::StatementBlockContext *> blocks;
	CollectContexts(&operand, blocks);
	vector<GQLParser::CompositeQueryExpressionContext *> composites;
	CollectContexts(&operand, composites);
	if (!blocks.empty() && !blocks[0]->nextStatement().empty()) {
		TransformNext(*blocks[0]);
	} else if (!composites.empty() && composites[0]->queryConjunction()) {
		TransformComposite(*composites[0]);
	} else {
		TransformMatch(operand);
	}
	if (!statement) {
		Unsupported(operand, "query operand");
	}
	return statement;
}

bool GqlTransformer::TransformNext(GQLParser::StatementBlockContext &block) {
	// Only the last statement may modify data; the statements before it pass rows on.
	auto query_operand = [&](antlr4::ParserRuleContext &operand, bool last) -> shared_ptr<GqlStatement> {
		auto result = TransformQueryOperand(operand);
		if (result->type == GqlStatementType::UNSUPPORTED) {
			return nullptr;
		}
		if ((result->type != GqlStatementType::MATCH && result->type != GqlStatementType::COMPOSITE_QUERY) ||
		    (!last && result->type == GqlStatementType::MATCH && result->Cast<GqlMatchStatement>().has_mutation)) {
			Unsupported(operand, "data modification before NEXT");
			return nullptr;
		}
		return result;
	};
	auto previous = query_operand(*block.statement(), false);
	if (!previous) {
		return false;
	}
	for (auto next : block.nextStatement()) {
		auto current = query_operand(*next->statement(), next == block.nextStatement().back());
		if (!current) {
			return false;
		}
		if (current->type != GqlStatementType::MATCH) {
			Unsupported(*next, "composite query after NEXT");
			return false;
		}
		// A query split at its inline calls is a chain whose first stage holds the clauses before
		// the first call; the rows before NEXT feed that stage, not the last one.
		auto *head = &current->Cast<GqlMatchStatement>();
		while (head->previous && head->previous->type == GqlStatementType::MATCH) {
			head = &head->previous->Cast<GqlMatchStatement>();
		}
		auto &match = *head;
		match.previous = std::move(previous);
		if (auto yield = next->yieldClause()) {
			for (auto item : yield->yieldItemList()->yieldItem()) {
				if (!item->yieldItemName() || !item->yieldItemName()->fieldName()) {
					Unsupported(*next, "NEXT YIELD item");
					return false;
				}
				GqlYieldItem yield_item;
				yield_item.field = TransformIdentifier(*item->yieldItemName()->fieldName());
				yield_item.source = SourceRange(*item);
				if (auto alias = item->yieldItemAlias()) {
					if (!alias->bindingVariable() || !IsRegularIdentifier(alias->bindingVariable()->getText())) {
						Unsupported(*next, "NEXT YIELD alias");
						return false;
					}
					yield_item.alias = TransformIdentifier(*alias->bindingVariable());
				}
				match.previous_yield.push_back(std::move(yield_item));
			}
		}
		previous = std::move(current);
	}
	statement = std::move(previous);
	return true;
}

bool GqlTransformer::TransformComposite(GQLParser::CompositeQueryExpressionContext &expression) {
	auto composite = make_shared_ptr<GqlCompositeQueryStatement>(SourceRange(expression));
	// The grammar is left recursive, so the leftmost primary is innermost.
	vector<GQLParser::CompositeQueryPrimaryContext *> primaries;
	vector<GQLParser::QueryConjunctionContext *> conjunctions;
	auto current = &expression;
	while (current) {
		primaries.push_back(current->compositeQueryPrimary());
		if (current->queryConjunction()) {
			conjunctions.push_back(current->queryConjunction());
		}
		current = current->compositeQueryExpression();
	}
	std::reverse(primaries.begin(), primaries.end());
	std::reverse(conjunctions.begin(), conjunctions.end());
	if (primaries.size() != conjunctions.size() + 1) {
		return false;
	}
	for (auto conjunction : conjunctions) {
		if (conjunction->OTHERWISE()) {
			composite->conjunctions.push_back(GqlQueryConjunction::OTHERWISE);
			composite->all.push_back(true);
			continue;
		}
		auto set_operator = conjunction->setOperator();
		composite->conjunctions.push_back(set_operator->UNION()    ? GqlQueryConjunction::UNION
		                                  : set_operator->EXCEPT() ? GqlQueryConjunction::EXCEPT
		                                                           : GqlQueryConjunction::INTERSECT);
		auto quantifier = set_operator->setQuantifier();
		composite->all.push_back(quantifier && quantifier->ALL());
	}
	for (auto primary : primaries) {
		if (!primary) {
			return false;
		}
		statement.reset();
		if (!TransformMatch(*primary) || !statement) {
			if (!statement) {
				Unsupported(*primary, "composite query operand");
			}
			return false;
		}
		if (statement->type != GqlStatementType::MATCH || statement->Cast<GqlMatchStatement>().has_mutation) {
			Unsupported(*primary, "data modification in a composite query");
			return false;
		}
		composite->branches.push_back(std::move(statement));
	}
	statement = std::move(composite);
	return true;
}

bool GqlTransformer::TransformMatch(antlr4::ParserRuleContext &root) {
	// The EXISTS predicates of this query become its inline calls; a query nested in it keeps its own.
	struct ExistsScope {
		GqlTransformer &transformer;
		vector<shared_ptr<GqlStatement>> outer;
		~ExistsScope() {
			if (!transformer.pending_exists.empty()) {
				transformer.misplaced_exists = true;
			}
			transformer.pending_exists = std::move(outer);
		}
	} exists_scope {*this, std::move(pending_exists)};
	pending_exists.clear();
	vector<GQLParser::MatchStatementContext *> match_statements;
	vector<GQLParser::LetStatementContext *> let_statements;
	vector<GQLParser::FilterStatementContext *> filter_statements;
	vector<GQLParser::OrderByAndPageStatementContext *> order_statements;
	vector<GQLParser::PrimitiveQueryStatementContext *> primitive_statements;
	vector<GQLParser::PrimitiveDataModifyingStatementContext *> modifying_statements;
	vector<GQLParser::ReturnStatementContext *> return_statements;
	vector<GQLParser::NamedProcedureCallContext *> procedure_calls;
	CollectContexts(&root, match_statements);
	CollectContexts(&root, let_statements);
	CollectContexts(&root, filter_statements);
	CollectContexts(&root, order_statements);
	CollectContexts(&root, primitive_statements);
	CollectContexts(&root, modifying_statements);
	CollectContexts(&root, return_statements);
	CollectContexts(&root, procedure_calls);
	vector<GQLParser::ForStatementContext *> for_statements;
	CollectContexts(&root, for_statements);
	vector<GQLParser::CallProcedureStatementContext *> call_statements;
	CollectContexts(&root, call_statements);
	vector<GQLParser::CallProcedureStatementContext *> inline_call_statements;
	for (auto call_statement : call_statements) {
		if (call_statement->procedureCall() && call_statement->procedureCall()->inlineProcedureCall()) {
			inline_call_statements.push_back(call_statement);
		}
	}
	auto has_mutation = !modifying_statements.empty();
	vector<GQLParser::PrimitiveResultStatementContext *> result_statements;
	CollectContexts(&root, result_statements);
	GQLParser::PrimitiveResultStatementContext *finish = nullptr;
	for (auto result_statement : result_statements) {
		if (result_statement->FINISH()) {
			finish = result_statement;
		}
	}
	if (match_statements.empty() && return_statements.empty() && !has_mutation && !finish) {
		return false;
	}
	auto fail = [&]() {
		if (!statement) {
			Unsupported(root, "MATCH pattern or projection");
		}
		return false;
	};
	auto base_primitives =
	    match_statements.size() + let_statements.size() + filter_statements.size() + for_statements.size();
	auto expected_primitives = base_primitives + procedure_calls.size();
	if (!CompatibleModifications(modifying_statements)) {
		Unsupported(*modifying_statements[1], "INSERT, SET or REMOVE, and DELETE statements in one query");
		return false;
	}
	if (procedure_calls.size() > 1 || (has_mutation && !procedure_calls.empty()) ||
	    (finish && (!return_statements.empty() || result_statements.size() != 1)) ||
	    (has_mutation ? !return_statements.empty() || !order_statements.empty()
	                  : return_statements.size() != (finish ? 0 : 1)) ||
	    order_statements.size() > 1 ||
	    (primitive_statements.size() != base_primitives &&
	     primitive_statements.size() != base_primitives + order_statements.size() &&
	     primitive_statements.size() != expected_primitives &&
	     primitive_statements.size() != expected_primitives + order_statements.size())) {
		return fail();
	}

	auto match = make_shared_ptr<GqlMatchStatement>(SourceRange(root));
	// Each EXISTS body runs as an inline call just before the clause that tests its count.
	auto add_exists_calls = [&](idx_t first, const GqlSourceRange &source) {
		for (idx_t index = first; index < pending_exists.size(); index++) {
			GqlInlineCall call;
			call.body = pending_exists[index];
			call.source = source;
			GqlQueryClause clause;
			clause.type = GqlQueryClauseType::INLINE_CALL;
			clause.source = source;
			clause.inline_call_index = match->inline_calls.size();
			match->inline_calls.push_back(std::move(call));
			match->clauses.push_back(std::move(clause));
		}
		pending_exists.resize(first);
	};
	// Set when append_match already placed its MATCH clause ahead of the EXISTS calls its WHERE needs.
	bool match_clause_pushed = false;
	auto append_match = [&](GQLParser::SimpleMatchStatementContext &simple_match, bool optional, idx_t optional_stage,
	                        GqlQueryClause &clause) {
		auto binding_table = simple_match.graphPatternBindingTable();
		auto graph_pattern = binding_table->graphPattern();
		if (binding_table->graphPatternYieldClause() || graph_pattern->matchMode() || graph_pattern->keepClause()) {
			return false;
		}
		auto paths = graph_pattern->pathPatternList()->pathPattern();
		if (paths.empty()) {
			return false;
		}
		clause.type = GqlQueryClauseType::MATCH;
		clause.pattern_begin = match->patterns.size();
		clause.optional = optional;
		clause.optional_stage = optional_stage;
		for (auto path : paths) {
			uint8_t path_search = 0;
			if (auto prefix = path->pathPatternPrefix()) {
				auto search = prefix->pathSearchPrefix();
				auto shortest = search ? search->shortestPathSearch() : nullptr;
				auto any = shortest ? shortest->anyShortestPathSearch() : nullptr;
				auto all = shortest ? shortest->allShortestPathSearch() : nullptr;
				if (!any && !all) {
					return false;
				}
				auto mode = any ? any->pathMode() : all->pathMode();
				if (mode && !mode->WALK()) {
					return false;
				}
				path_search = any ? GQL_PATH_SEARCH_ANY : GQL_PATH_SEARCH_ALL;
			}
			auto path_expression = dynamic_cast<GQLParser::PpePathTermContext *>(path->pathPatternExpression());
			if (!path_expression) {
				return false;
			}
			auto factors = path_expression->pathTerm()->pathFactor();
			if (factors.empty() || factors.size() % 2 == 0) {
				return false;
			}

			GqlPattern ast_pattern;
			ast_pattern.optional = optional;
			ast_pattern.optional_stage = optional_stage;
			ast_pattern.source = SourceRange(*path);
			if (auto declaration = path->pathVariableDeclaration()) {
				ast_pattern.variable = TransformIdentifier(*declaration->pathVariable());
			}
			if (path_search &&
			    (factors.size() != 3 || !dynamic_cast<GQLParser::PfQuantifiedPathPrimaryContext *>(factors[1]))) {
				return false;
			}
			for (idx_t index = 0; index < factors.size(); index++) {
				GQLParser::PathPrimaryContext *path_primary = nullptr;
				GQLParser::GraphPatternQuantifierContext *quantifier = nullptr;
				if (auto factor = dynamic_cast<GQLParser::PfPathPrimaryContext *>(factors[index])) {
					path_primary = factor->pathPrimary();
				} else if (auto factor = dynamic_cast<GQLParser::PfQuantifiedPathPrimaryContext *>(factors[index])) {
					path_primary = factor->pathPrimary();
					quantifier = factor->graphPatternQuantifier();
				} else {
					return false;
				}
				auto primary = dynamic_cast<GQLParser::PpElementPatternContext *>(path_primary);
				if (!primary) {
					return false;
				}
				auto element = primary->elementPattern();
				GqlPatternElement ast_element;
				ast_element.source = SourceRange(*element);
				if (index % 2 == 0) {
					if (!element->nodePattern() ||
					    !TransformMatchElement(element->nodePattern()->elementPatternFiller(),
					                           GqlPatternElementType::VERTEX, ast_element)) {
						return false;
					}
				} else {
					auto edge = element->edgePattern();
					if (!edge) {
						return false;
					}
					GQLParser::ElementPatternFillerContext *filler = nullptr;
					if (auto full = edge->fullEdgePattern()) {
						if (auto pointing_right = full->fullEdgePointingRight()) {
							filler = pointing_right->elementPatternFiller();
							ast_element.edge_direction = GqlEdgeDirection::RIGHT;
						} else if (auto pointing_left = full->fullEdgePointingLeft()) {
							filler = pointing_left->elementPatternFiller();
							ast_element.edge_direction = GqlEdgeDirection::LEFT;
						} else if (auto any = full->fullEdgeAnyDirection()) {
							filler = any->elementPatternFiller();
							ast_element.edge_direction = GqlEdgeDirection::ANY;
						} else if (auto undirected = full->fullEdgeUndirected()) {
							filler = undirected->elementPatternFiller();
							ast_element.edge_direction = GqlEdgeDirection::UNDIRECTED;
						} else if (auto left_or_undirected = full->fullEdgeLeftOrUndirected()) {
							filler = left_or_undirected->elementPatternFiller();
							ast_element.edge_direction = GqlEdgeDirection::LEFT_OR_UNDIRECTED;
						} else if (auto undirected_or_right = full->fullEdgeUndirectedOrRight()) {
							filler = undirected_or_right->elementPatternFiller();
							ast_element.edge_direction = GqlEdgeDirection::UNDIRECTED_OR_RIGHT;
						} else if (auto left_or_right = full->fullEdgeLeftOrRight()) {
							filler = left_or_right->elementPatternFiller();
							ast_element.edge_direction = GqlEdgeDirection::LEFT_OR_RIGHT;
						} else {
							return false;
						}
					} else if (auto abbreviated = edge->abbreviatedEdgePattern()) {
						if (abbreviated->RIGHT_ARROW()) {
							ast_element.edge_direction = GqlEdgeDirection::RIGHT;
						} else if (abbreviated->LEFT_ARROW()) {
							ast_element.edge_direction = GqlEdgeDirection::LEFT;
						} else if (abbreviated->MINUS_SIGN()) {
							ast_element.edge_direction = GqlEdgeDirection::ANY;
						} else if (abbreviated->LEFT_MINUS_RIGHT()) {
							ast_element.edge_direction = GqlEdgeDirection::LEFT_OR_RIGHT;
						} else if (abbreviated->TILDE()) {
							ast_element.edge_direction = GqlEdgeDirection::UNDIRECTED;
						} else if (abbreviated->LEFT_ARROW_TILDE()) {
							ast_element.edge_direction = GqlEdgeDirection::LEFT_OR_UNDIRECTED;
						} else if (abbreviated->TILDE_RIGHT_ARROW()) {
							ast_element.edge_direction = GqlEdgeDirection::UNDIRECTED_OR_RIGHT;
						} else {
							return false;
						}
					} else {
						return false;
					}
					if (!TransformMatchElement(filler, GqlPatternElementType::EDGE, ast_element)) {
						return false;
					}
				}
				if (quantifier) {
					if (index % 2 == 0) {
						Unsupported(*quantifier, "non-fixed or non-edge path quantifiers");
						return false;
					}
					if (!ast_element.variable.IsEmpty() && path_search != GQL_PATH_SEARCH_ALL) {
						Unsupported(*quantifier, "group variables in quantified paths");
						return false;
					}
					idx_t minimum_repetitions;
					idx_t maximum_repetitions;
					bool unbounded = false;
					if (quantifier->ASTERISK()) {
						minimum_repetitions = 0;
						maximum_repetitions = 0;
						unbounded = true;
					} else if (quantifier->PLUS_SIGN()) {
						minimum_repetitions = 1;
						maximum_repetitions = 1;
						unbounded = true;
					} else if (auto fixed = quantifier->fixedQuantifier()) {
						if (!TransformPathBound(fixed->unsignedInteger(), minimum_repetitions) ||
						    minimum_repetitions == 0) {
							Unsupported(*quantifier, "fixed path quantifier outside the supported range 1..64");
							return false;
						}
						maximum_repetitions = minimum_repetitions;
					} else if (auto general = quantifier->generalQuantifier()) {
						minimum_repetitions = 0;
						if (general->lowerBound() &&
						    !TransformPathBound(general->lowerBound()->unsignedInteger(), minimum_repetitions)) {
							Unsupported(*quantifier, "path quantifier bounds outside the supported range 1..64");
							return false;
						}
						if (!general->upperBound()) {
							maximum_repetitions = minimum_repetitions;
							unbounded = true;
						} else if (!TransformPathBound(general->upperBound()->unsignedInteger(), maximum_repetitions) ||
						           minimum_repetitions == 0 || maximum_repetitions == 0) {
							Unsupported(*quantifier, "path quantifier bounds outside the supported range 1..64");
							return false;
						}
					} else {
						Unsupported(*quantifier, "path quantifier form");
						return false;
					}
					ast_element.quantified = true;
					ast_element.shortest = path_search;
					ast_element.unbounded = unbounded;
					ast_element.minimum_repetitions = minimum_repetitions;
					ast_element.maximum_repetitions = maximum_repetitions;
					ast_element.quantifier_source = SourceRange(*quantifier);
				}
				ast_pattern.elements.push_back(std::move(ast_element));
			}
			match->patterns.push_back(std::move(ast_pattern));
		}
		clause.pattern_count = match->patterns.size() - clause.pattern_begin;

		if (auto where = graph_pattern->graphPatternWhereClause()) {
			shared_ptr<GqlExpression> predicate;
			auto first_exists = pending_exists.size();
			if (!TransformSearchCondition(*where->searchCondition(), predicate)) {
				return false;
			}
			if (pending_exists.size() == first_exists) {
				clause.predicate_indices.push_back(match->predicates.size());
				match->predicates.push_back(std::move(predicate));
				return true;
			}
			// The counts EXISTS tests exist only after the match, so the condition becomes a FILTER after it.
			if (optional) {
				Unsupported(*where, "EXISTS in an OPTIONAL MATCH WHERE clause");
				return false;
			}
			auto source = SourceRange(*where);
			// The calls read the match's variables, so the match precedes them.
			match->clauses.push_back(clause);
			match_clause_pushed = true;
			add_exists_calls(first_exists, source);
			GqlQueryClause filter;
			filter.type = GqlQueryClauseType::FILTER;
			filter.source = source;
			filter.predicate_index = match->predicates.size();
			match->predicates.push_back(std::move(predicate));
			match->clauses.push_back(std::move(filter));
		}
		return true;
	};

	bool saw_mandatory = false;
	bool saw_optional = false;
	idx_t optional_stage = 0;
	for (auto match_statement : match_statements) {
		GQLParser::SimpleMatchStatementContext *simple_match = nullptr;
		bool optional = false;
		if (match_statement->simpleMatchStatement()) {
			simple_match = match_statement->simpleMatchStatement();
			saw_mandatory = true;
		} else if (auto optional_match = match_statement->optionalMatchStatement()) {
			auto operand = optional_match->optionalOperand();
			if (!operand || !operand->simpleMatchStatement()) {
				return fail();
			}
			simple_match = operand->simpleMatchStatement();
			optional = true;
			if (saw_mandatory || saw_optional) {
				optional_stage++;
			}
			saw_optional = true;
		}
		if (!simple_match || (has_mutation && optional)) {
			return fail();
		}
		GqlQueryClause clause;
		clause.source = SourceRange(*match_statement);
		match_clause_pushed = false;
		if (!append_match(*simple_match, optional, optional ? optional_stage : 0, clause)) {
			return fail();
		}
		if (!match_clause_pushed) {
			match->clauses.push_back(std::move(clause));
		}
	}
	for (auto filter : filter_statements) {
		auto condition = filter->searchCondition();
		if (!condition && filter->whereClause()) {
			condition = filter->whereClause()->searchCondition();
		}
		shared_ptr<GqlExpression> predicate;
		auto first_exists = pending_exists.size();
		if (!condition || !TransformSearchCondition(*condition, predicate)) {
			return fail();
		}
		add_exists_calls(first_exists, SourceRange(*filter));
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::FILTER;
		clause.source = SourceRange(*filter);
		clause.predicate_index = match->predicates.size();
		match->predicates.push_back(std::move(predicate));
		match->clauses.push_back(std::move(clause));
	}
	// A procedure's VALUE definitions bind values for its statements, as a leading LET does.
	vector<GQLParser::BindingVariableDefinitionBlockContext *> definition_blocks;
	CollectContexts(&root, definition_blocks);
	for (auto block : definition_blocks) {
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::LET;
		clause.source = SourceRange(*block);
		clause.let_begin = match->let_bindings.size();
		for (auto definition : block->bindingVariableDefinition()) {
			auto value_definition = definition->valueVariableDefinition();
			if (!value_definition) {
				Unsupported(*definition, "graph and binding table variable definitions");
				return false;
			}
			auto initializer = value_definition->optTypedValueInitializer();
			auto variable = value_definition->bindingVariable();
			if (!initializer || initializer->typed() || initializer->valueType() || !initializer->valueInitializer() ||
			    !variable || !IsRegularIdentifier(variable->getText())) {
				return fail();
			}
			GqlLetBinding binding;
			binding.variable = TransformIdentifier(*variable);
			binding.source = SourceRange(*definition);
			if (!TransformExpression(*initializer->valueInitializer()->valueExpression(), binding.expression)) {
				return fail();
			}
			match->let_bindings.push_back(std::move(binding));
		}
		clause.let_count = match->let_bindings.size() - clause.let_begin;
		match->clauses.push_back(std::move(clause));
	}
	for (auto let : let_statements) {
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::LET;
		clause.source = SourceRange(*let);
		clause.let_begin = match->let_bindings.size();
		for (auto definition : let->letVariableDefinitionList()->letVariableDefinition()) {
			GQLParser::BindingVariableContext *variable = definition->bindingVariable();
			GQLParser::ValueExpressionContext *value = definition->valueExpression();
			if (auto value_definition = definition->valueVariableDefinition()) {
				auto initializer = value_definition->optTypedValueInitializer();
				if (!initializer || initializer->typed() || initializer->valueType() ||
				    !initializer->valueInitializer()) {
					return fail();
				}
				variable = value_definition->bindingVariable();
				value = initializer->valueInitializer()->valueExpression();
			}
			if (!variable || !value || !IsRegularIdentifier(variable->getText())) {
				return fail();
			}
			GqlLetBinding binding;
			binding.variable = TransformIdentifier(*variable);
			binding.source = SourceRange(*definition);
			if (!TransformExpression(*value, binding.expression)) {
				return fail();
			}
			match->let_bindings.push_back(std::move(binding));
		}
		clause.let_count = match->let_bindings.size() - clause.let_begin;
		if (clause.let_count == 0) {
			return fail();
		}
		match->clauses.push_back(std::move(clause));
	}
	for (auto procedure : procedure_calls) {
		auto reference = procedure->procedureReference();
		if (!reference) {
			return fail();
		}
		auto reference_text = reference->getText();
		auto separator = reference_text.find('.');
		auto namespace_text = reference_text.substr(0, separator);
		auto procedure_name_text = separator == string::npos ? string() : reference_text.substr(separator + 1);
		if (separator == string::npos || separator != reference_text.rfind('.') || namespace_text.empty() ||
		    procedure_name_text.empty() || !IsRegularIdentifier(namespace_text) ||
		    !IsRegularIdentifier(procedure_name_text) || !StringUtil::CIEquals(namespace_text, "algo")) {
			return fail();
		}

		GqlProcedureCall call;
		call.source = SourceRange(*procedure);
		call.procedure_namespace.value = StringUtil::Lower(namespace_text);
		call.procedure_namespace.source = SourceRange(*reference);
		call.procedure_name.value = StringUtil::Lower(procedure_name_text);
		call.procedure_name.source = SourceRange(*reference);
		if (auto arguments = procedure->procedureArgumentList()) {
			for (auto argument : arguments->procedureArgument()) {
				shared_ptr<GqlExpression> expression;
				if (!argument->valueExpression() || !TransformExpression(*argument->valueExpression(), expression)) {
					return fail();
				}
				call.arguments.push_back(std::move(expression));
			}
		}
		auto yield = procedure->yieldClause();
		if (!yield || !yield->yieldItemList()) {
			return fail();
		}
		std::unordered_set<string> output_names;
		for (auto item : yield->yieldItemList()->yieldItem()) {
			if (!item->yieldItemName() || !item->yieldItemName()->fieldName() ||
			    !IsRegularIdentifier(item->yieldItemName()->fieldName()->getText())) {
				return fail();
			}
			GqlYieldItem yield_item;
			yield_item.field = TransformIdentifier(*item->yieldItemName()->fieldName());
			yield_item.source = SourceRange(*item);
			if (auto alias = item->yieldItemAlias()) {
				if (!alias->bindingVariable() || !IsRegularIdentifier(alias->bindingVariable()->getText())) {
					return fail();
				}
				yield_item.alias = TransformIdentifier(*alias->bindingVariable());
			}
			auto output_name = yield_item.alias.IsEmpty() ? yield_item.field.value : yield_item.alias.value;
			if (!output_names.insert(output_name).second) {
				return fail();
			}
			call.yield_items.push_back(std::move(yield_item));
		}
		if (call.yield_items.empty()) {
			return fail();
		}
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::CALL;
		clause.source = call.source;
		clause.procedure_call_index = match->procedure_calls.size();
		match->procedure_calls.push_back(std::move(call));
		match->clauses.push_back(std::move(clause));
	}
	for (auto call_statement : inline_call_statements) {
		auto inline_call = call_statement->procedureCall()->inlineProcedureCall();
		GqlInlineCall call;
		call.source = SourceRange(*call_statement);
		call.optional = call_statement->OPTIONAL() != nullptr;
		if (auto scope = inline_call->variableScopeClause()) {
			call.has_scope = true;
			if (auto references = scope->bindingVariableReferenceList()) {
				for (auto reference : references->bindingVariableReference()) {
					if (!IsRegularIdentifier(reference->getText())) {
						return fail();
					}
					call.scope.push_back(TransformIdentifier(*reference));
				}
			}
		}
		auto outer = std::move(match);
		call.body = TransformQueryOperand(*inline_call->nestedProcedureSpecification());
		match = std::move(outer);
		if (call.body->type == GqlStatementType::UNSUPPORTED) {
			return false;
		}
		if ((call.body->type != GqlStatementType::MATCH && call.body->type != GqlStatementType::COMPOSITE_QUERY) ||
		    (call.body->type == GqlStatementType::MATCH && call.body->Cast<GqlMatchStatement>().has_mutation)) {
			Unsupported(*call_statement, "inline procedure call with data modification");
			return false;
		}
		statement.reset();
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::INLINE_CALL;
		clause.source = call.source;
		clause.inline_call_index = match->inline_calls.size();
		match->inline_calls.push_back(std::move(call));
		match->clauses.push_back(std::move(clause));
	}
	// FOR over an ALL SHORTEST group variable unwinds the search itself; any other FOR
	// unnests a list value.
	vector<GQLParser::ForStatementContext *> group_for_statements;
	for (auto for_statement : for_statements) {
		auto item = for_statement->forItem();
		if (!item || !item->forItemAlias() || !item->forItemSource()) {
			return fail();
		}
		const auto source = item->forItemSource()->getText();
		const auto for_start = for_statement->getStart()->getStartIndex();
		bool group_variable = false;
		for (auto &pattern : match->patterns) {
			for (auto &element : pattern.elements) {
				group_variable =
				    group_variable || (element.shortest == GQL_PATH_SEARCH_ALL && element.variable.value == source &&
				                       pattern.source.start_offset < for_start);
			}
		}
		if (group_variable) {
			group_for_statements.push_back(for_statement);
			continue;
		}
		GqlForItem for_item;
		for_item.source = SourceRange(*for_statement);
		auto variable = item->forItemAlias()->bindingVariable();
		if (!variable || !IsRegularIdentifier(variable->getText()) ||
		    !TransformExpression(*item->forItemSource()->valueExpression(), for_item.list)) {
			return fail();
		}
		for_item.variable = TransformIdentifier(*variable);
		if (auto position = for_statement->forOrdinalityOrOffset()) {
			if (!position->bindingVariable() || !IsRegularIdentifier(position->bindingVariable()->getText())) {
				return fail();
			}
			for_item.position = TransformIdentifier(*position->bindingVariable());
			for_item.offset = position->OFFSET() != nullptr;
		}
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::FOR;
		clause.source = for_item.source;
		clause.for_index = match->for_items.size();
		match->for_items.push_back(std::move(for_item));
		match->clauses.push_back(std::move(clause));
	}
	std::stable_sort(match->clauses.begin(), match->clauses.end(),
	                 [](const GqlQueryClause &left, const GqlQueryClause &right) {
		                 return left.source.start_offset < right.source.start_offset;
	                 });
	bool saw_match_clause = false;
	bool saw_call_clause = false;
	bool saw_for_clause = false;
	idx_t active_optional_stage = 0;
	for (auto &clause : match->clauses) {
		if (clause.type == GqlQueryClauseType::INLINE_CALL) {
			if (saw_call_clause) {
				return fail();
			}
			active_optional_stage = 0;
			continue;
		}
		if (clause.type == GqlQueryClauseType::FOR) {
			if (saw_call_clause) {
				return fail();
			}
			saw_for_clause = true;
			active_optional_stage = 0;
			continue;
		}
		if (clause.type == GqlQueryClauseType::MATCH) {
			// The rows a FOR produces are not matched against the graph again.
			if (saw_call_clause || saw_for_clause) {
				Unsupported(root, "MATCH after FOR");
				return false;
			}
			saw_match_clause = true;
			active_optional_stage = clause.optional ? clause.optional_stage : 0;
			continue;
		}
		if (clause.type == GqlQueryClauseType::LET) {
			if (saw_call_clause || clause.let_count == 0 || clause.let_begin > match->let_bindings.size() ||
			    clause.let_count > match->let_bindings.size() - clause.let_begin) {
				return fail();
			}
			// LET is a new linear-query boundary. A following FILTER applies to the
			// complete row produced by the optional stage, not to its right-hand
			// match condition.
			active_optional_stage = 0;
			continue;
		}
		if (clause.type == GqlQueryClauseType::CALL) {
			if (!saw_match_clause || saw_call_clause || clause.procedure_call_index >= match->procedure_calls.size()) {
				return fail();
			}
			saw_call_clause = true;
			active_optional_stage = 0;
			continue;
		}
		if (clause.type != GqlQueryClauseType::FILTER || saw_call_clause ||
		    clause.predicate_index >= match->predicates.size()) {
			return fail();
		}
		clause.optional_stage = active_optional_stage;
	}
	if (has_mutation) {
		// Every statement reads the matched rows as they were before the first one ran, so a later SET may not read
		// a variable an earlier one changed.
		GqlChangedElements changed;
		for (auto modifying_statement : modifying_statements) {
			auto first = match->mutations.size();
			if (!TransformMutation(*modifying_statement, *match)) {
				return false;
			}
			for (idx_t index = first; index < match->mutations.size(); index++) {
				const auto &mutation = match->mutations[index];
				if (changed.ReadBy(mutation.value) || changed.ReadBy(mutation.target)) {
					Unsupported(*modifying_statement, "data modification reading what an earlier statement changes");
					return false;
				}
			}
			for (idx_t index = first; index < match->mutations.size(); index++) {
				changed.Add(match->mutations[index]);
			}
		}
		statement = SplitInlineCalls(std::move(match));
		return true;
	}
	if (!procedure_calls.empty() && !saw_call_clause) {
		return fail();
	}

	if (finish) {
		// FINISH evaluates the query and returns no rows.
		match->return_all = true;
		match->has_limit = true;
		match->limit = 0;
		GqlQueryClause finish_clause;
		finish_clause.type = GqlQueryClauseType::RETURN;
		finish_clause.source = SourceRange(*finish);
		match->clauses.push_back(std::move(finish_clause));
		if (!group_for_statements.empty()) {
			return fail();
		}
		for (const auto &pattern : match->patterns) {
			for (const auto &element : pattern.elements) {
				if (element.shortest == GQL_PATH_SEARCH_ALL && !element.variable.IsEmpty()) {
					return fail();
				}
			}
		}
		statement = SplitInlineCalls(std::move(match));
		return true;
	}
	auto body = return_statements[0]->returnStatementBody();
	if (!body->ASTERISK() && !body->returnItemList()) {
		return fail();
	}
	if (body->ASTERISK() && body->groupByClause()) {
		return fail();
	}
	if (body->setQuantifier()) {
		match->distinct = body->setQuantifier()->DISTINCT() != nullptr;
	}
	auto first_return_exists = pending_exists.size();
	if (body->ASTERISK()) {
		match->return_all = true;
	} else {
		for (auto item : body->returnItemList()->returnItem()) {
			GqlProjection projection;
			if (!TransformProjection(item, projection)) {
				return fail();
			}
			if (!procedure_calls.empty() &&
			    (!projection.expression || projection.expression->type != GqlExpressionType::VARIABLE_REFERENCE)) {
				return fail();
			}
			match->projections.push_back(std::move(projection));
		}
	}
	if (!match->return_all && match->projections.empty()) {
		return fail();
	}
	add_exists_calls(first_return_exists, SourceRange(*return_statements[0]));
	if (auto group_by = body->groupByClause()) {
		auto elements = group_by->groupingElementList();
		if (!elements) {
			return fail();
		}
		for (auto grouping : elements->groupingElement()) {
			auto reference = grouping->bindingVariableReference();
			if (!reference || !IsRegularIdentifier(reference->getText())) {
				return fail();
			}
			match->group_by_variables.push_back(TransformIdentifier(*reference));
		}
	}
	if (!order_statements.empty()) {
		auto order_page = order_statements[0];
		if (auto order_clause = order_page->orderByClause()) {
			for (auto specification : order_clause->sortSpecificationList()->sortSpecification()) {
				GqlOrderBy order;
				order.source = SourceRange(*specification);
				auto expression = specification->sortKey()->aggregatingValueExpression()->valueExpression();
				if (!TransformExpression(*expression, order.expression)) {
					return fail();
				}
				if (!procedure_calls.empty() && order.expression->type != GqlExpressionType::VARIABLE_REFERENCE) {
					return fail();
				}
				if (order.expression->type == GqlExpressionType::VARIABLE_REFERENCE) {
					for (const auto &projection : match->projections) {
						if (!projection.alias.IsEmpty() && projection.alias.value == order.expression->variable.value) {
							order.expression = projection.expression;
							break;
						}
					}
				}
				if (auto ordering = specification->orderingSpecification()) {
					order.descending = ordering->DESC() || ordering->DESCENDING();
				}
				if (auto null_order = specification->nullOrdering()) {
					order.null_order_specified = true;
					order.nulls_first = null_order->FIRST() != nullptr;
				}
				match->order_by.push_back(std::move(order));
			}
		}
		if (auto offset = order_page->offsetClause()) {
			if (!TransformNonNegativeInteger(offset->nonNegativeIntegerSpecification(), match->offset)) {
				Unsupported(*offset, "dynamic or invalid OFFSET");
				return false;
			}
			match->has_offset = true;
		}
		if (auto limit = order_page->limitClause()) {
			if (!TransformNonNegativeInteger(limit->nonNegativeIntegerSpecification(), match->limit)) {
				Unsupported(*limit, "dynamic or invalid LIMIT");
				return false;
			}
			match->has_limit = true;
		}
	}
	GqlQueryClause return_clause;
	return_clause.type = GqlQueryClauseType::RETURN;
	return_clause.source = SourceRange(*return_statements[0]);
	match->clauses.push_back(std::move(return_clause));
	// FOR over an ALL SHORTEST group variable makes the search emit one row per edge,
	// and the group variable then names that edge instead of a list.
	for (auto for_statement : group_for_statements) {
		auto item = for_statement->forItem();
		if (for_statement->forOrdinalityOrOffset() || has_mutation) {
			return fail();
		}
		const auto alias = TransformIdentifier(*item->forItemAlias()->bindingVariable());
		const auto source = item->forItemSource()->getText();
		const auto for_start = for_statement->getStart()->getStartIndex();
		bool found = false;
		for (auto &pattern : match->patterns) {
			for (auto &element : pattern.elements) {
				if (element.shortest == GQL_PATH_SEARCH_ALL && element.variable.value == source &&
				    pattern.source.start_offset < for_start) {
					element.variable = alias;
					element.shortest = GQL_PATH_SEARCH_ALL_STEPS;
					found = true;
				}
			}
		}
		if (!found) {
			return fail();
		}
	}
	for (const auto &pattern : match->patterns) {
		for (const auto &element : pattern.elements) {
			if (element.shortest == GQL_PATH_SEARCH_ALL && !element.variable.IsEmpty()) {
				return fail();
			}
		}
	}
	statement = SplitInlineCalls(std::move(match));
	return true;
}

bool GqlTransformer::TransformMutation(GQLParser::PrimitiveDataModifyingStatementContext &context,
                                       GqlMatchStatement &match) {
	auto fail = [&](antlr4::ParserRuleContext &location, const string &feature) {
		Unsupported(location, feature);
		return false;
	};
	if (auto set = context.setStatement()) {
		auto items = set->setItemList()->setItem();
		for (auto item : items) {
			GqlMutation mutation;
			mutation.source = SourceRange(*item);
			if (auto property = item->setPropertyItem()) {
				if (!IsRegularIdentifier(property->bindingVariableReference()->getText())) {
					return fail(*property, "delimited SET property targets");
				}
				mutation.type = GqlMutationType::SET_PROPERTY;
				mutation.variable = TransformIdentifier(*property->bindingVariableReference());
				mutation.name = TransformIdentifier(*property->propertyName());
				if (!TransformExpression(*property->valueExpression(), mutation.value)) {
					return fail(*property, "SET property expression");
				}
				match.mutations.push_back(std::move(mutation));
			} else if (auto all = item->setAllPropertiesItem()) {
				if (!IsRegularIdentifier(all->bindingVariableReference()->getText())) {
					return fail(*all, "delimited SET all-properties target");
				}
				auto variable = TransformIdentifier(*all->bindingVariableReference());
				auto equals_offset = all->EQUALS_OPERATOR()->getSymbol()->getStartIndex();
				auto merge = equals_offset > 0 && equals_offset <= query.size() && query[equals_offset - 1] == '+';
				auto rhs_offset = NumericCast<idx_t>(equals_offset + 1);
				auto skip_trivia = [&]() {
					while (rhs_offset < query.size()) {
						if (std::isspace(static_cast<unsigned char>(query[rhs_offset]))) {
							rhs_offset++;
							continue;
						}
						if (rhs_offset + 1 < query.size() && query[rhs_offset] == '-' && query[rhs_offset + 1] == '-') {
							rhs_offset += 2;
							while (rhs_offset < query.size() && query[rhs_offset] != '\n') {
								rhs_offset++;
							}
							continue;
						}
						if (rhs_offset + 1 < query.size() && query[rhs_offset] == '/' && query[rhs_offset + 1] == '*') {
							auto end = query.find("*/", rhs_offset + 2);
							if (end == string::npos) {
								return false;
							}
							rhs_offset = end + 2;
							continue;
						}
						break;
					}
					return true;
				};
				if (!skip_trivia() || rhs_offset >= query.size()) {
					return fail(*all, "SET all-properties expression");
				}
				if (query[rhs_offset] != '{') {
					auto expression = make_shared_ptr<GqlExpression>();
					expression->type = GqlExpressionType::VARIABLE_REFERENCE;
					auto identifier_start = rhs_offset;
					string identifier;
					bool delimited = query[rhs_offset] == '`' || query[rhs_offset] == '"';
					if (delimited) {
						auto quote = query[rhs_offset++];
						while (rhs_offset < query.size()) {
							if (query[rhs_offset] != quote) {
								rhs_offset++;
								continue;
							}
							if (rhs_offset + 1 < query.size() && query[rhs_offset + 1] == quote) {
								rhs_offset += 2;
								continue;
							}
							rhs_offset++;
							break;
						}
						identifier = UnquoteString(query.substr(identifier_start, rhs_offset - identifier_start));
					} else {
						if (!(std::isalpha(static_cast<unsigned char>(query[rhs_offset])) ||
						      query[rhs_offset] == '_')) {
							return fail(*all, "SET all-properties expression");
						}
						rhs_offset++;
						while (
						    rhs_offset < query.size() &&
						    (std::isalnum(static_cast<unsigned char>(query[rhs_offset])) || query[rhs_offset] == '_')) {
							rhs_offset++;
						}
						identifier = query.substr(identifier_start, rhs_offset - identifier_start);
					}
					expression->variable.value = StringUtil::Lower(identifier);
					expression->variable.delimited = delimited;
					expression->variable.source = SourceRange(identifier_start, rhs_offset);
					expression->source = expression->variable.source;
					mutation.type = merge ? GqlMutationType::MERGE_PROPERTIES : GqlMutationType::SET_PROPERTIES;
					mutation.variable = std::move(variable);
					mutation.value = std::move(expression);
					mutation.source = SourceRange(mutation.source.start_offset, rhs_offset);
					match.mutations.push_back(std::move(mutation));
					continue;
				}
				if (!merge) {
					mutation.type = GqlMutationType::CLEAR_PROPERTIES;
					mutation.variable = variable;
					match.mutations.push_back(std::move(mutation));
				}
				if (auto properties = all->propertyKeyValuePairList()) {
					for (auto property : properties->propertyKeyValuePair()) {
						GqlMutation assignment;
						assignment.type = GqlMutationType::SET_PROPERTY;
						assignment.variable = variable;
						assignment.name = TransformIdentifier(*property->propertyName());
						assignment.source = SourceRange(*property);
						if (!TransformExpression(*property->valueExpression(), assignment.value)) {
							return fail(*property, "SET all-properties expression");
						}
						match.mutations.push_back(std::move(assignment));
					}
				} else if (merge) {
					mutation.type = GqlMutationType::MERGE_PROPERTIES;
					mutation.variable = variable;
					match.mutations.push_back(std::move(mutation));
				}
			} else if (auto label = item->setLabelItem()) {
				if (!IsRegularIdentifier(label->bindingVariableReference()->getText())) {
					return fail(*label, "delimited SET label targets");
				}
				auto variable = TransformIdentifier(*label->bindingVariableReference());
				vector<GqlIdentifier> labels {TransformIdentifier(*label->labelName())};
				if (!TransformChainedLabels(*label->labelName(), labels)) {
					return fail(*label, "chained SET label targets");
				}
				for (auto &name : labels) {
					GqlMutation label_mutation;
					label_mutation.type = GqlMutationType::SET_LABEL;
					label_mutation.variable = variable;
					label_mutation.name = std::move(name);
					label_mutation.source = label_mutation.name.source;
					match.mutations.push_back(std::move(label_mutation));
				}
			} else {
				return fail(*item, "SET item");
			}
		}
	} else if (auto remove = context.removeStatement()) {
		auto items = remove->removeItemList()->removeItem();
		for (auto item : items) {
			GqlMutation mutation;
			mutation.source = SourceRange(*item);
			if (auto property = item->removePropertyItem()) {
				if (!IsRegularIdentifier(property->bindingVariableReference()->getText())) {
					return fail(*property, "delimited REMOVE property targets");
				}
				mutation.type = GqlMutationType::REMOVE_PROPERTY;
				mutation.variable = TransformIdentifier(*property->bindingVariableReference());
				mutation.name = TransformIdentifier(*property->propertyName());
			} else if (auto label = item->removeLabelItem()) {
				if (!IsRegularIdentifier(label->bindingVariableReference()->getText())) {
					return fail(*label, "delimited REMOVE label targets");
				}
				auto variable = TransformIdentifier(*label->bindingVariableReference());
				vector<GqlIdentifier> labels {TransformIdentifier(*label->labelName())};
				if (!TransformChainedLabels(*label->labelName(), labels)) {
					return fail(*label, "chained REMOVE label targets");
				}
				for (auto &name : labels) {
					GqlMutation label_mutation;
					label_mutation.type = GqlMutationType::REMOVE_LABEL;
					label_mutation.variable = variable;
					label_mutation.name = std::move(name);
					label_mutation.source = label_mutation.name.source;
					match.mutations.push_back(std::move(label_mutation));
				}
				continue;
			} else {
				return fail(*item, "REMOVE item");
			}
			match.mutations.push_back(std::move(mutation));
		}
	} else if (auto deletion = context.deleteStatement()) {
		auto items = deletion->deleteItemList()->deleteItem();
		for (auto item : items) {
			shared_ptr<GqlExpression> target;
			if (!TransformExpression(*item->valueExpression(), target)) {
				return fail(*item, "DELETE target expression");
			}
			GqlMutation mutation;
			mutation.source = SourceRange(*item);
			mutation.type = GqlMutationType::DELETE_ELEMENT;
			mutation.target = std::move(target);
			mutation.detach = deletion->DETACH() != nullptr;
			match.mutations.push_back(std::move(mutation));
		}
	} else if (auto insertion = context.insertStatement()) {
		auto insert = TransformInsert(*insertion, true);
		if (!insert) {
			return false;
		}
		if (match.insertion) {
			AppendInsert(*match.insertion, *insert);
		} else {
			match.insertion = std::move(insert);
		}
	} else {
		return fail(context, "data modification statement");
	}
	match.has_mutation = true;
	return true;
}

bool GqlTransformer::TransformMatchElement(GQLParser::ElementPatternFillerContext *filler, GqlPatternElementType type,
                                           GqlPatternElement &result) {
	result.type = type;
	if (!filler) {
		return true;
	}
	if (filler->elementPatternPredicate()) {
		return false;
	}
	if (auto declaration = filler->elementVariableDeclaration()) {
		if (!IsRegularIdentifier(declaration->getText())) {
			return false;
		}
		result.variable = TransformIdentifier(*declaration);
	}
	if (auto is_label = filler->isLabelExpression()) {
		if (!TransformLabelExpression(*is_label->labelExpression(), result.labels)) {
			result.labels.clear();
			if (!TransformLabelPredicate(*is_label->labelExpression(), nullptr, result.label_expression)) {
				return false;
			}
		}
	}
	return true;
}

bool GqlTransformer::TransformLabelExpression(GQLParser::LabelExpressionContext &context,
                                              vector<GqlIdentifier> &labels) {
	if (auto name = dynamic_cast<GQLParser::LabelExpressionNameContext *>(&context)) {
		labels.push_back(TransformIdentifier(*name->labelName()));
		return true;
	}
	if (auto conjunction = dynamic_cast<GQLParser::LabelExpressionConjunctionContext *>(&context)) {
		for (auto expression : conjunction->labelExpression()) {
			if (!TransformLabelExpression(*expression, labels)) {
				return false;
			}
		}
		return true;
	}
	if (auto parenthesized = dynamic_cast<GQLParser::LabelExpressionParenthesizedContext *>(&context)) {
		return TransformLabelExpression(*parenthesized->labelExpression(), labels);
	}
	return false;
}

bool GqlTransformer::TransformLabelPredicate(GQLParser::LabelExpressionContext &context,
                                             const shared_ptr<GqlExpression> &element,
                                             shared_ptr<GqlExpression> &result) {
	auto expression = make_shared_ptr<GqlExpression>();
	expression->source = SourceRange(context);
	if (auto name = dynamic_cast<GQLParser::LabelExpressionNameContext *>(&context)) {
		expression->type = GqlExpressionType::LABELED;
		expression->property = TransformIdentifier(*name->labelName());
		expression->left = element;
		result = std::move(expression);
		return true;
	}
	if (auto parenthesized = dynamic_cast<GQLParser::LabelExpressionParenthesizedContext *>(&context)) {
		return TransformLabelPredicate(*parenthesized->labelExpression(), element, result);
	}
	if (auto negation = dynamic_cast<GQLParser::LabelExpressionNegationContext *>(&context)) {
		expression->type = GqlExpressionType::UNARY;
		expression->unary_operator = GqlUnaryOperator::NOT;
		if (!TransformLabelPredicate(*negation->labelExpression(), element, expression->left)) {
			return false;
		}
		result = std::move(expression);
		return true;
	}
	vector<GQLParser::LabelExpressionContext *> operands;
	if (auto conjunction = dynamic_cast<GQLParser::LabelExpressionConjunctionContext *>(&context)) {
		expression->binary_operator = GqlBinaryOperator::AND;
		operands = conjunction->labelExpression();
	} else if (auto disjunction = dynamic_cast<GQLParser::LabelExpressionDisjunctionContext *>(&context)) {
		expression->binary_operator = GqlBinaryOperator::OR;
		operands = disjunction->labelExpression();
	} else {
		// The wildcard % has no one-label test.
		return false;
	}
	if (operands.size() != 2) {
		return false;
	}
	expression->type = GqlExpressionType::BINARY;
	if (!TransformLabelPredicate(*operands[0], element, expression->left) ||
	    !TransformLabelPredicate(*operands[1], element, expression->right)) {
		return false;
	}
	result = std::move(expression);
	return true;
}

bool GqlTransformer::TransformProjection(GQLParser::ReturnItemContext *item, GqlProjection &result) {
	auto expression = item->aggregatingValueExpression()->valueExpression();
	if (!TransformExpression(*expression, result.expression)) {
		return false;
	}
	result.source = SourceRange(*item);
	if (auto alias = item->returnItemAlias()) {
		if (!alias->identifier()) {
			return false;
		}
		result.alias = TransformIdentifier(*alias->identifier());
	}
	return true;
}

bool GqlTransformer::TransformSearchCondition(GQLParser::SearchConditionContext &context,
                                              shared_ptr<GqlExpression> &result) {
	if (!context.booleanValueExpression()) {
		return false;
	}
	return TransformExpression(*context.booleanValueExpression()->valueExpression(), result);
}

bool GqlTransformer::TransformExpression(GQLParser::ValueExpressionContext &context,
                                         shared_ptr<GqlExpression> &result) {
	auto expression = make_shared_ptr<GqlExpression>();
	expression->source = SourceRange(context);
	if (auto primary = dynamic_cast<GQLParser::PrimaryExprAltContext *>(&context)) {
		return TransformExpressionPrimary(*primary->valueExpressionPrimary(), result);
	}
	if (auto function = dynamic_cast<GQLParser::ValueFunctionExprAltContext *>(&context)) {
		return TransformValueFunction(*function->valueFunction(), result);
	}
	if (auto signed_expression = dynamic_cast<GQLParser::SignedExprAltContext *>(&context)) {
		expression->type = GqlExpressionType::UNARY;
		expression->unary_operator = signed_expression->MINUS_SIGN() ? GqlUnaryOperator::MINUS : GqlUnaryOperator::PLUS;
		if (!TransformExpression(*signed_expression->valueExpression(), expression->left)) {
			return false;
		}
		result = std::move(expression);
		return true;
	}
	if (auto not_expression = dynamic_cast<GQLParser::NotExprAltContext *>(&context)) {
		expression->type = GqlExpressionType::UNARY;
		expression->unary_operator = GqlUnaryOperator::NOT;
		if (!TransformExpression(*not_expression->valueExpression(), expression->left)) {
			return false;
		}
		result = std::move(expression);
		return true;
	}
	auto transform_binary = [&](GQLParser::ValueExpressionContext &left, GQLParser::ValueExpressionContext &right,
	                            GqlBinaryOperator operation) {
		expression->type = GqlExpressionType::BINARY;
		expression->binary_operator = operation;
		if (!TransformExpression(left, expression->left) || !TransformExpression(right, expression->right)) {
			return false;
		}
		result = std::move(expression);
		return true;
	};
	if (auto mult = dynamic_cast<GQLParser::MultDivExprAltContext *>(&context)) {
		auto children = mult->valueExpression();
		return transform_binary(*children[0], *children[1],
		                        mult->ASTERISK() ? GqlBinaryOperator::MULTIPLY : GqlBinaryOperator::DIVIDE);
	}
	if (auto add = dynamic_cast<GQLParser::AddSubtractExprAltContext *>(&context)) {
		auto children = add->valueExpression();
		return transform_binary(*children[0], *children[1],
		                        add->PLUS_SIGN() ? GqlBinaryOperator::ADD : GqlBinaryOperator::SUBTRACT);
	}
	if (auto concatenate = dynamic_cast<GQLParser::ConcatenationExprAltContext *>(&context)) {
		auto children = concatenate->valueExpression();
		return transform_binary(*children[0], *children[1], GqlBinaryOperator::CONCATENATE);
	}
	if (auto comparison = dynamic_cast<GQLParser::ComparisonExprAltContext *>(&context)) {
		auto children = comparison->valueExpression();
		auto text = comparison->compOp()->getText();
		GqlBinaryOperator operation;
		if (text == "=") {
			operation = GqlBinaryOperator::EQUAL;
		} else if (text == "<>" || text == "!=") {
			operation = GqlBinaryOperator::NOT_EQUAL;
		} else if (text == "<") {
			operation = GqlBinaryOperator::LESS_THAN;
		} else if (text == ">") {
			operation = GqlBinaryOperator::GREATER_THAN;
		} else if (text == "<=") {
			operation = GqlBinaryOperator::LESS_THAN_OR_EQUAL;
		} else if (text == ">=") {
			operation = GqlBinaryOperator::GREATER_THAN_OR_EQUAL;
		} else {
			return false;
		}
		return transform_binary(*children[0], *children[1], operation);
	}
	if (auto conjunction = dynamic_cast<GQLParser::ConjunctiveExprAltContext *>(&context)) {
		auto children = conjunction->valueExpression();
		return transform_binary(*children[0], *children[1], GqlBinaryOperator::AND);
	}
	if (auto disjunction = dynamic_cast<GQLParser::DisjunctiveExprAltContext *>(&context)) {
		auto children = disjunction->valueExpression();
		return transform_binary(*children[0], *children[1],
		                        disjunction->OR() ? GqlBinaryOperator::OR : GqlBinaryOperator::XOR);
	}
	if (auto normalized = dynamic_cast<GQLParser::NormalizedPredicateExprAltContext *>(&context)) {
		// A string is normalized when normalizing it leaves it unchanged; only NFC, the default, is available.
		auto part = normalized->normalizedPredicatePart2();
		if (part->normalForm() && !part->normalForm()->NFC()) {
			Unsupported(*part->normalForm(), "normal forms other than NFC");
			return false;
		}
		shared_ptr<GqlExpression> operand;
		if (!TransformExpression(*normalized->valueExpression(), operand)) {
			return false;
		}
		auto normal = make_shared_ptr<GqlExpression>();
		normal->type = GqlExpressionType::FUNCTION;
		normal->function_name = "nfc_normalize";
		normal->source = expression->source;
		normal->arguments.push_back(operand);
		expression->type = GqlExpressionType::BINARY;
		expression->binary_operator = GqlBinaryOperator::EQUAL;
		expression->left = std::move(normal);
		expression->right = std::move(operand);
		if (!part->NOT()) {
			result = std::move(expression);
			return true;
		}
		result = make_shared_ptr<GqlExpression>();
		result->type = GqlExpressionType::UNARY;
		result->unary_operator = GqlUnaryOperator::NOT;
		result->source = expression->source;
		result->left = std::move(expression);
		return true;
	}
	if (auto predicate_expression = dynamic_cast<GQLParser::PredicateExprAltContext *>(&context)) {
		auto predicate = predicate_expression->predicate();
		if (!predicate) {
			return false;
		}
		if (auto null_predicate = predicate->nullPredicate()) {
			expression->type = GqlExpressionType::IS_NULL;
			expression->negated = null_predicate->nullPredicatePart2()->NOT() != nullptr;
			if (!TransformExpressionPrimary(*null_predicate->valueExpressionPrimary(), expression->left)) {
				return false;
			}
			result = std::move(expression);
			return true;
		}
		// Element predicates name element variables; the binder rewrites each into element comparisons.
		auto variable_reference = [&](GQLParser::ElementVariableReferenceContext *variable,
		                              shared_ptr<GqlExpression> &reference) {
			if (!variable || !IsRegularIdentifier(variable->getText())) {
				return false;
			}
			reference = make_shared_ptr<GqlExpression>();
			reference->type = GqlExpressionType::VARIABLE_REFERENCE;
			reference->variable = TransformIdentifier(*variable);
			reference->source = SourceRange(*variable);
			return true;
		};
		auto element_predicate = [&](const string &name,
		                             const vector<GQLParser::ElementVariableReferenceContext *> &variables,
		                             bool negated) {
			expression->type = GqlExpressionType::FUNCTION;
			expression->function_name = name;
			for (auto variable : variables) {
				shared_ptr<GqlExpression> reference;
				if (!variable_reference(variable, reference)) {
					return false;
				}
				expression->arguments.push_back(std::move(reference));
			}
			if (!negated) {
				result = std::move(expression);
				return true;
			}
			result = make_shared_ptr<GqlExpression>();
			result->type = GqlExpressionType::UNARY;
			result->unary_operator = GqlUnaryOperator::NOT;
			result->source = expression->source;
			result->left = std::move(expression);
			return true;
		};
		if (auto directed = predicate->directedPredicate()) {
			return element_predicate("__gql_is_directed", {directed->elementVariableReference()},
			                         directed->directedPredicatePart2()->NOT() != nullptr);
		}
		if (auto endpoint = predicate->sourceDestinationPredicate()) {
			auto node = endpoint->nodeReference()->elementVariableReference();
			if (auto source = endpoint->sourcePredicatePart2()) {
				return element_predicate("__gql_is_source", {node, source->edgeReference()->elementVariableReference()},
				                         source->NOT() != nullptr);
			}
			auto destination = endpoint->destinationPredicatePart2();
			return element_predicate("__gql_is_destination",
			                         {node, destination->edgeReference()->elementVariableReference()},
			                         destination->NOT() != nullptr);
		}
		if (auto all_different = predicate->all_differentPredicate()) {
			return element_predicate("__gql_all_different", all_different->elementVariableReference(), false);
		}
		if (auto same = predicate->samePredicate()) {
			return element_predicate("__gql_same", same->elementVariableReference(), false);
		}
		if (auto exists = predicate->property_existsPredicate()) {
			// A GQL property never holds the null value, so it exists exactly when it is not null.
			auto property = make_shared_ptr<GqlExpression>();
			property->type = GqlExpressionType::PROPERTY_REFERENCE;
			property->source = SourceRange(*exists);
			property->property = TransformIdentifier(*exists->propertyName());
			if (!variable_reference(exists->elementVariableReference(), property->left)) {
				return false;
			}
			expression->type = GqlExpressionType::IS_NULL;
			expression->negated = true;
			expression->left = std::move(property);
			result = std::move(expression);
			return true;
		}
		if (auto exists = predicate->existsPredicate()) {
			return TransformExists(*exists, result);
		}
		if (auto value_type = predicate->valueTypePredicate()) {
			auto part = value_type->valueTypePredicatePart2();
			shared_ptr<GqlExpression> operand;
			if (!part || !part->valueType() ||
			    !TransformExpressionPrimary(*value_type->valueExpressionPrimary(), operand)) {
				return false;
			}
			// The type's tokens without spaces, as in INT64NOTNULL; the binder reads the type from it.
			auto type = StringUtil::Upper(part->valueType()->getText());
			bool not_null = StringUtil::EndsWith(type, "NOTNULL");
			if (not_null) {
				type = type.substr(0, type.size() - 7);
			}
			expression->type = GqlExpressionType::FUNCTION;
			expression->function_name = "__gql_is_typed";
			expression->arguments.push_back(std::move(operand));
			for (auto literal : {GqlLiteral {GqlLiteralType::STRING, type},
			                     GqlLiteral {GqlLiteralType::BOOLEAN, not_null ? "true" : "false"}}) {
				auto argument = make_shared_ptr<GqlExpression>();
				argument->type = GqlExpressionType::LITERAL;
				argument->literal = std::move(literal);
				argument->source = expression->source;
				expression->arguments.push_back(std::move(argument));
			}
			if (!part->NOT()) {
				result = std::move(expression);
				return true;
			}
			result = make_shared_ptr<GqlExpression>();
			result->type = GqlExpressionType::UNARY;
			result->unary_operator = GqlUnaryOperator::NOT;
			result->source = expression->source;
			result->left = std::move(expression);
			return true;
		}
		if (auto labeled = predicate->labeledPredicate()) {
			auto variable = labeled->elementVariableReference();
			auto part = labeled->labeledPredicatePart2();
			if (!variable || !part || !part->labelExpression() || !IsRegularIdentifier(variable->getText())) {
				return false;
			}
			vector<GqlIdentifier> labels;
			if (!TransformLabelExpression(*part->labelExpression(), labels) || labels.empty()) {
				auto element = make_shared_ptr<GqlExpression>();
				element->type = GqlExpressionType::VARIABLE_REFERENCE;
				element->variable = TransformIdentifier(*variable);
				element->source = SourceRange(*variable);
				shared_ptr<GqlExpression> test;
				if (!TransformLabelPredicate(*part->labelExpression(), element, test)) {
					return false;
				}
				if (part->isLabeledOrColon()->NOT()) {
					expression->type = GqlExpressionType::UNARY;
					expression->unary_operator = GqlUnaryOperator::NOT;
					expression->left = std::move(test);
					test = std::move(expression);
				}
				result = std::move(test);
				return true;
			}
			expression->type = GqlExpressionType::LABELED;
			expression->negated = part->isLabeledOrColon()->NOT() != nullptr;
			for (idx_t index = 0; index < labels.size(); index++) {
				if (index > 0) {
					expression->property.value += ";";
				}
				expression->property.value += labels[index].value;
			}
			expression->property.source = SourceRange(*part->labelExpression());
			expression->left = make_shared_ptr<GqlExpression>();
			expression->left->type = GqlExpressionType::VARIABLE_REFERENCE;
			expression->left->variable = TransformIdentifier(*variable);
			expression->left->source = SourceRange(*variable);
			result = std::move(expression);
			return true;
		}
		return false;
	}
	return false;
}

bool GqlTransformer::TransformExpressionPrimary(GQLParser::ValueExpressionPrimaryContext &context,
                                                shared_ptr<GqlExpression> &result) {
	if (auto parenthesized = context.parenthesizedValueExpression()) {
		return TransformExpression(*parenthesized->valueExpression(), result);
	}
	auto expression = make_shared_ptr<GqlExpression>();
	expression->source = SourceRange(context);
	if (auto cast = context.castSpecification()) {
		if (!cast->castOperand() || !cast->castTarget() || !cast->castTarget()->valueType()) {
			return false;
		}
		auto target = StringUtil::Upper(cast->castTarget()->valueType()->getText());
		string name;
		if (target == "INTEGER" || target == "INT" || target == "INT64" || target == "BIGINT") {
			name = "__gql_cast_integer";
		} else if (target == "FLOAT" || target == "DOUBLE" || target == "DOUBLEPRECISION") {
			name = "__gql_cast_float";
		} else if (target == "STRING" || target == "VARCHAR") {
			name = "__gql_cast_string";
		} else if (target == "BOOLEAN" || target == "BOOL") {
			name = "__gql_cast_boolean";
		} else {
			return false;
		}
		expression->type = GqlExpressionType::FUNCTION;
		expression->function_name = std::move(name);
		shared_ptr<GqlExpression> operand;
		if (cast->castOperand()->valueExpression()) {
			if (!TransformExpression(*cast->castOperand()->valueExpression(), operand)) {
				return false;
			}
		} else {
			operand = make_shared_ptr<GqlExpression>();
			operand->type = GqlExpressionType::LITERAL;
			operand->literal.type = GqlLiteralType::NULL_VALUE;
		}
		expression->arguments.push_back(std::move(operand));
		result = std::move(expression);
		return true;
	}
	if (auto aggregate = context.aggregateFunction()) {
		return TransformAggregate(*aggregate, result);
	}
	if (auto case_expression = context.caseExpression()) {
		auto specification = case_expression->caseSpecification();
		if (specification && specification->searchedCase()) {
			auto searched = specification->searchedCase();
			auto append_result = [&](GQLParser::ResultContext &result_context) {
				shared_ptr<GqlExpression> child;
				if (result_context.resultExpression()) {
					if (!TransformExpression(*result_context.resultExpression()->valueExpression(), child)) {
						return false;
					}
				} else {
					child = make_shared_ptr<GqlExpression>();
					child->type = GqlExpressionType::LITERAL;
					child->literal.type = GqlLiteralType::NULL_VALUE;
				}
				expression->arguments.push_back(std::move(child));
				return true;
			};
			expression->type = GqlExpressionType::FUNCTION;
			// Arguments are WHEN and THEN pairs, then ELSE when present.
			expression->function_name = "__gql_case";
			for (auto clause : searched->searchedWhenClause()) {
				shared_ptr<GqlExpression> condition;
				if (!TransformSearchCondition(*clause->searchCondition(), condition)) {
					return false;
				}
				expression->arguments.push_back(std::move(condition));
				if (!append_result(*clause->result())) {
					return false;
				}
			}
			if (searched->elseClause() && !append_result(*searched->elseClause()->result())) {
				return false;
			}
			result = std::move(expression);
			return true;
		}
		auto abbreviation = case_expression->caseAbbreviation();
		if (!abbreviation || !abbreviation->COALESCE()) {
			return false;
		}
		expression->type = GqlExpressionType::FUNCTION;
		expression->function_name = "coalesce";
		for (auto argument : abbreviation->valueExpression()) {
			shared_ptr<GqlExpression> child;
			if (!TransformExpression(*argument, child)) {
				return false;
			}
			expression->arguments.push_back(std::move(child));
		}
		result = std::move(expression);
		return true;
	}
	if (auto specification = context.unsignedValueSpecification()) {
		auto literal = specification->unsignedLiteral();
		if (!literal) {
			auto general = specification->generalValueSpecification();
			auto parameter = general ? general->dynamicParameterSpecification() : nullptr;
			if (!parameter) {
				return false;
			}
			auto name = parameter->GENERAL_PARAMETER_REFERENCE()->getText().substr(1);
			if (std::find(parameter_names.begin(), parameter_names.end(), name) == parameter_names.end()) {
				parameter_names.push_back(name);
			}
			expression->type = GqlExpressionType::LITERAL;
			expression->literal.type = GqlLiteralType::PARAMETER;
			expression->literal.value = std::move(name);
			expression->literal.source = SourceRange(*parameter);
			result = std::move(expression);
			return true;
		}
		if (auto general = literal->generalLiteral()) {
			if (auto list = general->listLiteral()) {
				return TransformListConstructor(*list->listValueConstructorByEnumeration(), result);
			}
			if (auto record = general->recordLiteral()) {
				return TransformRecordConstructor(*record->recordConstructor(), result);
			}
		}
		if (!TransformUnsignedLiteral(*literal, expression->literal)) {
			return false;
		}
		expression->type = GqlExpressionType::LITERAL;
		result = std::move(expression);
		return true;
	}
	if (auto element_id = context.element_idFunction()) {
		auto variable = element_id->elementVariableReference();
		if (!variable || !IsRegularIdentifier(variable->getText())) {
			return false;
		}
		expression->type = GqlExpressionType::ELEMENT_ID;
		expression->left = make_shared_ptr<GqlExpression>();
		expression->left->type = GqlExpressionType::VARIABLE_REFERENCE;
		expression->left->variable = TransformIdentifier(*variable);
		expression->left->source = SourceRange(*variable);
		result = std::move(expression);
		return true;
	}
	if (context.propertyName() && context.valueExpressionPrimary()) {
		if (!TransformExpressionPrimary(*context.valueExpressionPrimary(), expression->left)) {
			return false;
		}
		// The rewritten form of [n IN NODES(p) | n.property].
		if (expression->left->type == GqlExpressionType::FUNCTION &&
		    expression->left->function_name == "__gql_elements") {
			auto name = make_shared_ptr<GqlExpression>();
			name->type = GqlExpressionType::LITERAL;
			name->literal.type = GqlLiteralType::STRING;
			name->literal.value = TransformIdentifier(*context.propertyName()).value;
			expression->type = GqlExpressionType::FUNCTION;
			expression->function_name = "__gql_path_values";
			expression->arguments = std::move(expression->left->arguments);
			expression->left = nullptr;
			expression->arguments.push_back(std::move(name));
			result = std::move(expression);
			return true;
		}
		expression->type = GqlExpressionType::PROPERTY_REFERENCE;
		expression->property = TransformIdentifier(*context.propertyName());
		result = std::move(expression);
		return true;
	}
	if (auto variable = context.bindingVariableReference()) {
		if (!IsRegularIdentifier(variable->getText())) {
			return false;
		}
		expression->type = GqlExpressionType::VARIABLE_REFERENCE;
		expression->variable = TransformIdentifier(*variable);
		result = std::move(expression);
		return true;
	}
	return false;
}

bool GqlTransformer::TransformListConstructor(GQLParser::ListValueConstructorByEnumerationContext &context,
                                              shared_ptr<GqlExpression> &result) {
	auto expression = make_shared_ptr<GqlExpression>();
	expression->type = GqlExpressionType::LIST_CONSTRUCTOR;
	expression->source = SourceRange(context);
	if (context.listValueTypeName()) {
		return false;
	}
	if (auto elements = context.listElementList()) {
		for (auto element : elements->listElement()) {
			shared_ptr<GqlExpression> child;
			if (!TransformExpression(*element->valueExpression(), child)) {
				return false;
			}
			expression->arguments.push_back(std::move(child));
		}
	}
	result = std::move(expression);
	return true;
}

bool GqlTransformer::TransformRecordConstructor(GQLParser::RecordConstructorContext &context,
                                                shared_ptr<GqlExpression> &result) {
	auto expression = make_shared_ptr<GqlExpression>();
	expression->type = GqlExpressionType::RECORD_CONSTRUCTOR;
	expression->source = SourceRange(context);
	auto fields = context.fieldsSpecification();
	if (!fields) {
		return false;
	}
	std::unordered_set<string> names;
	if (auto field_list = fields->fieldList()) {
		for (auto field : field_list->field()) {
			if (!field->fieldName() || !IsRegularIdentifier(field->fieldName()->getText())) {
				return false;
			}
			auto name = TransformIdentifier(*field->fieldName());
			if (!names.insert(name.value).second) {
				return false;
			}
			shared_ptr<GqlExpression> child;
			if (!TransformExpression(*field->valueExpression(), child)) {
				return false;
			}
			expression->field_names.push_back(std::move(name));
			expression->arguments.push_back(std::move(child));
		}
	}
	result = std::move(expression);
	return true;
}

bool GqlTransformer::TransformAggregate(GQLParser::AggregateFunctionContext &context,
                                        shared_ptr<GqlExpression> &result) {
	auto expression = make_shared_ptr<GqlExpression>();
	expression->type = GqlExpressionType::FUNCTION;
	expression->aggregate = true;
	expression->source = SourceRange(context);
	if (context.COUNT() && context.ASTERISK()) {
		expression->function_name = "count";
		result = std::move(expression);
		return true;
	}
	auto general = context.generalSetFunction();
	if (!general || !general->generalSetFunctionType() || !general->valueExpression()) {
		return false;
	}
	expression->function_name = StringUtil::Lower(general->generalSetFunctionType()->getText());
	expression->distinct = general->setQuantifier() && general->setQuantifier()->DISTINCT();
	shared_ptr<GqlExpression> argument;
	if (!TransformExpression(*general->valueExpression(), argument)) {
		return false;
	}
	expression->arguments.push_back(std::move(argument));
	result = std::move(expression);
	return true;
}

bool GqlTransformer::TransformNumericExpression(GQLParser::NumericValueExpressionContext &context,
                                                shared_ptr<GqlExpression> &result) {
	if (context.valueExpressionPrimary()) {
		return TransformExpressionPrimary(*context.valueExpressionPrimary(), result);
	}
	if (context.numericValueFunction()) {
		return TransformNumericFunction(*context.numericValueFunction(), result);
	}
	auto children = context.numericValueExpression();
	if (children.size() == 1 && (context.PLUS_SIGN() || context.MINUS_SIGN())) {
		auto expression = make_shared_ptr<GqlExpression>();
		expression->type = GqlExpressionType::UNARY;
		expression->unary_operator = context.MINUS_SIGN() ? GqlUnaryOperator::MINUS : GqlUnaryOperator::PLUS;
		expression->source = SourceRange(context);
		if (!TransformNumericExpression(*children[0], expression->left)) {
			return false;
		}
		result = std::move(expression);
		return true;
	}
	if (children.size() == 2) {
		auto expression = make_shared_ptr<GqlExpression>();
		expression->type = GqlExpressionType::BINARY;
		expression->source = SourceRange(context);
		if (context.ASTERISK()) {
			expression->binary_operator = GqlBinaryOperator::MULTIPLY;
		} else if (context.SOLIDUS()) {
			expression->binary_operator = GqlBinaryOperator::DIVIDE;
		} else if (context.PLUS_SIGN()) {
			expression->binary_operator = GqlBinaryOperator::ADD;
		} else if (context.MINUS_SIGN()) {
			expression->binary_operator = GqlBinaryOperator::SUBTRACT;
		} else {
			return false;
		}
		if (!TransformNumericExpression(*children[0], expression->left) ||
		    !TransformNumericExpression(*children[1], expression->right)) {
			return false;
		}
		result = std::move(expression);
		return true;
	}
	return false;
}

bool GqlTransformer::TransformNumericFunction(GQLParser::NumericValueFunctionContext &context,
                                              shared_ptr<GqlExpression> &result) {
	auto make_function = [&](const string &name, GQLParser::NumericValueExpressionContext &argument) {
		auto expression = make_shared_ptr<GqlExpression>();
		expression->type = GqlExpressionType::FUNCTION;
		expression->function_name = name;
		expression->source = SourceRange(context);
		shared_ptr<GqlExpression> child;
		if (!TransformNumericExpression(argument, child)) {
			return false;
		}
		expression->arguments.push_back(std::move(child));
		result = std::move(expression);
		return true;
	};
	if (auto absolute = context.absoluteValueExpression()) {
		auto expression = make_shared_ptr<GqlExpression>();
		expression->type = GqlExpressionType::FUNCTION;
		expression->function_name = "abs";
		expression->source = SourceRange(context);
		shared_ptr<GqlExpression> child;
		if (!TransformExpression(*absolute->valueExpression(), child)) {
			return false;
		}
		expression->arguments.push_back(std::move(child));
		result = std::move(expression);
		return true;
	}
	if (auto modulus = context.modulusExpression()) {
		auto expression = make_shared_ptr<GqlExpression>();
		expression->type = GqlExpressionType::FUNCTION;
		expression->function_name = "mod";
		expression->source = SourceRange(context);
		shared_ptr<GqlExpression> left;
		shared_ptr<GqlExpression> right;
		if (!TransformNumericExpression(*modulus->numericValueExpressionDividend()->numericValueExpression(), left) ||
		    !TransformNumericExpression(*modulus->numericValueExpressionDivisor()->numericValueExpression(), right)) {
			return false;
		}
		expression->arguments.push_back(std::move(left));
		expression->arguments.push_back(std::move(right));
		result = std::move(expression);
		return true;
	}
	if (auto logarithm = context.naturalLogarithm()) {
		return make_function("ln", *logarithm->numericValueExpression());
	}
	if (auto exponential = context.exponentialFunction()) {
		return make_function("exp", *exponential->numericValueExpression());
	}
	if (auto square_root = context.squareRoot()) {
		return make_function("sqrt", *square_root->numericValueExpression());
	}
	if (auto floor = context.floorFunction()) {
		return make_function("floor", *floor->numericValueExpression());
	}
	if (auto ceiling = context.ceilingFunction()) {
		return make_function("ceil", *ceiling->numericValueExpression());
	}
	if (auto length = context.lengthExpression()) {
		auto expression = make_shared_ptr<GqlExpression>();
		expression->type = GqlExpressionType::FUNCTION;
		expression->source = SourceRange(context);
		GQLParser::ValueExpressionContext *argument = nullptr;
		if (auto character = length->charLengthExpression()) {
			expression->function_name = "char_length";
			if (character->characterStringValueExpression()) {
				argument = character->characterStringValueExpression()->valueExpression();
			}
		} else if (auto bytes = length->byteLengthExpression()) {
			expression->function_name = "octet_length";
			if (bytes->byteStringValueExpression()) {
				argument = bytes->byteStringValueExpression()->valueExpression();
			}
		} else if (auto path = length->pathLengthExpression()) {
			expression->function_name = "path_length";
			if (path->pathValueExpression()) {
				argument = path->pathValueExpression()->valueExpression();
			}
		}
		if (!argument) {
			return false;
		}
		shared_ptr<GqlExpression> child;
		if (!TransformExpression(*argument, child)) {
			return false;
		}
		expression->arguments.push_back(std::move(child));
		result = std::move(expression);
		return true;
	}
	return false;
}

bool GqlTransformer::TransformValueFunction(GQLParser::ValueFunctionContext &context,
                                            shared_ptr<GqlExpression> &result) {
	if (context.numericValueFunction()) {
		return TransformNumericFunction(*context.numericValueFunction(), result);
	}
	if (auto list_function = context.listValueFunction()) {
		auto elements = list_function->elementsFunction();
		if (!elements) {
			return false;
		}
		auto expression = make_shared_ptr<GqlExpression>();
		expression->source = SourceRange(*elements);
		expression->type = GqlExpressionType::FUNCTION;
		expression->function_name = "__gql_elements";
		shared_ptr<GqlExpression> child;
		if (!TransformExpression(*elements->pathValueExpression()->valueExpression(), child)) {
			return false;
		}
		expression->arguments.push_back(std::move(child));
		result = std::move(expression);
		return true;
	}
	auto string_function = context.characterOrByteStringFunction();
	if (!string_function) {
		return false;
	}
	auto expression = make_shared_ptr<GqlExpression>();
	expression->type = GqlExpressionType::FUNCTION;
	expression->source = SourceRange(context);
	if (auto fold = string_function->foldCharacterString()) {
		expression->function_name = fold->UPPER() ? "upper" : "lower";
		shared_ptr<GqlExpression> child;
		if (!TransformExpression(*fold->valueExpression(), child)) {
			return false;
		}
		expression->arguments.push_back(std::move(child));
	} else if (auto substring = string_function->subCharacterOrByteString()) {
		expression->function_name = substring->LEFT() ? "left" : "right";
		shared_ptr<GqlExpression> value;
		shared_ptr<GqlExpression> length;
		if (!TransformExpression(*substring->valueExpression(), value) ||
		    !TransformNumericExpression(*substring->stringLength()->numericValueExpression(), length)) {
			return false;
		}
		expression->arguments.push_back(std::move(value));
		expression->arguments.push_back(std::move(length));
	} else if (auto trim = string_function->trimMultiCharacterCharacterString()) {
		expression->function_name = trim->LTRIM() ? "ltrim" : trim->RTRIM() ? "rtrim" : "trim";
		for (auto argument : trim->valueExpression()) {
			shared_ptr<GqlExpression> child;
			if (!TransformExpression(*argument, child)) {
				return false;
			}
			expression->arguments.push_back(std::move(child));
		}
	} else if (auto trim = string_function->trimSingleCharacterOrByteString()) {
		auto operands = trim->trimOperands();
		if (!operands || !operands->trimCharacterOrByteStringSource()) {
			return false;
		}
		expression->function_name = operands->trimSpecification() && operands->trimSpecification()->LEADING() ? "ltrim"
		                            : operands->trimSpecification() && operands->trimSpecification()->TRAILING()
		                                ? "rtrim"
		                                : "trim";
		shared_ptr<GqlExpression> source;
		if (!TransformExpression(*operands->trimCharacterOrByteStringSource()->valueExpression(), source)) {
			return false;
		}
		expression->arguments.push_back(std::move(source));
		if (operands->trimCharacterOrByteString()) {
			shared_ptr<GqlExpression> characters;
			if (!TransformExpression(*operands->trimCharacterOrByteString()->valueExpression(), characters)) {
				return false;
			}
			expression->arguments.push_back(std::move(characters));
		}
	} else if (auto normalize = string_function->normalizeCharacterString()) {
		if (normalize->normalForm() && !normalize->normalForm()->NFC()) {
			return false;
		}
		expression->function_name = "nfc_normalize";
		shared_ptr<GqlExpression> child;
		if (!TransformExpression(*normalize->valueExpression(), child)) {
			return false;
		}
		expression->arguments.push_back(std::move(child));
	} else {
		return false;
	}
	result = std::move(expression);
	return true;
}

bool GqlTransformer::TransformUnsignedLiteral(GQLParser::UnsignedLiteralContext &context, GqlLiteral &result) {
	result.source = SourceRange(context);
	if (auto numeric = context.unsignedNumericLiteral()) {
		if (auto exact = numeric->exactNumericLiteral()) {
			if (exact->unsignedInteger() && exact->unsignedInteger()->UNSIGNED_DECIMAL_INTEGER()) {
				result.type = GqlLiteralType::INTEGER;
			} else if (exact->UNSIGNED_DECIMAL_IN_COMMON_NOTATION_WITHOUT_SUFFIX()) {
				result.type = GqlLiteralType::DECIMAL;
			} else {
				return false;
			}
		} else if (auto approximate = numeric->approximateNumericLiteral()) {
			if (!approximate->UNSIGNED_DECIMAL_IN_SCIENTIFIC_NOTATION_WITHOUT_SUFFIX()) {
				return false;
			}
			result.type = GqlLiteralType::DOUBLE;
		} else {
			return false;
		}
		result.value = numeric->getText();
		return true;
	}
	auto general = context.generalLiteral();
	if (!general) {
		return false;
	}
	if (general->BOOLEAN_LITERAL()) {
		result.type = GqlLiteralType::BOOLEAN;
		result.value = StringUtil::Lower(general->BOOLEAN_LITERAL()->getText());
		return true;
	}
	if (auto string_literal = general->characterStringLiteral()) {
		result.type = GqlLiteralType::STRING;
		result.value = UnquoteString(string_literal->getText());
		return true;
	}
	if (general->BYTE_STRING_LITERAL()) {
		auto text = general->BYTE_STRING_LITERAL()->getText();
		if (text.size() < 3 || text[1] != '\'' || text.back() != '\'') {
			return false;
		}
		string hexadecimal;
		for (idx_t index = 2; index + 1 < text.size(); index++) {
			if (!std::isspace(static_cast<unsigned char>(text[index]))) {
				hexadecimal.push_back(text[index]);
			}
		}
		if (hexadecimal.size() % 2 != 0) {
			return false;
		}
		result.type = GqlLiteralType::BYTE_STRING;
		result.value = std::move(hexadecimal);
		return true;
	}
	if (general->nullLiteral()) {
		result.type = GqlLiteralType::NULL_VALUE;
		result.value.clear();
		return true;
	}
	return false;
}

bool GqlTransformer::TransformLiteral(GQLParser::ValueExpressionContext &context, GqlLiteral &result) {
	result.source = SourceRange(context);
	if (auto signed_expression = dynamic_cast<GQLParser::SignedExprAltContext *>(&context)) {
		GqlLiteral unsigned_literal;
		if (!TransformLiteral(*signed_expression->valueExpression(), unsigned_literal) ||
		    (unsigned_literal.type != GqlLiteralType::INTEGER && unsigned_literal.type != GqlLiteralType::DECIMAL &&
		     unsigned_literal.type != GqlLiteralType::DOUBLE)) {
			return false;
		}
		result = std::move(unsigned_literal);
		result.source = SourceRange(context);
		result.value = (signed_expression->MINUS_SIGN() ? "-" : "+") + result.value;
		return true;
	}

	auto primary_expression = dynamic_cast<GQLParser::PrimaryExprAltContext *>(&context);
	if (!primary_expression) {
		return false;
	}
	auto specification = primary_expression->valueExpressionPrimary()->unsignedValueSpecification();
	if (!specification || !specification->unsignedLiteral()) {
		return false;
	}
	if (!TransformUnsignedLiteral(*specification->unsignedLiteral(), result)) {
		return false;
	}
	return result.type != GqlLiteralType::NULL_VALUE;
}

bool GqlTransformer::TransformChainedLabels(antlr4::ParserRuleContext &first_label,
                                            vector<GqlIdentifier> &labels) const {
	auto stop = first_label.getStop();
	if (!stop) {
		return false;
	}
	auto offset = NumericCast<idx_t>(stop->getStopIndex() + 1);
	auto skip_trivia = [&]() {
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
					return false;
				}
				offset = end + 2;
				continue;
			}
			break;
		}
		return true;
	};
	if (!skip_trivia()) {
		return false;
	}
	while (offset < query.size() && query[offset] == ':') {
		offset++;
		if (!skip_trivia()) {
			return false;
		}
		auto start = offset;
		if (offset < query.size() && (query[offset] == '`' || query[offset] == '"')) {
			auto quote = query[offset++];
			bool closed = false;
			while (offset < query.size()) {
				if (query[offset] != quote) {
					offset++;
					continue;
				}
				if (offset + 1 < query.size() && query[offset + 1] == quote) {
					offset += 2;
					continue;
				}
				offset++;
				closed = true;
				break;
			}
			if (!closed) {
				return false;
			}
		} else {
			if (offset >= query.size() ||
			    !(std::isalpha(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
				return false;
			}
			offset++;
			while (offset < query.size() &&
			       (std::isalnum(static_cast<unsigned char>(query[offset])) || query[offset] == '_')) {
				offset++;
			}
		}
		auto text = query.substr(start, offset - start);
		if (!IsRegularIdentifier(text)) {
			return false;
		}
		GqlIdentifier label;
		label.delimited = text.front() == '`' || text.front() == '"';
		label.value = StringUtil::Lower(label.delimited ? UnquoteString(text) : text);
		label.source = SourceRange(start, offset);
		labels.push_back(std::move(label));
		if (!skip_trivia()) {
			return false;
		}
	}
	return true;
}

bool GqlTransformer::TransformExists(GQLParser::ExistsPredicateContext &context, shared_ptr<GqlExpression> &result) {
	auto text = [&](antlr4::ParserRuleContext &part) {
		auto begin = part.getStart()->getStartIndex();
		auto end = part.getStop()->getStopIndex();
		return query.substr(begin, end - begin + 1);
	};
	// The body counts its matches for each row of the query; the predicate holds when there are any.
	string body_text;
	if (auto pattern = context.graphPattern()) {
		body_text = "MATCH " + text(*pattern);
	} else if (auto block = context.matchStatementBlock()) {
		body_text = text(*block);
	} else {
		Unsupported(context, "EXISTS with a nested query specification");
		return false;
	}
	auto name = "__gql_exists_" + std::to_string(exists_count++);
	body_text += " RETURN count(*) AS " + name;
	antlr4::ANTLRInputStream input(body_text);
	GQLLexer lexer(&input);
	antlr4::CommonTokenStream tokens(&lexer);
	GQLParser parser(&tokens);
	lexer.removeErrorListeners();
	parser.removeErrorListeners();
	auto tree = parser.gqlProgram();
	if (lexer.getNumberOfSyntaxErrors() > 0 || parser.getNumberOfSyntaxErrors() > 0) {
		Unsupported(context, "EXISTS body");
		return false;
	}
	GqlTransformer body_transformer(body_text);
	body_transformer.exists_count = exists_count;
	auto body = body_transformer.Transform(*tree);
	exists_count = body_transformer.exists_count;
	for (const auto &parameter : body_transformer.ParameterNames()) {
		if (std::find(parameter_names.begin(), parameter_names.end(), parameter) == parameter_names.end()) {
			parameter_names.push_back(parameter);
		}
	}
	if (!body || body->type != GqlStatementType::MATCH) {
		Unsupported(context, body && body->type == GqlStatementType::UNSUPPORTED
		                         ? "EXISTS body: " + body->Cast<GqlUnsupportedStatement>().feature
		                         : "EXISTS body");
		return false;
	}
	pending_exists.push_back(std::move(body));
	auto count = make_shared_ptr<GqlExpression>();
	count->type = GqlExpressionType::VARIABLE_REFERENCE;
	count->variable.value = name;
	count->source = SourceRange(context);
	auto zero = make_shared_ptr<GqlExpression>();
	zero->type = GqlExpressionType::LITERAL;
	zero->literal = {GqlLiteralType::INTEGER, "0"};
	zero->source = count->source;
	result = make_shared_ptr<GqlExpression>();
	result->type = GqlExpressionType::BINARY;
	result->binary_operator = GqlBinaryOperator::GREATER_THAN;
	result->source = count->source;
	result->left = std::move(count);
	result->right = std::move(zero);
	return true;
}

void GqlTransformer::Unsupported(antlr4::ParserRuleContext &context, const string &feature) {
	statement = make_shared_ptr<GqlUnsupportedStatement>(SourceRange(context), feature);
}

bool GqlTransformer::IsRegularIdentifier(const string &value) {
	if (value.empty() || !(std::isalpha(static_cast<unsigned char>(value[0])) || value[0] == '_')) {
		return false;
	}
	for (idx_t index = 1; index < value.size(); index++) {
		auto character = static_cast<unsigned char>(value[index]);
		if (!(std::isalnum(character) || character == '_')) {
			return false;
		}
	}
	return true;
}

string GqlTransformer::UnquoteString(const string &text) {
	if (text.size() < 2) {
		return text;
	}
	auto quote = text.front();
	string result;
	for (idx_t index = 1; index + 1 < text.size(); index++) {
		if (text[index] == quote && index + 2 < text.size() && text[index + 1] == quote) {
			result += quote;
			index++;
		} else {
			result += text[index];
		}
	}
	return result;
}

GqlIdentifier GqlTransformer::TransformIdentifier(antlr4::ParserRuleContext &context) {
	GqlIdentifier result;
	auto text = context.getText();
	result.delimited = !text.empty() && (text[0] == '`' || text[0] == '"');
	result.value = result.delimited ? UnquoteString(text) : StringUtil::Lower(text);
	result.source = SourceRange(context);
	return result;
}

GqlSourceRange GqlTransformer::SourceRange(antlr4::ParserRuleContext &context) {
	GqlSourceRange result;
	auto start = context.getStart();
	auto stop = context.getStop();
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

GqlSourceRange GqlTransformer::SourceRange(idx_t start, idx_t end) const {
	GqlSourceRange result;
	result.start_offset = start;
	result.end_offset = end;
	result.start_line = 1;
	result.start_column = 0;
	for (idx_t index = 0; index < start; index++) {
		if (query[index] == '\n') {
			result.start_line++;
			result.start_column = 0;
		} else {
			result.start_column++;
		}
	}
	result.end_line = result.start_line;
	result.end_column = result.start_column;
	for (idx_t index = start; index < end; index++) {
		if (query[index] == '\n') {
			result.end_line++;
			result.end_column = 0;
		} else {
			result.end_column++;
		}
	}
	return result;
}

} // namespace duckdb
