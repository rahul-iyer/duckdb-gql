#include "gql_algorithms.hpp"

#include "gql_analytics.hpp"
#include "gql_catalog.hpp"
#include "gql_csr.hpp"
#include "gql_parallel.hpp"
#include "gql_projection.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

namespace duckdb {

static const vector<GqlProcedureDefinition> &AlgorithmProcedures() {
	static const vector<GqlProcedureDefinition> procedures = {
	    {"algo",
	     "bfs",
	     GqlProcedureInputMode::BATCH,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"frontier", {GqlTypeId::ELEMENT_ID, false}, GqlProcedureArgumentMode::INPUT},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true},
	      {"edge_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true},
	      {"target_vertex_id", {GqlTypeId::INTEGER, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"depth", {GqlTypeId::INTEGER, false}},
	      {"parent_vertex_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"edge_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"visit_order", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "dfs",
	     GqlProcedureInputMode::BATCH,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"frontier", {GqlTypeId::ELEMENT_ID, false}, GqlProcedureArgumentMode::INPUT},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"depth", {GqlTypeId::INTEGER, false}},
	      {"parent_vertex_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"edge_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"visit_order", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "sssp",
	     GqlProcedureInputMode::BATCH,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"source", {GqlTypeId::ELEMENT_ID, false}, GqlProcedureArgumentMode::INPUT},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true},
	      {"edge_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true},
	      {"target_vertex_id", {GqlTypeId::INTEGER, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"distance", {GqlTypeId::INTEGER, false}},
	      {"parent_vertex_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"edge_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"settled_order", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "weighted_sssp",
	     GqlProcedureInputMode::BATCH,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"source", {GqlTypeId::ELEMENT_ID, false}, GqlProcedureArgumentMode::INPUT},
	      {"weight_property", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true},
	      {"edge_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true},
	      {"target_vertex_id", {GqlTypeId::INTEGER, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"distance", {GqlTypeId::DOUBLE, false}},
	      {"parent_vertex_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"edge_id", {GqlTypeId::ELEMENT_ID, true}},
	      {"settled_order", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "shortest_path_length",
	     GqlProcedureInputMode::BATCH,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"source", {GqlTypeId::ELEMENT_ID, false}, GqlProcedureArgumentMode::INPUT},
	      {"target", {GqlTypeId::ELEMENT_ID, false}, GqlProcedureArgumentMode::INPUT},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true},
	      {"edge_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"distance", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "pagerank",
	     GqlProcedureInputMode::NONE,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"rank", {GqlTypeId::DOUBLE, false}},
	      {"iterations", {GqlTypeId::INTEGER, false}},
	      {"converged", {GqlTypeId::BOOLEAN, false}}}},
	    {"algo",
	     "personalized_pagerank",
	     GqlProcedureInputMode::BATCH,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"source", {GqlTypeId::ELEMENT_ID, false}, GqlProcedureArgumentMode::INPUT},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"rank", {GqlTypeId::DOUBLE, false}},
	      {"iterations", {GqlTypeId::INTEGER, false}},
	      {"converged", {GqlTypeId::BOOLEAN, false}}}},
	    {"algo",
	     "wcc",
	     GqlProcedureInputMode::NONE,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"component_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"component_size", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "scc",
	     GqlProcedureInputMode::NONE,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"component_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"component_size", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "degree",
	     GqlProcedureInputMode::NONE,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"out_degree", {GqlTypeId::INTEGER, false}},
	      {"in_degree", {GqlTypeId::INTEGER, false}},
	      {"total_degree", {GqlTypeId::INTEGER, false}}}},
	    {"algo",
	     "closeness",
	     GqlProcedureInputMode::NONE,
	     {{"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
	      {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}},
	     {{"vertex_id", {GqlTypeId::ELEMENT_ID, false}},
	      {"reachable_count", {GqlTypeId::INTEGER, false}},
	      {"distance_sum", {GqlTypeId::INTEGER, false}},
	      {"closeness_centrality", {GqlTypeId::DOUBLE, false}}}}};
	return procedures;
}

const GqlProcedureDefinition *GqlFindProcedure(const string &procedure_namespace, const string &name) {
	for (const auto *procedures : {&AlgorithmProcedures(), &GqlAnalyticsProcedures()}) {
		for (const auto &procedure : *procedures) {
			if (StringUtil::CIEquals(procedure.procedure_namespace, procedure_namespace) &&
			    StringUtil::CIEquals(procedure.name, name)) {
				return &procedure;
			}
		}
	}
	return nullptr;
}

static constexpr const char *GQL_ALGORITHM_METRICS_STATE_KEY = "gql_algorithm_metrics_state";

struct GqlAlgorithmMetrics {
	string graph_name;
	string algorithm;
	bool csr_built = false;
	double csr_seconds = 0;
	double initialization_seconds = 0;
	double iteration_seconds = 0;
	double output_seconds = 0;
	double total_seconds = 0;
	idx_t worker_count = 1;
	idx_t vertex_count = 0;
	idx_t edge_count = 0;
	idx_t iterations = 0;
	bool converged = false;
};

struct GqlAlgorithmMetricsState : ClientContextState {
	unordered_map<string, shared_ptr<GqlAlgorithmMetrics>> latest;
};

static string AlgorithmMetricsKey(const string &graph_name, const string &algorithm) {
	return StringUtil::Lower(graph_name) + "\n" + StringUtil::Lower(algorithm);
}

static double ElapsedSeconds(const std::chrono::steady_clock::time_point &start) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

static void PublishAlgorithmMetrics(ClientContext &context, const shared_ptr<GqlAlgorithmMetrics> &metrics) {
	auto state = context.registered_state->GetOrCreate<GqlAlgorithmMetricsState>(GQL_ALGORITHM_METRICS_STATE_KEY);
	state->latest[AlgorithmMetricsKey(metrics->graph_name, metrics->algorithm)] = metrics;
}

enum class CsrDirection : uint8_t { OUT, IN, BOTH };

static const Value *NamedParameter(const TableFunctionBindInput &input, const string &name) {
	auto entry = input.named_parameters.find(Identifier(name));
	return entry == input.named_parameters.end() ? nullptr : &entry->second;
}

static string ReadLabelParameter(const TableFunctionBindInput &input, const string &name) {
	auto value = NamedParameter(input, name);
	return value && !value->IsNull() ? StringUtil::Lower(value->GetValue<string>()) : string();
}

static string ReadVertexLabel(const TableFunctionBindInput &input, idx_t positional_index) {
	auto named = ReadLabelParameter(input, "vertex_label");
	string positional;
	if (input.inputs.size() > positional_index && !input.inputs[positional_index].IsNull()) {
		positional = StringUtil::Lower(input.inputs[positional_index].GetValue<string>());
	}
	if (!named.empty() && !positional.empty()) {
		throw BinderException("GQL algorithm vertex_label cannot be both positional and named");
	}
	return positional.empty() ? named : positional;
}

static CsrDirection ReadDirection(const TableFunctionBindInput &input) {
	auto value = NamedParameter(input, "direction");
	auto direction = value && !value->IsNull() ? StringUtil::Lower(value->GetValue<string>()) : "out";
	if (direction == "out") {
		return CsrDirection::OUT;
	}
	if (direction == "in") {
		return CsrDirection::IN;
	}
	if (direction == "both") {
		return CsrDirection::BOTH;
	}
	throw BinderException("GQL CSR traversal direction must be 'out', 'in', or 'both'");
}

static GqlCsrCapabilities AlgorithmCsrCapabilities(CsrDirection direction, const string &edge_label,
                                                   const string &vertex_label, bool edge_ids = false) {
	GqlCsrCapabilities capabilities = 0;
	if (direction != CsrDirection::IN) {
		capabilities |= GQL_CSR_OUTGOING;
	}
	if (direction != CsrDirection::OUT) {
		capabilities |= GQL_CSR_INCOMING;
	}
	if (edge_ids) {
		capabilities |= GQL_CSR_EDGE_IDS;
	}
	if (!edge_label.empty()) {
		capabilities |= GQL_CSR_EDGE_LABELS;
	}
	if (!vertex_label.empty()) {
		capabilities |= GQL_CSR_VERTEX_LABELS;
	}
	return capabilities;
}

struct TraversalBindData : TableFunctionData {
	string graph_name;
	uint64_t start_vertex_id;
	CsrDirection direction = CsrDirection::OUT;
	idx_t max_depth = std::numeric_limits<idx_t>::max();
	string edge_label;
	string vertex_label;
	bool has_target = false;
	uint64_t target_vertex_id = 0;
};

static unique_ptr<FunctionData> ReadTraversalBind(TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                                  vector<Identifier> &names, idx_t vertex_label_position) {
	if ((input.inputs.size() != 2 && input.inputs.size() != 3) || input.inputs[0].IsNull() ||
	    input.inputs[1].IsNull()) {
		throw BinderException("GQL CSR traversal requires a graph name and start vertex ID");
	}
	auto result = make_uniq<TraversalBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	auto start_vertex_id = input.inputs[1].GetValue<int64_t>();
	if (start_vertex_id < 0) {
		throw BinderException("GQL CSR start vertex ID must be non-negative");
	}
	result->start_vertex_id = NumericCast<uint64_t>(start_vertex_id);
	result->direction = ReadDirection(input);
	if (auto value = NamedParameter(input, "max_depth")) {
		if (!value->IsNull()) {
			auto max_depth = value->GetValue<int64_t>();
			if (max_depth < 0) {
				throw BinderException("GQL CSR max_depth must be non-negative");
			}
			result->max_depth = NumericCast<idx_t>(max_depth);
		}
	}
	result->edge_label = ReadLabelParameter(input, "edge_label");
	result->vertex_label = ReadVertexLabel(input, vertex_label_position);
	if (auto value = NamedParameter(input, "target_vertex_id")) {
		if (!value->IsNull()) {
			auto target_vertex_id = value->GetValue<int64_t>();
			if (target_vertex_id < 0) {
				throw BinderException("GQL CSR target vertex ID must be non-negative");
			}
			result->has_target = true;
			result->target_vertex_id = NumericCast<uint64_t>(target_vertex_id);
		}
	}
	if (result->graph_name.empty()) {
		throw BinderException("GQL CSR traversal requires a graph name");
	}
	names = {"vertex_id", "depth", "parent_vertex_id", "edge_id", "visit_order"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::UBIGINT};
	return std::move(result);
}

static unique_ptr<FunctionData> TraversalBind(ClientContext &, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ReadTraversalBind(input, return_types, names, 2);
}

static unique_ptr<FunctionData> SsspBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = TraversalBind(context, input, return_types, names);
	names = {"vertex_id", "distance", "parent_vertex_id", "edge_id", "settled_order"};
	return result;
}

uint32_t GqlResolveCsrLabel(const GqlCsrSnapshot &snapshot, const string &label_name, bool &filter_label) {
	filter_label = !label_name.empty();
	if (!filter_label) {
		return 0;
	}
	auto label = snapshot.label_ids.find(StringUtil::Lower(label_name));
	return label == snapshot.label_ids.end() ? std::numeric_limits<uint32_t>::max() : label->second;
}

vector<uint8_t> GqlBuildVertexMask(const GqlCsrSnapshot &snapshot, const string &vertex_label, idx_t &projected_count) {
	bool filter_label;
	auto required_label = GqlResolveCsrLabel(snapshot, vertex_label, filter_label);
	if (!filter_label) {
		projected_count = snapshot.vertex_ids.size();
		return {};
	}
	vector<uint8_t> mask(snapshot.vertex_ids.size(), false);
	projected_count = 0;
	// Reuse the label index when the snapshot already has it. Minimal
	// algorithm projections retain the scan fallback without building more CSR.
	if (snapshot.capabilities & GQL_CSR_VERTEX_LABEL_POSTINGS) {
		if (required_label == std::numeric_limits<uint32_t>::max()) {
			return mask;
		}
		auto label_index = NumericCast<idx_t>(required_label);
		// Labels introduced only by edges have no vertex posting range.
		if (label_index + 1 >= snapshot.vertex_label_posting_offsets.size()) {
			return mask;
		}
		auto begin = snapshot.vertex_label_posting_offsets[label_index];
		auto end = snapshot.vertex_label_posting_offsets[label_index + 1];
		projected_count = NumericCast<idx_t>(end - begin);
		for (auto offset = begin; offset < end; offset++) {
			mask[snapshot.vertex_label_postings[offset]] = true;
		}
		return mask;
	}
	for (idx_t vertex = 0; vertex < snapshot.vertex_ids.size(); vertex++) {
		for (idx_t offset = snapshot.vertex_label_offsets[vertex]; offset < snapshot.vertex_label_offsets[vertex + 1];
		     offset++) {
			if (snapshot.vertex_label_ids[offset] != required_label) {
				continue;
			}
			mask[vertex] = true;
			projected_count++;
			break;
		}
	}
	return mask;
}

static bool InVertexProjection(const vector<uint8_t> &mask, idx_t vertex) {
	return mask.empty() || mask[vertex];
}

template <class CALLBACK>
static bool VisitRange(const GqlCsrArray<uint64_t> &offsets, const GqlCsrOrdinals &neighbors,
                       const GqlCsrOrdinals &edge_ids, const GqlCsrEdgeLabels &label_ids, idx_t vertex,
                       bool filter_label, uint32_t required_label, CALLBACK &&callback) {
	for (idx_t offset = offsets[vertex]; offset < offsets[vertex + 1]; offset++) {
		if (filter_label && label_ids[offset] != required_label) {
			continue;
		}
		auto edge_id = edge_ids.empty() ? 0 : edge_ids[offset];
		if (!callback(neighbors[offset], edge_id)) {
			return false;
		}
	}
	return true;
}

template <class CALLBACK>
static void VisitNeighbors(const GqlCsrSnapshot &snapshot, idx_t vertex, CsrDirection direction, bool filter_label,
                           uint32_t required_label, CALLBACK &&callback) {
	if (direction != CsrDirection::IN &&
	    !VisitRange(snapshot.outgoing_offsets, snapshot.outgoing_neighbors, snapshot.outgoing_edge_ids,
	                snapshot.outgoing_label_ids, vertex, filter_label, required_label, callback)) {
		return;
	}
	if (direction != CsrDirection::OUT) {
		VisitRange(snapshot.incoming_offsets, snapshot.incoming_neighbors, snapshot.incoming_edge_ids,
		           snapshot.incoming_label_ids, vertex, filter_label, required_label, callback);
	}
}

static idx_t RequireVertex(const GqlCsrSnapshot &snapshot, uint64_t vertex_id, const string &role) {
	idx_t ordinal;
	if (!GqlTryGetCsrOrdinal(snapshot, vertex_id, ordinal)) {
		throw InvalidInputException("GQL CSR %s vertex %llu does not exist", role,
		                            static_cast<unsigned long long>(vertex_id));
	}
	return ordinal;
}

static idx_t RequireProjectedVertex(const GqlCsrSnapshot &snapshot, const vector<uint8_t> &vertex_mask,
                                    uint64_t vertex_id, const string &role) {
	auto vertex = RequireVertex(snapshot, vertex_id, role);
	if (!InVertexProjection(vertex_mask, vertex)) {
		throw InvalidInputException("GQL CSR %s vertex %llu is outside the vertex-label projection", role,
		                            static_cast<unsigned long long>(vertex_id));
	}
	return vertex;
}

struct TraversalRow {
	idx_t vertex;
	idx_t depth;
	idx_t parent;
	uint64_t edge_id;
	bool has_parent;
};

struct TraversalOutputWriter {
	explicit TraversalOutputWriter(DataChunk &output_p) : output(output_p) {
		vertex_ids = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
		depths = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
		parent_ids = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
		edge_ids = FlatVector::GetDataMutable<uint64_t>(output.data[3]);
		visit_orders = FlatVector::GetDataMutable<uint64_t>(output.data[4]);
	}

	void Write(idx_t row_index, const GqlCsrSnapshot &snapshot, const TraversalRow &row, idx_t visit_order) {
		vertex_ids[row_index] = snapshot.vertex_ids[row.vertex];
		depths[row_index] = row.depth;
		visit_orders[row_index] = visit_order;
		auto &parent_validity = FlatVector::ValidityMutable(output.data[2]);
		auto &edge_validity = FlatVector::ValidityMutable(output.data[3]);
		if (row.has_parent) {
			parent_ids[row_index] = snapshot.vertex_ids[row.parent];
			edge_ids[row_index] = row.edge_id;
			parent_validity.SetValid(row_index);
			edge_validity.SetValid(row_index);
		} else {
			parent_validity.SetInvalid(row_index);
			edge_validity.SetInvalid(row_index);
		}
	}

	DataChunk &output;
	uint64_t *vertex_ids;
	uint64_t *depths;
	uint64_t *parent_ids;
	uint64_t *edge_ids;
	uint64_t *visit_orders;
};

struct WeightedSsspBindData : TraversalBindData {
	string weight_property;
};

static unique_ptr<FunctionData> WeightedSsspBind(ClientContext &, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 3 || input.inputs[2].IsNull() || input.inputs[2].GetValue<string>().empty()) {
		throw BinderException("GQL weighted SSSP requires a non-empty edge weight property");
	}
	// The third positional argument is the weight property, not a vertex label.
	auto weight_property = input.inputs.back().GetValue<string>();
	auto traversal = ReadTraversalBind(input, return_types, names, 3);
	auto result = make_uniq<WeightedSsspBindData>();
	static_cast<TraversalBindData &>(*result) = traversal->Cast<TraversalBindData>();
	result->weight_property = StringUtil::Lower(weight_property);
	names = {"vertex_id", "distance", "parent_vertex_id", "edge_id", "settled_order"};
	return_types[1] = LogicalType::DOUBLE;
	return std::move(result);
}

struct WeightedSsspState : GlobalTableFunctionState {
	bool initialized = false;
	bool finished = false;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<uint8_t> vertex_mask;
	vector<uint8_t> settled;
	vector<double> distances;
	vector<idx_t> parents;
	vector<uint64_t> parent_edges;
	// An indexed binary heap keeps traversal working memory O(V), even for
	// graphs with many parallel edges or repeated distance improvements.
	vector<idx_t> heap;
	vector<idx_t> positions;
	GqlMemoryReservation memory;
	idx_t start = 0;
	idx_t target = 0;
	idx_t settled_order = 0;
	bool filter_label = false;
	uint32_t required_label = 0;

	bool Less(idx_t left, idx_t right) const {
		return distances[left] < distances[right] || (distances[left] == distances[right] && left < right);
	}
	void Swap(idx_t left, idx_t right) {
		std::swap(heap[left], heap[right]);
		positions[heap[left]] = left;
		positions[heap[right]] = right;
	}
	void Decrease(idx_t vertex) {
		if (positions[vertex] == DConstants::INVALID_INDEX) {
			positions[vertex] = heap.size();
			heap.push_back(vertex);
		}
		auto position = positions[vertex];
		while (position > 0 && Less(heap[position], heap[(position - 1) / 2])) {
			auto parent = (position - 1) / 2;
			Swap(position, parent);
			position = parent;
		}
	}
	idx_t Pop() {
		auto vertex = heap[0];
		Swap(0, heap.size() - 1);
		heap.pop_back();
		positions[vertex] = DConstants::INVALID_INDEX;
		idx_t position = 0;
		while (position * 2 + 1 < heap.size()) {
			auto child = position * 2 + 1;
			if (child + 1 < heap.size() && Less(heap[child + 1], heap[child])) {
				child++;
			}
			if (!Less(heap[child], heap[position])) {
				break;
			}
			Swap(position, child);
			position = child;
		}
		return vertex;
	}
};

static unique_ptr<GlobalTableFunctionState> WeightedSsspInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<WeightedSsspState>();
}

template <class VISITOR>
static void VisitWeightedNeighbors(const WeightedSsspBindData &data, const WeightedSsspState &state, idx_t vertex,
                                   VISITOR &&visitor) {
	auto &snapshot = *state.snapshot;
	auto visit = [&](const GqlCsrArray<uint64_t> &offsets, const GqlCsrOrdinals &neighbors,
	                 const GqlCsrOrdinals &edge_ids, const GqlCsrEdgeLabels &labels, const vector<double> &weights) {
		for (idx_t edge = offsets[vertex]; edge < offsets[vertex + 1]; edge++) {
			auto neighbor = neighbors[edge];
			if (!InVertexProjection(state.vertex_mask, neighbor) ||
			    (state.filter_label && labels[edge] != state.required_label)) {
				continue;
			}
			visitor(neighbor, edge_ids[edge], weights[edge]);
		}
	};
	if (data.direction != CsrDirection::IN) {
		visit(snapshot.outgoing_offsets, snapshot.outgoing_neighbors, snapshot.outgoing_edge_ids,
		      snapshot.outgoing_label_ids, snapshot.outgoing_weights);
	}
	if (data.direction != CsrDirection::OUT) {
		visit(snapshot.incoming_offsets, snapshot.incoming_neighbors, snapshot.incoming_edge_ids,
		      snapshot.incoming_label_ids, snapshot.incoming_weights);
	}
}

static void InitializeWeightedSssp(ClientContext &context, const WeightedSsspBindData &data, WeightedSsspState &state) {
	state.snapshot = GqlGetOrBuildCsrSnapshot(
	    context, data.graph_name, AlgorithmCsrCapabilities(data.direction, data.edge_label, data.vertex_label, true),
	    nullptr, data.weight_property);
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	state.start = RequireProjectedVertex(*state.snapshot, state.vertex_mask, data.start_vertex_id, "start");
	if (data.has_target) {
		state.target = RequireProjectedVertex(*state.snapshot, state.vertex_mask, data.target_vertex_id, "target");
	}
	state.required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, state.filter_label);
	auto count = state.snapshot->vertex_ids.size();
	// Validate the entire selected projection before emitting any row, including
	// unreachable edges and calls that stop immediately at their target.
	for (idx_t vertex = 0; vertex < count; vertex++) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		if (InVertexProjection(state.vertex_mask, vertex)) {
			VisitWeightedNeighbors(data, state, vertex, [&](idx_t, uint64_t edge, double weight) {
				if (!std::isfinite(weight) || weight < 0) {
					throw InvalidInputException("GQL weighted SSSP requires finite, non-negative, non-NULL weights; "
					                            "invalid property '%s' on edge %llu",
					                            data.weight_property, edge);
				}
			});
		}
	}
	state.memory.Grow(context, count * (5 * sizeof(uint64_t) + 1), "A weighted shortest path search");
	state.distances.assign(count, std::numeric_limits<double>::infinity());
	state.parents.assign(count, DConstants::INVALID_INDEX);
	state.parent_edges.resize(count);
	state.positions.assign(count, DConstants::INVALID_INDEX);
	state.settled.assign(count, false);
	state.distances[state.start] = 0;
	state.Decrease(state.start);
	state.initialized = true;
}

static void WeightedSsspFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<WeightedSsspBindData>();
	auto &state = input.global_state->Cast<WeightedSsspState>();
	if (!state.initialized) {
		InitializeWeightedSssp(context, data, state);
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && !state.heap.empty() && !state.finished) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		auto vertex = state.Pop();
		state.settled[vertex] = true;
		output.SetValue(0, count, Value::UBIGINT(state.snapshot->vertex_ids[vertex]));
		output.SetValue(1, count, Value::DOUBLE(state.distances[vertex]));
		output.SetValue(2, count,
		                state.parents[vertex] == DConstants::INVALID_INDEX
		                    ? Value(LogicalType::UBIGINT)
		                    : Value::UBIGINT(state.snapshot->vertex_ids[state.parents[vertex]]));
		output.SetValue(3, count,
		                state.parents[vertex] == DConstants::INVALID_INDEX
		                    ? Value(LogicalType::UBIGINT)
		                    : Value::UBIGINT(state.parent_edges[vertex]));
		output.SetValue(4, count++, Value::UBIGINT(state.settled_order++));
		if (data.has_target && vertex == state.target) {
			state.finished = true;
			break;
		}
		VisitWeightedNeighbors(data, state, vertex, [&](idx_t neighbor, uint64_t edge, double weight) {
			if (state.settled[neighbor]) {
				return;
			}
			auto distance = state.distances[vertex] + weight;
			if (!std::isfinite(distance)) {
				throw OutOfRangeException("GQL weighted SSSP distance overflow");
			}
			if (distance < state.distances[neighbor]) {
				state.distances[neighbor] = distance;
				state.parents[neighbor] = vertex;
				state.parent_edges[neighbor] = edge;
				state.Decrease(neighbor);
			}
		});
	}
	output.SetChildCardinality(count);
}

struct BfsState : GlobalTableFunctionState {
	bool initialized = false;
	bool finished = false;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<uint8_t> vertex_mask;
	vector<uint8_t> visited;
	vector<TraversalRow> queue;
	idx_t head = 0;
	//! The end of the level that `head` is in, and of the vertices whose neighbors are in the queue already.
	idx_t level_end = 0;
	idx_t expanded_end = 0;
	//! While a level is expanded in parallel, the first of its vertices to reach each vertex.
	vector<atomic<uint32_t>> claims;
	GqlMemoryReservation memory;
	idx_t visit_order = 0;
	bool filter_label = false;
	uint32_t required_label = 0;
	bool has_target = false;
	idx_t target = 0;
};

static unique_ptr<GlobalTableFunctionState> BfsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<BfsState>();
}

static void InitializeBfs(ClientContext &context, const TraversalBindData &data, BfsState &state) {
	state.snapshot = GqlGetOrBuildCsrSnapshot(
	    context, data.graph_name, AlgorithmCsrCapabilities(data.direction, data.edge_label, data.vertex_label, true));
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	auto start = RequireProjectedVertex(*state.snapshot, state.vertex_mask, data.start_vertex_id, "start");
	state.has_target = data.has_target;
	if (data.has_target) {
		state.target = RequireProjectedVertex(*state.snapshot, state.vertex_mask, data.target_vertex_id, "target");
	}
	state.required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, state.filter_label);
	state.visited.resize(state.snapshot->vertex_ids.size(), false);
	state.visited[start] = true;
	state.queue.push_back({start, 0, 0, 0, false});
	state.initialized = true;
}

//! Counts what a search has allocated so far. It grows with what the search reaches, not with the graph.
static void ReserveBfsMemory(ClientContext &context, BfsState &state) {
	const auto bytes = state.visited.capacity() + state.queue.capacity() * sizeof(TraversalRow) +
	                   state.claims.capacity() * sizeof(uint32_t);
	if (bytes > state.memory.Bytes()) {
		state.memory.Grow(context, bytes - state.memory.Bytes(), "A breadth-first search");
	}
}

//! Puts the neighbors of a whole level in the queue, in parallel, if it has enough edges to be worth it. They
//! end up in the same order, and with the same parents, as when its vertices are visited one after another.
static void ExpandBfsLevel(ClientContext &context, const TraversalBindData &data, BfsState &state) {
	static constexpr idx_t GRAIN = 256;
	static constexpr uint64_t MINIMUM_EDGES = uint64_t(1) << 17;
	static constexpr uint32_t UNCLAIMED = std::numeric_limits<uint32_t>::max();
	const auto level_begin = state.head;
	const auto level_size = state.queue.size() - level_begin;
	auto &snapshot = *state.snapshot;
	if (level_size < 2 * GRAIN || level_size >= UNCLAIMED || GqlParallelWorkers(context, level_size, GRAIN) == 1 ||
	    state.queue[level_begin].depth >= data.max_depth) {
		return;
	}
	uint64_t edges = 0;
	for (idx_t index = level_begin; index < state.queue.size() && edges < MINIMUM_EDGES; index++) {
		const auto vertex = state.queue[index].vertex;
		if (data.direction != CsrDirection::IN) {
			edges += snapshot.outgoing_offsets[vertex + 1] - snapshot.outgoing_offsets[vertex];
		}
		if (data.direction != CsrDirection::OUT) {
			edges += snapshot.incoming_offsets[vertex + 1] - snapshot.incoming_offsets[vertex];
		}
	}
	if (edges < MINIMUM_EDGES) {
		return;
	}
	if (state.claims.empty()) {
		vector<atomic<uint32_t>> claims(state.visited.size());
		for (auto &claim : claims) {
			claim.store(UNCLAIMED, std::memory_order_relaxed);
		}
		state.claims.swap(claims);
		ReserveBfsMemory(context, state);
	}
	auto is_new = [&](idx_t vertex) {
		return !state.visited[vertex] && InVertexProjection(state.vertex_mask, vertex);
	};
	GqlParallelFor(context, level_size, GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t index = begin; index < end; index++) {
			const auto claimant = static_cast<uint32_t>(index);
			VisitNeighbors(snapshot, state.queue[level_begin + index].vertex, data.direction, state.filter_label,
			               state.required_label, [&](idx_t neighbor, uint64_t) {
				               if (is_new(neighbor)) {
					               auto &claim = state.claims[neighbor];
					               auto holder = claim.load(std::memory_order_relaxed);
					               while (claimant < holder &&
					                      !claim.compare_exchange_weak(holder, claimant, std::memory_order_relaxed)) {
					               }
				               }
				               return true;
			               });
		}
	});
	vector<vector<TraversalRow>> found((level_size + GRAIN - 1) / GRAIN);
	GqlParallelFor(context, level_size, GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		auto &rows = found[begin / GRAIN];
		for (idx_t index = begin; index < end; index++) {
			const auto claimant = static_cast<uint32_t>(index);
			const auto &row = state.queue[level_begin + index];
			VisitNeighbors(snapshot, row.vertex, data.direction, state.filter_label, state.required_label,
			               [&](idx_t neighbor, uint64_t edge_id) {
				               auto &claim = state.claims[neighbor];
				               if (is_new(neighbor) && claim.load(std::memory_order_relaxed) == claimant) {
					               // Given up, so that a second edge to it does not count.
					               claim.store(UNCLAIMED, std::memory_order_relaxed);
					               rows.push_back({neighbor, row.depth + 1, row.vertex, edge_id, true});
				               }
				               return true;
			               });
		}
	});
	state.expanded_end = state.queue.size();
	for (auto &rows : found) {
		for (const auto &row : rows) {
			state.visited[row.vertex] = true;
		}
		state.queue.insert(state.queue.end(), rows.begin(), rows.end());
		vector<TraversalRow>().swap(rows);
	}
}

static void BfsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<TraversalBindData>();
	auto &state = input.global_state->Cast<BfsState>();
	if (!state.initialized) {
		InitializeBfs(context, data, state);
	}
	TraversalOutputWriter writer(output);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && state.head < state.queue.size() && !state.finished) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		if (state.head == state.level_end) {
			state.level_end = state.queue.size();
			ExpandBfsLevel(context, data, state);
		}
		auto row = state.queue[state.head++];
		writer.Write(count++, *state.snapshot, row, state.visit_order++);
		if (state.has_target && row.vertex == state.target) {
			state.finished = true;
			break;
		}
		if (row.depth >= data.max_depth || state.head <= state.expanded_end) {
			continue;
		}
		VisitNeighbors(*state.snapshot, row.vertex, data.direction, state.filter_label, state.required_label,
		               [&](idx_t neighbor, uint64_t edge_id) {
			               if (!InVertexProjection(state.vertex_mask, neighbor) || state.visited[neighbor]) {
				               return true;
			               }
			               state.visited[neighbor] = true;
			               state.queue.push_back({neighbor, row.depth + 1, row.vertex, edge_id, true});
			               return true;
		               });
	}
	ReserveBfsMemory(context, state);
	output.SetChildCardinality(count);
}

struct DfsFrame {
	idx_t vertex;
	idx_t depth;
	uint8_t phase;
	idx_t offset;
	idx_t end;
};

struct DfsState : GlobalTableFunctionState {
	bool initialized = false;
	bool emit_start = true;
	bool finished = false;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<uint8_t> vertex_mask;
	vector<uint8_t> visited;
	vector<DfsFrame> stack;
	GqlMemoryReservation memory;
	TraversalRow start_row;
	idx_t visit_order = 0;
	bool filter_label = false;
	uint32_t required_label = 0;
	bool has_target = false;
	idx_t target = 0;
};

static unique_ptr<GlobalTableFunctionState> DfsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<DfsState>();
}

static DfsFrame MakeDfsFrame(const GqlCsrSnapshot &snapshot, idx_t vertex, idx_t depth, CsrDirection direction) {
	if (direction == CsrDirection::IN) {
		return {vertex, depth, 1, snapshot.incoming_offsets[vertex], snapshot.incoming_offsets[vertex + 1]};
	}
	return {vertex, depth, 0, snapshot.outgoing_offsets[vertex], snapshot.outgoing_offsets[vertex + 1]};
}

static bool NextDfsNeighbor(const GqlCsrSnapshot &snapshot, CsrDirection direction, bool filter_label,
                            uint32_t required_label, const vector<uint8_t> &vertex_mask, DfsFrame &frame,
                            idx_t &neighbor, uint64_t &edge_id) {
	while (true) {
		const auto &neighbors = frame.phase == 0 ? snapshot.outgoing_neighbors : snapshot.incoming_neighbors;
		const auto &edge_ids = frame.phase == 0 ? snapshot.outgoing_edge_ids : snapshot.incoming_edge_ids;
		const auto &label_ids = frame.phase == 0 ? snapshot.outgoing_label_ids : snapshot.incoming_label_ids;
		while (frame.offset < frame.end) {
			auto offset = frame.offset++;
			if (filter_label && label_ids[offset] != required_label) {
				continue;
			}
			neighbor = neighbors[offset];
			if (!InVertexProjection(vertex_mask, neighbor)) {
				continue;
			}
			edge_id = edge_ids[offset];
			return true;
		}
		if (direction == CsrDirection::BOTH && frame.phase == 0) {
			frame.phase = 1;
			frame.offset = snapshot.incoming_offsets[frame.vertex];
			frame.end = snapshot.incoming_offsets[frame.vertex + 1];
			continue;
		}
		return false;
	}
}

static void InitializeDfs(ClientContext &context, const TraversalBindData &data, DfsState &state) {
	state.snapshot = GqlGetOrBuildCsrSnapshot(
	    context, data.graph_name, AlgorithmCsrCapabilities(data.direction, data.edge_label, data.vertex_label, true));
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	auto start = RequireProjectedVertex(*state.snapshot, state.vertex_mask, data.start_vertex_id, "start");
	state.has_target = data.has_target;
	if (data.has_target) {
		state.target = RequireProjectedVertex(*state.snapshot, state.vertex_mask, data.target_vertex_id, "target");
	}
	state.required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, state.filter_label);
	state.memory.Grow(context, state.snapshot->vertex_ids.size(), "A depth-first search");
	state.visited.resize(state.snapshot->vertex_ids.size(), false);
	state.visited[start] = true;
	state.start_row = {start, 0, 0, 0, false};
	state.stack.push_back(MakeDfsFrame(*state.snapshot, start, 0, data.direction));
	state.initialized = true;
}

static void DfsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<TraversalBindData>();
	auto &state = input.global_state->Cast<DfsState>();
	if (!state.initialized) {
		InitializeDfs(context, data, state);
	}
	TraversalOutputWriter writer(output);
	idx_t count = 0;
	if (state.emit_start && count < STANDARD_VECTOR_SIZE) {
		writer.Write(count++, *state.snapshot, state.start_row, state.visit_order++);
		state.emit_start = false;
		if (state.has_target && state.start_row.vertex == state.target) {
			state.finished = true;
		}
	}
	while (count < STANDARD_VECTOR_SIZE && !state.finished && !state.stack.empty()) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		auto &frame = state.stack.back();
		if (frame.depth >= data.max_depth) {
			state.stack.pop_back();
			continue;
		}
		idx_t neighbor;
		uint64_t edge_id;
		if (!NextDfsNeighbor(*state.snapshot, data.direction, state.filter_label, state.required_label,
		                     state.vertex_mask, frame, neighbor, edge_id)) {
			state.stack.pop_back();
			continue;
		}
		if (state.visited[neighbor]) {
			continue;
		}
		state.visited[neighbor] = true;
		TraversalRow row {neighbor, frame.depth + 1, frame.vertex, edge_id, true};
		state.stack.push_back(MakeDfsFrame(*state.snapshot, neighbor, row.depth, data.direction));
		writer.Write(count++, *state.snapshot, row, state.visit_order++);
		if (state.has_target && neighbor == state.target) {
			state.finished = true;
		}
	}
	output.SetChildCardinality(count);
}

struct PageRankBindData : TableFunctionData {
	string graph_name;
	double damping = 0.85;
	idx_t max_iterations = 100;
	double tolerance = 1e-8;
	string edge_label;
	string vertex_label;
	//! Whether random jumps lead to the sources only, rather than to any vertex.
	bool personalized = false;
	vector<uint64_t> sources;
};

static void ReadPageRankSources(const Value &input, vector<uint64_t> &sources) {
	auto read = [&](const Value &value) {
		auto id = value.DefaultTryCastAs(LogicalType::UBIGINT);
		if (value.IsNull() || !id) {
			throw BinderException("GQL personalized PageRank sources must be vertex IDs");
		}
		sources.push_back(id->GetValue<uint64_t>());
	};
	if (input.type().id() == LogicalTypeId::LIST && !input.IsNull()) {
		for (const auto &value : ListValue::GetChildren(input)) {
			read(value);
		}
	} else {
		read(input);
	}
	if (sources.empty()) {
		throw BinderException("GQL personalized PageRank requires at least one source vertex");
	}
}

static unique_ptr<FunctionData> ReadPageRankBind(TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                                 vector<Identifier> &names, bool personalized) {
	const idx_t required = personalized ? 2 : 1;
	if ((input.inputs.size() != required && input.inputs.size() != required + 1) || input.inputs[0].IsNull()) {
		throw BinderException(personalized ? "GQL personalized PageRank requires a graph name and source vertex IDs"
		                                   : "GQL PageRank requires a graph name");
	}
	auto result = make_uniq<PageRankBindData>();
	result->personalized = personalized;
	if (personalized) {
		ReadPageRankSources(input.inputs[1], result->sources);
	}
	result->graph_name = input.inputs[0].GetValue<string>();
	if (auto value = NamedParameter(input, "damping")) {
		if (!value->IsNull()) {
			result->damping = value->GetValue<double>();
		}
	}
	if (auto value = NamedParameter(input, "max_iterations")) {
		if (!value->IsNull()) {
			auto max_iterations = value->GetValue<int64_t>();
			if (max_iterations <= 0) {
				throw BinderException("GQL PageRank max_iterations must be positive");
			}
			result->max_iterations = NumericCast<idx_t>(max_iterations);
		}
	}
	if (auto value = NamedParameter(input, "tolerance")) {
		if (!value->IsNull()) {
			result->tolerance = value->GetValue<double>();
		}
	}
	result->edge_label = ReadLabelParameter(input, "edge_label");
	result->vertex_label = ReadVertexLabel(input, required);
	if (result->graph_name.empty()) {
		throw BinderException("GQL PageRank requires a graph name");
	}
	if (!std::isfinite(result->damping) || result->damping <= 0.0 || result->damping >= 1.0) {
		throw BinderException("GQL PageRank damping must be between 0 and 1");
	}
	if (result->max_iterations == 0) {
		throw BinderException("GQL PageRank max_iterations must be positive");
	}
	if (!std::isfinite(result->tolerance) || result->tolerance <= 0.0) {
		throw BinderException("GQL PageRank tolerance must be positive and finite");
	}
	names = {"vertex_id", "rank", "iterations", "converged"};
	return_types = {LogicalType::UBIGINT, LogicalType::DOUBLE, LogicalType::UBIGINT, LogicalType::BOOLEAN};
	return std::move(result);
}

static unique_ptr<FunctionData> PageRankBind(ClientContext &, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ReadPageRankBind(input, return_types, names, false);
}

static unique_ptr<FunctionData> PersonalizedPageRankBind(ClientContext &, TableFunctionBindInput &input,
                                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ReadPageRankBind(input, return_types, names, true);
}

struct PageRankState : GlobalTableFunctionState {
	bool initialized = false;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<GqlAlgorithmMetrics> metrics;
	vector<uint8_t> vertex_mask;
	vector<double> ranks;
	GqlMemoryReservation memory;
	idx_t iterations = 0;
	bool converged = false;
	idx_t offset = 0;
};

static unique_ptr<GlobalTableFunctionState> PageRankInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PageRankState>();
}

static idx_t PageRankOutDegree(const GqlCsrSnapshot &snapshot, const vector<idx_t> &filtered_degrees, idx_t vertex) {
	if (!filtered_degrees.empty()) {
		return filtered_degrees[vertex];
	}
	if (snapshot.capabilities & GQL_CSR_OUTGOING) {
		return NumericCast<idx_t>(snapshot.outgoing_offsets[vertex + 1] - snapshot.outgoing_offsets[vertex]);
	}
	return snapshot.outgoing_degrees[vertex];
}

//! Vertices handed to a worker at a time. Few enough that hubs do not hold up an iteration.
static constexpr idx_t PAGERANK_GRAIN = 4096;

//! What a chunk of vertices adds to the sums of an iteration.
struct PageRankSums {
	double difference = 0;
	double dangling_rank = 0;
};

static void ComputePageRank(ClientContext &context, const PageRankBindData &data, PageRankState &state) {
	auto total_start = std::chrono::steady_clock::now();
	state.metrics = make_shared_ptr<GqlAlgorithmMetrics>();
	state.metrics->graph_name = data.graph_name;
	state.metrics->algorithm = data.personalized ? "personalized_pagerank" : "pagerank";
	auto csr_start = std::chrono::steady_clock::now();
	auto available_threads = NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	auto capabilities =
	    available_threads == 1
	        ? AlgorithmCsrCapabilities(CsrDirection::OUT, data.edge_label, data.vertex_label)
	        : AlgorithmCsrCapabilities(CsrDirection::IN, data.edge_label, data.vertex_label) | GQL_CSR_OUT_DEGREES;
	state.snapshot = GqlGetOrBuildCsrSnapshot(context, data.graph_name, capabilities, &state.metrics->csr_built);
	state.metrics->csr_seconds = ElapsedSeconds(csr_start);
	state.metrics->vertex_count = state.snapshot->vertex_ids.size();
	state.metrics->edge_count = state.snapshot->edge_count;
	auto initialization_start = std::chrono::steady_clock::now();
	const auto vertex_count = state.snapshot->vertex_ids.size();
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	GqlMemoryReservation scratch;
	state.memory.Grow(context, vertex_count * sizeof(double), "Computing PageRank");
	scratch.Grow(context, vertex_count * (2 * sizeof(double) + sizeof(idx_t)), "Computing PageRank");
	state.ranks.assign(vertex_count, 0.0);
	vector<idx_t> sources;
	for (const auto source : data.sources) {
		sources.push_back(RequireProjectedVertex(*state.snapshot, state.vertex_mask, source, "source"));
	}
	std::sort(sources.begin(), sources.end());
	sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
	if (data.personalized && sources.empty()) {
		// CALL with no source row has nothing to rank by.
		state.ranks.clear();
		projected_count = 0;
	}
	if (projected_count == 0) {
		state.converged = true;
		state.initialized = true;
		state.metrics->converged = true;
		state.metrics->initialization_seconds = ElapsedSeconds(initialization_start);
		state.metrics->total_seconds = ElapsedSeconds(total_start);
		PublishAlgorithmMetrics(context, state.metrics);
		return;
	}
	bool filter_label;
	auto required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, filter_label);
	vector<idx_t> filtered_degrees;
	if (!state.vertex_mask.empty() || filter_label) {
		filtered_degrees.assign(vertex_count, 0);
		if (state.snapshot->capabilities & GQL_CSR_INCOMING) {
			vector<atomic<idx_t>> counts(vertex_count);
			GqlParallelFor(context, vertex_count, PAGERANK_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
				for (idx_t target = begin; target < end; target++) {
					if (!InVertexProjection(state.vertex_mask, target)) {
						continue;
					}
					for (idx_t edge = state.snapshot->incoming_offsets[target];
					     edge < state.snapshot->incoming_offsets[target + 1]; edge++) {
						if (filter_label && state.snapshot->incoming_label_ids[edge] != required_label) {
							continue;
						}
						auto source = state.snapshot->incoming_neighbors[edge];
						if (InVertexProjection(state.vertex_mask, source)) {
							counts[source].fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
			});
			for (idx_t source = 0; source < vertex_count; source++) {
				filtered_degrees[source] = counts[source].load(std::memory_order_relaxed);
			}
		} else {
			for (idx_t source = 0; source < vertex_count; source++) {
				if (!InVertexProjection(state.vertex_mask, source)) {
					continue;
				}
				for (idx_t edge = state.snapshot->outgoing_offsets[source];
				     edge < state.snapshot->outgoing_offsets[source + 1]; edge++) {
					auto target = state.snapshot->outgoing_neighbors[edge];
					filtered_degrees[source] +=
					    InVertexProjection(state.vertex_mask, target) &&
					    (!filter_label || state.snapshot->outgoing_label_ids[edge] == required_label);
				}
			}
		}
	}

	// Where random jumps and the rank of vertices without outgoing edges go, in equal parts.
	const auto jump_targets = static_cast<double>(data.personalized ? sources.size() : projected_count);
	vector<uint8_t> source_mask;
	if (data.personalized) {
		source_mask.assign(vertex_count, 0);
		for (const auto source : sources) {
			source_mask[source] = 1;
		}
	}
	auto is_jump_target = [&](idx_t vertex) {
		return data.personalized ? source_mask[vertex] != 0 : InVertexProjection(state.vertex_mask, vertex);
	};
	double dangling_rank = 0;
	for (idx_t vertex = 0; vertex < vertex_count; vertex++) {
		if (is_jump_target(vertex)) {
			state.ranks[vertex] = 1.0 / jump_targets;
			if (PageRankOutDegree(*state.snapshot, filtered_degrees, vertex) == 0) {
				dangling_rank += state.ranks[vertex];
			}
		}
	}
	state.metrics->worker_count = GqlParallelWorkers(context, vertex_count, PAGERANK_GRAIN);
	state.metrics->initialization_seconds = ElapsedSeconds(initialization_start);
	vector<double> next(vertex_count, 0.0);
	// What each vertex passes along every outgoing edge.
	vector<double> shares(vertex_count, 0.0);
	// Kept per chunk and added up in order, so that rounding does not depend on the number of threads.
	vector<PageRankSums> sums((vertex_count + PAGERANK_GRAIN - 1) / PAGERANK_GRAIN);
	auto iteration_start = std::chrono::steady_clock::now();
	for (idx_t iteration = 1; iteration <= data.max_iterations; iteration++) {
		const auto base = (1.0 - data.damping) / jump_targets + data.damping * dangling_rank / jump_targets;
		GqlParallelFor(context, vertex_count, PAGERANK_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
			for (idx_t vertex = begin; vertex < end; vertex++) {
				const auto degree = PageRankOutDegree(*state.snapshot, filtered_degrees, vertex);
				shares[vertex] = degree == 0 ? 0.0 : data.damping * state.ranks[vertex] / static_cast<double>(degree);
			}
		});
		const bool push = !(state.snapshot->capabilities & GQL_CSR_INCOMING);
		if (push) {
			for (idx_t vertex = 0; vertex < vertex_count; vertex++) {
				next[vertex] = is_jump_target(vertex) ? base : 0.0;
			}
			for (idx_t source = 0; source < vertex_count; source++) {
				if (source % PAGERANK_GRAIN == 0 && context.IsInterrupted()) {
					throw InterruptException();
				}
				if (shares[source] == 0.0) {
					continue;
				}
				for (idx_t edge = state.snapshot->outgoing_offsets[source];
				     edge < state.snapshot->outgoing_offsets[source + 1]; edge++) {
					if (filter_label && state.snapshot->outgoing_label_ids[edge] != required_label) {
						continue;
					}
					auto target = state.snapshot->outgoing_neighbors[edge];
					if (InVertexProjection(state.vertex_mask, target)) {
						next[target] += shares[source];
					}
				}
			}
		}
		GqlParallelFor(context, vertex_count, PAGERANK_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
			PageRankSums sum;
			for (idx_t target = begin; target < end; target++) {
				if (!InVertexProjection(state.vertex_mask, target)) {
					continue;
				}
				if (!push) {
					// Vertices outside of the projection have no share to pass on.
					double rank = is_jump_target(target) ? base : 0.0;
					for (idx_t edge = state.snapshot->incoming_offsets[target];
					     edge < state.snapshot->incoming_offsets[target + 1]; edge++) {
						if (!filter_label || state.snapshot->incoming_label_ids[edge] == required_label) {
							rank += shares[state.snapshot->incoming_neighbors[edge]];
						}
					}
					next[target] = rank;
				}
				sum.difference += std::abs(next[target] - state.ranks[target]);
				if (PageRankOutDegree(*state.snapshot, filtered_degrees, target) == 0) {
					sum.dangling_rank += next[target];
				}
			}
			sums[begin / PAGERANK_GRAIN] = sum;
		});
		double difference = 0;
		dangling_rank = 0;
		for (const auto &sum : sums) {
			difference += sum.difference;
			dangling_rank += sum.dangling_rank;
		}
		state.ranks.swap(next);
		state.iterations = iteration;
		if (difference <= data.tolerance) {
			state.converged = true;
			break;
		}
	}
	state.metrics->iteration_seconds = ElapsedSeconds(iteration_start);
	state.metrics->iterations = state.iterations;
	state.metrics->converged = state.converged;
	state.metrics->total_seconds = ElapsedSeconds(total_start);
	state.initialized = true;
	PublishAlgorithmMetrics(context, state.metrics);
}

static void PageRankFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<PageRankBindData>();
	auto &state = input.global_state->Cast<PageRankState>();
	if (!state.initialized) {
		ComputePageRank(context, data, state);
	}
	auto output_start = std::chrono::steady_clock::now();
	auto vertex_ids = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto ranks = FlatVector::GetDataMutable<double>(output.data[1]);
	auto iterations = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	auto converged = FlatVector::GetDataMutable<bool>(output.data[3]);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && state.offset < state.ranks.size()) {
		auto vertex = state.offset++;
		if (!InVertexProjection(state.vertex_mask, vertex)) {
			continue;
		}
		vertex_ids[count] = state.snapshot->vertex_ids[vertex];
		ranks[count] = state.ranks[vertex];
		iterations[count] = state.iterations;
		converged[count] = state.converged;
		count++;
	}
	output.SetChildCardinality(count);
	state.metrics->output_seconds += ElapsedSeconds(output_start);
	state.metrics->total_seconds = state.metrics->csr_seconds + state.metrics->initialization_seconds +
	                               state.metrics->iteration_seconds + state.metrics->output_seconds;
}

struct GraphAlgorithmBindData : TableFunctionData {
	string graph_name;
	string edge_label;
	string vertex_label;
};

static unique_ptr<GraphAlgorithmBindData> ReadGraphAlgorithmBind(const TableFunctionBindInput &input,
                                                                 const string &algorithm_name) {
	if ((input.inputs.size() != 1 && input.inputs.size() != 2) || input.inputs[0].IsNull()) {
		throw BinderException("GQL %s requires a graph name", algorithm_name);
	}
	auto result = make_uniq<GraphAlgorithmBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	if (result->graph_name.empty()) {
		throw BinderException("GQL %s requires a graph name", algorithm_name);
	}
	result->edge_label = ReadLabelParameter(input, "edge_label");
	result->vertex_label = ReadVertexLabel(input, 1);
	return result;
}

static unique_ptr<FunctionData> ComponentBind(const string &algorithm_name, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = ReadGraphAlgorithmBind(input, algorithm_name);
	names = {"vertex_id", "component_id", "component_size"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT};
	return std::move(result);
}

static unique_ptr<FunctionData> WccBind(ClientContext &, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ComponentBind("WCC", input, return_types, names);
}

static unique_ptr<FunctionData> SccBind(ClientContext &, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ComponentBind("SCC", input, return_types, names);
}

struct ComponentState : GlobalTableFunctionState {
	bool initialized = false;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<uint8_t> vertex_mask;
	vector<uint64_t> component_ids;
	vector<idx_t> component_sizes;
	GqlMemoryReservation memory;
	idx_t offset = 0;
};

static unique_ptr<GlobalTableFunctionState> ComponentInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ComponentState>();
}

//! Vertices handed to a worker at a time where the work per vertex is its degree.
static constexpr idx_t EDGE_GRAIN = 1024;

//! The root of a vertex's tree, halving the path to it. Parents only ever come earlier, so this ends whatever
//! other workers do.
static idx_t FindComponentRoot(vector<atomic<idx_t>> &parents, idx_t vertex) {
	while (true) {
		auto parent = parents[vertex].load(std::memory_order_relaxed);
		if (parent == vertex) {
			return vertex;
		}
		const auto grandparent = parents[parent].load(std::memory_order_relaxed);
		if (parent != grandparent) {
			parents[vertex].compare_exchange_weak(parent, grandparent, std::memory_order_relaxed);
		}
		vertex = grandparent;
	}
}

//! Joins two trees by hanging the later root under the earlier one.
static void JoinComponents(vector<atomic<idx_t>> &parents, idx_t left, idx_t right) {
	while (true) {
		left = FindComponentRoot(parents, left);
		right = FindComponentRoot(parents, right);
		if (left == right) {
			return;
		}
		if (left < right) {
			std::swap(left, right);
		}
		auto expected = left;
		if (parents[left].compare_exchange_strong(expected, right, std::memory_order_relaxed)) {
			return;
		}
	}
}

static void ComputeWcc(ClientContext &context, const GraphAlgorithmBindData &data, ComponentState &state) {
	state.snapshot = GqlGetOrBuildCsrSnapshot(
	    context, data.graph_name, AlgorithmCsrCapabilities(CsrDirection::OUT, data.edge_label, data.vertex_label));
	const auto vertex_count = state.snapshot->vertex_ids.size();
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	GqlMemoryReservation scratch;
	state.memory.Grow(context, vertex_count * 2 * sizeof(uint64_t), "Finding connected components");
	scratch.Grow(context, vertex_count * 3 * sizeof(uint64_t), "Finding connected components");
	vector<atomic<idx_t>> parents(vertex_count);
	for (idx_t vertex = 0; vertex < vertex_count; vertex++) {
		parents[vertex].store(vertex, std::memory_order_relaxed);
	}
	bool filter_label;
	auto required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, filter_label);
	GqlParallelFor(context, vertex_count, EDGE_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t source = begin; source < end; source++) {
			if (!InVertexProjection(state.vertex_mask, source)) {
				continue;
			}
			VisitRange(state.snapshot->outgoing_offsets, state.snapshot->outgoing_neighbors,
			           state.snapshot->outgoing_edge_ids, state.snapshot->outgoing_label_ids, source, filter_label,
			           required_label, [&](idx_t target, uint64_t) {
				           if (InVertexProjection(state.vertex_mask, target)) {
					           JoinComponents(parents, source, target);
				           }
				           return true;
			           });
		}
	});
	GqlParallelFor(context, vertex_count, EDGE_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			parents[vertex].store(FindComponentRoot(parents, vertex), std::memory_order_relaxed);
		}
	});

	vector<uint64_t> minimum_ids(vertex_count, std::numeric_limits<uint64_t>::max());
	vector<idx_t> component_sizes(vertex_count, 0);
	for (idx_t vertex = 0; vertex < vertex_count; vertex++) {
		if (!InVertexProjection(state.vertex_mask, vertex)) {
			continue;
		}
		const auto root = parents[vertex].load(std::memory_order_relaxed);
		minimum_ids[root] = MinValue<uint64_t>(minimum_ids[root], state.snapshot->vertex_ids[vertex]);
		component_sizes[root]++;
	}
	state.component_ids.resize(vertex_count);
	state.component_sizes.resize(vertex_count);
	GqlParallelFor(context, vertex_count, EDGE_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			const auto root = parents[vertex].load(std::memory_order_relaxed);
			state.component_ids[vertex] = minimum_ids[root];
			state.component_sizes[vertex] = component_sizes[root];
		}
	});
	state.initialized = true;
}

struct SccDfsFrame {
	idx_t vertex;
	idx_t offset;
	idx_t end;
};

static void ComputeScc(ClientContext &context, const GraphAlgorithmBindData &data, ComponentState &state) {
	state.snapshot = GqlGetOrBuildCsrSnapshot(
	    context, data.graph_name, AlgorithmCsrCapabilities(CsrDirection::BOTH, data.edge_label, data.vertex_label));
	const auto vertex_count = state.snapshot->vertex_ids.size();
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	bool filter_label;
	auto required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, filter_label);
	GqlMemoryReservation scratch;
	state.memory.Grow(context, vertex_count * 2 * sizeof(uint64_t), "Finding strongly connected components");
	scratch.Grow(context, vertex_count * (1 + 3 * sizeof(uint64_t)), "Finding strongly connected components");
	vector<uint8_t> visited(vertex_count, false);
	vector<idx_t> finish_order;
	finish_order.reserve(vertex_count);
	vector<SccDfsFrame> dfs_stack;

	for (idx_t start = 0; start < vertex_count; start++) {
		if (!InVertexProjection(state.vertex_mask, start) || visited[start]) {
			continue;
		}
		visited[start] = true;
		dfs_stack.push_back(
		    {start, state.snapshot->outgoing_offsets[start], state.snapshot->outgoing_offsets[start + 1]});
		while (!dfs_stack.empty()) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			auto &frame = dfs_stack.back();
			bool descended = false;
			while (frame.offset < frame.end) {
				auto edge_offset = frame.offset++;
				if (filter_label && state.snapshot->outgoing_label_ids[edge_offset] != required_label) {
					continue;
				}
				auto neighbor = state.snapshot->outgoing_neighbors[edge_offset];
				if (!InVertexProjection(state.vertex_mask, neighbor) || visited[neighbor]) {
					continue;
				}
				visited[neighbor] = true;
				dfs_stack.push_back({neighbor, state.snapshot->outgoing_offsets[neighbor],
				                     state.snapshot->outgoing_offsets[neighbor + 1]});
				descended = true;
				break;
			}
			if (!descended) {
				finish_order.push_back(frame.vertex);
				dfs_stack.pop_back();
			}
		}
	}

	std::fill(visited.begin(), visited.end(), false);
	state.component_ids.resize(vertex_count);
	state.component_sizes.resize(vertex_count);
	vector<idx_t> stack;
	vector<idx_t> members;
	for (auto order = finish_order.rbegin(); order != finish_order.rend(); ++order) {
		auto start = *order;
		if (visited[start]) {
			continue;
		}
		members.clear();
		stack.push_back(start);
		visited[start] = true;
		uint64_t minimum_id = state.snapshot->vertex_ids[start];
		while (!stack.empty()) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			auto vertex = stack.back();
			stack.pop_back();
			members.push_back(vertex);
			minimum_id = MinValue<uint64_t>(minimum_id, state.snapshot->vertex_ids[vertex]);
			VisitRange(state.snapshot->incoming_offsets, state.snapshot->incoming_neighbors,
			           state.snapshot->incoming_edge_ids, state.snapshot->incoming_label_ids, vertex, filter_label,
			           required_label, [&](idx_t neighbor, uint64_t) {
				           if (InVertexProjection(state.vertex_mask, neighbor) && !visited[neighbor]) {
					           visited[neighbor] = true;
					           stack.push_back(neighbor);
				           }
				           return true;
			           });
		}
		for (auto vertex : members) {
			state.component_ids[vertex] = minimum_id;
			state.component_sizes[vertex] = members.size();
		}
	}
	state.initialized = true;
}

static void WriteComponentRows(ComponentState &state, DataChunk &output) {
	auto vertex_ids = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto component_ids = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
	auto component_sizes = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && state.offset < state.component_ids.size()) {
		auto vertex = state.offset++;
		if (!InVertexProjection(state.vertex_mask, vertex)) {
			continue;
		}
		vertex_ids[count] = state.snapshot->vertex_ids[vertex];
		component_ids[count] = state.component_ids[vertex];
		component_sizes[count] = state.component_sizes[vertex];
		count++;
	}
	output.SetChildCardinality(count);
}

static void WccFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<GraphAlgorithmBindData>();
	auto &state = input.global_state->Cast<ComponentState>();
	if (!state.initialized) {
		ComputeWcc(context, data, state);
	}
	WriteComponentRows(state, output);
}

static void SccFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<GraphAlgorithmBindData>();
	auto &state = input.global_state->Cast<ComponentState>();
	if (!state.initialized) {
		ComputeScc(context, data, state);
	}
	WriteComponentRows(state, output);
}

static unique_ptr<FunctionData> DegreeBind(ClientContext &, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = ReadGraphAlgorithmBind(input, "degree");
	names = {"vertex_id", "out_degree", "in_degree", "total_degree"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT};
	return std::move(result);
}

struct DegreeState : GlobalTableFunctionState {
	bool initialized = false;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<uint8_t> vertex_mask;
	vector<idx_t> out_degrees;
	vector<idx_t> in_degrees;
	GqlMemoryReservation memory;
	idx_t offset = 0;
};

static unique_ptr<GlobalTableFunctionState> DegreeInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<DegreeState>();
}

static void ComputeDegrees(ClientContext &context, const GraphAlgorithmBindData &data, DegreeState &state) {
	state.snapshot = GqlGetOrBuildCsrSnapshot(
	    context, data.graph_name, AlgorithmCsrCapabilities(CsrDirection::BOTH, data.edge_label, data.vertex_label));
	auto vertex_count = state.snapshot->vertex_ids.size();
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	state.memory.Grow(context, vertex_count * 2 * sizeof(idx_t), "Counting degrees");
	state.out_degrees.assign(vertex_count, 0);
	state.in_degrees.assign(vertex_count, 0);
	bool filter_label;
	auto required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, filter_label);
	for (idx_t vertex = 0; vertex < vertex_count; vertex++) {
		if (!InVertexProjection(state.vertex_mask, vertex)) {
			continue;
		}
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		if (!filter_label && state.vertex_mask.empty()) {
			state.out_degrees[vertex] =
			    state.snapshot->outgoing_offsets[vertex + 1] - state.snapshot->outgoing_offsets[vertex];
			state.in_degrees[vertex] =
			    state.snapshot->incoming_offsets[vertex + 1] - state.snapshot->incoming_offsets[vertex];
			continue;
		}
		for (idx_t offset = state.snapshot->outgoing_offsets[vertex];
		     offset < state.snapshot->outgoing_offsets[vertex + 1]; offset++) {
			state.out_degrees[vertex] +=
			    InVertexProjection(state.vertex_mask, state.snapshot->outgoing_neighbors[offset]) &&
			    (!filter_label || state.snapshot->outgoing_label_ids[offset] == required_label);
		}
		for (idx_t offset = state.snapshot->incoming_offsets[vertex];
		     offset < state.snapshot->incoming_offsets[vertex + 1]; offset++) {
			state.in_degrees[vertex] +=
			    InVertexProjection(state.vertex_mask, state.snapshot->incoming_neighbors[offset]) &&
			    (!filter_label || state.snapshot->incoming_label_ids[offset] == required_label);
		}
	}
	state.initialized = true;
}

static void DegreeFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<GraphAlgorithmBindData>();
	auto &state = input.global_state->Cast<DegreeState>();
	if (!state.initialized) {
		ComputeDegrees(context, data, state);
	}
	auto vertex_ids = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto out_degrees = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
	auto in_degrees = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	auto total_degrees = FlatVector::GetDataMutable<uint64_t>(output.data[3]);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && state.offset < state.out_degrees.size()) {
		auto vertex = state.offset++;
		if (!InVertexProjection(state.vertex_mask, vertex)) {
			continue;
		}
		vertex_ids[count] = state.snapshot->vertex_ids[vertex];
		out_degrees[count] = state.out_degrees[vertex];
		in_degrees[count] = state.in_degrees[vertex];
		total_degrees[count] = state.out_degrees[vertex] + state.in_degrees[vertex];
		count++;
	}
	output.SetChildCardinality(count);
}

struct ClosenessBindData : TableFunctionData {
	string graph_name;
	CsrDirection direction = CsrDirection::OUT;
	string edge_label;
	string vertex_label;
};

static unique_ptr<FunctionData> ClosenessBind(ClientContext &, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	if ((input.inputs.size() != 1 && input.inputs.size() != 2) || input.inputs[0].IsNull()) {
		throw BinderException("GQL closeness requires a graph name");
	}
	auto result = make_uniq<ClosenessBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	if (result->graph_name.empty()) {
		throw BinderException("GQL closeness requires a graph name");
	}
	result->direction = ReadDirection(input);
	result->edge_label = ReadLabelParameter(input, "edge_label");
	result->vertex_label = ReadVertexLabel(input, 1);
	names = {"vertex_id", "reachable_count", "distance_sum", "closeness_centrality"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::DOUBLE};
	return std::move(result);
}

struct ClosenessState : GlobalTableFunctionState {
	bool initialized = false;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<uint8_t> vertex_mask;
	vector<idx_t> reachable_counts;
	vector<uint64_t> distance_sums;
	vector<double> scores;
	idx_t offset = 0;
};

static unique_ptr<GlobalTableFunctionState> ClosenessInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ClosenessState>();
}

static void ComputeCloseness(ClientContext &context, const ClosenessBindData &data, ClosenessState &state) {
	state.snapshot = GqlGetOrBuildCsrSnapshot(
	    context, data.graph_name, AlgorithmCsrCapabilities(data.direction, data.edge_label, data.vertex_label));
	auto vertex_count = state.snapshot->vertex_ids.size();
	idx_t projected_count;
	state.vertex_mask = GqlBuildVertexMask(*state.snapshot, data.vertex_label, projected_count);
	state.reachable_counts.assign(vertex_count, 0);
	state.distance_sums.assign(vertex_count, 0);
	state.scores.assign(vertex_count, 0.0);
	if (projected_count <= 1) {
		state.initialized = true;
		return;
	}
	bool filter_label;
	auto required_label = GqlResolveCsrLabel(*state.snapshot, data.edge_label, filter_label);
	struct Worker {
		vector<uint32_t> visited;
		vector<uint32_t> queue;
		uint32_t stamp = 0;
	};
	static constexpr idx_t GRAIN = 16;
	GqlMemoryReservation scratch;
	const auto worker_count = scratch.GrowPerWorker(context, GqlParallelWorkers(context, vertex_count, GRAIN),
	                                                vertex_count * 2 * sizeof(uint32_t), "Computing closeness");
	vector<Worker> workers(worker_count);
	auto search = [&](Worker &worker, idx_t source) {
		if (++worker.stamp == 0) {
			std::fill(worker.visited.begin(), worker.visited.end(), 0);
			worker.stamp = 1;
		}
		auto &queue = worker.queue;
		queue.clear();
		queue.push_back(NumericCast<uint32_t>(source));
		worker.visited[source] = worker.stamp;
		uint64_t distance_sum = 0, distance = 0;
		// Every level of the search is one step further away.
		for (idx_t head = 0, level_end = 1; head < queue.size(); level_end = queue.size()) {
			distance++;
			for (; head < level_end; head++) {
				VisitNeighbors(*state.snapshot, queue[head], data.direction, filter_label, required_label,
				               [&](idx_t neighbor, uint64_t) {
					               if (InVertexProjection(state.vertex_mask, neighbor) &&
					                   worker.visited[neighbor] != worker.stamp) {
						               worker.visited[neighbor] = worker.stamp;
						               queue.push_back(static_cast<uint32_t>(neighbor));
						               distance_sum += distance;
					               }
					               return true;
				               });
			}
		}
		const auto reachable_count = queue.size() - 1;
		state.reachable_counts[source] = reachable_count;
		state.distance_sums[source] = distance_sum;
		if (distance_sum > 0) {
			auto reachable = static_cast<double>(reachable_count);
			// Generalized normalized closeness (Wasserman-Faust): inverse average
			// distance among reachable vertices, penalized by unreachable vertices.
			state.scores[source] = (reachable * reachable) /
			                       (static_cast<double>(projected_count - 1) * static_cast<double>(distance_sum));
		}
	};
	GqlParallelFor(
	    context, vertex_count, GRAIN,
	    [&](idx_t worker_index, idx_t begin, idx_t end) {
		    auto &worker = workers[worker_index];
		    worker.visited.resize(vertex_count, 0);
		    for (idx_t source = begin; source < end; source++) {
			    if (context.IsInterrupted()) {
				    throw InterruptException();
			    }
			    if (InVertexProjection(state.vertex_mask, source)) {
				    search(worker, source);
			    }
		    }
	    },
	    worker_count);
	state.initialized = true;
}

static void ClosenessFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<ClosenessBindData>();
	auto &state = input.global_state->Cast<ClosenessState>();
	if (!state.initialized) {
		ComputeCloseness(context, data, state);
	}
	auto vertex_ids = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto reachable_counts = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
	auto distance_sums = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	auto scores = FlatVector::GetDataMutable<double>(output.data[3]);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && state.offset < state.scores.size()) {
		auto vertex = state.offset++;
		if (!InVertexProjection(state.vertex_mask, vertex)) {
			continue;
		}
		vertex_ids[count] = state.snapshot->vertex_ids[vertex];
		reachable_counts[count] = state.reachable_counts[vertex];
		distance_sums[count] = state.distance_sums[vertex];
		scores[count] = state.scores[vertex];
		count++;
	}
	output.SetChildCardinality(count);
}

// Generic blocking procedure node used by MATCH -> CALL pipelines. DuckDB
// binds the TABLE argument as this operator's child, so input production,
// algorithm execution, and result consumption share one physical plan and one
// transaction. Procedure metadata decides whether the child rows are merely a
// sequencing dependency (NONE) or a batch argument such as a frontier (BATCH).
struct AlgorithmCallBindData : TableFunctionData {
	const GqlProcedureDefinition *definition = nullptr;
	vector<GqlLiteral> configuration;
};

struct AlgorithmCallGlobalState : GlobalTableFunctionState {
	idx_t MaxThreads() const override {
		return 1;
	}

	bool initialized = false;
	vector<uint64_t> frontier;
	vector<uint64_t> targets;
	bool shortest_path_done = false;
	unique_ptr<FunctionData> nested_bind_data;
	unique_ptr<GlobalTableFunctionState> nested_global_state;
};

struct AlgorithmCallLocalState : LocalTableFunctionState {};

struct PipelineDfsState : GlobalTableFunctionState {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<uint8_t> vertex_mask;
	vector<uint8_t> visited;
	vector<idx_t> frontier;
	idx_t next_frontier = 0;
	vector<DfsFrame> stack;
	GqlMemoryReservation memory;
	idx_t visit_order = 0;
};

static vector<string> ReadPipelineStringList(const Value &value) {
	vector<string> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		result.push_back(entry.GetValue<string>());
	}
	return result;
}

static vector<uint8_t> ReadPipelineByteList(const Value &value) {
	vector<uint8_t> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		result.push_back(entry.GetValue<uint8_t>());
	}
	return result;
}

static bool TryFindAlgorithmProperty(const GqlElementTableBinding &table, const string &property, string &column) {
	for (const auto &entry : table.property_columns) {
		if (StringUtil::CIEquals(entry.first, property)) {
			column = entry.second;
			return true;
		}
	}
	return false;
}

static const GqlProcedureOutputDefinition *FindAlgorithmOutput(const GqlProcedureDefinition &definition,
                                                               const string &name) {
	for (const auto &output : definition.outputs) {
		if (StringUtil::CIEquals(output.name, name)) {
			return &output;
		}
	}
	return nullptr;
}

static Value AlgorithmLiteralValue(GqlLiteralType type, const string &text) {
	switch (type) {
	case GqlLiteralType::NULL_VALUE:
		return Value();
	case GqlLiteralType::BOOLEAN:
		return Value::BOOLEAN(StringUtil::CIEquals(text, "true"));
	case GqlLiteralType::INTEGER:
		return GqlIntegerValue(text);
	case GqlLiteralType::DECIMAL:
		return Value(text).DefaultCastAs(LogicalType::DECIMAL(38, 18));
	case GqlLiteralType::DOUBLE:
		return Value::DOUBLE(std::stod(text));
	case GqlLiteralType::STRING:
		return Value(text);
	case GqlLiteralType::BYTE_STRING:
		return GqlByteStringValue(text);
	}
	throw InternalException("Unknown GQL algorithm argument type");
}

enum class AlgorithmYieldSource : uint8_t { OUTPUT, VERTEX_PROPERTY, EDGE_PROPERTY };

struct AlgorithmYieldColumn {
	string name;
	string column;
	AlgorithmYieldSource source;
};

static unique_ptr<ParsedExpression> AlgorithmColumn(const string &table, const string &column,
                                                    const string &alias = string()) {
	auto result = make_uniq<ColumnRefExpression>(Identifier(column), Identifier(table));
	if (!alias.empty()) {
		result->SetAlias(Identifier(alias));
	}
	return std::move(result);
}

static unique_ptr<TableRef> AlgorithmElementTable(const GqlElementTableBinding &table, const string &alias) {
	if (!table.relation_sql.empty()) {
		auto parser = Parser::GetBuiltinParser();
		parser.ParseQuery(table.relation_sql);
		if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
			throw InternalException("Invalid referenced graph union relation");
		}
		auto statement = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
		return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
	}
	auto result = make_uniq<BaseTableRef>();
	result->SetQualifiedName(Identifier(table.catalog_name), Identifier(table.schema_name),
	                         Identifier(table.table_name));
	result->alias = Identifier(alias);
	return std::move(result);
}

static void AppendAlgorithmJoin(unique_ptr<TableRef> &root, unique_ptr<TableRef> right, JoinType type,
                                const string &left_table, const string &left_column, const string &right_table,
                                const string &right_column) {
	auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
	join->left = std::move(root);
	join->right = std::move(right);
	join->type = type;
	join->condition =
	    make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, AlgorithmColumn(left_table, left_column),
	                                    AlgorithmColumn(right_table, right_column));
	root = std::move(join);
}

static unique_ptr<TableRef> AlgorithmResultBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() != 5 || input.inputs[0].IsNull() || input.inputs[1].IsNull() || input.inputs[2].IsNull() ||
	    input.inputs[3].IsNull() || input.inputs[4].IsNull()) {
		throw BinderException("Invalid GQL algorithm result");
	}
	auto procedure_name = input.inputs[0].GetValue<string>();
	auto definition = GqlFindProcedure("algo", procedure_name);
	if (!definition) {
		throw BinderException("Unknown GQL procedure 'algo.%s'", procedure_name);
	}
	auto argument_values = ReadPipelineStringList(input.inputs[1]);
	auto argument_types = ReadPipelineByteList(input.inputs[2]);
	auto argument_names = ReadPipelineStringList(input.inputs[3]);
	auto yield_names = ReadPipelineStringList(input.inputs[4]);
	if (argument_values.empty() || argument_values.size() != argument_types.size() ||
	    argument_values.size() != argument_names.size() || yield_names.empty()) {
		throw BinderException("Invalid arguments for GQL procedure 'algo.%s'", procedure_name);
	}

	bool needs_properties = false;
	for (const auto &yield_name : yield_names) {
		needs_properties |= !FindAlgorithmOutput(*definition, yield_name);
	}

	GqlTableGraphBinding graph;
	if (needs_properties) {
		if (static_cast<GqlLiteralType>(argument_types[0]) != GqlLiteralType::STRING) {
			throw BinderException("GQL procedure 'algo.%s' requires a graph name before properties "
			                      "can be yielded",
			                      procedure_name);
		}
		if (!GqlTryLoadTableGraph(context, argument_values[0], graph)) {
			throw BinderException("Graph '%s' has no registered node or edge property tables", argument_values[0]);
		}
	}

	const bool has_vertex_identity = FindAlgorithmOutput(*definition, "vertex_id") != nullptr;
	const bool has_edge_identity = FindAlgorithmOutput(*definition, "edge_id") != nullptr;
	vector<AlgorithmYieldColumn> columns;
	case_insensitive_set_t seen_yields;
	bool needs_vertex_join = false;
	bool needs_edge_join = false;
	for (const auto &yield_name : yield_names) {
		if (!seen_yields.insert(yield_name).second) {
			continue;
		}
		if (auto output = FindAlgorithmOutput(*definition, yield_name)) {
			columns.push_back({yield_name, output->name, AlgorithmYieldSource::OUTPUT});
			continue;
		}
		string vertex_column;
		string edge_column;
		auto is_vertex_property = TryFindAlgorithmProperty(graph.vertex, yield_name, vertex_column);
		auto is_edge_property = TryFindAlgorithmProperty(graph.edge, yield_name, edge_column);
		auto can_use_vertex = is_vertex_property && has_vertex_identity;
		auto can_use_edge = is_edge_property && has_edge_identity;
		if (can_use_vertex && can_use_edge) {
			throw BinderException("GQL YIELD property '%s' is ambiguous because it is registered on "
			                      "both nodes and edges",
			                      yield_name);
		}
		if (can_use_vertex) {
			columns.push_back({yield_name, vertex_column, AlgorithmYieldSource::VERTEX_PROPERTY});
			needs_vertex_join = true;
			continue;
		}
		if (can_use_edge) {
			columns.push_back({yield_name, edge_column, AlgorithmYieldSource::EDGE_PROPERTY});
			needs_edge_join = true;
			continue;
		}
		if (is_edge_property && !has_edge_identity) {
			throw BinderException("GQL procedure 'algo.%s' cannot yield edge property '%s' because "
			                      "it does not return an edge identity",
			                      procedure_name, yield_name);
		}
		throw BinderException("GQL procedure 'algo.%s' has no output or registered node/edge "
		                      "property '%s'",
		                      procedure_name, yield_name);
	}

	vector<FunctionArgument> arguments;
	for (idx_t index = 0; index < argument_values.size(); index++) {
		auto type = static_cast<GqlLiteralType>(argument_types[index]);
		auto argument = ConstantExpression::FromValue(AlgorithmLiteralValue(type, argument_values[index]));
		// DuckDB's table-function binder reads named arguments from expression aliases.
		argument->SetAlias(Identifier(argument_names[index]));
		arguments.emplace_back(Identifier(argument_names[index]), std::move(argument));
	}
	auto algorithm = make_uniq<TableFunctionRef>();
	algorithm->function = make_uniq<FunctionExpression>(QualifiedName("system", "algo", Identifier(definition->name)),
	                                                    std::move(arguments));
	algorithm->alias = Identifier("__gql_algo");
	unique_ptr<TableRef> from = std::move(algorithm);
	if (needs_vertex_join) {
		AppendAlgorithmJoin(from, AlgorithmElementTable(graph.vertex, "__gql_vertex"), JoinType::INNER, "__gql_algo",
		                    "vertex_id", "__gql_vertex", graph.vertex.key_column);
	}
	if (needs_edge_join) {
		AppendAlgorithmJoin(from, AlgorithmElementTable(graph.edge, "__gql_edge"), JoinType::LEFT, "__gql_algo",
		                    "edge_id", "__gql_edge", graph.edge.key_column);
	}

	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(from);
	for (const auto &column : columns) {
		switch (column.source) {
		case AlgorithmYieldSource::OUTPUT:
			select->select_list.push_back(AlgorithmColumn("__gql_algo", column.column, column.name));
			break;
		case AlgorithmYieldSource::VERTEX_PROPERTY:
			select->select_list.push_back(AlgorithmColumn("__gql_vertex", column.column, column.name));
			break;
		case AlgorithmYieldSource::EDGE_PROPERTY:
			select->select_list.push_back(AlgorithmColumn("__gql_edge", column.column, column.name));
			break;
		}
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

static unique_ptr<FunctionData> AlgorithmCallBind(ClientContext &, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 4 || input.inputs[1].IsNull() || input.inputs[2].IsNull() || input.inputs[3].IsNull()) {
		throw BinderException("Invalid GQL algorithm CALL node");
	}
	auto procedure_name = input.inputs[1].GetValue<string>();
	auto definition = GqlFindProcedure("algo", procedure_name);
	if (!definition) {
		throw BinderException("Unknown GQL procedure 'algo.%s'", procedure_name);
	}
	auto values = ReadPipelineStringList(input.inputs[2]);
	auto types = ReadPipelineByteList(input.inputs[3]);
	idx_t required_configuration_count = 0;
	idx_t expected_configuration_count = 0;
	idx_t expected_input_count = 0;
	for (const auto &argument : definition->arguments) {
		if (argument.mode == GqlProcedureArgumentMode::CONFIGURATION) {
			expected_configuration_count++;
			required_configuration_count += !argument.optional;
		} else {
			expected_input_count++;
		}
	}
	if (values.size() < required_configuration_count || values.size() > expected_configuration_count ||
	    types.size() != values.size() ||
	    input.input_table_types.size() !=
	        (definition->input_mode == GqlProcedureInputMode::NONE ? 1 : expected_input_count)) {
		throw BinderException("Invalid input shape for GQL procedure 'algo.%s'", procedure_name);
	}

	auto result = make_uniq<AlgorithmCallBindData>();
	result->definition = definition;
	idx_t configuration_index = 0;
	for (const auto &argument : definition->arguments) {
		if (argument.mode != GqlProcedureArgumentMode::CONFIGURATION) {
			continue;
		}
		if (configuration_index >= values.size()) {
			if (argument.optional) {
				continue;
			}
			throw BinderException("Missing configuration for GQL procedure 'algo.%s'", procedure_name);
		}
		auto literal_type = static_cast<GqlLiteralType>(types[configuration_index]);
		GqlLiteral literal;
		literal.type = literal_type;
		literal.value = values[configuration_index++];
		if (literal_type == GqlLiteralType::NULL_VALUE ||
		    (argument.type.id == GqlTypeId::STRING && literal_type != GqlLiteralType::STRING) ||
		    (argument.type.id == GqlTypeId::INTEGER && literal_type != GqlLiteralType::INTEGER)) {
			throw BinderException("Invalid configuration for GQL procedure 'algo.%s'", procedure_name);
		}
		if (argument.type.id == GqlTypeId::INTEGER && GqlIntegerValue(literal.value) < Value::BIGINT(0)) {
			throw BinderException("GQL procedure configuration '%s' must be non-negative", argument.name);
		}
		result->configuration.push_back(std::move(literal));
	}
	for (const auto &output : definition->outputs) {
		names.emplace_back(output.name);
		if (definition->name == "shortest_path_length" && output.name == "distance") {
			return_types.push_back(LogicalType::BIGINT);
		} else {
			return_types.push_back(GqlAlgorithmOutputType(output.type.id));
		}
	}
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> AlgorithmCallGlobalInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<AlgorithmCallGlobalState>();
}

static unique_ptr<LocalTableFunctionState> AlgorithmCallLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                  GlobalTableFunctionState *) {
	return make_uniq<AlgorithmCallLocalState>();
}

static OperatorResultType AlgorithmCallInput(ExecutionContext &, TableFunctionInput &input, DataChunk &child,
                                             DataChunk &output) {
	auto &data = input.bind_data->Cast<AlgorithmCallBindData>();
	auto &state = input.global_state->Cast<AlgorithmCallGlobalState>();
	output.SetChildCardinality(0);
	if (data.definition->input_mode == GqlProcedureInputMode::NONE) {
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto shortest_path = data.definition->name == "shortest_path_length";
	auto expected_columns = shortest_path ? 2 : 1;
	if (data.definition->input_mode != GqlProcedureInputMode::BATCH || child.ColumnCount() != expected_columns) {
		throw InternalException("Invalid runtime input for GQL procedure node");
	}
	for (idx_t row = 0; row < child.size(); row++) {
		auto value = child.data[0].GetValue(row);
		if (value.IsNull()) {
			continue;
		}
		state.frontier.push_back(value.DefaultCastAs(LogicalType::UBIGINT).GetValue<uint64_t>());
		if (shortest_path) {
			auto target = child.data[1].GetValue(row);
			if (target.IsNull()) {
				state.frontier.pop_back();
				continue;
			}
			state.targets.push_back(target.DefaultCastAs(LogicalType::UBIGINT).GetValue<uint64_t>());
		}
	}
	return OperatorResultType::NEED_MORE_INPUT;
}

static int64_t ComputeShortestPathLength(ClientContext &context, const AlgorithmCallBindData &data,
                                         AlgorithmCallGlobalState &state) {
	std::sort(state.frontier.begin(), state.frontier.end());
	state.frontier.erase(std::unique(state.frontier.begin(), state.frontier.end()), state.frontier.end());
	std::sort(state.targets.begin(), state.targets.end());
	state.targets.erase(std::unique(state.targets.begin(), state.targets.end()), state.targets.end());
	if (state.frontier.size() != 1 || state.targets.size() != 1) {
		throw InvalidInputException(
		    "GQL shortest_path_length requires exactly one source and one target; found %llu and %llu",
		    static_cast<unsigned long long>(state.frontier.size()),
		    static_cast<unsigned long long>(state.targets.size()));
	}

	auto vertex_label = data.configuration.size() > 1 ? data.configuration[1].value : string();
	auto edge_label = data.configuration.size() > 2 ? data.configuration[2].value : string();
	auto snapshot = GqlGetOrBuildCsrSnapshot(context, data.configuration[0].value,
	                                         AlgorithmCsrCapabilities(CsrDirection::BOTH, edge_label, vertex_label));
	idx_t projected_count;
	auto vertex_mask = GqlBuildVertexMask(*snapshot, vertex_label, projected_count);
	auto source = RequireProjectedVertex(*snapshot, vertex_mask, state.frontier[0], "source");
	auto target = RequireProjectedVertex(*snapshot, vertex_mask, state.targets[0], "target");
	if (source == target) {
		return 0;
	}
	bool filter_label;
	auto required_label = GqlResolveCsrLabel(*snapshot, edge_label, filter_label);
	// Each side advances a complete BFS layer. Until the first intersection,
	// their visited balls are disjoint, so the first connecting edge gives
	// forward_depth + backward_depth + 1, regardless of which side advances.
	// One byte per vertex records ownership; no per-vertex distances or full
	// traversal history are needed for this scalar result.
	GqlMemoryReservation scratch;
	scratch.Grow(context, snapshot->vertex_ids.size(), "A shortest path search");
	vector<uint8_t> visited(snapshot->vertex_ids.size(), 0);
	vector<idx_t> forward {source}, backward {target}, next;
	visited[source] = 1;
	visited[target] = 2;
	idx_t forward_depth = 0, backward_depth = 0;
	auto degree = [&](idx_t vertex, bool reverse) {
		auto &offsets = reverse ? snapshot->incoming_offsets : snapshot->outgoing_offsets;
		return offsets[vertex + 1] - offsets[vertex];
	};
	uint64_t forward_work = degree(source, false), backward_work = degree(target, true);
	while (!forward.empty() && !backward.empty()) {
		// Edge volume handles hubs better than frontier cardinality. Counts are
		// upper bounds when a label projection excludes some of the edges.
		bool reverse = backward_work < forward_work;
		auto &frontier = reverse ? backward : forward;
		auto owner = reverse ? 2 : 1;
		next.clear();
		uint64_t next_work = 0;
		for (auto vertex : frontier) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			bool found = false;
			VisitNeighbors(*snapshot, vertex, reverse ? CsrDirection::IN : CsrDirection::OUT, filter_label,
			               required_label, [&](idx_t neighbor, uint64_t) {
				               if (!InVertexProjection(vertex_mask, neighbor) || visited[neighbor] == owner) {
					               return true;
				               }
				               if (visited[neighbor]) {
					               found = true;
					               return false;
				               }
				               visited[neighbor] = owner;
				               next.push_back(neighbor);
				               next_work += degree(neighbor, reverse);
				               return true;
			               });
			if (found) {
				return NumericCast<int64_t>(forward_depth + backward_depth + 1);
			}
		}
		frontier.swap(next);
		if (reverse) {
			backward_depth++;
			backward_work = next_work;
		} else {
			forward_depth++;
			forward_work = next_work;
		}
	}
	return -1;
}

static void InitializePipelineBfs(ClientContext &context, const AlgorithmCallBindData &data,
                                  AlgorithmCallGlobalState &state) {
	auto graph_name = data.configuration[0].value;
	auto vertex_label = data.configuration.size() > 1 ? data.configuration[1].value : string();
	auto edge_label = data.configuration.size() > 2 ? data.configuration[2].value : string();
	auto snapshot = GqlGetOrBuildCsrSnapshot(
	    context, graph_name, AlgorithmCsrCapabilities(CsrDirection::OUT, edge_label, vertex_label, true));
	std::sort(state.frontier.begin(), state.frontier.end());
	state.frontier.erase(std::unique(state.frontier.begin(), state.frontier.end()), state.frontier.end());
	auto traversal = make_uniq<TraversalBindData>();
	traversal->graph_name = graph_name;
	traversal->vertex_label = vertex_label;
	traversal->edge_label = edge_label;
	if (data.configuration.size() > 3) {
		traversal->has_target = true;
		traversal->target_vertex_id = NumericCast<uint64_t>(std::stoull(data.configuration[3].value));
	}
	auto bfs = make_uniq<BfsState>();
	bfs->initialized = true;
	bfs->snapshot = std::move(snapshot);
	idx_t projected_count;
	bfs->vertex_mask = GqlBuildVertexMask(*bfs->snapshot, traversal->vertex_label, projected_count);
	bfs->required_label = GqlResolveCsrLabel(*bfs->snapshot, traversal->edge_label, bfs->filter_label);
	bfs->has_target = traversal->has_target;
	if (traversal->has_target) {
		bfs->target = RequireProjectedVertex(*bfs->snapshot, bfs->vertex_mask, traversal->target_vertex_id, "target");
	}
	bfs->memory.Grow(context, bfs->snapshot->vertex_ids.size(), "A breadth-first search");
	bfs->visited.resize(bfs->snapshot->vertex_ids.size(), false);
	for (auto vertex_id : state.frontier) {
		auto vertex = RequireProjectedVertex(*bfs->snapshot, bfs->vertex_mask, vertex_id, "frontier");
		if (!bfs->visited[vertex]) {
			bfs->visited[vertex] = true;
			bfs->queue.push_back({vertex, 0, 0, 0, false});
		}
	}
	state.nested_bind_data = std::move(traversal);
	state.nested_global_state = std::move(bfs);
}

static void InitializePipelineDfs(ClientContext &context, const AlgorithmCallBindData &data,
                                  AlgorithmCallGlobalState &state) {
	auto graph_name = data.configuration[0].value;
	auto dfs = make_uniq<PipelineDfsState>();
	auto vertex_label = data.configuration.size() > 1 ? data.configuration[1].value : string();
	dfs->snapshot = GqlGetOrBuildCsrSnapshot(context, graph_name,
	                                         AlgorithmCsrCapabilities(CsrDirection::OUT, string(), vertex_label, true));
	idx_t projected_count;
	dfs->vertex_mask = GqlBuildVertexMask(*dfs->snapshot, vertex_label, projected_count);
	std::sort(state.frontier.begin(), state.frontier.end());
	state.frontier.erase(std::unique(state.frontier.begin(), state.frontier.end()), state.frontier.end());
	dfs->memory.Grow(context, dfs->snapshot->vertex_ids.size(), "A depth-first search");
	dfs->visited.resize(dfs->snapshot->vertex_ids.size(), false);
	for (auto vertex_id : state.frontier) {
		dfs->frontier.push_back(RequireProjectedVertex(*dfs->snapshot, dfs->vertex_mask, vertex_id, "frontier"));
	}
	state.nested_global_state = std::move(dfs);
}

static void PipelineDfsFunction(ClientContext &context, PipelineDfsState &state, DataChunk &output) {
	TraversalOutputWriter writer(output);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		if (state.stack.empty()) {
			while (state.next_frontier < state.frontier.size() && state.visited[state.frontier[state.next_frontier]]) {
				state.next_frontier++;
			}
			if (state.next_frontier >= state.frontier.size()) {
				break;
			}
			auto start = state.frontier[state.next_frontier++];
			state.visited[start] = true;
			writer.Write(count++, *state.snapshot, {start, 0, 0, 0, false}, state.visit_order++);
			state.stack.push_back(MakeDfsFrame(*state.snapshot, start, 0, CsrDirection::OUT));
			continue;
		}
		auto &frame = state.stack.back();
		while (true) {
			idx_t neighbor;
			uint64_t edge_id;
			if (!NextDfsNeighbor(*state.snapshot, CsrDirection::OUT, false, 0, state.vertex_mask, frame, neighbor,
			                     edge_id)) {
				state.stack.pop_back();
				break;
			}
			if (state.visited[neighbor]) {
				continue;
			}
			state.visited[neighbor] = true;
			TraversalRow row {neighbor, frame.depth + 1, frame.vertex, edge_id, true};
			writer.Write(count++, *state.snapshot, row, state.visit_order++);
			state.stack.push_back(MakeDfsFrame(*state.snapshot, neighbor, row.depth, CsrDirection::OUT));
			break;
		}
	}
	output.SetChildCardinality(count);
}

static void InitializeAlgorithmCall(ExecutionContext &context, const AlgorithmCallBindData &data,
                                    AlgorithmCallGlobalState &state) {
	auto &name = data.definition->name;
	auto graph_name = data.configuration[0].value;
	auto vertex_label = data.configuration.size() > 1 ? data.configuration[1].value : string();
	if (name == "weighted_sssp") {
		std::sort(state.frontier.begin(), state.frontier.end());
		state.frontier.erase(std::unique(state.frontier.begin(), state.frontier.end()), state.frontier.end());
		if (state.frontier.size() != 1) {
			throw InvalidInputException("GQL weighted SSSP requires exactly one distinct source vertex");
		}
		auto bind = make_uniq<WeightedSsspBindData>();
		bind->graph_name = graph_name;
		bind->start_vertex_id = state.frontier[0];
		bind->weight_property = data.configuration[1].value;
		if (bind->weight_property.empty()) {
			throw BinderException("GQL weighted SSSP requires a non-empty edge weight property");
		}
		bind->vertex_label = data.configuration.size() > 2 ? data.configuration[2].value : string();
		bind->edge_label = data.configuration.size() > 3 ? data.configuration[3].value : string();
		if (data.configuration.size() > 4) {
			bind->has_target = true;
			bind->target_vertex_id = std::stoull(data.configuration[4].value);
		}
		state.nested_bind_data = std::move(bind);
		state.nested_global_state = make_uniq<WeightedSsspState>();
	} else if (name == "bfs" || name == "sssp") {
		InitializePipelineBfs(context.client, data, state);
		auto source_count = state.nested_global_state->Cast<BfsState>().queue.size();
		if (name == "sssp" && source_count != 1) {
			throw InvalidInputException(
			    "GQL SSSP requires exactly one distinct source vertex; found %llu from %llu input rows",
			    static_cast<unsigned long long>(source_count), static_cast<unsigned long long>(state.frontier.size()));
		}
	} else if (name == "shortest_path_length") {
		// The two matched element IDs are retained in the call state and the
		// scalar BFS result is produced during finalize.
	} else if (name == "dfs") {
		InitializePipelineDfs(context.client, data, state);
	} else if (name == "pagerank" || name == "personalized_pagerank") {
		auto bind = make_uniq<PageRankBindData>();
		bind->graph_name = graph_name;
		bind->vertex_label = vertex_label;
		bind->personalized = name != "pagerank";
		bind->sources = state.frontier;
		state.nested_bind_data = std::move(bind);
		state.nested_global_state = make_uniq<PageRankState>();
	} else if (name == "wcc" || name == "scc") {
		auto bind = make_uniq<GraphAlgorithmBindData>();
		bind->graph_name = graph_name;
		bind->vertex_label = vertex_label;
		state.nested_bind_data = std::move(bind);
		state.nested_global_state = make_uniq<ComponentState>();
	} else if (GqlIsAnalyticsProcedure(name)) {
		state.nested_bind_data = GqlAnalyticsCallBind(name, graph_name, vertex_label);
		state.nested_global_state = GqlAnalyticsCallState();
	} else if (name == "degree") {
		auto bind = make_uniq<GraphAlgorithmBindData>();
		bind->graph_name = graph_name;
		bind->vertex_label = vertex_label;
		state.nested_bind_data = std::move(bind);
		state.nested_global_state = make_uniq<DegreeState>();
	} else if (name == "closeness") {
		auto bind = make_uniq<ClosenessBindData>();
		bind->graph_name = graph_name;
		bind->vertex_label = vertex_label;
		state.nested_bind_data = std::move(bind);
		state.nested_global_state = make_uniq<ClosenessState>();
	} else {
		throw InternalException("Unimplemented GQL algorithm procedure node");
	}
	state.initialized = true;
}

static OperatorFinalizeResultType AlgorithmCallFinalize(ExecutionContext &context, TableFunctionInput &input,
                                                        DataChunk &output) {
	auto &data = input.bind_data->Cast<AlgorithmCallBindData>();
	auto &state = input.global_state->Cast<AlgorithmCallGlobalState>();
	if (!state.initialized) {
		InitializeAlgorithmCall(context, data, state);
	}
	if (data.definition->name == "shortest_path_length") {
		if (state.shortest_path_done) {
			return OperatorFinalizeResultType::FINISHED;
		}
		output.SetChildCardinality(1);
		output.SetValue(0, 0, Value::BIGINT(ComputeShortestPathLength(context.client, data, state)));
		state.shortest_path_done = true;
	} else if (data.definition->name == "bfs" || data.definition->name == "sssp") {
		TableFunctionInput nested(state.nested_bind_data.get(), nullptr, state.nested_global_state.get());
		BfsFunction(context.client, nested, output);
	} else if (data.definition->name == "dfs") {
		PipelineDfsFunction(context.client, state.nested_global_state->Cast<PipelineDfsState>(), output);
	} else {
		TableFunctionInput nested(state.nested_bind_data.get(), nullptr, state.nested_global_state.get());
		if (data.definition->name == "weighted_sssp") {
			WeightedSsspFunction(context.client, nested, output);
		} else if (data.definition->name == "pagerank" || data.definition->name == "personalized_pagerank") {
			PageRankFunction(context.client, nested, output);
		} else if (data.definition->name == "wcc") {
			WccFunction(context.client, nested, output);
		} else if (data.definition->name == "scc") {
			SccFunction(context.client, nested, output);
		} else if (GqlIsAnalyticsProcedure(data.definition->name)) {
			GqlAnalyticsFunction(context.client, nested, output);
		} else if (data.definition->name == "degree") {
			DegreeFunction(context.client, nested, output);
		} else if (data.definition->name == "closeness") {
			ClosenessFunction(context.client, nested, output);
		} else {
			throw InternalException("Unimplemented GQL algorithm procedure output");
		}
	}
	return output.size() == 0 ? OperatorFinalizeResultType::FINISHED : OperatorFinalizeResultType::HAVE_MORE_OUTPUT;
}

TableFunction GqlAlgorithmCallFunction() {
	TableFunction function("gql_algorithm_call",
	                       {LogicalType::TABLE, LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::UTINYINT)},
	                       nullptr, AlgorithmCallBind, AlgorithmCallGlobalInit, AlgorithmCallLocalInit);
	function.in_out_function = AlgorithmCallInput;
	function.in_out_function_final = AlgorithmCallFinalize;
	return function;
}

TableFunction GqlAlgorithmResultFunction() {
	TableFunction function("gql_algorithm_result",
	                       {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::UTINYINT), LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR)},
	                       nullptr, nullptr);
	function.bind_replace = AlgorithmResultBindReplace;
	return function;
}

static void AddTraversalNamedParameters(TableFunction &function) {
	function.GetSignature().AddArgs("args", LogicalType::VARCHAR);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("direction", LogicalType::VARCHAR);
		options.Add("max_depth", LogicalType::BIGINT);
		options.Add("edge_label", LogicalType::VARCHAR);
		options.Add("vertex_label", LogicalType::VARCHAR);
		options.Add("target_vertex_id", LogicalType::BIGINT);
	});
}

TableFunction GqlBfsFunction() {
	TableFunction function("bfs", {LogicalType::VARCHAR, LogicalType::BIGINT}, BfsFunction);
	function.bind = TraversalBind;
	function.init_global = BfsInit;
	AddTraversalNamedParameters(function);
	return function;
}

TableFunction GqlDfsFunction() {
	TableFunction function("dfs", {LogicalType::VARCHAR, LogicalType::BIGINT}, DfsFunction);
	function.bind = TraversalBind;
	function.init_global = DfsInit;
	AddTraversalNamedParameters(function);
	return function;
}

TableFunction GqlSsspFunction() {
	TableFunction function("sssp", {LogicalType::VARCHAR, LogicalType::BIGINT}, BfsFunction);
	function.bind = SsspBind;
	function.init_global = BfsInit;
	AddTraversalNamedParameters(function);
	return function;
}

TableFunction GqlWeightedSsspFunction() {
	TableFunction function("weighted_sssp", {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::VARCHAR},
	                       WeightedSsspFunction);
	function.bind = WeightedSsspBind;
	function.init_global = WeightedSsspInit;
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("direction", LogicalType::VARCHAR);
		options.Add("edge_label", LogicalType::VARCHAR);
		options.Add("vertex_label", LogicalType::VARCHAR);
		options.Add("target_vertex_id", LogicalType::BIGINT);
	});
	return function;
}

static TableFunction PageRankTableFunction(const string &name, vector<LogicalType> arguments,
                                           table_function_bind_t bind) {
	TableFunction function(Identifier(name), std::move(arguments), PageRankFunction);
	function.bind = bind;
	function.init_global = PageRankInit;
	function.GetSignature().AddArgs("args", LogicalType::VARCHAR);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("damping", LogicalType::DOUBLE);
		options.Add("max_iterations", LogicalType::BIGINT);
		options.Add("tolerance", LogicalType::DOUBLE);
		options.Add("edge_label", LogicalType::VARCHAR);
		options.Add("vertex_label", LogicalType::VARCHAR);
	});
	return function;
}

TableFunction GqlPageRankFunction() {
	return PageRankTableFunction("pagerank", {LogicalType::VARCHAR}, PageRankBind);
}

TableFunction GqlPersonalizedPageRankFunction() {
	// The second argument is a vertex ID or a list of them.
	return PageRankTableFunction("personalized_pagerank", {LogicalType::VARCHAR, LogicalType::ANY},
	                             PersonalizedPageRankBind);
}

static void AddProjectionParameters(TableFunction &function) {
	function.GetSignature().AddArgs("args", LogicalType::VARCHAR);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("edge_label", LogicalType::VARCHAR);
		options.Add("vertex_label", LogicalType::VARCHAR);
	});
}

TableFunction GqlWccFunction() {
	TableFunction function("wcc", {LogicalType::VARCHAR}, WccFunction);
	function.bind = WccBind;
	function.init_global = ComponentInit;
	AddProjectionParameters(function);
	return function;
}

TableFunction GqlSccFunction() {
	TableFunction function("scc", {LogicalType::VARCHAR}, SccFunction);
	function.bind = SccBind;
	function.init_global = ComponentInit;
	AddProjectionParameters(function);
	return function;
}

TableFunction GqlDegreeFunction() {
	TableFunction function("degree", {LogicalType::VARCHAR}, DegreeFunction);
	function.bind = DegreeBind;
	function.init_global = DegreeInit;
	AddProjectionParameters(function);
	return function;
}

TableFunction GqlClosenessFunction() {
	TableFunction function("closeness", {LogicalType::VARCHAR}, ClosenessFunction);
	function.bind = ClosenessBind;
	function.init_global = ClosenessInit;
	AddProjectionParameters(function);
	function.GetSignature().ExtendTypedKwargs(
	    [](TypedKwargs &options) { options.Add("direction", LogicalType::VARCHAR); });
	return function;
}

struct AlgorithmStatsBindData : TableFunctionData {
	string graph_name;
	string algorithm;
};

struct AlgorithmStatsState : GlobalTableFunctionState {
	shared_ptr<GqlAlgorithmMetrics> metrics;
	bool done = false;
};

static unique_ptr<FunctionData> AlgorithmStatsBind(ClientContext &, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<AlgorithmStatsBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	result->algorithm = StringUtil::Lower(input.inputs[1].GetValue<string>());
	if (result->graph_name.empty() || result->algorithm.empty()) {
		throw BinderException("GQL algorithm stats requires a graph name and algorithm name");
	}
	names = {"graph_name",        "algorithm",      "csr_built",     "csr_seconds",  "initialization_seconds",
	         "iteration_seconds", "output_seconds", "total_seconds", "worker_count", "vertex_count",
	         "edge_count",        "iterations",     "converged"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::BOOLEAN};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> AlgorithmStatsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<AlgorithmStatsBindData>();
	auto result = make_uniq<AlgorithmStatsState>();
	auto metrics_state =
	    context.registered_state->GetOrCreate<GqlAlgorithmMetricsState>(GQL_ALGORITHM_METRICS_STATE_KEY);
	auto entry = metrics_state->latest.find(AlgorithmMetricsKey(data.graph_name, data.algorithm));
	if (entry != metrics_state->latest.end()) {
		result->metrics = entry->second;
	}
	return std::move(result);
}

static void AlgorithmStatsFunction(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<AlgorithmStatsState>();
	if (state.done || !state.metrics) {
		return;
	}
	auto &metrics = *state.metrics;
	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(metrics.graph_name));
	output.SetValue(1, 0, Value(metrics.algorithm));
	output.SetValue(2, 0, Value::BOOLEAN(metrics.csr_built));
	output.SetValue(3, 0, Value(metrics.csr_seconds));
	output.SetValue(4, 0, Value(metrics.initialization_seconds));
	output.SetValue(5, 0, Value(metrics.iteration_seconds));
	output.SetValue(6, 0, Value(metrics.output_seconds));
	output.SetValue(7, 0, Value(metrics.total_seconds));
	output.SetValue(8, 0, Value::UBIGINT(metrics.worker_count));
	output.SetValue(9, 0, Value::UBIGINT(metrics.vertex_count));
	output.SetValue(10, 0, Value::UBIGINT(metrics.edge_count));
	output.SetValue(11, 0, Value::UBIGINT(metrics.iterations));
	output.SetValue(12, 0, Value::BOOLEAN(metrics.converged));
	state.done = true;
}

TableFunction GqlAlgorithmStatsFunction() {
	TableFunction function("gql_algorithm_stats", {LogicalType::VARCHAR, LogicalType::VARCHAR}, AlgorithmStatsFunction);
	function.bind = AlgorithmStatsBind;
	function.init_global = AlgorithmStatsInit;
	return function;
}

} // namespace duckdb
