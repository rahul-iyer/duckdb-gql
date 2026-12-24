#include "gql_topology.hpp"
#include "gql_memory.hpp"

#include "gql_sql_utils.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <algorithm>

namespace duckdb {

// A path search reads a tiny part of most graphs. These bounds decide when following it edge by edge
// stops being cheaper than reading its edge type once, which later searches then reuse.
//! Vertices expanded by one query. More would spread over most of an edge table anyway.
static constexpr idx_t MAX_FRONTIER = 1024;
//! Edge types of at most this many rows are read whole: that costs about as much as one expansion.
static constexpr idx_t SMALL_EDGE_TYPE = 262144;
//! Searches one operator loads separately before it has clearly been given many starts.
static constexpr idx_t MAX_NEIGHBORHOODS = 4;

struct GqlTopologySources : ClientContextState {
	mutex lock;
	unordered_map<string, shared_ptr<const GqlTableGraphBinding>> graphs;

	void QueryEnd(ClientContext &context) override {
		{
			lock_guard<mutex> guard(lock);
			graphs.clear();
		}
		GqlReleaseIdleTopologies(context);
	}
};

void GqlSetTopologySource(ClientContext &context, const string &graph_name, const GqlTableGraphBinding &graph) {
	auto sources = context.registered_state->GetOrCreate<GqlTopologySources>("gql_topology_sources");
	lock_guard<mutex> guard(sources->lock);
	sources->graphs[graph_name] = make_shared_ptr<GqlTableGraphBinding>(graph);
}

shared_ptr<const GqlTableGraphBinding> GqlGetTopologySource(ClientContext &context, const string &graph_name) {
	auto sources = context.registered_state->GetOrCreate<GqlTopologySources>("gql_topology_sources");
	{
		lock_guard<mutex> guard(sources->lock);
		auto entry = sources->graphs.find(graph_name);
		if (entry != sources->graphs.end()) {
			return entry->second;
		}
	}
	auto graph = make_shared_ptr<GqlTableGraphBinding>();
	if (!context.transaction.IsAutoCommit() || !GqlTryLoadTableGraph(context, graph_name, *graph) ||
	    !graph->keyed_ids) {
		return nullptr;
	}
	return graph;
}

vector<shared_ptr<const GqlTableGraphBinding>> GqlGetTopologySources(ClientContext &context) {
	vector<shared_ptr<const GqlTableGraphBinding>> result;
	auto sources = context.registered_state->GetOrCreate<GqlTopologySources>("gql_topology_sources");
	lock_guard<mutex> guard(sources->lock);
	for (auto &entry : sources->graphs) {
		result.push_back(entry.second);
	}
	return result;
}

struct TopologyEntry {
	uint64_t graph_id;
	uint64_t graph_version;
	uint64_t catalog_id;
	uint64_t source_snapshot_id;
	string edge_label;
	bool outgoing;
	bool edge_ids;
	uint64_t last_use;
	shared_ptr<GqlCsrSnapshot> topology;
};

struct TopologyCache : ObjectCacheEntry {
	static string ObjectType() {
		return "gql_topology_cache";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	mutex lock;
	//! Held while reading a whole edge type, so that concurrent searches share one read.
	mutex load_lock;
	vector<TopologyEntry> entries;
	uint64_t clock = 0;
	uint64_t neighborhood_loads = 0;
	uint64_t edge_type_loads = 0;
};

static shared_ptr<TopologyCache> Topologies(ClientContext &context) {
	return ObjectCache::GetObjectCache(context).GetOrCreate<TopologyCache>("gql_topology_cache");
}

void GqlReleaseIdleTopologies(ClientContext &context) {
	auto cache = Topologies(context);
	lock_guard<mutex> guard(cache->lock);
	for (const auto &entry : cache->entries) {
		if (entry.topology.use_count() == 1) {
			entry.topology->ReleasePages();
		}
	}
}

static shared_ptr<const GqlCsrSnapshot> FindTopology(TopologyCache &cache, const GqlTableGraphBinding &graph,
                                                     const GqlTopologyRequest &request) {
	lock_guard<mutex> guard(cache.lock);
	for (auto &entry : cache.entries) {
		if (entry.graph_id == graph.graph_id && entry.graph_version == graph.graph_version &&
		    entry.catalog_id == graph.source_catalog_id && entry.source_snapshot_id == graph.source_snapshot_id &&
		    entry.outgoing == request.outgoing && (entry.edge_ids || !request.edge_ids) &&
		    StringUtil::CIEquals(entry.edge_label, request.edge_label)) {
			entry.last_use = ++cache.clock;
			return entry.topology;
		}
	}
	return nullptr;
}

static void KeepTopology(ClientContext &context, TopologyCache &cache, const GqlTableGraphBinding &graph,
                         const GqlTopologyRequest &request, shared_ptr<GqlCsrSnapshot> topology) {
	const auto budget = BufferManager::GetBufferManager(context).GetMaxMemory() / 2;
	lock_guard<mutex> guard(cache.lock);
	cache.edge_type_loads++;
	auto &entries = cache.entries;
	// An older snapshot of the source is only read by queries that already hold its topology.
	entries.erase(std::remove_if(entries.begin(), entries.end(),
	                             [&](const TopologyEntry &entry) {
		                             return entry.graph_id == graph.graph_id &&
		                                    entry.catalog_id == graph.source_catalog_id &&
		                                    (entry.graph_version != graph.graph_version ||
		                                     entry.source_snapshot_id < graph.source_snapshot_id ||
		                                     (entry.source_snapshot_id == graph.source_snapshot_id &&
		                                      entry.outgoing == request.outgoing &&
		                                      StringUtil::CIEquals(entry.edge_label, request.edge_label)));
	                             }),
	              entries.end());
	idx_t bytes = topology->memory_bytes;
	if (bytes > budget) {
		return;
	}
	for (const auto &entry : entries) {
		bytes += entry.topology->memory_bytes;
	}
	while (bytes > budget && !entries.empty()) {
		auto oldest =
		    std::min_element(entries.begin(), entries.end(),
		                     [](const TopologyEntry &a, const TopologyEntry &b) { return a.last_use < b.last_use; });
		bytes -= oldest->topology->memory_bytes;
		entries.erase(oldest);
	}
	entries.push_back({graph.graph_id, graph.graph_version, graph.source_catalog_id, graph.source_snapshot_id,
	                   request.edge_label, request.outgoing, request.edge_ids, ++cache.clock, std::move(topology)});
}

static const GqlReferencedSource &VertexSource(const GqlTableGraphBinding &graph, uint64_t table_id) {
	for (const auto &source : graph.vertex.referenced_sources) {
		if (source.element_table_id == table_id) {
			return source;
		}
	}
	throw InternalException("Referenced edge endpoint names an unknown vertex mapping");
}

static unique_ptr<DataChunk> FetchRows(QueryResultStream<> &stream) {
	auto chunk = stream.Fetch();
	if (stream.HasError()) {
		throw InvalidInputException("DuckGQL topology query failed: %s", stream.GetError());
	}
	return chunk;
}

// Calls function(row values...) for each row of a query of UBIGINT columns.
template <class FUNCTION>
static void ForEachRow(ClientContext &context, Connection &connection, const string &sql, FUNCTION &&function) {
	QueryResultStream<> rows(connection.Submit(sql));
	while (auto chunk = FetchRows(rows)) {
		context.InterruptCheck();
		vector<UnifiedVectorFormat> formats(chunk->ColumnCount());
		vector<const uint64_t *> data(chunk->ColumnCount());
		for (idx_t column = 0; column < chunk->ColumnCount(); column++) {
			chunk->data[column].ToUnifiedFormat(chunk->size(), formats[column]);
			data[column] = UnifiedVectorFormat::GetData<uint64_t>(formats[column]);
		}
		uint64_t values[3] = {0, 0, 0};
		for (idx_t row = 0; row < chunk->size(); row++) {
			for (idx_t column = 0; column < chunk->ColumnCount(); column++) {
				const auto index = formats[column].sel->get_index(row);
				if (!formats[column].validity.RowIsValid(index)) {
					throw InvalidInputException("Referenced graph keys must be unique and non-NULL");
				}
				values[column] = data[column][index];
			}
			function(values);
		}
	}
}

struct TopologyBuilder {
	TopologyBuilder(ClientContext &context_p, const GqlTableGraphBinding &graph_p, const GqlTopologyRequest &request_p)
	    : context(context_p), graph(graph_p), request(request_p) {
		for (const auto &source : graph.edge.referenced_sources) {
			if (source.labels.size() == 1 && StringUtil::CIEquals(source.labels[0], request.edge_label)) {
				edge_sources.push_back(&source);
			}
		}
	}

	string EdgeIdColumn() const {
		return request.edge_ids ? "gql_edge.__gql_edge_id" : "0::UBIGINT";
	}
	const char *FromColumn() const {
		return request.outgoing ? "__gql_source_id" : "__gql_target_id";
	}
	const char *ToColumn() const {
		return request.outgoing ? "__gql_target_id" : "__gql_source_id";
	}

	idx_t EdgeRows() const {
		idx_t rows = 0;
		for (const auto *source : edge_sources) {
			if (!source->row_count.IsValid()) {
				return DConstants::INVALID_INDEX;
			}
			rows += source->row_count.GetIndex();
		}
		return rows;
	}

	shared_ptr<GqlCsrSnapshot> Create(vector<uint64_t> ids) const {
		auto result = make_shared_ptr<GqlCsrSnapshot>();
		result->on_demand = true;
		result->capabilities = (request.outgoing ? GQL_CSR_OUTGOING : GQL_CSR_INCOMING) | GQL_CSR_EDGE_LABELS |
		                       (request.edge_ids ? GQL_CSR_EDGE_IDS : 0);
		result->graph_id = graph.graph_id;
		result->graph_version = graph.graph_version;
		result->has_source_snapshot = true;
		result->source_snapshot_id = graph.source_snapshot_id;
		result->source_catalog = graph.source_catalog;
		result->label_ids.emplace(StringUtil::Lower(request.edge_label), 1);
		result->vertex_ids.reserve(ids.size());
		for (const auto id : ids) {
			result->vertex_ids.push_back(id);
		}
		return result;
	}

	//! Counts rows about to be appended to vectors, a batch at a time.
	void ReserveRow(GqlMemoryReservation &memory, idx_t row, idx_t bytes) const {
		static constexpr idx_t ROWS = 131072;
		if (row % ROWS == 0) {
			memory.Grow(context, ROWS * bytes, "Reading the edges of a path search");
		}
	}

	//! Lays out edges given as ordinals. The arguments are freed as soon as they are placed.
	void Fill(GqlCsrSnapshot &result, vector<uint32_t> &from, vector<uint32_t> &to, vector<uint64_t> &ids) const {
		auto &buffers = BufferManager::GetBufferManager(context);
		auto &offsets = request.outgoing ? result.outgoing_offsets : result.incoming_offsets;
		auto &neighbors = request.outgoing ? result.outgoing_neighbors : result.incoming_neighbors;
		auto &edge_ids = request.outgoing ? result.outgoing_edge_ids : result.incoming_edge_ids;
		auto &labels = request.outgoing ? result.outgoing_label_ids : result.incoming_label_ids;
		const auto count = from.size();
		result.edge_count = count;
		GqlMemoryReservation memory;
		memory.Grow(context, (result.vertex_ids.size() + 1) * 2 * sizeof(uint64_t),
		            "Reading the edges of a path search");
		vector<uint64_t> cursor(result.vertex_ids.size() + 1, 0);
		for (const auto vertex : from) {
			cursor[vertex + 1]++;
		}
		for (idx_t vertex = 1; vertex < cursor.size(); vertex++) {
			cursor[vertex] += cursor[vertex - 1];
		}
		offsets.reserve(cursor.size());
		for (const auto offset : cursor) {
			offsets.push_back(offset);
		}
		uint64_t largest = 0;
		for (const auto id : ids) {
			largest = MaxValue<uint64_t>(largest, id);
		}
		neighbors.Resize(count, true, &buffers);
		if (request.edge_ids) {
			edge_ids.Resize(count, largest <= NumericLimits<uint32_t>::Maximum(), &buffers);
		}
		labels.Reset(count, true, 1);
		for (idx_t edge = 0; edge < count; edge++) {
			const auto position = cursor[from[edge]]++;
			neighbors.Set(position, to[edge]);
			if (request.edge_ids) {
				edge_ids.Set(position, ids[edge]);
			}
		}
		vector<uint32_t>().swap(from);
		vector<uint32_t>().swap(to);
		vector<uint64_t>().swap(ids);
		result.Freeze(buffers);
		result.topology_bytes = offsets.AllocatedBytes() + neighbors.AllocatedBytes();
		result.identity_bytes = result.vertex_ids.AllocatedBytes() + edge_ids.AllocatedBytes();
		result.memory_bytes = result.topology_bytes + result.identity_bytes + sizeof(GqlCsrSnapshot);
	}

	//! The edges a search from the start can walk, read one step at a time. Null once a step has too
	//! many vertices to look up.
	shared_ptr<GqlCsrSnapshot> LoadNeighborhood() {
		Connection connection(*context.db);
		connection.BeginTransaction();
		unordered_set<uint64_t> seen {request.start_id};
		vector<uint64_t> frontier {request.start_id};
		vector<uint64_t> from, to, ids;
		bool reached_target = false;
		for (uint64_t depth = 0;
		     !frontier.empty() && !reached_target && (request.unbounded || depth < request.maximum_depth); depth++) {
			if (frontier.size() > MAX_FRONTIER) {
				return nullptr;
			}
			vector<uint64_t> next;
			for (const auto *source : edge_sources) {
				const auto &vertices =
				    VertexSource(graph, request.outgoing ? source->source_table_id : source->target_table_id);
				vector<string> keys;
				for (const auto id : frontier) {
					if (id >= vertices.id_base && id - vertices.id_base <= graph.vertex_key_limit) {
						keys.push_back(to_string(id - vertices.id_base));
					}
				}
				if (keys.empty()) {
					continue;
				}
				// Constants rather than a join, so that DuckLake also skips files by their bounds.
				const auto list = StringUtil::Join(keys, ", ");
				auto sql = string("SELECT gql_edge.") + FromColumn() + ", gql_edge." + ToColumn() + ", " +
				           EdgeIdColumn() + " FROM (" + source->scan_sql + ") AS gql_edge WHERE gql_edge." +
				           (request.outgoing ? GQL_RAW_SOURCE_KEY : GQL_RAW_TARGET_KEY) + " IN (" + list +
				           ") AND gql_edge." + (request.outgoing ? GQL_RAW_TARGET_KEY : GQL_RAW_SOURCE_KEY) +
				           " IS NOT NULL";
				if (depth > 0) {
					// The start exists, since MATCH read it. A vertex only named by an edge may not,
					// and then no path runs through it.
					sql += string(" AND gql_edge.") + (request.outgoing ? GQL_RAW_SOURCE_KEY : GQL_RAW_TARGET_KEY) +
					       " IN (SELECT gql_vertex." + GQL_RAW_KEY + " FROM (" + vertices.scan_sql +
					       ") AS gql_vertex WHERE gql_vertex." + GQL_RAW_KEY + " IN (" + list + "))";
				}
				ForEachRow(context, connection, sql, [&](const uint64_t *row) {
					from.push_back(row[0]);
					to.push_back(row[1]);
					if (request.edge_ids) {
						ids.push_back(row[2]);
					}
					reached_target |= request.has_target && row[1] == request.target_id;
					if (seen.insert(row[1]).second) {
						next.push_back(row[1]);
					}
				});
			}
			frontier = std::move(next);
		}
		connection.Commit();
		vector<uint64_t> vertices(seen.begin(), seen.end());
		std::sort(vertices.begin(), vertices.end());
		unordered_map<uint64_t, uint32_t> ordinals;
		ordinals.reserve(vertices.size());
		for (idx_t ordinal = 0; ordinal < vertices.size(); ordinal++) {
			ordinals.emplace(vertices[ordinal], NumericCast<uint32_t>(ordinal));
		}
		vector<uint32_t> from_ordinals, to_ordinals;
		from_ordinals.reserve(from.size());
		to_ordinals.reserve(to.size());
		for (idx_t edge = 0; edge < from.size(); edge++) {
			from_ordinals.push_back(ordinals.at(from[edge]));
			to_ordinals.push_back(ordinals.at(to[edge]));
		}
		auto result = Create(std::move(vertices));
		Fill(*result, from_ordinals, to_ordinals, ids);
		return result;
	}

	//! Every edge of the type between existing vertices.
	shared_ptr<GqlCsrSnapshot> LoadEdgeType() {
		string edges, vertices;
		vector<uint64_t> tables;
		for (const auto *source : edge_sources) {
			edges += (edges.empty() ? "" : " UNION ALL ") + string("SELECT ") + FromColumn() + " AS gql_from, " +
			         ToColumn() + " AS gql_to" + (request.edge_ids ? ", __gql_edge_id" : "") + " FROM (" +
			         source->scan_sql + ")";
			for (const auto table_id : {source->source_table_id, source->target_table_id}) {
				if (std::find(tables.begin(), tables.end(), table_id) != tables.end()) {
					continue;
				}
				tables.push_back(table_id);
				vertices += (vertices.empty() ? "" : " UNION ALL ") + string("SELECT __gql_id FROM (") +
				            VertexSource(graph, table_id).scan_sql + ")";
			}
		}
		// Of a vertex table much larger than the edge type, only the vertices with edges get a place.
		idx_t vertex_rows = 0;
		for (const auto table_id : tables) {
			const auto &count = VertexSource(graph, table_id).row_count;
			vertex_rows += count.IsValid() ? count.GetIndex() : 0;
		}
		const auto edge_rows = EdgeRows();
		if (edge_rows != DConstants::INVALID_INDEX && vertex_rows > edge_rows * 4) {
			vertices = "SELECT __gql_id FROM (" + vertices + ") WHERE __gql_id IN (SELECT gql_from FROM (" + edges +
			           ") UNION SELECT gql_to FROM (" + edges + "))";
		}
		Connection connection(*context.db);
		connection.BeginTransaction();
		vector<uint64_t> ids;
		// Vertex IDs are held twice while they are copied to the snapshot.
		GqlMemoryReservation id_memory;
		ids.reserve(vertex_rows);
		ForEachRow(
		    context, connection, "SELECT __gql_id FROM (" + vertices + ") ORDER BY __gql_id", [&](const uint64_t *row) {
			    if (!ids.empty() && ids.back() == row[0]) {
				    throw InvalidInputException("Referenced graph keys must be unique and non-NULL at snapshot %llu",
				                                static_cast<unsigned long long>(graph.source_snapshot_id));
			    }
			    ReserveRow(id_memory, ids.size(), 2 * sizeof(uint64_t));
			    ids.push_back(row[0]);
		    });
		if (ids.size() > NumericLimits<uint32_t>::Maximum()) {
			throw NotImplementedException("Path searches over an edge type with more than 2^32 vertices");
		}
		auto result = Create(std::move(ids));
		GqlMemoryReservation edge_memory;
		vector<uint32_t> from, to;
		vector<uint64_t> edge_ids;
		if (edge_rows != DConstants::INVALID_INDEX) {
			from.reserve(edge_rows);
			to.reserve(edge_rows);
			edge_ids.reserve(request.edge_ids ? edge_rows : 0);
		}
		// The inner joins also drop edges whose endpoints do not exist.
		ForEachRow(
		    context, connection,
		    "WITH gql_vertices AS MATERIALIZED (SELECT __gql_id, (row_number() OVER (ORDER BY __gql_id) - 1)::UBIGINT "
		    "AS gql_ordinal FROM (" +
		        vertices + ")) SELECT gql_f.gql_ordinal, gql_t.gql_ordinal" +
		        (request.edge_ids ? ", gql_edge.__gql_edge_id" : "") + " FROM (" + edges +
		        ") AS gql_edge JOIN gql_vertices AS gql_f ON gql_edge.gql_from = gql_f.__gql_id JOIN gql_vertices AS "
		        "gql_t ON gql_edge.gql_to = gql_t.__gql_id",
		    [&](const uint64_t *row) {
			    ReserveRow(edge_memory, from.size(), 2 * sizeof(uint32_t) + (request.edge_ids ? sizeof(uint64_t) : 0));
			    from.push_back(static_cast<uint32_t>(row[0]));
			    to.push_back(static_cast<uint32_t>(row[1]));
			    if (request.edge_ids) {
				    edge_ids.push_back(row[2]);
			    }
		    });
		connection.Commit();
		Fill(*result, from, to, edge_ids);
		return result;
	}

	ClientContext &context;
	const GqlTableGraphBinding &graph;
	const GqlTopologyRequest &request;
	vector<const GqlReferencedSource *> edge_sources;
};

shared_ptr<const GqlCsrSnapshot> GqlLoadTopology(ClientContext &context, const GqlTableGraphBinding &graph,
                                                 const GqlTopologyRequest &request, idx_t &neighborhoods) {
	auto cache = Topologies(context);
	if (auto topology = FindTopology(*cache, graph, request)) {
		return topology;
	}
	TopologyBuilder builder(context, graph, request);
	const bool one_step = !request.unbounded && request.maximum_depth <= 1;
	if (neighborhoods < MAX_NEIGHBORHOODS && (one_step || builder.EdgeRows() > SMALL_EDGE_TYPE)) {
		neighborhoods++;
		if (auto topology = builder.LoadNeighborhood()) {
			lock_guard<mutex> guard(cache->lock);
			cache->neighborhood_loads++;
			return std::move(topology);
		}
	}
	lock_guard<mutex> loading(cache->load_lock);
	if (auto topology = FindTopology(*cache, graph, request)) {
		return topology;
	}
	auto topology = builder.LoadEdgeType();
	KeepTopology(context, *cache, graph, request, topology);
	return std::move(topology);
}

LogicalType GqlVertexPropertyType(ClientContext &context, const GqlTableGraphBinding &graph, const string &column) {
	string sql;
	for (const auto &source : graph.vertex.referenced_sources) {
		sql += (sql.empty() ? "" : " UNION ALL ") + string("SELECT ") + GqlQuoteIdentifier(column) + " FROM (" +
		       source.scan_sql + ")";
	}
	Connection connection(*context.db);
	auto prepared = connection.Prepare(sql);
	if (prepared->HasError()) {
		throw BinderException("Cannot read GQL path node property '%s': %s", column, prepared->GetError());
	}
	return prepared->GetTypes()[0];
}

unordered_map<uint64_t, Value> GqlLoadVertexProperty(ClientContext &context, const GqlTableGraphBinding &graph,
                                                     const string &column, const LogicalType &type,
                                                     const vector<uint64_t> &ids) {
	string sql;
	for (const auto &source : graph.vertex.referenced_sources) {
		vector<string> keys;
		for (const auto id : ids) {
			if (id >= source.id_base && id - source.id_base <= graph.vertex_key_limit) {
				keys.push_back(to_string(id - source.id_base));
			}
		}
		if (!keys.empty()) {
			sql += (sql.empty() ? "" : " UNION ALL ") + string("SELECT __gql_id, ") + GqlQuoteIdentifier(column) +
			       " FROM (" + source.scan_sql + ") WHERE " + GQL_RAW_KEY + " IN (" + StringUtil::Join(keys, ", ") +
			       ")";
		}
	}
	unordered_map<uint64_t, Value> result;
	if (sql.empty()) {
		return result;
	}
	Connection connection(*context.db);
	QueryResultStream<> rows(connection.Submit(sql));
	while (auto chunk = FetchRows(rows)) {
		context.InterruptCheck();
		for (idx_t row = 0; row < chunk->size(); row++) {
			result[chunk->GetValue(0, row).GetValue<uint64_t>()] = chunk->GetValue(1, row).DefaultCastAs(type);
		}
	}
	return result;
}

struct TopologyStatsData : TableFunctionData {
	vector<Value> row;
};
struct TopologyStatsState : GlobalTableFunctionState {
	bool done = false;
};

TableFunction GqlTopologyStatsFunction() {
	TableFunction function("gql_topology_stats", {}, [](ClientContext &, TableFunctionInput &input, DataChunk &output) {
		auto &state = input.global_state->Cast<TopologyStatsState>();
		if (state.done) {
			return;
		}
		auto &row = input.bind_data->Cast<TopologyStatsData>().row;
		for (idx_t column = 0; column < row.size(); column++) {
			output.data[column].SetValue(0, row[column]);
		}
		output.SetChildCardinality(1);
		state.done = true;
	});
	function.bind = [](ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
	                   vector<Identifier> &names) -> unique_ptr<FunctionData> {
		names = {"neighborhood_loads", "edge_type_loads", "cached_edge_types", "cached_edges", "cached_bytes"};
		types.assign(5, LogicalType::UBIGINT);
		auto cache = Topologies(context);
		lock_guard<mutex> guard(cache->lock);
		uint64_t edges = 0, bytes = 0;
		for (const auto &entry : cache->entries) {
			edges += entry.topology->edge_count;
			bytes += entry.topology->memory_bytes;
		}
		auto result = make_uniq<TopologyStatsData>();
		result->row = {Value::UBIGINT(cache->neighborhood_loads), Value::UBIGINT(cache->edge_type_loads),
		               Value::UBIGINT(cache->entries.size()), Value::UBIGINT(edges), Value::UBIGINT(bytes)};
		return std::move(result);
	};
	function.init_global = [](ClientContext &, TableFunctionInitInput &) -> unique_ptr<GlobalTableFunctionState> {
		return make_uniq<TopologyStatsState>();
	};
	return function;
}

} // namespace duckdb
