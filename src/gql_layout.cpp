#include "gql_layout.hpp"

#include "gql_catalog.hpp"
#include "gql_sql_utils.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/storage/table/row_group_collection.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/local_storage.hpp"

#include <algorithm>

namespace duckdb {

namespace {

constexpr idx_t MAX_LABEL_GROUPS = 4096;
//! A label test over more ranges than this costs more than it saves.
constexpr idx_t MAX_LABEL_RANGES = 8;
constexpr idx_t MAX_RECOMPUTE_BACKOFF = 1024;

vector<string> SplitLabels(const string &labels) {
	vector<string> result;
	for (auto &label : StringUtil::Split(labels, ';')) {
		// Compared exactly, as the label column's list_contains test compares them.
		if (!label.empty()) {
			result.push_back(label);
		}
	}
	return result;
}

bool HasLabels(const GqlGraphLayout::Group &group, const vector<string> &required) {
	for (const auto &label : required) {
		if (std::find(group.labels.begin(), group.labels.end(), label) == group.labels.end()) {
			return false;
		}
	}
	return true;
}

//! The share of a segment's vertices that have the required labels.
double SegmentShare(const GqlGraphLayout &layout, int64_t segment_index, const vector<string> &required) {
	if (segment_index < 0) {
		return required.empty() ? 1 : 0;
	}
	const auto &segment = layout.segments[NumericCast<idx_t>(segment_index)];
	double matching = 0;
	for (idx_t index = 0; index < segment.groups.size(); index++) {
		if (HasLabels(layout.groups[segment.groups[index]], required)) {
			matching += segment.shares[index];
		}
	}
	return matching;
}

} // namespace

bool GqlGraphLayout::LabelRanges(const string &labels, vector<GqlIdRange> &ranges) const {
	ranges.clear();
	const auto required = SplitLabels(labels);
	for (const auto &block : blocks) {
		vector<idx_t> matching;
		for (auto group : block.groups) {
			if (HasLabels(groups[group], required)) {
				matching.push_back(group);
			}
		}
		if (matching.empty()) {
			continue;
		}
		if (matching.size() == block.groups.size()) {
			if (!block.dense) {
				return false;
			}
			ranges.push_back({block.low, block.high});
			continue;
		}
		for (auto group : matching) {
			if (!groups[group].dense) {
				return false;
			}
			ranges.push_back({groups[group].low, groups[group].high});
		}
	}
	std::sort(ranges.begin(), ranges.end(), [](const GqlIdRange &a, const GqlIdRange &b) { return a.low < b.low; });
	vector<GqlIdRange> merged;
	for (const auto &range : ranges) {
		if (!merged.empty() && merged.back().high + 1 == range.low) {
			merged.back().high = range.high;
		} else {
			merged.push_back(range);
		}
	}
	ranges = std::move(merged);
	return ranges.size() <= MAX_LABEL_RANGES;
}

bool GqlGraphLayout::LabelBounds(const string &labels, vector<GqlIdRange> &ranges) const {
	ranges.clear();
	const auto required = SplitLabels(labels);
	if (required.empty()) {
		return false;
	}
	for (const auto &group : groups) {
		if (!HasLabels(group, required)) {
			continue;
		}
		// Groups are in order of their lowest ID.
		if (!ranges.empty() && group.low <= ranges.back().high) {
			ranges.back().high = MaxValue(ranges.back().high, group.high);
		} else {
			ranges.push_back({group.low, group.high});
		}
	}
	if (ranges.size() > MAX_LABEL_RANGES) {
		uint64_t high = 0;
		for (const auto &range : ranges) {
			high = MaxValue(high, range.high);
		}
		ranges = {{ranges[0].low, high}};
	}
	return true;
}

double GqlGraphLayout::LabelPopulation(const string &labels) const {
	const auto required = SplitLabels(labels);
	double result = 0;
	for (const auto &group : groups) {
		if (HasLabels(group, required)) {
			result += static_cast<double>(group.count);
		}
	}
	return result;
}

GqlEdgeScanEstimate GqlGraphLayout::EdgeEstimate(const string &type, const string &source_labels,
                                                 const string &target_labels, bool source_exact,
                                                 bool target_exact) const {
	GqlEdgeScanEstimate result;
	auto entry = triples.find(type);
	if (entry == triples.end()) {
		return result;
	}
	const auto source_required = SplitLabels(source_labels), target_required = SplitLabels(target_labels);
	vector<GqlIdRange> source_bounds, target_bounds;
	source_exact = source_exact || !LabelBounds(source_labels, source_bounds);
	target_exact = target_exact || !LabelBounds(target_labels, target_bounds);
	// Every vertex of a segment that the bounds reach counts, whatever its labels.
	auto bounded_share = [&](int64_t segment_index, const vector<GqlIdRange> &bounds) {
		if (segment_index < 0) {
			return 0.0;
		}
		const auto &segment = segments[NumericCast<idx_t>(segment_index)];
		for (const auto &range : bounds) {
			if (range.low <= segment.high && segment.low <= range.high) {
				return 1.0;
			}
		}
		return 0.0;
	};
	for (const auto &triple : entry->second) {
		const auto source_share = source_exact ? SegmentShare(*this, triple.source_segment, source_required)
		                                       : bounded_share(triple.source_segment, source_bounds);
		const auto target_share = target_exact ? SegmentShare(*this, triple.target_segment, target_required)
		                                       : bounded_share(triple.target_segment, target_bounds);
		result.edges += static_cast<double>(triple.edges) * source_share * target_share;
		// An endpoint keeps at least one edge under the other end's labels only at best.
		result.sources += static_cast<double>(triple.sources) * source_share * (target_share > 0 ? 1 : 0);
		result.targets += static_cast<double>(triple.targets) * target_share * (source_share > 0 ? 1 : 0);
		if (source_share > 0 && target_share > 0) {
			result.scan_rows += static_cast<double>(triple.row_groups) * DEFAULT_ROW_GROUP_SIZE;
		}
	}
	result.scan_rows = MinValue(result.scan_rows, static_cast<double>(edge_count));
	result.sources = MinValue(result.sources, result.edges);
	result.targets = MinValue(result.targets, result.edges);
	if (source_exact) {
		result.sources = MinValue(result.sources, LabelPopulation(source_labels));
	}
	if (target_exact) {
		result.targets = MinValue(result.targets, LabelPopulation(target_labels));
	}
	return result;
}

namespace {

struct LayoutKey {
	uint64_t graph_version = 0;
	GqlGraphWriteToken writes;
	idx_t vertex_oid = 0;
	idx_t edge_oid = 0;
	idx_t vertex_rows = 0;
	idx_t edge_rows = 0;

	bool operator==(const LayoutKey &other) const {
		return graph_version == other.graph_version && writes == other.writes && vertex_oid == other.vertex_oid &&
		       edge_oid == other.edge_oid && vertex_rows == other.vertex_rows && edge_rows == other.edge_rows;
	}
};

struct GqlLayoutCache : ObjectCacheEntry {
	static string ObjectType() {
		return "gql_graph_layout_cache";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	struct Entry {
		//! Null when the tables could not be described; that answer is kept for its key too.
		shared_ptr<const GqlGraphLayout> layout;
		bool read = false;
		LayoutKey key;
		//! Statements that began before this cannot use the layout: it may describe rows they do not see.
		transaction_t snapshot_start = 0;
		//! Reading the tables again costs a scan of both, so a graph that keeps changing
		//! waits for more and more statements to find it unchanged before it is read.
		LayoutKey stale_key;
		idx_t stale_binds = 0;
		idx_t backoff = 1;
		idx_t uses = 0;
	};
	mutex lock;
	unordered_map<uint64_t, Entry> entries;
};

optional_ptr<DuckTableEntry> NativeTableByName(ClientContext &context, const string &catalog_name,
                                               const string &schema_name, const string &table_name) {
	auto &catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
	auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(schema_name), Identifier(table_name),
	                              OnEntryNotFound::RETURN_NULL);
	if (!entry || !entry->Cast<TableCatalogEntry>().IsDuckTable()) {
		return nullptr;
	}
	return &entry->Cast<DuckTableEntry>();
}

optional_ptr<DuckTableEntry> NativeTable(ClientContext &context, const GqlElementTableBinding &table) {
	if (!StringUtil::CIEquals(table.ownership, "MANAGED") || !table.relation_sql.empty()) {
		return nullptr;
	}
	return NativeTableByName(context, table.catalog_name, table.schema_name, table.table_name);
}

bool HasUnsignedColumn(const DuckTableEntry &table, const string &column) {
	return table.ColumnExists(Identifier(column)) && table.GetColumn(Identifier(column)).Type() == LogicalType::UBIGINT;
}

string QualifiedName(const GqlElementTableBinding &table) {
	return GqlQuoteIdentifier(table.catalog_name) + "." + GqlQuoteIdentifier(table.schema_name) + "." +
	       GqlQuoteIdentifier(table.table_name);
}

//! Maps an ID to the block holding it by binary search, or to -1.
string SegmentOf(const GqlGraphLayout &layout, const string &column, idx_t first, idx_t last) {
	if (layout.segments.empty()) {
		return "-1";
	}
	if (first == last) {
		return "CASE WHEN " + column + " BETWEEN " + to_string(layout.segments[first].low) + " AND " +
		       to_string(layout.segments[first].high) + " THEN " + to_string(first) + " ELSE -1 END";
	}
	const auto middle = (first + last) / 2;
	return "CASE WHEN " + column + " < " + to_string(layout.segments[middle + 1].low) + " THEN " +
	       SegmentOf(layout, column, first, middle) + " ELSE " + SegmentOf(layout, column, middle + 1, last) + " END";
}

// Null when the layout cannot describe every vertex: a missing range would read as an empty label.
shared_ptr<GqlGraphLayout> ReadLayout(Connection &connection, const GqlTableGraphBinding &graph) {
	auto layout = make_shared_ptr<GqlGraphLayout>();
	const auto key = GqlQuoteIdentifier(graph.vertex.key_column);
	// A count can prove a range full only of distinct IDs: {1, 1, 4, 4} has the length and sum of 1..4.
	auto unique = GqlQuery(connection, "SELECT count(" + key + ") = count(DISTINCT " + key + ") FROM " +
	                                       QualifiedName(graph.vertex));
	if (unique->GetValue(0, 0).IsNull() || !unique->GetValue(0, 0).GetValue<bool>()) {
		return nullptr;
	}
	// The sum separates a full range from one where a repeated ID hides a missing one.
	auto rows = GqlQuery(connection, "SELECT " + GqlQuoteIdentifier(graph.vertex.label_column) + ", min(" + key +
	                                     "), max(" + key + "), count(*)::UBIGINT, count(*) = max(" + key + ") - min(" +
	                                     key + ") + 1 AND sum(" + key + "::HUGEINT) * 2 = (min(" + key +
	                                     ")::HUGEINT + max(" + key + ")::HUGEINT) * count(*) FROM " +
	                                     QualifiedName(graph.vertex) + " GROUP BY 1");
	if (rows->RowCount() > MAX_LABEL_GROUPS) {
		return nullptr;
	}
	for (idx_t row = 0; row < rows->RowCount(); row++) {
		GqlGraphLayout::Group group;
		auto labels = rows->GetValue(0, row);
		if (!labels.IsNull() && labels.type().id() == LogicalTypeId::LIST) {
			for (const auto &label : ListValue::GetChildren(labels)) {
				if (!label.IsNull()) {
					group.labels.push_back(label.ToString());
				}
			}
		} else if (!labels.IsNull()) {
			group.labels.push_back(labels.ToString());
		}
		group.count = rows->GetValue(3, row).GetValue<uint64_t>();
		layout->vertex_count += group.count;
		// Rows without an ID belong to no range.
		if (rows->GetValue(1, row).IsNull()) {
			continue;
		}
		group.low = rows->GetValue(1, row).GetValue<uint64_t>();
		group.high = rows->GetValue(2, row).GetValue<uint64_t>();
		group.dense = !rows->GetValue(4, row).IsNull() && rows->GetValue(4, row).GetValue<bool>();
		layout->groups.push_back(std::move(group));
	}
	std::sort(layout->groups.begin(), layout->groups.end(),
	          [](const GqlGraphLayout::Group &a, const GqlGraphLayout::Group &b) { return a.low < b.low; });
	for (idx_t index = 0; index < layout->groups.size(); index++) {
		const auto &group = layout->groups[index];
		if (layout->blocks.empty() || group.low > layout->blocks.back().high) {
			layout->blocks.push_back({group.low, group.high, 0, false, {}});
		}
		auto &block = layout->blocks.back();
		block.high = MaxValue(block.high, group.high);
		block.count += group.count;
		block.groups.push_back(index);
	}
	for (auto &block : layout->blocks) {
		// Unique IDs fill a range exactly when there are as many of them as the range is long.
		bool dense = block.count == block.high - block.low + 1;
		if (block.groups.size() == 1) {
			dense = layout->groups[block.groups[0]].dense;
		}
		block.dense = dense;
	}

	const auto source = GqlQuoteIdentifier(graph.edge_source_column), target = GqlQuoteIdentifier(graph.edge_target_column);
	// Every end of a group's range starts a new segment.
	vector<uint64_t> starts;
	for (const auto &group : layout->groups) {
		starts.push_back(group.low);
		if (group.high != NumericLimits<uint64_t>::Maximum()) {
			starts.push_back(group.high + 1);
		}
	}
	std::sort(starts.begin(), starts.end());
	starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
	for (idx_t index = 0; index < starts.size(); index++) {
		GqlGraphLayout::Segment segment;
		segment.low = starts[index];
		segment.high = index + 1 < starts.size() ? starts[index + 1] - 1 : NumericLimits<uint64_t>::Maximum();
		const auto length = static_cast<double>(segment.high - segment.low) + 1;
		double total = 0;
		for (idx_t group_index = 0; group_index < layout->groups.size(); group_index++) {
			const auto &group = layout->groups[group_index];
			if (group.low > segment.low) {
				break;
			}
			if (group.high < segment.high) {
				continue;
			}
			if (group.dense) {
				// Its range has no ID left for another group.
				segment.groups = {group_index};
				segment.shares = {1};
				total = 1;
				break;
			}
			// Its vertices are taken to lie evenly over its range.
			const auto share =
			    static_cast<double>(group.count) * length / (static_cast<double>(group.high - group.low) + 1);
			segment.groups.push_back(group_index);
			segment.shares.push_back(share);
			total += share;
		}
		if (segment.groups.empty()) {
			continue;
		}
		for (auto &share : segment.shares) {
			share /= total;
		}
		layout->segments.push_back(std::move(segment));
	}
	const auto last = layout->segments.empty() ? 0 : layout->segments.size() - 1;
	auto edges = GqlQuery(connection,
	                      "SELECT " + GqlQuoteIdentifier(graph.edge.label_column) + ", " +
	                          SegmentOf(*layout, source, 0, last) + ", " + SegmentOf(*layout, target, 0, last) +
	                          ", count(*)::UBIGINT, approx_count_distinct(" + source +
	                          ")::UBIGINT, approx_count_distinct(" + target +
	                          ")::UBIGINT, approx_count_distinct(rowid // " + to_string(DEFAULT_ROW_GROUP_SIZE) +
	                          ")::UBIGINT FROM " + QualifiedName(graph.edge) + " GROUP BY 1, 2, 3");
	for (idx_t row = 0; row < edges->RowCount(); row++) {
		layout->edge_count += edges->GetValue(3, row).GetValue<uint64_t>();
		if (edges->GetValue(0, row).IsNull()) {
			continue;
		}
		layout->triples[edges->GetValue(0, row).ToString()].push_back(
		    {edges->GetValue(1, row).GetValue<int64_t>(), edges->GetValue(2, row).GetValue<int64_t>(),
		     edges->GetValue(3, row).GetValue<uint64_t>(), edges->GetValue(4, row).GetValue<uint64_t>(),
		     edges->GetValue(5, row).GetValue<uint64_t>(), edges->GetValue(6, row).GetValue<uint64_t>()});
	}
	return layout;
}

shared_ptr<GqlGraphLayout> ReadPartitionedLayout(Connection &connection, const GqlTableGraphBinding &graph) {
	auto layout = make_shared_ptr<GqlGraphLayout>();
	if (graph.vertex.managed_partitions.size() > MAX_LABEL_GROUPS) {
		return nullptr;
	}
	unordered_map<uint64_t, uint64_t> vpart_low;
	unordered_map<uint64_t, uint64_t> vpart_count;
	for (const auto &vp : graph.vertex.managed_partitions) {
		auto native = NativeTableByName(*connection.context, vp.catalog_name, vp.schema_name, vp.table_name);
		// O(1) metadata fast path for DuckGQL-owned managed partition tables (unique __gql_id by construction).
		bool fast_loaded = false;
		if (native && vp.schema_name == "gql_data" && vp.key_column == "__gql_id") {
			const auto count = native->GetStorage().GetTotalRows();
			if (count == 0) {
				fast_loaded = true;
			} else {
				auto col_idx = native->GetColumn(Identifier(vp.key_column)).Logical().index;
				auto stats = native->GetStatistics(*connection.context, col_idx);
				if (stats && NumericStats::HasMinMax(*stats)) {
					const auto low = NumericStats::GetMin<uint64_t>(*stats);
					const auto high = NumericStats::GetMax<uint64_t>(*stats);
					GqlGraphLayout::Group group;
					group.labels = vp.static_labels;
					group.low = low;
					group.high = high;
					group.count = count;
					group.dense = (high >= low && count == high - low + 1);
					vpart_low[vp.element_table_id] = low;
					vpart_count[vp.element_table_id] = count;
					layout->vertex_count += count;
					layout->groups.push_back(std::move(group));
					fast_loaded = true;
				}
			}
		}
		if (fast_loaded) {
			continue;
		}
		auto qualified = GqlQuoteIdentifier(vp.catalog_name) + "." + GqlQuoteIdentifier(vp.schema_name) + "." +
		                 GqlQuoteIdentifier(vp.table_name);
		auto key = GqlQuoteIdentifier(vp.key_column);
		auto res = GqlQuery(connection, "SELECT min(" + key + "), max(" + key + "), count(*)::UBIGINT, count(" + key +
		                                    ") = count(DISTINCT " + key + "), count(*) = max(" + key + ") - min(" +
		                                    key + ") + 1 AND sum(" + key + "::HUGEINT) * 2 = (min(" + key +
		                                    ")::HUGEINT + max(" + key + ")::HUGEINT) * count(*) FROM " + qualified);
		if (res->RowCount() != 1) {
			return nullptr;
		}
		auto count = res->GetValue(2, 0).GetValue<uint64_t>();
		if (count == 0) {
			continue;
		}
		if (res->GetValue(3, 0).IsNull() || !res->GetValue(3, 0).GetValue<bool>() || res->GetValue(0, 0).IsNull()) {
			return nullptr;
		}
		GqlGraphLayout::Group group;
		group.labels = vp.static_labels;
		group.low = res->GetValue(0, 0).GetValue<uint64_t>();
		group.high = res->GetValue(1, 0).GetValue<uint64_t>();
		group.count = count;
		group.dense = !res->GetValue(4, 0).IsNull() && res->GetValue(4, 0).GetValue<bool>();
		vpart_low[vp.element_table_id] = group.low;
		vpart_count[vp.element_table_id] = count;
		layout->vertex_count += count;
		layout->groups.push_back(std::move(group));
	}
	std::sort(layout->groups.begin(), layout->groups.end(),
	          [](const GqlGraphLayout::Group &a, const GqlGraphLayout::Group &b) { return a.low < b.low; });
	for (idx_t index = 0; index < layout->groups.size(); index++) {
		const auto &group = layout->groups[index];
		if (layout->blocks.empty() || group.low > layout->blocks.back().high) {
			layout->blocks.push_back({group.low, group.high, 0, false, {}});
		}
		auto &block = layout->blocks.back();
		block.high = MaxValue(block.high, group.high);
		block.count += group.count;
		block.groups.push_back(index);
	}
	for (auto &block : layout->blocks) {
		bool dense = block.count == block.high - block.low + 1;
		if (block.groups.size() == 1) {
			dense = layout->groups[block.groups[0]].dense;
		}
		block.dense = dense;
	}
	vector<uint64_t> starts;
	for (const auto &group : layout->groups) {
		starts.push_back(group.low);
		if (group.high != NumericLimits<uint64_t>::Maximum()) {
			starts.push_back(group.high + 1);
		}
	}
	std::sort(starts.begin(), starts.end());
	starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
	for (idx_t index = 0; index < starts.size(); index++) {
		GqlGraphLayout::Segment segment;
		segment.low = starts[index];
		segment.high = index + 1 < starts.size() ? starts[index + 1] - 1 : NumericLimits<uint64_t>::Maximum();
		const auto length = static_cast<double>(segment.high - segment.low) + 1;
		double total = 0;
		for (idx_t group_index = 0; group_index < layout->groups.size(); group_index++) {
			const auto &group = layout->groups[group_index];
			if (group.low > segment.low) {
				break;
			}
			if (group.high < segment.high) {
				continue;
			}
			if (group.dense) {
				segment.groups = {group_index};
				segment.shares = {1};
				total = 1;
				break;
			}
			const auto share =
			    static_cast<double>(group.count) * length / (static_cast<double>(group.high - group.low) + 1);
			segment.groups.push_back(group_index);
			segment.shares.push_back(share);
			total += share;
		}
		if (segment.groups.empty()) {
			continue;
		}
		for (auto &share : segment.shares) {
			share /= total;
		}
		layout->segments.push_back(std::move(segment));
	}
	const auto last = layout->segments.empty() ? 0 : layout->segments.size() - 1;
	auto find_segment_for_id = [&](uint64_t id) -> int64_t {
		for (idx_t s = 0; s < layout->segments.size(); s++) {
			if (id >= layout->segments[s].low && id <= layout->segments[s].high) {
				return NumericCast<int64_t>(s);
			}
		}
		return -1;
	};
	for (const auto &ep : graph.edge.managed_partitions) {
		if (ep.static_labels.empty()) {
			continue;
		}
		// O(1) metadata fast path when edge partition endpoints map cleanly to dense vertex partitions.
		auto native = NativeTableByName(*connection.context, ep.catalog_name, ep.schema_name, ep.table_name);
		auto src_low_it = vpart_low.find(ep.source_table_id);
		auto dst_low_it = vpart_low.find(ep.target_table_id);
		if (native && src_low_it != vpart_low.end() && dst_low_it != vpart_low.end()) {
			const auto src_seg = find_segment_for_id(src_low_it->second);
			const auto dst_seg = find_segment_for_id(dst_low_it->second);
			if (src_seg >= 0 && dst_seg >= 0) {
				const auto cnt = native->GetStorage().GetTotalRows();
				if (cnt == 0) {
					continue;
				}
				const auto row_groups = (cnt + DEFAULT_ROW_GROUP_SIZE - 1) / DEFAULT_ROW_GROUP_SIZE;
				auto src_stats =
				    native->GetStatistics(*connection.context, native->GetColumn(Identifier(ep.source_column)).Logical().index);
				auto dst_stats =
				    native->GetStatistics(*connection.context, native->GetColumn(Identifier(ep.target_column)).Logical().index);
				auto src_ndv = src_stats ? src_stats->GetDistinctCount() : 0;
				auto dst_ndv = dst_stats ? dst_stats->GetDistinctCount() : 0;
				const auto src_cap = MinValue<uint64_t>(cnt, vpart_count[ep.source_table_id]);
				const auto dst_cap = MinValue<uint64_t>(cnt, vpart_count[ep.target_table_id]);
				const auto distinct_src = src_ndv > 0 ? MinValue<uint64_t>(src_ndv, src_cap) : src_cap;
				const auto distinct_dst = dst_ndv > 0 ? MinValue<uint64_t>(dst_ndv, dst_cap) : dst_cap;
				layout->edge_count += cnt;
				layout->triples[ep.static_labels[0]].push_back(
				    {src_seg, dst_seg, cnt, distinct_src, distinct_dst, row_groups});
				continue;
			}
		}
		auto qualified = GqlQuoteIdentifier(ep.catalog_name) + "." + GqlQuoteIdentifier(ep.schema_name) + "." +
		                 GqlQuoteIdentifier(ep.table_name);
		auto source = GqlQuoteIdentifier(ep.source_column);
		auto target = GqlQuoteIdentifier(ep.target_column);
		auto edges = GqlQuery(connection,
		                      "SELECT " + SegmentOf(*layout, source, 0, last) + ", " +
		                          SegmentOf(*layout, target, 0, last) + ", count(*)::UBIGINT, approx_count_distinct(" +
		                          source + ")::UBIGINT, approx_count_distinct(" + target +
		                          ")::UBIGINT, approx_count_distinct(rowid // " + to_string(DEFAULT_ROW_GROUP_SIZE) +
		                          ")::UBIGINT FROM " + qualified + " GROUP BY 1, 2");
		for (idx_t row = 0; row < edges->RowCount(); row++) {
			auto cnt = edges->GetValue(2, row).GetValue<uint64_t>();
			layout->edge_count += cnt;
			layout->triples[ep.static_labels[0]].push_back(
			    {edges->GetValue(0, row).GetValue<int64_t>(), edges->GetValue(1, row).GetValue<int64_t>(), cnt,
			     edges->GetValue(3, row).GetValue<uint64_t>(), edges->GetValue(4, row).GetValue<uint64_t>(),
			     edges->GetValue(5, row).GetValue<uint64_t>()});
		}
	}
	return layout;
}

} // namespace

shared_ptr<const GqlGraphLayout> GqlTryGetGraphLayout(ClientContext &context, const GqlTableGraphBinding &graph) {
	Value enabled;
	if (context.TryGetCurrentSetting(Identifier("gql_graph_layout"), enabled) && !enabled.IsNull() &&
	    !enabled.GetValue<bool>()) {
		return nullptr;
	}
	const bool partitioned = graph.vertex.IsPartitionedManaged() && graph.edge.IsPartitionedManaged();
	// The tables are read through another connection, which cannot see this transaction's writes.
	if (!context.transaction.IsAutoCommit() ||
	    !StringUtil::CIEquals(graph.vertex.catalog_name, graph.edge.catalog_name)) {
		return nullptr;
	}
	if (!partitioned && (graph.vertex.label_column.empty() || !graph.vertex.static_labels.empty() ||
	                     graph.edge.label_column.empty() || graph.edge.label_is_list ||
	                     !graph.edge.static_labels.empty())) {
		return nullptr;
	}
	vector<optional_ptr<DuckTableEntry>> vertex_tables;
	vector<optional_ptr<DuckTableEntry>> edge_tables;
	if (partitioned) {
		for (const auto &vp : graph.vertex.managed_partitions) {
			auto t = NativeTableByName(context, vp.catalog_name, vp.schema_name, vp.table_name);
			if (!t || !HasUnsignedColumn(*t, vp.key_column)) {
				return nullptr;
			}
			vertex_tables.push_back(t);
		}
		for (const auto &ep : graph.edge.managed_partitions) {
			auto t = NativeTableByName(context, ep.catalog_name, ep.schema_name, ep.table_name);
			if (!t || !HasUnsignedColumn(*t, ep.source_column) || !HasUnsignedColumn(*t, ep.target_column)) {
				return nullptr;
			}
			edge_tables.push_back(t);
		}
		if (vertex_tables.empty() || edge_tables.empty()) {
			return nullptr;
		}
	} else {
		auto vertex_table = NativeTable(context, graph.vertex), edge_table = NativeTable(context, graph.edge);
		if (!vertex_table || !edge_table || !HasUnsignedColumn(*vertex_table, graph.vertex.key_column) ||
		    !HasUnsignedColumn(*edge_table, graph.edge_source_column) ||
		    !HasUnsignedColumn(*edge_table, graph.edge_target_column)) {
			return nullptr;
		}
		vertex_tables.push_back(vertex_table);
		edge_tables.push_back(edge_table);
	}
	auto database = DatabaseManager::Get(context).GetDatabase(context, Identifier(graph.vertex.catalog_name));
	if (!database || !database->GetCatalog().IsDuckCatalog()) {
		return nullptr;
	}
	auto read_key = [&]() {
		LayoutKey key;
		key.graph_version = graph.graph_version;
		key.writes = GqlReadGraphWriteToken(context, graph);
		for (auto t : vertex_tables) {
			key.vertex_oid = (key.vertex_oid * 1315423911ULL) ^ t->oid;
			key.vertex_rows += t->GetStorage().GetTotalRows();
		}
		for (auto t : edge_tables) {
			key.edge_oid = (key.edge_oid * 1315423911ULL) ^ t->oid;
			key.edge_rows += t->GetStorage().GetTotalRows();
		}
		return key;
	};
	const auto key = read_key();
	if (key.writes.writes_in_flight > 0) {
		return nullptr;
	}
	auto cache = ObjectCache::GetObjectCache(context).GetOrCreate<GqlLayoutCache>(GqlLayoutCache::ObjectType());
	{
		lock_guard<mutex> guard(cache->lock);
		auto &entry = cache->entries[graph.graph_id];
		if (entry.read && entry.key == key) {
			if (!entry.layout) {
				return nullptr;
			}
			if (DuckTransaction::Get(context, *database).start_time < entry.snapshot_start &&
			    !GqlNoWriteSinceQueryBegin(context)) {
				return nullptr;
			}
			entry.uses++;
			return entry.layout;
		}
		if (!partitioned) {
			if (!(entry.stale_key == key)) {
				entry.stale_key = key;
				entry.stale_binds = 0;
			}
			if (++entry.stale_binds < entry.backoff) {
				return nullptr;
			}
		}
	}
	shared_ptr<GqlGraphLayout> layout;
	transaction_t snapshot_start;
	{
		Connection connection(*context.db);
		connection.BeginTransaction();
		layout = partitioned ? ReadPartitionedLayout(connection, graph) : ReadLayout(connection, graph);
		snapshot_start = DuckTransaction::Get(*connection.context, *database).start_time;
		connection.Commit();
	}
	// A write planned while the tables were being read may or may not be in what was read.
	if (!(read_key() == key)) {
		return nullptr;
	}
	lock_guard<mutex> guard(cache->lock);
	auto &entry = cache->entries[graph.graph_id];
	if (entry.read) {
		entry.backoff = partitioned ? 1
		                            : (entry.uses < 4 * entry.backoff ? MinValue(entry.backoff * 2, MAX_RECOMPUTE_BACKOFF)
		                                                              : MaxValue<idx_t>(entry.backoff / 2, 1));
	}
	entry.layout = layout;
	entry.read = true;
	entry.key = key;
	entry.snapshot_start = snapshot_start;
	entry.uses = 0;
	entry.stale_binds = 0;
	// This statement began before the tables were read, so it sees the same rows only if no write intervened.
	if (!layout || !GqlNoWriteSinceQueryBegin(context)) {
		return nullptr;
	}
	return layout;
}

namespace {

struct ElementScanBindData : TableScanBindData {
	explicit ElementScanBindData(TableCatalogEntry &table) : TableScanBindData(table) {
	}

	idx_t rows = 0;
	//! Logical column index to the distinct values the scan returns in it.
	unordered_map<idx_t, idx_t> distinct;

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const ElementScanBindData *>(&other_p);
		return other && TableScanBindData::Equals(other_p) && other->rows == rows && other->distinct == distinct;
	}
	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<ElementScanBindData>(table);
		result->is_index_scan = is_index_scan;
		result->is_create_index = is_create_index;
		result->column_ids = column_ids;
		result->order_options = order_options ? make_uniq<RowGroupOrderOptions>(*order_options) : nullptr;
		result->partitions_to_scan =
		    partitions_to_scan ? make_uniq<unordered_set<idx_t>>(*partitions_to_scan) : nullptr;
		result->rows = rows;
		result->distinct = distinct;
		return std::move(result);
	}
};

unique_ptr<FunctionData> ElementScanBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<Identifier> &names) {
	auto &catalog = Catalog::GetCatalog(context, Identifier(input.inputs[0].GetValue<string>()));
	auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(input.inputs[1].GetValue<string>()),
	                              Identifier(input.inputs[2].GetValue<string>()), OnEntryNotFound::THROW_EXCEPTION);
	auto &table = entry->Cast<TableCatalogEntry>();
	if (!table.IsDuckTable()) {
		throw BinderException("gql_element_scan reads native tables only");
	}
	auto result = make_uniq<ElementScanBindData>(table);
	result->rows = LossyNumericCast<idx_t>(MaxValue<double>(input.inputs[3].GetValue<double>(), 0));
	const auto &columns = ListValue::GetChildren(input.inputs[4]);
	const auto &distinct = ListValue::GetChildren(input.inputs[5]);
	if (columns.size() != distinct.size()) {
		throw BinderException("gql_element_scan needs one distinct count per column");
	}
	for (auto &column : table.GetColumns().Logical()) {
		types.push_back(column.Type());
		names.push_back(column.Name());
	}
	for (idx_t index = 0; index < columns.size(); index++) {
		auto &column = table.GetColumn(Identifier(columns[index].GetValue<string>()));
		result->distinct[column.Logical().index] =
		    MaxValue<idx_t>(LossyNumericCast<idx_t>(MaxValue<double>(distinct[index].GetValue<double>(), 1)), 1);
	}
	return std::move(result);
}

unique_ptr<NodeStatistics> ElementScanCardinality(ClientContext &context, const FunctionData *bind_data) {
	auto native = TableScanFunction::GetFunction().cardinality(context, bind_data);
	auto rows = bind_data->Cast<ElementScanBindData>().rows;
	if (!native || !native->has_max_cardinality) {
		return make_uniq<NodeStatistics>(rows);
	}
	return make_uniq<NodeStatistics>(rows, MaxValue(rows, native->max_cardinality));
}

unique_ptr<BaseStatistics> ElementScanStatistics(ClientContext &context, TableFunctionGetStatisticsInput &input) {
	// Bounds and null counts stay the table's own, so they hold for every row the scan can return.
	auto result = TableScanFunction::GetFunction().statistics_extended(context, input);
	auto &bind_data = input.bind_data->Cast<ElementScanBindData>();
	auto entry = bind_data.distinct.find(input.column_index.GetPrimaryIndex());
	if (result && entry != bind_data.distinct.end()) {
		result->SetDistinctCount(entry->second);
	}
	return result;
}

// Fine-grained morsel-driven parallel scan for partitioned tables whose compact row-group
// count is smaller than the thread pool (e.g. a 226K-row KNOWS table has only 2 DuckDB
// 122,880-row groups, which would otherwise starve 4+ threads on heavy downstream joins).
constexpr idx_t ELEMENT_SCAN_MORSEL_ROWS = 16384; // 8 * STANDARD_VECTOR_SIZE

struct ElementScanMorsel {
	SegmentNode<RowGroup> *rg_node = nullptr;
	idx_t start_vector = 0;
	idx_t end_row = 0;
};

struct ElementScanGlobalState : GlobalTableFunctionState {
	bool use_morsels = false;
	unique_ptr<GlobalTableFunctionState> native_global;
	shared_ptr<RowGroupCollection> collection;
	shared_ptr<RowGroupSegmentTree> row_groups;
	vector<StorageIndex> storage_ids;
	vector<idx_t> projection_ids;
	vector<LogicalType> scanned_types;
	optional_ptr<TableFilterSet> filters;
	idx_t total_rows = 0;
	idx_t max_threads = 1;
	vector<ElementScanMorsel> morsels;
	atomic<idx_t> next_morsel {0};
	atomic<idx_t> scanned_rows {0};

	idx_t MaxThreads() const override {
		return use_morsels ? max_threads : native_global->MaxThreads();
	}
};

struct ElementScanLocalState : LocalTableFunctionState {
	unique_ptr<LocalTableFunctionState> native_local;
	TableScanState scan_state;
	DataChunk all_columns;
	bool has_active_morsel = false;
	idx_t batch_index = 0;
	idx_t rows_scanned = 0;
};

unique_ptr<GlobalTableFunctionState> ElementScanGlobalInit(ClientContext &context, TableFunctionInitInput &input) {
	auto result = make_uniq<ElementScanGlobalState>();
	auto &bind_data = input.bind_data->Cast<ElementScanBindData>();
	auto &duck_table = bind_data.table.Cast<DuckTableEntry>();
	auto &storage = duck_table.GetStorage();
	const auto available_threads = NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	const auto total_rows = storage.GetTotalRows();
	const auto rg_count = storage.GetRowGroupCount();
	bool eligible = available_threads > 1 && total_rows >= ELEMENT_SCAN_MORSEL_ROWS &&
	                rg_count < available_threads * 2 && !bind_data.is_index_scan && !bind_data.order_options &&
	                !bind_data.partitions_to_scan && !input.sample_options &&
	                !LocalStorage::Get(context, duck_table.catalog).GetStorage(storage);
	if (eligible) {
		for (const auto &col : input.column_indexes) {
			if (col.IsVirtualColumn()) {
				eligible = false;
				break;
			}
		}
	}
	if (eligible) {
		result->collection = storage.GetRowGroupCollection();
		result->row_groups = result->collection->GetRowGroups();
		for (auto rg = result->row_groups->GetRootSegment(); rg; rg = result->row_groups->GetNextSegment(*rg)) {
			const auto rg_start = rg->GetRowStart();
			const auto rg_end = rg_start + rg->GetNode().count;
			for (idx_t pos = rg_start; pos < rg_end; pos += ELEMENT_SCAN_MORSEL_ROWS) {
				const auto start_vec = (pos - rg_start) / STANDARD_VECTOR_SIZE;
				const auto end_row = MinValue<idx_t>(pos + ELEMENT_SCAN_MORSEL_ROWS, rg_end);
				result->morsels.push_back({rg.get(), start_vec, end_row});
			}
		}
		if (result->morsels.size() > rg_count) {
			result->use_morsels = true;
			result->total_rows = total_rows;
			result->filters = input.filters;
			result->projection_ids = input.projection_ids;
			result->storage_ids.reserve(input.column_indexes.size());
			const auto &table_types = result->collection->GetTypes();
			for (const auto &col : input.column_indexes) {
				auto sid = bind_data.table.GetStorageIndex(col);
				result->storage_ids.push_back(sid);
				result->scanned_types.push_back(table_types[sid.GetPrimaryIndex()]);
			}
			result->max_threads = MinValue<idx_t>(available_threads, result->morsels.size());
			return std::move(result);
		}
	}
	auto native = TableScanFunction::GetFunction();
	result->native_global = native.init_global(context, input);
	return std::move(result);
}

unique_ptr<LocalTableFunctionState> ElementScanLocalInit(ExecutionContext &context, TableFunctionInitInput &input,
                                                         GlobalTableFunctionState *global_p) {
	auto &global = global_p->Cast<ElementScanGlobalState>();
	auto local = make_uniq<ElementScanLocalState>();
	if (!global.use_morsels) {
		auto native = TableScanFunction::GetFunction();
		local->native_local = native.init_local(context, input, global.native_global.get());
		return std::move(local);
	}
	local->scan_state.Initialize(global.storage_ids, context.client, global.filters, nullptr, global.total_rows);
	local->scan_state.table_state.row_groups = global.row_groups;
	if (!global.projection_ids.empty()) {
		local->all_columns.Initialize(context.client, global.scanned_types);
	}
	return std::move(local);
}

void ElementScanFunc(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ElementScanGlobalState>();
	auto &local = data_p.local_state->Cast<ElementScanLocalState>();
	if (!global.use_morsels) {
		TableFunctionInput native_input(data_p.bind_data, local.native_local.get(), global.native_global.get());
		TableScanFunction::GetFunction().function(context, native_input, output);
		return;
	}
	auto &bind_data = data_p.bind_data->Cast<ElementScanBindData>();
	auto &duck_table = bind_data.table.Cast<DuckTableEntry>();
	auto &tx = DuckTransaction::Get(context, duck_table.catalog);
	const bool remove_filters = !global.projection_ids.empty();
	while (true) {
		if (!local.has_active_morsel) {
			const auto morsel_idx = global.next_morsel.fetch_add(1, std::memory_order_relaxed);
			if (morsel_idx >= global.morsels.size()) {
				return;
			}
			const auto &morsel = global.morsels[morsel_idx];
			local.batch_index = morsel_idx;
			local.scan_state.table_state.batch_index = morsel_idx;
			if (!RowGroupCollection::InitializeScanInRowGroup(context, local.scan_state.table_state, *global.collection,
			                                                  *morsel.rg_node, morsel.start_vector, morsel.end_row)) {
				continue;
			}
			local.has_active_morsel = true;
		}
		const auto prev_scanned = local.scan_state.table_state.rows_scanned;
		if (remove_filters) {
			local.all_columns.Reset();
			local.scan_state.table_state.Scan(tx, local.all_columns);
			if (local.all_columns.size() > 0) {
				output.ReferenceColumns(local.all_columns, global.projection_ids);
				const auto delta = local.scan_state.table_state.rows_scanned - prev_scanned;
				local.rows_scanned += delta;
				global.scanned_rows.fetch_add(delta, std::memory_order_relaxed);
				return;
			}
		} else {
			local.scan_state.table_state.Scan(tx, output);
			if (output.size() > 0) {
				const auto delta = local.scan_state.table_state.rows_scanned - prev_scanned;
				local.rows_scanned += delta;
				global.scanned_rows.fetch_add(delta, std::memory_order_relaxed);
				return;
			}
		}
		const auto delta = local.scan_state.table_state.rows_scanned - prev_scanned;
		local.rows_scanned += delta;
		global.scanned_rows.fetch_add(delta, std::memory_order_relaxed);
		local.scan_state.table_state.ReleasePins();
		local.has_active_morsel = false;
	}
}

double ElementScanProgress(ClientContext &context, const FunctionData *bind_data,
                           const GlobalTableFunctionState *global_p) {
	auto &global = global_p->Cast<ElementScanGlobalState>();
	if (!global.use_morsels) {
		return TableScanFunction::GetFunction().table_scan_progress(context, bind_data, global.native_global.get());
	}
	if (global.total_rows == 0) {
		return 100.0;
	}
	return MinValue<double>(100.0, 100.0 * static_cast<double>(global.scanned_rows.load()) /
	                                   static_cast<double>(global.total_rows));
}

void ElementScanGetMetrics(TableFunctionGetMetricsInput &input) {
	auto &global = input.global_state->Cast<ElementScanGlobalState>();
	auto &local = input.local_state->Cast<ElementScanLocalState>();
	if (!global.use_morsels) {
		TableFunctionGetMetricsInput native_input(input.context, input.bind_data, local.native_local.get(),
		                                          global.native_global.get(), input.operator_metrics);
		TableScanFunction::GetFunction().get_metrics(native_input);
		return;
	}
	input.operator_metrics.rows_scanned = local.rows_scanned;
	input.operator_metrics.row_groups_scanned = 0;
	input.operator_metrics.total_row_groups_to_scan = global.morsels.size();
}

OperatorPartitionData ElementScanGetPartitionData(ClientContext &context, TableFunctionGetPartitionInput &input) {
	auto &global = input.global_state->Cast<ElementScanGlobalState>();
	auto &local = input.local_state->Cast<ElementScanLocalState>();
	if (!global.use_morsels) {
		TableFunctionGetPartitionInput native_input(input.bind_data, local.native_local.get(),
		                                            global.native_global.get(), input.partition_info);
		return TableScanFunction::GetFunction().get_partition_data(context, native_input);
	}
	return OperatorPartitionData(local.batch_index);
}

} // namespace

TableFunction GqlElementScanFunction() {
	// DuckDB's own table scan under another name: custom planner stats plus fine-grained
	// morsel-driven parallel scanning when compact partitioned tables have fewer row groups than threads.
	auto native = TableScanFunction::GetFunction();
	TableFunction result("gql_element_scan",
	                     {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                      LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::DOUBLE)},
	                     ElementScanFunc, ElementScanBind, ElementScanGlobalInit, ElementScanLocalInit);
	result.statistics_extended = ElementScanStatistics;
	result.cardinality = ElementScanCardinality;
	// A plan with this scan is not one DuckDB can write down and read back, which also keeps its
	// common subplan optimizer from sharing a scan between joins on different columns of it.
	result.verify_serialization = false;
	result.dependency = native.dependency;
	result.get_metrics = ElementScanGetMetrics;
	result.to_string = native.to_string;
	result.table_scan_progress = ElementScanProgress;
	result.get_partition_data = ElementScanGetPartitionData;
	result.get_partition_stats = native.get_partition_stats;
	result.get_table_entry = native.get_table_entry;
	result.projection_pushdown = true;
	result.filter_pushdown = true;
	result.filter_prune = true;
	result.pushdown_expression = native.pushdown_expression;
	result.get_virtual_columns = native.get_virtual_columns;
	result.get_row_id_columns = native.get_row_id_columns;
	result.supports_pushdown_extract = native.supports_pushdown_extract;
	return result;
}

namespace {

struct LayoutBindData : TableFunctionData {
	string graph_name;
};
struct LayoutScanState : GlobalTableFunctionState {
	shared_ptr<const GqlGraphLayout> layout;
	vector<vector<Value>> rows;
	idx_t position = 0;
};

unique_ptr<FunctionData> LayoutBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	auto result = make_uniq<LayoutBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	names = {"kind",         "name",         "low",     "high",    "rows",      "id_ranges",
	         "source_block", "target_block", "sources", "targets", "row_groups"};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT,
	         LogicalType::UBIGINT, LogicalType::BOOLEAN, LogicalType::BIGINT,  LogicalType::BIGINT,
	         LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT};
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> LayoutInit(ClientContext &context, TableFunctionInitInput &input) {
	auto result = make_uniq<LayoutScanState>();
	GqlTableGraphBinding graph;
	const auto &name = input.bind_data->Cast<LayoutBindData>().graph_name;
	if (!GqlTryLoadTableGraph(context, name, graph)) {
		throw InvalidInputException("Graph '%s' has no table storage", name);
	}
	result->layout = GqlTryGetGraphLayout(context, graph);
	if (!result->layout) {
		return std::move(result);
	}
	const auto &layout = *result->layout;
	for (const auto &group : layout.groups) {
		vector<GqlIdRange> ranges;
		const auto labels = StringUtil::Join(group.labels, ";");
		result->rows.push_back({Value("labels"), Value(labels), Value::UBIGINT(group.low), Value::UBIGINT(group.high),
		                        Value::UBIGINT(group.count), Value::BOOLEAN(layout.LabelRanges(labels, ranges)),
		                        Value(LogicalType::BIGINT), Value(LogicalType::BIGINT), Value(LogicalType::UBIGINT),
		                        Value(LogicalType::UBIGINT), Value(LogicalType::UBIGINT)});
	}
	for (const auto &type : layout.triples) {
		for (const auto &triple : type.second) {
			result->rows.push_back({Value("edges"), Value(type.first), Value(LogicalType::UBIGINT),
			                        Value(LogicalType::UBIGINT), Value::UBIGINT(triple.edges),
			                        Value(LogicalType::BOOLEAN), Value::BIGINT(triple.source_segment),
			                        Value::BIGINT(triple.target_segment), Value::UBIGINT(triple.sources),
			                        Value::UBIGINT(triple.targets), Value::UBIGINT(triple.row_groups)});
		}
	}
	return std::move(result);
}

void LayoutRead(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LayoutScanState>();
	auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.position);
	for (idx_t row = 0; row < count; row++) {
		const auto &values = state.rows[state.position++];
		for (idx_t column = 0; column < values.size(); column++) {
			output.SetValue(column, row, values[column]);
		}
	}
	output.SetChildCardinality(count);
}

} // namespace

TableFunction GqlGraphLayoutFunction() {
	return TableFunction("gql_graph_layout", {LogicalType::VARCHAR}, LayoutRead, LayoutBind, LayoutInit);
}

} // namespace duckdb
