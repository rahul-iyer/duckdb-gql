#include "gql_projection.hpp"

#include "gql_parallel.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace duckdb {

//! Vertices handed to a worker at a time where the work per vertex is its degree.
static constexpr idx_t NEIGHBOR_GRAIN = 256;
static constexpr uint32_t NO_VERTEX = std::numeric_limits<uint32_t>::max();

using AtomicCounts = unique_ptr<atomic<uint64_t>[]>;

static AtomicCounts MakeAtomicCounts(idx_t count) {
	auto result = make_uniq_array<atomic<uint64_t>>(count);
	for (idx_t index = 0; index < count; index++) {
		result[index].store(0, std::memory_order_relaxed);
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Building
//===--------------------------------------------------------------------===//

GqlCsrCapabilities GqlProjectionCapabilities(const string &vertex_label, const string &edge_label) {
	GqlCsrCapabilities result = GQL_CSR_OUTGOING;
	if (!edge_label.empty()) {
		result |= GQL_CSR_EDGE_LABELS;
	}
	if (!vertex_label.empty()) {
		result |= GQL_CSR_VERTEX_LABELS;
	}
	return result;
}

static shared_ptr<GqlSimpleProjection> BuildProjection(ClientContext &context, const GqlCsrSnapshot &snapshot,
                                                       const string &vertex_label, const string &edge_label) {
	const auto snapshot_count = snapshot.vertex_ids.size();
	if (snapshot_count >= NO_VERTEX) {
		throw NotImplementedException("GQL algorithms over a simple graph support fewer than 2^32 - 1 vertices");
	}
	const string purpose = "Projecting the graph for a GQL algorithm";
	auto result = make_shared_ptr<GqlSimpleProjection>();
	GqlMemoryReservation scratch;
	idx_t count;
	const auto mask = GqlBuildVertexMask(snapshot, vertex_label, count);
	vector<uint32_t> projected;
	if (!mask.empty()) {
		scratch.Grow(context, snapshot_count * sizeof(uint32_t), purpose);
		result->memory.Grow(context, count * sizeof(uint32_t), purpose);
		projected.assign(snapshot_count, NO_VERTEX);
		result->ordinals.reserve(count);
		for (idx_t ordinal = 0; ordinal < snapshot_count; ordinal++) {
			if (mask[ordinal]) {
				projected[ordinal] = NumericCast<uint32_t>(result->ordinals.size());
				result->ordinals.push_back(NumericCast<uint32_t>(ordinal));
			}
		}
	}
	bool filter_label;
	const auto required_label = GqlResolveCsrLabel(snapshot, edge_label, filter_label);
	auto for_each_arc = [&](idx_t vertex, auto &&function) {
		const auto ordinal = result->Ordinal(vertex);
		const auto end = NumericCast<idx_t>(snapshot.outgoing_offsets[ordinal + 1]);
		for (auto edge = NumericCast<idx_t>(snapshot.outgoing_offsets[ordinal]); edge < end; edge++) {
			if (filter_label && snapshot.outgoing_label_ids[edge] != required_label) {
				continue;
			}
			const auto neighbor = snapshot.outgoing_neighbors[edge];
			const auto target = projected.empty() ? static_cast<uint32_t>(neighbor) : projected[neighbor];
			if (target != NO_VERTEX && target != vertex) {
				function(target);
			}
		}
	};

	scratch.Grow(context, (count + 1) * sizeof(uint64_t), purpose);
	result->memory.Grow(context, (count + 1) * sizeof(uint64_t), purpose);
	auto cursors = MakeAtomicCounts(count + 1);
	GqlParallelFor(context, count, NEIGHBOR_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			uint64_t outgoing = 0;
			for_each_arc(vertex, [&](uint32_t target) {
				outgoing++;
				cursors[target].fetch_add(1, std::memory_order_relaxed);
			});
			cursors[vertex].fetch_add(outgoing, std::memory_order_relaxed);
		}
	});
	vector<uint64_t> starts(count + 1);
	uint64_t total = 0;
	for (idx_t vertex = 0; vertex < count; vertex++) {
		starts[vertex] = total;
		total += cursors[vertex].load(std::memory_order_relaxed);
		cursors[vertex].store(starts[vertex], std::memory_order_relaxed);
	}
	starts[count] = total;

	// Each entry is a neighbor and the arc's direction, so that sorting brings the duplicates together.
	scratch.Grow(context, NumericCast<idx_t>(total) * sizeof(uint64_t), purpose);
	auto entries = make_unsafe_uniq_array_uninitialized<uint64_t>(NumericCast<idx_t>(total));
	GqlParallelFor(context, count, NEIGHBOR_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			for_each_arc(vertex, [&](uint32_t target) {
				entries[cursors[vertex].fetch_add(1, std::memory_order_relaxed)] =
				    (static_cast<uint64_t>(target) << 2) | GQL_ARC_OUT;
				entries[cursors[target].fetch_add(1, std::memory_order_relaxed)] =
				    (static_cast<uint64_t>(vertex) << 2) | GQL_ARC_IN;
			});
		}
	});
	result->offsets.assign(count + 1, 0);
	GqlParallelFor(context, count, NEIGHBOR_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			auto *first = entries.get() + starts[vertex];
			auto *last = entries.get() + starts[vertex + 1];
			std::sort(first, last);
			auto *kept = first;
			for (auto *entry = first; entry != last; entry++) {
				if (kept != first && (kept[-1] >> 2) == (*entry >> 2)) {
					kept[-1] |= *entry;
				} else {
					*kept++ = *entry;
				}
			}
			result->offsets[vertex + 1] = static_cast<uint64_t>(kept - first);
		}
	});
	for (idx_t vertex = 0; vertex < count; vertex++) {
		result->offsets[vertex + 1] += result->offsets[vertex];
	}
	const auto kept = NumericCast<idx_t>(result->offsets[count]);
	result->memory.Grow(context, kept * (sizeof(uint32_t) + sizeof(uint8_t)), purpose);
	result->neighbors.resize(kept);
	result->arcs.resize(kept);
	GqlParallelFor(context, count, NEIGHBOR_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			auto position = starts[vertex];
			for (auto target = result->offsets[vertex]; target < result->offsets[vertex + 1]; target++) {
				const auto entry = entries[position++];
				result->neighbors[target] = static_cast<uint32_t>(entry >> 2);
				result->arcs[target] = static_cast<uint8_t>(entry & GQL_ARC_ANY);
			}
		}
	});
	return result;
}

//===--------------------------------------------------------------------===//
// Keeping
//===--------------------------------------------------------------------===//

struct GqlProjectionCache : ObjectCacheEntry {
	static string ObjectType() {
		return "gql_projection_cache";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	// Projections reserve their memory themselves.
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}

	struct Entry {
		weak_ptr<const GqlCsrSnapshot> snapshot;
		string vertex_label;
		string edge_label;
		shared_ptr<const GqlSimpleProjection> projection;
		uint64_t last_use;
	};
	mutex lock;
	vector<Entry> entries;
	uint64_t clock = 0;
};

static shared_ptr<GqlProjectionCache> Projections(ClientContext &context) {
	return ObjectCache::GetObjectCache(context).GetOrCreate<GqlProjectionCache>(GqlProjectionCache::ObjectType());
}

void GqlDropIdleProjections(ClientContext &context) {
	auto cache = Projections(context);
	lock_guard<mutex> guard(cache->lock);
	auto &entries = cache->entries;
	entries.erase(
	    std::remove_if(entries.begin(), entries.end(),
	                   [](const GqlProjectionCache::Entry &entry) { return entry.projection.use_count() == 1; }),
	    entries.end());
}

shared_ptr<const GqlSimpleProjection> GqlGetSimpleProjection(ClientContext &context,
                                                             const shared_ptr<const GqlCsrSnapshot> &snapshot,
                                                             const string &vertex_label, const string &edge_label) {
	const auto vertices = StringUtil::Lower(vertex_label), edges = StringUtil::Lower(edge_label);
	auto cache = Projections(context);
	{
		lock_guard<mutex> guard(cache->lock);
		auto &entries = cache->entries;
		entries.erase(std::remove_if(entries.begin(), entries.end(),
		                             [](const GqlProjectionCache::Entry &entry) { return entry.snapshot.expired(); }),
		              entries.end());
		for (auto &entry : entries) {
			if (entry.snapshot.lock() == snapshot && entry.vertex_label == vertices && entry.edge_label == edges) {
				entry.last_use = ++cache->clock;
				return entry.projection;
			}
		}
	}
	shared_ptr<const GqlSimpleProjection> projection = BuildProjection(context, *snapshot, vertices, edges);
	// Kept projections take at most a quarter of the memory limit.
	const auto budget = BufferManager::GetBufferManager(context).GetMaxMemory() / 4;
	lock_guard<mutex> guard(cache->lock);
	auto &entries = cache->entries;
	auto total = projection->memory.Bytes();
	for (const auto &entry : entries) {
		total += entry.projection->memory.Bytes();
	}
	while (total > budget && !entries.empty()) {
		auto oldest =
		    std::min_element(entries.begin(), entries.end(),
		                     [](const GqlProjectionCache::Entry &left, const GqlProjectionCache::Entry &right) {
			                     return left.last_use < right.last_use;
		                     });
		total -= oldest->projection->memory.Bytes();
		entries.erase(oldest);
	}
	if (total <= budget) {
		entries.push_back({snapshot, vertices, edges, projection, ++cache->clock});
	}
	return projection;
}

//===--------------------------------------------------------------------===//
// Triangles
//===--------------------------------------------------------------------===//

GqlTriangles GqlCountTriangles(ClientContext &context, const GqlSimpleProjection &graph) {
	// Every edge is kept at its end of lower degree only, which bounds a list by the square root of the number
	// of edges and finds each triangle once, from its vertex of lowest degree.
	const auto count = graph.VertexCount();
	const string purpose = "Counting triangles";
	static constexpr idx_t TRIANGLE_GRAIN = 64;
	GqlMemoryReservation scratch;
	scratch.Grow(context,
	             graph.neighbors.size() / 2 * (sizeof(uint32_t) + sizeof(uint8_t)) + count * 5 * sizeof(uint64_t),
	             purpose);
	const auto workers =
	    scratch.GrowPerWorker(context, GqlParallelWorkers(context, count, TRIANGLE_GRAIN), count, purpose);
	auto precedes = [&](idx_t left, idx_t right) {
		const auto left_degree = graph.Degree(left), right_degree = graph.Degree(right);
		return left_degree < right_degree || (left_degree == right_degree && left < right);
	};
	vector<uint64_t> offsets(count + 1, 0);
	GqlParallelFor(context, count, NEIGHBOR_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
				offsets[vertex + 1] += precedes(vertex, graph.neighbors[edge]);
			}
		}
	});
	for (idx_t vertex = 0; vertex < count; vertex++) {
		offsets[vertex + 1] += offsets[vertex];
	}
	vector<uint32_t> neighbors(NumericCast<idx_t>(offsets[count]));
	vector<uint8_t> arcs(neighbors.size());
	GqlParallelFor(context, count, NEIGHBOR_GRAIN, [&](idx_t, idx_t begin, idx_t end) {
		for (idx_t vertex = begin; vertex < end; vertex++) {
			auto position = offsets[vertex];
			for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
				if (precedes(vertex, graph.neighbors[edge])) {
					neighbors[position] = graph.neighbors[edge];
					// The number of directions, which is what a pair of neighbors contributes.
					arcs[position++] = graph.arcs[edge] == GQL_ARC_ANY ? 2 : 1;
				}
			}
		}
	});

	auto triangles = MakeAtomicCounts(count);
	auto neighbor_arcs = MakeAtomicCounts(count);
	vector<vector<uint8_t>> marks(workers);
	vector<uint64_t> totals(workers, 0);
	auto add = [](atomic<uint64_t> &counter, uint64_t value) {
		if (value > 0) {
			counter.fetch_add(value, std::memory_order_relaxed);
		}
	};
	GqlParallelFor(
	    context, count, TRIANGLE_GRAIN,
	    [&](idx_t worker, idx_t begin, idx_t end) {
		    auto &marked = marks[worker];
		    marked.resize(count, 0);
		    uint64_t total = 0;
		    for (idx_t first = begin; first < end; first++) {
			    const auto first_end = offsets[first + 1];
			    if (first_end - offsets[first] < 2) {
				    continue;
			    }
			    for (auto edge = offsets[first]; edge < first_end; edge++) {
				    marked[neighbors[edge]] = arcs[edge];
			    }
			    uint64_t first_triangles = 0, first_arcs = 0;
			    for (auto edge = offsets[first]; edge < first_end; edge++) {
				    const auto second = neighbors[edge];
				    const auto first_second = arcs[edge];
				    uint64_t second_triangles = 0, second_arcs = 0;
				    for (auto next = offsets[second]; next < offsets[second + 1]; next++) {
					    const auto third = neighbors[next];
					    const auto first_third = marked[third];
					    if (first_third == 0) {
						    continue;
					    }
					    second_triangles++;
					    first_arcs += arcs[next];
					    second_arcs += first_third;
					    add(triangles[third], 1);
					    add(neighbor_arcs[third], first_second);
				    }
				    first_triangles += second_triangles;
				    add(triangles[second], second_triangles);
				    add(neighbor_arcs[second], second_arcs);
			    }
			    add(triangles[first], first_triangles);
			    add(neighbor_arcs[first], first_arcs);
			    total += first_triangles;
			    for (auto edge = offsets[first]; edge < first_end; edge++) {
				    marked[neighbors[edge]] = 0;
			    }
		    }
		    totals[worker] += total;
	    },
	    workers);

	GqlTriangles result;
	result.counts.resize(count);
	result.neighbor_arcs.resize(count);
	for (idx_t vertex = 0; vertex < count; vertex++) {
		result.counts[vertex] = triangles[vertex].load(std::memory_order_relaxed);
		result.neighbor_arcs[vertex] = neighbor_arcs[vertex].load(std::memory_order_relaxed);
	}
	for (const auto total : totals) {
		result.total += total;
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Communities
//===--------------------------------------------------------------------===//

//! A weighted graph whose vertices stand for groups of the original ones. The first level borrows the
//! projection, whose edges all weigh one.
struct CommunityGraph {
	const uint64_t *offsets = nullptr;
	const uint32_t *neighbors = nullptr;
	const double *weights = nullptr;
	vector<double> degrees;
	double total_degree = 0;

	vector<uint64_t> owned_offsets;
	vector<uint32_t> owned_neighbors;
	vector<double> owned_weights;

	idx_t VertexCount() const {
		return degrees.size();
	}
	double Weight(uint64_t edge) const {
		return weights ? weights[edge] : 1.0;
	}
};

struct CommunityMove {
	vector<uint32_t> communities;
	idx_t community_count = 0;
	idx_t iterations = 0;
	bool converged = false;
};

//! Sums, for one vertex at a time, the weight of its edges into each community.
struct CommunityAffinities {
	explicit CommunityAffinities(idx_t communities) : epochs(communities, 0), values(communities, 0.0) {
	}

	void Reset() {
		candidates.clear();
		if (++epoch == 0) {
			std::fill(epochs.begin(), epochs.end(), 0);
			epoch = 1;
		}
	}
	void Touch(uint32_t community) {
		if (epochs[community] != epoch) {
			epochs[community] = epoch;
			values[community] = 0;
			candidates.push_back(community);
		}
	}

	vector<uint32_t> epochs;
	vector<double> values;
	vector<uint32_t> candidates;
	uint32_t epoch = 0;
};

class CommunityMover {
public:
	CommunityMover(ClientContext &context_p, const CommunityGraph &graph_p, const GqlCommunityOptions &options_p,
	               CommunityMove &move_p)
	    : context(context_p), graph(graph_p), options(options_p), move(move_p),
	      minimum_gain(options_p.tolerance * graph_p.total_degree), totals(graph_p.VertexCount(), 0.0) {
		for (idx_t vertex = 0; vertex < graph.VertexCount(); vertex++) {
			totals[move.communities[vertex]] += graph.degrees[vertex];
		}
	}

	void Run() {
		if (graph.VertexCount() < PARALLEL_VERTICES) {
			RunSequential();
		} else {
			RunBatches();
		}
	}

private:
	//! Below this, one vertex moves at a time, each seeing the moves before it.
	static constexpr idx_t PARALLEL_VERTICES = 32768;

	ClientContext &context;
	const CommunityGraph &graph;
	const GqlCommunityOptions &options;
	CommunityMove &move;
	const double minimum_gain;
	//! The degrees of each community's vertices.
	vector<double> totals;

	//! The best community for a vertex, given where all others are.
	uint32_t Choose(idx_t vertex, CommunityAffinities &affinities) const {
		const auto current = move.communities[vertex];
		const auto degree = graph.degrees[vertex];
		affinities.Reset();
		affinities.Touch(current);
		for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
			const auto neighbor = graph.neighbors[edge];
			if (neighbor != vertex) {
				const auto community = move.communities[neighbor];
				affinities.Touch(community);
				affinities.values[community] += graph.Weight(edge);
			}
		}
		auto score = [&](uint32_t community) {
			const auto total = totals[community] - (community == current ? degree : 0.0);
			return affinities.values[community] - options.resolution * degree * total / graph.total_degree;
		};
		auto best = current;
		const auto current_score = score(current);
		auto best_score = current_score;
		for (const auto community : affinities.candidates) {
			const auto candidate = score(community);
			if (candidate > best_score + minimum_gain ||
			    (candidate > current_score + minimum_gain && std::abs(candidate - best_score) <= minimum_gain &&
			     community < best)) {
				best = community;
				best_score = candidate;
			}
		}
		return best;
	}

	void Apply(idx_t vertex, uint32_t community) {
		totals[move.communities[vertex]] -= graph.degrees[vertex];
		totals[community] += graph.degrees[vertex];
		move.communities[vertex] = community;
	}

	void RunSequential() {
		CommunityAffinities affinities(graph.VertexCount());
		for (idx_t iteration = 0; iteration < options.max_iterations; iteration++) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			bool moved = false;
			for (idx_t vertex = 0; vertex < graph.VertexCount(); vertex++) {
				if (graph.degrees[vertex] == 0.0) {
					continue;
				}
				const auto best = Choose(vertex, affinities);
				if (best != move.communities[vertex]) {
					Apply(vertex, best);
					moved = true;
				}
			}
			move.iterations = iteration + 1;
			if (!moved) {
				move.converged = true;
				return;
			}
		}
	}

	//! Vertices choose in parallel, a batch at a time. Those that would move then choose again one after the other,
	//! which makes every move a gain, as when all of this is sequential. Batches do not depend on the number of
	//! threads, so neither does the result. A vertex that stays only chooses again once a neighbor has moved.
	void RunBatches() {
		const auto count = graph.VertexCount();
		static constexpr idx_t BATCH = 2048;
		static constexpr idx_t GRAIN = 64;
		vector<unique_ptr<CommunityAffinities>> affinities(
		    MinValue(options.max_workers, GqlParallelWorkers(context, BATCH, GRAIN)));
		affinities[0] = make_uniq<CommunityAffinities>(count);
		vector<uint32_t> choices(BATCH);
		vector<atomic<uint8_t>> active(count);
		for (idx_t vertex = 0; vertex < count; vertex++) {
			active[vertex].store(graph.degrees[vertex] > 0.0, std::memory_order_relaxed);
		}
		vector<uint32_t> pending;
		vector<uint32_t> movers;
		for (idx_t iteration = 0; iteration < options.max_iterations; iteration++) {
			bool moved = false;
			for (idx_t next = 0; next < count;) {
				pending.clear();
				for (; next < count && pending.size() < BATCH; next++) {
					if (active[next].load(std::memory_order_relaxed)) {
						active[next].store(false, std::memory_order_relaxed);
						pending.push_back(NumericCast<uint32_t>(next));
					}
				}
				GqlParallelFor(
				    context, pending.size(), GRAIN,
				    [&](idx_t worker, idx_t begin, idx_t end) {
					    if (!affinities[worker]) {
						    affinities[worker] = make_uniq<CommunityAffinities>(count);
					    }
					    for (idx_t index = begin; index < end; index++) {
						    choices[index] = Choose(pending[index], *affinities[worker]);
					    }
				    },
				    affinities.size());
				movers.clear();
				for (idx_t index = 0; index < pending.size(); index++) {
					const auto vertex = pending[index];
					if (choices[index] == move.communities[vertex]) {
						continue;
					}
					const auto best = Choose(vertex, *affinities[0]);
					if (best != move.communities[vertex]) {
						Apply(vertex, best);
						movers.push_back(vertex);
					}
				}
				moved = moved || !movers.empty();
				GqlParallelFor(context, movers.size(), GRAIN, [&](idx_t, idx_t begin, idx_t end) {
					for (idx_t index = begin; index < end; index++) {
						const auto vertex = movers[index];
						const auto community = move.communities[vertex];
						for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
							const auto neighbor = graph.neighbors[edge];
							if (move.communities[neighbor] != community) {
								active[neighbor].store(true, std::memory_order_relaxed);
							}
						}
					}
				});
			}
			move.iterations = iteration + 1;
			if (!moved) {
				move.converged = true;
				return;
			}
		}
	}
};

//! Renumbers communities from zero in the order of their first vertex.
static idx_t CompactCommunities(vector<uint32_t> &communities, idx_t bound) {
	vector<uint32_t> numbers(bound, NO_VERTEX);
	uint32_t count = 0;
	for (auto &community : communities) {
		auto &number = numbers[community];
		if (number == NO_VERTEX) {
			number = count++;
		}
		community = number;
	}
	return count;
}

static CommunityMove MoveToCommunities(ClientContext &context, const CommunityGraph &graph,
                                       const GqlCommunityOptions &options, vector<uint32_t> initial) {
	CommunityMove result;
	result.communities = std::move(initial);
	if (graph.VertexCount() == 0 || graph.total_degree == 0.0) {
		result.iterations = graph.VertexCount() == 0 ? 0 : 1;
		result.converged = true;
	} else {
		CommunityMover(context, graph, options, result).Run();
	}
	result.community_count = CompactCommunities(result.communities, graph.VertexCount());
	return result;
}

//! The vertices of each community, in order.
struct CommunityMembers {
	CommunityMembers(const vector<uint32_t> &communities, idx_t count)
	    : offsets(count + 1, 0), vertices(communities.size()) {
		for (const auto community : communities) {
			offsets[community + 1]++;
		}
		for (idx_t community = 0; community < count; community++) {
			offsets[community + 1] += offsets[community];
		}
		auto cursors = offsets;
		for (idx_t vertex = 0; vertex < communities.size(); vertex++) {
			vertices[cursors[communities[vertex]]++] = NumericCast<uint32_t>(vertex);
		}
	}
	vector<idx_t> offsets;
	vector<uint32_t> vertices;
};

//! Splits each community into parts that are well connected within it, by merging its vertices one at a time.
//! A part only grows along edges, so it is connected. Communities do not affect each other.
static vector<uint32_t> RefineCommunities(ClientContext &context, const CommunityGraph &graph,
                                          const CommunityMove &move, const GqlCommunityOptions &options) {
	const auto resolution = options.resolution;
	const auto count = graph.VertexCount();
	const CommunityMembers members(move.communities, move.community_count);
	static constexpr idx_t GRAIN = 16;
	vector<unique_ptr<CommunityAffinities>> affinities(
	    MinValue(options.max_workers, GqlParallelWorkers(context, move.community_count, GRAIN)));
	// A part is named after its first vertex. The totals below are indexed by that name.
	vector<uint32_t> parts(count);
	vector<double> part_degrees(graph.degrees);
	vector<double> part_edges(count, 0.0);
	vector<uint8_t> merged(count, false);
	for (idx_t vertex = 0; vertex < count; vertex++) {
		parts[vertex] = NumericCast<uint32_t>(vertex);
	}
	GqlParallelFor(
	    context, move.community_count, GRAIN,
	    [&](idx_t worker, idx_t begin, idx_t end) {
		    if (!affinities[worker]) {
			    affinities[worker] = make_uniq<CommunityAffinities>(count);
		    }
		    auto &affinity = *affinities[worker];
		    for (idx_t community = begin; community < end; community++) {
			    const auto first = members.offsets[community], last = members.offsets[community + 1];
			    if (last - first < 2) {
				    continue;
			    }
			    double community_degree = 0;
			    for (idx_t index = first; index < last; index++) {
				    const auto vertex = members.vertices[index];
				    community_degree += graph.degrees[vertex];
				    for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
					    const auto neighbor = graph.neighbors[edge];
					    if (neighbor != vertex && move.communities[neighbor] == community) {
						    part_edges[vertex] += graph.Weight(edge);
					    }
				    }
			    }
			    auto well_connected = [&](uint32_t part) {
				    return part_edges[part] >= resolution * part_degrees[part] *
				                                   (community_degree - part_degrees[part]) / graph.total_degree;
			    };
			    for (idx_t index = first; index < last; index++) {
				    const auto vertex = members.vertices[index];
				    if (merged[vertex] || !well_connected(vertex)) {
					    continue;
				    }
				    affinity.Reset();
				    for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
					    const auto neighbor = graph.neighbors[edge];
					    if (neighbor != vertex && move.communities[neighbor] == community) {
						    affinity.Touch(parts[neighbor]);
						    affinity.values[parts[neighbor]] += graph.Weight(edge);
					    }
				    }
				    auto best = vertex;
				    double best_gain = 0;
				    for (const auto part : affinity.candidates) {
					    const auto gain = affinity.values[part] -
					                      resolution * graph.degrees[vertex] * part_degrees[part] / graph.total_degree;
					    if ((gain > best_gain || (gain == best_gain && gain > 0 && part < best)) &&
					        well_connected(part)) {
						    best = part;
						    best_gain = gain;
					    }
				    }
				    if (best == vertex) {
					    continue;
				    }
				    parts[vertex] = best;
				    merged[vertex] = merged[best] = true;
				    part_degrees[best] += graph.degrees[vertex];
				    part_edges[best] += part_edges[vertex] - 2 * affinity.values[best];
			    }
		    }
	    },
	    affinities.size());
	return parts;
}

//! The graph whose vertices are the communities of another. Edges within a community become a self-loop.
static unique_ptr<CommunityGraph> MergeCommunities(ClientContext &context, const CommunityGraph &graph,
                                                   const vector<uint32_t> &communities, idx_t community_count,
                                                   idx_t max_workers) {
	const CommunityMembers members(communities, community_count);
	static constexpr idx_t GRAIN = 64;
	struct Chunk {
		vector<uint32_t> neighbors;
		vector<double> weights;
	};
	vector<Chunk> chunks((community_count + GRAIN - 1) / GRAIN);
	vector<unique_ptr<CommunityAffinities>> affinities(
	    MinValue(max_workers, GqlParallelWorkers(context, community_count, GRAIN)));
	auto result = make_uniq<CommunityGraph>();
	result->degrees.assign(community_count, 0.0);
	result->owned_offsets.assign(community_count + 1, 0);
	GqlParallelFor(
	    context, community_count, GRAIN,
	    [&](idx_t worker, idx_t begin, idx_t end) {
		    if (!affinities[worker]) {
			    affinities[worker] = make_uniq<CommunityAffinities>(community_count);
		    }
		    auto &affinity = *affinities[worker];
		    auto &chunk = chunks[begin / GRAIN];
		    for (idx_t community = begin; community < end; community++) {
			    affinity.Reset();
			    for (idx_t index = members.offsets[community]; index < members.offsets[community + 1]; index++) {
				    const auto vertex = members.vertices[index];
				    for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
					    const auto target = communities[graph.neighbors[edge]];
					    affinity.Touch(target);
					    affinity.values[target] += graph.Weight(edge);
				    }
			    }
			    std::sort(affinity.candidates.begin(), affinity.candidates.end());
			    for (const auto target : affinity.candidates) {
				    chunk.neighbors.push_back(target);
				    chunk.weights.push_back(affinity.values[target]);
				    result->degrees[community] += affinity.values[target];
			    }
			    result->owned_offsets[community + 1] = affinity.candidates.size();
		    }
	    },
	    affinities.size());
	for (idx_t community = 0; community < community_count; community++) {
		result->owned_offsets[community + 1] += result->owned_offsets[community];
	}
	result->owned_neighbors.reserve(NumericCast<idx_t>(result->owned_offsets.back()));
	result->owned_weights.reserve(NumericCast<idx_t>(result->owned_offsets.back()));
	for (auto &chunk : chunks) {
		result->owned_neighbors.insert(result->owned_neighbors.end(), chunk.neighbors.begin(), chunk.neighbors.end());
		result->owned_weights.insert(result->owned_weights.end(), chunk.weights.begin(), chunk.weights.end());
		chunk = Chunk();
	}
	result->offsets = result->owned_offsets.data();
	result->neighbors = result->owned_neighbors.data();
	result->weights = result->owned_weights.data();
	result->total_degree = graph.total_degree;
	return result;
}

static double Modularity(ClientContext &context, const CommunityGraph &graph, const vector<uint32_t> &communities,
                         idx_t community_count, double resolution) {
	if (graph.total_degree == 0.0) {
		return 0.0;
	}
	vector<double> degrees(community_count, 0.0);
	for (idx_t vertex = 0; vertex < graph.VertexCount(); vertex++) {
		degrees[communities[vertex]] += graph.degrees[vertex];
	}
	// The original edges all weigh one, so this sum is exact in any order.
	vector<uint64_t> internal(GqlParallelWorkers(context, graph.VertexCount(), NEIGHBOR_GRAIN), 0);
	GqlParallelFor(context, graph.VertexCount(), NEIGHBOR_GRAIN, [&](idx_t worker, idx_t begin, idx_t end) {
		uint64_t edges = 0;
		for (idx_t vertex = begin; vertex < end; vertex++) {
			for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
				edges += communities[graph.neighbors[edge]] == communities[vertex];
			}
		}
		internal[worker] += edges;
	});
	double internal_weight = 0;
	for (const auto edges : internal) {
		internal_weight += static_cast<double>(edges);
	}
	double penalty = 0;
	for (const auto degree : degrees) {
		const auto fraction = degree / graph.total_degree;
		penalty += fraction * fraction;
	}
	return internal_weight / graph.total_degree - resolution * penalty;
}

//! Makes every connected part of a community a community of its own.
static idx_t SplitDisconnected(const CommunityGraph &graph, vector<uint32_t> &communities) {
	const auto count = graph.VertexCount();
	vector<uint32_t> result(count, NO_VERTEX);
	vector<uint32_t> stack;
	uint32_t found = 0;
	for (idx_t start = 0; start < count; start++) {
		if (result[start] != NO_VERTEX) {
			continue;
		}
		result[start] = found;
		stack.push_back(NumericCast<uint32_t>(start));
		while (!stack.empty()) {
			const auto vertex = stack.back();
			stack.pop_back();
			for (auto edge = graph.offsets[vertex]; edge < graph.offsets[vertex + 1]; edge++) {
				const auto neighbor = graph.neighbors[edge];
				if (result[neighbor] == NO_VERTEX && communities[neighbor] == communities[vertex]) {
					result[neighbor] = found;
					stack.push_back(neighbor);
				}
			}
		}
		found++;
	}
	communities = std::move(result);
	return found;
}

static vector<uint32_t> Singletons(idx_t count) {
	vector<uint32_t> result(count);
	for (idx_t vertex = 0; vertex < count; vertex++) {
		result[vertex] = NumericCast<uint32_t>(vertex);
	}
	return result;
}

GqlCommunities GqlFindCommunities(ClientContext &context, const GqlSimpleProjection &projection,
                                  const GqlCommunityOptions &requested) {
	auto options = requested;
	GqlCommunities result;
	result.converged = true;
	const auto count = projection.VertexCount();
	if (count == 0) {
		return result;
	}
	static constexpr const char *PURPOSE = "Finding communities";
	GqlMemoryReservation scratch;
	// Per vertex: the state of the moves, and each worker's sums. The merged graphs are smaller than the first.
	scratch.Grow(context, count * 64 + projection.neighbors.size() * 12, PURPOSE);
	options.max_workers = scratch.GrowPerWorker(context, GqlParallelWorkers(context, count, 1), count * 12, PURPOSE);
	CommunityGraph original;
	original.offsets = projection.offsets.data();
	original.neighbors = projection.neighbors.data();
	original.degrees.resize(count);
	for (idx_t vertex = 0; vertex < count; vertex++) {
		original.degrees[vertex] = static_cast<double>(projection.Degree(vertex));
	}
	original.total_degree = static_cast<double>(projection.neighbors.size());

	// The vertex of the current graph that each original vertex became part of.
	auto positions = Singletons(count);
	auto initial = Singletons(count);
	const CommunityGraph *graph = &original;
	unique_ptr<CommunityGraph> merged;
	for (idx_t level = 0; level < options.max_levels; level++) {
		auto move = MoveToCommunities(context, *graph, options, std::move(initial));
		result.levels++;
		result.iterations += move.iterations;
		result.converged = result.converged && move.converged;
		result.community_count = move.community_count;
		result.communities.resize(count);
		for (idx_t vertex = 0; vertex < count; vertex++) {
			result.communities[vertex] = move.communities[positions[vertex]];
		}
		if (move.community_count == graph->VertexCount()) {
			break;
		}
		if (level + 1 == options.max_levels) {
			result.converged = false;
			break;
		}
		auto groups = move.communities;
		auto group_count = move.community_count;
		if (options.refine) {
			groups = RefineCommunities(context, *graph, move, options);
			group_count = CompactCommunities(groups, graph->VertexCount());
			if (group_count == graph->VertexCount()) {
				break;
			}
		}
		// The parts of a community start the next level together in it, named after one of them.
		vector<uint32_t> names(move.community_count, NO_VERTEX);
		initial.assign(group_count, 0);
		for (idx_t vertex = 0; vertex < groups.size(); vertex++) {
			auto &name = names[move.communities[vertex]];
			name = MinValue(name, groups[vertex]);
			initial[groups[vertex]] = move.communities[vertex];
		}
		for (auto &community : initial) {
			community = names[community];
		}
		for (auto &position : positions) {
			position = groups[position];
		}
		merged = MergeCommunities(context, *graph, groups, group_count, options.max_workers);
		graph = merged.get();
	}
	if (options.refine) {
		result.community_count = SplitDisconnected(original, result.communities);
	}
	result.modularity = Modularity(context, original, result.communities, result.community_count, options.resolution);
	return result;
}

} // namespace duckdb
