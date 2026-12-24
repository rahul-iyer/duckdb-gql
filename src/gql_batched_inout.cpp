#include "gql_batched_inout.hpp"

#include "gql_catalog.hpp"
#include "gql_csr.hpp"
#include "gql_join_estimates.hpp"
#include "gql_plan_reuse.hpp"
#include "gql_storage.hpp"

#include <cmath>

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

namespace duckdb {

// A decorrelated lateral function keeps its correlated columns in projected_input,
// which makes PhysicalTableInOutFunction call it once per input row and produce one
// chunk per row. This operator has the same output as that LogicalGet, but plans
// it without projected input: the function sees whole chunks and emits those columns.
struct LogicalGqlBatchedInOut : LogicalExtensionOperator {
	explicit LogicalGqlBatchedInOut(unique_ptr<LogicalGet> get_p) : get(std::move(get_p)) {
		estimated_cardinality = get->estimated_cardinality;
		has_estimated_cardinality = get->has_estimated_cardinality;
		children.push_back(std::move(get->children[0]));
		get->children.clear();
	}

	string GetName() const override {
		return "GQL_BATCHED_IN_OUT";
	}

	InsertionOrderPreservingMap<string> ParamsToString() const override {
		InsertionOrderPreservingMap<string> result;
		result["Function"] = get->function.GetName().GetIdentifierName();
		return result;
	}

	bool SupportSerialization() const override {
		return false;
	}

	vector<ColumnBinding> GetColumnBindings() override {
		vector<ColumnBinding> result;
		for (auto index : ProjectionIndex::GetIndexes(get->GetColumnIds().size())) {
			result.emplace_back(get->table_index, ProjectionIndex(index));
		}
		auto child_bindings = children[0]->GetColumnBindings();
		for (auto entry : get->projected_input) {
			result.emplace_back(child_bindings[entry]);
		}
		return result;
	}

	PhysicalOperator &CreatePlan(ClientContext &, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		auto &result = planner.Make<PhysicalTableInOutFunction>(types, get->function, std::move(get->bind_data),
		                                                        get->GetColumnIds(), vector<idx_t>(), nullptr,
		                                                        estimated_cardinality, vector<column_t>());
		result.children.push_back(child);
		return result;
	}

protected:
	void ResolveTypes() override {
		for (const auto &index : get->GetColumnIds()) {
			types.push_back(get->GetColumnType(index));
		}
		for (auto entry : get->projected_input) {
			types.push_back(children[0]->types[entry]);
		}
	}

private:
	unique_ptr<LogicalGet> get;
};

static bool CanBatch(const LogicalGet &get) {
	const auto &name = get.function.GetName().GetIdentifierName();
	if (name != "gql_csr_expand" && name != "gql_vertex_fetch" && name != "gql_vertex_fetch_projected" &&
	    name != "gql_edge_fetch") {
		return false;
	}
	// Anything else this plan shape would have to reproduce stays row by row.
	if (get.children.size() != 1 || get.projected_input.empty() || !get.projection_ids.empty() ||
	    get.ordinality_idx.IsValid() || get.table_filters.HasFilters() || get.table_filters.HasMultiColumnFilters()) {
		return false;
	}
	const auto &child_types = get.children[0]->types;
	if (child_types.size() < get.input_table_types.size()) {
		return false;
	}
	for (idx_t index = 0; index < get.input_table_types.size(); index++) {
		if (child_types[index] != get.input_table_types[index]) {
			return false;
		}
	}
	return true;
}

// Lowering places OFFSET 0 as a fence against predicate movement. Once optimization is
// done it only costs a streaming operator, and DuckDB warns about the OFFSET it sees.
static void RemoveOptimizerFences(unique_ptr<LogicalOperator> &plan) {
	for (auto &child : plan->children) {
		RemoveOptimizerFences(child);
	}
	if (plan->type != LogicalOperatorType::LOGICAL_LIMIT) {
		return;
	}
	auto &limit = plan->Cast<LogicalLimit>();
	if (limit.limit_val.Type() == LimitNodeType::UNSET && limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE &&
	    limit.offset_val.GetConstantValue() == 0) {
		plan = std::move(plan->children[0]);
	}
}

static bool HasJoinMissingRightStats(const LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		const auto &join = op.Cast<LogicalComparisonJoin>();
		if (join.join_type == JoinType::INNER && join.conditions.size() == 1) {
			const auto &cond = join.conditions[0];
			if (cond.IsComparison() && cond.GetComparisonType() == ExpressionType::COMPARE_EQUAL &&
			    !cond.GetRightStats() && TypeIsIntegral(cond.GetRHS().GetReturnType().InternalType())) {
				return true;
			}
		}
	}
	for (const auto &child : op.children) {
		if (HasJoinMissingRightStats(*child)) {
			return true;
		}
	}
	return false;
}

static unique_ptr<BaseStatistics>
EvalExprStatsReadOnly(ClientContext &context, Expression &expr,
                      const column_binding_map_t<unique_ptr<BaseStatistics>> &stats_map) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF: {
		const auto &colref = expr.Cast<BoundColumnRefExpression>();
		auto it = stats_map.find(colref.Binding());
		return it != stats_map.end() && it->second ? it->second->ToUnique() : nullptr;
	}
	case ExpressionClass::BOUND_CONSTANT: {
		const auto &val = expr.Cast<BoundConstantExpression>().GetValue();
		if (!val.IsNull() && TypeIsIntegral(val.type().InternalType())) {
			auto stat = NumericStats::CreateEmpty(val.type());
			NumericStats::SetMin(stat, val);
			NumericStats::SetMax(stat, val);
			stat.Set(StatsInfo::CAN_HAVE_VALID_VALUES);
			return stat.ToUnique();
		}
		return nullptr;
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &func = expr.Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsCast(func) && !func.GetChildren().empty()) {
			auto child_stats = EvalExprStatsReadOnly(context, *func.GetChildrenMutable()[0], stats_map);
			if (child_stats) {
				return BoundCastExpression::PropagateStatistics(func, *child_stats, &context);
			}
			return nullptr;
		}
		if (func.Function().HasStatisticsCallback()) {
			vector<BaseStatistics> child_stats;
			child_stats.reserve(func.GetChildren().size());
			for (auto &ch : func.GetChildrenMutable()) {
				auto st = EvalExprStatsReadOnly(context, *ch, stats_map);
				if (st) {
					child_stats.push_back(st->Copy());
				} else {
					child_stats.push_back(BaseStatistics::CreateUnknown(ch->GetReturnType()));
				}
			}
			FunctionStatisticsInput input(func, func.BindInfo().get(), child_stats, nullptr);
			return func.Function().GetStatisticsCallback()(context, input);
		}
		return nullptr;
	}
	default:
		return nullptr;
	}
}

// DuckDB's StatisticsPropagator::CreateFilterFromJoinStats re-runs FilterPushdown::Rewrite on a join
// subtree when tightening min/max bounds, which can strip condition right_stats on nested joins.
// Without static right_stats, a 100%-dense build side (count == max - min + 1) hits an off-by-one
// check in PerfectHashJoinExecutor::CanDoPerfectHashJoin at finalize time and falls back to generic
// HashJoin. Restore missing integral min/max join stats in a read-only bottom-up pass.
static void RestoreMissingJoinStats(ClientContext &context, LogicalOperator &op,
                                    column_binding_map_t<unique_ptr<BaseStatistics>> &stats_map) {
	for (auto &child : op.children) {
		RestoreMissingJoinStats(context, *child, stats_map);
	}
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = op.Cast<LogicalGet>();
		if (!get.function.statistics && !get.function.statistics_extended) {
			break;
		}
		const auto &column_ids = get.GetColumnIds();
		for (idx_t i = 0; i < column_ids.size(); i++) {
			unique_ptr<BaseStatistics> stats;
			if (get.function.statistics_extended) {
				TableFunctionGetStatisticsInput input(get.bind_data.get(), column_ids[i]);
				stats = get.function.statistics_extended(context, input);
			} else if (!column_ids[i].IsVirtualColumn()) {
				stats = get.function.statistics(context, get.bind_data.get(), column_ids[i].GetPrimaryIndex());
			}
			if (stats && TypeIsIntegral(stats->GetType().InternalType()) && NumericStats::HasMinMax(*stats)) {
				stats_map[ColumnBinding(get.table_index, ProjectionIndex(i))] = std::move(stats);
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_PROJECTION: {
		auto &proj = op.Cast<LogicalProjection>();
		for (idx_t i = 0; i < proj.expressions.size(); i++) {
			auto stats = EvalExprStatsReadOnly(context, *proj.expressions[i], stats_map);
			if (stats && TypeIsIntegral(stats->GetType().InternalType()) && NumericStats::HasMinMax(*stats)) {
				stats_map[ColumnBinding(proj.table_index, ProjectionIndex(i))] = std::move(stats);
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		auto &aggr = op.Cast<LogicalAggregate>();
		for (idx_t i = 0; i < aggr.groups.size(); i++) {
			auto stats = EvalExprStatsReadOnly(context, *aggr.groups[i], stats_map);
			if (stats && TypeIsIntegral(stats->GetType().InternalType()) && NumericStats::HasMinMax(*stats)) {
				stats_map[ColumnBinding(aggr.group_index, ProjectionIndex(i))] = std::move(stats);
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &join = op.Cast<LogicalComparisonJoin>();
		if (join.join_type == JoinType::INNER && join.conditions.size() == 1) {
			auto &cond = join.conditions[0];
			if (cond.IsComparison() && cond.GetComparisonType() == ExpressionType::COMPARE_EQUAL) {
				if (!cond.GetRightStats() && TypeIsIntegral(cond.GetRHS().GetReturnType().InternalType())) {
					auto rhs_stats = EvalExprStatsReadOnly(context, cond.GetRHS(), stats_map);
					if (rhs_stats && TypeIsIntegral(rhs_stats->GetType().InternalType()) &&
					    NumericStats::HasMinMax(*rhs_stats)) {
						cond.SetRightStats(std::move(rhs_stats));
					}
				}
				if (!cond.GetLeftStats() && TypeIsIntegral(cond.GetLHS().GetReturnType().InternalType())) {
					auto lhs_stats = EvalExprStatsReadOnly(context, cond.GetLHS(), stats_map);
					if (lhs_stats && TypeIsIntegral(lhs_stats->GetType().InternalType()) &&
					    NumericStats::HasMinMax(*lhs_stats)) {
						cond.SetLeftStats(std::move(lhs_stats));
					}
				}
			}
		}
		break;
	}
	default:
		break;
	}
}

static bool TryReadStructPackConstant(ClientContext &context, const LogicalOperator &child, idx_t field_idx,
                                      Value &out) {
	if (child.type != LogicalOperatorType::LOGICAL_PROJECTION) {
		return false;
	}
	const auto &proj = child.Cast<LogicalProjection>();
	if (proj.expressions.empty() || proj.expressions[0]->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	const auto &func = proj.expressions[0]->Cast<BoundFunctionExpression>();
	if (field_idx >= func.GetChildren().size()) {
		return false;
	}
	const auto &arg = *func.GetChildren()[field_idx];
	// Constant casts are not folded yet when the plan's cardinalities are set.
	return arg.IsFoldable() && ExpressionExecutor::TryEvaluateScalar(context, arg, out);
}

static double CsrAverageDegree(const GqlCsrSnapshot &snapshot, const string &direction, const string &edge_label) {
	const double total_vertices = static_cast<double>(MaxValue<idx_t>(1, snapshot.vertex_ids.size()));
	const double total_edges = static_cast<double>(snapshot.outgoing_neighbors.size());
	if (!edge_label.empty()) {
		auto it = snapshot.label_ids.find(StringUtil::Lower(edge_label));
		if (it != snapshot.label_ids.end() && it->second < snapshot.edge_label_stats.size()) {
			const auto &stats = snapshot.edge_label_stats[it->second];
			if (stats.edge_count == 0) {
				return 0.0;
			}
			const double denom =
			    direction == "in"    ? static_cast<double>(stats.incoming_vertex_count > 0 ? stats.incoming_vertex_count
			                                                                               : snapshot.vertex_ids.size())
			    : direction == "out" ? static_cast<double>(stats.outgoing_vertex_count > 0 ? stats.outgoing_vertex_count
			                                                                               : snapshot.vertex_ids.size())
			                         : total_vertices;
			const double scale = direction == "any" ? 2.0 : 1.0;
			return (scale * static_cast<double>(stats.edge_count)) / MaxValue<double>(1.0, denom);
		}
	}
	const double scale = direction == "any" ? 2.0 : 1.0;
	return (scale * total_edges) / total_vertices;
}

static void PropagateGraphOperatorCardinalities(ClientContext &context, LogicalOperator &op) {
	for (auto &child : op.children) {
		PropagateGraphOperatorCardinalities(context, *child);
	}
	if (op.type != LogicalOperatorType::LOGICAL_GET || op.children.empty()) {
		return;
	}
	auto &get = op.Cast<LogicalGet>();
	const auto &name = get.function.GetName().GetIdentifierName();
	const bool is_fetch = name == "gql_vertex_fetch" || name == "gql_vertex_fetch_projected" ||
	                      name == "gql_edge_fetch" || name == "gql_vertex_lookup";
	const bool is_expand = name == "gql_csr_expand";
	const bool is_path =
	    name == "gql_csr_path_expand" || name == "gql_csr_shortest_expand" || name == "gql_csr_all_shortest";
	if (!is_fetch && !is_expand && !is_path) {
		return;
	}
	const idx_t input_rows = MaxValue<idx_t>(1, get.children[0]->EstimateCardinality(context));
	if (is_fetch) {
		get.SetEstimatedCardinality(input_rows);
		return;
	}

	Value v_rows;
	if (is_expand && TryReadStructPackConstant(context, *get.children[0], 5, v_rows) && !v_rows.IsNull()) {
		get.SetEstimatedCardinality(MaxValue<idx_t>(1, v_rows.GetValue<uint64_t>()));
		return;
	}
	Value v_graph;
	string graph_name = TryReadStructPackConstant(context, *get.children[0], 0, v_graph) && !v_graph.IsNull()
	                        ? v_graph.GetValue<string>()
	                        : GqlGetSelectedGraph(context);
	auto snapshot = graph_name.empty() ? nullptr : GqlTryGetCsrSnapshot(context, graph_name);
	if (!snapshot) {
		get.SetEstimatedCardinality(input_rows);
		return;
	}

	if (name == "gql_csr_all_shortest") {
		get.SetEstimatedCardinality(input_rows);
		return;
	}

	Value v_dir, v_label;
	const string direction = TryReadStructPackConstant(context, *get.children[0], 2, v_dir) && !v_dir.IsNull()
	                             ? v_dir.GetValue<string>()
	                             : "out";
	const string edge_label = TryReadStructPackConstant(context, *get.children[0], 3, v_label) && !v_label.IsNull()
	                              ? v_label.GetValue<string>()
	                              : "";
	const double avg_deg = CsrAverageDegree(*snapshot, direction, edge_label);

	if (is_expand) {
		const double raw = static_cast<double>(input_rows) * avg_deg;
		const idx_t cap = MaxValue<idx_t>(1, snapshot->outgoing_neighbors.size());
		const idx_t est = raw <= 1.0 ? 1 : MinValue<idx_t>(cap, static_cast<idx_t>(std::llround(raw)));
		get.SetEstimatedCardinality(est);
		return;
	}

	// gql_csr_shortest_expand / gql_csr_path_expand
	Value v_target;
	if (name == "gql_csr_shortest_expand" && TryReadStructPackConstant(context, *get.children[0], 7, v_target) &&
	    !v_target.IsNull()) {
		// Point-to-point shortest path returns at most one path per input pair.
		get.SetEstimatedCardinality(input_rows);
		return;
	}
	idx_t max_hops = 2;
	Value v_max, v_unbounded;
	if (TryReadStructPackConstant(context, *get.children[0], 6, v_unbounded) && !v_unbounded.IsNull() &&
	    v_unbounded.GetValue<bool>()) {
		max_hops = 3;
	} else if (TryReadStructPackConstant(context, *get.children[0], 5, v_max) && !v_max.IsNull()) {
		max_hops = MinValue<idx_t>(3, MaxValue<idx_t>(1, v_max.GetValue<uint64_t>()));
	}
	const double fanout = std::pow(MaxValue<double>(1.0, avg_deg), static_cast<double>(max_hops));
	const double raw = static_cast<double>(input_rows) * fanout;
	const idx_t cap = MaxValue<idx_t>(1, snapshot->vertex_ids.size());
	const idx_t est = raw <= 1.0 ? 1 : MinValue<idx_t>(cap, static_cast<idx_t>(std::llround(raw)));
	get.SetEstimatedCardinality(est);
}

//! Whether a plan has stages or union branches whose nested subplans can trigger DuckDB's common_subplan binder bug.
static bool HasMultiStageOrUnion(const LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE || op.type == LogicalOperatorType::LOGICAL_UNION) {
		return true;
	}
	for (const auto &child : op.children) {
		if (HasMultiStageOrUnion(*child)) {
			return true;
		}
	}
	return false;
}

//! Makes every scan differ from every other. DuckDB's common_subplan optimizer finds equal parts of a plan by
//! comparing their serialized form, and fails to bind some plans that share parts within parts, as the stages and
//! edge directions of a graph query do. The number of files is serialized and only read by scans of files.
static void DistinguishScans(LogicalOperator &op, idx_t &next) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		const auto table = get.GetTable();
		if (table ? table->IsDuckTable() : StringUtil::StartsWith(get.function.GetName().GetIdentifierName(), "gql_")) {
			get.extra_info.total_files = next++;
		}
	}
	for (auto &child : op.children) {
		DistinguishScans(*child, next);
	}
}

void GqlPreOptimizeMatchPlan(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (!plan || !GqlPlanReuseStatementBindsMatch(input.context)) {
		return;
	}
	if (HasMultiStageOrUnion(*plan)) {
		idx_t next_scan = 0;
		DistinguishScans(*plan, next_scan);
	}
	GqlAddEndpointEstimates(input.context, *plan);
	PropagateGraphOperatorCardinalities(input.context, *plan);
}

void GqlOptimizeMatchPlan(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (GqlPlanReuseStatementBindsMatch(input.context)) {
		GqlRemoveEndpointEstimates(input.context, *plan);
		RemoveOptimizerFences(plan);
		if (HasJoinMissingRightStats(*plan)) {
			column_binding_map_t<unique_ptr<BaseStatistics>> stats_map;
			RestoreMissingJoinStats(input.context, *plan, stats_map);
		}
	}
	GqlBatchInOutFunctions(input, plan);
}

void GqlBatchInOutFunctions(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	for (auto &child : plan->children) {
		GqlBatchInOutFunctions(input, child);
	}
	if (plan->type != LogicalOperatorType::LOGICAL_GET) {
		return;
	}
	auto &get = plan->Cast<LogicalGet>();
	if (!get.children.empty() && get.children[0]->types.empty()) {
		get.children[0]->ResolveOperatorTypes();
	}
	if (!CanBatch(get)) {
		return;
	}
	get.bind_data->Cast<GqlBatchedInOutBindData>().passthrough_input = get.projected_input;
	plan = make_uniq<LogicalGqlBatchedInOut>(unique_ptr_cast<LogicalOperator, LogicalGet>(std::move(plan)));
	plan->ResolveOperatorTypes();
}

} // namespace duckdb
