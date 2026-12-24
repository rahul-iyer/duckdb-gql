#pragma once

#include "gql_csr.hpp"
#include "gql_memory.hpp"

namespace duckdb {

//! The directions of the edges between a vertex and its neighbor.
enum GqlArc : uint8_t { GQL_ARC_OUT = 1, GQL_ARC_IN = 2, GQL_ARC_ANY = 3 };

//! Some of a graph's vertices and edges as a simple graph: no self-loops, and one entry for all edges between
//! two vertices, listed at both, in order. Vertices are renumbered from zero in the order of the CSR.
struct GqlSimpleProjection {
	vector<uint64_t> offsets;
	vector<uint32_t> neighbors;
	//! For each neighbor, the GqlArc directions in which edges run.
	vector<uint8_t> arcs;
	//! The CSR ordinal of each vertex. Empty when every vertex takes part.
	vector<uint32_t> ordinals;
	GqlMemoryReservation memory;

	idx_t VertexCount() const {
		return offsets.size() - 1;
	}
	idx_t Degree(idx_t vertex) const {
		return NumericCast<idx_t>(offsets[vertex + 1] - offsets[vertex]);
	}
	idx_t Ordinal(idx_t vertex) const {
		return ordinals.empty() ? vertex : ordinals[vertex];
	}
};

//! What building a projection reads of a CSR.
GqlCsrCapabilities GqlProjectionCapabilities(const string &vertex_label, const string &edge_label);
//! The projection to vertices and edges with these labels, where an empty label admits all. It is kept with the
//! snapshot for the next algorithm that asks for it, until memory runs short.
shared_ptr<const GqlSimpleProjection> GqlGetSimpleProjection(ClientContext &context,
                                                             const shared_ptr<const GqlCsrSnapshot> &snapshot,
                                                             const string &vertex_label, const string &edge_label);
//! Drops the kept projections that no query is reading.
void GqlDropIdleProjections(ClientContext &context);

struct GqlTriangles {
	//! Triangles at each vertex.
	vector<uint64_t> counts;
	//! Directed edges between neighbors of each vertex.
	vector<uint64_t> neighbor_arcs;
	uint64_t total = 0;
};

GqlTriangles GqlCountTriangles(ClientContext &context, const GqlSimpleProjection &graph);

struct GqlCommunityOptions {
	double resolution = 1.0;
	idx_t max_iterations = 32;
	idx_t max_levels = 32;
	double tolerance = 1e-12;
	//! Leiden rather than Louvain: communities are refined before they are merged, and end up connected.
	bool refine = false;
	//! At most this many threads, for when there is not the memory for more.
	idx_t max_workers = NumericLimits<idx_t>::Maximum();
};

struct GqlCommunities {
	//! The community of each vertex, numbered from zero.
	vector<uint32_t> communities;
	idx_t community_count = 0;
	double modularity = 0;
	idx_t levels = 0;
	idx_t iterations = 0;
	bool converged = false;
};

//! Communities of greatest modularity. The result does not depend on the number of threads.
GqlCommunities GqlFindCommunities(ClientContext &context, const GqlSimpleProjection &graph,
                                  const GqlCommunityOptions &options);

//! The vertices with a label, one byte each, or nothing when the label is empty and all qualify.
vector<uint8_t> GqlBuildVertexMask(const GqlCsrSnapshot &snapshot, const string &vertex_label, idx_t &projected_count);
//! The ID of a label in a CSR, and whether there is a label to filter by.
uint32_t GqlResolveCsrLabel(const GqlCsrSnapshot &snapshot, const string &label_name, bool &filter_label);

} // namespace duckdb
