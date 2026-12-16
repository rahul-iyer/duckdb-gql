#include "gql_mutation.hpp"

#include "gql_catalog.hpp"
#include "gql_lowerer.hpp"
#include "gql_sql_utils.hpp"
#include "gql_storage.hpp"

#include "duckdb/common/enums/join_type.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include <algorithm>
#include <atomic>

namespace duckdb {

static unique_ptr<ParsedExpression> Column(const string &table, const string &column) {
	return make_uniq<ColumnRefExpression>(Identifier(column), Identifier(table));
}

static unique_ptr<ParsedExpression> Constant(Value value) {
	return ConstantExpression::FromValue(std::move(value));
}

static unique_ptr<ParsedExpression> Equal(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	return make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, std::move(left), std::move(right));
}

static unique_ptr<ParsedExpression> NotDistinct(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	return make_uniq<ComparisonExpression>(ExpressionType::COMPARE_NOT_DISTINCT_FROM, std::move(left),
	                                       std::move(right));
}

static unique_ptr<ParsedExpression> And(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(left), std::move(right));
}

static unique_ptr<ParsedExpression> Or(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(left), std::move(right));
}

static unique_ptr<ParsedExpression> Function(const string &name, vector<unique_ptr<ParsedExpression>> arguments) {
	return make_uniq<FunctionExpression>(Identifier(name), std::move(arguments));
}

static unique_ptr<ParsedExpression> Subtract(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(std::move(left));
	arguments.push_back(std::move(right));
	auto result = make_uniq<FunctionExpression>("-", std::move(arguments));
	result->IsOperatorMutable() = true;
	return std::move(result);
}

static void AppendStructField(vector<unique_ptr<ParsedExpression>> &fields, unique_ptr<ParsedExpression> expression,
                              const string &name) {
	expression->SetAlias(Identifier(name));
	fields.push_back(std::move(expression));
}

static Value LabelListValue(const vector<string> &labels) {
	vector<Value> values;
	values.reserve(labels.size());
	for (const auto &label : labels) {
		values.emplace_back(label);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(values));
}

static unique_ptr<ParsedExpression> HasLabel(unique_ptr<ParsedExpression> labels, const string &label, bool is_list) {
	if (is_list) {
		vector<unique_ptr<ParsedExpression>> contains_arguments;
		contains_arguments.push_back(std::move(labels));
		contains_arguments.push_back(Constant(Value(label)));
		return Function("list_contains", std::move(contains_arguments));
	}
	return make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, std::move(labels), Constant(Value(label)));
}

static unique_ptr<ParsedExpression> AppendLabel(unique_ptr<ParsedExpression> labels, const string &label,
                                                bool is_list) {
	auto result = make_uniq<CaseExpression>();

	CaseCheck missing;
	missing.when_expr = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, labels->Copy());
	missing.then_expr = Constant(is_list ? LabelListValue({label}) : Value(label));
	result->CaseChecksMutable().push_back(std::move(missing));

	CaseCheck present;
	present.when_expr = HasLabel(labels->Copy(), label, is_list);
	present.then_expr = labels->Copy();
	result->CaseChecksMutable().push_back(std::move(present));

	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(std::move(labels));
	arguments.push_back(Constant(Value(label)));
	if (is_list) {
		result->ElseMutable() = Function("list_append", std::move(arguments));
	} else {
		arguments.insert(arguments.begin() + 1, Constant(Value(";")));
		result->ElseMutable() = Function("concat", std::move(arguments));
	}
	return std::move(result);
}

static unique_ptr<ParsedExpression> EraseLabel(unique_ptr<ParsedExpression> labels, const string &label, bool is_list) {
	if (is_list) {
		auto item = make_uniq<ColumnRefExpression>(Identifier("gql_label_item"));
		auto predicate =
		    make_uniq<ComparisonExpression>(ExpressionType::COMPARE_NOTEQUAL, std::move(item), Constant(Value(label)));
		vector<unique_ptr<ParsedExpression>> arguments;
		arguments.push_back(std::move(labels));
		arguments.push_back(make_uniq<LambdaExpression>(vector<string> {"gql_label_item"}, std::move(predicate)));
		return Function("list_filter", std::move(arguments));
	}
	vector<unique_ptr<ParsedExpression>> padded_arguments;
	padded_arguments.push_back(Constant(Value(";")));
	padded_arguments.push_back(std::move(labels));
	padded_arguments.push_back(Constant(Value(";")));

	vector<unique_ptr<ParsedExpression>> needle_arguments;
	needle_arguments.push_back(Constant(Value(";")));
	needle_arguments.push_back(Constant(Value(label)));
	needle_arguments.push_back(Constant(Value(";")));

	vector<unique_ptr<ParsedExpression>> replace_arguments;
	replace_arguments.push_back(Function("concat", std::move(padded_arguments)));
	replace_arguments.push_back(Function("concat", std::move(needle_arguments)));
	replace_arguments.push_back(Constant(Value(";")));

	vector<unique_ptr<ParsedExpression>> trim_arguments;
	trim_arguments.push_back(Function("replace", std::move(replace_arguments)));
	trim_arguments.push_back(Constant(Value(";")));
	return Function("trim", std::move(trim_arguments));
}

static string TargetColumn(idx_t mutation_index) {
	return "gql_target_id_" + to_string(mutation_index);
}

static string ValueColumn(idx_t mutation_index) {
	return "gql_mutation_value_" + to_string(mutation_index);
}

static const char *ElementKind(const GqlBoundMutation &mutation) {
	return mutation.binding_type.id == GqlTypeId::EDGE ? "EDGE" : "VERTEX";
}

static const char *KeyColumn(const GqlBoundMutation &mutation) {
	return mutation.binding_type.id == GqlTypeId::EDGE ? "__gql_edge_id" : "__gql_id";
}

static const char *LabelColumn(const GqlBoundMutation &mutation) {
	return mutation.binding_type.id == GqlTypeId::EDGE ? "__gql_type" : "__gql_label";
}

static unique_ptr<TableRef> FunctionTable(const string &name, vector<Value> values, const string &alias) {
	vector<unique_ptr<ParsedExpression>> arguments;
	for (auto &value : values) {
		arguments.push_back(Constant(std::move(value)));
	}
	auto result = make_uniq<TableFunctionRef>();
	result->function = make_uniq<FunctionExpression>(Identifier(name), std::move(arguments));
	result->alias = Identifier(alias);
	return std::move(result);
}

static unique_ptr<TableRef> MutationTarget(const GqlBoundMutation &mutation, const string &purpose,
                                           const string &alias) {
	return FunctionTable("gql_mutation_target", {Value(ElementKind(mutation)), Value(purpose), Value(mutation.name)},
	                     alias);
}

static unique_ptr<TableRef> MutationEdgeTable(const string &alias) {
	return FunctionTable("gql_mutation_target", {Value("EDGE"), Value("DELETE"), Value("")}, alias);
}

static unique_ptr<TableRef> MutationGraph(const string &alias) {
	return FunctionTable("gql_mutation_graph", {}, alias);
}

static unique_ptr<TableRef> Snapshot(const string &snapshot_name, const string &alias) {
	auto result = make_uniq<BaseTableRef>();
	result->SetTable(Identifier(snapshot_name));
	result->alias = Identifier(alias);
	return std::move(result);
}

static unique_ptr<SQLStatement> ControlStatement(const string &command_id, bool begin) {
	auto function = FunctionTable("gql_mutation_control", {Value(command_id), Value(begin)}, "gql_control");
	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(function);
	select->select_list.push_back(make_uniq<StarExpression>());
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return std::move(statement);
}

static string ControlSnapshotName(const string &command_id) {
	return "_" + command_id + "_control";
}

static unique_ptr<SQLStatement> QuietBeginControlStatement(const string &command_id) {
	auto create = make_uniq<CreateStatement>();
	auto info = make_uniq<CreateTableInfo>(
	    QualifiedName(TEMP_CATALOG, DEFAULT_SCHEMA, Identifier(ControlSnapshotName(command_id))));
	info->temporary = true;
	auto select = make_uniq<SelectNode>();
	select->from_table = FunctionTable("gql_mutation_control", {Value(command_id), Value(true)}, "gql_control");
	select->select_list.push_back(make_uniq<StarExpression>());
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	info->query = std::move(statement);
	create->info = std::move(info);
	return std::move(create);
}

static unique_ptr<SQLStatement> ResultStatement() {
	auto select = make_uniq<SelectNode>();
	select->from_table = make_uniq<EmptyTableRef>();
	auto success = Constant(Value(true));
	success->SetAlias(Identifier("success"));
	select->select_list.push_back(std::move(success));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return std::move(statement);
}

static unique_ptr<SQLStatement> InsertResultStatement(const string &command_id, idx_t vertex_count, idx_t edge_count,
                                                      const vector<GqlInsertResultProjection> &projections) {
	vector<Value> element_types;
	vector<Value> element_indices;
	vector<Value> return_names;
	element_types.reserve(projections.size());
	element_indices.reserve(projections.size());
	return_names.reserve(projections.size());
	for (const auto &projection : projections) {
		element_types.emplace_back(projection.element_type == GqlPatternElementType::VERTEX ? "VERTEX" : "EDGE");
		element_indices.emplace_back(Value::UBIGINT(projection.element_index));
		return_names.emplace_back(projection.name);
	}
	auto select = make_uniq<SelectNode>();
	select->from_table = FunctionTable("gql_insert_result",
	                                   {Value(command_id), Value::UBIGINT(vertex_count), Value::UBIGINT(edge_count),
	                                    Value::LIST(LogicalType::VARCHAR, std::move(element_types)),
	                                    Value::LIST(LogicalType::UBIGINT, std::move(element_indices)),
	                                    Value::LIST(LogicalType::VARCHAR, std::move(return_names))},
	                                   "gql_insert_result");
	select->select_list.push_back(make_uniq<StarExpression>());
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return std::move(statement);
}

static unique_ptr<ParsedExpression> InsertElementValue(const GqlTableGraphBinding &graph,
                                                       GqlPatternElementType element_type, const string &element_alias,
                                                       const string &return_name) {
	const auto &table = element_type == GqlPatternElementType::VERTEX ? graph.vertex : graph.edge;
	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Column(element_alias, table.key_column),
	                  element_type == GqlPatternElementType::VERTEX ? "vertex_id" : "edge_id");
	if (element_type == GqlPatternElementType::VERTEX) {
		vector<unique_ptr<ParsedExpression>> label_arguments;
		label_arguments.push_back(Column(element_alias, table.label_column));
		label_arguments.push_back(Constant(Value(";")));
		AppendStructField(fields, Function("array_to_string", std::move(label_arguments)), "__gql_labels");
	} else {
		AppendStructField(fields, Column(element_alias, table.label_column), "__gql_type");
		AppendStructField(fields, Column(element_alias, graph.edge_source_column), "__gql_source");
		AppendStructField(fields, Column(element_alias, graph.edge_target_column), "__gql_target");
	}
	vector<pair<string, string>> properties(table.property_columns.begin(), table.property_columns.end());
	std::sort(properties.begin(), properties.end(),
	          [](const auto &left, const auto &right) { return StringUtil::CILessThan(left.first, right.first); });
	for (const auto &property : properties) {
		AppendStructField(fields, Column(element_alias, property.second), property.first);
	}
	auto value = Function("struct_pack", std::move(fields));
	value->SetAlias(Identifier(return_name));
	return value;
}

static unique_ptr<SQLStatement> CreateSnapshot(const vector<GqlLogicalPlan> &plans, const string &snapshot_name) {
	auto create = make_uniq<CreateStatement>();
	auto info = make_uniq<CreateTableInfo>(QualifiedName(TEMP_CATALOG, DEFAULT_SCHEMA, Identifier(snapshot_name)));
	info->temporary = true;
	info->query = unique_ptr_cast<SQLStatement, SelectStatement>(GqlLowerSelect(plans));
	create->info = std::move(info);
	return std::move(create);
}

static unique_ptr<SQLStatement> DropSnapshot(const string &snapshot_name) {
	auto drop = make_uniq<DropStatement>();
	auto info = make_uniq<DropInfo>();
	info->type = CatalogType::TABLE_ENTRY;
	info->SetQualifiedName(Identifier(TEMP_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier(snapshot_name));
	drop->info = std::move(info);
	return std::move(drop);
}

static unique_ptr<SQLStatement> SetProperty(const string &snapshot_name, idx_t mutation_index,
                                            const GqlBoundMutation &mutation) {
	auto update = make_uniq<UpdateStatement>();
	update->node->table = MutationTarget(mutation, "PROPERTY", "gql_mutation_target");
	update->node->from_table = Snapshot(snapshot_name, "gql_mutation_match");
	update->node->set_info = make_uniq<UpdateSetInfo>();
	update->node->set_info->columns.emplace_back(mutation.name);
	update->node->set_info->expressions.push_back(Column("gql_mutation_match", ValueColumn(mutation_index)));
	update->node->set_info->condition = Equal(Column("gql_mutation_target", KeyColumn(mutation)),
	                                          Column("gql_mutation_match", TargetColumn(mutation_index)));
	return std::move(update);
}

static unique_ptr<SQLStatement> SetLabel(const string &snapshot_name, idx_t mutation_index,
                                         const GqlBoundMutation &mutation) {
	auto is_list = mutation.binding_type.id != GqlTypeId::EDGE;
	auto update = make_uniq<UpdateStatement>();
	update->node->table = MutationTarget(mutation, "LABEL", "gql_mutation_target");
	update->node->from_table = Snapshot(snapshot_name, "gql_mutation_match");
	update->node->set_info = make_uniq<UpdateSetInfo>();
	update->node->set_info->columns.push_back(LabelColumn(mutation));
	update->node->set_info->expressions.push_back(
	    AppendLabel(Column("gql_mutation_target", LabelColumn(mutation)), mutation.name, is_list));
	update->node->set_info->condition = Equal(Column("gql_mutation_target", KeyColumn(mutation)),
	                                          Column("gql_mutation_match", TargetColumn(mutation_index)));
	return std::move(update);
}

static unique_ptr<SQLStatement> ClearProperties(const string &snapshot_name, idx_t mutation_index,
                                                const GqlBoundMutation &mutation) {
	auto statement = make_uniq<MergeIntoStatement>();
	statement->node->target = MutationTarget(mutation, "DELETE", "gql_clear_target");
	statement->node->source = FunctionTable(
	    "gql_clear_properties_source",
	    {Value(ElementKind(mutation)), Value(snapshot_name), Value(TargetColumn(mutation_index))}, "gql_clear_source");
	statement->node->join_condition =
	    Equal(Column("gql_clear_target", KeyColumn(mutation)), Column("gql_clear_source", KeyColumn(mutation)));

	// The bind replacement exposes the key unchanged and every mapped property
	// as a typed NULL. UPDATE BY NAME therefore adapts to the managed wide-table
	// schema without making the parser-side mutation plan depend on catalog
	// metadata. Including the unchanged key also keeps an empty property map a
	// valid no-op update for element tables with no mapped properties.
	auto action = make_uniq<MergeIntoAction>();
	action->action_type = MergeActionType::MERGE_UPDATE;
	action->column_order = InsertColumnOrder::INSERT_BY_NAME;
	statement->node->actions[MergeActionCondition::WHEN_MATCHED].push_back(std::move(action));
	return std::move(statement);
}

static unique_ptr<SQLStatement> RemoveProperty(const string &snapshot_name, idx_t mutation_index,
                                               const GqlBoundMutation &mutation) {
	auto update = make_uniq<UpdateStatement>();
	update->node->table = MutationTarget(mutation, "PROPERTY", "gql_mutation_target");
	update->node->from_table = Snapshot(snapshot_name, "gql_mutation_match");
	update->node->set_info = make_uniq<UpdateSetInfo>();
	update->node->set_info->columns.emplace_back(mutation.name);
	update->node->set_info->expressions.push_back(Constant(Value()));
	update->node->set_info->condition = Equal(Column("gql_mutation_target", KeyColumn(mutation)),
	                                          Column("gql_mutation_match", TargetColumn(mutation_index)));
	return std::move(update);
}

static unique_ptr<SQLStatement> RemoveLabel(const string &snapshot_name, idx_t mutation_index,
                                            const GqlBoundMutation &mutation) {
	auto is_list = mutation.binding_type.id != GqlTypeId::EDGE;
	auto update = make_uniq<UpdateStatement>();
	update->node->table = MutationTarget(mutation, "LABEL", "gql_mutation_target");
	update->node->from_table = Snapshot(snapshot_name, "gql_mutation_match");
	update->node->set_info = make_uniq<UpdateSetInfo>();
	update->node->set_info->columns.push_back(LabelColumn(mutation));
	update->node->set_info->expressions.push_back(
	    EraseLabel(Column("gql_mutation_target", LabelColumn(mutation)), mutation.name, is_list));
	auto target = Equal(Column("gql_mutation_target", KeyColumn(mutation)),
	                    Column("gql_mutation_match", TargetColumn(mutation_index)));
	auto has_label = HasLabel(Column("gql_mutation_target", LabelColumn(mutation)), mutation.name, is_list);
	update->node->set_info->condition = And(std::move(target), std::move(has_label));
	return std::move(update);
}

static unique_ptr<SQLStatement> RejectAttachedNodeDelete(const string &snapshot_name, idx_t mutation_index) {
	auto select = make_uniq<SelectNode>();
	unique_ptr<TableRef> from = MutationEdgeTable("gql_mutation_edge");
	auto snapshot = Snapshot(snapshot_name, "gql_mutation_match");
	auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
	join->left = std::move(from);
	join->right = std::move(snapshot);
	join->type = JoinType::INNER;
	join->condition = Or(Equal(Column("gql_mutation_edge", "__gql_source_id"),
	                           Column("gql_mutation_match", TargetColumn(mutation_index))),
	                     Equal(Column("gql_mutation_edge", "__gql_target_id"),
	                           Column("gql_mutation_match", TargetColumn(mutation_index))));
	select->from_table = std::move(join);
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Constant(Value("GQL DELETE cannot remove a node with "
	                                   "incident edges; use DETACH DELETE")));
	select->select_list.push_back(make_uniq<FunctionExpression>("error", std::move(arguments)));
	auto limit = make_uniq<LimitModifier>();
	limit->limit = Constant(Value::UBIGINT(1));
	select->modifiers.push_back(std::move(limit));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return std::move(statement);
}

static unique_ptr<SQLStatement> DeleteIncidentEdges(const string &snapshot_name, idx_t mutation_index) {
	auto deletion = make_uniq<DeleteStatement>();
	deletion->node->table = MutationEdgeTable("gql_mutation_edge");
	deletion->node->using_clauses.push_back(Snapshot(snapshot_name, "gql_mutation_match"));
	deletion->node->condition = Or(Equal(Column("gql_mutation_edge", "__gql_source_id"),
	                                     Column("gql_mutation_match", TargetColumn(mutation_index))),
	                               Equal(Column("gql_mutation_edge", "__gql_target_id"),
	                                     Column("gql_mutation_match", TargetColumn(mutation_index))));
	return std::move(deletion);
}

static unique_ptr<SQLStatement> DeleteElement(const string &snapshot_name, idx_t mutation_index,
                                              const GqlBoundMutation &mutation) {
	auto deletion = make_uniq<DeleteStatement>();
	deletion->node->table = MutationTarget(mutation, "DELETE", "gql_mutation_target");
	deletion->node->using_clauses.push_back(Snapshot(snapshot_name, "gql_mutation_match"));
	deletion->node->condition = Equal(Column("gql_mutation_target", KeyColumn(mutation)),
	                                  Column("gql_mutation_match", TargetColumn(mutation_index)));
	return std::move(deletion);
}

static unique_ptr<SQLStatement> UpdateGraphVersion(const string &snapshot_name, idx_t mutation_count = 0) {
	auto update = make_uniq<UpdateStatement>();
	auto graph_table = make_uniq<BaseTableRef>();
	graph_table->SetQualifiedName(Identifier(), Identifier("gql_internal"), Identifier("graphs"));
	graph_table->alias = Identifier("gql_mutation_graph_table");
	update->node->table = std::move(graph_table);
	update->node->from_table = MutationGraph("gql_mutation_graph");
	update->node->set_info = make_uniq<UpdateSetInfo>();
	update->node->set_info->columns.push_back("graph_version");
	vector<unique_ptr<ParsedExpression>> addition;
	addition.push_back(Column("gql_mutation_graph_table", "graph_version"));
	addition.push_back(Constant(Value::UBIGINT(1)));
	auto increment = make_uniq<FunctionExpression>("+", std::move(addition));
	increment->IsOperatorMutable() = true;
	update->node->set_info->expressions.push_back(std::move(increment));
	auto graph_matches =
	    Equal(Column("gql_mutation_graph_table", "graph_id"), Column("gql_mutation_graph", "graph_id"));
	auto exists_select = make_uniq<SelectNode>();
	exists_select->from_table = Snapshot(snapshot_name, "gql_mutation_match");
	exists_select->select_list.push_back(Constant(Value::INTEGER(1)));
	if (mutation_count > 0) {
		unique_ptr<ParsedExpression> has_target;
		for (idx_t mutation_index = 0; mutation_index < mutation_count; mutation_index++) {
			auto present = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL,
			                                             Column("gql_mutation_match", TargetColumn(mutation_index)));
			has_target = has_target ? Or(std::move(has_target), std::move(present)) : std::move(present);
		}
		exists_select->where_clause = std::move(has_target);
	}
	auto exists_statement = make_uniq<SelectStatement>();
	exists_statement->node = std::move(exists_select);
	auto exists = make_uniq<SubqueryExpression>();
	exists->GetSubqueryTypeMutable() = SubqueryType::EXISTS;
	exists->SubqueryMutable() = std::move(exists_statement);
	update->node->set_info->condition = And(std::move(graph_matches), std::move(exists));
	return std::move(update);
}

static unique_ptr<SQLStatement> UpdateGraphVersionAlways() {
	auto update = make_uniq<UpdateStatement>();
	auto graph_table = make_uniq<BaseTableRef>();
	graph_table->SetQualifiedName(Identifier(), Identifier("gql_internal"), Identifier("graphs"));
	graph_table->alias = Identifier("gql_mutation_graph_table");
	update->node->table = std::move(graph_table);
	update->node->from_table = MutationGraph("gql_mutation_graph");
	update->node->set_info = make_uniq<UpdateSetInfo>();
	update->node->set_info->columns.push_back("graph_version");
	vector<unique_ptr<ParsedExpression>> addition;
	addition.push_back(Column("gql_mutation_graph_table", "graph_version"));
	addition.push_back(Constant(Value::UBIGINT(1)));
	auto increment = make_uniq<FunctionExpression>("+", std::move(addition));
	increment->IsOperatorMutable() = true;
	update->node->set_info->expressions.push_back(std::move(increment));
	update->node->set_info->condition =
	    Equal(Column("gql_mutation_graph_table", "graph_id"), Column("gql_mutation_graph", "graph_id"));
	return std::move(update);
}

static Value ColumnNames(const vector<string> &columns) {
	vector<Value> values;
	for (const auto &column : columns) {
		values.emplace_back(column);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(values));
}

//! Fails the command when an edge it inserted, or an edge at a node whose labels it changed, joins nodes of types
//! the typed graph's edge type does not name. The table holds no rows and is dropped with the snapshot.
static void CheckEdgeEndpoints(vector<unique_ptr<SQLStatement>> &statements, const string &snapshot_name,
                               const vector<string> &edge_columns, const vector<string> &node_columns,
                               const vector<string> &undirected_labels = {},
                               const vector<string> &directed_labels = {}) {
	if (edge_columns.empty() && node_columns.empty()) {
		return;
	}
	auto check_name = snapshot_name + "_endpoints";
	auto create = make_uniq<CreateStatement>();
	auto info = make_uniq<CreateTableInfo>(QualifiedName(TEMP_CATALOG, DEFAULT_SCHEMA, Identifier(check_name)));
	info->temporary = true;
	auto select = make_uniq<SelectNode>();
	select->from_table = FunctionTable("gql_edge_endpoint_check",
	                                   {Value(snapshot_name), ColumnNames(edge_columns), ColumnNames(node_columns),
	                                    ColumnNames(undirected_labels), ColumnNames(directed_labels)},
	                                   "gql_edge_endpoint_check");
	vector<unique_ptr<ParsedExpression>> message;
	message.push_back(Constant(Value("GQL edge of type '")));
	message.push_back(Column("gql_edge_endpoint_check", "edge_type"));
	message.push_back(Constant(Value("' joins nodes of types its graph type does not allow")));
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(make_uniq<FunctionExpression>("concat", std::move(message)));
	select->select_list.push_back(make_uniq<FunctionExpression>("error", std::move(arguments)));
	auto limit = make_uniq<LimitModifier>();
	limit->limit = Constant(Value::UBIGINT(1));
	select->modifiers.push_back(std::move(limit));
	auto query = make_uniq<SelectStatement>();
	query->node = std::move(select);
	info->query = std::move(query);
	create->info = std::move(info);
	statements.push_back(std::move(create));
	statements.push_back(DropSnapshot(check_name));
}

static const string &MappedProperty(const GqlElementTableBinding &table, const string &property) {
	for (const auto &entry : table.property_columns) {
		if (StringUtil::CIEquals(entry.first, property)) {
			return entry.second;
		}
	}
	throw BinderException("Property '%s' is not mapped for managed graph table %s.%s", property, table.schema_name,
	                      table.table_name);
}

static GqlTableGraphBinding LoadSelectedGraph(ClientContext &context) {
	auto graph_name = GqlGetSelectedGraph(context);
	if (graph_name.empty()) {
		throw InvalidInputException("No graph selected; use SESSION SET GRAPH before mutation");
	}
	GqlTableGraphBinding graph;
	if (!GqlTryLoadTableGraph(context, graph_name, graph)) {
		throw InvalidInputException("Graph '%s' has no managed native tables; load it with COPY GRAPH", graph_name);
	}
	if (!StringUtil::CIEquals(graph.vertex.ownership, "MANAGED") ||
	    !StringUtil::CIEquals(graph.edge.ownership, "MANAGED")) {
		throw InvalidInputException("Graph '%s' is a read-only referenced graph; mutate its source tables with SQL",
		                            graph_name);
	}
	return graph;
}

static unique_ptr<TableRef> MutationTargetBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 3 || input.inputs[0].IsNull() || input.inputs[1].IsNull() || input.inputs[2].IsNull()) {
		throw BinderException("GQL mutation target requires element kind, purpose, and property");
	}
	auto graph = LoadSelectedGraph(context);
	auto kind = input.inputs[0].GetValue<string>();
	auto purpose = input.inputs[1].GetValue<string>();
	auto property = input.inputs[2].GetValue<string>();
	const auto &table = kind == "EDGE"     ? graph.edge
	                    : kind == "VERTEX" ? graph.vertex
	                                       : throw BinderException("Invalid GQL element kind");
	const auto expected_key = kind == "EDGE" ? "__gql_edge_id" : "__gql_id";
	if (!StringUtil::CIEquals(table.key_column, expected_key)) {
		throw NotImplementedException("Managed GQL mutation requires the canonical %s key column", expected_key);
	}
	if (purpose == "PROPERTY") {
		auto &column = MappedProperty(table, property);
		if (!StringUtil::CIEquals(column, property)) {
			throw NotImplementedException("Property '%s' maps to physical column "
			                              "'%s'; aliased mutation columns are not "
			                              "implemented",
			                              property, column);
		}
	} else if (purpose == "LABEL") {
		if (kind == "EDGE") {
			throw NotImplementedException(
			    "DuckGQL edges have exactly one immutable type; edge label SET/REMOVE is not supported");
		}
		auto expected_label = kind == "EDGE" ? "__gql_type" : "__gql_label";
		if (!StringUtil::CIEquals(table.label_column, expected_label)) {
			throw NotImplementedException("Managed GQL mutation requires the canonical %s label column",
			                              expected_label);
		}
		if (kind == "VERTEX" && !table.label_is_list) {
			throw NotImplementedException("Managed vertex label mutation requires native LIST_COLUMN storage; "
			                              "recreate and reload the graph with COPY GRAPH");
		}
	} else if (purpose != "DELETE") {
		throw BinderException("Invalid GQL mutation purpose '%s'", purpose);
	}
	auto result = make_uniq<BaseTableRef>();
	result->SetQualifiedName(Identifier(table.catalog_name), Identifier(table.schema_name),
	                         Identifier(table.table_name));
	return std::move(result);
}

static unique_ptr<TableRef> MutationGraphBindReplace(ClientContext &context, TableFunctionBindInput &) {
	auto graph = LoadSelectedGraph(context);
	auto select = make_uniq<SelectNode>();
	select->from_table = make_uniq<EmptyTableRef>();
	auto id = Constant(Value::UBIGINT(graph.graph_id));
	id->SetAlias(Identifier("graph_id"));
	select->select_list.push_back(std::move(id));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

TableFunction GqlMutationTargetFunction() {
	TableFunction function("gql_mutation_target", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                       nullptr, nullptr);
	function.bind_replace = MutationTargetBindReplace;
	return function;
}

static unique_ptr<TableRef> ClearPropertiesSourceBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 3 || input.inputs[0].IsNull() || input.inputs[1].IsNull() || input.inputs[2].IsNull()) {
		throw BinderException("GQL property-map replacement requires element kind, "
		                      "snapshot, and target column");
	}
	auto graph = LoadSelectedGraph(context);
	auto kind = input.inputs[0].GetValue<string>();
	auto snapshot_name = input.inputs[1].GetValue<string>();
	auto target_column = input.inputs[2].GetValue<string>();
	const auto &table = kind == "EDGE"     ? graph.edge
	                    : kind == "VERTEX" ? graph.vertex
	                                       : throw BinderException("Invalid GQL element kind");
	auto expected_key = kind == "EDGE" ? "__gql_edge_id" : "__gql_id";
	if (!StringUtil::CIEquals(table.key_column, expected_key)) {
		throw NotImplementedException("Managed GQL property-map replacement requires canonical %s keys", expected_key);
	}

	auto target = make_uniq<BaseTableRef>();
	target->SetQualifiedName(Identifier(table.catalog_name), Identifier(table.schema_name),
	                         Identifier(table.table_name));
	target->alias = Identifier("gql_clear_input");
	auto snapshot = Snapshot(snapshot_name, "gql_clear_snapshot");
	auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
	join->left = std::move(target);
	join->right = std::move(snapshot);
	join->type = JoinType::INNER;
	join->condition = Equal(Column("gql_clear_input", table.key_column), Column("gql_clear_snapshot", target_column));

	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(join);
	select->modifiers.push_back(make_uniq<DistinctModifier>());
	auto key = Column("gql_clear_input", table.key_column);
	key->SetAlias(Identifier(table.key_column));
	select->select_list.push_back(std::move(key));
	case_insensitive_set_t physical_properties;
	for (const auto &entry : table.property_columns) {
		if (!physical_properties.insert(entry.second).second) {
			continue;
		}
		auto value = Constant(Value());
		value->SetAlias(Identifier(entry.second));
		select->select_list.push_back(std::move(value));
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

TableFunction GqlClearPropertiesSourceFunction() {
	TableFunction function("gql_clear_properties_source",
	                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, nullptr, nullptr);
	function.bind_replace = ClearPropertiesSourceBindReplace;
	return function;
}

TableFunction GqlMutationGraphFunction() {
	TableFunction function("gql_mutation_graph", {}, nullptr, nullptr);
	function.bind_replace = MutationGraphBindReplace;
	return function;
}

static unique_ptr<TableRef> InsertTargetBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("GQL INSERT target requires an element kind and property-name list");
	}
	auto graph = LoadSelectedGraph(context);
	auto kind = input.inputs[0].GetValue<string>();
	const auto &table = kind == "EDGE"     ? graph.edge
	                    : kind == "VERTEX" ? graph.vertex
	                                       : throw BinderException("Invalid GQL element kind");
	auto expected_key = kind == "EDGE" ? "__gql_edge_id" : "__gql_id";
	auto expected_label = kind == "EDGE" ? "__gql_type" : "__gql_label";
	if (!StringUtil::CIEquals(table.key_column, expected_key) ||
	    !StringUtil::CIEquals(table.label_column, expected_label)) {
		throw NotImplementedException("GQL INSERT requires canonical %s and %s columns", expected_key, expected_label);
	}
	if (kind == "VERTEX" && !table.label_is_list) {
		throw NotImplementedException("GQL INSERT requires native vertex LIST_COLUMN storage; "
		                              "recreate and reload the graph with COPY GRAPH");
	}
	if (kind == "EDGE" && (!StringUtil::CIEquals(graph.edge_source_column, "__gql_source_id") ||
	                       !StringUtil::CIEquals(graph.edge_target_column, "__gql_target_id"))) {
		throw NotImplementedException("GQL INSERT requires canonical edge endpoint columns");
	}
	case_insensitive_set_t properties;
	for (const auto &entry : ListValue::GetChildren(input.inputs[1])) {
		auto property = entry.GetValue<string>();
		if (!properties.insert(property).second) {
			throw BinderException("Duplicate GQL INSERT property '%s'", property);
		}
		auto &column = MappedProperty(table, property);
		if (!StringUtil::CIEquals(column, property)) {
			throw NotImplementedException("INSERT property '%s' maps to physical column '%s'; aliased "
			                              "columns are not implemented",
			                              property, column);
		}
	}
	auto result = make_uniq<BaseTableRef>();
	result->SetQualifiedName(Identifier(table.catalog_name), Identifier(table.schema_name),
	                         Identifier(table.table_name));
	return std::move(result);
}

static unique_ptr<TableRef> InsertResultBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 6 || input.inputs[0].IsNull() || input.inputs[1].IsNull() || input.inputs[2].IsNull() ||
	    input.inputs[3].IsNull() || input.inputs[4].IsNull() || input.inputs[5].IsNull()) {
		throw BinderException(
		    "GQL INSERT result requires a command id, element counts, element types, element indices, "
		    "and result names");
	}
	auto command_id = input.inputs[0].GetValue<string>();
	auto vertex_count = input.inputs[1].GetValue<uint64_t>();
	auto edge_count = input.inputs[2].GetValue<uint64_t>();
	const auto &type_values = ListValue::GetChildren(input.inputs[3]);
	const auto &index_values = ListValue::GetChildren(input.inputs[4]);
	const auto &name_values = ListValue::GetChildren(input.inputs[5]);
	if (command_id.empty() || vertex_count == 0 || type_values.empty() || type_values.size() != index_values.size() ||
	    index_values.size() != name_values.size()) {
		throw BinderException("Invalid GQL INSERT result specification");
	}
	vector<GqlPatternElementType> element_types;
	vector<uint64_t> element_indices;
	vector<string> return_names;
	element_types.reserve(type_values.size());
	element_indices.reserve(index_values.size());
	return_names.reserve(name_values.size());
	for (idx_t index = 0; index < type_values.size(); index++) {
		if (type_values[index].IsNull() || index_values[index].IsNull() || name_values[index].IsNull()) {
			throw BinderException("GQL INSERT result values cannot be NULL");
		}
		auto type_name = type_values[index].GetValue<string>();
		auto element_type = type_name == "VERTEX" ? GqlPatternElementType::VERTEX
		                    : type_name == "EDGE" ? GqlPatternElementType::EDGE
		                                          : throw BinderException("Invalid GQL INSERT result element type");
		auto element_index = index_values[index].GetValue<uint64_t>();
		auto return_name = name_values[index].GetValue<string>();
		auto element_count = element_type == GqlPatternElementType::VERTEX ? vertex_count : edge_count;
		if (element_index >= element_count || return_name.empty()) {
			throw BinderException("Invalid GQL INSERT result projection");
		}
		element_types.push_back(element_type);
		element_indices.push_back(element_index);
		return_names.push_back(std::move(return_name));
	}
	auto graph = LoadSelectedGraph(context);
	if (std::find(element_types.begin(), element_types.end(), GqlPatternElementType::VERTEX) != element_types.end() &&
	    (!StringUtil::CIEquals(graph.vertex.key_column, "__gql_id") ||
	     !StringUtil::CIEquals(graph.vertex.label_column, "__gql_label") || !graph.vertex.label_is_list)) {
		throw NotImplementedException("GQL INSERT RETURN requires canonical managed vertex storage");
	}
	if (std::find(element_types.begin(), element_types.end(), GqlPatternElementType::EDGE) != element_types.end() &&
	    (!StringUtil::CIEquals(graph.edge.key_column, "__gql_edge_id") ||
	     !StringUtil::CIEquals(graph.edge.label_column, "__gql_type") ||
	     !StringUtil::CIEquals(graph.edge_source_column, "__gql_source_id") ||
	     !StringUtil::CIEquals(graph.edge_target_column, "__gql_target_id"))) {
		throw NotImplementedException("GQL INSERT RETURN requires canonical managed edge storage");
	}

	auto select = make_uniq<SelectNode>();
	unique_ptr<TableRef> result_source =
	    FunctionTable("gql_mutation_control", {Value(command_id), Value(false)}, "gql_insert_return_control");
	for (idx_t projection_index = 0; projection_index < element_indices.size(); projection_index++) {
		auto element_type = element_types[projection_index];
		const auto &table = element_type == GqlPatternElementType::VERTEX ? graph.vertex : graph.edge;
		auto element_alias = "gql_insert_return_element_" + to_string(projection_index);
		auto element = make_uniq<BaseTableRef>();
		element->SetQualifiedName(Identifier(table.catalog_name), Identifier(table.schema_name),
		                          Identifier(table.table_name));
		element->alias = Identifier(element_alias);

		vector<unique_ptr<ParsedExpression>> sequence_arguments;
		auto sequence_suffix = element_type == GqlPatternElementType::VERTEX ? "_vertex_id_seq" : "_edge_id_seq";
		sequence_arguments.push_back(
		    Constant(Value("gql_internal.graph_" + to_string(graph.graph_id) + sequence_suffix)));
		unique_ptr<ParsedExpression> inserted_id = Function("currval", std::move(sequence_arguments));
		auto element_count = element_type == GqlPatternElementType::VERTEX ? vertex_count : edge_count;
		auto offset = element_count - element_indices[projection_index] - 1;
		if (offset != 0) {
			inserted_id = Subtract(std::move(inserted_id), Constant(Value::UBIGINT(offset)));
		}

		auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
		join->left = std::move(result_source);
		join->right = std::move(element);
		join->type = JoinType::INNER;
		join->condition = Equal(Column(element_alias, table.key_column), std::move(inserted_id));
		result_source = std::move(join);
		select->select_list.push_back(
		    InsertElementValue(graph, element_type, element_alias, return_names[projection_index]));
	}
	select->from_table = std::move(result_source);
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

static unique_ptr<TableRef> InsertIdsBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("GQL INSERT id allocation requires vertex and edge counts");
	}
	auto graph = LoadSelectedGraph(context);
	auto vertex_count = input.inputs[0].GetValue<uint64_t>();
	auto edge_count = input.inputs[1].GetValue<uint64_t>();
	auto select = make_uniq<SelectNode>();
	select->from_table = make_uniq<EmptyTableRef>();
	auto add_ids = [&](const string &sequence_suffix, const string &column_prefix, uint64_t count) {
		for (uint64_t index = 0; index < count; index++) {
			vector<unique_ptr<ParsedExpression>> arguments;
			arguments.push_back(Constant(Value("gql_internal.graph_" + to_string(graph.graph_id) + sequence_suffix)));
			auto next_id = make_uniq<FunctionExpression>("nextval", std::move(arguments));
			next_id->SetAlias(Identifier(column_prefix + to_string(index)));
			select->select_list.push_back(std::move(next_id));
		}
	};
	add_ids("_vertex_id_seq", "vertex_id_", vertex_count);
	add_ids("_edge_id_seq", "edge_id_", edge_count);
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

TableFunction GqlInsertTargetFunction() {
	TableFunction function("gql_insert_target", {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR)},
	                       nullptr, nullptr);
	function.bind_replace = InsertTargetBindReplace;
	return function;
}

TableFunction GqlInsertResultFunction() {
	TableFunction function("gql_insert_result",
	                       {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                        LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::VARCHAR)},
	                       nullptr, nullptr);
	function.bind_replace = InsertResultBindReplace;
	return function;
}

TableFunction GqlInsertIdsFunction() {
	TableFunction function("gql_insert_ids", {LogicalType::UBIGINT, LogicalType::UBIGINT}, nullptr, nullptr);
	function.bind_replace = InsertIdsBindReplace;
	return function;
}

static unique_ptr<TableRef> MatchInsertIdsBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 3 || input.inputs[0].IsNull() || input.inputs[1].IsNull() || input.inputs[2].IsNull()) {
		throw BinderException("GQL MATCH INSERT id allocation requires a source "
		                      "snapshot and vertex/edge counts");
	}
	auto graph = LoadSelectedGraph(context);
	auto snapshot_name = input.inputs[0].GetValue<string>();
	auto vertex_count = input.inputs[1].GetValue<uint64_t>();
	auto edge_count = input.inputs[2].GetValue<uint64_t>();
	auto select = make_uniq<SelectNode>();
	auto source = make_uniq<BaseTableRef>();
	source->SetTable(Identifier(snapshot_name));
	source->alias = Identifier("gql_match_insert_input");
	select->from_table = std::move(source);
	select->select_list.push_back(make_uniq<StarExpression>());
	auto add_ids = [&](const string &sequence_suffix, const string &column_prefix, uint64_t count) {
		for (uint64_t index = 0; index < count; index++) {
			vector<unique_ptr<ParsedExpression>> arguments;
			arguments.push_back(Constant(Value("gql_internal.graph_" + to_string(graph.graph_id) + sequence_suffix)));
			auto next_id = make_uniq<FunctionExpression>("nextval", std::move(arguments));
			next_id->SetAlias(Identifier(column_prefix + to_string(index)));
			select->select_list.push_back(std::move(next_id));
		}
	};
	add_ids("_vertex_id_seq", "vertex_id_", vertex_count);
	add_ids("_edge_id_seq", "edge_id_", edge_count);
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

TableFunction GqlMatchInsertIdsFunction() {
	TableFunction function("gql_match_insert_ids", {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT},
	                       nullptr, nullptr);
	function.bind_replace = MatchInsertIdsBindReplace;
	return function;
}

static unique_ptr<TableRef> MergeTargetBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 1 || input.inputs[0].IsNull()) {
		throw BinderException("GQL MERGE target requires a property-name list");
	}
	auto graph = LoadSelectedGraph(context);
	if (!StringUtil::CIEquals(graph.vertex.key_column, "__gql_id") ||
	    !StringUtil::CIEquals(graph.vertex.label_column, "__gql_label")) {
		throw NotImplementedException("GQL MERGE requires canonical __gql_id and __gql_label columns");
	}
	if (!graph.vertex.label_is_list) {
		throw NotImplementedException("GQL MERGE requires native vertex LIST_COLUMN storage; "
		                              "recreate and reload the graph with COPY GRAPH");
	}
	for (const auto &entry : ListValue::GetChildren(input.inputs[0])) {
		auto property = entry.GetValue<string>();
		auto &column = MappedProperty(graph.vertex, property);
		if (!StringUtil::CIEquals(column, property)) {
			throw NotImplementedException("MERGE property '%s' maps to physical column '%s'; aliased columns "
			                              "are not implemented",
			                              property, column);
		}
	}
	auto result = make_uniq<BaseTableRef>();
	result->SetQualifiedName(Identifier(graph.vertex.catalog_name), Identifier(graph.vertex.schema_name),
	                         Identifier(graph.vertex.table_name));
	return std::move(result);
}

static unique_ptr<TableRef> MergeIdBindReplace(ClientContext &context, TableFunctionBindInput &) {
	auto graph = LoadSelectedGraph(context);
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Constant(Value("gql_internal.graph_" + to_string(graph.graph_id) + "_vertex_id_seq")));
	auto next_id = make_uniq<FunctionExpression>("nextval", std::move(arguments));
	next_id->SetAlias(Identifier("__gql_new_id"));
	auto select = make_uniq<SelectNode>();
	select->from_table = make_uniq<EmptyTableRef>();
	select->select_list.push_back(std::move(next_id));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

TableFunction GqlMergeTargetFunction() {
	TableFunction function("gql_merge_target", {LogicalType::LIST(LogicalType::VARCHAR)}, nullptr, nullptr);
	function.bind_replace = MergeTargetBindReplace;
	return function;
}

TableFunction GqlMergeIdFunction() {
	TableFunction function("gql_merge_id", {}, nullptr, nullptr);
	function.bind_replace = MergeIdBindReplace;
	return function;
}

static string QualifiedTableName(const GqlElementTableBinding &table) {
	return GqlQuoteIdentifier(table.catalog_name) + "." + GqlQuoteIdentifier(table.schema_name) + "." +
	       GqlQuoteIdentifier(table.table_name);
}

static vector<string> ReadColumnNames(const Value &value) {
	vector<string> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		result.push_back(entry.GetValue<string>());
	}
	return result;
}

//! The edges of a typed graph that a mutation inserted or attached to relabeled nodes, and whose endpoints do not
//! have the node types their edge type names. Arguments name a snapshot and its edge and node ID columns.
static unique_ptr<TableRef> EdgeEndpointCheckBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 5) {
		throw BinderException("GQL edge endpoint check requires a snapshot, its edge and node columns, and the "
		                      "labels of inserted undirected and directed edges");
	}
	for (const auto &value : input.inputs) {
		if (value.IsNull()) {
			throw BinderException("GQL edge endpoint check arguments must not be NULL");
		}
	}
	auto graph = LoadSelectedGraph(context);
	// An edge type is directed or undirected, and so is every edge of it.
	auto directions = GqlEdgeTypeDirections(context, GqlGetSelectedGraph(context));
	for (const auto &label : ReadColumnNames(input.inputs[3])) {
		auto entry = directions.find(label);
		if (entry == directions.end() || !entry->second) {
			throw BinderException("GQL INSERT of an undirected edge requires an undirected edge type; '%s' is not one",
			                      label);
		}
	}
	for (const auto &label : ReadColumnNames(input.inputs[4])) {
		auto entry = directions.find(label);
		if (entry != directions.end() && entry->second) {
			throw BinderException("GQL edge type '%s' is undirected; insert its edges with ~[ ]~", label);
		}
	}
	auto snapshot = "temp.main." + GqlQuoteIdentifier(input.inputs[0].GetValue<string>());
	auto edge_key = "e." + GqlQuoteIdentifier(graph.edge.key_column);
	auto edge_source = "e." + GqlQuoteIdentifier(graph.edge_source_column);
	auto edge_target = "e." + GqlQuoteIdentifier(graph.edge_target_column);
	vector<string> touched;
	for (const auto &column : ReadColumnNames(input.inputs[1])) {
		touched.push_back(edge_key + " IN (SELECT " + GqlQuoteIdentifier(column) + " FROM " + snapshot + ")");
	}
	for (const auto &column : ReadColumnNames(input.inputs[2])) {
		auto ids = " IN (SELECT " + GqlQuoteIdentifier(column) + " FROM " + snapshot + ")";
		touched.push_back(edge_source + ids);
		touched.push_back(edge_target + ids);
	}
	string allowed;
	string sql;
	if (touched.empty() ||
	    !GqlTypedEdgeEndpointCondition(context, graph.graph_id, "e." + GqlQuoteIdentifier(graph.edge.label_column),
	                                   "s." + GqlQuoteIdentifier(graph.vertex.label_column),
	                                   "t." + GqlQuoteIdentifier(graph.vertex.label_column), allowed)) {
		sql = "SELECT NULL::VARCHAR AS edge_type WHERE false";
	} else {
		auto vertex_key = GqlQuoteIdentifier(graph.vertex.key_column);
		auto edge_source_ref =
		    graph.edge.IsPartitionedManaged() ? "(" + graph.edge.relation_sql + ")" : QualifiedTableName(graph.edge);
		auto vertex_source_ref =
		    graph.vertex.IsPartitionedManaged() ? "(" + graph.vertex.relation_sql + ")" : QualifiedTableName(graph.vertex);
		sql = "SELECT e." + GqlQuoteIdentifier(graph.edge.label_column) + " AS edge_type FROM " + edge_source_ref +
		      " e JOIN " + vertex_source_ref + " s ON s." + vertex_key + " = " + edge_source + " JOIN " +
		      vertex_source_ref + " t ON t." + vertex_key + " = " + edge_target + " WHERE (" +
		      StringUtil::Join(touched, " OR ") + ") AND NOT (" + allowed + ")";
	}
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	auto statement = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
	return make_uniq<SubqueryRef>(std::move(statement));
}

TableFunction GqlEdgeEndpointCheckFunction() {
	TableFunction function("gql_edge_endpoint_check",
	                       {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR)},
	                       nullptr, nullptr);
	function.bind_replace = EdgeEndpointCheckBindReplace;
	return function;
}

static Value MergeLiteralValue(const GqlLiteral &literal) {
	switch (literal.type) {
	case GqlLiteralType::BOOLEAN:
		return Value::BOOLEAN(literal.value == "true");
	case GqlLiteralType::INTEGER:
		return GqlIntegerValue(literal.value);
	case GqlLiteralType::DECIMAL:
		return Value(literal.value).DefaultCastAs(LogicalType::DECIMAL(38, 18));
	case GqlLiteralType::DOUBLE:
		return Value::DOUBLE(std::stod(literal.value));
	case GqlLiteralType::STRING:
		return Value(literal.value);
	case GqlLiteralType::BYTE_STRING:
		return GqlByteStringValue(literal.value);
	case GqlLiteralType::NULL_VALUE:
		throw BinderException("NULL properties are not supported in MERGE patterns");
	}
	throw InternalException("Unknown MERGE literal type");
}

static Value InsertLiteralValue(const GqlLiteral &literal) {
	if (literal.type == GqlLiteralType::NULL_VALUE) {
		return Value();
	}
	return MergeLiteralValue(literal);
}

static vector<Value> InsertPropertyNames(const GqlInsertElement &element) {
	vector<Value> result;
	for (const auto &property : element.properties) {
		result.emplace_back(property.name.value);
	}
	return result;
}

static unique_ptr<TableRef> InsertTarget(const char *kind, const GqlInsertElement &element, const string &alias) {
	return FunctionTable("gql_insert_target",
	                     {Value(kind), Value::LIST(LogicalType::VARCHAR, InsertPropertyNames(element))}, alias);
}

static unique_ptr<SQLStatement> CreateInsertIds(const string &snapshot_name, idx_t vertex_count, idx_t edge_count) {
	auto create = make_uniq<CreateStatement>();
	auto info = make_uniq<CreateTableInfo>(QualifiedName(TEMP_CATALOG, DEFAULT_SCHEMA, Identifier(snapshot_name)));
	info->temporary = true;
	auto select = make_uniq<SelectNode>();
	select->from_table =
	    FunctionTable("gql_insert_ids", {Value::UBIGINT(vertex_count), Value::UBIGINT(edge_count)}, "gql_insert_ids");
	select->select_list.push_back(make_uniq<StarExpression>());
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	info->query = std::move(statement);
	create->info = std::move(info);
	return std::move(create);
}

static unique_ptr<ParsedExpression> InsertLabels(const GqlInsertElement &element) {
	vector<string> labels;
	case_insensitive_set_t seen;
	for (const auto &label : element.labels) {
		if (seen.insert(label.value).second) {
			labels.push_back(label.value);
		}
	}
	return Constant(LabelListValue(labels));
}

static unique_ptr<ParsedExpression> InsertScalarLabels(const GqlInsertElement &element) {
	vector<string> labels;
	case_insensitive_set_t seen;
	for (const auto &label : element.labels) {
		if (seen.insert(label.value).second) {
			labels.push_back(label.value);
		}
	}
	if (labels.size() != 1) {
		throw BinderException("DuckGQL edge insertion requires exactly one edge type");
	}
	return Constant(Value(labels[0]));
}

static void AddInsertProperties(MergeIntoAction &action, const GqlInsertElement &element) {
	for (const auto &property : element.properties) {
		action.insert_columns.emplace_back(property.name.value);
		action.expressions.push_back(Constant(InsertLiteralValue(property.value)));
	}
}

static unique_ptr<SQLStatement> LowerInsertVertex(const string &snapshot_name, idx_t vertex_index,
                                                  const GqlInsertElement &vertex) {
	auto statement = make_uniq<MergeIntoStatement>();
	statement->node->target = InsertTarget("VERTEX", vertex, "gql_insert_target");
	statement->node->source = Snapshot(snapshot_name, "gql_insert_source");
	statement->node->join_condition = Constant(Value(false));

	auto action = make_uniq<MergeIntoAction>();
	action->action_type = MergeActionType::MERGE_INSERT;
	action->insert_columns = {"__gql_id", "__gql_label"};
	auto id_column = "vertex_id_" + to_string(vertex_index);
	action->expressions.push_back(Column("gql_insert_source", id_column));
	action->expressions.push_back(InsertLabels(vertex));
	AddInsertProperties(*action, vertex);
	statement->node->actions[MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET].push_back(std::move(action));
	return std::move(statement);
}

static unique_ptr<SQLStatement> LowerInsertEdge(const string &snapshot_name, idx_t edge_index,
                                                const GqlInsertEdge &edge) {
	auto statement = make_uniq<MergeIntoStatement>();
	statement->node->target = InsertTarget("EDGE", edge, "gql_insert_target");
	statement->node->source = Snapshot(snapshot_name, "gql_insert_source");
	statement->node->join_condition = Constant(Value(false));

	auto action = make_uniq<MergeIntoAction>();
	action->action_type = MergeActionType::MERGE_INSERT;
	action->insert_columns = {"__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type"};
	action->expressions.push_back(Column("gql_insert_source", "edge_id_" + to_string(edge_index)));
	action->expressions.push_back(Column("gql_insert_source", "vertex_id_" + to_string(edge.source_vertex)));
	action->expressions.push_back(Column("gql_insert_source", "vertex_id_" + to_string(edge.target_vertex)));
	action->expressions.push_back(InsertScalarLabels(edge));
	AddInsertProperties(*action, edge);
	statement->node->actions[MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET].push_back(std::move(action));
	return std::move(statement);
}

static GqlInsertStatement NormalizeInsert(const GqlInsertStatement &input) {
	// Named nodes share one allocation across all paths in the graph pattern.
	// Validate declarations before generating any DML.
	GqlInsertStatement insert(input.source);
	unordered_map<string, idx_t> node_variables;
	unordered_set<string> edge_variables;
	vector<idx_t> vertex_indices;
	for (const auto &vertex : input.vertices) {
		auto existing = node_variables.find(vertex.variable.value);
		if (!vertex.variable.IsEmpty() && existing != node_variables.end()) {
			if (!vertex.labels.empty() || !vertex.properties.empty()) {
				throw BinderException("GQL INSERT node variable '%s' is already defined", vertex.variable.value);
			}
			vertex_indices.push_back(existing->second);
			continue;
		}
		vertex_indices.push_back(insert.vertices.size());
		if (!vertex.variable.IsEmpty()) {
			node_variables.emplace(vertex.variable.value, insert.vertices.size());
		}
		insert.vertices.push_back(vertex);
	}
	for (auto edge : input.edges) {
		if (!edge.variable.IsEmpty() &&
		    (node_variables.count(edge.variable.value) || !edge_variables.insert(edge.variable.value).second)) {
			throw BinderException("GQL INSERT edge variable '%s' is already bound", edge.variable.value);
		}
		edge.source_vertex = vertex_indices.at(edge.source_vertex);
		edge.target_vertex = vertex_indices.at(edge.target_vertex);
		insert.edges.push_back(std::move(edge));
	}
	for (auto projection : input.return_projections) {
		if (projection.element_type == GqlPatternElementType::VERTEX) {
			projection.element_index = vertex_indices.at(projection.element_index);
		}
		insert.return_projections.push_back(std::move(projection));
	}
	if (insert.vertices.empty()) {
		throw BinderException("GQL INSERT requires at least one vertex");
	}
	return insert;
}

vector<unique_ptr<SQLStatement>> GqlLowerInsert(const GqlInsertStatement &input) {
	auto insert = NormalizeInsert(input);
	static atomic<uint64_t> next_insert_command_id(0);
	auto command_id = "gql_insert_" + to_string(next_insert_command_id.fetch_add(1, std::memory_order_relaxed));
	auto snapshot_name = "_" + command_id;
	vector<unique_ptr<SQLStatement>> statements;
	statements.push_back(QuietBeginControlStatement(command_id));
	statements.push_back(DropSnapshot(ControlSnapshotName(command_id)));
	statements.push_back(CreateInsertIds(snapshot_name, insert.vertices.size(), insert.edges.size()));
	for (idx_t index = 0; index < insert.vertices.size(); index++) {
		statements.push_back(LowerInsertVertex(snapshot_name, index, insert.vertices[index]));
	}
	vector<string> edge_columns;
	vector<string> edge_labels[2];
	for (idx_t index = 0; index < insert.edges.size(); index++) {
		const auto &edge = insert.edges[index];
		statements.push_back(LowerInsertEdge(snapshot_name, index, edge));
		edge_columns.push_back("edge_id_" + to_string(index));
		for (const auto &label : edge.labels) {
			edge_labels[edge.undirected ? 0 : 1].push_back(label.value);
		}
	}
	CheckEdgeEndpoints(statements, snapshot_name, edge_columns, {}, edge_labels[0], edge_labels[1]);
	statements.push_back(UpdateGraphVersionAlways());
	statements.push_back(DropSnapshot(snapshot_name));
	if (!insert.return_projections.empty()) {
		statements.push_back(
		    InsertResultStatement(command_id, insert.vertices.size(), insert.edges.size(), insert.return_projections));
	} else {
		statements.push_back(ControlStatement(command_id, false));
		statements.push_back(ResultStatement());
	}
	return statements;
}

static vector<Value> MatchInsertPropertyNames(const vector<GqlBoundInsertProperty> &properties) {
	vector<Value> result;
	for (const auto &property : properties) {
		result.emplace_back(property.name);
	}
	return result;
}

static unique_ptr<TableRef> MatchInsertTarget(const char *kind, const vector<GqlBoundInsertProperty> &properties,
                                              const string &alias) {
	return FunctionTable("gql_insert_target",
	                     {Value(kind), Value::LIST(LogicalType::VARCHAR, MatchInsertPropertyNames(properties))}, alias);
}

static unique_ptr<SQLStatement> CreateMatchInsertIds(const string &source_snapshot, const string &ids_snapshot,
                                                     idx_t vertex_count, idx_t edge_count) {
	auto create = make_uniq<CreateStatement>();
	auto info = make_uniq<CreateTableInfo>(QualifiedName(TEMP_CATALOG, DEFAULT_SCHEMA, Identifier(ids_snapshot)));
	info->temporary = true;
	auto select = make_uniq<SelectNode>();
	select->from_table = FunctionTable(
	    "gql_match_insert_ids", {Value(source_snapshot), Value::UBIGINT(vertex_count), Value::UBIGINT(edge_count)},
	    "gql_match_insert_ids");
	select->select_list.push_back(make_uniq<StarExpression>());
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	info->query = std::move(statement);
	create->info = std::move(info);
	return std::move(create);
}

static unique_ptr<ParsedExpression> MatchInsertLabels(const vector<string> &input) {
	vector<string> labels;
	case_insensitive_set_t seen;
	for (const auto &label : input) {
		if (seen.insert(label).second) {
			labels.push_back(label);
		}
	}
	return Constant(LabelListValue(labels));
}

static unique_ptr<ParsedExpression> MatchInsertScalarLabels(const vector<string> &input) {
	vector<string> labels;
	case_insensitive_set_t seen;
	for (const auto &label : input) {
		if (seen.insert(label).second) {
			labels.push_back(label);
		}
	}
	if (labels.size() != 1) {
		throw BinderException("DuckGQL edge insertion requires exactly one edge type");
	}
	return Constant(Value(labels[0]));
}

static void AddMatchInsertProperties(MergeIntoAction &action, const vector<GqlBoundInsertProperty> &properties) {
	for (const auto &property : properties) {
		action.insert_columns.emplace_back(property.name);
		action.expressions.push_back(Column("gql_match_insert_source", property.value_column));
	}
}

static string MatchInsertVertexIdColumn(const GqlBoundInsertVertex &vertex) {
	return vertex.existing ? vertex.existing_id_column : "vertex_id_" + to_string(vertex.allocation_index);
}

static unique_ptr<SQLStatement> LowerMatchInsertVertex(const string &ids_snapshot, const GqlBoundInsertVertex &vertex) {
	auto statement = make_uniq<MergeIntoStatement>();
	statement->node->target = MatchInsertTarget("VERTEX", vertex.properties, "gql_insert_target");
	statement->node->source = Snapshot(ids_snapshot, "gql_match_insert_source");
	statement->node->join_condition = Constant(Value(false));

	auto action = make_uniq<MergeIntoAction>();
	action->action_type = MergeActionType::MERGE_INSERT;
	action->insert_columns = {"__gql_id", "__gql_label"};
	auto id_column = MatchInsertVertexIdColumn(vertex);
	action->expressions.push_back(Column("gql_match_insert_source", id_column));
	action->expressions.push_back(MatchInsertLabels(vertex.labels));
	AddMatchInsertProperties(*action, vertex.properties);
	statement->node->actions[MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET].push_back(std::move(action));
	return std::move(statement);
}

static unique_ptr<SQLStatement> LowerMatchInsertEdge(const string &ids_snapshot, const GqlBoundInsert &insert,
                                                     const GqlBoundInsertEdge &edge) {
	auto statement = make_uniq<MergeIntoStatement>();
	statement->node->target = MatchInsertTarget("EDGE", edge.properties, "gql_insert_target");
	statement->node->source = Snapshot(ids_snapshot, "gql_match_insert_source");
	statement->node->join_condition = Constant(Value(false));

	auto action = make_uniq<MergeIntoAction>();
	action->action_type = MergeActionType::MERGE_INSERT;
	action->insert_columns = {"__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type"};
	action->expressions.push_back(Column("gql_match_insert_source", "edge_id_" + to_string(edge.allocation_index)));
	action->expressions.push_back(
	    Column("gql_match_insert_source", MatchInsertVertexIdColumn(insert.vertices[edge.source_vertex])));
	action->expressions.push_back(
	    Column("gql_match_insert_source", MatchInsertVertexIdColumn(insert.vertices[edge.target_vertex])));
	action->expressions.push_back(MatchInsertScalarLabels(edge.labels));
	AddMatchInsertProperties(*action, edge.properties);
	statement->node->actions[MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET].push_back(std::move(action));
	return std::move(statement);
}

vector<unique_ptr<SQLStatement>> GqlLowerMatchInsert(const vector<GqlLogicalPlan> &plans) {
	if (plans.empty() || !plans[0].insertion) {
		throw InternalException("GQL MATCH INSERT lowering requires a bound insertion");
	}
	const auto &insert = *plans[0].insertion;
	static atomic<uint64_t> next_match_insert_command_id(0);
	auto command_id =
	    "gql_match_insert_" + to_string(next_match_insert_command_id.fetch_add(1, std::memory_order_relaxed));
	auto match_snapshot = "_" + command_id + "_matches";
	auto ids_snapshot = "_" + command_id + "_ids";
	vector<unique_ptr<SQLStatement>> statements;
	statements.push_back(ControlStatement(command_id, true));
	statements.push_back(CreateSnapshot(plans, match_snapshot));
	statements.push_back(
	    CreateMatchInsertIds(match_snapshot, ids_snapshot, insert.new_vertex_count, insert.edges.size()));
	for (const auto &vertex : insert.vertices) {
		if (vertex.create) {
			statements.push_back(LowerMatchInsertVertex(ids_snapshot, vertex));
		}
	}
	vector<string> edge_columns;
	vector<string> edge_labels[2];
	for (const auto &edge : insert.edges) {
		statements.push_back(LowerMatchInsertEdge(ids_snapshot, insert, edge));
		edge_columns.push_back("edge_id_" + to_string(edge.allocation_index));
		for (const auto &label : edge.labels) {
			edge_labels[edge.undirected ? 0 : 1].push_back(label);
		}
	}
	CheckEdgeEndpoints(statements, ids_snapshot, edge_columns, {}, edge_labels[0], edge_labels[1]);
	statements.push_back(UpdateGraphVersion(ids_snapshot));
	statements.push_back(DropSnapshot(ids_snapshot));
	statements.push_back(DropSnapshot(match_snapshot));
	statements.push_back(ControlStatement(command_id, false));
	statements.push_back(ResultStatement());
	return statements;
}

static unique_ptr<SQLStatement> LowerMergeStatement(const GqlMergeStatement &merge) {
	vector<Value> property_names;
	unordered_set<string> seen_props;
	auto add_prop_name = [&](const string &name) {
		auto lower = StringUtil::Lower(name);
		if (seen_props.insert(lower).second) {
			property_names.emplace_back(name);
		}
	};
	for (const auto &property : merge.vertex.properties) {
		add_prop_name(property.name.value);
	}
	for (const auto &property : merge.on_create_properties) {
		add_prop_name(property.name.value);
	}
	for (const auto &property : merge.on_match_properties) {
		add_prop_name(property.name.value);
	}

	auto statement = make_uniq<MergeIntoStatement>();
	statement->node->target =
	    FunctionTable("gql_merge_target", {Value::LIST(LogicalType::VARCHAR, property_names)}, "gql_merge_target");
	statement->node->source = FunctionTable("gql_merge_id", {}, "gql_merge_source");

	unique_ptr<ParsedExpression> condition;
	for (const auto &label : merge.vertex.labels) {
		auto comparison = HasLabel(Column("gql_merge_target", "__gql_label"), label.value, true);
		condition = condition ? And(std::move(condition), std::move(comparison)) : std::move(comparison);
	}
	for (const auto &property : merge.vertex.properties) {
		auto comparison =
		    NotDistinct(Column("gql_merge_target", property.name.value), Constant(MergeLiteralValue(property.value)));
		condition = condition ? And(std::move(condition), std::move(comparison)) : std::move(comparison);
	}
	if (!condition) {
		throw InternalException("MERGE lowering requires a match condition");
	}
	statement->node->join_condition = std::move(condition);

	if (!merge.on_match_properties.empty()) {
		auto update = make_uniq<MergeIntoAction>();
		update->action_type = MergeActionType::MERGE_UPDATE;
		update->update_info = make_uniq<UpdateSetInfo>();
		for (const auto &property : merge.on_match_properties) {
			update->update_info->columns.emplace_back(property.name.value);
			update->update_info->expressions.push_back(Constant(MergeLiteralValue(property.value)));
		}
		statement->node->actions[MergeActionCondition::WHEN_MATCHED].push_back(std::move(update));
	}

	auto insert = make_uniq<MergeIntoAction>();
	insert->action_type = MergeActionType::MERGE_INSERT;
	insert->insert_columns = {"__gql_id", "__gql_label"};
	insert->expressions.push_back(Column("gql_merge_source", "__gql_new_id"));
	vector<string> labels;
	for (const auto &label : merge.vertex.labels) {
		labels.push_back(label.value);
	}
	insert->expressions.push_back(Constant(LabelListValue(labels)));
	unordered_map<string, idx_t> insert_col_pos;
	auto add_insert_prop = [&](const GqlPropertyAssignment &property) {
		auto lower = StringUtil::Lower(property.name.value);
		auto it = insert_col_pos.find(lower);
		if (it != insert_col_pos.end()) {
			insert->expressions[it->second] = Constant(MergeLiteralValue(property.value));
		} else {
			insert_col_pos[lower] = insert->expressions.size();
			insert->insert_columns.emplace_back(property.name.value);
			insert->expressions.push_back(Constant(MergeLiteralValue(property.value)));
		}
	};
	for (const auto &property : merge.vertex.properties) {
		add_insert_prop(property);
	}
	for (const auto &property : merge.on_create_properties) {
		add_insert_prop(property);
	}
	statement->node->actions[MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET].push_back(std::move(insert));
	return std::move(statement);
}

vector<unique_ptr<SQLStatement>> GqlLowerMerge(const GqlMergeStatement &merge) {
	static atomic<uint64_t> next_merge_command_id(0);
	auto command_id = "gql_merge_" + to_string(next_merge_command_id.fetch_add(1, std::memory_order_relaxed));
	vector<unique_ptr<SQLStatement>> statements;
	statements.push_back(ControlStatement(command_id, true));
	statements.push_back(LowerMergeStatement(merge));
	statements.push_back(UpdateGraphVersionAlways());
	statements.push_back(ControlStatement(command_id, false));
	statements.push_back(ResultStatement());
	return statements;
}

vector<unique_ptr<SQLStatement>> GqlLowerMutation(const vector<GqlLogicalPlan> &plans) {
	if (plans.empty() || plans[0].mutations.empty()) {
		throw InternalException("GQL mutation lowering requires a bound mutation");
	}
	static atomic<uint64_t> next_command_id(0);
	auto command_id = "gql_mutation_" + to_string(next_command_id.fetch_add(1, std::memory_order_relaxed));
	auto snapshot_name = "_" + command_id;
	vector<unique_ptr<SQLStatement>> statements;
	statements.push_back(ControlStatement(command_id, true));
	statements.push_back(CreateSnapshot(plans, snapshot_name));
	auto delete_program = plans[0].mutations[0].type == GqlMutationType::DELETE_ELEMENT;
	bool changes_graph = false;
	if (delete_program) {
		// DELETE item order is not execution order. Remove every explicitly
		// targeted edge first, then evaluate node constraints against the
		// post-edge-delete topology, and only then remove nodes. A later
		// constraint failure rolls the earlier edge deletes back with the command.
		for (idx_t mutation_index = 0; mutation_index < plans[0].mutations.size(); mutation_index++) {
			const auto &mutation = plans[0].mutations[mutation_index];
			if (mutation.type != GqlMutationType::DELETE_ELEMENT) {
				throw InternalException("GQL DELETE program contains a non-delete mutation");
			}
			if (mutation.binding_type.id == GqlTypeId::EDGE) {
				statements.push_back(DeleteElement(snapshot_name, mutation_index, mutation));
			}
		}
		for (idx_t mutation_index = 0; mutation_index < plans[0].mutations.size(); mutation_index++) {
			const auto &mutation = plans[0].mutations[mutation_index];
			if (mutation.binding_type.id != GqlTypeId::NODE) {
				continue;
			}
			statements.push_back(mutation.detach ? DeleteIncidentEdges(snapshot_name, mutation_index)
			                                     : RejectAttachedNodeDelete(snapshot_name, mutation_index));
		}
		for (idx_t mutation_index = 0; mutation_index < plans[0].mutations.size(); mutation_index++) {
			const auto &mutation = plans[0].mutations[mutation_index];
			if (mutation.binding_type.id == GqlTypeId::NODE) {
				statements.push_back(DeleteElement(snapshot_name, mutation_index, mutation));
			}
		}
		changes_graph = true;
	} else {
		for (idx_t mutation_index = 0; mutation_index < plans[0].mutations.size(); mutation_index++) {
			const auto &mutation = plans[0].mutations[mutation_index];
			switch (mutation.type) {
			case GqlMutationType::SET_PROPERTY:
				statements.push_back(SetProperty(snapshot_name, mutation_index, mutation));
				changes_graph = true;
				break;
			case GqlMutationType::SET_PROPERTIES:
				throw InternalException("Unexpanded GQL property-map mutation reached physical lowering");
			case GqlMutationType::SET_LABEL:
				statements.push_back(SetLabel(snapshot_name, mutation_index, mutation));
				changes_graph = true;
				break;
			case GqlMutationType::CLEAR_PROPERTIES:
				statements.push_back(ClearProperties(snapshot_name, mutation_index, mutation));
				changes_graph = true;
				break;
			case GqlMutationType::MERGE_PROPERTIES:
				break;
			case GqlMutationType::REMOVE_PROPERTY:
				statements.push_back(RemoveProperty(snapshot_name, mutation_index, mutation));
				changes_graph = true;
				break;
			case GqlMutationType::REMOVE_LABEL:
				statements.push_back(RemoveLabel(snapshot_name, mutation_index, mutation));
				changes_graph = true;
				break;
			case GqlMutationType::DELETE_ELEMENT:
				throw InternalException("GQL non-delete program contains a delete mutation");
			}
		}
	}
	vector<string> relabeled_nodes;
	for (idx_t mutation_index = 0; mutation_index < plans[0].mutations.size(); mutation_index++) {
		const auto &mutation = plans[0].mutations[mutation_index];
		if ((mutation.type == GqlMutationType::SET_LABEL || mutation.type == GqlMutationType::REMOVE_LABEL) &&
		    mutation.binding_type.id == GqlTypeId::NODE) {
			relabeled_nodes.push_back(TargetColumn(mutation_index));
		}
	}
	CheckEdgeEndpoints(statements, snapshot_name, {}, relabeled_nodes);
	if (changes_graph) {
		statements.push_back(UpdateGraphVersion(snapshot_name, plans[0].mutations.size()));
	}
	statements.push_back(DropSnapshot(snapshot_name));
	statements.push_back(ControlStatement(command_id, false));
	statements.push_back(ResultStatement());
	return statements;
}

//===--------------------------------------------------------------------===//
// Writes to referenced graphs
//===--------------------------------------------------------------------===//
// Element IDs of a referenced graph number the rows of its source tables, so a
// write first maps matched IDs to source keys and only then changes the tables,
// each by key. The source catalog commits the command as one change; for
// DuckLake that new snapshot is also the graph's new version.

bool GqlLoadReferencedWriteGraph(ClientContext &context, GqlTableGraphBinding &graph) {
	auto graph_name = GqlGetSelectedGraph(context);
	if (graph_name.empty() || !GqlTryLoadTableGraph(context, graph_name, graph) || graph.source_kind.empty()) {
		return false;
	}
	if (!StringUtil::CIEquals(graph.access_mode, "READ_WRITE")) {
		throw InvalidInputException("Graph '%s' is a read-only referenced graph; create it with ACCESS_MODE "
		                            "'READ_WRITE' or mutate its source tables with SQL",
		                            graph_name);
	}
	return true;
}

namespace {

struct ReferencedWriter {
	explicit ReferencedWriter(const GqlTableGraphBinding &graph, const string &prefix)
	    : vertices(graph.vertex.referenced_sources), edges(graph.edge.referenced_sources) {
		static atomic<uint64_t> next_command_id(0);
		command_id = prefix + to_string(next_command_id.fetch_add(1, std::memory_order_relaxed));
	}

	const vector<GqlReferencedSource> &vertices;
	const vector<GqlReferencedSource> &edges;
	string command_id;
	vector<unique_ptr<SQLStatement>> statements;
	vector<string> temporaries;

	void Add(const string &sql) {
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		for (auto &statement : parser.statements) {
			statements.push_back(std::move(statement));
		}
	}

	string Temporary(const string &suffix) {
		auto name = "_" + command_id + "_" + suffix;
		temporaries.push_back(name);
		return "temp.main." + GqlQuoteIdentifier(name);
	}

	//! A failing check that runs only when the query finds a row. It returns no rows to the client.
	void Reject(const string &from_where, const string &message) {
		Add("CREATE TEMP TABLE " + Temporary("check_" + to_string(temporaries.size())) + " AS SELECT error(" +
		    GqlQuoteLiteral(message) + ") FROM " + from_where + " LIMIT 1");
	}

	void Begin() {
		statements.push_back(QuietBeginControlStatement(command_id));
		statements.push_back(DropSnapshot(ControlSnapshotName(command_id)));
	}

	vector<unique_ptr<SQLStatement>> Finish() {
		vector<unique_ptr<SQLStatement>> result;
		for (auto &statement : statements) {
			result.push_back(std::move(statement));
		}
		statements.clear();
		for (const auto &name : temporaries) {
			result.push_back(DropSnapshot(name));
		}
		result.push_back(ControlStatement(command_id, false));
		result.push_back(ResultStatement());
		return result;
	}
};

} // namespace

static string ReferencedTable(const GqlReferencedSource &source) {
	return GqlQuoteIdentifier(source.catalog_name) + "." + GqlQuoteIdentifier(source.schema_name) + "." +
	       GqlQuoteIdentifier(source.table_name);
}

static string ReferencedName(const GqlReferencedSource &source) {
	return source.schema_name + "." + source.table_name;
}

static const string *ReferencedColumn(const GqlReferencedSource &source, const string &property) {
	for (const auto &entry : source.property_columns) {
		if (StringUtil::CIEquals(entry.first, property)) {
			return &entry.second;
		}
	}
	return nullptr;
}

static bool IsEndpointColumn(const GqlReferencedSource &source, const string &column) {
	return (!source.source_column.empty() && StringUtil::CIEquals(column, source.source_column)) ||
	       (!source.target_column.empty() && StringUtil::CIEquals(column, source.target_column));
}

static bool HasOwnKey(const GqlReferencedSource &source) {
	return !source.key_column.empty() && !IsEndpointColumn(source, source.key_column);
}

//! The property assigned to the source table's key column.
static string ReferencedKeyProperty(const GqlReferencedSource &source) {
	for (const auto &entry : source.property_columns) {
		if (StringUtil::CIEquals(entry.second, source.key_column)) {
			return entry.first;
		}
	}
	throw BinderException("GQL writes require the key column of %s to be mapped as a property", ReferencedName(source));
}

static const string &ReferencedPropertyColumn(const GqlReferencedSource &source, const string &property) {
	auto column = ReferencedColumn(source, property);
	if (!column) {
		throw BinderException("Property '%s' is not mapped for %s", property, ReferencedName(source));
	}
	if (IsEndpointColumn(source, *column)) {
		throw BinderException("Property '%s' of %s is an edge endpoint and is set from the edge's nodes", property,
		                      ReferencedName(source));
	}
	return *column;
}

static bool SameLabels(const vector<string> &left, const vector<string> &right) {
	case_insensitive_set_t left_set(left.begin(), left.end());
	case_insensitive_set_t right_set(right.begin(), right.end());
	if (left_set.size() != right_set.size()) {
		return false;
	}
	for (const auto &label : left_set) {
		if (!right_set.count(label)) {
			return false;
		}
	}
	return true;
}

static idx_t ReferencedVertexTable(const ReferencedWriter &writer, const vector<string> &labels) {
	for (idx_t index = 0; index < writer.vertices.size(); index++) {
		if (SameLabels(writer.vertices[index].labels, labels)) {
			return index;
		}
	}
	throw BinderException("No vertex table of the referenced graph has labels %s",
	                      StringUtil::Join(labels, labels.size(), ":", [](const string &label) { return label; }));
}

static string ReferencedEdgeType(const vector<string> &labels) {
	case_insensitive_set_t unique(labels.begin(), labels.end());
	if (unique.size() != 1) {
		throw BinderException("DuckGQL edge insertion requires exactly one edge type");
	}
	return *unique.begin();
}

static const GqlReferencedSource &ReferencedVertexById(const ReferencedWriter &writer, uint64_t element_table_id) {
	for (const auto &vertex : writer.vertices) {
		if (vertex.element_table_id == element_table_id) {
			return vertex;
		}
	}
	throw InternalException("Referenced edge endpoint names an unknown vertex table");
}

static void RejectExistingKey(ReferencedWriter &writer, const GqlReferencedSource &source, const string &key_sql) {
	writer.Reject(ReferencedTable(source) + " WHERE " + GqlQuoteIdentifier(source.key_column) + " = " + key_sql,
	              "GQL INSERT key already exists in " + ReferencedName(source));
}

vector<unique_ptr<SQLStatement>> GqlLowerReferencedInsert(const GqlTableGraphBinding &graph,
                                                          const GqlInsertStatement &input) {
	auto insert = NormalizeInsert(input);
	if (!insert.return_projections.empty()) {
		throw NotImplementedException("INSERT ... RETURN is not supported for referenced graphs");
	}
	ReferencedWriter writer(graph, "gql_referenced_insert_");
	writer.Begin();
	vector<string> inserts;
	vector<idx_t> vertex_tables;
	vector<string> vertex_keys;
	case_insensitive_set_t seen_keys;
	auto check_unique = [&](const GqlReferencedSource &source, const string &key_sql) {
		if (!seen_keys.insert(ReferencedTable(source) + "\x1f" + key_sql).second) {
			throw InvalidInputException("GQL INSERT creates two elements with the same key in %s",
			                            ReferencedName(source));
		}
		RejectExistingKey(writer, source, key_sql);
	};
	for (const auto &vertex : insert.vertices) {
		vector<string> labels;
		for (const auto &label : vertex.labels) {
			labels.push_back(label.value);
		}
		auto table_index = ReferencedVertexTable(writer, labels);
		const auto &source = writer.vertices[table_index];
		vector<string> columns, values;
		string key_sql;
		for (const auto &property : vertex.properties) {
			const auto &column = ReferencedPropertyColumn(source, property.name.value);
			auto value = InsertLiteralValue(property.value).ToSQLString();
			if (StringUtil::CIEquals(column, source.key_column)) {
				key_sql = value;
			}
			columns.push_back(GqlQuoteIdentifier(column));
			values.push_back(std::move(value));
		}
		if (!source.key_column.empty()) {
			if (key_sql.empty() || key_sql == "NULL") {
				throw InvalidInputException("GQL INSERT into %s requires property '%s'", ReferencedName(source),
				                            ReferencedKeyProperty(source));
			}
			check_unique(source, key_sql);
		}
		vertex_tables.push_back(table_index);
		vertex_keys.push_back(key_sql);
		inserts.push_back("INSERT INTO " + ReferencedTable(source) +
		                  (columns.empty() ? " DEFAULT VALUES"
		                                   : " (" + StringUtil::Join(columns, ", ") + ") VALUES (" +
		                                         StringUtil::Join(values, ", ") + ")"));
	}
	for (const auto &edge : insert.edges) {
		vector<string> labels;
		for (const auto &label : edge.labels) {
			labels.push_back(label.value);
		}
		auto type = ReferencedEdgeType(labels);
		const auto &source_vertex = writer.vertices[vertex_tables[edge.source_vertex]];
		const auto &target_vertex = writer.vertices[vertex_tables[edge.target_vertex]];
		const GqlReferencedSource *table = nullptr;
		for (const auto &candidate : writer.edges) {
			if (StringUtil::CIEquals(candidate.labels[0], type) &&
			    candidate.source_table_id == source_vertex.element_table_id &&
			    candidate.target_table_id == target_vertex.element_table_id) {
				table = &candidate;
				break;
			}
		}
		if (!table) {
			throw BinderException("No edge table of the referenced graph has type %s from %s to %s", type,
			                      ReferencedName(source_vertex), ReferencedName(target_vertex));
		}
		vector<string> columns {GqlQuoteIdentifier(table->source_column), GqlQuoteIdentifier(table->target_column)};
		vector<string> values {vertex_keys[edge.source_vertex], vertex_keys[edge.target_vertex]};
		string key_sql;
		for (const auto &property : edge.properties) {
			const auto &column = ReferencedPropertyColumn(*table, property.name.value);
			auto value = InsertLiteralValue(property.value).ToSQLString();
			if (StringUtil::CIEquals(column, table->key_column)) {
				key_sql = value;
			}
			columns.push_back(GqlQuoteIdentifier(column));
			values.push_back(std::move(value));
		}
		if (HasOwnKey(*table)) {
			if (key_sql.empty() || key_sql == "NULL") {
				throw InvalidInputException("GQL INSERT into %s requires property '%s'", ReferencedName(*table),
				                            ReferencedKeyProperty(*table));
			}
			check_unique(*table, key_sql);
		}
		inserts.push_back("INSERT INTO " + ReferencedTable(*table) + " (" + StringUtil::Join(columns, ", ") +
		                  ") VALUES (" + StringUtil::Join(values, ", ") + ")");
	}
	for (const auto &sql : inserts) {
		writer.Add(sql);
	}
	return writer.Finish();
}

//! Maps one ID column of a match table to the keys and row IDs of one source table.
static string ReferencedKeys(ReferencedWriter &writer, const string &matches, const string &id_column,
                             const GqlReferencedSource &source, const string &suffix, const string &value_column = "") {
	auto keys = writer.Temporary(suffix);
	writer.Add("CREATE TEMP TABLE " + keys + " AS SELECT DISTINCT gql_identity.gql_key, gql_identity.gql_rowid" +
	           (value_column.empty() ? string() : ", gql_match." + GqlQuoteIdentifier(value_column) + " AS gql_value") +
	           " FROM " + matches + " AS gql_match JOIN " + source.identity_sql + " AS gql_identity ON gql_match." +
	           GqlQuoteIdentifier(id_column) + " = gql_identity.__gql_id");
	return keys;
}

static string ReferencedRowFilter(const GqlReferencedSource &source, const string &keys) {
	if (source.key_column.empty()) {
		return "rowid IN (SELECT gql_rowid FROM " + keys + ")";
	}
	return GqlQuoteIdentifier(source.key_column) + " IN (SELECT gql_key FROM " + keys + ")";
}

static void ReferencedUpdate(ReferencedWriter &writer, const GqlReferencedSource &source, const string &keys,
                             const vector<string> &columns, bool from_value) {
	if (source.key_column.empty()) {
		writer.Reject(keys, "GQL SET and REMOVE require a key column on " + ReferencedName(source));
		return;
	}
	vector<string> assignments;
	for (const auto &column : columns) {
		assignments.push_back(GqlQuoteIdentifier(column) + " = " + (from_value ? "gql_keys.gql_value" : "NULL"));
	}
	writer.Add("UPDATE " + ReferencedTable(source) + " AS gql_target SET " + StringUtil::Join(assignments, ", ") +
	           " FROM " + keys + " AS gql_keys WHERE gql_target." + GqlQuoteIdentifier(source.key_column) +
	           " = gql_keys.gql_key");
}

vector<unique_ptr<SQLStatement>> GqlLowerReferencedMutation(const GqlTableGraphBinding &graph,
                                                            const vector<GqlLogicalPlan> &plans) {
	if (plans.empty() || plans[0].mutations.empty()) {
		throw InternalException("GQL mutation lowering requires a bound mutation");
	}
	const auto &mutations = plans[0].mutations;
	ReferencedWriter writer(graph, "gql_referenced_mutation_");
	writer.Begin();
	auto snapshot_name = "_" + writer.command_id + "_matches";
	writer.statements.push_back(CreateSnapshot(plans, snapshot_name));
	writer.temporaries.push_back(snapshot_name);
	auto matches = "temp.main." + GqlQuoteIdentifier(snapshot_name);
	// Every ID is mapped to a key before the first write renumbers the tables.
	vector<vector<string>> keys(mutations.size());
	for (idx_t index = 0; index < mutations.size(); index++) {
		const auto &mutation = mutations[index];
		switch (mutation.type) {
		case GqlMutationType::SET_LABEL:
		case GqlMutationType::REMOVE_LABEL:
			throw NotImplementedException("Labels of a referenced graph come from its tables and can't be changed");
		case GqlMutationType::SET_PROPERTIES:
			throw InternalException("Unexpanded GQL property-map mutation reached physical lowering");
		case GqlMutationType::MERGE_PROPERTIES:
			continue;
		default:
			break;
		}
		const auto &sources = mutation.binding_type.id == GqlTypeId::EDGE ? writer.edges : writer.vertices;
		for (idx_t table = 0; table < sources.size(); table++) {
			keys[index].push_back(ReferencedKeys(
			    writer, matches, TargetColumn(index), sources[table], "m" + to_string(index) + "_t" + to_string(table),
			    mutation.type == GqlMutationType::SET_PROPERTY ? ValueColumn(index) : string()));
		}
	}
	auto delete_program = mutations[0].type == GqlMutationType::DELETE_ELEMENT;
	if (delete_program) {
		// As for managed graphs: targeted edges first, then node constraints, then nodes.
		for (idx_t index = 0; index < mutations.size(); index++) {
			if (mutations[index].binding_type.id != GqlTypeId::EDGE) {
				continue;
			}
			for (idx_t table = 0; table < writer.edges.size(); table++) {
				writer.Add("DELETE FROM " + ReferencedTable(writer.edges[table]) + " WHERE " +
				           ReferencedRowFilter(writer.edges[table], keys[index][table]));
			}
		}
		for (idx_t index = 0; index < mutations.size(); index++) {
			const auto &mutation = mutations[index];
			if (mutation.binding_type.id != GqlTypeId::NODE) {
				continue;
			}
			for (idx_t table = 0; table < writer.vertices.size(); table++) {
				const auto &vertex = writer.vertices[table];
				for (const auto &edge : writer.edges) {
					vector<string> incident;
					auto vertex_keys = " IN (SELECT gql_key FROM " + keys[index][table] + ")";
					if (edge.source_table_id == vertex.element_table_id) {
						incident.push_back(GqlQuoteIdentifier(edge.source_column) + vertex_keys);
					}
					if (edge.target_table_id == vertex.element_table_id) {
						incident.push_back(GqlQuoteIdentifier(edge.target_column) + vertex_keys);
					}
					if (incident.empty()) {
						continue;
					}
					auto condition = StringUtil::Join(incident, " OR ");
					if (mutation.detach) {
						writer.Add("DELETE FROM " + ReferencedTable(edge) + " WHERE " + condition);
					} else {
						writer.Reject(ReferencedTable(edge) + " WHERE " + condition,
						              "GQL DELETE cannot remove a node with incident edges; use DETACH DELETE");
					}
				}
			}
		}
		for (idx_t index = 0; index < mutations.size(); index++) {
			if (mutations[index].binding_type.id != GqlTypeId::NODE) {
				continue;
			}
			for (idx_t table = 0; table < writer.vertices.size(); table++) {
				writer.Add("DELETE FROM " + ReferencedTable(writer.vertices[table]) + " WHERE " +
				           ReferencedRowFilter(writer.vertices[table], keys[index][table]));
			}
		}
		return writer.Finish();
	}
	for (idx_t index = 0; index < mutations.size(); index++) {
		const auto &mutation = mutations[index];
		if (mutation.type == GqlMutationType::DELETE_ELEMENT) {
			throw InternalException("GQL non-delete program contains a delete mutation");
		}
		if (keys[index].empty()) {
			continue;
		}
		const auto &sources = mutation.binding_type.id == GqlTypeId::EDGE ? writer.edges : writer.vertices;
		for (idx_t table = 0; table < sources.size(); table++) {
			const auto &source = sources[table];
			if (mutation.type == GqlMutationType::CLEAR_PROPERTIES) {
				vector<string> columns;
				for (const auto &entry : source.property_columns) {
					if (!StringUtil::CIEquals(entry.second, source.key_column) &&
					    !IsEndpointColumn(source, entry.second)) {
						columns.push_back(entry.second);
					}
				}
				if (!columns.empty()) {
					ReferencedUpdate(writer, source, keys[index][table], columns, false);
				}
				continue;
			}
			auto column = ReferencedColumn(source, mutation.name);
			if (!column) {
				writer.Reject(keys[index][table],
				              "Property '" + mutation.name + "' is not mapped for " + ReferencedName(source));
				continue;
			}
			if (StringUtil::CIEquals(*column, source.key_column) || IsEndpointColumn(source, *column)) {
				writer.Reject(keys[index][table], "Property '" + mutation.name + "' identifies elements of " +
				                                      ReferencedName(source) + " and can't be changed");
				continue;
			}
			ReferencedUpdate(writer, source, keys[index][table], {*column},
			                 mutation.type == GqlMutationType::SET_PROPERTY);
		}
	}
	return writer.Finish();
}

vector<unique_ptr<SQLStatement>> GqlLowerReferencedMatchInsert(const GqlTableGraphBinding &graph,
                                                               const vector<GqlLogicalPlan> &plans) {
	if (plans.empty() || !plans[0].insertion) {
		throw InternalException("GQL MATCH INSERT lowering requires a bound insertion");
	}
	const auto &insert = *plans[0].insertion;
	ReferencedWriter writer(graph, "gql_referenced_match_insert_");
	writer.Begin();
	auto snapshot_name = "_" + writer.command_id + "_snapshot";
	writer.statements.push_back(CreateSnapshot(plans, snapshot_name));
	writer.temporaries.push_back(snapshot_name);
	// Endpoint keys per vertex: a matched vertex may be in any vertex table, a new one in its label's table.
	vector<unordered_map<uint64_t, string>> endpoint_keys(insert.vertices.size());
	unordered_map<idx_t, idx_t> created;
	string select = "SELECT gql_match.*";
	string joins;
	for (idx_t index = 0; index < insert.vertices.size(); index++) {
		const auto &vertex = insert.vertices[index];
		if (!vertex.existing) {
			continue;
		}
		for (idx_t table = 0; table < writer.vertices.size(); table++) {
			const auto &source = writer.vertices[table];
			auto alias = "gql_identity_" + to_string(index) + "_" + to_string(table);
			auto column = "gql_vertex_key_" + to_string(index) + "_" + to_string(table);
			select += ", " + alias + ".gql_key AS " + GqlQuoteIdentifier(column);
			joins += " LEFT JOIN " + source.identity_sql + " AS " + alias + " ON gql_match." +
			         GqlQuoteIdentifier(vertex.existing_id_column) + " = " + alias + ".__gql_id";
			endpoint_keys[index][source.element_table_id] = "gql_rows." + GqlQuoteIdentifier(column);
		}
	}
	auto rows = writer.Temporary("rows");
	writer.Add("CREATE TEMP TABLE " + rows + " AS " + select + " FROM temp.main." + GqlQuoteIdentifier(snapshot_name) +
	           " AS gql_match" + joins);
	auto rows_from = rows + " AS gql_rows";
	vector<string> inserts;
	auto add_insert = [&](const GqlReferencedSource &source, vector<string> columns, vector<string> values,
	                      const vector<GqlBoundInsertProperty> &properties, const string &where) {
		string key;
		for (const auto &property : properties) {
			const auto &column = ReferencedPropertyColumn(source, property.name);
			auto value = "gql_rows." + GqlQuoteIdentifier(property.value_column);
			if (StringUtil::CIEquals(column, source.key_column)) {
				key = value;
			}
			columns.push_back(GqlQuoteIdentifier(column));
			values.push_back(std::move(value));
		}
		auto filter = where.empty() ? string() : " WHERE " + where;
		if (HasOwnKey(source)) {
			if (key.empty()) {
				throw InvalidInputException("GQL INSERT into %s requires property '%s'", ReferencedName(source),
				                            ReferencedKeyProperty(source));
			}
			auto key_column = GqlQuoteIdentifier(source.key_column);
			writer.Reject(rows_from + (where.empty() ? " WHERE " : filter + " AND ") + key + " IS NULL",
			              "GQL INSERT into " + ReferencedName(source) + " requires property '" +
			                  ReferencedKeyProperty(source) + "'");
			writer.Reject("(SELECT " + key + " AS gql_key FROM " + rows_from + filter +
			                  ") AS gql_new WHERE gql_new.gql_key IN " + "(SELECT " + key_column + " FROM " +
			                  ReferencedTable(source) + ") OR (SELECT count(*) FROM " + rows_from + filter +
			                  (where.empty() ? " WHERE " : " AND ") + key + " = gql_new.gql_key) > 1",
			              "GQL INSERT key already exists in " + ReferencedName(source));
		}
		inserts.push_back("INSERT INTO " + ReferencedTable(source) + " (" + StringUtil::Join(columns, ", ") +
		                  ") SELECT " + StringUtil::Join(values, ", ") + " FROM " + rows_from + filter);
		return key;
	};
	for (idx_t index = 0; index < insert.vertices.size(); index++) {
		const auto &vertex = insert.vertices[index];
		if (vertex.existing) {
			continue;
		}
		if (!vertex.create) {
			// A repeated variable shares the first occurrence's vertex.
			endpoint_keys[index] = endpoint_keys[created.at(vertex.allocation_index)];
			continue;
		}
		created[vertex.allocation_index] = index;
		const auto &source = writer.vertices[ReferencedVertexTable(writer, vertex.labels)];
		if (source.key_column.empty()) {
			if (vertex.properties.empty()) {
				throw NotImplementedException("GQL INSERT into %s requires at least one property",
				                              ReferencedName(source));
			}
		}
		auto key = add_insert(source, {}, {}, vertex.properties, "");
		if (!source.key_column.empty()) {
			endpoint_keys[index][source.element_table_id] = key;
		}
	}
	for (const auto &edge : insert.edges) {
		auto type = ReferencedEdgeType(edge.labels);
		vector<string> covered;
		for (const auto &table : writer.edges) {
			if (!StringUtil::CIEquals(table.labels[0], type)) {
				continue;
			}
			auto source_key = endpoint_keys[edge.source_vertex].find(table.source_table_id);
			auto target_key = endpoint_keys[edge.target_vertex].find(table.target_table_id);
			if (source_key == endpoint_keys[edge.source_vertex].end() ||
			    target_key == endpoint_keys[edge.target_vertex].end()) {
				continue;
			}
			auto where = source_key->second + " IS NOT NULL AND " + target_key->second + " IS NOT NULL";
			covered.push_back("(" + where + ")");
			add_insert(table, {GqlQuoteIdentifier(table.source_column), GqlQuoteIdentifier(table.target_column)},
			           {source_key->second, target_key->second}, edge.properties, where);
		}
		writer.Reject(rows_from +
		                  (covered.empty() ? string() : " WHERE NOT (" + StringUtil::Join(covered, " OR ") + ")"),
		              "No edge table of the referenced graph has type " + type + " between these nodes");
	}
	for (const auto &sql : inserts) {
		writer.Add(sql);
	}
	return writer.Finish();
}

bool GqlLoadPartitionedWriteGraph(ClientContext &context, GqlTableGraphBinding &graph) {
	auto name = GqlGetSelectedGraph(context);
	if (name.empty() || !GqlTryLoadTableGraph(context, name, graph)) {
		return false;
	}
	return StringUtil::CIEquals(graph.vertex.ownership, "MANAGED") && graph.vertex.IsPartitionedManaged();
}

namespace {

struct PartitionedWriter {
	uint64_t graph_id;
	string command_id;
	vector<unique_ptr<SQLStatement>> statements;
	vector<string> temporaries;

	PartitionedWriter(uint64_t graph_id_p, const char *prefix) : graph_id(graph_id_p) {
		static atomic<uint64_t> next_id(0);
		command_id = string(prefix) + to_string(next_id.fetch_add(1, std::memory_order_relaxed));
	}

	void Add(const string &sql) {
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(sql);
		for (auto &statement : parser.statements) {
			statements.push_back(std::move(statement));
		}
	}

	string Temporary(const string &suffix) {
		auto name = "_" + command_id + "_" + suffix;
		temporaries.push_back(name);
		return "temp.main." + GqlQuoteIdentifier(name);
	}

	void Reject(const string &from_where, const string &message) {
		Add("CREATE TEMP TABLE " + Temporary("check_" + to_string(temporaries.size())) + " AS SELECT error(" +
		    GqlQuoteLiteral(message) + ") FROM " + from_where + " LIMIT 1");
	}

	void Begin() {
		statements.push_back(QuietBeginControlStatement(command_id));
		statements.push_back(DropSnapshot(ControlSnapshotName(command_id)));
	}

	vector<unique_ptr<SQLStatement>> Finish(unique_ptr<SQLStatement> final_result = nullptr,
	                                        const string &version_snapshot = "", bool bump_version = true) {
		vector<unique_ptr<SQLStatement>> result;
		for (auto &statement : statements) {
			result.push_back(std::move(statement));
		}
		statements.clear();
		if (bump_version) {
			if (!version_snapshot.empty()) {
				result.push_back(UpdateGraphVersion(version_snapshot));
			} else {
				result.push_back(UpdateGraphVersionAlways());
			}
		}
		if (final_result) {
			result.push_back(std::move(final_result));
			for (const auto &name : temporaries) {
				result.push_back(DropSnapshot(name));
			}
			result.push_back(ControlStatement(command_id, false));
			return result;
		}
		for (const auto &name : temporaries) {
			result.push_back(DropSnapshot(name));
		}
		result.push_back(ControlStatement(command_id, false));
		result.push_back(ResultStatement());
		return result;
	}
};

} // namespace

static string PartitionTable(const GqlManagedPartition &part) {
	return GqlQuoteIdentifier(part.catalog_name) + "." + GqlQuoteIdentifier(part.schema_name) + "." +
	       GqlQuoteIdentifier(part.table_name);
}

static const string *PartitionColumn(const GqlManagedPartition &part, const string &property) {
	for (const auto &entry : part.property_columns) {
		if (StringUtil::CIEquals(entry.first, property)) {
			return &entry.second;
		}
	}
	return nullptr;
}

static bool LabelsMatchExactSet(const vector<string> &a, const vector<string> &b) {
	case_insensitive_set_t set_a(a.begin(), a.end());
	case_insensitive_set_t set_b(b.begin(), b.end());
	if (set_a.size() != set_b.size()) {
		return false;
	}
	for (const auto &label : set_a) {
		if (set_b.find(label) == set_b.end()) {
			return false;
		}
	}
	return true;
}

static const GqlManagedPartition &FindExactVertexPartition(const GqlTableGraphBinding &graph,
                                                           const vector<string> &labels) {
	for (const auto &part : graph.vertex.managed_partitions) {
		if (LabelsMatchExactSet(part.static_labels, labels)) {
			return part;
		}
	}
	throw InvalidInputException("CHECK constraint failed: no vertex partition matches labels [%s]",
	                            StringUtil::Join(labels, ", "));
}

static const GqlManagedPartition &FindExactEdgePartition(const GqlTableGraphBinding &graph,
                                                         const vector<string> &labels, uint64_t source_table_id = 0,
                                                         uint64_t target_table_id = 0) {
	if (labels.size() != 1) {
		throw InvalidInputException("GQL INSERT edge requires exactly one relationship type");
	}
	const GqlManagedPartition *fallback = nullptr;
	for (const auto &part : graph.edge.managed_partitions) {
		if (part.static_labels.size() == 1 && StringUtil::CIEquals(part.static_labels[0], labels[0])) {
			if (source_table_id != 0 && target_table_id != 0 && part.source_table_id == source_table_id &&
			    part.target_table_id == target_table_id) {
				return part;
			}
			if (!fallback) {
				fallback = &part;
			}
		}
	}
	if (fallback) {
		return *fallback;
	}
	throw InvalidInputException("CHECK constraint failed: no edge partition matches type '%s'", labels[0]);
}

static string PartitionNextIdExpr(const GqlManagedPartition &part, const string &fallback_seq_name) {
	return "gql_next_partition_id(" + GqlQuoteLiteral(part.table_name + "_seq") + ", " +
	       GqlQuoteLiteral(fallback_seq_name) + ")";
}

struct BindingLabelInfo {
	bool seen_required = false;
	bool seen_optional = false;
	unordered_set<idx_t> optional_stages;
	vector<string> required_labels;
	vector<string> optional_labels;
};

static void CollectBindingLabelsFromOperator(const GqlLogicalOperator &op, idx_t binding_index, bool inside_optional,
                                             idx_t current_optional_stage, BindingLabelInfo &info) {
	if (op.child) {
		CollectBindingLabelsFromOperator(*op.child, binding_index, inside_optional, current_optional_stage, info);
	}
	switch (op.type) {
	case GqlLogicalOperatorType::MATCH: {
		const auto &match = op.Cast<GqlLogicalMatch>();
		for (const auto &pattern : match.patterns) {
			const bool pat_opt = inside_optional || pattern.optional;
			const idx_t stage = inside_optional ? current_optional_stage : pattern.optional_stage;
			for (const auto &elem : pattern.elements) {
				if (elem.binding_index != binding_index) {
					continue;
				}
				if (pat_opt) {
					info.seen_optional = true;
					info.optional_stages.insert(stage);
					for (const auto &lbl : elem.labels) {
						info.optional_labels.push_back(lbl);
					}
				} else {
					info.seen_required = true;
					for (const auto &lbl : elem.labels) {
						info.required_labels.push_back(lbl);
					}
				}
			}
		}
		break;
	}
	case GqlLogicalOperatorType::INNER_APPLY: {
		const auto &apply = op.Cast<GqlLogicalInnerApply>();
		if (apply.right) {
			CollectBindingLabelsFromOperator(*apply.right, binding_index, inside_optional, current_optional_stage,
			                                 info);
		}
		break;
	}
	case GqlLogicalOperatorType::LEFT_APPLY: {
		const auto &apply = op.Cast<GqlLogicalLeftApply>();
		if (apply.right) {
			CollectBindingLabelsFromOperator(*apply.right, binding_index, true, apply.optional_stage, info);
		}
		break;
	}
	default:
		break;
	}
}

static vector<const GqlManagedPartition *> PrunedPartitionsForBinding(const vector<GqlLogicalPlan> &plans,
                                                                      const GqlElementTableBinding &table,
                                                                      idx_t binding_index) {
	vector<const GqlManagedPartition *> all_parts;
	all_parts.reserve(table.managed_partitions.size());
	for (const auto &p : table.managed_partitions) {
		all_parts.push_back(&p);
	}
	if (binding_index == DConstants::INVALID_INDEX || plans.empty()) {
		return all_parts;
	}
	unordered_set<uint64_t> matched_tids;
	for (const auto &plan : plans) {
		if (!plan.root) {
			return all_parts;
		}
		BindingLabelInfo info;
		CollectBindingLabelsFromOperator(*plan.root, binding_index, false, 0, info);
		vector<string> effective_labels;
		if (info.seen_required) {
			effective_labels = info.required_labels;
		} else if (info.seen_optional && info.optional_stages.size() == 1) {
			effective_labels = info.optional_labels;
		} else {
			return all_parts;
		}
		auto branch_parts = table.MatchingManagedPartitions(StringUtil::Join(effective_labels, ";"));
		for (const auto *part : branch_parts) {
			matched_tids.insert(part->element_table_id);
		}
	}
	vector<const GqlManagedPartition *> result;
	result.reserve(matched_tids.size());
	for (const auto &p : table.managed_partitions) {
		if (matched_tids.count(p.element_table_id) > 0) {
			result.push_back(&p);
		}
	}
	return result;
}

vector<unique_ptr<SQLStatement>> GqlLowerPartitionedInsert(const GqlTableGraphBinding &graph,
                                                           const GqlInsertStatement &input) {
	auto insert = NormalizeInsert(input);
	PartitionedWriter writer(graph.graph_id, "gql_part_insert_");
	writer.Begin();

	const auto v_fallback = "graph_" + to_string(graph.graph_id) + "_vertex_id_seq";
	const auto e_fallback = "graph_" + to_string(graph.graph_id) + "_edge_id_seq";

	vector<const GqlManagedPartition *> vertex_parts;
	vertex_parts.reserve(insert.vertices.size());
	for (idx_t i = 0; i < insert.vertices.size(); i++) {
		vector<string> labels;
		for (const auto &l : insert.vertices[i].labels) {
			labels.push_back(l.value);
		}
		vertex_parts.push_back(&FindExactVertexPartition(graph, labels));
	}

	vector<const GqlManagedPartition *> edge_parts;
	edge_parts.reserve(insert.edges.size());
	for (idx_t i = 0; i < insert.edges.size(); i++) {
		const auto &edge = insert.edges[i];
		vector<string> labels;
		for (const auto &l : edge.labels) {
			labels.push_back(l.value);
		}
		const auto &src_part = *vertex_parts[edge.source_vertex];
		const auto &dst_part = *vertex_parts[edge.target_vertex];
		edge_parts.push_back(&FindExactEdgePartition(graph, labels, src_part.element_table_id, dst_part.element_table_id));
	}

	vector<string> id_projections;
	id_projections.reserve(insert.vertices.size() + insert.edges.size());
	for (idx_t i = 0; i < insert.vertices.size(); i++) {
		id_projections.push_back(PartitionNextIdExpr(*vertex_parts[i], v_fallback) + " AS v" + to_string(i));
	}
	for (idx_t i = 0; i < insert.edges.size(); i++) {
		id_projections.push_back(PartitionNextIdExpr(*edge_parts[i], e_fallback) + " AS e" + to_string(i));
	}
	auto ids_table = writer.Temporary("ids");
	writer.Add("CREATE TEMP TABLE " + ids_table + " AS SELECT " + StringUtil::Join(id_projections, ", "));

	for (idx_t i = 0; i < insert.vertices.size(); i++) {
		const auto &vertex = insert.vertices[i];
		const auto &part = *vertex_parts[i];

		vector<string> cols {GqlQuoteIdentifier(part.key_column)};
		vector<string> vals {"ids.v" + to_string(i)};
		for (const auto &prop : vertex.properties) {
			auto *col = PartitionColumn(part, prop.name.value);
			if (!col) {
				throw BinderException("Property '%s' is not mapped for vertex partition %s.%s", prop.name.value,
				                      part.schema_name, part.table_name);
			}
			cols.push_back(GqlQuoteIdentifier(*col));
			vals.push_back(InsertLiteralValue(prop.value).ToSQLString());
		}
		writer.Add("INSERT INTO " + PartitionTable(part) + " (" + StringUtil::Join(cols, ", ") + ") SELECT " +
		           StringUtil::Join(vals, ", ") + " FROM " + ids_table + " AS ids");
	}

	vector<string> edge_columns;
	vector<string> edge_labels[2];
	for (idx_t i = 0; i < insert.edges.size(); i++) {
		const auto &edge = insert.edges[i];
		const auto &part = *edge_parts[i];

		vector<string> cols {GqlQuoteIdentifier(part.key_column), GqlQuoteIdentifier(part.source_column),
		                     GqlQuoteIdentifier(part.target_column)};
		vector<string> vals {"ids.e" + to_string(i), "ids.v" + to_string(edge.source_vertex),
		                     "ids.v" + to_string(edge.target_vertex)};
		for (const auto &prop : edge.properties) {
			auto *col = PartitionColumn(part, prop.name.value);
			if (!col) {
				throw BinderException("Property '%s' is not mapped for edge partition %s.%s", prop.name.value,
				                      part.schema_name, part.table_name);
			}
			cols.push_back(GqlQuoteIdentifier(*col));
			vals.push_back(InsertLiteralValue(prop.value).ToSQLString());
		}
		writer.Add("INSERT INTO " + PartitionTable(part) + " (" + StringUtil::Join(cols, ", ") + ") SELECT " +
		           StringUtil::Join(vals, ", ") + " FROM " + ids_table + " AS ids");
		edge_columns.push_back("e" + to_string(i));
		for (const auto &label : edge.labels) {
			edge_labels[edge.undirected ? 0 : 1].push_back(label.value);
		}
	}
	CheckEdgeEndpoints(writer.statements, "_" + writer.command_id + "_ids", edge_columns, {}, edge_labels[0],
	                   edge_labels[1]);

	if (!insert.return_projections.empty()) {
		vector<string> select_items;
		string from_joins = ids_table + " AS ids";
		for (idx_t p = 0; p < insert.return_projections.size(); p++) {
			const auto &proj = insert.return_projections[p];
			auto alias = "ret_" + to_string(p);
			if (proj.element_type == GqlPatternElementType::VERTEX) {
				const auto &part = *vertex_parts[proj.element_index];
				from_joins += " JOIN " + PartitionTable(part) + " AS " + alias + " ON " + alias + "." +
				              GqlQuoteIdentifier(part.key_column) + " = ids.v" + to_string(proj.element_index);
				vector<string> fields {"\"vertex_id\" := " + alias + "." + GqlQuoteIdentifier(part.key_column),
				                       "\"__gql_labels\" := " + GqlQuoteLiteral(StringUtil::Join(part.static_labels, ";"))};
				vector<pair<string, string>> sorted_props(part.property_columns.begin(), part.property_columns.end());
				std::sort(sorted_props.begin(), sorted_props.end());
				for (const auto &entry : sorted_props) {
					fields.push_back(GqlQuoteIdentifier(entry.first) + " := " + alias + "." +
					                 GqlQuoteIdentifier(entry.second));
				}
				select_items.push_back("struct_pack(" + StringUtil::Join(fields, ", ") + ") AS " +
				                       GqlQuoteIdentifier(proj.name));
			} else {
				const auto &part = *edge_parts[proj.element_index];
				from_joins += " JOIN " + PartitionTable(part) + " AS " + alias + " ON " + alias + "." +
				              GqlQuoteIdentifier(part.key_column) + " = ids.e" + to_string(proj.element_index);
				auto etype = part.static_labels.empty() ? string() : part.static_labels[0];
				vector<string> fields {"\"edge_id\" := " + alias + "." + GqlQuoteIdentifier(part.key_column),
				                       "\"__gql_type\" := " + GqlQuoteLiteral(etype),
				                       "\"__gql_source\" := " + alias + "." + GqlQuoteIdentifier(part.source_column),
				                       "\"__gql_target\" := " + alias + "." + GqlQuoteIdentifier(part.target_column)};
				vector<pair<string, string>> sorted_props(part.property_columns.begin(), part.property_columns.end());
				std::sort(sorted_props.begin(), sorted_props.end());
				for (const auto &entry : sorted_props) {
					fields.push_back(GqlQuoteIdentifier(entry.first) + " := " + alias + "." +
					                 GqlQuoteIdentifier(entry.second));
				}
				select_items.push_back("struct_pack(" + StringUtil::Join(fields, ", ") + ") AS " +
				                       GqlQuoteIdentifier(proj.name));
			}
		}
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery("SELECT " + StringUtil::Join(select_items, ", ") + " FROM " + from_joins);
		return writer.Finish(std::move(parser.statements[0]));
	}
	return writer.Finish();
}

vector<unique_ptr<SQLStatement>> GqlLowerPartitionedMatchInsert(const GqlTableGraphBinding &graph,
                                                                const vector<GqlLogicalPlan> &plans) {
	if (plans.empty() || !plans[0].insertion) {
		throw InternalException("GQL MATCH INSERT lowering requires a bound insertion");
	}
	const auto &insert = *plans[0].insertion;
	PartitionedWriter writer(graph.graph_id, "gql_part_match_insert_");
	writer.Begin();

	auto snapshot_name = "_" + writer.command_id + "_snapshot";
	writer.statements.push_back(CreateSnapshot(plans, snapshot_name));
	writer.temporaries.push_back(snapshot_name);

	const auto v_fallback = "graph_" + to_string(graph.graph_id) + "_vertex_id_seq";
	const auto e_fallback = "graph_" + to_string(graph.graph_id) + "_edge_id_seq";

	vector<const GqlManagedPartition *> new_vertex_parts(insert.vertices.size(), nullptr);
	vector<uint64_t> vertex_tids(insert.vertices.size(), 0);
	for (idx_t i = 0; i < insert.vertices.size(); i++) {
		const auto &v = insert.vertices[i];
		if (!v.existing) {
			const auto &part = FindExactVertexPartition(graph, v.labels);
			new_vertex_parts[i] = &part;
			vertex_tids[i] = part.element_table_id;
		} else {
			auto matched = PrunedPartitionsForBinding(plans, graph.vertex, v.binding_index);
			if (matched.size() == 1) {
				vertex_tids[i] = matched[0]->element_table_id;
			}
		}
	}

	vector<const GqlManagedPartition *> edge_parts;
	edge_parts.reserve(insert.edges.size());
	for (idx_t i = 0; i < insert.edges.size(); i++) {
		const auto &e = insert.edges[i];
		const uint64_t src_tid = e.source_vertex < vertex_tids.size() ? vertex_tids[e.source_vertex] : 0;
		const uint64_t dst_tid = e.target_vertex < vertex_tids.size() ? vertex_tids[e.target_vertex] : 0;
		edge_parts.push_back(&FindExactEdgePartition(graph, e.labels, src_tid, dst_tid));
	}

	string select = "SELECT gql_match.*";
	vector<string> vertex_id_exprs(insert.vertices.size());
	for (idx_t i = 0; i < insert.vertices.size(); i++) {
		const auto &v = insert.vertices[i];
		if (v.existing) {
			vertex_id_exprs[i] = "gql_rows." + GqlQuoteIdentifier(v.existing_id_column);
		} else {
			auto col = "__gql_new_v_" + to_string(i);
			select += ", " + PartitionNextIdExpr(*new_vertex_parts[i], v_fallback) + " AS " + GqlQuoteIdentifier(col);
			vertex_id_exprs[i] = "gql_rows." + GqlQuoteIdentifier(col);
		}
	}
	vector<string> edge_id_exprs(insert.edges.size());
	for (idx_t i = 0; i < insert.edges.size(); i++) {
		auto col = "__gql_new_e_" + to_string(i);
		select += ", " + PartitionNextIdExpr(*edge_parts[i], e_fallback) + " AS " + GqlQuoteIdentifier(col);
		edge_id_exprs[i] = "gql_rows." + GqlQuoteIdentifier(col);
	}
	auto rows_table = writer.Temporary("rows");
	writer.Add("CREATE TEMP TABLE " + rows_table + " AS " + select + " FROM temp.main." +
	           GqlQuoteIdentifier(snapshot_name) + " AS gql_match");

	for (idx_t i = 0; i < insert.vertices.size(); i++) {
		const auto &v = insert.vertices[i];
		if (v.existing) {
			continue;
		}
		const auto &part = *new_vertex_parts[i];
		vector<string> cols {GqlQuoteIdentifier(part.key_column)};
		vector<string> vals {vertex_id_exprs[i]};
		for (const auto &prop : v.properties) {
			auto *col = PartitionColumn(part, prop.name);
			if (!col) {
				throw BinderException("Property '%s' is not mapped for vertex partition %s.%s", prop.name,
				                      part.schema_name, part.table_name);
			}
			cols.push_back(GqlQuoteIdentifier(*col));
			vals.push_back("gql_rows." + GqlQuoteIdentifier(prop.value_column));
		}
		writer.Add("INSERT INTO " + PartitionTable(part) + " (" + StringUtil::Join(cols, ", ") + ") SELECT " +
		           StringUtil::Join(vals, ", ") + " FROM " + rows_table + " AS gql_rows");
	}

	vector<string> edge_columns;
	vector<string> edge_labels[2];
	for (idx_t i = 0; i < insert.edges.size(); i++) {
		const auto &e = insert.edges[i];
		const auto &part = *edge_parts[i];
		vector<string> cols {GqlQuoteIdentifier(part.key_column), GqlQuoteIdentifier(part.source_column),
		                     GqlQuoteIdentifier(part.target_column)};
		vector<string> vals {edge_id_exprs[i], vertex_id_exprs[e.source_vertex], vertex_id_exprs[e.target_vertex]};
		for (const auto &prop : e.properties) {
			auto *col = PartitionColumn(part, prop.name);
			if (!col) {
				throw BinderException("Property '%s' is not mapped for edge partition %s.%s", prop.name,
				                      part.schema_name, part.table_name);
			}
			cols.push_back(GqlQuoteIdentifier(*col));
			vals.push_back("gql_rows." + GqlQuoteIdentifier(prop.value_column));
		}
		writer.Add("INSERT INTO " + PartitionTable(part) + " (" + StringUtil::Join(cols, ", ") + ") SELECT " +
		           StringUtil::Join(vals, ", ") + " FROM " + rows_table + " AS gql_rows");
		edge_columns.push_back("__gql_new_e_" + to_string(i));
		for (const auto &label : e.labels) {
			edge_labels[e.undirected ? 0 : 1].push_back(label);
		}
	}
	CheckEdgeEndpoints(writer.statements, "_" + writer.command_id + "_rows", edge_columns, {}, edge_labels[0],
	                   edge_labels[1]);

	return writer.Finish();
}

vector<unique_ptr<SQLStatement>> GqlLowerPartitionedMutation(const GqlTableGraphBinding &graph,
                                                             const vector<GqlLogicalPlan> &plans) {
	if (plans.empty() || plans[0].mutations.empty()) {
		throw InternalException("GQL mutation lowering requires a bound mutation");
	}
	const auto &mutations = plans[0].mutations;
	PartitionedWriter writer(graph.graph_id, "gql_part_mutation_");
	writer.Begin();
	auto snapshot_name = "_" + writer.command_id + "_matches";
	writer.statements.push_back(CreateSnapshot(plans, snapshot_name));
	writer.temporaries.push_back(snapshot_name);
	auto matches = "temp.main." + GqlQuoteIdentifier(snapshot_name);

	const bool delete_program = mutations[0].type == GqlMutationType::DELETE_ELEMENT;
	if (delete_program) {
		// 1. Delete targeted edges first (pruned to partitions matching each binding's static labels).
		for (idx_t index = 0; index < mutations.size(); index++) {
			if (mutations[index].binding_type.id != GqlTypeId::EDGE) {
				continue;
			}
			auto target_col = GqlQuoteIdentifier(TargetColumn(index));
			auto edge_parts = PrunedPartitionsForBinding(plans, graph.edge, mutations[index].binding_index);
			for (const auto *ep : edge_parts) {
				writer.Add("DELETE FROM " + PartitionTable(*ep) + " WHERE " + GqlQuoteIdentifier(ep->key_column) +
				           " IN (SELECT " + target_col + " FROM " + matches + ")");
			}
		}
		// 2. Check or detach incident edges of targeted nodes (pruned by endpoint source_table_id / target_table_id).
		for (idx_t index = 0; index < mutations.size(); index++) {
			const auto &mutation = mutations[index];
			if (mutation.binding_type.id != GqlTypeId::NODE) {
				continue;
			}
			auto target_col = GqlQuoteIdentifier(TargetColumn(index));
			auto node_parts = PrunedPartitionsForBinding(plans, graph.vertex, mutation.binding_index);
			unordered_set<uint64_t> node_tids;
			for (const auto *vp : node_parts) {
				node_tids.insert(vp->element_table_id);
			}
			for (const auto &ep : graph.edge.managed_partitions) {
				const bool can_be_src = ep.source_table_id == 0 || node_tids.count(ep.source_table_id) > 0;
				const bool can_be_dst = ep.target_table_id == 0 || node_tids.count(ep.target_table_id) > 0;
				if (!can_be_src && !can_be_dst) {
					continue;
				}
				string cond;
				if (can_be_src && can_be_dst) {
					cond = GqlQuoteIdentifier(ep.source_column) + " IN (SELECT " + target_col + " FROM " + matches +
					       ") OR " + GqlQuoteIdentifier(ep.target_column) + " IN (SELECT " + target_col + " FROM " +
					       matches + ")";
				} else if (can_be_src) {
					cond = GqlQuoteIdentifier(ep.source_column) + " IN (SELECT " + target_col + " FROM " + matches +
					       ")";
				} else {
					cond = GqlQuoteIdentifier(ep.target_column) + " IN (SELECT " + target_col + " FROM " + matches +
					       ")";
				}
				if (mutation.detach) {
					writer.Add("DELETE FROM " + PartitionTable(ep) + " WHERE " + cond);
				} else {
					writer.Reject(PartitionTable(ep) + " WHERE " + cond,
					              "GQL DELETE cannot remove a node with incident edges; use DETACH DELETE");
				}
			}
		}
		// 3. Delete targeted nodes (pruned to partitions matching each binding's static labels).
		for (idx_t index = 0; index < mutations.size(); index++) {
			if (mutations[index].binding_type.id != GqlTypeId::NODE) {
				continue;
			}
			auto target_col = GqlQuoteIdentifier(TargetColumn(index));
			auto node_parts = PrunedPartitionsForBinding(plans, graph.vertex, mutations[index].binding_index);
			for (const auto *vp : node_parts) {
				writer.Add("DELETE FROM " + PartitionTable(*vp) + " WHERE " + GqlQuoteIdentifier(vp->key_column) +
				           " IN (SELECT " + target_col + " FROM " + matches + ")");
			}
			if (graph.vertex.has_dynamic_labels) {
				writer.Add("DELETE FROM gql_internal.graph_dynamic_labels WHERE graph_id = " +
				           to_string(graph.graph_id) + " AND vertex_id IN (SELECT " + target_col + " FROM " + matches +
				           ")");
			}
		}
		return writer.Finish();
	}

	for (idx_t index = 0; index < mutations.size(); index++) {
		const auto &mutation = mutations[index];
		switch (mutation.type) {
		case GqlMutationType::SET_LABEL:
		case GqlMutationType::REMOVE_LABEL: {
			if (mutation.binding_type.id != GqlTypeId::NODE) {
				throw NotImplementedException("Edge types of a partitioned managed graph are fixed by their tables");
			}
			auto target_col = GqlQuoteIdentifier(TargetColumn(index));
			const uint8_t op = mutation.type == GqlMutationType::SET_LABEL ? 1 : 0;
			writer.Add("INSERT OR REPLACE INTO gql_internal.graph_dynamic_labels (graph_id, vertex_id, label, op) "
			           "SELECT DISTINCT " +
			           to_string(graph.graph_id) + "::UBIGINT, " + target_col + ", " + GqlQuoteLiteral(mutation.name) +
			           ", " + to_string(op) + "::UTINYINT FROM " + matches + " WHERE " + target_col + " IS NOT NULL");
			continue;
		}
		case GqlMutationType::SET_PROPERTIES:
			throw InternalException("Unexpanded GQL property-map mutation reached physical lowering");
		case GqlMutationType::MERGE_PROPERTIES:
			continue;
		case GqlMutationType::DELETE_ELEMENT:
			throw InternalException("GQL non-delete program contains a delete mutation");
		default:
			break;
		}
		const auto &table = mutation.binding_type.id == GqlTypeId::EDGE ? graph.edge : graph.vertex;
		auto target_parts = PrunedPartitionsForBinding(plans, table, mutation.binding_index);
		auto target_col = GqlQuoteIdentifier(TargetColumn(index));
		for (const auto *part_ptr : target_parts) {
			const auto &part = *part_ptr;
			if (mutation.type == GqlMutationType::CLEAR_PROPERTIES) {
				vector<string> assignments;
				for (const auto &entry : part.property_columns) {
					assignments.push_back(GqlQuoteIdentifier(entry.second) + " = NULL");
				}
				if (!assignments.empty()) {
					writer.Add("UPDATE " + PartitionTable(part) + " AS gql_t SET " +
					           StringUtil::Join(assignments, ", ") + " FROM " + matches + " AS gql_s WHERE gql_t." +
					           GqlQuoteIdentifier(part.key_column) + " = gql_s." + target_col);
				}
				continue;
			}
			auto *col = PartitionColumn(part, mutation.name);
			if (!col) {
				writer.Reject(PartitionTable(part) + " AS gql_t JOIN " + matches + " AS gql_s ON gql_t." +
				                  GqlQuoteIdentifier(part.key_column) + " = gql_s." + target_col,
				              "Property '" + mutation.name + "' is not mapped for " + part.schema_name + "." +
				                  part.table_name);
				continue;
			}
			auto rhs = mutation.type == GqlMutationType::SET_PROPERTY
			               ? "gql_s." + GqlQuoteIdentifier(ValueColumn(index))
			               : string("NULL");
			writer.Add("UPDATE " + PartitionTable(part) + " AS gql_t SET " + GqlQuoteIdentifier(*col) + " = " + rhs +
			           " FROM " + matches + " AS gql_s WHERE gql_t." + GqlQuoteIdentifier(part.key_column) +
			           " = gql_s." + target_col);
		}
	}
	bool any_write = delete_program;
	if (!delete_program) {
		for (idx_t index = 0; index < mutations.size(); index++) {
			const auto &mutation = mutations[index];
			if (mutation.type != GqlMutationType::MERGE_PROPERTIES) {
				any_write = true;
				break;
			}
		}
	}
	return writer.Finish(nullptr, snapshot_name, any_write);
}

vector<unique_ptr<SQLStatement>> GqlLowerPartitionedMerge(const GqlTableGraphBinding &graph,
                                                          const GqlMergeStatement &merge) {
	vector<string> labels;
	for (const auto &l : merge.vertex.labels) {
		labels.push_back(l.value);
	}
	const auto &exact_part = FindExactVertexPartition(graph, labels);
	auto matching_parts = graph.vertex.MatchingManagedPartitions(StringUtil::Join(labels, ";"));
	PartitionedWriter writer(graph.graph_id, "gql_part_merge_");
	writer.Begin();
	const auto v_fallback = "graph_" + to_string(graph.graph_id) + "_vertex_id_seq";

	auto build_part_conditions = [&](const GqlManagedPartition &part, bool &all_mapped) {
		vector<string> conds;
		all_mapped = true;
		for (const auto &prop : merge.vertex.properties) {
			auto *col = PartitionColumn(part, prop.name.value);
			if (!col) {
				auto lit = MergeLiteralValue(prop.value);
				if (!lit.IsNull()) {
					all_mapped = false;
					return conds;
				}
				continue;
			}
			conds.push_back("tgt." + GqlQuoteIdentifier(*col) + " IS NOT DISTINCT FROM " +
			                MergeLiteralValue(prop.value).ToSQLString());
		}
		return conds;
	};

	vector<string> found_queries;
	for (const auto *part_ptr : matching_parts) {
		bool all_mapped = true;
		auto conds = build_part_conditions(*part_ptr, all_mapped);
		if (!all_mapped) {
			continue;
		}
		auto where_clause = conds.empty() ? string("true") : StringUtil::Join(conds, " AND ");
		found_queries.push_back("(SELECT 1 AS hit FROM " + PartitionTable(*part_ptr) + " AS tgt WHERE " + where_clause +
		                        " LIMIT 1)");
	}
	auto found_table = writer.Temporary("found");
	if (found_queries.empty()) {
		writer.Add("CREATE TEMP TABLE " + found_table + " AS SELECT 1 AS hit WHERE false");
	} else {
		writer.Add("CREATE TEMP TABLE " + found_table + " AS SELECT 1 AS hit FROM (" +
		           StringUtil::Join(found_queries, " UNION ALL ") + ") AS m LIMIT 1");
	}

	if (!merge.on_match_properties.empty()) {
		for (const auto *part_ptr : matching_parts) {
			bool all_mapped = true;
			auto conds = build_part_conditions(*part_ptr, all_mapped);
			if (!all_mapped) {
				continue;
			}
			vector<string> match_updates;
			for (const auto &prop : merge.on_match_properties) {
				auto *col = PartitionColumn(*part_ptr, prop.name.value);
				if (!col) {
					throw BinderException("Property '%s' is not mapped for vertex partition %s.%s", prop.name.value,
					                      part_ptr->schema_name, part_ptr->table_name);
				}
				match_updates.push_back(GqlQuoteIdentifier(*col) + " = " + MergeLiteralValue(prop.value).ToSQLString());
			}
			auto where_clause = conds.empty() ? string("true") : StringUtil::Join(conds, " AND ");
			writer.Add("UPDATE " + PartitionTable(*part_ptr) + " AS tgt SET " + StringUtil::Join(match_updates, ", ") +
			           " WHERE " + where_clause);
		}
	}

	vector<string> insert_cols {GqlQuoteIdentifier(exact_part.key_column)};
	vector<string> insert_vals {PartitionNextIdExpr(exact_part, v_fallback)};
	unordered_map<string, idx_t> insert_col_pos;
	auto add_insert_prop = [&](const GqlPropertyAssignment &prop) {
		auto *col = PartitionColumn(exact_part, prop.name.value);
		if (!col) {
			throw BinderException("Property '%s' is not mapped for vertex partition %s.%s", prop.name.value,
			                      exact_part.schema_name, exact_part.table_name);
		}
		auto lit = MergeLiteralValue(prop.value).ToSQLString();
		auto lower = StringUtil::Lower(*col);
		auto it = insert_col_pos.find(lower);
		if (it != insert_col_pos.end()) {
			insert_vals[it->second] = lit;
		} else {
			insert_col_pos[lower] = insert_vals.size();
			insert_cols.push_back(GqlQuoteIdentifier(*col));
			insert_vals.push_back(lit);
		}
	};
	for (const auto &prop : merge.vertex.properties) {
		add_insert_prop(prop);
	}
	for (const auto &prop : merge.on_create_properties) {
		add_insert_prop(prop);
	}
	writer.Add("INSERT INTO " + PartitionTable(exact_part) + " (" + StringUtil::Join(insert_cols, ", ") + ") SELECT " +
	           StringUtil::Join(insert_vals, ", ") + " WHERE NOT EXISTS (SELECT 1 FROM " + found_table + ")");
	return writer.Finish();
}

} // namespace duckdb
