#define DUCKDB_EXTENSION_MAIN

#include "duckgql_extension.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_execute.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "gql_algorithms.hpp"
#include "gql_analytics.hpp"
#include "gql_catalog.hpp"
#include "gql_batched_inout.hpp"
#include "gql_csr.hpp"
#include "gql_import.hpp"
#include "gql_layout.hpp"
#include "gql_mutation.hpp"
#include "gql_optimizer.hpp"
#include "gql_parser.hpp"
#include "gql_plan_reuse.hpp"
#include "gql_relational.hpp"
#include "gql_referenced.hpp"
#include "gql_topology.hpp"
#include "gql_storage.hpp"

namespace duckdb {

static void ObserveTableWrite(ClientContext &context, TableCatalogEntry &table, bool inserts_only,
                              bool topology_update = false) {
	const auto &schema = table.schema.name.GetIdentifierName();
	const auto &name = table.name.GetIdentifierName();
	if (StringUtil::CIEquals(schema, "gql_internal") && StringUtil::CIEquals(name, "graph_dynamic_labels")) {
		GqlNotifyCsrPreparedWriteExecution(context);
		return;
	}
	GqlNotifyCsrTableWritePlanned(context, table.catalog.GetName().GetIdentifierName(), schema, name, inserts_only,
	                              topology_update);
}

static const LogicalGet *FindTableGet(const LogicalOperator &op, TableIndex table_index) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		const auto &get = op.Cast<LogicalGet>();
		if (get.table_index == table_index) {
			return &get;
		}
	}
	for (const auto &child : op.children) {
		if (const auto *found = FindTableGet(*child, table_index)) {
			return found;
		}
	}
	return nullptr;
}

static bool IsUnmodifiedPassThroughColumn(const LogicalUpdate &update, idx_t col_pos, idx_t logical_col_idx) {
	if (!update.update_is_del_and_insert || col_pos >= update.expressions.size() || update.children.empty() ||
	    update.children[0]->type != LogicalOperatorType::LOGICAL_PROJECTION) {
		return false;
	}
	const auto &proj = update.children[0]->Cast<LogicalProjection>();
	const auto &expr = *update.expressions[col_pos];
	if (expr.GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
		return false;
	}
	const auto &ref_binding = expr.Cast<BoundColumnRefExpression>().Binding();
	if (ref_binding.table_index != proj.table_index || ref_binding.column_index >= proj.expressions.size()) {
		return false;
	}
	const auto &pexpr = *proj.expressions[ref_binding.column_index];
	if (pexpr.GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
		return false;
	}
	const auto &pref_binding = pexpr.Cast<BoundColumnRefExpression>().Binding();
	const auto *get = FindTableGet(proj, pref_binding.table_index);
	if (!get) {
		return false;
	}
	const auto &get_cols = get->GetColumnIds();
	if (pref_binding.column_index >= get_cols.size()) {
		return false;
	}
	return !get_cols[pref_binding.column_index].IsVirtualColumn() &&
	       get_cols[pref_binding.column_index].GetPrimaryIndex() == logical_col_idx;
}

static bool UpdateModifiesTopologyColumns(const LogicalUpdate &update) {
	if (!StringUtil::CIEquals(update.table.schema.name.GetIdentifierName(), "gql_data")) {
		return true;
	}
	const auto &cols = update.table.GetColumns();
	for (idx_t i = 0; i < update.columns.size(); i++) {
		const auto &col = cols.GetColumn(update.columns[i]);
		const auto &col_name = col.Name().GetIdentifierName();
		if (StringUtil::CIEquals(col_name, "__gql_id") || StringUtil::CIEquals(col_name, "__gql_edge_id") ||
		    StringUtil::CIEquals(col_name, "__gql_source_id") || StringUtil::CIEquals(col_name, "__gql_target_id") ||
		    StringUtil::CIEquals(col_name, "__gql_label") || StringUtil::CIEquals(col_name, "__gql_type")) {
			if (!IsUnmodifiedPassThroughColumn(update, i, col.Logical().index)) {
				return true;
			}
		}
	}
	return false;
}

static bool MergeOnlyInserts(const LogicalMergeInto &merge) {
	for (const auto &condition : merge.actions) {
		for (const auto &action : condition.second) {
			if (action->action_type == MergeActionType::MERGE_UPDATE ||
			    action->action_type == MergeActionType::MERGE_DELETE) {
				return false;
			}
		}
	}
	return true;
}

static void ObserveWrites(ClientContext &context, const LogicalOperator &operation) {
	switch (operation.type) {
	case LogicalOperatorType::LOGICAL_EXPLAIN:
	case LogicalOperatorType::LOGICAL_PREPARE:
		// EXPLAIN and PREPARE plan their child statement without executing writes.
		return;
	case LogicalOperatorType::LOGICAL_INSERT: {
		const auto &insert = operation.Cast<LogicalInsert>();
		const auto conflict = insert.on_conflict_info.action_type;
		const bool inserts_only = conflict == OnConflictAction::THROW || conflict == OnConflictAction::NOTHING;
		ObserveTableWrite(context, insert.table, inserts_only, !inserts_only);
		break;
	}
	case LogicalOperatorType::LOGICAL_DELETE:
		ObserveTableWrite(context, operation.Cast<LogicalDelete>().table, false, false);
		break;
	case LogicalOperatorType::LOGICAL_UPDATE: {
		const auto &update = operation.Cast<LogicalUpdate>();
		ObserveTableWrite(context, update.table, false, UpdateModifiesTopologyColumns(update));
		break;
	}
	case LogicalOperatorType::LOGICAL_MERGE_INTO: {
		const auto &merge = operation.Cast<LogicalMergeInto>();
		const bool inserts_only = MergeOnlyInserts(merge);
		ObserveTableWrite(context, merge.table, inserts_only, !inserts_only);
		break;
	}
	case LogicalOperatorType::LOGICAL_EXECUTE:
		if (!operation.Cast<LogicalExecute>().prepared->properties.IsReadOnly()) {
			GqlNotifyCsrPreparedWriteExecution(context);
		}
		break;
	default:
		break;
	}
	for (const auto &child : operation.children) {
		ObserveWrites(context, *child);
	}
}

static void RegisterCsrWriteObserver(PlannerExtensionInput &input, BoundStatement &statement) {
	GqlRegisterCsrWriteObserver(input.context);
	GqlPlanReuseObserveBind(input, statement);
	// Before the commit too, so no reader can pair the new data with an old plan.
	if (!input.binder.GetStatementProperties().IsReadOnly()) {
		GqlInvalidateTableGraphCache(input.context);
	}
	if (statement.plan) {
		ObserveWrites(input.context, *statement.plan);
	}
}

// Writers that never bind a statement, such as appenders, must still reach the observer.
struct GqlConnectionObserver : ExtensionCallback {
	void OnConnectionOpened(ClientContext &context) override {
		GqlRegisterCsrWriteObserver(context);
	}
};

static void RegisterAlgorithmFunctions(ExtensionLoader &loader) {
	auto &database = loader.GetDatabaseInstance();
	auto &catalog = Catalog::GetSystemCatalog(database);
	auto transaction = CatalogTransaction::GetSystemTransaction(database);
	CreateSchemaInfo schema;
	schema.SetSchema("algo");
	schema.internal = true;
	schema.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
	catalog.CreateSchema(transaction, schema);

	auto register_function = [&](TableFunction function) {
		CreateTableFunctionInfo info(std::move(function));
		info.SetSchema("algo");
		info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
		loader.RegisterFunction(std::move(info));
	};
	register_function(GqlBfsFunction());
	register_function(GqlDfsFunction());
	register_function(GqlSsspFunction());
	register_function(GqlWeightedSsspFunction());
	register_function(GqlPageRankFunction());
	register_function(GqlPersonalizedPageRankFunction());
	register_function(GqlWccFunction());
	register_function(GqlSccFunction());
	register_function(GqlDegreeFunction());
	register_function(GqlClosenessFunction());
	for (auto &function : GqlAnalyticsFunctions()) {
		register_function(std::move(function));
	}
}

static void SetGqlOptimizer(ClientContext &, SetScope, Value &parameter) {
	if (parameter.IsNull()) {
		throw InvalidInputException("gql_optimizer must be 'legacy' or 'cost'");
	}
	auto mode = StringUtil::Lower(parameter.GetValue<string>());
	if (mode != "legacy" && mode != "cost") {
		throw InvalidInputException("gql_optimizer must be 'legacy' or 'cost'");
	}
	parameter = Value(mode);
}

static void SetGqlManagedStorage(ClientContext &, SetScope, Value &parameter) {
	if (parameter.IsNull()) {
		throw InvalidInputException("gql_managed_storage must be 'wide' or 'partitioned'");
	}
	auto mode = StringUtil::Lower(parameter.GetValue<string>());
	if (mode != "wide" && mode != "partitioned") {
		throw InvalidInputException("gql_managed_storage must be 'wide' or 'partitioned'");
	}
	parameter = Value(mode);
}

static void SetGqlEarlyAggregation(ClientContext &, SetScope, Value &parameter) {
	auto mode = parameter.IsNull() ? string() : StringUtil::Lower(parameter.GetValue<string>());
	if (mode != "auto" && mode != "always" && mode != "never") {
		throw InvalidInputException("gql_early_aggregation must be 'auto', 'always' or 'never'");
	}
	parameter = Value(mode);
}

static void SetQueryDialect(ClientContext &, SetScope, Value &parameter) {
	if (parameter.IsNull()) {
		throw InvalidInputException("query_dialect must be 'gql' or 'cypher'");
	}
	auto mode = StringUtil::Lower(parameter.GetValue<string>());
	if (mode != "gql" && mode != "cypher") {
		throw InvalidInputException("query_dialect must be 'gql' or 'cypher'");
	}
	parameter = Value(mode);
}

static void LoadInternal(ExtensionLoader &loader) {
	loader.RegisterFunction(GqlGraphsFunction());
	loader.RegisterFunction(GqlSchemasFunction());
	loader.RegisterFunction(GqlGraphTypesFunction());
	loader.RegisterFunction(GqlFocusGraphFunction());
	loader.RegisterFunction(GqlReferencedKeysFunction());
	loader.RegisterFunction(GqlReferencedCacheStatsFunction());
	loader.RegisterFunction(GqlNeighborsFunction());
	loader.RegisterFunction(GqlCsrVerticesFunction());
	loader.RegisterFunction(GqlCsrExpandFunctions());
	loader.RegisterFunction(GqlCsrPathExpandFunction());
	loader.RegisterFunction(GqlVertexFetchFunction());
	loader.RegisterFunction(GqlVertexLookupFunction());
	loader.RegisterFunction(GqlCsrShortestExpandFunction());
	loader.RegisterFunction(GqlCsrAllShortestFunction());
	loader.RegisterFunction(GqlProjectedVertexFetchFunction());
	loader.RegisterFunction(GqlEdgeFetchFunction());
	loader.RegisterFunction(GqlBuildCsrFunction());
	loader.RegisterFunction(GqlCsrStatsFunction());
	loader.RegisterFunction(GqlCsrEdgeStatsFunction());
	loader.RegisterFunction(GqlCsrEndpointStatsFunction());
	loader.RegisterFunction(GqlCsrNodeGroupsFunction());
	loader.RegisterFunction(GqlExportCsrParquetFunction());
	loader.RegisterFunction(GqlCsrHasEdgeFunction());
	loader.RegisterFunction(GqlAlgorithmStatsFunction());
	loader.RegisterFunction(GqlElementScanFunction());
	loader.RegisterFunction(GqlGraphLayoutFunction());
	loader.RegisterFunction(GqlCreatePropertyIndexFunction());
	loader.RegisterFunction(GqlDropPropertyIndexFunction());
	loader.RegisterFunction(GqlPropertyIndexesFunction());
	RegisterAlgorithmFunctions(loader);
	loader.RegisterFunction(GqlTopologyStatsFunction());
	loader.RegisterFunction(GqlRelationalMatchFunction());
	loader.RegisterFunction(GqlOptimizerPlanFunction());
	loader.RegisterFunction(GqlTrailUniqueFunction());
	loader.RegisterFunction(GqlFloatCastFunction());
	loader.RegisterFunction(GqlRecursiveMatchFunction());
	loader.RegisterFunction(GqlAlgorithmCallFunction());
	loader.RegisterFunction(GqlAlgorithmResultFunction());
	loader.RegisterFunction(GqlMutationTargetFunction());
	loader.RegisterFunction(GqlClearPropertiesSourceFunction());
	loader.RegisterFunction(GqlMutationGraphFunction());
	loader.RegisterFunction(GqlInsertTargetFunction());
	loader.RegisterFunction(GqlInsertResultFunction());
	loader.RegisterFunction(GqlInsertIdsFunction());
	loader.RegisterFunction(GqlMatchInsertIdsFunction());
	loader.RegisterFunction(GqlMergeTargetFunction());
	loader.RegisterFunction(GqlMergeIdFunction());
	loader.RegisterFunction(GqlEdgeEndpointCheckFunction());
	loader.RegisterFunction(GqlMutationControlFunction());
	loader.RegisterFunction(GqlCompactGraphFunction());
	loader.RegisterFunction(GqlPublishGraphCatalogFunction());
	loader.RegisterFunction(GqlSyncGraphCatalogFunction());
	loader.RegisterFunction(GqlNextPartitionIdFunction());
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption("gql_optimizer", "Graph access planner: cost-based search (default) or legacy",
	                          LogicalType::VARCHAR, Value("cost"), SetGqlOptimizer);
	config.AddExtensionOption(
	    "gql_managed_storage",
	    "Managed graph physical layout: 'partitioned' (default, per-label tables) or 'wide' (shared tables)",
	    LogicalType::VARCHAR, Value("partitioned"), SetGqlManagedStorage);
	config.AddExtensionOption("query_dialect", "Graph query language dialect: 'gql' (default) or 'cypher'",
	                          LogicalType::VARCHAR, Value("gql"), SetQueryDialect);
	config.AddExtensionOption("gql_graph_layout",
	                          "Test labels by vertex ID range and plan with per-label relationship counts",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("gql_early_aggregation",
	                          "Aggregate parts of a pattern before matching the rest: 'auto' (default) where graph "
	                          "statistics promise fewer rows, 'always' or 'never'",
	                          LogicalType::VARCHAR, Value("auto"), SetGqlEarlyAggregation);
	auto parser_override_option = DBConfig::GetOptionByName("allow_parser_override_extension");
	if (parser_override_option && parser_override_option->setting_idx.IsValid() &&
	    !config.user_settings.IsSet(parser_override_option->setting_idx.GetIndex())) {
		config.SetOption(*parser_override_option, Value("fallback"));
	}
	auto &callbacks = ExtensionCallbackManager::Get(loader.GetDatabaseInstance());
	callbacks.Register(GqlParserExtension());
	callbacks.Register(make_shared_ptr<GqlConnectionObserver>());
	for (auto &connection : ConnectionManager::Get(loader.GetDatabaseInstance()).GetConnectionList()) {
		GqlRegisterCsrWriteObserver(*connection);
	}
	PlannerExtension planner_extension;
	planner_extension.post_bind_function = RegisterCsrWriteObserver;
	callbacks.Register(std::move(planner_extension));
	OptimizerExtension batched_in_out;
	batched_in_out.pre_optimize_function = GqlPreOptimizeMatchPlan;
	batched_in_out.optimize_function = GqlOptimizeMatchPlan;
	callbacks.Register(std::move(batched_in_out));
	OptimizerExtension plan_reuse;
	plan_reuse.optimize_function = GqlPlanReuseOptimize;
	callbacks.Register(std::move(plan_reuse));
}

void DuckgqlExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string DuckgqlExtension::Name() {
	return "duckgql";
}

std::string DuckgqlExtension::Version() const {
#ifdef EXT_VERSION_DUCKGQL
	return EXT_VERSION_DUCKGQL;
#else
	return "0.2.0";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(duckgql, loader) {
	duckdb::LoadInternal(loader);
}
}
