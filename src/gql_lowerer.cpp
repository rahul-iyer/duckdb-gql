#include "gql_lowerer.hpp"

#include "gql_relational.hpp"
#include "gql_optimizer.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/positional_reference_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include <atomic>
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace duckdb {

struct GqlCompatibilityMatch {
	vector<GqlBoundPattern> patterns;
	vector<shared_ptr<GqlBoundExpression>> predicates;
	idx_t binding_count = 0;
	bool optional = false;
};

static void FlattenMatchStage(const shared_ptr<GqlLogicalOperator> &operation, bool optional, idx_t optional_stage,
                              GqlCompatibilityMatch &result) {
	if (!operation) {
		throw InternalException("GQL APPLY has an empty right match stage");
	}
	if (operation->type == GqlLogicalOperatorType::FILTER) {
		const auto &filter = operation->Cast<GqlLogicalFilter>();
		FlattenMatchStage(filter.child, optional, optional_stage, result);
		result.predicates.push_back(filter.predicate);
		return;
	}
	if (operation->type != GqlLogicalOperatorType::MATCH || operation->child) {
		throw InternalException("GQL APPLY right side must be one MATCH stage");
	}
	const auto &match = operation->Cast<GqlLogicalMatch>();
	for (const auto &source_pattern : match.patterns) {
		auto pattern = source_pattern;
		pattern.optional = optional;
		pattern.optional_stage = optional ? optional_stage : 0;
		result.patterns.push_back(std::move(pattern));
	}
}

static void FlattenMatchPipeline(const shared_ptr<GqlLogicalOperator> &operation, GqlCompatibilityMatch &result) {
	if (!operation) {
		throw InternalException("GQL logical MATCH pipeline is empty");
	}
	switch (operation->type) {
	case GqlLogicalOperatorType::MATCH:
		FlattenMatchStage(operation, false, 0, result);
		return;
	case GqlLogicalOperatorType::FILTER:
		FlattenMatchPipeline(operation->child, result);
		result.predicates.push_back(operation->Cast<GqlLogicalFilter>().predicate);
		return;
	case GqlLogicalOperatorType::INNER_APPLY: {
		const auto &apply = operation->Cast<GqlLogicalInnerApply>();
		FlattenMatchPipeline(apply.child, result);
		FlattenMatchStage(apply.right, false, 0, result);
		return;
	}
	case GqlLogicalOperatorType::LEFT_APPLY: {
		const auto &apply = operation->Cast<GqlLogicalLeftApply>();
		if (apply.child && apply.child->type == GqlLogicalOperatorType::UNIT) {
			result.optional = true;
		} else {
			FlattenMatchPipeline(apply.child, result);
		}
		FlattenMatchStage(apply.right, true, apply.optional_stage, result);
		return;
	}
	case GqlLogicalOperatorType::UNIT:
	case GqlLogicalOperatorType::PROJECT:
	case GqlLogicalOperatorType::CALL:
		throw InternalException("Invalid operator in GQL MATCH compatibility pipeline");
	}
	throw InternalException("Unknown GQL logical operator");
}

static void FindUnboundedPattern(const shared_ptr<GqlLogicalOperator> &operation,
                                 const GqlBoundPatternElement *&recursive_edge,
                                 const GqlBoundPattern *&recursive_pattern) {
	if (!operation) {
		return;
	}
	if (operation->type == GqlLogicalOperatorType::MATCH) {
		const auto &match = operation->Cast<GqlLogicalMatch>();
		for (const auto &pattern : match.patterns) {
			for (const auto &element : pattern.elements) {
				if (!element.unbounded) {
					continue;
				}
				if (recursive_edge) {
					throw NotImplementedException("Multiple unbounded quantified GQL path factors");
				}
				recursive_edge = &element;
				recursive_pattern = &pattern;
			}
		}
		return;
	}
	FindUnboundedPattern(operation->child, recursive_edge, recursive_pattern);
	if (operation->type == GqlLogicalOperatorType::INNER_APPLY) {
		FindUnboundedPattern(operation->Cast<GqlLogicalInnerApply>().right, recursive_edge, recursive_pattern);
	} else if (operation->type == GqlLogicalOperatorType::LEFT_APPLY) {
		FindUnboundedPattern(operation->Cast<GqlLogicalLeftApply>().right, recursive_edge, recursive_pattern);
	}
}

struct GqlSerializedLogicalProgram {
	vector<Value> node_types;
	vector<Value> child_indices;
	vector<Value> right_indices;
	vector<Value> payload_indices;
	vector<Value> match_pattern_counts;
	vector<GqlBoundPattern> patterns;
	vector<Value> predicates;
	idx_t root = DConstants::INVALID_INDEX;
};

static idx_t SerializeLogicalNode(const shared_ptr<GqlLogicalOperator> &operation,
                                  GqlSerializedLogicalProgram &result) {
	if (!operation) {
		throw InternalException("Cannot serialize an empty GQL logical operator");
	}
	auto invalid = NumericLimits<uint64_t>::Maximum();
	uint64_t child_index = invalid;
	uint64_t right_index = invalid;
	uint64_t payload_index = invalid;
	switch (operation->type) {
	case GqlLogicalOperatorType::UNIT:
		if (operation->child) {
			throw InternalException("GQL UNIT cannot have a child");
		}
		break;
	case GqlLogicalOperatorType::MATCH: {
		if (operation->child) {
			throw InternalException("A GQL MATCH stage cannot have a child");
		}
		const auto &match = operation->Cast<GqlLogicalMatch>();
		if (match.patterns.empty()) {
			throw InternalException("A GQL MATCH stage cannot be empty");
		}
		payload_index = result.match_pattern_counts.size();
		result.match_pattern_counts.emplace_back(Value::UBIGINT(match.patterns.size()));
		for (const auto &pattern : match.patterns) {
			if (pattern.optional || pattern.optional_stage > 0) {
				throw InternalException("GQL logical MATCH contains compatibility optional metadata");
			}
			result.patterns.push_back(pattern);
		}
		break;
	}
	case GqlLogicalOperatorType::FILTER: {
		const auto &filter = operation->Cast<GqlLogicalFilter>();
		child_index = SerializeLogicalNode(filter.child, result);
		payload_index = result.predicates.size();
		result.predicates.push_back(GqlSerializeExpression(*filter.predicate));
		break;
	}
	case GqlLogicalOperatorType::INNER_APPLY: {
		const auto &apply = operation->Cast<GqlLogicalInnerApply>();
		child_index = SerializeLogicalNode(apply.child, result);
		right_index = SerializeLogicalNode(apply.right, result);
		break;
	}
	case GqlLogicalOperatorType::LEFT_APPLY: {
		const auto &apply = operation->Cast<GqlLogicalLeftApply>();
		child_index = SerializeLogicalNode(apply.child, result);
		right_index = SerializeLogicalNode(apply.right, result);
		break;
	}
	case GqlLogicalOperatorType::PROJECT:
	case GqlLogicalOperatorType::CALL:
		throw InternalException("Nested GQL projection in MATCH pipeline");
	}
	auto node_index = result.node_types.size();
	result.node_types.emplace_back(Value::UTINYINT(static_cast<uint8_t>(operation->type)));
	result.child_indices.emplace_back(Value::UBIGINT(child_index));
	result.right_indices.emplace_back(Value::UBIGINT(right_index));
	result.payload_indices.emplace_back(Value::UBIGINT(payload_index));
	return node_index;
}

ParserExtensionPlanResult GqlLower(const GqlLogicalPlan &plan) {
	if (!plan.root || plan.root->type != GqlLogicalOperatorType::PROJECT) {
		throw InternalException("GQL logical plan must end in projection");
	}
	if (!plan.root->properties_valid || plan.root->properties.output_bindings.size() != plan.binding_count) {
		throw InternalException("GQL logical plan must be optimized before physical lowering");
	}
	const auto &project = plan.root->Cast<GqlLogicalProject>();
	const GqlBoundPatternElement *recursive_edge = nullptr;
	const GqlBoundPattern *recursive_pattern = nullptr;
	FindUnboundedPattern(project.child, recursive_edge, recursive_pattern);
	vector<Value> projection_programs;
	vector<Value> projection_names;
	for (const auto &projection : project.projections) {
		projection_programs.push_back(GqlSerializeExpression(*projection.expression));
		projection_names.emplace_back(projection.name);
	}

	vector<Value> order_indices;
	vector<Value> order_descending;
	vector<Value> order_nulls;
	for (const auto &order : project.order_by) {
		order_indices.emplace_back(Value::UBIGINT(order.projection_index));
		order_descending.emplace_back(order.descending);
		order_nulls.emplace_back(Value::UTINYINT(order.null_order_specified ? (order.nulls_first ? 1 : 2) : 0));
	}
	// The recursive form enumerates paths, which is not what ANY SHORTEST asks for.
	if (recursive_edge && !recursive_edge->shortest) {
		GqlCompatibilityMatch match;
		match.binding_count = plan.binding_count;
		FlattenMatchPipeline(project.child, match);
		if (match.patterns.size() == 1 && recursive_pattern && recursive_pattern->elements.size() == 3 &&
		    recursive_pattern->elements[1].type == GqlPatternElementType::EDGE &&
		    &recursive_pattern->elements[1] == recursive_edge) {
			vector<Value> filter_programs;
			for (const auto &predicate : match.predicates) {
				filter_programs.push_back(GqlSerializeExpression(*predicate));
			}
			const auto &source = recursive_pattern->elements[0];
			const auto &target = recursive_pattern->elements[2];
			vector<Value> source_labels;
			vector<Value> edge_labels;
			vector<Value> target_labels;
			for (const auto &label : source.labels) {
				source_labels.emplace_back(label);
			}
			for (const auto &label : recursive_edge->labels) {
				edge_labels.emplace_back(label);
			}
			for (const auto &label : target.labels) {
				target_labels.emplace_back(label);
			}

			ParserExtensionPlanResult result;
			result.requires_valid_transaction = true;
			result.return_type = StatementReturnType::QUERY_RESULT;
			result.function = GqlRecursiveMatchFunction();
			result.parameters.emplace_back(Value::UBIGINT(match.binding_count));
			result.parameters.emplace_back(Value::UBIGINT(source.binding_index));
			result.parameters.emplace_back(Value::UBIGINT(recursive_edge->binding_index));
			result.parameters.emplace_back(Value::UBIGINT(target.binding_index));
			result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(source_labels)));
			result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(edge_labels)));
			result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(target_labels)));
			result.parameters.emplace_back(recursive_edge->edge_direction == GqlEdgeDirection::LEFT);
			result.parameters.emplace_back(Value::UBIGINT(recursive_edge->minimum_repetitions));
			result.parameters.emplace_back(Value::LIST(GqlExpressionProgramType(), std::move(projection_programs)));
			result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(projection_names)));
			result.parameters.emplace_back(Value::LIST(GqlExpressionProgramType(), std::move(filter_programs)));
			result.parameters.emplace_back(match.optional);
			result.parameters.emplace_back(project.distinct);
			result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, order_indices));
			result.parameters.emplace_back(Value::LIST(LogicalType::BOOLEAN, order_descending));
			result.parameters.emplace_back(Value::LIST(LogicalType::UTINYINT, order_nulls));
			result.parameters.emplace_back(project.has_limit);
			result.parameters.emplace_back(Value::UBIGINT(project.limit));
			result.parameters.emplace_back(project.has_offset);
			result.parameters.emplace_back(Value::UBIGINT(project.offset));
			return result;
		}
	}
	GqlSerializedLogicalProgram program;
	program.root = SerializeLogicalNode(project.child, program);
	vector<Value> pattern_sizes;
	vector<Value> element_types;
	vector<Value> binding_indices;
	vector<Value> labels;
	vector<Value> reverses;
	vector<Value> quantified;
	vector<Value> shortest;
	vector<Value> unbounded;
	vector<Value> minimum_repetitions;
	vector<Value> maximum_repetitions;
	for (const auto &pattern : program.patterns) {
		pattern_sizes.emplace_back(Value::UBIGINT(pattern.elements.size()));
		for (const auto &element : pattern.elements) {
			element_types.emplace_back(Value::UTINYINT(static_cast<uint8_t>(element.type)));
			binding_indices.emplace_back(Value::UBIGINT(element.binding_index));
			labels.emplace_back(StringUtil::Join(element.labels, ";"));
			reverses.emplace_back(element.edge_direction == GqlEdgeDirection::LEFT);
			quantified.emplace_back(element.quantified);
			shortest.emplace_back(Value::UTINYINT(element.shortest));
			unbounded.emplace_back(element.unbounded);
			minimum_repetitions.emplace_back(Value::UBIGINT(element.minimum_repetitions));
			maximum_repetitions.emplace_back(Value::UBIGINT(element.maximum_repetitions));
		}
	}

	ParserExtensionPlanResult result;
	result.requires_valid_transaction = true;
	result.return_type = StatementReturnType::QUERY_RESULT;
	result.function = GqlRelationalMatchFunction();
	result.parameters.emplace_back(Value::UTINYINT(GQL_LOGICAL_PROGRAM_VERSION));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(pattern_sizes)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UTINYINT, std::move(element_types)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(binding_indices)));
	result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(labels)));
	result.parameters.emplace_back(Value::LIST(LogicalType::BOOLEAN, std::move(reverses)));
	result.parameters.emplace_back(Value::LIST(LogicalType::BOOLEAN, std::move(quantified)));
	result.parameters.emplace_back(Value::LIST(LogicalType::BOOLEAN, std::move(unbounded)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(minimum_repetitions)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(maximum_repetitions)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(program.match_pattern_counts)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UTINYINT, std::move(program.node_types)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(program.child_indices)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(program.right_indices)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(program.payload_indices)));
	result.parameters.emplace_back(Value::UBIGINT(program.root));
	result.parameters.emplace_back(Value::LIST(GqlExpressionProgramType(), std::move(projection_programs)));
	result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(projection_names)));
	result.parameters.emplace_back(Value::LIST(GqlExpressionProgramType(), std::move(program.predicates)));
	result.parameters.emplace_back(project.distinct);
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(order_indices)));
	result.parameters.emplace_back(Value::LIST(LogicalType::BOOLEAN, std::move(order_descending)));
	result.parameters.emplace_back(Value::LIST(LogicalType::UTINYINT, std::move(order_nulls)));
	result.parameters.emplace_back(project.has_limit);
	result.parameters.emplace_back(Value::UBIGINT(project.limit));
	result.parameters.emplace_back(project.has_offset);
	result.parameters.emplace_back(Value::UBIGINT(project.offset));
	result.parameters.emplace_back(Value::LIST(LogicalType::UTINYINT, std::move(shortest)));
	vector<Value> ext_seed_bindings;
	vector<Value> ext_seed_ctes;
	vector<Value> ext_seed_columns;
	vector<Value> ext_seed_props;
	vector<Value> ext_seed_sources;
	for (const auto &seed : plan.external_seeds) {
		if (!seed.cte_name.empty() && !seed.cte_column.empty()) {
			ext_seed_bindings.emplace_back(Value::UBIGINT(seed.binding_index));
			ext_seed_ctes.emplace_back(seed.cte_name);
			ext_seed_columns.emplace_back(seed.cte_column);
			ext_seed_props.emplace_back(seed.property_name);
			// The row limit, then match and projection of each term.
			vector<Value> source;
			source.emplace_back(Value::UBIGINT(seed.source.limit));
			for (const auto &term : seed.source.terms) {
				source.emplace_back(Value::UBIGINT(term.match_id));
				source.emplace_back(Value::UBIGINT(term.projection));
			}
			ext_seed_sources.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(source)));
		}
	}
	result.parameters.emplace_back(Value::LIST(LogicalType::UBIGINT, std::move(ext_seed_bindings)));
	result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(ext_seed_ctes)));
	result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(ext_seed_columns)));
	result.parameters.emplace_back(Value::LIST(LogicalType::VARCHAR, std::move(ext_seed_props)));
	result.parameters.emplace_back(Value::LIST(LogicalType::LIST(LogicalType::UBIGINT), std::move(ext_seed_sources)));
	result.parameters.emplace_back(Value::UBIGINT(plan.match_id));
	return result;
}

static unique_ptr<QueryNode> LowerSelectNode(const GqlLogicalPlan &plan) {
	if (!plan.root || plan.root->type != GqlLogicalOperatorType::PROJECT) {
		throw InternalException("GQL logical plan must end in projection");
	}
	const auto &project = plan.root->Cast<GqlLogicalProject>();
	if (project.child && project.child->type == GqlLogicalOperatorType::CALL) {
		const auto &call = project.child->Cast<GqlLogicalCall>();
		if (!call.child || call.child->type != GqlLogicalOperatorType::PROJECT) {
			throw InternalException("GQL CALL input must end in projection");
		}
		GqlLogicalPlan child_plan;
		child_plan.bindings = plan.bindings;
		child_plan.binding_count = plan.binding_count;
		child_plan.root = call.child;
		auto child_query = LowerSelectNode(child_plan);
		auto child_statement = make_uniq<SelectStatement>();
		child_statement->node = std::move(child_query);
		auto child_expression = make_uniq<SubqueryExpression>();
		child_expression->GetSubqueryTypeMutable() = SubqueryType::SCALAR;
		child_expression->SubqueryMutable() = std::move(child_statement);

		vector<Value> configuration_values;
		vector<Value> configuration_types;
		for (const auto &literal : call.configuration_arguments) {
			configuration_values.emplace_back(literal.value);
			configuration_types.emplace_back(Value::UTINYINT(static_cast<uint8_t>(literal.type)));
		}
		vector<unique_ptr<ParsedExpression>> arguments;
		arguments.push_back(std::move(child_expression));
		arguments.push_back(ConstantExpression::FromValue(Value(call.procedure_name)));
		arguments.push_back(
		    ConstantExpression::FromValue(Value::LIST(LogicalType::VARCHAR, std::move(configuration_values))));
		arguments.push_back(
		    ConstantExpression::FromValue(Value::LIST(LogicalType::UTINYINT, std::move(configuration_types))));
		auto function_ref = make_uniq<TableFunctionRef>();
		function_ref->function = make_uniq<FunctionExpression>("gql_algorithm_call", std::move(arguments));

		auto select = make_uniq<SelectNode>();
		select->from_table = std::move(function_ref);
		for (const auto &projection : project.projections) {
			if (!projection.expression ||
			    projection.expression->expression_type != GqlExpressionType::VARIABLE_REFERENCE ||
			    projection.expression->binding_source != GqlBinding::Source::PROCEDURE ||
			    projection.expression->binding_index >= call.output_names.size()) {
				throw NotImplementedException("GQL procedure RETURN currently supports yielded variables");
			}
			auto expression =
			    make_uniq<ColumnRefExpression>(Identifier(call.output_names[projection.expression->binding_index]));
			expression->SetAlias(Identifier(projection.name));
			select->select_list.push_back(std::move(expression));
		}
		if (project.distinct) {
			select->modifiers.push_back(make_uniq<DistinctModifier>());
		}
		if (!project.order_by.empty()) {
			auto order = make_uniq<OrderModifier>();
			for (const auto &entry : project.order_by) {
				if (entry.projection_index >= project.projections.size()) {
					throw InternalException("Invalid GQL CALL order projection");
				}
				auto expression =
				    make_uniq<ColumnRefExpression>(Identifier(project.projections[entry.projection_index].name));
				order->orders.emplace_back(
				    entry.descending ? OrderType::DESCENDING : OrderType::ASCENDING,
				    entry.null_order_specified
				        ? (entry.nulls_first ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST)
				        : OrderByNullType::ORDER_DEFAULT,
				    std::move(expression));
			}
			select->modifiers.push_back(std::move(order));
		}
		if (project.has_limit || project.has_offset) {
			auto limit = make_uniq<LimitModifier>();
			if (project.has_limit) {
				limit->limit = ConstantExpression::FromValue(Value::UBIGINT(project.limit));
			}
			if (project.has_offset) {
				limit->offset = ConstantExpression::FromValue(Value::UBIGINT(project.offset));
			}
			select->modifiers.push_back(std::move(limit));
		}
		return std::move(select);
	}
	auto lowered = GqlLower(plan);
	vector<unique_ptr<ParsedExpression>> arguments;
	for (auto &parameter : lowered.parameters) {
		arguments.push_back(ConstantExpression::FromValue(std::move(parameter)));
	}

	auto function_ref = make_uniq<TableFunctionRef>();
	function_ref->function = make_uniq<FunctionExpression>(lowered.function.name, std::move(arguments));

	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(function_ref);
	auto visible_count = project.visible_projection_count == DConstants::INVALID_INDEX
	                         ? project.projections.size()
	                         : project.visible_projection_count;
	if (visible_count == project.projections.size()) {
		select->select_list.push_back(make_uniq<StarExpression>());
	} else {
		// By position: default names such as "expression" can repeat.
		for (idx_t index = 0; index < visible_count; index++) {
			auto expression = make_uniq<PositionalReferenceExpression>(index + 1);
			expression->SetAlias(Identifier(project.projections[index].name));
			select->select_list.push_back(std::move(expression));
		}
	}
	return std::move(select);
}

static bool ContainsAggregate(const GqlBoundExpression &expression) {
	if (expression.aggregate || (expression.left && ContainsAggregate(*expression.left)) ||
	    (expression.right && ContainsAggregate(*expression.right))) {
		return true;
	}
	for (const auto &argument : expression.arguments) {
		if (ContainsAggregate(*argument)) {
			return true;
		}
	}
	return false;
}

// Keep aggregate expressions above UNION ALL, projecting their scalar inputs
// from each alternative. Scalar operators stay above the union too, so the
// SQL binder can recognize grouping keys inside expressions containing an
// aggregate (e.g. RETURN x, x * 2 + count(*)).
static shared_ptr<GqlBoundExpression> ExtractAggregateInputs(const shared_ptr<GqlBoundExpression> &expression,
                                                             vector<GqlBoundProjection> &inputs,
                                                             vector<Value> &input_programs) {
	if (expression->expression_type == GqlExpressionType::LITERAL) {
		return expression;
	}
	auto type = expression->expression_type;
	bool graph_input = type == GqlExpressionType::VARIABLE_REFERENCE || type == GqlExpressionType::PROPERTY_REFERENCE ||
	                   type == GqlExpressionType::ELEMENT_ID || type == GqlExpressionType::LABELED ||
	                   expression->result_type.id == GqlTypeId::PATH ||
	                   (type == GqlExpressionType::FUNCTION &&
	                    (expression->function_name == "path_length" || expression->function_name == "__gql_labels" ||
	                     expression->function_name == "__gql_type" || expression->function_name == "__gql_keys" ||
	                     expression->function_name == "__gql_properties"));
	if (graph_input) {
		auto program = GqlSerializeExpression(*expression);
		idx_t index = 0;
		for (; index < input_programs.size(); index++) {
			if (Value::NotDistinctFrom(program, input_programs[index])) {
				break;
			}
		}
		if (index == inputs.size()) {
			inputs.push_back({expression, "__gql_aggregate_input_" + to_string(index), expression->source});
			input_programs.push_back(std::move(program));
		}
		auto reference = make_shared_ptr<GqlBoundExpression>();
		reference->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
		reference->result_type = expression->result_type;
		reference->binding_index = index;
		return reference;
	}
	auto result = make_shared_ptr<GqlBoundExpression>(*expression);
	if (expression->left) {
		result->left = ExtractAggregateInputs(expression->left, inputs, input_programs);
	}
	if (expression->right) {
		result->right = ExtractAggregateInputs(expression->right, inputs, input_programs);
	}
	result->arguments.clear();
	for (const auto &argument : expression->arguments) {
		result->arguments.push_back(ExtractAggregateInputs(argument, inputs, input_programs));
	}
	return result;
}

// Whether the expression's aggregates are all COUNT(*).
static bool CountsRowsOnly(const GqlBoundExpression &expression) {
	if (expression.aggregate &&
	    (expression.function_name != "count" || !expression.arguments.empty() || expression.distinct)) {
		return false;
	}
	for (const auto &child : {expression.left, expression.right}) {
		if (child && !CountsRowsOnly(*child)) {
			return false;
		}
	}
	for (const auto &argument : expression.arguments) {
		if (!CountsRowsOnly(*argument)) {
			return false;
		}
	}
	return true;
}

// COUNT(*) over rows that each stand for a number of matches: the sum of those numbers, which
// the first aggregate input holds, and zero over no rows.
static shared_ptr<GqlBoundExpression> SumMultiplicity(const shared_ptr<GqlBoundExpression> &expression) {
	if (expression->aggregate) {
		auto multiplicity = make_shared_ptr<GqlBoundExpression>();
		multiplicity->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
		multiplicity->result_type = {GqlTypeId::INTEGER, false};
		multiplicity->binding_index = 0;
		auto sum = make_shared_ptr<GqlBoundExpression>();
		sum->expression_type = GqlExpressionType::FUNCTION;
		sum->function_name = "sum";
		sum->aggregate = true;
		sum->result_type = {GqlTypeId::INTEGER, true};
		sum->arguments.push_back(std::move(multiplicity));
		auto zero = make_shared_ptr<GqlBoundExpression>();
		zero->expression_type = GqlExpressionType::LITERAL;
		zero->literal = {GqlLiteralType::INTEGER, "0"};
		zero->result_type = {GqlTypeId::INTEGER, false};
		auto total = make_shared_ptr<GqlBoundExpression>();
		total->expression_type = GqlExpressionType::FUNCTION;
		total->function_name = "coalesce";
		total->result_type = {GqlTypeId::INTEGER, false};
		total->arguments.push_back(std::move(sum));
		total->arguments.push_back(std::move(zero));
		auto result = make_shared_ptr<GqlBoundExpression>();
		result->expression_type = GqlExpressionType::FUNCTION;
		result->function_name = "__gql_cast_integer";
		result->result_type = expression->result_type;
		result->arguments.push_back(std::move(total));
		return result;
	}
	auto result = make_shared_ptr<GqlBoundExpression>(*expression);
	if (expression->left) {
		result->left = SumMultiplicity(expression->left);
	}
	if (expression->right) {
		result->right = SumMultiplicity(expression->right);
	}
	result->arguments.clear();
	for (const auto &argument : expression->arguments) {
		result->arguments.push_back(SumMultiplicity(argument));
	}
	return result;
}

static void AppendResultModifiers(QueryNode &root, bool distinct, const vector<GqlBoundOrderBy> &order_by,
                                  bool has_limit, idx_t limit, bool has_offset, idx_t offset) {
	if (distinct) {
		root.modifiers.push_back(make_uniq<DistinctModifier>());
	}
	if (!order_by.empty()) {
		auto order = make_uniq<OrderModifier>();
		for (const auto &entry : order_by) {
			order->orders.emplace_back(entry.descending ? OrderType::DESCENDING : OrderType::ASCENDING,
			                           entry.null_order_specified ? (entry.nulls_first ? OrderByNullType::NULLS_FIRST
			                                                                           : OrderByNullType::NULLS_LAST)
			                                                      : OrderByNullType::ORDER_DEFAULT,
			                           make_uniq<PositionalReferenceExpression>(entry.projection_index + 1));
		}
		root.modifiers.push_back(std::move(order));
	}
	if (has_limit || has_offset) {
		auto result_limit = make_uniq<LimitModifier>();
		if (has_limit) {
			result_limit->limit = ConstantExpression::FromValue(Value::UBIGINT(limit));
		}
		if (has_offset) {
			result_limit->offset = ConstantExpression::FromValue(Value::UBIGINT(offset));
		}
		root.modifiers.push_back(std::move(result_limit));
	}
}

static string ElementIdentity(GqlTypeId type) {
	return type == GqlTypeId::NODE ? "vertex_id" : "edge_id";
}

//! The fields read of a node or edge column, its identity first, or none if more than those is read.
static vector<string> ElementFields(const GqlBoundExpression &column, const vector<GqlColumnNeeds> &needs) {
	if (column.expression_type != GqlExpressionType::VARIABLE_REFERENCE || column.binding_index >= needs.size() ||
	    (column.result_type.id != GqlTypeId::NODE && column.result_type.id != GqlTypeId::EDGE)) {
		return {};
	}
	const auto &read = needs[column.binding_index];
	if (read.whole) {
		return {};
	}
	const auto identity = ElementIdentity(column.result_type.id);
	vector<string> result(read.fields.begin(), read.fields.end());
	result.erase(std::remove_if(result.begin(), result.end(),
	                            [&](const string &field) { return StringUtil::CIEquals(field, identity); }),
	             result.end());
	std::sort(result.begin(), result.end());
	result.insert(result.begin(), identity);
	return result;
}

//! Unnests each FOR list over the rows of the inner query, then filters, groups, orders,
//! and projects the unnested rows.
static unique_ptr<SQLStatement> LowerForSelect(const GqlForLowering &lowering, unique_ptr<SQLStatement> inner,
                                               const vector<GqlColumnNeeds> &input_needs) {
	auto rows = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(inner));
	string alias = "__gql_for_rows_0";
	if (lowering.previous) {
		auto previous = unique_ptr_cast<SQLStatement, SelectStatement>(lowering.previous->Copy());
		unique_ptr<TableRef> previous_rows;
		unique_ptr<CommonTableExpressionInfo> next_cte;
		if (!lowering.next_cte_name.empty()) {
			// Materialize the incoming NEXT/WITH rows once into a CTE so inner MATCH / OPTIONAL MATCH
			// stages can semijoin/seed directly from it without scanning the full graph.
			auto prev_sub = make_uniq<SubqueryRef>(std::move(previous), Identifier("__gql_next_src"));
			for (const auto &name : lowering.next_input_names) {
				prev_sub->column_name_alias.emplace_back(name);
			}
			auto cte_select = make_uniq<SelectNode>();
			cte_select->select_list.push_back(make_uniq<StarExpression>());
			cte_select->from_table = std::move(prev_sub);
			next_cte = make_uniq<CommonTableExpressionInfo>();
			next_cte->query_node = std::move(cte_select);
			next_cte->materialized = CTEMaterialize::CTE_MATERIALIZE_DEFAULT;

			auto cte_ref = make_uniq<BaseTableRef>();
			cte_ref->SetQualifiedName(QualifiedName(Identifier(lowering.next_cte_name)));
			cte_ref->alias = Identifier("__gql_next_input");
			previous_rows = std::move(cte_ref);
		} else {
			auto sub = make_uniq<SubqueryRef>(std::move(previous), Identifier("__gql_next_input"));
			for (const auto &name : lowering.next_input_names) {
				sub->column_name_alias.emplace_back(name);
			}
			previous_rows = std::move(sub);
		}
		unique_ptr<JoinRef> join;
		if (lowering.optional_next_match) {
			// Single OPTIONAL MATCH after NEXT/WITH: preserve every incoming row via LEFT JOIN.
			join = make_uniq<JoinRef>(JoinRefType::REGULAR);
			join->type = JoinType::LEFT;
			join->left = std::move(previous_rows);
			join->right = make_uniq<SubqueryRef>(std::move(rows), Identifier("__gql_next_matches"));
			unique_ptr<ParsedExpression> condition;
			for (const auto &filter : lowering.optional_join_filters) {
				auto part = GqlLowerProjectedExpression(*filter, lowering.input_names, "");
				condition = condition ? make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
				                                                         std::move(condition), std::move(part))
				                      : std::move(part);
			}
			join->condition = condition ? std::move(condition) : ConstantExpression::FromValue(Value(true));
		} else {
			// Every match pairs with every row of the previous result; predicates on both
			// let DuckDB join them.
			join = make_uniq<JoinRef>(JoinRefType::CROSS);
			join->left = make_uniq<SubqueryRef>(std::move(rows), Identifier("__gql_next_matches"));
			join->right = std::move(previous_rows);
		}
		auto joined = make_uniq<SelectNode>();
		if (next_cte) {
			joined->cte_map.map[Identifier(lowering.next_cte_name)] = std::move(next_cte);
		}
		joined->select_list.push_back(make_uniq<StarExpression>());
		joined->from_table = std::move(join);
		rows = make_uniq<SelectStatement>();
		rows->node = std::move(joined);
	}
	for (idx_t index = 0; index < lowering.items.size(); index++) {
		const auto &item = lowering.items[index];
		auto level = make_uniq<SelectNode>();
		level->select_list.push_back(make_uniq<StarExpression>());
		vector<unique_ptr<ParsedExpression>> unnest_arguments;
		unnest_arguments.push_back(GqlLowerProjectedExpression(*item.list, lowering.input_names, alias));
		auto value = make_uniq<FunctionExpression>("unnest", std::move(unnest_arguments));
		value->SetAlias(Identifier(item.value_name));
		level->select_list.push_back(std::move(value));
		vector<unique_ptr<ParsedExpression>> subscript_arguments;
		subscript_arguments.push_back(GqlLowerProjectedExpression(*item.list, lowering.input_names, alias));
		subscript_arguments.push_back(ConstantExpression::FromValue(Value::INTEGER(1)));
		auto ordinal = make_uniq<FunctionExpression>("generate_subscripts", std::move(subscript_arguments));
		ordinal->SetAlias(Identifier(item.ordinal_name));
		level->select_list.push_back(std::move(ordinal));
		level->from_table = make_uniq<SubqueryRef>(std::move(rows), Identifier(alias));
		rows = make_uniq<SelectStatement>();
		rows->node = std::move(level);
		alias = "__gql_for_rows_" + to_string(index + 1);
	}

	auto result = make_uniq<SelectNode>();
	result->from_table = make_uniq<SubqueryRef>(std::move(rows), Identifier(alias));
	for (const auto &filter : lowering.filters) {
		auto condition = GqlLowerProjectedExpression(*filter, lowering.input_names, alias);
		result->where_clause = result->where_clause ? make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
		                                                                               std::move(result->where_clause),
		                                                                               std::move(condition))
		                                            : std::move(condition);
	}
	bool has_aggregate = false;
	for (const auto &projection : lowering.projections) {
		has_aggregate |= ContainsAggregate(*projection.expression);
	}
	GroupingSet grouping_set;
	for (const auto &projection : lowering.projections) {
		auto expression = GqlLowerProjectedExpression(*projection.expression, lowering.input_names, alias);
		if (has_aggregate && !ContainsAggregate(*projection.expression)) {
			auto add_key = [&](unique_ptr<ParsedExpression> key) {
				grouping_set.insert(ProjectionIndex(result->groups.group_expressions.size()));
				result->groups.group_expressions.push_back(std::move(key));
			};
			auto fields = ElementFields(*projection.expression, input_needs);
			if (fields.empty()) {
				add_key(expression->Copy());
			} else {
				// Grouping by the fields and packing each group is cheaper than hashing packed values.
				vector<unique_ptr<ParsedExpression>> packed;
				for (const auto &field : fields) {
					vector<unique_ptr<ParsedExpression>> arguments;
					arguments.push_back(expression->Copy());
					arguments.push_back(ConstantExpression::FromValue(Value(field)));
					packed.push_back(make_uniq<FunctionExpression>("struct_extract", std::move(arguments)));
					add_key(packed.back()->Copy());
					packed.back()->SetAlias(Identifier(field));
				}
				auto element = make_uniq<CaseExpression>();
				CaseCheck missing;
				auto identity = packed[0]->Copy();
				identity->ClearAlias();
				missing.when_expr =
				    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, std::move(identity));
				missing.then_expr = ConstantExpression::FromValue(Value());
				element->CaseChecksMutable().push_back(std::move(missing));
				element->ElseMutable() = make_uniq<FunctionExpression>("struct_pack", std::move(packed));
				expression = std::move(element);
			}
		}
		expression->SetAlias(Identifier(projection.name));
		result->select_list.push_back(std::move(expression));
	}
	if (!grouping_set.empty()) {
		result->groups.grouping_sets.push_back(std::move(grouping_set));
	}
	unique_ptr<QueryNode> root = std::move(result);
	AppendResultModifiers(*root, lowering.distinct, lowering.order_by, lowering.has_limit, lowering.limit,
	                      lowering.has_offset, lowering.offset);
	if (lowering.visible_projection_count < lowering.projections.size()) {
		// ORDER BY added hidden projections; only the visible ones are returned.
		auto result_statement = make_uniq<SelectStatement>();
		result_statement->node = std::move(root);
		auto source = make_uniq<SubqueryRef>(std::move(result_statement), "__gql_for_result");
		for (idx_t index = 0; index < lowering.projections.size(); index++) {
			source->column_name_alias.emplace_back("__gql_result_" + to_string(index));
		}
		auto visible = make_uniq<SelectNode>();
		for (idx_t index = 0; index < lowering.visible_projection_count; index++) {
			auto column =
			    make_uniq<ColumnRefExpression>(Identifier(source->column_name_alias[index]), Identifier(source->alias));
			column->SetAlias(Identifier(lowering.projections[index].name));
			visible->select_list.push_back(std::move(column));
		}
		visible->from_table = std::move(source);
		root = std::move(visible);
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(root);
	return std::move(statement);
}

//! The one column a scalar expression over a query's columns reads, or an invalid index. A function of
//! one column has no more distinct values than the column.
static idx_t SingleColumn(const GqlBoundExpression &expression) {
	idx_t result = expression.expression_type == GqlExpressionType::VARIABLE_REFERENCE ? expression.binding_index
	                                                                                   : DConstants::INVALID_INDEX;
	vector<shared_ptr<GqlBoundExpression>> children {expression.left, expression.right};
	children.insert(children.end(), expression.arguments.begin(), expression.arguments.end());
	for (const auto &child : children) {
		if (!child || child->expression_type == GqlExpressionType::LITERAL) {
			continue;
		}
		auto column = SingleColumn(*child);
		if (column == DConstants::INVALID_INDEX || (result != DConstants::INVALID_INDEX && result != column)) {
			return DConstants::INVALID_INDEX;
		}
		result = column;
	}
	return result;
}

static GqlColumnSource LimitedSource(GqlColumnSource source, bool has_limit, idx_t limit) {
	if (has_limit) {
		source.limit = MinValue<idx_t>(source.limit, limit);
	}
	return source;
}

//! Adds what an expression over a query's columns reads of each.
static void AddNeeds(const GqlBoundExpression &expression, vector<GqlColumnNeeds> &needs) {
	if (expression.expression_type == GqlExpressionType::VARIABLE_REFERENCE) {
		if (expression.binding_index < needs.size()) {
			needs[expression.binding_index].whole = true;
		}
		return;
	}
	if (expression.expression_type == GqlExpressionType::FUNCTION && expression.function_name == "struct_extract" &&
	    expression.arguments.size() == 2 &&
	    expression.arguments[0]->expression_type == GqlExpressionType::VARIABLE_REFERENCE &&
	    expression.arguments[1]->expression_type == GqlExpressionType::LITERAL) {
		const auto column = expression.arguments[0]->binding_index;
		if (column < needs.size()) {
			needs[column].fields.insert(expression.arguments[1]->literal.value);
		}
		return;
	}
	for (const auto &child : {expression.left, expression.right}) {
		if (child) {
			AddNeeds(*child, needs);
		}
	}
	for (const auto &argument : expression.arguments) {
		AddNeeds(*argument, needs);
	}
}

//! What the lowering reads of each of its inputs, given what is read of its results.
static vector<GqlColumnNeeds> InputNeeds(const GqlForLowering &lowering, const vector<GqlColumnNeeds> *needs) {
	vector<GqlColumnNeeds> result(lowering.input_names.size());
	for (const auto &item : lowering.items) {
		AddNeeds(*item.list, result);
	}
	for (const auto &filters : {&lowering.filters, &lowering.optional_join_filters}) {
		for (const auto &filter : *filters) {
			AddNeeds(*filter, result);
		}
	}
	for (idx_t index = 0; index < lowering.projections.size(); index++) {
		const auto &expression = *lowering.projections[index].expression;
		if (needs && index < needs->size() && expression.expression_type == GqlExpressionType::VARIABLE_REFERENCE &&
		    expression.binding_index < result.size()) {
			// The column passes through, so its reader's needs are the ones that count.
			auto &input = result[expression.binding_index];
			input.whole |= (*needs)[index].whole;
			input.fields.insert((*needs)[index].fields.begin(), (*needs)[index].fields.end());
			continue;
		}
		AddNeeds(expression, result);
	}
	return result;
}

//! The node or edge value of a variable with only its identity and the given properties, or null when
//! the needs include more. Rows group, deduplicate, and order by it as they do by the whole value, since
//! the identity comes first and determines the rest.
static shared_ptr<GqlBoundExpression> NarrowElement(const GqlBoundExpression &element, const GqlColumnNeeds &needs) {
	if (element.expression_type != GqlExpressionType::VARIABLE_REFERENCE ||
	    element.binding_source != GqlBinding::Source::GRAPH ||
	    (element.result_type.id != GqlTypeId::NODE && element.result_type.id != GqlTypeId::EDGE) || needs.whole) {
		return nullptr;
	}
	const auto identity = ElementIdentity(element.result_type.id);
	auto result = make_shared_ptr<GqlBoundExpression>();
	result->expression_type = GqlExpressionType::FUNCTION;
	result->function_name = "__gql_element";
	result->result_type = {GqlTypeId::ELEMENT_ID, true};
	result->source = element.source;
	auto add_field = [&](const string &name, GqlExpressionType type, GqlTypeId type_id) {
		auto label = make_shared_ptr<GqlBoundExpression>();
		label->literal = {GqlLiteralType::STRING, name};
		label->result_type = {GqlTypeId::STRING, false};
		auto value = make_shared_ptr<GqlBoundExpression>();
		value->expression_type = type;
		value->binding_index = element.binding_index;
		value->result_type = {type_id, true};
		value->left = make_shared_ptr<GqlBoundExpression>(element);
		if (type == GqlExpressionType::PROPERTY_REFERENCE) {
			value->property = name;
		}
		result->arguments.push_back(std::move(label));
		result->arguments.push_back(std::move(value));
	};
	add_field(identity, GqlExpressionType::ELEMENT_ID, GqlTypeId::ELEMENT_ID);
	vector<string> fields(needs.fields.begin(), needs.fields.end());
	std::sort(fields.begin(), fields.end());
	for (const auto &field : fields) {
		if (StringUtil::CIEquals(field, identity)) {
			continue;
		}
		if (StringUtil::StartsWith(StringUtil::Lower(field), "__gql_") || result->arguments.size() > 200) {
			return nullptr;
		}
		add_field(field, GqlExpressionType::PROPERTY_REFERENCE, GqlTypeId::PROPERTY_VALUE);
	}
	return result;
}

static void NarrowElements(GqlLogicalPlan &plan, const vector<GqlColumnNeeds> &needs) {
	if (!plan.root || plan.root->type != GqlLogicalOperatorType::PROJECT) {
		return;
	}
	auto project = make_shared_ptr<GqlLogicalProject>(plan.root->Cast<GqlLogicalProject>());
	if (project->child && project->child->type == GqlLogicalOperatorType::CALL) {
		return;
	}
	for (idx_t index = 0; index < MinValue<idx_t>(needs.size(), project->projections.size()); index++) {
		if (auto narrow = NarrowElement(*project->projections[index].expression, needs[index])) {
			project->projections[index].expression = std::move(narrow);
		}
	}
	plan.root = std::move(project);
}

unique_ptr<SQLStatement> GqlLowerSelect(vector<GqlLogicalPlan> plans, vector<GqlColumnSource> *sources,
                                        const vector<GqlColumnNeeds> *needs) {
	if (plans.empty()) {
		throw InternalException("GQL MATCH produced no native alternatives");
	}
	static atomic<uint64_t> next_match_id(1);
	for (auto &plan : plans) {
		if (plan.match_id == 0) {
			plan.match_id = next_match_id.fetch_add(1, std::memory_order_relaxed);
		}
	}
	if (plans[0].for_lowering) {
		auto lowering = make_shared_ptr<GqlForLowering>(*plans[0].for_lowering);
		const auto input_needs = InputNeeds(*lowering, needs);
		if (lowering->previous_plans) {
			const auto first =
			    lowering->input_names.size() - lowering->next_input_names.size() - 2 * lowering->items.size();
			const vector<GqlColumnNeeds> previous_needs(
			    input_needs.begin() + NumericCast<int64_t>(first),
			    input_needs.begin() + NumericCast<int64_t>(first + lowering->next_input_names.size()));
			lowering->next_sources.clear();
			lowering->previous = GqlLowerSelect(*lowering->previous_plans, &lowering->next_sources, &previous_needs);
			lowering->previous_plans.reset();
		}
		for (auto &plan : plans) {
			if (!plan.for_lowering || plan.for_lowering->input_names != lowering->input_names) {
				throw InternalException("GQL alternatives have inconsistent FOR inputs");
			}
			plan.for_lowering.reset();
		}
		vector<GqlColumnSource> inner_sources;
		auto trace_sources = [&]() {
			if (!sources) {
				return;
			}
			// input_names holds the per-match inputs, the previous result's columns, and two names per item.
			const auto inputs =
			    lowering->input_names.size() - lowering->next_input_names.size() - 2 * lowering->items.size();
			for (idx_t index = 0; index < lowering->visible_projection_count; index++) {
				const auto &expression = *lowering->projections[index].expression;
				GqlColumnSource source;
				auto column = ContainsAggregate(expression) ? DConstants::INVALID_INDEX : SingleColumn(expression);
				if (column != DConstants::INVALID_INDEX) {
					if (column < inputs) {
						source = column < inner_sources.size() ? inner_sources[column] : source;
					} else if (column - inputs < lowering->next_sources.size()) {
						source = lowering->next_sources[column - inputs];
					}
				}
				sources->push_back(LimitedSource(std::move(source), lowering->has_limit, lowering->limit));
			}
		};
		if (lowering->matchless) {
			trace_sources();
			auto row = make_uniq<SelectNode>();
			auto marker = ConstantExpression::FromValue(Value::INTEGER(1));
			marker->SetAlias(Identifier("__gql_for_row"));
			row->select_list.push_back(std::move(marker));
			row->from_table = make_uniq<EmptyTableRef>();
			auto statement = make_uniq<SelectStatement>();
			statement->node = std::move(row);
			return LowerForSelect(*lowering, std::move(statement), input_needs);
		}
		if (lowering->previous && !lowering->matchless) {
			bool any_external_seeds = false;
			for (const auto &plan : plans) {
				if (!plan.external_seeds.empty()) {
					any_external_seeds = true;
					break;
				}
			}
			if (any_external_seeds) {
				static atomic<uint64_t> next_cte_counter(0);
				string cte_name =
				    "__gql_next_cte_" + to_string(next_cte_counter.fetch_add(1, std::memory_order_relaxed));
				lowering->next_cte_name = cte_name;
				for (auto &plan : plans) {
					for (auto &seed : plan.external_seeds) {
						if (seed.next_column_index < lowering->next_input_names.size()) {
							seed.cte_name = cte_name;
							seed.cte_column = lowering->next_input_names[seed.next_column_index];
							if (seed.next_column_index < lowering->next_sources.size()) {
								seed.source = lowering->next_sources[seed.next_column_index];
							}
						}
					}
				}
			}
		}
		auto rows = GqlLowerSelect(std::move(plans), &inner_sources, &input_needs);
		trace_sources();
		return LowerForSelect(*lowering, std::move(rows), input_needs);
	}
	for (auto &plan : plans) {
		if (needs) {
			NarrowElements(plan, *needs);
		}
	}
	auto statement = make_uniq<SelectStatement>();
	if (plans.size() == 1) {
		const auto &project = plans[0].root->Cast<GqlLogicalProject>();
		for (idx_t index = 0;
		     sources && index < MinValue<idx_t>(project.visible_projection_count, project.projections.size());
		     index++) {
			GqlColumnSource source;
			source.terms.push_back({plans[0].match_id, index});
			sources->push_back(LimitedSource(std::move(source), project.has_limit, project.limit));
		}
		statement->node = LowerSelectNode(plans[0]);
		return std::move(statement);
	}

	const auto &first_project = plans[0].root->Cast<GqlLogicalProject>();
	auto original_projections = first_project.projections;
	auto visible_count = first_project.visible_projection_count == DConstants::INVALID_INDEX
	                         ? original_projections.size()
	                         : first_project.visible_projection_count;
	bool has_aggregate = false;
	for (const auto &projection : original_projections) {
		has_aggregate |= ContainsAggregate(*projection.expression);
	}
	vector<shared_ptr<GqlBoundExpression>> aggregate_expressions;
	vector<string> input_names;
	auto distinct = first_project.distinct;
	auto order_by = first_project.order_by;
	auto has_limit = first_project.has_limit;
	auto limit = first_project.limit;
	auto has_offset = first_project.has_offset;
	auto offset = first_project.offset;
	for (auto &plan : plans) {
		if (!plan.root || plan.root->type != GqlLogicalOperatorType::PROJECT) {
			throw InternalException("GQL alternative must end in projection");
		}
		auto &project = plan.root->Cast<GqlLogicalProject>();
		if (project.distinct != distinct || project.order_by.size() != order_by.size() ||
		    project.has_limit != has_limit || project.limit != limit || project.has_offset != has_offset ||
		    project.offset != offset) {
			throw InternalException("GQL alternatives have inconsistent result modifiers");
		}
		for (idx_t index = 0; index < order_by.size(); index++) {
			const auto &expected = order_by[index];
			const auto &actual = project.order_by[index];
			if (actual.projection_index != expected.projection_index || actual.descending != expected.descending ||
			    actual.null_order_specified != expected.null_order_specified ||
			    actual.nulls_first != expected.nulls_first) {
				throw InternalException("GQL alternatives have inconsistent ordering");
			}
		}
		project.distinct = false;
		project.order_by.clear();
		project.has_limit = false;
		project.limit = 0;
		project.has_offset = false;
		project.offset = 0;
		// ORDER BY may read hidden projections above the union, so every alternative returns them.
		project.visible_projection_count = project.projections.size();
		if (has_aggregate) {
			vector<GqlBoundProjection> inputs;
			vector<Value> input_programs;
			vector<shared_ptr<GqlBoundExpression>> expressions;
			for (const auto &projection : project.projections) {
				expressions.push_back(ExtractAggregateInputs(projection.expression, inputs, input_programs));
			}
			// COUNT(*) still needs one row per match, including when every
			// alternative is empty. It must not count one aggregate row per arm.
			if (inputs.empty()) {
				// When nothing but COUNT(*) reads the rows, each may stand for several matches: the
				// column says how many, and an alternative may then return fewer rows than matches.
				const bool counts_rows = std::all_of(
				    expressions.begin(), expressions.end(),
				    [](const shared_ptr<GqlBoundExpression> &expression) { return CountsRowsOnly(*expression); });
				auto present = make_shared_ptr<GqlBoundExpression>();
				present->expression_type = GqlExpressionType::LITERAL;
				present->literal = {GqlLiteralType::INTEGER, "1"};
				present->result_type = {GqlTypeId::INTEGER, false};
				inputs.push_back(
				    {std::move(present), counts_rows ? GQL_MULTIPLICITY_COLUMN : "__gql_aggregate_present", {}});
				if (counts_rows) {
					for (auto &expression : expressions) {
						expression = SumMultiplicity(expression);
					}
				}
			}
			if (aggregate_expressions.empty()) {
				aggregate_expressions = std::move(expressions);
				for (const auto &input : inputs) {
					input_names.push_back(input.name);
				}
			} else {
				if (inputs.size() != input_names.size() || expressions.size() != aggregate_expressions.size()) {
					throw InternalException("GQL alternatives have inconsistent aggregate inputs");
				}
				for (idx_t index = 0; index < expressions.size(); index++) {
					if (!Value::NotDistinctFrom(GqlSerializeExpression(*expressions[index]),
					                            GqlSerializeExpression(*aggregate_expressions[index]))) {
						throw InternalException("GQL alternatives have inconsistent aggregate expressions");
					}
				}
			}
			project.projections = std::move(inputs);
			project.visible_projection_count = project.projections.size();
			GqlOptimize(plan);
		}
	}

	for (idx_t index = 0; sources && index < visible_count; index++) {
		auto column = index;
		if (has_aggregate) {
			const auto &expression = *aggregate_expressions[index];
			column = ContainsAggregate(expression) ? DConstants::INVALID_INDEX : SingleColumn(expression);
		}
		GqlColumnSource source;
		for (idx_t plan = 0; column != DConstants::INVALID_INDEX && plan < plans.size(); plan++) {
			source.terms.push_back({plans[plan].match_id, column});
		}
		sources->push_back(LimitedSource(std::move(source), has_limit, limit));
	}

	auto set_operation = make_uniq<SetOperationNode>();
	set_operation->setop_type = SetOperationType::UNION;
	set_operation->setop_all = true;
	for (const auto &plan : plans) {
		set_operation->children.push_back(LowerSelectNode(plan));
	}
	unique_ptr<QueryNode> root = std::move(set_operation);
	if (has_aggregate) {
		auto aggregate = make_uniq<SelectNode>();
		auto rows_statement = make_uniq<SelectStatement>();
		rows_statement->node = std::move(root);
		aggregate->from_table = make_uniq<SubqueryRef>(std::move(rows_statement), "__gql_aggregate_rows");
		GroupingSet grouping_set;
		for (idx_t index = 0; index < aggregate_expressions.size(); index++) {
			auto expression =
			    GqlLowerProjectedExpression(*aggregate_expressions[index], input_names, "__gql_aggregate_rows");
			if (!ContainsAggregate(*original_projections[index].expression)) {
				grouping_set.insert(ProjectionIndex(aggregate->groups.group_expressions.size()));
				aggregate->groups.group_expressions.push_back(expression->Copy());
			}
			expression->SetAlias(Identifier(original_projections[index].name));
			aggregate->select_list.push_back(std::move(expression));
		}
		if (!grouping_set.empty()) {
			aggregate->groups.grouping_sets.push_back(std::move(grouping_set));
		}
		root = std::move(aggregate);
	}
	if (distinct) {
		root->modifiers.push_back(make_uniq<DistinctModifier>());
	}
	if (!order_by.empty()) {
		auto order = make_uniq<OrderModifier>();
		for (const auto &entry : order_by) {
			order->orders.emplace_back(entry.descending ? OrderType::DESCENDING : OrderType::ASCENDING,
			                           entry.null_order_specified ? (entry.nulls_first ? OrderByNullType::NULLS_FIRST
			                                                                           : OrderByNullType::NULLS_LAST)
			                                                      : OrderByNullType::ORDER_DEFAULT,
			                           make_uniq<PositionalReferenceExpression>(entry.projection_index + 1));
		}
		root->modifiers.push_back(std::move(order));
	}
	if (has_limit || has_offset) {
		auto result_limit = make_uniq<LimitModifier>();
		if (has_limit) {
			result_limit->limit = ConstantExpression::FromValue(Value::UBIGINT(limit));
		}
		if (has_offset) {
			result_limit->offset = ConstantExpression::FromValue(Value::UBIGINT(offset));
		}
		root->modifiers.push_back(std::move(result_limit));
	}
	if (visible_count < original_projections.size()) {
		auto result_statement = make_uniq<SelectStatement>();
		result_statement->node = std::move(root);
		auto source = make_uniq<SubqueryRef>(std::move(result_statement), "__gql_aggregate_result");
		for (idx_t index = 0; index < original_projections.size(); index++) {
			source->column_name_alias.emplace_back("__gql_result_" + to_string(index));
		}
		auto visible = make_uniq<SelectNode>();
		for (idx_t index = 0; index < visible_count; index++) {
			auto column =
			    make_uniq<ColumnRefExpression>(Identifier(source->column_name_alias[index]), Identifier(source->alias));
			column->SetAlias(Identifier(original_projections[index].name));
			visible->select_list.push_back(std::move(column));
		}
		visible->from_table = std::move(source);
		root = std::move(visible);
	}
	statement->node = std::move(root);
	return std::move(statement);
}

} // namespace duckdb
