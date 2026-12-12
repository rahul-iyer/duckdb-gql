#include "gql_batched_inout.hpp"

#include "gql_csr.hpp"
#include "gql_plan_reuse.hpp"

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

void GqlOptimizeMatchPlan(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (GqlPlanReuseStatementBindsMatch(input.context)) {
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
