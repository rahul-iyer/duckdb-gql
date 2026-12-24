#pragma once

#include "gql_catalog.hpp"
#include "gql_csr.hpp"

namespace duckdb {

//! What one path search will walk.
struct GqlTopologyRequest {
	string edge_label;
	bool outgoing = true;
	//! Whether the search tells edges apart, rather than only following them.
	bool edge_ids = false;
	uint64_t start_id = 0;
	//! A search for the nearest path to this vertex ends once an edge reaches it.
	bool has_target = false;
	uint64_t target_id = 0;
	bool unbounded = false;
	uint64_t maximum_depth = 1;
};

//! Notes the binding a MATCH was planned with, so its operators read the same source snapshot.
void GqlSetTopologySource(ClientContext &context, const string &graph_name, const GqlTableGraphBinding &graph);
//! The noted binding of this query, or the graph's current one. Null unless its IDs derive from keys.
shared_ptr<const GqlTableGraphBinding> GqlGetTopologySource(ClientContext &context, const string &graph_name);

//! Every binding noted for this query. Their IDs all derive from keys.
vector<shared_ptr<const GqlTableGraphBinding>> GqlGetTopologySources(ClientContext &context);

//! Topology for one path search over a DuckLake graph without a prepared CSR: one edge type in one
//! direction, and only the edges near the start when that is cheap. Otherwise the whole edge type,
//! which is kept for later queries.
//! neighborhoods counts the searches this operator loaded separately so far.
shared_ptr<const GqlCsrSnapshot> GqlLoadTopology(ClientContext &context, const GqlTableGraphBinding &graph,
                                                 const GqlTopologyRequest &request, idx_t &neighborhoods);

//! The type of a vertex property over all vertex tables of a graph with keyed IDs.
LogicalType GqlVertexPropertyType(ClientContext &context, const GqlTableGraphBinding &graph, const string &column);
//! That property of the given vertices. Vertices that do not exist are left out.
unordered_map<uint64_t, Value> GqlLoadVertexProperty(ClientContext &context, const GqlTableGraphBinding &graph,
                                                     const string &column, const LogicalType &type,
                                                     const vector<uint64_t> &ids);

//! Lets the buffer manager evict kept topologies that no query is reading.
void GqlReleaseIdleTopologies(ClientContext &context);

TableFunction GqlTopologyStatsFunction();

} // namespace duckdb
