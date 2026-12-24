#include "gql_analytics.hpp"

#include "gql_csr.hpp"
#include "gql_memory.hpp"
#include "gql_parallel.hpp"
#include "gql_projection.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/main/client_context.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>

namespace duckdb {

// Algorithms over the shared simple projection of a graph. Each is one entry in the table at the end of this
// file and one function that fills an AnalyticsResult. No result depends on the number of threads: workers
// either write to places of their own, add integers, or have their sums added up in a fixed order.

struct AnalyticsAlgorithm;

struct AnalyticsBindData : TableFunctionData {
	const AnalyticsAlgorithm *algorithm = nullptr;
	string graph_name;
	string vertex_label;
	string edge_label;
	named_argument_map_t options;

	const Value *Option(const string &name) const {
		auto entry = options.find(Identifier(name));
		return entry == options.end() || entry->second.IsNull() ? nullptr : &entry->second;
	}
	template <class T>
	T Get(const string &name, T default_value) const {
		auto value = Option(name);
		return value ? value->GetValue<T>() : default_value;
	}
	//! The GqlArc directions to follow away from a vertex.
	uint8_t Direction(const string &default_value) const;
	idx_t Positive(const string &name, int64_t default_value) const;
};

struct AnalyticsResult {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlSimpleProjection> graph;
	idx_t row_count = 0;
	//! What fills each output column with rows [begin, begin + count).
	vector<std::function<void(idx_t begin, idx_t count, Vector &target)>> columns;
	//! What the arrays behind the columns take.
	GqlMemoryReservation memory;

	//! Adds a column whose value at each row is value(row).
	template <class T, class VALUE>
	void Add(VALUE value) {
		columns.push_back([value](idx_t begin, idx_t count, Vector &target) {
			auto data = FlatVector::GetDataMutable<T>(target);
			for (idx_t row = 0; row < count; row++) {
				data[row] = value(begin + row);
			}
		});
	}
	uint64_t VertexId(idx_t vertex) const {
		return snapshot->vertex_ids[graph->Ordinal(vertex)];
	}
	//! Has one row per vertex, starting with its ID.
	void PerVertex() {
		row_count = graph->VertexCount();
		Add<uint64_t>([this](idx_t row) { return VertexId(row); });
	}
};

struct AnalyticsColumn {
	string name;
	GqlTypeId type;
};

struct AnalyticsOption {
	string name;
	LogicalType type;
};

struct AnalyticsAlgorithm {
	string name;
	//! What messages call it.
	string title;
	vector<AnalyticsColumn> columns;
	vector<AnalyticsOption> options;
	void (*check)(const AnalyticsBindData &data);
	void (*run)(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result);
};

uint8_t AnalyticsBindData::Direction(const string &default_value) const {
	const auto direction = StringUtil::Lower(Get<string>("direction", default_value));
	if (direction == "out") {
		return GQL_ARC_OUT;
	}
	if (direction == "in") {
		return GQL_ARC_IN;
	}
	if (direction == "both") {
		return GQL_ARC_ANY;
	}
	throw BinderException("GQL %s direction must be 'out', 'in', or 'both'", algorithm->title);
}

idx_t AnalyticsBindData::Positive(const string &name, int64_t default_value) const {
	const auto value = Get<int64_t>(name, default_value);
	if (value <= 0) {
		throw BinderException("GQL %s %s must be positive", algorithm->title, name);
	}
	return NumericCast<idx_t>(value);
}

static uint8_t Reverse(uint8_t direction) {
	return direction == GQL_ARC_ANY ? GQL_ARC_ANY : static_cast<uint8_t>(GQL_ARC_ANY - direction);
}

//! Calls function(neighbor) for the neighbors of a vertex that are reached in a direction, in order.
template <class FUNCTION>
static void ForEachNeighbor(const GqlSimpleProjection &graph, idx_t vertex, uint8_t direction,
                            const FUNCTION &function) {
	const auto end = graph.offsets[vertex + 1];
	for (auto edge = graph.offsets[vertex]; edge < end; edge++) {
		if (graph.arcs[edge] & direction) {
			function(graph.neighbors[edge]);
		}
	}
}

static constexpr idx_t VERTEX_GRAIN = 256;

static vector<uint32_t> Degrees(ClientContext &context, const GqlSimpleProjection &graph, uint8_t direction) {
	vector<uint32_t> result(graph.VertexCount());
	GqlParallelFor(context, result.size(), VERTEX_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			uint32_t degree = 0;
			ForEachNeighbor(graph, vertex, direction, [&](uint32_t) { degree++; });
			result[vertex] = degree;
		}
	});
	return result;
}

static uint64_t MixBits(uint64_t value) {
	value += 0x9e3779b97f4a7c15ULL;
	value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
	value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
	return value ^ (value >> 31);
}

static void CheckNothing(const AnalyticsBindData &) {
}

//===--------------------------------------------------------------------===//
// Triangle count and local clustering coefficient
//===--------------------------------------------------------------------===//

static void RunTriangleCount(ClientContext &context, const AnalyticsBindData &, AnalyticsResult &result) {
	auto &graph = *result.graph;
	result.memory.Grow(context, graph.VertexCount() * 2 * sizeof(uint64_t), "Counting triangles");
	auto triangles = make_shared_ptr<GqlTriangles>(GqlCountTriangles(context, graph));
	result.PerVertex();
	result.Add<uint64_t>([triangles](idx_t row) { return triangles->counts[row]; });
	result.Add<uint64_t>([&graph](idx_t row) { return graph.Degree(row); });
	result.Add<double>([triangles, &graph](idx_t row) {
		const auto degree = graph.Degree(row);
		return degree < 2 ? 0.0
		                  : (2.0 * static_cast<double>(triangles->counts[row])) /
		                        (static_cast<double>(degree) * static_cast<double>(degree - 1));
	});
	result.Add<uint64_t>([triangles](idx_t) { return triangles->total; });
}

// As Graphalytics defines it: the neighbors of a vertex are those in either direction, and the edges between
// them count once for each direction. For a graph with every edge in both directions that is the usual
// coefficient.
static void RunLcc(ClientContext &context, const AnalyticsBindData &, AnalyticsResult &result) {
	auto &graph = *result.graph;
	result.memory.Grow(context, graph.VertexCount() * 2 * sizeof(uint64_t), "Counting triangles");
	auto triangles = make_shared_ptr<GqlTriangles>(GqlCountTriangles(context, graph));
	result.PerVertex();
	result.Add<uint64_t>([&graph](idx_t row) { return graph.Degree(row); });
	result.Add<uint64_t>([triangles](idx_t row) { return triangles->neighbor_arcs[row]; });
	result.Add<double>([triangles, &graph](idx_t row) {
		const auto degree = graph.Degree(row);
		return degree < 2 ? 0.0
		                  : static_cast<double>(triangles->neighbor_arcs[row]) /
		                        (static_cast<double>(degree) * static_cast<double>(degree - 1));
	});
}

//===--------------------------------------------------------------------===//
// Louvain and Leiden
//===--------------------------------------------------------------------===//

static GqlCommunityOptions CommunityOptions(const AnalyticsBindData &data, bool refine) {
	const auto &title = data.algorithm->title;
	GqlCommunityOptions options;
	options.refine = refine;
	options.resolution = data.Get<double>("resolution", options.resolution);
	options.tolerance = data.Get<double>("tolerance", options.tolerance);
	options.max_iterations = data.Positive("max_iterations", NumericCast<int64_t>(options.max_iterations));
	options.max_levels = data.Positive("max_levels", NumericCast<int64_t>(options.max_levels));
	if (!std::isfinite(options.resolution) || options.resolution <= 0.0) {
		throw BinderException("GQL %s resolution must be positive and finite", title);
	}
	if (!std::isfinite(options.tolerance) || options.tolerance < 0.0) {
		throw BinderException("GQL %s tolerance must be non-negative and finite", title);
	}
	return options;
}

static void CheckCommunities(const AnalyticsBindData &data) {
	CommunityOptions(data, false);
}

static void RunCommunities(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result,
                           bool refine) {
	auto &graph = *result.graph;
	const auto count = graph.VertexCount();
	result.memory.Grow(context, count * (sizeof(uint32_t) + 2 * sizeof(uint64_t)), "Finding communities");
	auto found = make_shared_ptr<GqlCommunities>(GqlFindCommunities(context, graph, CommunityOptions(data, refine)));
	// A community is known by the lowest ID of its vertices.
	auto ids = make_shared_ptr<vector<uint64_t>>(found->community_count, std::numeric_limits<uint64_t>::max());
	auto sizes = make_shared_ptr<vector<uint64_t>>(found->community_count, 0);
	for (idx_t vertex = 0; vertex < count; vertex++) {
		const auto community = found->communities[vertex];
		(*ids)[community] = MinValue((*ids)[community], result.VertexId(vertex));
		(*sizes)[community]++;
	}
	result.PerVertex();
	result.Add<uint64_t>([found, ids](idx_t row) { return (*ids)[found->communities[row]]; });
	result.Add<uint64_t>([found, sizes](idx_t row) { return (*sizes)[found->communities[row]]; });
	result.Add<double>([found](idx_t) { return found->modularity; });
	result.Add<uint64_t>([found](idx_t) { return found->levels; });
	result.Add<uint64_t>([found](idx_t) { return found->iterations; });
	result.Add<bool>([found](idx_t) { return found->converged; });
}

static void RunLouvain(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result) {
	RunCommunities(context, data, result, false);
}

static void RunLeiden(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result) {
	RunCommunities(context, data, result, true);
}

//===--------------------------------------------------------------------===//
// K-core
//===--------------------------------------------------------------------===//

// Batagelj and Zaversnik: takes away a vertex of lowest degree until none is left, in time linear in the edges.
static void RunKCore(ClientContext &context, const AnalyticsBindData &, AnalyticsResult &result) {
	static constexpr const char *PURPOSE = "Finding k-cores";
	auto &graph = *result.graph;
	const auto count = graph.VertexCount();
	result.memory.Grow(context, count * sizeof(uint32_t), PURPOSE);
	GqlMemoryReservation scratch;
	scratch.Grow(context, count * 3 * sizeof(uint32_t), PURPOSE);
	auto cores = make_shared_ptr<vector<uint32_t>>(count);
	auto &degrees = *cores;
	uint32_t highest = 0;
	for (idx_t vertex = 0; vertex < count; vertex++) {
		degrees[vertex] = NumericCast<uint32_t>(graph.Degree(vertex));
		highest = MaxValue(highest, degrees[vertex]);
	}
	// The vertices in order of degree, where each is among them, and where each degree starts.
	vector<uint32_t> starts(idx_t(highest) + 2, 0), order(count), places(count);
	for (const auto degree : degrees) {
		starts[degree + 1]++;
	}
	for (idx_t degree = 0; degree <= highest; degree++) {
		starts[degree + 1] += starts[degree];
	}
	auto cursors = starts;
	for (idx_t vertex = 0; vertex < count; vertex++) {
		places[vertex] = cursors[degrees[vertex]]++;
		order[places[vertex]] = static_cast<uint32_t>(vertex);
	}
	for (idx_t place = 0; place < count; place++) {
		if (place % 4096 == 0 && context.IsInterrupted()) {
			throw InterruptException();
		}
		const auto vertex = order[place];
		const auto core = degrees[vertex];
		for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
			const auto neighbor = graph.neighbors[edge];
			if (degrees[neighbor] <= core) {
				continue;
			}
			// Swaps with the first vertex of the same degree, which then belongs to the degree below.
			auto &start = starts[degrees[neighbor]];
			start = MaxValue(start, static_cast<uint32_t>(place + 1));
			const auto other = order[start];
			std::swap(order[start], order[places[neighbor]]);
			std::swap(places[other], places[neighbor]);
			start++;
			degrees[neighbor]--;
		}
	}
	result.PerVertex();
	result.Add<uint64_t>([cores](idx_t row) { return (*cores)[row]; });
	result.Add<uint64_t>([&graph](idx_t row) { return graph.Degree(row); });
}

//===--------------------------------------------------------------------===//
// Similarity of vertices by the neighbors they share
//===--------------------------------------------------------------------===//

struct VertexPair {
	uint32_t vertex;
	uint32_t other;
	uint32_t rank;
	uint32_t shared;
	double score;
};

struct PairOptions {
	//! Which way a vertex's edges run to the neighbors that count.
	uint8_t direction = GQL_ARC_ANY;
	idx_t top_k = 10;
	double cutoff = 0;
	idx_t degree_cutoff = 1;
	bool only_unconnected = false;
	bool has_source = false;
	uint64_t source_id = 0;
};

static PairOptions ReadPairOptions(const AnalyticsBindData &data, const string &direction) {
	PairOptions options;
	options.direction = data.Direction(direction);
	options.top_k = data.Positive("top_k", 10);
	options.degree_cutoff = data.Positive("degree_cutoff", 1);
	options.cutoff = data.Get<double>("cutoff", 0.0);
	if (!std::isfinite(options.cutoff) || options.cutoff < 0) {
		throw BinderException("GQL %s cutoff must be non-negative and finite", data.algorithm->title);
	}
	options.only_unconnected = data.Get<bool>("only_unconnected", false);
	if (data.Option("source_id")) {
		const auto source = data.Get<int64_t>("source_id", 0);
		if (source < 0) {
			throw BinderException("GQL %s source_id must be non-negative", data.algorithm->title);
		}
		options.has_source = true;
		options.source_id = NumericCast<uint64_t>(source);
	}
	return options;
}

//! For every vertex, the other vertices that score highest. A pair scores score(weight, shared, vertex, other),
//! where weight is the sum of weigh(neighbor) over the neighbors they share.
template <class WEIGH, class SCORE>
static void FindPairs(ClientContext &context, const PairOptions &options, const vector<uint32_t> &degrees,
                      AnalyticsResult &result, const WEIGH &weigh, const SCORE &score) {
	static constexpr const char *PURPOSE = "Comparing vertices";
	static constexpr idx_t GRAIN = 64;
	auto &graph = *result.graph;
	const auto count = graph.VertexCount();
	idx_t first = 0, last = count;
	if (options.has_source) {
		idx_t ordinal = 0;
		idx_t place = count;
		if (GqlTryGetCsrOrdinal(*result.snapshot, options.source_id, ordinal)) {
			place = graph.ordinals.empty()
			            ? ordinal
			            : NumericCast<idx_t>(std::lower_bound(graph.ordinals.begin(), graph.ordinals.end(), ordinal) -
			                                 graph.ordinals.begin());
		}
		if (place >= count || graph.Ordinal(place) != ordinal) {
			throw InvalidInputException("GQL source vertex %llu does not exist in the projected graph",
			                            static_cast<unsigned long long>(options.source_id));
		}
		first = place;
		last = place + 1;
	}
	struct Worker {
		vector<double> weights;
		vector<uint32_t> shared;
		vector<uint32_t> touched;
		vector<uint8_t> connected;
		vector<VertexPair> found;
	};
	GqlMemoryReservation scratch;
	const auto worker_count = scratch.GrowPerWorker(
	    context, GqlParallelWorkers(context, last - first, GRAIN),
	    count * (sizeof(double) + 2 * sizeof(uint32_t) + (options.only_unconnected ? 1 : 0)), PURPOSE);
	vector<Worker> workers(worker_count);
	auto chunks = make_shared_ptr<vector<vector<VertexPair>>>((last - first + GRAIN - 1) / GRAIN);
	mutex memory_lock;
	const auto forward = options.direction, backward = Reverse(options.direction);
	GqlParallelFor(
	    context, last - first, GRAIN,
	    [&](idx_t worker_index, idx_t begin, idx_t end) {
		    auto &worker = workers[worker_index];
		    worker.weights.resize(count, 0.0);
		    worker.shared.resize(count, 0);
		    if (options.only_unconnected) {
			    worker.connected.resize(count, 0);
		    }
		    vector<VertexPair> kept;
		    for (idx_t vertex = first + begin; vertex < first + end; vertex++) {
			    if (degrees[vertex] < options.degree_cutoff) {
				    continue;
			    }
			    if (context.IsInterrupted()) {
				    throw InterruptException();
			    }
			    worker.touched.clear();
			    worker.found.clear();
			    ForEachNeighbor(graph, vertex, forward, [&](uint32_t middle) {
				    const auto weight = weigh(middle);
				    ForEachNeighbor(graph, middle, backward, [&](uint32_t other) {
					    if (worker.shared[other]++ == 0) {
						    worker.touched.push_back(other);
					    }
					    worker.weights[other] += weight;
				    });
			    });
			    if (options.only_unconnected) {
				    ForEachNeighbor(graph, vertex, GQL_ARC_ANY, [&](uint32_t other) { worker.connected[other] = 1; });
			    }
			    for (const auto other : worker.touched) {
				    const auto shared = worker.shared[other];
				    const auto weight = worker.weights[other];
				    worker.shared[other] = 0;
				    worker.weights[other] = 0;
				    if (other == vertex || degrees[other] < options.degree_cutoff ||
				        (options.only_unconnected && worker.connected[other])) {
					    continue;
				    }
				    const auto value = score(weight, shared, vertex, other);
				    if (value >= options.cutoff) {
					    worker.found.push_back({static_cast<uint32_t>(vertex), other, 0, shared, value});
				    }
			    }
			    if (options.only_unconnected) {
				    ForEachNeighbor(graph, vertex, GQL_ARC_ANY, [&](uint32_t other) { worker.connected[other] = 0; });
			    }
			    const auto keep = MinValue<idx_t>(options.top_k, worker.found.size());
			    std::partial_sort(worker.found.begin(), worker.found.begin() + NumericCast<int64_t>(keep),
			                      worker.found.end(), [](const VertexPair &left, const VertexPair &right) {
				                      return left.score > right.score ||
				                             (left.score == right.score && left.other < right.other);
			                      });
			    for (idx_t rank = 0; rank < keep; rank++) {
				    worker.found[rank].rank = NumericCast<uint32_t>(rank + 1);
				    kept.push_back(worker.found[rank]);
			    }
		    }
		    kept.shrink_to_fit();
		    if (!kept.empty()) {
			    lock_guard<mutex> guard(memory_lock);
			    result.memory.Grow(context, kept.size() * sizeof(VertexPair), PURPOSE);
		    }
		    (*chunks)[begin / GRAIN] = std::move(kept);
	    },
	    worker_count);
	// Rows are found by the chunk they are in.
	auto starts = make_shared_ptr<vector<idx_t>>();
	for (const auto &chunk : *chunks) {
		starts->push_back(result.row_count);
		result.row_count += chunk.size();
	}
	auto pair = [chunks, starts](idx_t row) -> const VertexPair & {
		const auto chunk =
		    NumericCast<idx_t>(std::upper_bound(starts->begin(), starts->end(), row) - starts->begin()) - 1;
		return (*chunks)[chunk][row - (*starts)[chunk]];
	};
	result.Add<uint64_t>([&result, pair](idx_t row) { return result.VertexId(pair(row).vertex); });
	result.Add<uint64_t>([&result, pair](idx_t row) { return result.VertexId(pair(row).other); });
	result.Add<double>([pair](idx_t row) { return pair(row).score; });
	result.Add<uint64_t>([pair](idx_t row) { return pair(row).shared; });
	result.Add<uint64_t>([pair](idx_t row) { return pair(row).rank; });
}

static string SimilarityMetric(const AnalyticsBindData &data) {
	auto metric = StringUtil::Lower(data.Get<string>("metric", "jaccard"));
	if (metric != "jaccard" && metric != "cosine" && metric != "overlap") {
		throw BinderException("GQL node similarity metric must be 'jaccard', 'cosine', or 'overlap'");
	}
	return metric;
}

static void CheckNodeSimilarity(const AnalyticsBindData &data) {
	SimilarityMetric(data);
	ReadPairOptions(data, "out");
}

static void RunNodeSimilarity(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result) {
	const auto options = ReadPairOptions(data, "out");
	const auto metric = SimilarityMetric(data);
	const auto degrees = Degrees(context, *result.graph, options.direction);
	const bool jaccard = metric == "jaccard", cosine = metric == "cosine";
	FindPairs(
	    context, options, degrees, result, [](uint32_t) { return 1.0; },
	    [&](double shared, uint32_t, idx_t vertex, uint32_t other) {
		    const double left = degrees[vertex], right = degrees[other];
		    if (jaccard) {
			    return shared / (left + right - shared);
		    }
		    return shared / (cosine ? std::sqrt(left * right) : MinValue(left, right));
	    });
}

static void CheckLinkPrediction(const AnalyticsBindData &data) {
	ReadPairOptions(data, "both");
}

static void RunCommonNeighbors(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result) {
	const auto options = ReadPairOptions(data, "both");
	const auto degrees = Degrees(context, *result.graph, options.direction);
	FindPairs(
	    context, options, degrees, result, [](uint32_t) { return 1.0; },
	    [](double shared, uint32_t, idx_t, uint32_t) { return shared; });
}

static void RunAdamicAdar(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result) {
	const auto options = ReadPairOptions(data, "both");
	auto &graph = *result.graph;
	const auto degrees = Degrees(context, graph, options.direction);
	// A shared neighbor has at least the two it is shared by.
	FindPairs(
	    context, options, degrees, result,
	    [&](uint32_t middle) { return 1.0 / std::log(static_cast<double>(MaxValue<idx_t>(2, graph.Degree(middle)))); },
	    [](double weight, uint32_t, idx_t, uint32_t) { return weight; });
}

//===--------------------------------------------------------------------===//
// Betweenness centrality
//===--------------------------------------------------------------------===//

static void CheckBetweenness(const AnalyticsBindData &data) {
	data.Direction("out");
	if (data.Option("samples")) {
		data.Positive("samples", 1);
	}
}

//! Sums of floating-point numbers depend on their order, so sources are dealt to a fixed number of sums.
static constexpr idx_t BETWEENNESS_SUMS = 16;

// Brandes: from each source, counts shortest paths outwards and then adds up, backwards, the share of them that
// passes through each vertex. With `samples`, only from that many sources, scaled up to all.
static void RunBetweenness(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result) {
	static constexpr const char *PURPOSE = "Computing betweenness centrality";
	auto &graph = *result.graph;
	const auto count = graph.VertexCount();
	const auto direction = data.Direction("out");
	vector<uint32_t> sources(count);
	for (idx_t vertex = 0; vertex < count; vertex++) {
		sources[vertex] = static_cast<uint32_t>(vertex);
	}
	if (data.Option("samples")) {
		const auto samples = MinValue(count, data.Positive("samples", 1));
		const auto seed = MixBits(static_cast<uint64_t>(data.Get<int64_t>("seed", 42)));
		vector<std::pair<uint64_t, uint32_t>> drawn(count);
		for (idx_t vertex = 0; vertex < count; vertex++) {
			drawn[vertex] = {MixBits(seed ^ result.VertexId(vertex)), static_cast<uint32_t>(vertex)};
		}
		std::partial_sort(drawn.begin(), drawn.begin() + NumericCast<int64_t>(samples), drawn.end());
		sources.resize(samples);
		for (idx_t index = 0; index < samples; index++) {
			sources[index] = drawn[index].second;
		}
	}
	result.memory.Grow(context, count * sizeof(double), PURPOSE);
	auto scores = make_shared_ptr<vector<double>>(count, 0.0);
	const auto sum_count = MinValue<idx_t>(BETWEENNESS_SUMS, sources.size());
	struct Worker {
		vector<double> paths;
		vector<double> dependencies;
		vector<uint32_t> depths;
		vector<uint32_t> order;
	};
	GqlMemoryReservation scratch;
	scratch.Grow(context, sum_count * count * sizeof(double), PURPOSE);
	const auto worker_count = scratch.GrowPerWorker(context, GqlParallelWorkers(context, sum_count, 1),
	                                                count * (2 * sizeof(double) + 2 * sizeof(uint32_t)), PURPOSE);
	vector<Worker> workers(worker_count);
	vector<vector<double>> sums(sum_count);
	static constexpr uint32_t UNSEEN = std::numeric_limits<uint32_t>::max();
	GqlParallelFor(
	    context, sum_count, 1,
	    [&](idx_t worker_index, idx_t begin, idx_t) {
		    auto &worker = workers[worker_index];
		    worker.paths.resize(count, 0.0);
		    worker.dependencies.resize(count, 0.0);
		    worker.depths.resize(count, UNSEEN);
		    auto &sum = sums[begin];
		    sum.assign(count, 0.0);
		    for (idx_t index = begin; index < sources.size(); index += sum_count) {
			    if (context.IsInterrupted()) {
				    throw InterruptException();
			    }
			    const auto source = sources[index];
			    auto &order = worker.order;
			    order.clear();
			    order.push_back(source);
			    worker.depths[source] = 0;
			    worker.paths[source] = 1;
			    for (idx_t head = 0; head < order.size(); head++) {
				    const auto vertex = order[head];
				    const auto depth = worker.depths[vertex] + 1;
				    ForEachNeighbor(graph, vertex, direction, [&](uint32_t neighbor) {
					    if (worker.depths[neighbor] == UNSEEN) {
						    worker.depths[neighbor] = depth;
						    order.push_back(neighbor);
					    }
					    if (worker.depths[neighbor] == depth) {
						    worker.paths[neighbor] += worker.paths[vertex];
					    }
				    });
			    }
			    for (idx_t tail = order.size(); tail-- > 0;) {
				    const auto vertex = order[tail];
				    const auto depth = worker.depths[vertex] + 1;
				    double dependency = 0;
				    ForEachNeighbor(graph, vertex, direction, [&](uint32_t neighbor) {
					    if (worker.depths[neighbor] == depth) {
						    dependency += (1.0 + worker.dependencies[neighbor]) / worker.paths[neighbor];
					    }
				    });
				    worker.dependencies[vertex] = dependency * worker.paths[vertex];
				    if (vertex != source) {
					    sum[vertex] += worker.dependencies[vertex];
				    }
			    }
			    for (const auto vertex : order) {
				    worker.depths[vertex] = UNSEEN;
				    worker.paths[vertex] = 0;
				    worker.dependencies[vertex] = 0;
			    }
		    }
	    },
	    worker_count);
	double scale = sources.empty() ? 1.0 : static_cast<double>(count) / static_cast<double>(sources.size());
	if (direction == GQL_ARC_ANY) {
		// Each pair was seen from both of its ends.
		scale /= 2;
	}
	if (data.Get<bool>("normalized", false)) {
		const auto pairs = static_cast<double>(count - MinValue<idx_t>(count, 1)) *
		                   static_cast<double>(count - MinValue<idx_t>(count, 2));
		scale = pairs == 0 ? 0 : scale * (direction == GQL_ARC_ANY ? 2 : 1) / pairs;
	}
	GqlParallelFor(context, count, 4096, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			double total = 0;
			for (const auto &sum : sums) {
				total += sum[vertex];
			}
			(*scores)[vertex] = total * scale;
		}
	});
	result.PerVertex();
	result.Add<double>([scores](idx_t row) { return (*scores)[row]; });
	const uint64_t source_count = sources.size();
	result.Add<uint64_t>([source_count](idx_t) { return source_count; });
}

//===--------------------------------------------------------------------===//
// FastRP
//===--------------------------------------------------------------------===//

static vector<double> IterationWeights(const AnalyticsBindData &data) {
	auto value = data.Option("iteration_weights");
	if (!value) {
		return {0.0, 1.0, 1.0};
	}
	vector<double> weights;
	for (const auto &weight : ListValue::GetChildren(*value)) {
		weights.push_back(weight.IsNull() ? std::numeric_limits<double>::quiet_NaN() : weight.GetValue<double>());
		if (!std::isfinite(weights.back())) {
			throw BinderException("GQL FastRP iteration_weights must be finite");
		}
	}
	if (weights.empty()) {
		throw BinderException("GQL FastRP iteration_weights must not be empty");
	}
	return weights;
}

static void CheckFastRp(const AnalyticsBindData &data) {
	data.Direction("both");
	IterationWeights(data);
	if (data.Positive("embedding_dimension", 128) > 65536) {
		throw BinderException("GQL FastRP embedding_dimension must be at most 65536");
	}
	if (!std::isfinite(data.Get<double>("normalization_strength", 0.0))) {
		throw BinderException("GQL FastRP normalization_strength must be finite");
	}
}

// Chen et al. 2019: starts every vertex at a sparse random vector, replaces it repeatedly by the average of its
// neighbors' vectors, and adds up the weighted unit vectors of the rounds.
static void RunFastRp(ClientContext &context, const AnalyticsBindData &data, AnalyticsResult &result) {
	static constexpr const char *PURPOSE = "Computing FastRP embeddings";
	static constexpr idx_t GRAIN = 64;
	auto &graph = *result.graph;
	const auto count = graph.VertexCount();
	const auto dimension = data.Positive("embedding_dimension", 128);
	const auto weights = IterationWeights(data);
	const auto direction = data.Direction("both");
	const auto strength = data.Get<double>("normalization_strength", 0.0);
	const auto seed = MixBits(static_cast<uint64_t>(data.Get<int64_t>("seed", 42)));
	const auto bytes = count * dimension * sizeof(float);
	result.memory.Grow(context, bytes, PURPOSE);
	GqlMemoryReservation scratch;
	scratch.Grow(context, 2 * bytes, PURPOSE);
	auto embeddings = make_shared_ptr<vector<float>>(count * dimension, 0.0F);
	vector<float> current(count * dimension), next(count * dimension);
	GqlParallelFor(context, count, GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			const auto degree = static_cast<double>(graph.Degree(vertex));
			const auto size = static_cast<float>(std::sqrt(3.0 / static_cast<double>(dimension)) *
			                                     (degree == 0 || strength == 0 ? 1.0 : std::pow(degree, strength)));
			// Drawn from the vertex's ID, so that a vertex keeps its vector when others come and go.
			auto state = MixBits(seed ^ result.VertexId(vertex));
			for (idx_t index = 0; index < dimension; index++) {
				state = MixBits(state);
				const auto draw = state % 6;
				current[vertex * dimension + index] = draw == 0 ? size : draw == 1 ? -size : 0.0F;
			}
		}
	});
	for (const auto weight : weights) {
		GqlParallelFor(context, count, GRAIN, [&](idx_t, idx_t begin, idx_t end) {
			for (idx_t vertex = begin; vertex < end; vertex++) {
				auto target = next.data() + vertex * dimension;
				std::fill(target, target + dimension, 0.0F);
				idx_t degree = 0;
				ForEachNeighbor(graph, vertex, direction, [&](uint32_t neighbor) {
					const auto source = current.data() + idx_t(neighbor) * dimension;
					for (idx_t index = 0; index < dimension; index++) {
						target[index] += source[index];
					}
					degree++;
				});
				if (degree == 0) {
					continue;
				}
				double squares = 0;
				for (idx_t index = 0; index < dimension; index++) {
					target[index] /= static_cast<float>(degree);
					squares += static_cast<double>(target[index]) * static_cast<double>(target[index]);
				}
				if (squares > 0 && weight != 0) {
					const auto factor = static_cast<float>(weight / std::sqrt(squares));
					auto embedding = embeddings->data() + vertex * dimension;
					for (idx_t index = 0; index < dimension; index++) {
						embedding[index] += factor * target[index];
					}
				}
			}
		});
		current.swap(next);
	}
	result.PerVertex();
	result.columns.push_back([embeddings, dimension](idx_t begin, idx_t rows, Vector &target) {
		ListVector::Reserve(target, rows * dimension);
		auto entries = FlatVector::GetDataMutable<list_entry_t>(target);
		for (idx_t row = 0; row < rows; row++) {
			entries[row] = {row * dimension, dimension};
		}
		auto values = FlatVector::GetDataMutable<float>(ListVector::GetChildMutable(target));
		std::copy_n(embeddings->data() + begin * dimension, rows * dimension, values);
		ListVector::SetListSize(target, rows * dimension);
	});
}

//===--------------------------------------------------------------------===//
// The table
//===--------------------------------------------------------------------===//

static const vector<AnalyticsAlgorithm> &Algorithms() {
	using T = GqlTypeId;
	static const vector<AnalyticsColumn> community_columns = {
	    {"vertex_id", T::ELEMENT_ID}, {"community_id", T::ELEMENT_ID}, {"community_size", T::INTEGER},
	    {"modularity", T::DOUBLE},    {"levels", T::INTEGER},          {"iterations", T::INTEGER},
	    {"converged", T::BOOLEAN}};
	static const vector<AnalyticsOption> community_options = {{"resolution", LogicalType::DOUBLE},
	                                                          {"max_iterations", LogicalType::BIGINT},
	                                                          {"max_levels", LogicalType::BIGINT},
	                                                          {"tolerance", LogicalType::DOUBLE}};
	auto pair_columns = [](const string &score) {
		return vector<AnalyticsColumn> {{"vertex_id", T::ELEMENT_ID},
		                                {"other_vertex_id", T::ELEMENT_ID},
		                                {score, T::DOUBLE},
		                                {"shared_neighbor_count", T::INTEGER},
		                                {"rank", T::INTEGER}};
	};
	static const vector<AnalyticsOption> pair_options = {
	    {"direction", LogicalType::VARCHAR}, {"top_k", LogicalType::BIGINT},
	    {"cutoff", LogicalType::DOUBLE},     {"degree_cutoff", LogicalType::BIGINT},
	    {"source_id", LogicalType::BIGINT},  {"only_unconnected", LogicalType::BOOLEAN}};
	auto similarity_options = pair_options;
	similarity_options.push_back({"metric", LogicalType::VARCHAR});
	static const vector<AnalyticsAlgorithm> algorithms = {
	    {"triangle_count",
	     "triangle count",
	     {{"vertex_id", T::ELEMENT_ID},
	      {"triangle_count", T::INTEGER},
	      {"degree", T::INTEGER},
	      {"local_clustering_coefficient", T::DOUBLE},
	      {"global_triangle_count", T::INTEGER}},
	     {},
	     CheckNothing,
	     RunTriangleCount},
	    {"lcc",
	     "local clustering coefficient",
	     {{"vertex_id", T::ELEMENT_ID},
	      {"degree", T::INTEGER},
	      {"directed_neighbor_edge_count", T::INTEGER},
	      {"local_clustering_coefficient", T::DOUBLE}},
	     {},
	     CheckNothing,
	     RunLcc},
	    {"louvain", "Louvain", community_columns, community_options, CheckCommunities, RunLouvain},
	    {"leiden", "Leiden", community_columns, community_options, CheckCommunities, RunLeiden},
	    {"k_core",
	     "k-core",
	     {{"vertex_id", T::ELEMENT_ID}, {"core_number", T::INTEGER}, {"degree", T::INTEGER}},
	     {},
	     CheckNothing,
	     RunKCore},
	    {"node_similarity", "node similarity", pair_columns("similarity"), similarity_options, CheckNodeSimilarity,
	     RunNodeSimilarity},
	    {"common_neighbors", "common neighbors", pair_columns("score"), pair_options, CheckLinkPrediction,
	     RunCommonNeighbors},
	    {"adamic_adar", "Adamic-Adar", pair_columns("score"), pair_options, CheckLinkPrediction, RunAdamicAdar},
	    {"betweenness",
	     "betweenness",
	     {{"vertex_id", T::ELEMENT_ID}, {"betweenness_centrality", T::DOUBLE}, {"source_count", T::INTEGER}},
	     {{"direction", LogicalType::VARCHAR},
	      {"samples", LogicalType::BIGINT},
	      {"seed", LogicalType::BIGINT},
	      {"normalized", LogicalType::BOOLEAN}},
	     CheckBetweenness,
	     RunBetweenness},
	    {"fastrp",
	     "FastRP",
	     {{"vertex_id", T::ELEMENT_ID}, {"embedding", T::LIST}},
	     {{"embedding_dimension", LogicalType::BIGINT},
	      {"iteration_weights", LogicalType::LIST(LogicalType::DOUBLE)},
	      {"normalization_strength", LogicalType::DOUBLE},
	      {"direction", LogicalType::VARCHAR},
	      {"seed", LogicalType::BIGINT}},
	     CheckFastRp,
	     RunFastRp}};
	return algorithms;
}

static const AnalyticsAlgorithm *FindAlgorithm(const string &name) {
	for (const auto &algorithm : Algorithms()) {
		if (StringUtil::CIEquals(algorithm.name, name)) {
			return &algorithm;
		}
	}
	return nullptr;
}

const vector<GqlProcedureDefinition> &GqlAnalyticsProcedures() {
	static const vector<GqlProcedureDefinition> procedures = [] {
		vector<GqlProcedureDefinition> result;
		for (const auto &algorithm : Algorithms()) {
			GqlProcedureDefinition definition;
			definition.procedure_namespace = "algo";
			definition.name = algorithm.name;
			definition.input_mode = GqlProcedureInputMode::NONE;
			definition.arguments = {
			    {"graph", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION},
			    {"vertex_label", {GqlTypeId::STRING, false}, GqlProcedureArgumentMode::CONFIGURATION, true}};
			for (const auto &column : algorithm.columns) {
				definition.outputs.push_back({column.name, {column.type, false}});
			}
			result.push_back(std::move(definition));
		}
		return result;
	}();
	return procedures;
}

//===--------------------------------------------------------------------===//
// Running
//===--------------------------------------------------------------------===//

LogicalType GqlAlgorithmOutputType(GqlTypeId type) {
	switch (type) {
	case GqlTypeId::INTEGER:
		return LogicalType::UBIGINT;
	case GqlTypeId::LIST:
		return LogicalType::LIST(LogicalType::FLOAT);
	default:
		return GqlDuckType({type, false});
	}
}

struct AnalyticsInfo : TableFunctionInfo {
	explicit AnalyticsInfo(const AnalyticsAlgorithm &algorithm_p) : algorithm(algorithm_p) {
	}
	const AnalyticsAlgorithm &algorithm;
};

struct AnalyticsState : GlobalTableFunctionState {
	bool initialized = false;
	AnalyticsResult result;
	idx_t offset = 0;
};

static unique_ptr<FunctionData> AnalyticsBind(ClientContext &, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	const auto *algorithm = &input.info->Cast<AnalyticsInfo>().algorithm;
	if ((input.inputs.size() != 1 && input.inputs.size() != 2) || input.inputs[0].IsNull() ||
	    input.inputs[0].GetValue<string>().empty()) {
		throw BinderException("GQL %s requires a graph name", algorithm->title);
	}
	auto result = make_uniq<AnalyticsBindData>();
	result->algorithm = algorithm;
	result->graph_name = input.inputs[0].GetValue<string>();
	result->options = input.named_parameters;
	result->edge_label = StringUtil::Lower(result->Get<string>("edge_label", string()));
	result->vertex_label = StringUtil::Lower(result->Get<string>("vertex_label", string()));
	if (input.inputs.size() == 2 && !input.inputs[1].IsNull()) {
		if (!result->vertex_label.empty()) {
			throw BinderException("GQL algorithm vertex_label cannot be both positional and named");
		}
		result->vertex_label = StringUtil::Lower(input.inputs[1].GetValue<string>());
	}
	algorithm->check(*result);
	for (const auto &column : algorithm->columns) {
		names.emplace_back(column.name);
		return_types.push_back(GqlAlgorithmOutputType(column.type));
	}
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> AnalyticsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<AnalyticsState>();
}

void GqlAnalyticsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<AnalyticsBindData>();
	auto &state = input.global_state->Cast<AnalyticsState>();
	auto &result = state.result;
	if (!state.initialized) {
		result.snapshot = GqlGetOrBuildCsrSnapshot(context, data.graph_name,
		                                           GqlProjectionCapabilities(data.vertex_label, data.edge_label));
		result.graph = GqlGetSimpleProjection(context, result.snapshot, data.vertex_label, data.edge_label);
		data.algorithm->run(context, data, result);
		state.initialized = true;
	}
	const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, result.row_count - state.offset);
	for (idx_t column = 0; column < result.columns.size(); column++) {
		result.columns[column](state.offset, count, output.data[column]);
	}
	state.offset += count;
	output.SetChildCardinality(count);
}

vector<TableFunction> GqlAnalyticsFunctions() {
	vector<TableFunction> functions;
	for (const auto &algorithm : Algorithms()) {
		TableFunction function(Identifier(algorithm.name), {LogicalType::VARCHAR}, GqlAnalyticsFunction, AnalyticsBind,
		                       AnalyticsInit);
		function.function_info = make_shared_ptr<AnalyticsInfo>(algorithm);
		function.GetSignature().AddArgs("args", LogicalType::VARCHAR);
		function.GetSignature().WithTypedKwargs("options", [&](TypedKwargs &options) {
			options.Add("edge_label", LogicalType::VARCHAR);
			options.Add("vertex_label", LogicalType::VARCHAR);
			for (const auto &option : algorithm.options) {
				options.Add(Identifier(option.name), option.type);
			}
		});
		functions.push_back(std::move(function));
	}
	return functions;
}

bool GqlIsAnalyticsProcedure(const string &name) {
	return FindAlgorithm(name) != nullptr;
}

unique_ptr<FunctionData> GqlAnalyticsCallBind(const string &name, const string &graph_name,
                                              const string &vertex_label) {
	auto result = make_uniq<AnalyticsBindData>();
	result->algorithm = FindAlgorithm(name);
	result->graph_name = graph_name;
	result->vertex_label = StringUtil::Lower(vertex_label);
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> GqlAnalyticsCallState() {
	return make_uniq<AnalyticsState>();
}

} // namespace duckdb
