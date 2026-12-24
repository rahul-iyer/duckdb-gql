#include "gql_join_estimates.hpp"

#include "gql_topology.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

struct ScanEstimates {
	table_statistics_t statistics = nullptr;
	table_statistics_extended_t statistics_extended = nullptr;
	vector<LogicalType> types;
	unordered_map<idx_t, idx_t> distinct_counts;
};

struct GqlEndpointEstimates : ClientContextState {
	//! Keyed by the scan's bind data, which is all that a statistics function is given.
	unordered_map<const FunctionData *, ScanEstimates> scans;

	void QueryEnd() override {
		scans.clear();
	}
};

static shared_ptr<GqlEndpointEstimates> GetEndpointEstimates(ClientContext &context) {
	return context.registered_state->GetOrCreate<GqlEndpointEstimates>("gql_endpoint_estimates");
}

static unique_ptr<BaseStatistics> EndpointStatistics(ClientContext &context, TableFunctionGetStatisticsInput &input) {
	auto estimates = GetEndpointEstimates(context);
	auto entry = estimates->scans.find(input.bind_data.get());
	if (entry == estimates->scans.end()) {
		return nullptr;
	}
	auto &scan = entry->second;
	unique_ptr<BaseStatistics> result;
	if (scan.statistics_extended) {
		result = scan.statistics_extended(context, input);
	} else if (scan.statistics) {
		result = scan.statistics(context, input.bind_data.get(), input.column_index.GetPrimaryIndex());
	}
	if (input.column_index.HasChildren()) {
		return result;
	}
	auto count = scan.distinct_counts.find(input.column_index.GetPrimaryIndex());
	if (count == scan.distinct_counts.end()) {
		return result;
	}
	if (!result) {
		result = BaseStatistics::CreateUnknown(scan.types[count->first]).ToUnique();
	}
	auto known = result->GetDistinctCount();
	result->SetDistinctCount(known == 0 ? count->second : MinValue(known, count->second));
	return result;
}

static optional_idx VertexCount(const GqlTableGraphBinding &graph, uint64_t table_id) {
	for (auto &source : graph.vertex.referenced_sources) {
		if (source.element_table_id == table_id) {
			return source.row_count;
		}
	}
	return optional_idx();
}

static void AddCount(LogicalGet &get, const string &column, optional_idx vertices, idx_t edges, ScanEstimates &scan) {
	if (!vertices.IsValid() || vertices.GetIndex() == 0 || edges == 0) {
		return;
	}
	for (idx_t i = 0; i < get.names.size(); i++) {
		if (StringUtil::CIEquals(get.names[i].GetIdentifierName(), column)) {
			scan.distinct_counts[i] = MinValue(vertices.GetIndex(), edges);
			return;
		}
	}
}

static void AddEstimates(ClientContext &context, const vector<shared_ptr<const GqlTableGraphBinding>> &graphs,
                         GqlEndpointEstimates &estimates, LogicalOperator &op) {
	for (auto &child : op.children) {
		AddEstimates(context, graphs, estimates, *child);
	}
	if (op.type != LogicalOperatorType::LOGICAL_GET) {
		return;
	}
	auto &get = op.Cast<LogicalGet>();
	auto table = get.bind_data ? get.GetTable() : nullptr;
	if (!table || get.function.statistics_extended == EndpointStatistics) {
		return;
	}
	ScanEstimates scan;
	for (auto &graph : graphs) {
		for (auto &source : graph->edge.referenced_sources) {
			if (!StringUtil::CIEquals(table->name.GetIdentifierName(), source.table_name) ||
			    !StringUtil::CIEquals(table->schema.name.GetIdentifierName(), source.schema_name) ||
			    !StringUtil::CIEquals(table->catalog.GetName().GetIdentifierName(), source.catalog_name)) {
				continue;
			}
			auto edges = source.row_count.IsValid() ? source.row_count.GetIndex() : NumericLimits<idx_t>::Maximum();
			AddCount(get, source.source_column, VertexCount(*graph, source.source_table_id), edges, scan);
			AddCount(get, source.target_column, VertexCount(*graph, source.target_table_id), edges, scan);
		}
	}
	if (scan.distinct_counts.empty()) {
		return;
	}
	scan.types = get.returned_types;
	scan.statistics = get.function.statistics;
	scan.statistics_extended = get.function.statistics_extended;
	estimates.scans[get.bind_data.get()] = std::move(scan);
	get.function.statistics_extended = EndpointStatistics;
}

void GqlAddEndpointEstimates(ClientContext &context, LogicalOperator &plan) {
	auto graphs = GqlGetTopologySources(context);
	if (!graphs.empty()) {
		AddEstimates(context, graphs, *GetEndpointEstimates(context), plan);
	}
}

void GqlRemoveEndpointEstimates(ClientContext &context, LogicalOperator &plan) {
	for (auto &child : plan.children) {
		GqlRemoveEndpointEstimates(context, *child);
	}
	if (plan.type != LogicalOperatorType::LOGICAL_GET) {
		return;
	}
	auto &get = plan.Cast<LogicalGet>();
	if (get.function.statistics_extended != EndpointStatistics) {
		return;
	}
	auto estimates = GetEndpointEstimates(context);
	auto entry = estimates->scans.find(get.bind_data.get());
	get.function.statistics_extended = entry == estimates->scans.end() ? nullptr : entry->second.statistics_extended;
}

} // namespace duckdb
