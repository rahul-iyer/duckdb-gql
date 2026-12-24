#include "gql_csr.hpp"

#include "gql_parallel.hpp"
#include "gql_projection.hpp"

#include "gql_catalog.hpp"
#include "gql_optimizer.hpp"
#include "gql_sql_utils.hpp"
#include "gql_storage.hpp"
#include "gql_topology.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/local_storage.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include "duckdb/storage/storage_info.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
#include <xmmintrin.h>
#endif

namespace duckdb {

static inline void GqlPrefetchRead(const void *ptr) {
#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(ptr, 0, 1);
#elif defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
	_mm_prefetch(reinterpret_cast<const char *>(ptr), _MM_HINT_T2);
#else
	(void)ptr;
#endif
}

GqlCsrPages::GqlCsrPages(BufferManager &manager_p, idx_t byte_count) : manager(manager_p) {
	const auto page_count = (byte_count + PAGE_BYTES - 1) >> PAGE_SHIFT;
	blocks.reserve(page_count);
	pins.resize(page_count);
	pointers = make_uniq_array<atomic<data_ptr_t>>(page_count);
	for (idx_t page = 0; page < page_count; page++) {
		pins[page] = manager.Allocate(MemoryTag::EXTENSION, PAGE_BYTES, false);
		auto data = pins[page].GetDataMutable();
		memset(data, 0, PAGE_BYTES);
		blocks.push_back(pins[page].GetBlockHandle());
		pointers[page].store(data, std::memory_order_release);
	}
}

GqlCsrPages::GqlCsrPages(BufferManager &manager_p, idx_t byte_count, shared_ptr<GqlCsrPageSource> source_p,
                         idx_t array_id_p)
    : manager(manager_p), source(std::move(source_p)), array_id(array_id_p) {
	const auto page_count = (byte_count + PAGE_BYTES - 1) >> PAGE_SHIFT;
	blocks.resize(page_count);
	pins.resize(page_count);
	pointers = make_uniq_array<atomic<data_ptr_t>>(page_count);
	for (idx_t page = 0; page < page_count; page++) {
		pointers[page].store(nullptr, std::memory_order_relaxed);
	}
}

data_ptr_t GqlCsrPages::Pin(idx_t page) const {
	lock_guard<mutex> guard(lock);
	auto data = pointers[page].load(std::memory_order_acquire);
	if (data) {
		return data;
	}
	if (blocks[page]) {
		pins[page] = manager.Pin(blocks[page]);
	}
	// Never loaded, or dropped under memory pressure.
	if (!pins[page].IsValid()) {
		pins[page] = manager.Allocate(MemoryTag::EXTENSION, PAGE_BYTES, true);
		blocks[page] = pins[page].GetBlockHandle();
		source->Read(array_id, page, pins[page].GetDataMutable(), PAGE_BYTES);
	}
	data = pins[page].GetDataMutable();
	pointers[page].store(data, std::memory_order_release);
	return data;
}

void GqlCsrPages::ReleasePages() const {
	lock_guard<mutex> guard(lock);
	for (idx_t page = 0; page < pins.size(); page++) {
		pointers[page].store(nullptr, std::memory_order_release);
		pins[page].Destroy();
	}
}

static unique_ptr<DataChunk> FetchCsrRows(QueryResultStream<> &stream) {
	auto chunk = stream.Fetch();
	if (stream.HasError()) {
		throw InvalidInputException("DuckGQL CSR query failed: %s", stream.GetError());
	}
	return chunk;
}

static constexpr const char *GQL_CSR_WRITE_OBSERVER_STATE_KEY = "gql_csr_write_observer_state";
static constexpr const char *GQL_CSR_GENERATION_CACHE_KEY = "gql_csr_generation_state";
static constexpr const char *GQL_DERIVED_GRAPH_STORAGE_CACHE_KEY = "gql_derived_graph_storage_state";

struct GqlCsrGenerationState : ObjectCacheEntry {
	static string ObjectType() {
		return "gql_csr_generation_state";
	}

	string GetObjectType() override {
		return ObjectType();
	}

	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	mutex lock;
	uint64_t write_generation = 0;
	unordered_map<string, uint64_t> table_write_generations;
	//! The subset of those writes that may do more than insert rows.
	unordered_map<string, uint64_t> table_destructive_generations;
	//! The subset of writes that may update key/endpoint/label topology columns in place.
	unordered_map<string, uint64_t> table_topology_update_generations;
	//! Transactions that planned a write to a graph table and have neither committed nor rolled back.
	atomic<idx_t> writes_in_flight {0};
	//! Whether a saved CSR may exist, once known, so most writes skip looking.
	bool saved_csr_known = false;
	bool saved_csr_exists = false;
};

static string CsrTableKey(const string &catalog_name, const string &schema_name, const string &table_name) {
	return StringUtil::Lower(catalog_name) + "." + StringUtil::Lower(schema_name) + "." + StringUtil::Lower(table_name);
}

static shared_ptr<GqlCsrGenerationState> GetCsrGenerationState(ClientContext &context) {
	return ObjectCache::GetObjectCache(context).GetOrCreate<GqlCsrGenerationState>(GQL_CSR_GENERATION_CACHE_KEY);
}

static uint64_t ReadCsrWriteGeneration(ClientContext &context) {
	auto state = GetCsrGenerationState(context);
	lock_guard<mutex> guard(state->lock);
	return state->write_generation;
}

static void AdvanceCsrWriteGeneration(ClientContext &context) {
	auto state = GetCsrGenerationState(context);
	lock_guard<mutex> guard(state->lock);
	state->write_generation++;
}

static uint64_t ReadCsrTableWriteGeneration(ClientContext &context, const string &table_key) {
	auto state = GetCsrGenerationState(context);
	lock_guard<mutex> guard(state->lock);
	return state->table_write_generations[table_key];
}

static uint64_t ReadCsrTableDestructiveGeneration(ClientContext &context, const string &table_key) {
	auto state = GetCsrGenerationState(context);
	lock_guard<mutex> guard(state->lock);
	return state->table_destructive_generations[table_key];
}

static uint64_t ReadCsrTableTopologyUpdateGeneration(ClientContext &context, const string &table_key) {
	auto state = GetCsrGenerationState(context);
	lock_guard<mutex> guard(state->lock);
	return state->table_topology_update_generations[table_key];
}

static void AdvanceCsrTableWriteGeneration(ClientContext &context, const string &table_key, bool inserts_only,
                                           bool topology_update = false) {
	auto state = GetCsrGenerationState(context);
	lock_guard<mutex> guard(state->lock);
	state->table_write_generations[table_key]++;
	if (!inserts_only) {
		state->table_destructive_generations[table_key]++;
	}
	if (topology_update) {
		state->table_topology_update_generations[table_key]++;
	}
}

// Deletes saved CSRs, in its own transaction, once a destructive write commits.
// Empty table_key drops every graph's saved CSR.
static void DropSavedCsrs(ClientContext &context, const string &table_key = string()) {
	auto state = GetCsrGenerationState(context);
	{
		lock_guard<mutex> guard(state->lock);
		if (state->saved_csr_known && !state->saved_csr_exists) {
			return;
		}
	}
	Connection connection(*context.db);
	try {
		if (GqlQuery(connection, "SELECT 1 FROM gql_internal.csr_snapshots LIMIT 1")->RowCount() == 0) {
			lock_guard<mutex> guard(state->lock);
			state->saved_csr_known = true;
			state->saved_csr_exists = false;
			return;
		}
	} catch (const std::exception &) {
		// A database from before saved CSRs has no such table, and so nothing to drop.
		return;
	}
	string graphs;
	if (!table_key.empty()) {
		graphs = " WHERE graph_id IN (SELECT graph_id FROM gql_internal.graph_element_tables WHERE lower(catalog_name "
		         "|| '.' "
		         "|| schema_name || '.' || table_name) = " +
		         GqlQuoteLiteral(table_key) + ")";
	}
	connection.BeginTransaction();
	GqlQuery(connection, "DELETE FROM gql_internal.csr_pages WHERE snapshot_id IN (SELECT snapshot_id FROM "
	                     "gql_internal.csr_snapshots" +
	                         graphs + ")");
	GqlQuery(connection, "DELETE FROM gql_internal.csr_snapshots" + graphs);
	connection.Commit();
}

// Generations also advance after the commit. Otherwise a snapshot built between the plan
// and the commit would record the new generation and read the old rows.
struct GqlCsrWriteObserverState : ClientContextState {
	struct PlannedTableWrite {
		bool inserts_only = true;
		bool topology_update = false;
		bool is_gql_data = false;
	};

	void TransactionCommit(MetaTransaction &transaction, ClientContext &context) override {
		const bool modified_database = transaction.ModifiedDatabase();
		bool drop_all_saved_csrs = false;
		vector<string> drop_saved_csr_tables;
		for (const auto &table : planned_table_writes) {
			AdvanceCsrTableWriteGeneration(context, table.first, table.second.inserts_only,
			                               table.second.topology_update);
			if (modified_database && !table.second.inserts_only && table.second.is_gql_data) {
				drop_saved_csr_tables.push_back(table.first);
			}
		}
		if (planned_prepared_write) {
			AdvanceCsrWriteGeneration(context);
			if (modified_database) {
				drop_all_saved_csrs = true;
			}
		}
		ClearPlannedWrites();
		if (modified_database) {
			GqlInvalidateTableGraphCache(context);
		}
		if (drop_all_saved_csrs) {
			DropSavedCsrs(context);
		} else {
			for (const auto &table_key : drop_saved_csr_tables) {
				DropSavedCsrs(context, table_key);
			}
		}
	}

	void TransactionRollback(MetaTransaction &, ClientContext &) override {
		ClearPlannedWrites();
	}

	void QueryBegin(ClientContext &context) override {
		query_begin_generation = GqlDatabaseWriteGeneration(context);
		query_begin_clean = GetCsrGenerationState(context)->writes_in_flight == 0;
	}

	//! The database write generation when this statement began, and whether no write was in flight.
	uint64_t query_begin_generation = 0;
	bool query_begin_clean = false;

	RebindQueryInfo OnRebindPreparedStatement(ClientContext &context, BindPreparedStatementCallbackInfo &info,
	                                          RebindQueryInfo current_rebind) override {
		if (!info.prepared_statement.properties.IsReadOnly()) {
			AdvanceCsrWriteGeneration(context);
			planned_prepared_write = true;
			GqlInvalidateTableGraphCache(context);
		}
		return current_rebind;
	}

	void ClearPlannedWrites() {
		planned_table_writes.clear();
		planned_prepared_write = false;
		if (in_flight) {
			in_flight->writes_in_flight--;
			in_flight.reset();
		}
	}

	//! Counts this transaction as writing until it ends, however it ends.
	void NoteWriteInFlight(ClientContext &context) {
		if (!in_flight) {
			in_flight = GetCsrGenerationState(context);
			in_flight->writes_in_flight++;
		}
	}

	~GqlCsrWriteObserverState() override {
		ClearPlannedWrites();
	}

	shared_ptr<GqlCsrGenerationState> in_flight;

	//! Table write metadata for writes planned in this transaction.
	unordered_map<string, PlannedTableWrite> planned_table_writes;
	bool planned_prepared_write = false;
};

void GqlRegisterCsrWriteObserver(ClientContext &context) {
	context.registered_state->GetOrCreate<GqlCsrWriteObserverState>(GQL_CSR_WRITE_OBSERVER_STATE_KEY);
}

void GqlNotifyCsrTableWritePlanned(ClientContext &context, const string &catalog_name, const string &schema_name,
                                   const string &table_name, bool inserts_only, bool topology_update) {
	auto observer = context.registered_state->GetOrCreate<GqlCsrWriteObserverState>(GQL_CSR_WRITE_OBSERVER_STATE_KEY);
	auto key = CsrTableKey(catalog_name, schema_name, table_name);
	const bool is_gql_data = StringUtil::CIEquals(schema_name, "gql_data");
	observer->NoteWriteInFlight(context);
	AdvanceCsrTableWriteGeneration(context, key, inserts_only, topology_update);
	auto planned = observer->planned_table_writes.emplace(
	    key, GqlCsrWriteObserverState::PlannedTableWrite {inserts_only, topology_update, is_gql_data});
	planned.first->second.inserts_only = planned.first->second.inserts_only && inserts_only;
	planned.first->second.topology_update = planned.first->second.topology_update || topology_update;
	planned.first->second.is_gql_data = planned.first->second.is_gql_data || is_gql_data;
}

void GqlNotifyCsrPreparedWriteExecution(ClientContext &context) {
	auto observer = context.registered_state->GetOrCreate<GqlCsrWriteObserverState>(GQL_CSR_WRITE_OBSERVER_STATE_KEY);
	observer->NoteWriteInFlight(context);
	AdvanceCsrWriteGeneration(context);
	observer->planned_prepared_write = true;
}

bool GqlNoWriteSinceQueryBegin(ClientContext &context) {
	auto observer = context.registered_state->Get<GqlCsrWriteObserverState>(GQL_CSR_WRITE_OBSERVER_STATE_KEY);
	return observer && observer->query_begin_clean &&
	       observer->query_begin_generation == GqlDatabaseWriteGeneration(context) &&
	       GetCsrGenerationState(context)->writes_in_flight == 0;
}

GqlGraphWriteToken GqlReadGraphWriteToken(ClientContext &context, const GqlTableGraphBinding &graph) {
	auto state = GetCsrGenerationState(context);
	lock_guard<mutex> guard(state->lock);
	GqlGraphWriteToken token;
	token.prepared_writes = state->write_generation;
	if (graph.vertex.IsPartitionedManaged()) {
		for (const auto &vp : graph.vertex.managed_partitions) {
			token.vertex_writes +=
			    state->table_write_generations[CsrTableKey(vp.catalog_name, vp.schema_name, vp.table_name)];
		}
	} else {
		token.vertex_writes = state->table_write_generations[CsrTableKey(
		    graph.vertex.catalog_name, graph.vertex.schema_name, graph.vertex.table_name)];
	}
	if (graph.edge.IsPartitionedManaged()) {
		for (const auto &ep : graph.edge.managed_partitions) {
			token.edge_writes +=
			    state->table_write_generations[CsrTableKey(ep.catalog_name, ep.schema_name, ep.table_name)];
		}
	} else {
		token.edge_writes = state->table_write_generations[CsrTableKey(graph.edge.catalog_name, graph.edge.schema_name,
		                                                               graph.edge.table_name)];
	}
	token.writes_in_flight = state->writes_in_flight;
	return token;
}

static string QualifiedTable(const GqlElementTableBinding &table) {
	if (!table.relation_sql.empty()) {
		return "(" + table.relation_sql + ")";
	}
	return GqlQuoteIdentifier(table.catalog_name) + "." + GqlQuoteIdentifier(table.schema_name) + "." +
	       GqlQuoteIdentifier(table.table_name);
}

// Database-instance owner for immutable graph projections. The canonical graph
// remains in DuckDB tables; this manager publishes versioned derived layouts
// that every connection in the same DatabaseInstance can lease and reuse.
struct GqlDerivedGraphStorageState : ObjectCacheEntry {
	static string ObjectType() {
		return "gql_derived_graph_storage_state";
	}

	string GetObjectType() override {
		return ObjectType();
	}

	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(cached_memory_bytes.load(std::memory_order_relaxed));
	}

	mutex lock;
	//! Held across a delta catch-up's queries, so readers don't repeat each other's scan.
	mutex delta_catch_up_lock;
	//! Held while a CSR is written to the database.
	mutex save_lock;
	std::condition_variable build_finished;
	unordered_map<uint64_t, vector<shared_ptr<GqlCsrSnapshot>>> snapshots;
	unordered_set<uint64_t> builds_in_progress;
	//! The database write generation at which a graph was found to have no saved CSR.
	unordered_map<uint64_t, uint64_t> no_saved_csr_at;
	uint64_t build_count = 0;
	atomic<uint64_t> acquisition_count {0};
	atomic<uint64_t> access_clock {0};
	atomic<idx_t> cached_memory_bytes {0};
};

static void RecomputeCachedMemoryLocked(GqlDerivedGraphStorageState &storage) {
	idx_t total = 0;
	for (const auto &entry : storage.snapshots) {
		for (const auto &snap : entry.second) {
			total += snap->memory_bytes;
		}
	}
	storage.cached_memory_bytes.store(total, std::memory_order_relaxed);
}

static idx_t CsrCacheMemoryBudget(ClientContext &context) {
	const auto max_mem = BufferManager::GetBufferManager(context).GetMaxMemory();
	// Cap resident derived CSR state at 50% of DuckDB's memory_limit (with a 16MB floor
	// so single-graph queries in tight limits still retain their active snapshot).
	const auto half = max_mem / 2;
	return MaxValue<idx_t>(half, idx_t(16) * 1024 * 1024);
}

static void EvictColdSnapshotsLocked(GqlDerivedGraphStorageState &storage, idx_t budget_bytes,
                                     const GqlCsrSnapshot *pinned = nullptr) {
	RecomputeCachedMemoryLocked(storage);
	idx_t total = storage.cached_memory_bytes.load(std::memory_order_relaxed);
	if (total <= budget_bytes) {
		return;
	}
	struct Candidate {
		uint64_t graph_id;
		const GqlCsrSnapshot *ptr;
		uint64_t last_access;
		idx_t bytes;
	};
	vector<Candidate> candidates;
	for (const auto &entry : storage.snapshots) {
		for (const auto &snap : entry.second) {
			if (snap.get() != pinned && snap.use_count() == 1) {
				candidates.push_back({entry.first, snap.get(), snap->last_access_seq.load(std::memory_order_relaxed),
				                      snap->memory_bytes});
			}
		}
	}
	std::sort(candidates.begin(), candidates.end(),
	          [](const Candidate &a, const Candidate &b) { return a.last_access < b.last_access; });
	for (const auto &cand : candidates) {
		if (total <= budget_bytes) {
			break;
		}
		auto it = storage.snapshots.find(cand.graph_id);
		if (it == storage.snapshots.end()) {
			continue;
		}
		auto &vec = it->second;
		for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
			if (vit->get() == cand.ptr && vit->use_count() == 1) {
				(*vit)->ReleasePages();
				total = total > cand.bytes ? total - cand.bytes : 0;
				vec.erase(vit);
				break;
			}
		}
		if (vec.empty()) {
			storage.snapshots.erase(it);
		}
	}
	storage.cached_memory_bytes.store(total, std::memory_order_relaxed);
}

static shared_ptr<GqlDerivedGraphStorageState> GetDerivedGraphStorageState(ClientContext &context);

void GqlDropIdleCsrs(ClientContext &context) {
	auto storage = GetDerivedGraphStorageState(context);
	lock_guard<mutex> guard(storage->lock);
	EvictColdSnapshotsLocked(*storage, 0);
}

static shared_ptr<GqlDerivedGraphStorageState> GetDerivedGraphStorageState(ClientContext &context) {
	return ObjectCache::GetObjectCache(context).GetOrCreate<GqlDerivedGraphStorageState>(
	    GQL_DERIVED_GRAPH_STORAGE_CACHE_KEY);
}

struct GraphVersion {
	uint64_t graph_id = 0;
	uint64_t graph_version = 0;
	bool has_source_snapshot = false;
	uint64_t source_snapshot_id = 0;
	string source_catalog;
};

static uint64_t ReadDuckLakeSnapshot(Connection &connection, const string &catalog) {
	auto result =
	    GqlQuery(connection, "SELECT id::UBIGINT FROM " + GqlQuoteIdentifier(catalog) + ".current_snapshot()");
	if (result->RowCount() != 1 || result->GetValue(0, 0).IsNull()) {
		throw InvalidInputException("DuckLake catalog '%s' did not expose a current snapshot", catalog);
	}
	return result->GetValue(0, 0).GetValue<uint64_t>();
}

static GraphVersion ReadGraphVersion(Connection &connection, const string &graph_name) {
	auto result = GqlQuery(connection, "SELECT g.graph_id, g.graph_version, s.source_kind, s.source_catalog, "
	                                   "s.snapshot_policy, s.pinned_snapshot_id FROM gql_internal.graphs g LEFT JOIN "
	                                   "gql_internal.graph_sources s USING (graph_id) WHERE g.graph_name = " +
	                                       GqlQuoteLiteral(graph_name));
	if (result->RowCount() == 0) {
		throw InvalidInputException("Graph '%s' does not exist", graph_name);
	}
	GraphVersion version;
	version.graph_id = result->GetValue(0, 0).GetValue<uint64_t>();
	version.graph_version = result->GetValue(1, 0).GetValue<uint64_t>();
	if (!result->GetValue(2, 0).IsNull() &&
	    StringUtil::CIEquals(result->GetValue(2, 0).GetValue<string>(), "DUCKLAKE")) {
		if (result->GetValue(3, 0).IsNull() || result->GetValue(4, 0).IsNull()) {
			throw InvalidInputException("DuckLake graph '%s' has incomplete snapshot metadata", graph_name);
		}
		version.source_catalog = result->GetValue(3, 0).GetValue<string>();
		auto policy = result->GetValue(4, 0).GetValue<string>();
		auto observed_snapshot = ReadDuckLakeSnapshot(connection, version.source_catalog);
		if (StringUtil::CIEquals(policy, "LIVE")) {
			version.source_snapshot_id = observed_snapshot;
		} else if (StringUtil::CIEquals(policy, "PINNED") && !result->GetValue(5, 0).IsNull()) {
			version.source_snapshot_id = result->GetValue(5, 0).GetValue<uint64_t>();
			if (observed_snapshot != version.source_snapshot_id) {
				throw InvalidInputException(
				    "Pinned graph '%s' requires DuckLake catalog '%s' attached with SNAPSHOT_VERSION %llu; "
				    "observed snapshot %llu",
				    graph_name, version.source_catalog, version.source_snapshot_id, observed_snapshot);
			}
		} else {
			throw InvalidInputException("DuckLake graph '%s' has invalid snapshot policy metadata", graph_name);
		}
		version.has_source_snapshot = true;
	}
	return version;
}

static bool SameGraphVersion(const GraphVersion &left, const GraphVersion &right) {
	return left.graph_id == right.graph_id && left.graph_version == right.graph_version &&
	       left.has_source_snapshot == right.has_source_snapshot &&
	       (!left.has_source_snapshot || (left.source_snapshot_id == right.source_snapshot_id &&
	                                      StringUtil::CIEquals(left.source_catalog, right.source_catalog)));
}

template <class OFFSETS>
static void FinalizeOffsets(OFFSETS &offsets) {
	for (idx_t index = 1; index < offsets.size(); index++) {
		offsets[index] += offsets[index - 1];
	}
}

bool GqlTryGetCsrOrdinal(const GqlCsrSnapshot &snapshot, uint64_t vertex_id, idx_t &ordinal) {
	if (snapshot.dense_vertex_ids) {
		if (vertex_id == 0 || vertex_id > snapshot.vertex_ids.size()) {
			return false;
		}
		ordinal = NumericCast<idx_t>(vertex_id - 1);
		return true;
	}
	idx_t low = 0;
	idx_t high = snapshot.vertex_ids.size();
	if (snapshot.partitioned_managed && snapshot.vertex_partitions_disjoint) {
		idx_t part_idx = 0;
		if (!snapshot.TryFindVertexPartition(vertex_id, part_idx)) {
			return false;
		}
		const auto &vp = snapshot.vertex_partitions[part_idx];
		if (vp.ids_match_rowids) {
			ordinal = NumericCast<idx_t>(vp.base_ordinal + (vertex_id - vp.min_id));
			return true;
		}
		low = NumericCast<idx_t>(vp.base_ordinal);
		high = MinValue<idx_t>(snapshot.vertex_ids.size(), NumericCast<idx_t>(vp.base_ordinal + vp.row_count));
	}
	// The build hashes IDs, which it looks up for every edge. Afterwards IDs are in order on pages.
	if (!snapshot.ordinal_by_id.empty()) {
		auto entry = snapshot.ordinal_by_id.find(vertex_id);
		if (entry == snapshot.ordinal_by_id.end()) {
			return false;
		}
		ordinal = entry->second;
		return true;
	}
	// IDs tend to be nearly sequential, where interpolating finds one in a few reads. Every other
	// step halves the range, so an unusual distribution still takes logarithmic time.
	const idx_t search_end = high;
	bool interpolate = true;
	while (low < high) {
		auto middle = low + (high - low) / 2;
		if (interpolate && high - low > 2) {
			const auto first = snapshot.vertex_ids[low];
			const auto last = snapshot.vertex_ids[high - 1];
			if (vertex_id <= first) {
				middle = low;
			} else if (vertex_id >= last) {
				middle = high - 1;
			} else {
				middle =
				    low + static_cast<idx_t>(static_cast<double>(vertex_id - first) /
				                             static_cast<double>(last - first) * static_cast<double>(high - low - 1));
			}
		}
		interpolate = !interpolate;
		if (snapshot.vertex_ids[middle] < vertex_id) {
			low = middle + 1;
		} else {
			high = middle;
		}
	}
	if (low == search_end || snapshot.vertex_ids[low] != vertex_id) {
		return false;
	}
	ordinal = low;
	return true;
}

bool GqlTryGetCsrOrdinalByRowId(const GqlCsrSnapshot &snapshot, uint64_t row_id, idx_t &ordinal) {
	if (snapshot.vertex_ids_match_rowids) {
		return GqlTryGetCsrOrdinal(snapshot, row_id + 1, ordinal);
	}
	if (row_id >= snapshot.vertex_ordinal_by_row_id.size()) {
		return false;
	}
	ordinal = snapshot.vertex_ordinal_by_row_id[row_id];
	return ordinal < snapshot.vertex_ids.size() && snapshot.vertex_row_ids[ordinal] == row_id;
}

static bool CsrTryGetOrdinal(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta, uint64_t vertex_id,
                             idx_t &ordinal) {
	if (delta && delta->IsVertexDeleted(vertex_id)) {
		return false;
	}
	if (GqlTryGetCsrOrdinal(snapshot, vertex_id, ordinal)) {
		return true;
	}
	if (!delta) {
		return false;
	}
	auto entry = delta->ordinal_by_id.find(vertex_id);
	if (entry == delta->ordinal_by_id.end()) {
		return false;
	}
	ordinal = entry->second;
	return true;
}

static uint64_t CsrVertexId(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta, idx_t ordinal) {
	const auto base_vertices = snapshot.vertex_ids.size();
	return ordinal < base_vertices ? snapshot.vertex_ids[ordinal] : delta->vertex_ids[ordinal - base_vertices];
}

static uint64_t CsrVertexRowId(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta, idx_t ordinal) {
	const auto base_vertices = snapshot.vertex_ids.size();
	if (ordinal >= base_vertices) {
		return delta->vertex_row_ids[ordinal - base_vertices];
	}
	return snapshot.vertex_ids_match_rowids ? snapshot.vertex_ids[ordinal] - 1 : snapshot.vertex_row_ids[ordinal];
}

static const vector<GqlCsrDeltaEdge> *CsrDeltaEdges(const GqlCsrDelta *delta, idx_t ordinal, bool outgoing) {
	if (!delta) {
		return nullptr;
	}
	const auto &edges = outgoing ? delta->outgoing : delta->incoming;
	if (edges.empty()) {
		return nullptr;
	}
	auto entry = edges.find(ordinal);
	return entry == edges.end() ? nullptr : &entry->second;
}

static bool CsrVertexHasLabels(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta, idx_t ordinal,
                               const vector<uint32_t> &required) {
	if (delta && delta->HasDeletedVertices() && delta->IsVertexDeleted(CsrVertexId(snapshot, delta, ordinal))) {
		return false;
	}
	const auto base_vertices = snapshot.vertex_ids.size();
	if (ordinal >= base_vertices) {
		const auto &labels = delta->vertex_labels[ordinal - base_vertices];
		for (const auto label : required) {
			if (std::find(labels.begin(), labels.end(), label) == labels.end()) {
				return false;
			}
		}
		return true;
	}
	if (snapshot.partitioned_managed && snapshot.vertex_partitions_disjoint) {
		idx_t part_idx = 0;
		if (!snapshot.TryFindVertexPartition(snapshot.vertex_ids[ordinal], part_idx)) {
			return false;
		}
		const auto &labels = snapshot.vertex_partitions[part_idx].static_label_ids;
		for (const auto label : required) {
			if (std::find(labels.begin(), labels.end(), label) == labels.end()) {
				return false;
			}
		}
		return true;
	}
	const auto begin = snapshot.vertex_label_offsets[ordinal];
	const auto end = snapshot.vertex_label_offsets[ordinal + 1];
	for (const auto label : required) {
		bool found = false;
		for (auto offset = begin; offset < end && !found; offset++) {
			found = snapshot.vertex_label_ids[offset] == label;
		}
		if (!found) {
			return false;
		}
	}
	return true;
}

// Calls function(neighbor, edge_id) for each edge of one label, in the CSR and then the delta.
template <class FUNCTION>
static void CsrForEachEdge(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta, idx_t vertex, bool outgoing,
                           uint32_t label_id, FUNCTION &&function) {
	const bool check_del_v = delta && delta->HasDeletedVertices();
	const bool check_del_e = delta && delta->HasDeletedEdges();
	if (vertex < snapshot.vertex_ids.size()) {
		bool used_typed = false;
		if (snapshot.partitioned_managed && snapshot.vertex_partitions_disjoint && !snapshot.typed_csr_slices.empty()) {
			auto slice_it = snapshot.typed_csr_by_edge_label.find(label_id);
			if (slice_it != snapshot.typed_csr_by_edge_label.end()) {
				const auto vertex_id = snapshot.vertex_ids[vertex];
				used_typed = true;
				for (const auto slice_idx : slice_it->second) {
					const auto &slice = snapshot.typed_csr_slices[slice_idx];
					const auto base_id = outgoing ? slice.src_base_id : slice.dst_base_id;
					const auto cnt = outgoing ? slice.src_count : slice.dst_count;
					if (vertex_id < base_id || vertex_id >= base_id + cnt) {
						continue;
					}
					const auto &offsets = outgoing ? slice.out_offsets : slice.in_offsets;
					if (offsets.empty()) {
						used_typed = false;
						break;
					}
					const auto &nbrs = outgoing ? slice.out_neighbors : slice.in_neighbors;
					const auto &eids = outgoing ? slice.out_edge_ids : slice.in_edge_ids;
					const auto nbr_base_ord = outgoing ? slice.dst_base_ordinal : slice.src_base_ordinal;
					const auto nbr_base_id = outgoing ? slice.dst_base_id : slice.src_base_id;
					const bool has_eids = !eids.empty();
					const auto local_v = NumericCast<uint32_t>(vertex_id - base_id);
					for (auto pos = offsets[local_v]; pos < offsets[local_v + 1]; pos++) {
						const auto eid = has_eids ? eids[pos] : uint64_t(0);
						if (check_del_e && delta->IsEdgeDeleted(eid)) {
							continue;
						}
						if (check_del_v && delta->IsVertexDeleted(nbr_base_id + nbrs[pos])) {
							continue;
						}
						const auto nbr_ord = nbr_base_ord + nbrs[pos];
						function(nbr_ord, eid);
					}
				}
			}
		}
		if (!used_typed) {
			const auto &offsets = outgoing ? snapshot.outgoing_offsets : snapshot.incoming_offsets;
			const auto &neighbors = outgoing ? snapshot.outgoing_neighbors : snapshot.incoming_neighbors;
			const auto &labels = outgoing ? snapshot.outgoing_label_ids : snapshot.incoming_label_ids;
			const auto &edge_ids = outgoing ? snapshot.outgoing_edge_ids : snapshot.incoming_edge_ids;
			for (auto index = offsets[vertex]; index < offsets[vertex + 1]; index++) {
				if (labels[index] != label_id) {
					continue;
				}
				const auto eid = edge_ids[index];
				if (check_del_e && delta->IsEdgeDeleted(eid)) {
					continue;
				}
				const auto nbr = neighbors[index];
				if (check_del_v && delta->IsVertexDeleted(snapshot.vertex_ids[nbr])) {
					continue;
				}
				function(nbr, eid);
			}
		}
	}
	if (const auto *edges = CsrDeltaEdges(delta, vertex, outgoing)) {
		for (const auto &edge : *edges) {
			if (edge.label_id != label_id) {
				continue;
			}
			if (check_del_e && delta->IsEdgeDeleted(edge.edge_id)) {
				continue;
			}
			if (check_del_v && delta->IsVertexDeleted(CsrVertexId(snapshot, delta, edge.neighbor))) {
				continue;
			}
			function(edge.neighbor, edge.edge_id);
		}
	}
}

// The same without reading edge IDs, for searches that only ask where edges lead.
template <class FUNCTION>
static void CsrForEachNeighbor(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta, idx_t vertex, bool outgoing,
                               uint32_t label_id, FUNCTION &&function) {
	const bool check_del_v = delta && delta->HasDeletedVertices();
	const bool check_del_e = delta && delta->HasDeletedEdges();
	if (check_del_v || check_del_e) {
		CsrForEachEdge(snapshot, delta, vertex, outgoing, label_id,
		               [&](idx_t neighbor, uint64_t) { function(neighbor); });
		return;
	}
	if (vertex < snapshot.vertex_ids.size()) {
		bool used_typed = false;
		if (snapshot.partitioned_managed && snapshot.vertex_partitions_disjoint && !snapshot.typed_csr_slices.empty()) {
			auto slice_it = snapshot.typed_csr_by_edge_label.find(label_id);
			if (slice_it != snapshot.typed_csr_by_edge_label.end()) {
				const auto vertex_id = snapshot.vertex_ids[vertex];
				used_typed = true;
				for (const auto slice_idx : slice_it->second) {
					const auto &slice = snapshot.typed_csr_slices[slice_idx];
					const auto base_id = outgoing ? slice.src_base_id : slice.dst_base_id;
					const auto cnt = outgoing ? slice.src_count : slice.dst_count;
					if (vertex_id < base_id || vertex_id >= base_id + cnt) {
						continue;
					}
					const auto &offsets = outgoing ? slice.out_offsets : slice.in_offsets;
					if (offsets.empty()) {
						used_typed = false;
						break;
					}
					const auto &nbrs = outgoing ? slice.out_neighbors : slice.in_neighbors;
					const auto nbr_base_ord = outgoing ? slice.dst_base_ordinal : slice.src_base_ordinal;
					const auto local_v = NumericCast<uint32_t>(vertex_id - base_id);
					for (auto pos = offsets[local_v]; pos < offsets[local_v + 1]; pos++) {
						function(nbr_base_ord + nbrs[pos]);
					}
				}
			}
		}
		if (!used_typed) {
			const auto &offsets = outgoing ? snapshot.outgoing_offsets : snapshot.incoming_offsets;
			const auto &neighbors = outgoing ? snapshot.outgoing_neighbors : snapshot.incoming_neighbors;
			const auto &labels = outgoing ? snapshot.outgoing_label_ids : snapshot.incoming_label_ids;
			neighbors.ForEach(offsets[vertex], offsets[vertex + 1], [&](idx_t index, idx_t neighbor) {
				if (labels[index] == label_id) {
					function(neighbor);
				}
			});
		}
	}
	if (const auto *edges = CsrDeltaEdges(delta, vertex, outgoing)) {
		for (const auto &edge : *edges) {
			if (edge.label_id == label_id) {
				function(edge.neighbor);
			}
		}
	}
}

static uint32_t CsrLabelId(GqlCsrSnapshot &snapshot, const string &label) {
	if (label.empty()) {
		return 0;
	}
	auto normalized = StringUtil::Lower(label);
	auto entry = snapshot.label_ids.find(normalized);
	if (entry != snapshot.label_ids.end()) {
		return entry->second;
	}
	auto identifier = NumericCast<uint32_t>(snapshot.label_ids.size() + 1);
	snapshot.label_ids.emplace(std::move(normalized), identifier);
	return identifier;
}

template <class HASH_CONTAINER>
static idx_t HashContainerStorageBytes(const HASH_CONTAINER &container) {
	// std::unordered_* does not expose node allocation sizes. Count its bucket
	// array plus one value and two link-sized words per node as a stable,
	// allocator-independent estimate.
	return container.bucket_count() * sizeof(void *) +
	       container.size() * (sizeof(typename HASH_CONTAINER::value_type) + 2 * sizeof(void *));
}

static idx_t LabelDictionaryStorageBytes(const unordered_map<string, uint32_t> &labels) {
	idx_t bytes = HashContainerStorageBytes(labels);
	for (const auto &entry : labels) {
		bytes += entry.first.capacity() + 1;
	}
	return bytes;
}

static bool CsrHasCapabilities(GqlCsrCapabilities available, GqlCsrCapabilities required) {
	// A materialized outgoing CSR already contains the exact out-degree in its
	// offset differences, so it can satisfy an algorithm asking only for the
	// compact degree sidecar.
	if (available & GQL_CSR_OUTGOING) {
		required &= ~GQL_CSR_OUT_DEGREES;
	}
	return (available & required) == required;
}

static GqlCsrCapabilities NormalizeCsrCapabilities(GqlCsrCapabilities capabilities) {
	if (capabilities & GQL_CSR_ENDPOINT_STATS)
		capabilities |= GQL_CSR_FULL;
	if (capabilities & GQL_CSR_VERTEX_LABEL_POSTINGS) {
		capabilities |= GQL_CSR_VERTEX_LABELS;
	}
	if (capabilities & GQL_CSR_EDGE_STATS) {
		capabilities |= GQL_CSR_OUTGOING | GQL_CSR_INCOMING | GQL_CSR_EDGE_LABELS;
	}
	if ((capabilities & (GQL_CSR_OUTGOING | GQL_CSR_INCOMING)) == 0) {
		throw InternalException("GQL CSR snapshot requires outgoing or incoming topology");
	}
	return capabilities;
}

static string CsrVertexLabelProjection(const GqlElementTableBinding &vertex) {
	if (!vertex.static_labels.empty()) {
		string projection = "[";
		for (idx_t index = 0; index < vertex.static_labels.size(); index++) {
			if (index > 0) {
				projection += ", ";
			}
			projection += GqlQuoteLiteral(vertex.static_labels[index]);
		}
		return projection + "]::VARCHAR[]";
	}
	if (!vertex.label_column.empty()) {
		return vertex.label_is_list
		           ? GqlQuoteIdentifier(vertex.label_column)
		           : "string_split(CAST(" + GqlQuoteIdentifier(vertex.label_column) + " AS VARCHAR), ';')";
	}
	return "CAST(NULL AS VARCHAR[])";
}

static string CsrEdgeLabelProjection(const GqlElementTableBinding &edge) {
	if (!edge.static_labels.empty()) {
		return GqlQuoteLiteral(edge.static_labels[0]);
	}
	if (!edge.label_column.empty()) {
		return "CAST(" + GqlQuoteIdentifier(edge.label_column) + " AS VARCHAR)";
	}
	return "CAST(NULL AS VARCHAR)";
}

static uint64_t ReadCsrSchemaVersion(Connection &connection, uint64_t graph_id) {
	auto result = GqlQuery(connection, "SELECT schema_version FROM gql_internal.graph_storage WHERE graph_id = " +
	                                       to_string(graph_id));
	return result->RowCount() == 1 ? result->GetValue(0, 0).GetValue<uint64_t>() : 0;
}

static uint64_t ReadCsrRowWatermark(Connection &connection, const string &table) {
	return GqlQuery(connection, "SELECT coalesce(max(rowid) + 1, 0)::UBIGINT FROM " + table)
	    ->GetValue(0, 0)
	    .GetValue<uint64_t>();
}

static void DropTypedCsrSlices(GqlCsrSnapshot &snapshot) {
	vector<GqlTypedCsrSlice>().swap(snapshot.typed_csr_slices);
	snapshot.typed_csr_by_edge_label.clear();
	snapshot.heap_memory.Release();
}

static void BuildTypedCsrSlices(ClientContext &context, GqlCsrSnapshot &snapshot) {
	const auto &csnap = snapshot;
	DropTypedCsrSlices(snapshot);
	if (!csnap.partitioned_managed || !csnap.vertex_partitions_disjoint || csnap.vertex_partitions.empty() ||
	    csnap.edge_partitions.empty() || csnap.outgoing_offsets.empty()) {
		return;
	}
	const bool has_edge_ids = !csnap.outgoing_edge_ids.empty();
	const bool has_incoming = !csnap.incoming_offsets.empty();
	unordered_map<uint64_t, uint32_t> vpart_by_table_id;
	for (idx_t i = 0; i < csnap.vertex_partitions.size(); i++) {
		vpart_by_table_id[csnap.vertex_partitions[i].element_table_id] = NumericCast<uint32_t>(i);
	}
	for (idx_t ep_idx = 0; ep_idx < csnap.edge_partitions.size(); ep_idx++) {
		const auto &ep = csnap.edge_partitions[ep_idx];
		if (ep.row_count == 0 || ep.static_label_ids.size() != 1 ||
		    ep.row_count > std::numeric_limits<uint32_t>::max()) {
			continue;
		}
		auto src_it = vpart_by_table_id.find(ep.source_table_id);
		auto dst_it = vpart_by_table_id.find(ep.target_table_id);
		if (src_it == vpart_by_table_id.end() || dst_it == vpart_by_table_id.end()) {
			continue;
		}
		const auto &src_vp = csnap.vertex_partitions[src_it->second];
		const auto &dst_vp = csnap.vertex_partitions[dst_it->second];
		if (!src_vp.ids_match_rowids || !dst_vp.ids_match_rowids || src_vp.row_count == 0 || dst_vp.row_count == 0 ||
		    src_vp.row_count > std::numeric_limits<uint32_t>::max() ||
		    dst_vp.row_count > std::numeric_limits<uint32_t>::max()) {
			continue;
		}
		GqlTypedCsrSlice slice;
		slice.edge_partition_idx = NumericCast<uint32_t>(ep_idx);
		slice.src_vpart_idx = src_it->second;
		slice.dst_vpart_idx = dst_it->second;
		slice.edge_label_id = ep.static_label_ids[0];
		slice.src_base_id = src_vp.min_id;
		slice.src_count = src_vp.row_count;
		slice.src_base_ordinal = NumericCast<idx_t>(src_vp.base_ordinal);
		slice.dst_base_id = dst_vp.min_id;
		slice.dst_count = dst_vp.row_count;
		slice.dst_base_ordinal = NumericCast<idx_t>(dst_vp.base_ordinal);
		slice.edge_base_id = ep.min_id;
		slice.edge_ids_match_rowids = ep.ids_match_rowids;

		const auto src_count = NumericCast<idx_t>(src_vp.row_count);
		const auto dst_count = NumericCast<idx_t>(dst_vp.row_count);
		const auto slice_bytes = [&](idx_t edges) {
			return edges * (sizeof(uint32_t) + (has_edge_ids ? sizeof(uint64_t) : 0));
		};
		// Slices only make reads faster, so they are left out rather than exceed the memory limit.
		if (!snapshot.heap_memory.TryGrow(context,
		                                  (src_count + 1 + (has_incoming ? dst_count + 1 : 0)) * sizeof(uint32_t))) {
			DropTypedCsrSlices(snapshot);
			return;
		}
		// Calls function(local target, position) for the edges of this slice that leave a vertex.
		auto for_each_edge = [&](idx_t local_src, auto &&function) {
			const auto ordinal = slice.src_base_ordinal + local_src;
			const auto end = NumericCast<idx_t>(csnap.outgoing_offsets[ordinal + 1]);
			for (auto position = NumericCast<idx_t>(csnap.outgoing_offsets[ordinal]); position < end; position++) {
				const auto target = csnap.outgoing_neighbors[position];
				if (csnap.outgoing_label_ids[position] == slice.edge_label_id && target >= slice.dst_base_ordinal &&
				    target - slice.dst_base_ordinal < dst_count) {
					function(static_cast<uint32_t>(target - slice.dst_base_ordinal), position);
				}
			}
		};
		static constexpr idx_t GRAIN = 4096;
		slice.out_offsets.assign(src_count + 1, 0);
		GqlParallelFor(context, src_count, GRAIN, [&](idx_t, idx_t begin, idx_t end) {
			for (idx_t local_src = begin; local_src < end; local_src++) {
				uint32_t degree = 0;
				for_each_edge(local_src, [&](uint32_t, idx_t) { degree++; });
				slice.out_offsets[local_src + 1] = degree;
			}
		});
		FinalizeOffsets(slice.out_offsets);
		const auto edge_total = static_cast<idx_t>(slice.out_offsets.back());
		if (!snapshot.heap_memory.TryGrow(context, slice_bytes(edge_total) * (has_incoming ? 2 : 1))) {
			DropTypedCsrSlices(snapshot);
			return;
		}
		slice.out_neighbors.resize(edge_total);
		if (has_edge_ids) {
			slice.out_edge_ids.resize(edge_total);
		}
		GqlParallelFor(context, src_count, GRAIN, [&](idx_t, idx_t begin, idx_t end) {
			vector<pair<uint32_t, uint64_t>> edges;
			for (idx_t local_src = begin; local_src < end; local_src++) {
				edges.clear();
				for_each_edge(local_src, [&](uint32_t local_dst, idx_t position) {
					edges.emplace_back(local_dst, has_edge_ids ? csnap.outgoing_edge_ids[position] : 0);
				});
				// Lists are in order of neighbor, for binary searches and merges.
				std::sort(edges.begin(), edges.end());
				idx_t target = slice.out_offsets[local_src];
				for (const auto &edge : edges) {
					slice.out_neighbors[target] = edge.first;
					if (has_edge_ids) {
						slice.out_edge_ids[target] = edge.second;
					}
					target++;
				}
			}
		});
		if (has_incoming) {
			// Reading the sources in order leaves each target's list in order. Workers split the targets.
			slice.in_offsets.assign(dst_count + 1, 0);
			slice.in_neighbors.resize(edge_total);
			if (has_edge_ids) {
				slice.in_edge_ids.resize(edge_total);
			}
			for (const auto local_dst : slice.out_neighbors) {
				slice.in_offsets[local_dst + 1]++;
			}
			FinalizeOffsets(slice.in_offsets);
			auto in_cursor = slice.in_offsets;
			GqlParallelRanges(context, slice.in_offsets, edge_total, [&](idx_t first, idx_t last) {
				for (idx_t local_src = 0; local_src < src_count; local_src++) {
					const auto end = slice.out_offsets[local_src + 1];
					for (auto position = slice.out_offsets[local_src]; position < end; position++) {
						const auto local_dst = slice.out_neighbors[position];
						if (local_dst < first || local_dst >= last) {
							continue;
						}
						const auto target = in_cursor[local_dst]++;
						slice.in_neighbors[target] = static_cast<uint32_t>(local_src);
						if (has_edge_ids) {
							slice.in_edge_ids[target] = slice.out_edge_ids[position];
						}
					}
				}
			});
		}
		// Partition this typed slice into 2^17-vertex NodeGroup chunks for O(1) chunk
		// addressing, fine-grained observability, and GraphAr-style Parquet CSR export.
		const idx_t ng_count =
		    slice.src_count == 0 ? 0 : ((slice.src_count + GQL_CSR_NODE_GROUP_SIZE - 1) >> GQL_CSR_NODE_GROUP_SHIFT);
		slice.node_groups.reserve(ng_count);
		for (idx_t ng = 0; ng < ng_count; ng++) {
			const auto v_start = static_cast<uint32_t>(ng << GQL_CSR_NODE_GROUP_SHIFT);
			const auto v_end =
			    static_cast<uint32_t>(MinValue<idx_t>(slice.src_count, (ng + 1) << GQL_CSR_NODE_GROUP_SHIFT));
			GqlCsrNodeGroupMeta meta;
			meta.node_group_id = static_cast<uint32_t>(ng);
			meta.vertex_start = v_start;
			meta.vertex_count = v_end - v_start;
			meta.out_edge_start = slice.out_offsets[v_start];
			meta.out_edge_count = slice.out_offsets[v_end] - slice.out_offsets[v_start];
			if (has_incoming && v_start < slice.in_offsets.size()) {
				const auto in_end = MinValue<idx_t>(v_end, slice.in_offsets.size() - 1);
				meta.in_edge_start = slice.in_offsets[v_start];
				meta.in_edge_count = slice.in_offsets[in_end] - slice.in_offsets[v_start];
			}
			slice.node_groups.push_back(meta);
		}
		const auto slice_idx = snapshot.typed_csr_slices.size();
		snapshot.typed_csr_by_edge_label[slice.edge_label_id].push_back(slice_idx);
		snapshot.typed_csr_slices.push_back(std::move(slice));
	}
}

//! Edges read from the tables, to be placed in the CSR together.
struct CsrEdgeBatch {
	static constexpr idx_t ROWS = 1 << 19;
	static constexpr idx_t GRAIN = 1 << 14;

	vector<uint64_t> ids;
	//! Vertex IDs, and once resolved their ordinals.
	vector<idx_t> sources;
	vector<idx_t> targets;
	vector<uint32_t> labels;
	vector<double> weights;

	idx_t Count() const {
		return ids.size();
	}
	void Clear() {
		ids.clear();
		sources.clear();
		targets.clear();
		labels.clear();
		weights.clear();
	}
	void Resolve(ClientContext &context, const GqlCsrSnapshot &snapshot) {
		atomic<idx_t> invalid(Count());
		GqlParallelFor(context, Count(), GRAIN, [&](idx_t, idx_t begin, idx_t end) {
			for (idx_t row = begin; row < end; row++) {
				if (GqlTryGetCsrOrdinal(snapshot, sources[row], sources[row]) &&
				    GqlTryGetCsrOrdinal(snapshot, targets[row], targets[row])) {
					continue;
				}
				// Report the first one, whichever worker finds it.
				auto first = invalid.load();
				while (row < first && !invalid.compare_exchange_weak(first, row)) {
				}
				return;
			}
		});
		if (invalid < Count()) {
			throw InvalidInputException("Graph contains edge %llu with an invalid endpoint",
			                            static_cast<unsigned long long>(ids[invalid]));
		}
	}
};

static shared_ptr<GqlCsrSnapshot> BuildTableSnapshot(ClientContext &context, const string &graph_name,
                                                     GqlCsrCapabilities requested_capabilities,
                                                     const string &weight_property = string()) {
	auto capabilities = NormalizeCsrCapabilities(requested_capabilities);
	auto &buffers = BufferManager::GetBufferManager(context);
	const bool build_outgoing = capabilities & GQL_CSR_OUTGOING;
	const bool build_incoming = capabilities & GQL_CSR_INCOMING;
	const bool build_edge_ids = capabilities & GQL_CSR_EDGE_IDS;
	const bool build_edge_labels = capabilities & GQL_CSR_EDGE_LABELS;
	const bool build_vertex_labels = capabilities & GQL_CSR_VERTEX_LABELS;
	const bool build_vertex_label_postings = capabilities & GQL_CSR_VERTEX_LABEL_POSTINGS;
	const bool build_edge_stats = capabilities & GQL_CSR_EDGE_STATS;
	const bool build_out_degrees = capabilities & GQL_CSR_OUT_DEGREES;
	GqlTableGraphBinding binding;
	if (!GqlTryLoadTableGraph(context, graph_name, binding)) {
		throw InvalidInputException("CSR algorithms require a table-backed graph; "
		                            "load graph '%s' with COPY GRAPH first",
		                            graph_name);
	}
	if (binding.keyed_ids) {
		// As stored, so that an edge without its endpoints is reported rather than left out.
		binding.edge.relation_sql = binding.edge.referenced_fetch_sql;
	} else if (binding.cached_reference_ids) {
		binding.vertex.relation_sql = binding.vertex.referenced_fetch_sql;
	}
	Connection connection(*context.db);
	auto snapshot = make_shared_ptr<GqlCsrSnapshot>();
	snapshot->capabilities = capabilities;
	snapshot->weight_property = StringUtil::Lower(weight_property);
	snapshot->write_generation = ReadCsrWriteGeneration(context);
	const bool partitioned_managed = binding.vertex.IsPartitionedManaged() && binding.edge.IsPartitionedManaged();
	snapshot->partitioned_managed = partitioned_managed;
	snapshot->vertex_table_key =
	    CsrTableKey(binding.vertex.catalog_name, binding.vertex.schema_name, binding.vertex.table_name);
	if (StringUtil::CIEquals(binding.vertex.ownership, "MANAGED") && !partitioned_managed) {
		snapshot->vertex_catalog_name = binding.vertex.catalog_name;
		snapshot->vertex_schema_name = binding.vertex.schema_name;
		snapshot->vertex_table_name = binding.vertex.table_name;
	}
	if (StringUtil::CIEquals(binding.edge.ownership, "MANAGED") && !partitioned_managed) {
		snapshot->edge_catalog_name = binding.edge.catalog_name;
		snapshot->edge_schema_name = binding.edge.schema_name;
		snapshot->edge_table_name = binding.edge.table_name;
	}
	snapshot->edge_table_key =
	    CsrTableKey(binding.edge.catalog_name, binding.edge.schema_name, binding.edge.table_name);
	snapshot->vertex_write_generation = ReadCsrTableWriteGeneration(context, snapshot->vertex_table_key);
	snapshot->edge_write_generation = ReadCsrTableWriteGeneration(context, snapshot->edge_table_key);
	snapshot->vertex_destructive_generation = ReadCsrTableDestructiveGeneration(context, snapshot->vertex_table_key);
	snapshot->edge_destructive_generation = ReadCsrTableDestructiveGeneration(context, snapshot->edge_table_key);
	snapshot->synced_generation = GqlDatabaseWriteGeneration(context);
	// Referenced unions and partitioned managed graphs depend on every physical node and edge table.
	for (const auto *table : {&binding.vertex, &binding.edge}) {
		for (const auto &source : table->source_tables) {
			auto key = CsrTableKey(source.catalog_name, source.schema_name, source.table_name);
			snapshot->source_write_generations.emplace(key, ReadCsrTableWriteGeneration(context, key));
			snapshot->source_destructive_generations.emplace(key, ReadCsrTableDestructiveGeneration(context, key));
			snapshot->source_topology_update_generations.emplace(key,
			                                                     ReadCsrTableTopologyUpdateGeneration(context, key));
		}
	}

	connection.BeginTransaction();
	auto graph = ReadGraphVersion(connection, graph_name);
	if (binding.cached_reference_ids && graph.source_snapshot_id != binding.source_snapshot_id) {
		throw InvalidInputException("Graph '%s' changed before its CSR source snapshot was read; retry the operation",
		                            graph_name);
	}
	snapshot->graph_id = graph.graph_id;
	snapshot->graph_version = graph.graph_version;
	snapshot->has_source_snapshot = graph.has_source_snapshot;
	snapshot->source_snapshot_id = graph.source_snapshot_id;
	snapshot->source_catalog = graph.source_catalog;
	snapshot->supports_delta = (capabilities & GQL_CSR_FULL) == GQL_CSR_FULL && weight_property.empty() &&
	                           !graph.has_source_snapshot &&
	                           ((partitioned_managed && StringUtil::CIEquals(binding.vertex.ownership, "MANAGED") &&
	                             StringUtil::CIEquals(binding.edge.ownership, "MANAGED")) ||
	                            (!snapshot->vertex_table_name.empty() && !snapshot->edge_table_name.empty() &&
	                             binding.vertex.source_tables.empty() && binding.edge.source_tables.empty()));
	if (snapshot->supports_delta) {
		snapshot->schema_version = ReadCsrSchemaVersion(connection, graph.graph_id);
		if (!partitioned_managed) {
			snapshot->vertex_row_watermark = ReadCsrRowWatermark(connection, QualifiedTable(binding.vertex));
			snapshot->edge_row_watermark = ReadCsrRowWatermark(connection, QualifiedTable(binding.edge));
		}
	}

	if (partitioned_managed) {
		// Record per-partition bounds, watermarks, and static label IDs directly from physical tables.
		bool all_v_contiguous = true;
		for (const auto &vp : binding.vertex.managed_partitions) {
			auto qualified = GqlQuoteIdentifier(vp.catalog_name) + "." + GqlQuoteIdentifier(vp.schema_name) + "." +
			                 GqlQuoteIdentifier(vp.table_name);
			auto key = GqlQuoteIdentifier(vp.key_column);
			auto meta = GqlQuery(connection, "SELECT count(*)::UBIGINT, coalesce(min(" + key +
			                                     "), 0)::UBIGINT, "
			                                     "coalesce(max(" +
			                                     key +
			                                     "), 0)::UBIGINT, coalesce(max(rowid) + 1, 0)::UBIGINT, "
			                                     "coalesce(bool_and(" +
			                                     key +
			                                     "::UBIGINT = min_id + rowid::UBIGINT), true) "
			                                     "FROM (SELECT " +
			                                     key + ", rowid, min(" + key + "::UBIGINT) OVER () AS min_id FROM " +
			                                     qualified + ")");
			GqlCsrPartitionMapping pm;
			pm.element_table_id = vp.element_table_id;
			pm.catalog_name = vp.catalog_name;
			pm.schema_name = vp.schema_name;
			pm.table_name = vp.table_name;
			pm.key_column = vp.key_column;
			pm.row_count = meta->GetValue(0, 0).GetValue<uint64_t>();
			pm.min_id =
			    pm.row_count > 0 ? meta->GetValue(1, 0).GetValue<uint64_t>() : NumericLimits<uint64_t>::Maximum();
			pm.max_id = pm.row_count > 0 ? meta->GetValue(2, 0).GetValue<uint64_t>() : 0;
			pm.row_watermark = meta->GetValue(3, 0).GetValue<uint64_t>();
			pm.ids_match_rowids =
			    pm.row_count == 0 || (!meta->GetValue(4, 0).IsNull() && meta->GetValue(4, 0).GetValue<bool>() &&
			                          pm.max_id - pm.min_id + 1 == pm.row_count);
			pm.static_labels = vp.static_labels;
			for (const auto &lbl : vp.static_labels) {
				if (!lbl.empty()) {
					pm.static_label_ids.push_back(CsrLabelId(*snapshot, lbl));
				}
			}
			all_v_contiguous &= pm.ids_match_rowids;
			snapshot->vertex_partitions.push_back(std::move(pm));
		}
		std::sort(snapshot->vertex_partitions.begin(), snapshot->vertex_partitions.end(),
		          [](const GqlCsrPartitionMapping &a, const GqlCsrPartitionMapping &b) { return a.min_id < b.min_id; });
		bool v_disjoint = true;
		for (idx_t i = 1; i < snapshot->vertex_partitions.size(); i++) {
			if (snapshot->vertex_partitions[i].row_count > 0 && snapshot->vertex_partitions[i - 1].row_count > 0 &&
			    snapshot->vertex_partitions[i].min_id <= snapshot->vertex_partitions[i - 1].max_id) {
				v_disjoint = false;
				all_v_contiguous = false;
			}
		}
		snapshot->vertex_partitions_disjoint = v_disjoint;
		if (v_disjoint) {
			uint64_t running_ord = 0;
			for (auto &vp : snapshot->vertex_partitions) {
				vp.base_ordinal = running_ord;
				running_ord += vp.row_count;
			}
		}
		// Only store fallback (part_idx, rowid) entries for vertex partitions that lost contiguity or disjointness.
		for (idx_t p = 0; p < snapshot->vertex_partitions.size(); p++) {
			const auto &vp = snapshot->vertex_partitions[p];
			if (vp.row_count == 0 || (v_disjoint && vp.ids_match_rowids)) {
				continue;
			}
			auto qualified = GqlQuoteIdentifier(vp.catalog_name) + "." + GqlQuoteIdentifier(vp.schema_name) + "." +
			                 GqlQuoteIdentifier(vp.table_name);
			auto rows = GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(vp.key_column) +
			                                     " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified);
			for (idx_t r = 0; r < rows->RowCount(); r++) {
				snapshot->noncontiguous_vertex_row_ids[rows->GetValue(0, r).GetValue<uint64_t>()] = {
				    NumericCast<uint32_t>(p), rows->GetValue(1, r).GetValue<uint64_t>()};
			}
		}
		bool all_e_contiguous = true;
		for (const auto &ep : binding.edge.managed_partitions) {
			auto qualified = GqlQuoteIdentifier(ep.catalog_name) + "." + GqlQuoteIdentifier(ep.schema_name) + "." +
			                 GqlQuoteIdentifier(ep.table_name);
			auto key = GqlQuoteIdentifier(ep.key_column);
			auto meta = GqlQuery(connection, "SELECT count(*)::UBIGINT, coalesce(min(" + key +
			                                     "), 0)::UBIGINT, "
			                                     "coalesce(max(" +
			                                     key +
			                                     "), 0)::UBIGINT, coalesce(max(rowid) + 1, 0)::UBIGINT, "
			                                     "coalesce(bool_and(" +
			                                     key +
			                                     "::UBIGINT = min_id + rowid::UBIGINT), true) "
			                                     "FROM (SELECT " +
			                                     key + ", rowid, min(" + key + "::UBIGINT) OVER () AS min_id FROM " +
			                                     qualified + ")");
			GqlCsrPartitionMapping pm;
			pm.element_table_id = ep.element_table_id;
			pm.catalog_name = ep.catalog_name;
			pm.schema_name = ep.schema_name;
			pm.table_name = ep.table_name;
			pm.key_column = ep.key_column;
			pm.source_column = ep.source_column;
			pm.target_column = ep.target_column;
			pm.source_table_id = ep.source_table_id;
			pm.target_table_id = ep.target_table_id;
			pm.row_count = meta->GetValue(0, 0).GetValue<uint64_t>();
			pm.min_id =
			    pm.row_count > 0 ? meta->GetValue(1, 0).GetValue<uint64_t>() : NumericLimits<uint64_t>::Maximum();
			pm.max_id = pm.row_count > 0 ? meta->GetValue(2, 0).GetValue<uint64_t>() : 0;
			pm.row_watermark = meta->GetValue(3, 0).GetValue<uint64_t>();
			pm.ids_match_rowids =
			    pm.row_count == 0 || (!meta->GetValue(4, 0).IsNull() && meta->GetValue(4, 0).GetValue<bool>() &&
			                          pm.max_id - pm.min_id + 1 == pm.row_count);
			pm.static_labels = ep.static_labels;
			for (const auto &lbl : ep.static_labels) {
				if (!lbl.empty()) {
					pm.static_label_ids.push_back(CsrLabelId(*snapshot, lbl));
				}
			}
			all_e_contiguous &= pm.ids_match_rowids;
			snapshot->edge_partitions.push_back(std::move(pm));
		}
		std::sort(snapshot->edge_partitions.begin(), snapshot->edge_partitions.end(),
		          [](const GqlCsrPartitionMapping &a, const GqlCsrPartitionMapping &b) { return a.min_id < b.min_id; });
		bool e_disjoint = true;
		for (idx_t i = 1; i < snapshot->edge_partitions.size(); i++) {
			if (snapshot->edge_partitions[i].row_count > 0 && snapshot->edge_partitions[i - 1].row_count > 0 &&
			    snapshot->edge_partitions[i].min_id <= snapshot->edge_partitions[i - 1].max_id) {
				e_disjoint = false;
				all_e_contiguous = false;
			}
		}
		snapshot->edge_partitions_disjoint = e_disjoint;
		if (build_edge_ids) {
			for (idx_t p = 0; p < snapshot->edge_partitions.size(); p++) {
				const auto &ep = snapshot->edge_partitions[p];
				if (ep.row_count == 0 || (e_disjoint && ep.ids_match_rowids)) {
					continue;
				}
				auto qualified = GqlQuoteIdentifier(ep.catalog_name) + "." + GqlQuoteIdentifier(ep.schema_name) + "." +
				                 GqlQuoteIdentifier(ep.table_name);
				auto rows = GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(ep.key_column) +
				                                     " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified);
				for (idx_t r = 0; r < rows->RowCount(); r++) {
					snapshot->noncontiguous_edge_row_ids[rows->GetValue(0, r).GetValue<uint64_t>()] = {
					    NumericCast<uint32_t>(p), rows->GetValue(1, r).GetValue<uint64_t>()};
				}
			}
		}
		snapshot->vertex_ids_match_rowids = all_v_contiguous;
		snapshot->has_vertex_row_ids = true;
		snapshot->edge_ids_match_rowids = build_edge_ids && all_e_contiguous;
		snapshot->has_edge_row_ids = build_edge_ids;
	}

	const bool managed_vertices =
	    StringUtil::CIEquals(binding.vertex.ownership, "MANAGED") && !binding.vertex.IsPartitionedManaged();
	const bool build_vertex_row_ids = managed_vertices && (capabilities & GQL_CSR_VERTEX_ROW_IDS);
	auto vertex_count =
	    GqlQuery(connection, "SELECT count(*)::UBIGINT" +
	                             string(build_vertex_row_ids ? ", coalesce(max(rowid), 0)::UBIGINT" : "") + " FROM " +
	                             QualifiedTable(binding.vertex));
	const auto planned_vertices = NumericCast<idx_t>(vertex_count->GetValue(0, 0).GetValue<uint64_t>());
	const string purpose = "Building the CSR of graph '" + graph_name + "'";
	// What a vertex takes outside of pages until the arrays are done: its ID and labels, and per direction an
	// offset, a cursor and a degree count.
	GqlMemoryReservation scratch;
	scratch.Grow(context,
	             planned_vertices * (sizeof(uint64_t) + (build_vertex_labels ? 16 : 0) +
	                                 (idx_t(build_outgoing) + idx_t(build_incoming)) * 3 * sizeof(uint64_t)),
	             purpose);
	snapshot->vertex_ids.reserve(planned_vertices);
	if (build_vertex_row_ids) {
		snapshot->has_vertex_row_ids = true;
		snapshot->vertex_row_ids.Resize(
		    NumericCast<idx_t>(vertex_count->GetValue(0, 0).GetValue<uint64_t>()),
		    vertex_count->GetValue(1, 0).GetValue<uint64_t>() <= std::numeric_limits<uint32_t>::max(), &buffers);
	}
	auto vertex_label_projection =
	    build_vertex_labels ? CsrVertexLabelProjection(binding.vertex) : string("CAST(NULL AS VARCHAR[])");
	auto vertex_rowid_projection = managed_vertices ? "CAST(rowid AS UBIGINT)" : "CAST(0 AS UBIGINT)";
	auto vertices = make_uniq<QueryResultStream<>>(
	    connection.Submit("SELECT CAST(" + GqlQuoteIdentifier(binding.vertex.key_column) +
	                      " AS UBIGINT) AS vertex_id, " + vertex_label_projection + ", " + vertex_rowid_projection +
	                      " AS physical_rowid FROM " + QualifiedTable(binding.vertex) + " ORDER BY vertex_id"));

	if (!partitioned_managed) {
		snapshot->vertex_ids_match_rowids = managed_vertices;
	}
	if (build_vertex_labels) {
		snapshot->vertex_label_offsets.push_back(0);
	}
	while (auto chunk = FetchCsrRows(*vertices)) {
		UnifiedVectorFormat vertex_data;
		UnifiedVectorFormat label_data;
		UnifiedVectorFormat label_child_data;
		UnifiedVectorFormat row_id_data;
		chunk->data[0].ToUnifiedFormat(chunk->size(), vertex_data);
		chunk->data[1].ToUnifiedFormat(chunk->size(), label_data);
		chunk->data[2].ToUnifiedFormat(chunk->size(), row_id_data);
		auto &label_child = ListVector::GetEntry(chunk->data[1]);
		label_child.ToUnifiedFormat(ListVector::GetListSize(chunk->data[1]), label_child_data);
		auto ids = UnifiedVectorFormat::GetData<uint64_t>(vertex_data);
		auto label_lists = UnifiedVectorFormat::GetData<list_entry_t>(label_data);
		auto labels = UnifiedVectorFormat::GetData<string_t>(label_child_data);
		auto row_ids = UnifiedVectorFormat::GetData<uint64_t>(row_id_data);
		for (idx_t row = 0; row < chunk->size(); row++) {
			auto index = vertex_data.sel->get_index(row);
			auto row_id_index = row_id_data.sel->get_index(row);
			if (!vertex_data.validity.RowIsValid(index) || !row_id_data.validity.RowIsValid(row_id_index)) {
				throw InvalidInputException("Table-backed CSR vertex keys must not contain NULL values");
			}
			auto vertex_id = ids[index];
			if (build_vertex_row_ids) {
				snapshot->vertex_row_ids.Set(snapshot->vertex_ids.size(), row_ids[row_id_index]);
			}
			if (!partitioned_managed) {
				snapshot->vertex_ids_match_rowids =
				    snapshot->vertex_ids_match_rowids && vertex_id > 0 && row_ids[row_id_index] == vertex_id - 1;
			}
			if (!snapshot->vertex_ids.empty() && snapshot->vertex_ids.back() == vertex_id) {
				throw InvalidInputException("%s; duplicate key %llu",
				                            binding.keyed_ids ? "Referenced graph keys must be unique and non-NULL"
				                                              : "Table-backed CSR requires unique vertex keys",
				                            static_cast<unsigned long long>(vertex_id));
			}
			snapshot->vertex_ids.push_back(vertex_id);
			auto label_index = label_data.sel->get_index(row);
			if (build_vertex_labels && label_data.validity.RowIsValid(label_index)) {
				auto label_list = label_lists[label_index];
				auto label_start = snapshot->vertex_label_ids.size();
				for (idx_t offset = 0; offset < label_list.length; offset++) {
					auto child_index = label_child_data.sel->get_index(label_list.offset + offset);
					if (label_child_data.validity.RowIsValid(child_index)) {
						auto label = labels[child_index].GetString();
						if (!label.empty()) {
							auto label_id = CsrLabelId(*snapshot, label);
							if (std::find(snapshot->vertex_label_ids.begin() + label_start,
							              snapshot->vertex_label_ids.end(),
							              label_id) == snapshot->vertex_label_ids.end()) {
								snapshot->vertex_label_ids.push_back(label_id);
							}
						}
					}
				}
			}
			if (build_vertex_labels) {
				snapshot->vertex_label_offsets.push_back(snapshot->vertex_label_ids.size());
			}
		}
	}
	if (snapshot->vertex_ids_match_rowids) {
		// Preserve the zero-allocation shortcut for ordered managed tables.
		snapshot->vertex_row_ids = GqlCsrOrdinals();
	}
	if (build_vertex_row_ids && !snapshot->vertex_ids_match_rowids) {
		uint64_t row_count = 0;
		for (idx_t ordinal = 0; ordinal < snapshot->vertex_ids.size(); ordinal++) {
			row_count = MaxValue<uint64_t>(row_count, snapshot->vertex_row_ids[ordinal] + 1);
		}
		snapshot->vertex_ordinal_by_row_id.Resize(NumericCast<idx_t>(row_count),
		                                          snapshot->vertex_ids.size() <= std::numeric_limits<uint32_t>::max(),
		                                          &buffers);
		for (idx_t ordinal = 0; ordinal < snapshot->vertex_ids.size(); ordinal++) {
			snapshot->vertex_ordinal_by_row_id.Set(snapshot->vertex_row_ids[ordinal], ordinal);
		}
	}
	snapshot->dense_vertex_ids = true;
	for (idx_t ordinal = 0; ordinal < snapshot->vertex_ids.size(); ordinal++) {
		if (snapshot->vertex_ids[ordinal] != ordinal + 1) {
			snapshot->dense_vertex_ids = false;
			break;
		}
	}
	idx_t transient_vertex_id_bytes = 0;
	const bool fast_partitioned_ordinals =
	    snapshot->partitioned_managed && snapshot->vertex_partitions_disjoint && snapshot->vertex_ids_match_rowids;
	if (!snapshot->dense_vertex_ids && !fast_partitioned_ordinals) {
		scratch.Grow(context, snapshot->vertex_ids.size() * 40, purpose);
		snapshot->ordinal_by_id.reserve(snapshot->vertex_ids.size());
		for (idx_t ordinal = 0; ordinal < snapshot->vertex_ids.size(); ordinal++) {
			snapshot->ordinal_by_id.emplace(snapshot->vertex_ids[ordinal], ordinal);
		}
	} else if (snapshot->dense_vertex_ids) {
		transient_vertex_id_bytes = snapshot->vertex_ids.AllocatedBytes();
		snapshot->vertex_ids.MakeImplicitDense();
	}

	const bool compact_vertex_ordinals =
	    snapshot->vertex_ids.empty() || snapshot->vertex_ids.size() - 1 <= std::numeric_limits<uint32_t>::max();
	if (build_vertex_label_postings) {
		// Invert per-vertex labels only for optimizer/frontier consumers. Pure
		// algorithms filter directly over the compact per-vertex label arrays.
		const auto vertex_label_count = snapshot->label_ids.size();
		snapshot->vertex_label_posting_offsets.assign(vertex_label_count + 2, 0);
		for (const auto label_id : snapshot->vertex_label_ids) {
			snapshot->vertex_label_posting_offsets[label_id + 1]++;
		}
		FinalizeOffsets(snapshot->vertex_label_posting_offsets);
		snapshot->vertex_label_postings.Resize(snapshot->vertex_label_ids.size(), compact_vertex_ordinals, &buffers);
		auto vertex_label_cursor = snapshot->vertex_label_posting_offsets;
		for (idx_t vertex = 0; vertex < snapshot->vertex_ids.size(); vertex++) {
			for (idx_t offset = snapshot->vertex_label_offsets[vertex];
			     offset < snapshot->vertex_label_offsets[vertex + 1]; offset++) {
				auto label_id = snapshot->vertex_label_ids[offset];
				snapshot->vertex_label_postings.Set(vertex_label_cursor[label_id]++, vertex);
			}
		}
	}

	auto label_projection = build_edge_labels ? CsrEdgeLabelProjection(binding.edge) : string("CAST(NULL AS VARCHAR)");
	auto edge_count = GqlQuery(connection, "SELECT count(*)::UBIGINT FROM " + QualifiedTable(binding.edge));
	auto expected_edges = NumericCast<idx_t>(edge_count->GetValue(0, 0).GetValue<uint64_t>());
	snapshot->edge_count = expected_edges;
	auto edge_key = "CAST(" + GqlQuoteIdentifier(binding.edge.key_column) + " AS UBIGINT)";
	auto edge_source = "CAST(" + GqlQuoteIdentifier(binding.edge_source_column) + " AS UBIGINT)";
	auto edge_target = "CAST(" + GqlQuoteIdentifier(binding.edge_target_column) + " AS UBIGINT)";
	auto edge_table = QualifiedTable(binding.edge);
	auto projected_edge_key = build_edge_ids ? edge_key : "CAST(0 AS UBIGINT)";
	const bool managed_edges =
	    StringUtil::CIEquals(binding.edge.ownership, "MANAGED") && !binding.edge.IsPartitionedManaged();
	auto projected_row_id = build_edge_ids && managed_edges ? "CAST(rowid AS UBIGINT)" : "CAST(0 AS UBIGINT)";
	auto endpoint_projection = "SELECT " + projected_edge_key + ", " + edge_source + ", " + edge_target + ", " +
	                           projected_row_id + " FROM " + edge_table;
	string weight_projection;
	if (!weight_property.empty()) {
		auto property = binding.edge.property_columns.find(StringUtil::Lower(weight_property));
		if (property == binding.edge.property_columns.end()) {
			throw BinderException("GQL edge weight property '%s' is not mapped", weight_property);
		}
		auto column = GqlQuoteIdentifier(property->second);
		auto type_result = GqlQuery(connection, "SELECT " + column + " FROM " + edge_table + " LIMIT 0");
		if (!type_result->GetTypes()[0].IsNumeric()) {
			throw BinderException("GQL edge weight property '%s' must have a numeric type", weight_property);
		}
		weight_projection = ", CAST(" + column + " AS DOUBLE)";
	}
	auto edge_projection = "SELECT " + projected_edge_key + ", " + edge_source + ", " + edge_target + ", " +
	                       label_projection + weight_projection + " FROM " + edge_table;
	// COPY GRAPH owns these tables and generates monotonically unique IDs. Keep
	// duplicate validation for any future non-managed/table-attachment path,
	// but do not build an O(E) hash set for the managed fast path.
	auto validate_edge_ids =
	    build_edge_ids && (binding.edge.schema_name != "gql_data" || binding.edge.key_column != "__gql_edge_id");
	unordered_set<uint64_t> edge_ids;
	if (validate_edge_ids) {
		edge_ids.reserve(expected_edges);
	}
	if (build_outgoing) {
		snapshot->outgoing_offsets.assign(snapshot->vertex_ids.size() + 1, 0);
	}
	if (build_incoming) {
		snapshot->incoming_offsets.assign(snapshot->vertex_ids.size() + 1, 0);
	}
	if (build_out_degrees) {
		snapshot->outgoing_degrees.Resize(snapshot->vertex_ids.size(),
		                                  expected_edges <= std::numeric_limits<uint32_t>::max(), &buffers);
	}
	auto degree_rows = make_uniq<QueryResultStream<>>(connection.Submit(endpoint_projection));

	idx_t counted_edges = 0;
	uint64_t max_edge_id = 0;
	if (!partitioned_managed) {
		snapshot->edge_ids_match_rowids = build_edge_ids && managed_edges;
	}
	CsrEdgeBatch batch;
	vector<atomic<uint64_t>> outgoing_counts(build_outgoing || build_out_degrees ? snapshot->vertex_ids.size() : 0);
	vector<atomic<uint64_t>> incoming_counts(build_incoming ? snapshot->vertex_ids.size() : 0);
	for (bool more = true; more;) {
		batch.Clear();
		while (batch.Count() < CsrEdgeBatch::ROWS) {
			auto chunk = FetchCsrRows(*degree_rows);
			if (!chunk) {
				more = false;
				break;
			}
			UnifiedVectorFormat formats[4];
			const uint64_t *values[4];
			for (idx_t column = 0; column < 4; column++) {
				chunk->data[column].ToUnifiedFormat(chunk->size(), formats[column]);
				values[column] = UnifiedVectorFormat::GetData<uint64_t>(formats[column]);
			}
			for (idx_t row = 0; row < chunk->size(); row++) {
				idx_t index[4];
				for (idx_t column = 0; column < 4; column++) {
					index[column] = formats[column].sel->get_index(row);
					if (!formats[column].validity.RowIsValid(index[column])) {
						throw InvalidInputException("Table-backed CSR edge keys and endpoints "
						                            "must not contain NULL values");
					}
				}
				const auto edge_id =
				    build_edge_ids ? values[0][index[0]] : NumericCast<uint64_t>(counted_edges + batch.Count() + 1);
				max_edge_id = MaxValue<uint64_t>(max_edge_id, edge_id);
				if (build_edge_ids && !partitioned_managed) {
					snapshot->edge_ids_match_rowids =
					    snapshot->edge_ids_match_rowids && edge_id > 0 && values[3][index[3]] == edge_id - 1;
				}
				batch.ids.push_back(edge_id);
				batch.sources.push_back(values[1][index[1]]);
				batch.targets.push_back(values[2][index[2]]);
			}
		}
		batch.Resolve(context, *snapshot);
		GqlParallelFor(context, batch.Count(), CsrEdgeBatch::GRAIN, [&](idx_t, idx_t begin, idx_t end) {
			for (idx_t row = begin; row < end; row++) {
				if (!outgoing_counts.empty()) {
					outgoing_counts[batch.sources[row]].fetch_add(1, std::memory_order_relaxed);
				}
				if (build_incoming) {
					incoming_counts[batch.targets[row]].fetch_add(1, std::memory_order_relaxed);
				}
			}
		});
		counted_edges += batch.Count();
	}
	for (idx_t vertex = 0; vertex < snapshot->vertex_ids.size(); vertex++) {
		if (build_outgoing) {
			snapshot->outgoing_offsets[vertex + 1] = outgoing_counts[vertex].load(std::memory_order_relaxed);
		}
		if (build_incoming) {
			snapshot->incoming_offsets[vertex + 1] = incoming_counts[vertex].load(std::memory_order_relaxed);
		}
		if (build_out_degrees) {
			snapshot->outgoing_degrees.Set(vertex, outgoing_counts[vertex].load(std::memory_order_relaxed));
		}
	}
	vector<atomic<uint64_t>>().swap(outgoing_counts);
	vector<atomic<uint64_t>>().swap(incoming_counts);
	if (counted_edges != expected_edges) {
		throw InternalException("GQL CSR edge scan returned an unexpected row count");
	}
	degree_rows.reset();
	const bool compact_edge_ids = max_edge_id <= std::numeric_limits<uint32_t>::max();

	if (build_outgoing) {
		FinalizeOffsets(snapshot->outgoing_offsets);
	}
	if (build_incoming) {
		FinalizeOffsets(snapshot->incoming_offsets);
	}
	const bool compact_neighbors =
	    snapshot->vertex_ids.empty() || snapshot->vertex_ids.size() - 1 <= std::numeric_limits<uint32_t>::max();
	if (build_outgoing) {
		snapshot->outgoing_neighbors.Resize(expected_edges, compact_neighbors, &buffers);
		if (!weight_property.empty()) {
			snapshot->outgoing_weights.resize(expected_edges);
		}
		if (build_edge_ids) {
			snapshot->outgoing_edge_ids.Resize(expected_edges, compact_edge_ids, &buffers);
		}
		if (build_edge_labels) {
			snapshot->outgoing_label_ids.Reset(expected_edges, true, 0);
		}
	}
	if (build_incoming) {
		snapshot->incoming_neighbors.Resize(expected_edges, compact_neighbors, &buffers);
		if (!weight_property.empty()) {
			snapshot->incoming_weights.resize(expected_edges);
		}
		if (build_edge_ids) {
			snapshot->incoming_edge_ids.Resize(expected_edges, compact_edge_ids, &buffers);
		}
		if (build_edge_labels) {
			snapshot->incoming_label_ids.Reset(expected_edges, true, 0);
		}
	}
	scratch.Grow(context,
	             (idx_t(build_outgoing) + idx_t(build_incoming)) * expected_edges *
	                     ((build_edge_labels ? sizeof(uint32_t) : 0) + (weight_property.empty() ? 0 : sizeof(double))) +
	                 MinValue<idx_t>(expected_edges, CsrEdgeBatch::ROWS) * 5 * sizeof(uint64_t) +
	                 (validate_edge_ids ? expected_edges * 32 : 0),
	             purpose);
	auto outgoing_cursor = snapshot->outgoing_offsets.Values();
	auto incoming_cursor = snapshot->incoming_offsets.Values();
	auto edge_rows = make_uniq<QueryResultStream<>>(connection.Submit(edge_projection));

	// Each worker places the edges of its own range of vertices, which keeps every list in the order read.
	auto scatter = [&](bool outgoing, const vector<idx_t> &vertices, const vector<idx_t> &others) {
		auto &offsets = outgoing ? snapshot->outgoing_offsets : snapshot->incoming_offsets;
		auto &neighbors = outgoing ? snapshot->outgoing_neighbors : snapshot->incoming_neighbors;
		auto &placed_ids = outgoing ? snapshot->outgoing_edge_ids : snapshot->incoming_edge_ids;
		auto &placed_labels = outgoing ? snapshot->outgoing_label_ids : snapshot->incoming_label_ids;
		auto &placed_weights = outgoing ? snapshot->outgoing_weights : snapshot->incoming_weights;
		auto &cursor = outgoing ? outgoing_cursor : incoming_cursor;
		const bool place_labels = build_edge_labels && !placed_labels.IsUniform();
		GqlParallelRanges(context, offsets, batch.Count(), [&](idx_t first, idx_t last) {
			for (idx_t row = 0; row < batch.Count(); row++) {
				const auto vertex = vertices[row];
				if (vertex < first || vertex >= last) {
					continue;
				}
				const auto position = NumericCast<idx_t>(cursor[vertex]++);
				neighbors.Set(position, others[row]);
				if (!weight_property.empty()) {
					placed_weights[position] = batch.weights[row];
				}
				if (build_edge_ids) {
					placed_ids.Set(position, batch.ids[row]);
				}
				if (place_labels) {
					placed_labels.Set(position, batch.labels[row]);
				}
			}
		});
	};
	idx_t scattered_edges = 0;
	string last_label;
	uint32_t last_label_id = 0;
	// Managed edge IDs are rowids + 1, so each edge's row group is known without another scan.
	const bool count_row_groups = build_edge_stats && build_edge_labels && snapshot->edge_ids_match_rowids;
	vector<vector<bool>> label_row_groups;
	bool edge_labels_uniform = true;
	bool saw_edge_label = false;
	uint32_t uniform_edge_label_id = 0;
	for (bool more = true; more;) {
		batch.Clear();
		while (batch.Count() < CsrEdgeBatch::ROWS) {
			auto chunk = FetchCsrRows(*edge_rows);
			if (!chunk) {
				more = false;
				break;
			}
			UnifiedVectorFormat edge_id_data;
			UnifiedVectorFormat source_data;
			UnifiedVectorFormat target_data;
			UnifiedVectorFormat label_data;
			UnifiedVectorFormat weight_data;
			chunk->data[0].ToUnifiedFormat(chunk->size(), edge_id_data);
			chunk->data[1].ToUnifiedFormat(chunk->size(), source_data);
			chunk->data[2].ToUnifiedFormat(chunk->size(), target_data);
			chunk->data[3].ToUnifiedFormat(chunk->size(), label_data);
			auto edge_id_values = UnifiedVectorFormat::GetData<uint64_t>(edge_id_data);
			auto source_values = UnifiedVectorFormat::GetData<uint64_t>(source_data);
			auto target_values = UnifiedVectorFormat::GetData<uint64_t>(target_data);
			if (!weight_property.empty()) {
				chunk->data[4].ToUnifiedFormat(chunk->size(), weight_data);
			}
			auto label_values = UnifiedVectorFormat::GetData<string_t>(label_data);
			for (idx_t row = 0; row < chunk->size(); row++) {
				auto edge_index = edge_id_data.sel->get_index(row);
				auto source_index = source_data.sel->get_index(row);
				auto target_index = target_data.sel->get_index(row);
				auto edge_id = edge_id_values[edge_index];
				if (validate_edge_ids && !edge_ids.insert(edge_id).second) {
					throw InvalidInputException("Table-backed CSR requires unique edge keys; duplicate key %llu",
					                            static_cast<unsigned long long>(edge_id));
				}
				// NULL and NaN both remain invalid weights for algorithms to validate
				// after applying their vertex and edge projections.
				double weight = 0;
				if (!weight_property.empty()) {
					auto weight_index = weight_data.sel->get_index(row);
					weight = weight_data.validity.RowIsValid(weight_index)
					             ? UnifiedVectorFormat::GetData<double>(weight_data)[weight_index]
					             : std::numeric_limits<double>::quiet_NaN();
				}
				uint32_t label_id = 0;
				if (build_edge_labels) {
					auto label_index = label_data.sel->get_index(row);
					const auto label =
					    label_data.validity.RowIsValid(label_index) ? label_values[label_index] : string_t("", 0);
					if (last_label.empty() || label != string_t(last_label)) {
						last_label = label.GetString();
						if (last_label.empty() || last_label.find(';') != string::npos) {
							throw InvalidInputException(
							    "Table-backed CSR requires every edge to have exactly one type");
						}
						last_label_id = CsrLabelId(*snapshot, last_label);
					}
					label_id = last_label_id;
					if (build_edge_stats && label_id >= snapshot->edge_label_stats.size()) {
						snapshot->edge_label_stats.resize(label_id + 1);
					}
					if (build_edge_stats) {
						snapshot->edge_label_stats[label_id].edge_count++;
					}
					if (count_row_groups) {
						if (label_id >= label_row_groups.size()) {
							label_row_groups.resize(label_id + 1);
						}
						auto group = NumericCast<idx_t>((edge_id - 1) / DEFAULT_ROW_GROUP_SIZE);
						auto &groups = label_row_groups[label_id];
						if (group >= groups.size()) {
							groups.resize(group + 1, false);
						}
						groups[group] = true;
					}
					if (!saw_edge_label) {
						uniform_edge_label_id = label_id;
						saw_edge_label = true;
						if (build_outgoing) {
							snapshot->outgoing_label_ids.Reset(expected_edges, true, label_id);
						}
						if (build_incoming) {
							snapshot->incoming_label_ids.Reset(expected_edges, true, label_id);
						}
					} else if (edge_labels_uniform && label_id != uniform_edge_label_id) {
						edge_labels_uniform = false;
						if (build_outgoing) {
							snapshot->outgoing_label_ids.MaterializeUniform();
						}
						if (build_incoming) {
							snapshot->incoming_label_ids.MaterializeUniform();
						}
					}
				}
				batch.ids.push_back(edge_id);
				batch.sources.push_back(source_values[source_index]);
				batch.targets.push_back(target_values[target_index]);
				batch.labels.push_back(label_id);
				if (!weight_property.empty()) {
					batch.weights.push_back(weight);
				}
			}
		}
		batch.Resolve(context, *snapshot);
		if (build_outgoing) {
			scatter(true, batch.sources, batch.targets);
		}
		if (build_incoming) {
			scatter(false, batch.targets, batch.sources);
		}
		scattered_edges += batch.Count();
	}
	for (idx_t label = 0; label < label_row_groups.size() && label < snapshot->edge_label_stats.size(); label++) {
		const auto &groups = label_row_groups[label];
		snapshot->edge_label_stats[label].row_groups =
		    NumericCast<uint64_t>(std::count(groups.begin(), groups.end(), true));
	}
	if (scattered_edges != expected_edges) {
		throw InternalException("GQL CSR edge scan changed within a read transaction");
	}
	vector<uint64_t> label_degrees(snapshot->edge_label_stats.size(), 0);
	vector<uint32_t> touched_labels;
	// Reuse the existing directional degree pass. Optional statistics have a
	// fixed entry budget and bounded work per touched relationship type. If
	// either budget is exceeded, discard all pairs rather than treating a missing
	// pair in a partial map as zero degree.
	constexpr idx_t LABEL_FANOUT_PAIRS = 4096;
	constexpr idx_t LABEL_FANOUT_LABELS_PER_VERTEX = 16;
	snapshot->has_label_fanout_stats = build_edge_stats && build_vertex_labels && build_vertex_label_postings;
	auto discard_label_fanout = [&]() {
		snapshot->has_label_fanout_stats = false;
		decltype(snapshot->label_fanout_stats)().swap(snapshot->label_fanout_stats);
	};
	auto collect_degree_stats = [&](const GqlCsrArray<uint64_t> &offsets, const GqlCsrEdgeLabels &labels,
	                                bool outgoing) {
		for (idx_t vertex = 0; vertex + 1 < offsets.size(); vertex++) {
			touched_labels.clear();
			for (idx_t edge = offsets[vertex]; edge < offsets[vertex + 1]; edge++) {
				auto label_id = labels[edge];
				if (label_degrees[label_id]++ == 0) {
					touched_labels.push_back(label_id);
				}
			}
			for (const auto label_id : touched_labels) {
				auto degree = label_degrees[label_id];
				auto &stats = snapshot->edge_label_stats[label_id];
				if (outgoing) {
					stats.outgoing_vertex_count++;
					stats.max_outgoing_degree = MaxValue<uint64_t>(stats.max_outgoing_degree, degree);
					stats.outgoing_degree_squares += static_cast<double>(degree) * static_cast<double>(degree);
				} else {
					stats.incoming_vertex_count++;
					stats.max_incoming_degree = MaxValue<uint64_t>(stats.max_incoming_degree, degree);
					stats.incoming_degree_squares += static_cast<double>(degree) * static_cast<double>(degree);
				}
				if (snapshot->has_label_fanout_stats) {
					auto start = snapshot->vertex_label_offsets[vertex];
					auto end = snapshot->vertex_label_offsets[vertex + 1];
					if (end - start > LABEL_FANOUT_LABELS_PER_VERTEX) {
						discard_label_fanout();
					} else {
						for (auto position = start; position < end; position++) {
							auto key = GqlCsrLabelFanoutKey(snapshot->vertex_label_ids[position], label_id);
							auto entry = snapshot->label_fanout_stats.find(key);
							if (entry == snapshot->label_fanout_stats.end()) {
								if (snapshot->label_fanout_stats.size() >= LABEL_FANOUT_PAIRS) {
									discard_label_fanout();
									break;
								}
								entry = snapshot->label_fanout_stats.emplace(key, GqlCsrLabelFanoutStats()).first;
							}
							(outgoing ? entry->second.outgoing_edges : entry->second.incoming_edges) += degree;
							(outgoing ? entry->second.outgoing_vertices : entry->second.incoming_vertices)++;
						}
					}
				}
				label_degrees[label_id] = 0;
			}
		}
	};
	if (build_edge_stats) {
		collect_degree_stats(snapshot->outgoing_offsets, snapshot->outgoing_label_ids, true);
		collect_degree_stats(snapshot->incoming_offsets, snapshot->incoming_label_ids, false);
	}
	idx_t endpoint_workspace_bytes = 0;
	if (capabilities & GQL_CSR_ENDPOINT_STATS) {
		snapshot->endpoint_statistics = GqlCollectEndpointStatistics(
		    context, *snapshot, snapshot->endpoint_statistics_status, endpoint_workspace_bytes);
		if (!snapshot->endpoint_statistics) {
			// Capabilities describe available resources, not attempted analysis.
			snapshot->capabilities &= ~GQL_CSR_ENDPOINT_STATS;
		}
	}

	// Pages hold a second copy until each array is freed, so nothing else should be live by then.
	const auto cursor_bytes = (outgoing_cursor.capacity() + incoming_cursor.capacity()) * sizeof(uint64_t);
	vector<uint64_t>().swap(outgoing_cursor);
	vector<uint64_t>().swap(incoming_cursor);
	unordered_map<uint64_t, idx_t>().swap(snapshot->ordinal_by_id);
	if (partitioned_managed) {
		BuildTypedCsrSlices(context, *snapshot);
	}
	snapshot->Freeze(buffers);
	snapshot->topology_bytes =
	    snapshot->outgoing_offsets.AllocatedBytes() + snapshot->outgoing_neighbors.AllocatedBytes() +
	    snapshot->incoming_offsets.AllocatedBytes() + snapshot->incoming_neighbors.AllocatedBytes() +
	    snapshot->outgoing_degrees.AllocatedBytes();
	snapshot->identity_bytes = snapshot->vertex_ids.AllocatedBytes() + snapshot->vertex_row_ids.AllocatedBytes() +
	                           snapshot->outgoing_edge_ids.AllocatedBytes() +
	                           snapshot->incoming_edge_ids.AllocatedBytes();
	snapshot->label_bytes =
	    snapshot->vertex_label_offsets.AllocatedBytes() + snapshot->vertex_label_ids.AllocatedBytes() +
	    snapshot->vertex_label_posting_offsets.capacity() * sizeof(uint64_t) +
	    snapshot->vertex_label_postings.AllocatedBytes() + snapshot->outgoing_label_ids.AllocatedBytes() +
	    snapshot->incoming_label_ids.AllocatedBytes() + LabelDictionaryStorageBytes(snapshot->label_ids);
	snapshot->auxiliary_bytes =
	    snapshot->weight_property.capacity() +
	    (snapshot->outgoing_weights.capacity() + snapshot->incoming_weights.capacity()) * sizeof(double) +
	    sizeof(GqlCsrSnapshot) + HashContainerStorageBytes(snapshot->ordinal_by_id) +
	    snapshot->vertex_ordinal_by_row_id.AllocatedBytes() + snapshot->source_catalog.capacity() +
	    snapshot->vertex_table_key.capacity() + snapshot->edge_table_key.capacity() +
	    snapshot->edge_label_stats.capacity() * sizeof(GqlCsrEdgeLabelStats);
	snapshot->auxiliary_bytes += HashContainerStorageBytes(snapshot->source_write_generations);
	snapshot->auxiliary_bytes += HashContainerStorageBytes(snapshot->label_fanout_stats);
	snapshot->auxiliary_bytes += snapshot->endpoint_statistics_status.capacity();
	snapshot->auxiliary_bytes += snapshot->vertex_catalog_name.capacity() + snapshot->vertex_schema_name.capacity() +
	                             snapshot->vertex_table_name.capacity() + snapshot->edge_catalog_name.capacity() +
	                             snapshot->edge_schema_name.capacity() + snapshot->edge_table_name.capacity();
	if (snapshot->endpoint_statistics)
		snapshot->auxiliary_bytes += snapshot->endpoint_statistics->AllocatedBytes();
	for (const auto &source : snapshot->source_write_generations) {
		snapshot->auxiliary_bytes += source.first.capacity();
	}
	snapshot->build_auxiliary_bytes =
	    endpoint_workspace_bytes + transient_vertex_id_bytes + cursor_bytes + HashContainerStorageBytes(edge_ids) +
	    label_degrees.capacity() * sizeof(uint64_t) + touched_labels.capacity() * sizeof(uint32_t);
	snapshot->memory_bytes =
	    snapshot->topology_bytes + snapshot->identity_bytes + snapshot->label_bytes + snapshot->auxiliary_bytes;
	const auto weight_bytes =
	    (snapshot->outgoing_weights.capacity() + snapshot->incoming_weights.capacity()) * sizeof(double);
	snapshot->heap_memory.Grow(context, weight_bytes, purpose);
	snapshot->memory_bytes += snapshot->heap_memory.Bytes() - weight_bytes;
	connection.Commit();
	snapshot->ReleasePages();
	Connection validation_connection(*context.db);
	auto current_graph = ReadGraphVersion(validation_connection, graph_name);
	// Inserts that raced construction are the delta's to follow, and generations catch the rest.
	if (!snapshot->supports_delta && !SameGraphVersion(graph, current_graph)) {
		throw InvalidInputException("Graph '%s' changed while its CSR snapshot was being built; retry the operation",
		                            graph_name);
	}
	return snapshot;
}

static bool CsrSnapshotSourcesAreCurrent(ClientContext &context, const GqlCsrSnapshot &snapshot) {
	for (const auto &source : snapshot.source_write_generations) {
		if (source.second != ReadCsrTableWriteGeneration(context, source.first)) {
			return false;
		}
	}

	return snapshot.write_generation == ReadCsrWriteGeneration(context) &&
	       snapshot.vertex_write_generation == ReadCsrTableWriteGeneration(context, snapshot.vertex_table_key) &&
	       snapshot.edge_write_generation == ReadCsrTableWriteGeneration(context, snapshot.edge_table_key);
}

static bool CsrSnapshotIsCurrent(ClientContext &context, const GqlCsrSnapshot &snapshot, const GraphVersion &graph) {
	return CsrSnapshotSourcesAreCurrent(context, snapshot) && snapshot.graph_id == graph.graph_id &&
	       snapshot.graph_version == graph.graph_version && snapshot.has_source_snapshot == graph.has_source_snapshot &&
	       (!snapshot.has_source_snapshot || (snapshot.source_snapshot_id == graph.source_snapshot_id &&
	                                          StringUtil::CIEquals(snapshot.source_catalog, graph.source_catalog)));
}

// Whether every change since the build can be followed by a delta (inserts for wide graphs;
// inserts, property updates, and deletes via tombstones for partitioned managed graphs).
static bool CsrSnapshotCanCatchUp(ClientContext &context, const GqlCsrSnapshot &snapshot, const GraphVersion &graph) {
	if (!snapshot.supports_delta || snapshot.graph_id != graph.graph_id || graph.has_source_snapshot ||
	    snapshot.write_generation != ReadCsrWriteGeneration(context) ||
	    snapshot.vertex_destructive_generation !=
	        ReadCsrTableDestructiveGeneration(context, snapshot.vertex_table_key) ||
	    snapshot.edge_destructive_generation != ReadCsrTableDestructiveGeneration(context, snapshot.edge_table_key)) {
		return false;
	}
	if (snapshot.partitioned_managed) {
		for (const auto &source : snapshot.source_topology_update_generations) {
			if (source.second != ReadCsrTableTopologyUpdateGeneration(context, source.first)) {
				return false;
			}
		}
		return true;
	}
	for (const auto &source : snapshot.source_destructive_generations) {
		if (source.second != ReadCsrTableDestructiveGeneration(context, source.first)) {
			return false;
		}
	}
	return true;
}

static shared_ptr<GqlCsrSnapshot>
FindPreparedTableSnapshotLocked(ClientContext &context, GqlDerivedGraphStorageState &storage, const GraphVersion &graph,
                                GqlCsrCapabilities required_capabilities, const string &weight_property = string()) {
	auto entry = storage.snapshots.find(graph.graph_id);
	if (entry == storage.snapshots.end()) {
		return nullptr;
	}
	auto &snapshots = entry->second;
	snapshots.erase(std::remove_if(snapshots.begin(), snapshots.end(),
	                               [&](const shared_ptr<GqlCsrSnapshot> &snapshot) {
		                               return !CsrSnapshotIsCurrent(context, *snapshot, graph) &&
		                                      !CsrSnapshotCanCatchUp(context, *snapshot, graph);
	                               }),
	                snapshots.end());
	shared_ptr<GqlCsrSnapshot> best;
	for (const auto &snapshot : snapshots) {
		if (snapshot->weight_property != weight_property ||
		    !CsrHasCapabilities(snapshot->capabilities, required_capabilities) ||
		    !CsrSnapshotIsCurrent(context, *snapshot, graph)) {
			continue;
		}
		if (!best || snapshot->memory_bytes < best->memory_bytes) {
			best = snapshot;
		}
	}
	if (snapshots.empty()) {
		storage.snapshots.erase(entry);
	}
	if (best) {
		best->last_access_seq.store(storage.access_clock.fetch_add(1, std::memory_order_relaxed) + 1,
		                            std::memory_order_relaxed);
	}
	return best;
}

static shared_ptr<GqlCsrSnapshot> GetPreparedTableSnapshot(ClientContext &context, const string &graph_name,
                                                           GqlDerivedGraphStorageState &storage,
                                                           GqlCsrCapabilities required_capabilities,
                                                           const string &weight_property = string()) {
	// A cached binding implies a managed graph, which has no source snapshot.
	GraphVersion graph;
	if (!GqlTryGetCachedGraphVersion(context, graph_name, graph.graph_id, graph.graph_version)) {
		Connection connection(*context.db);
		graph = ReadGraphVersion(connection, graph_name);
	}
	lock_guard<mutex> guard(storage.lock);
	auto snapshot = FindPreparedTableSnapshotLocked(context, storage, graph, required_capabilities, weight_property);
	if (snapshot) {
		return snapshot;
	}
	throw InvalidInputException("CSR for table-backed graph '%s' has not been built in this database instance; "
	                            "run CALL gql_build_csr('%s') first",
	                            graph_name, graph_name);
}

static shared_ptr<GqlCsrSnapshot> PublishTableSnapshot(GqlDerivedGraphStorageState &storage,
                                                       shared_ptr<GqlCsrSnapshot> snapshot,
                                                       idx_t memory_budget_bytes = NumericLimits<idx_t>::Maximum()) {
	lock_guard<mutex> guard(storage.lock);
	auto &snapshots = storage.snapshots[snapshot->graph_id];
	auto same_generations = [&](const GqlCsrSnapshot &entry) {
		return entry.graph_version == snapshot->graph_version &&
		       entry.has_source_snapshot == snapshot->has_source_snapshot &&
		       (!entry.has_source_snapshot || (entry.source_snapshot_id == snapshot->source_snapshot_id &&
		                                       StringUtil::CIEquals(entry.source_catalog, snapshot->source_catalog))) &&
		       entry.write_generation == snapshot->write_generation &&
		       entry.vertex_write_generation == snapshot->vertex_write_generation &&
		       entry.edge_write_generation == snapshot->edge_write_generation &&
		       entry.source_write_generations == snapshot->source_write_generations;
	};
	snapshots.erase(std::remove_if(snapshots.begin(), snapshots.end(),
	                               [&](const shared_ptr<GqlCsrSnapshot> &entry) {
		                               // A snapshot a delta can still follow stays until a full one replaces it.
		                               const bool can_catch_up =
		                                   entry->supports_delta &&
		                                   entry->write_generation == snapshot->write_generation &&
		                                   entry->vertex_destructive_generation ==
		                                       snapshot->vertex_destructive_generation &&
		                                   entry->edge_destructive_generation == snapshot->edge_destructive_generation;
		                               return (!can_catch_up && !same_generations(*entry)) ||
		                                      (entry->weight_property == snapshot->weight_property &&
		                                       CsrHasCapabilities(snapshot->capabilities, entry->capabilities));
	                               }),
	                snapshots.end());
	storage.build_count++;
	shared_ptr<GqlCsrSnapshot> best;
	for (const auto &entry : snapshots) {
		if (entry->weight_property == snapshot->weight_property && same_generations(*entry) &&
		    CsrHasCapabilities(entry->capabilities, snapshot->capabilities) &&
		    (!best || entry->memory_bytes < best->memory_bytes)) {
			best = entry;
		}
	}
	if (best) {
		best->last_access_seq.store(storage.access_clock.fetch_add(1, std::memory_order_relaxed) + 1,
		                            std::memory_order_relaxed);
		EvictColdSnapshotsLocked(storage, memory_budget_bytes, best.get());
		return best;
	}
	snapshot->last_access_seq.store(storage.access_clock.fetch_add(1, std::memory_order_relaxed) + 1,
	                                std::memory_order_relaxed);
	snapshots.push_back(snapshot);
	EvictColdSnapshotsLocked(storage, memory_budget_bytes, snapshot.get());
	return snapshot;
}

static uint64_t ReadCsrBuildCount(GqlDerivedGraphStorageState &storage) {
	lock_guard<mutex> guard(storage.lock);
	return storage.build_count;
}

uint64_t GqlCsrBuildCount(ClientContext &context) {
	return ReadCsrBuildCount(*GetDerivedGraphStorageState(context));
}

static constexpr uint32_t GQL_CSR_FORMAT_VERSION = 6;
//! The same without rows between pages.
static constexpr uint32_t GQL_CSR_DENSE_FORMAT_VERSION = 5;
//! Pages saved per vector of csr_pages, and the array that the empty rows between them belong to.
static constexpr idx_t GQL_CSR_VECTOR_PAGES = 32;
static constexpr uint32_t GQL_CSR_NO_ARRAY = NumericLimits<uint32_t>::Maximum();

class TableCsrPageSource : public GqlCsrPageSource {
public:
	TableCsrPageSource(DatabaseInstance &database_p, uint64_t snapshot_id_p)
	    : database(database_p), snapshot_id(snapshot_id_p) {
	}

	// SQL would decode a vector of up to 2048 pages to read one, so this fetches the row itself.
	void Read(idx_t array_id, idx_t page, data_ptr_t target, idx_t bytes) override {
		Connection connection(database);
		connection.BeginTransaction();
		auto &context = *connection.context;
		auto &manager = DatabaseManager::Get(context);
		auto &catalog = Catalog::GetCatalog(context, manager.GetDefaultDatabase());
		auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier("gql_internal"),
		                              Identifier("csr_pages"), OnEntryNotFound::THROW_EXCEPTION);
		auto &table = entry->Cast<DuckTableEntry>();
		DataChunk chunk;
		chunk.Initialize(Allocator::Get(context),
		                 {LogicalType::UBIGINT, LogicalType::UINTEGER, LogicalType::UINTEGER, LogicalType::BLOB});
		vector<StorageIndex> columns;
		for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
			columns.push_back(table.GetStorageIndex(ColumnIndex(column)));
		}
		auto fetch = [&](bool find_rows) {
			auto row_id = FindRow(connection, array_id, page, find_rows);
			ColumnFetchState fetch_state;
			Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(&row_id), 1);
			chunk.Reset();
			table.GetStorage().Fetch(DuckTransaction::Get(context, table.catalog), chunk, columns, row_ids, 1,
			                         fetch_state);
			return chunk.size() == 1 && chunk.GetValue(0, 0).GetValue<uint64_t>() == snapshot_id &&
			       chunk.GetValue(1, 0).GetValue<uint32_t>() == array_id &&
			       chunk.GetValue(2, 0).GetValue<uint32_t>() == page;
		};
		// A checkpoint moves rows once those before them are deleted, as when another graph's CSR is replaced.
		if (!fetch(false) && !fetch(true)) {
			throw InvalidInputException("The saved GQL CSR was replaced while being read; retry the operation");
		}
		const auto data = chunk.GetValue(3, 0);
		const auto &value = StringValue::Get(data);
		if (value.size() != bytes) {
			throw InvalidInputException("A saved GQL CSR page has the wrong size");
		}
		memcpy(target, value.data(), bytes);
		connection.Commit();
	}

private:
	row_t FindRow(Connection &connection, idx_t array_id, idx_t page, bool find_rows) {
		lock_guard<mutex> guard(lock);
		if (rows.empty() || find_rows) {
			rows.clear();
			auto result =
			    GqlQuery(connection, "SELECT array_id, page, rowid FROM gql_internal.csr_pages WHERE snapshot_id = " +
			                             to_string(snapshot_id) + " AND array_id <> " + to_string(GQL_CSR_NO_ARRAY));
			for (idx_t row = 0; row < result->RowCount(); row++) {
				const auto array = result->GetValue(0, row).GetValue<uint32_t>();
				const auto number = result->GetValue(1, row).GetValue<uint32_t>();
				if (rows.size() <= array) {
					rows.resize(array + 1);
				}
				if (rows[array].size() <= number) {
					rows[array].resize(number + 1);
				}
				rows[array][number] = result->GetValue(2, row).GetValue<int64_t>();
			}
		}
		if (array_id >= rows.size() || page >= rows[array_id].size()) {
			throw InvalidInputException("The saved GQL CSR was replaced while being read; retry the operation");
		}
		return rows[array_id][page];
	}

	DatabaseInstance &database;
	uint64_t snapshot_id;
	mutex lock;
	vector<vector<row_t>> rows;
};

// Everything but generations, which belong to this process, and endpoint statistics.
static void WriteCsrMetadata(GqlCsrWriter &writer, const GqlCsrSnapshot &snapshot) {
	writer.Write<uint32_t>(GQL_CSR_FORMAT_VERSION);
	writer.Write<uint32_t>(GQL_CSR_FULL);
	for (const auto value :
	     {snapshot.graph_id, snapshot.graph_version, snapshot.schema_version, snapshot.vertex_row_watermark,
	      snapshot.edge_row_watermark, uint64_t(snapshot.edge_count)}) {
		writer.Write<uint64_t>(value);
	}
	for (const auto flag : {snapshot.dense_vertex_ids, snapshot.vertex_ids_match_rowids, snapshot.has_vertex_row_ids,
	                        snapshot.edge_ids_match_rowids, snapshot.has_edge_row_ids, snapshot.edge_labels_single,
	                        snapshot.has_label_fanout_stats, snapshot.partitioned_managed,
	                        snapshot.vertex_partitions_disjoint, snapshot.edge_partitions_disjoint}) {
		writer.Write<bool>(flag);
	}
	for (const auto *text : {&snapshot.vertex_table_key, &snapshot.edge_table_key, &snapshot.vertex_catalog_name,
	                         &snapshot.vertex_schema_name, &snapshot.vertex_table_name, &snapshot.edge_catalog_name,
	                         &snapshot.edge_schema_name, &snapshot.edge_table_name}) {
		writer.WriteString(*text);
	}
	writer.Write<idx_t>(snapshot.label_ids.size());
	for (const auto &label : snapshot.label_ids) {
		writer.WriteString(label.first);
		writer.Write<uint32_t>(label.second);
	}
	writer.WriteBytes(snapshot.edge_label_stats.data(),
	                  snapshot.edge_label_stats.size() * sizeof(GqlCsrEdgeLabelStats));
	writer.Write<idx_t>(snapshot.label_fanout_stats.size());
	for (const auto &entry : snapshot.label_fanout_stats) {
		writer.Write<uint64_t>(entry.first);
		writer.Write<GqlCsrLabelFanoutStats>(entry.second);
	}
	writer.WriteBytes(snapshot.vertex_label_posting_offsets.data(),
	                  snapshot.vertex_label_posting_offsets.size() * sizeof(uint64_t));
	for (const auto bytes : {snapshot.topology_bytes, snapshot.identity_bytes, snapshot.label_bytes,
	                         snapshot.auxiliary_bytes, snapshot.memory_bytes}) {
		writer.Write<idx_t>(bytes);
	}
	auto write_partitions = [&](const vector<GqlCsrPartitionMapping> &parts) {
		writer.Write<idx_t>(parts.size());
		for (const auto &p : parts) {
			writer.Write<uint64_t>(p.element_table_id);
			writer.WriteString(p.catalog_name);
			writer.WriteString(p.schema_name);
			writer.WriteString(p.table_name);
			writer.WriteString(p.key_column);
			writer.WriteString(p.source_column);
			writer.WriteString(p.target_column);
			writer.Write<uint64_t>(p.min_id);
			writer.Write<uint64_t>(p.max_id);
			writer.Write<uint64_t>(p.row_count);
			writer.Write<uint64_t>(p.row_watermark);
			writer.Write<uint64_t>(p.base_ordinal);
			writer.Write<bool>(p.ids_match_rowids);
			writer.Write<idx_t>(p.static_labels.size());
			for (const auto &lbl : p.static_labels) {
				writer.WriteString(lbl);
			}
			writer.Write<idx_t>(p.static_label_ids.size());
			for (const auto lid : p.static_label_ids) {
				writer.Write<uint32_t>(lid);
			}
			writer.Write<uint64_t>(p.source_table_id);
			writer.Write<uint64_t>(p.target_table_id);
		}
	};
	write_partitions(snapshot.vertex_partitions);
	write_partitions(snapshot.edge_partitions);
	auto write_noncontig = [&](const unordered_map<uint64_t, pair<uint32_t, uint64_t>> &entries) {
		writer.Write<idx_t>(entries.size());
		for (const auto &e : entries) {
			writer.Write<uint64_t>(e.first);
			writer.Write<uint32_t>(e.second.first);
			writer.Write<uint64_t>(e.second.second);
		}
	};
	write_noncontig(snapshot.noncontiguous_vertex_row_ids);
	write_noncontig(snapshot.noncontiguous_edge_row_ids);
}

static bool ReadCsrMetadata(GqlCsrReader &reader, GqlCsrSnapshot &snapshot) {
	const auto version = reader.Read<uint32_t>();
	if (version != GQL_CSR_FORMAT_VERSION && version != GQL_CSR_DENSE_FORMAT_VERSION) {
		return false;
	}
	snapshot.capabilities = reader.Read<uint32_t>();
	for (auto *value : {&snapshot.graph_id, &snapshot.graph_version, &snapshot.schema_version,
	                    &snapshot.vertex_row_watermark, &snapshot.edge_row_watermark}) {
		*value = reader.Read<uint64_t>();
	}
	snapshot.edge_count = NumericCast<idx_t>(reader.Read<uint64_t>());
	for (auto *flag : {&snapshot.dense_vertex_ids, &snapshot.vertex_ids_match_rowids, &snapshot.has_vertex_row_ids,
	                   &snapshot.edge_ids_match_rowids, &snapshot.has_edge_row_ids, &snapshot.edge_labels_single,
	                   &snapshot.has_label_fanout_stats, &snapshot.partitioned_managed,
	                   &snapshot.vertex_partitions_disjoint, &snapshot.edge_partitions_disjoint}) {
		*flag = reader.Read<bool>();
	}
	for (auto *text : {&snapshot.vertex_table_key, &snapshot.edge_table_key, &snapshot.vertex_catalog_name,
	                   &snapshot.vertex_schema_name, &snapshot.vertex_table_name, &snapshot.edge_catalog_name,
	                   &snapshot.edge_schema_name, &snapshot.edge_table_name}) {
		*text = reader.ReadString();
	}
	const auto label_count = reader.Read<idx_t>();
	for (idx_t index = 0; index < label_count; index++) {
		auto name = reader.ReadString();
		snapshot.label_ids.emplace(std::move(name), reader.Read<uint32_t>());
	}
	snapshot.edge_label_stats.resize(reader.ReadSize() / sizeof(GqlCsrEdgeLabelStats));
	reader.ReadInto(snapshot.edge_label_stats.data(), snapshot.edge_label_stats.size() * sizeof(GqlCsrEdgeLabelStats));
	const auto fanout_count = reader.Read<idx_t>();
	for (idx_t index = 0; index < fanout_count; index++) {
		const auto key = reader.Read<uint64_t>();
		snapshot.label_fanout_stats.emplace(key, reader.Read<GqlCsrLabelFanoutStats>());
	}
	snapshot.vertex_label_posting_offsets.resize(reader.ReadSize() / sizeof(uint64_t));
	reader.ReadInto(snapshot.vertex_label_posting_offsets.data(),
	                snapshot.vertex_label_posting_offsets.size() * sizeof(uint64_t));
	for (auto *bytes : {&snapshot.topology_bytes, &snapshot.identity_bytes, &snapshot.label_bytes,
	                    &snapshot.auxiliary_bytes, &snapshot.memory_bytes}) {
		*bytes = reader.Read<idx_t>();
	}
	auto read_partitions = [&](vector<GqlCsrPartitionMapping> &parts) {
		const auto count = reader.Read<idx_t>();
		parts.reserve(count);
		for (idx_t i = 0; i < count; i++) {
			GqlCsrPartitionMapping p;
			p.element_table_id = reader.Read<uint64_t>();
			p.catalog_name = reader.ReadString();
			p.schema_name = reader.ReadString();
			p.table_name = reader.ReadString();
			p.key_column = reader.ReadString();
			p.source_column = reader.ReadString();
			p.target_column = reader.ReadString();
			p.min_id = reader.Read<uint64_t>();
			p.max_id = reader.Read<uint64_t>();
			p.row_count = reader.Read<uint64_t>();
			p.row_watermark = reader.Read<uint64_t>();
			p.base_ordinal = reader.Read<uint64_t>();
			p.ids_match_rowids = reader.Read<bool>();
			const auto lbl_count = reader.Read<idx_t>();
			p.static_labels.reserve(lbl_count);
			for (idx_t j = 0; j < lbl_count; j++) {
				p.static_labels.push_back(reader.ReadString());
			}
			const auto lid_count = reader.Read<idx_t>();
			p.static_label_ids.reserve(lid_count);
			for (idx_t j = 0; j < lid_count; j++) {
				p.static_label_ids.push_back(reader.Read<uint32_t>());
			}
			p.source_table_id = reader.Read<uint64_t>();
			p.target_table_id = reader.Read<uint64_t>();
			parts.push_back(std::move(p));
		}
	};
	read_partitions(snapshot.vertex_partitions);
	read_partitions(snapshot.edge_partitions);
	auto read_noncontig = [&](unordered_map<uint64_t, pair<uint32_t, uint64_t>> &entries) {
		const auto count = reader.Read<idx_t>();
		entries.reserve(count);
		for (idx_t i = 0; i < count; i++) {
			const auto id = reader.Read<uint64_t>();
			const auto pidx = reader.Read<uint32_t>();
			const auto rid = reader.Read<uint64_t>();
			entries.emplace(id, make_pair(pidx, rid));
		}
	};
	read_noncontig(snapshot.noncontiguous_vertex_row_ids);
	read_noncontig(snapshot.noncontiguous_edge_row_ids);
	return true;
}

static bool CsrHasDestructiveWritesSinceBuild(ClientContext &context, const GqlCsrSnapshot &snapshot) {
	if (snapshot.write_generation != ReadCsrWriteGeneration(context) ||
	    snapshot.vertex_destructive_generation !=
	        ReadCsrTableDestructiveGeneration(context, snapshot.vertex_table_key) ||
	    snapshot.edge_destructive_generation != ReadCsrTableDestructiveGeneration(context, snapshot.edge_table_key)) {
		return true;
	}
	for (const auto &source : snapshot.source_destructive_generations) {
		if (source.second != ReadCsrTableDestructiveGeneration(context, source.first)) {
			return true;
		}
	}
	return false;
}

// Appenders, since prepared writes count as writes to every graph.
//
// Pages are committed a few at a time, because a commit takes the memory of up to a vector of rows, which is 512MB of
// pages. A CSR can be found once its row in csr_snapshots is there, which comes last. Pages without such a row are
// left from a save that failed, and the next one deletes them. No two saves run at a time, so it cannot mistake
// another's pages for those.
//
// DuckDB checkpoints csr_pages a vector of rows at a time and keeps all of their bytes in memory, and a database whose
// checkpoint runs out of memory has to be reopened. Empty rows after each page keep a vector to 32 pages, or 8MB.
static void SaveCsrSnapshot(ClientContext &context, const GqlCsrSnapshot &snapshot) {
	auto storage = GetDerivedGraphStorageState(context);
	lock_guard<mutex> save_guard(storage->save_lock);
	Connection connection(*context.db);
	const auto snapshot_id =
	    GqlQuery(connection, "SELECT coalesce(max(snapshot_id), 0)::UBIGINT + 1 FROM gql_internal.csr_snapshots")
	        ->GetValue(0, 0)
	        .GetValue<uint64_t>();
	const auto graph = to_string(snapshot.graph_id);
	{
		auto state = GetCsrGenerationState(context);
		lock_guard<mutex> guard(state->lock);
		state->saved_csr_known = true;
		state->saved_csr_exists = true;
	}
	connection.BeginTransaction();
	GqlQuery(connection, "DELETE FROM gql_internal.csr_pages WHERE snapshot_id IN (SELECT snapshot_id FROM "
	                     "gql_internal.csr_snapshots WHERE graph_id = " +
	                         graph + ") OR snapshot_id NOT IN (SELECT snapshot_id FROM gql_internal.csr_snapshots)");
	GqlQuery(connection, "DELETE FROM gql_internal.csr_snapshots WHERE graph_id = " + graph);
	connection.Commit();
	connection.BeginTransaction();
	{
		Appender pages(connection, "gql_internal", "csr_pages");
		GqlCsrWriter writer;
		idx_t uncommitted = 0;
		writer.write_page = [&](idx_t array_id, idx_t page, const_data_ptr_t bytes) {
			pages.BeginRow();
			pages.Append<uint64_t>(snapshot_id);
			pages.Append<uint32_t>(NumericCast<uint32_t>(array_id));
			pages.Append<uint32_t>(NumericCast<uint32_t>(page));
			pages.Append<Value>(Value::BLOB(bytes, GqlCsrPages::PAGE_BYTES));
			pages.EndRow();
			for (idx_t row = 1; row < STANDARD_VECTOR_SIZE / GQL_CSR_VECTOR_PAGES; row++) {
				pages.BeginRow();
				pages.Append<uint64_t>(snapshot_id);
				pages.Append<uint32_t>(GQL_CSR_NO_ARRAY);
				pages.Append<uint32_t>(0);
				pages.Append<Value>(Value::BLOB(const_data_ptr_cast(""), 0));
				pages.EndRow();
			}
			static constexpr idx_t COMMIT_PAGES = 128;
			if (++uncommitted == COMMIT_PAGES) {
				pages.Flush();
				connection.Commit();
				connection.BeginTransaction();
				uncommitted = 0;
			}
		};
		WriteCsrMetadata(writer, snapshot);
		snapshot.SaveArrays(writer);
		pages.Close();
		Appender snapshots(connection, "gql_internal", "csr_snapshots");
		snapshots.BeginRow();
		snapshots.Append<uint64_t>(snapshot_id);
		snapshots.Append<uint64_t>(snapshot.graph_id);
		snapshots.Append<Value>(Value::BLOB(const_data_ptr_cast(writer.data.data()), writer.data.size()));
		snapshots.EndRow();
		snapshots.Close();
	}
	connection.Commit();
	// A delete planned during the save found nothing to drop yet.
	if (CsrHasDestructiveWritesSinceBuild(context, snapshot)) {
		DropSavedCsrs(context);
	}
}

//! Builds the slices of a saved CSR, which reads all of it, if there is room for that. Queries read only the pages
//! they need of a CSR without slices, or use none of it.
static void LoadTypedCsrSlices(ClientContext &context, GqlCsrSnapshot &snapshot) {
	{
		GqlMemoryReservation probe;
		// Slices stay in memory, so they follow the same limit as reading the CSR they replace.
		if (!GqlCsrFitsMemory(context, snapshot) || !probe.TryGrow(context, snapshot.memory_bytes)) {
			return;
		}
	}
	try {
		BuildTypedCsrSlices(context, snapshot);
	} catch (const OutOfMemoryException &) {
		DropTypedCsrSlices(snapshot);
	}
	// The slices are a copy, so what they were made from can leave memory again.
	snapshot.ReleasePages();
}

static shared_ptr<GqlCsrSnapshot> TryLoadSavedSnapshot(ClientContext &context, uint64_t graph_id,
                                                       GqlDerivedGraphStorageState &storage) {
	const auto generation = GqlDatabaseWriteGeneration(context);
	{
		lock_guard<mutex> guard(storage.lock);
		auto entry = storage.no_saved_csr_at.find(graph_id);
		if (entry != storage.no_saved_csr_at.end() && entry->second == generation) {
			return nullptr;
		}
	}
	auto snapshot = make_shared_ptr<GqlCsrSnapshot>();
	try {
		Connection connection(*context.db);
		auto saved =
		    GqlQuery(connection, "SELECT snapshot_id, metadata FROM gql_internal.csr_snapshots WHERE graph_id = " +
		                             to_string(graph_id));
		bool loaded = false;
		if (saved->RowCount() == 1) {
			auto metadata = saved->GetValue(1, 0);
			const auto &data = StringValue::Get(metadata);
			GqlCsrReader reader(
			    data, BufferManager::GetBufferManager(context),
			    make_shared_ptr<TableCsrPageSource>(*context.db, saved->GetValue(0, 0).GetValue<uint64_t>()));
			loaded = ReadCsrMetadata(reader, *snapshot) && snapshot->graph_id == graph_id &&
			         snapshot->schema_version == ReadCsrSchemaVersion(connection, graph_id);
			if (loaded) {
				snapshot->LoadArrays(reader);
			}
		}
		if (!loaded) {
			lock_guard<mutex> guard(storage.lock);
			storage.no_saved_csr_at[graph_id] = generation;
			return nullptr;
		}
	} catch (const CatalogException &) {
		// A database from before saved CSRs.
		return nullptr;
	} catch (const InvalidInputException &) {
		return nullptr;
	}
	// The catalog is named after the file, which may have been renamed since.
	auto &manager = DatabaseManager::Get(context);
	const auto catalog_name = manager.GetDefaultDatabase().GetIdentifierName();
	if (snapshot->partitioned_managed) {
		for (auto &vp : snapshot->vertex_partitions) {
			vp.catalog_name = catalog_name;
			auto key = CsrTableKey(vp.catalog_name, vp.schema_name, vp.table_name);
			snapshot->source_write_generations.emplace(key, ReadCsrTableWriteGeneration(context, key));
			snapshot->source_destructive_generations.emplace(key, ReadCsrTableDestructiveGeneration(context, key));
			snapshot->source_topology_update_generations.emplace(key,
			                                                     ReadCsrTableTopologyUpdateGeneration(context, key));
		}
		for (auto &ep : snapshot->edge_partitions) {
			ep.catalog_name = catalog_name;
			auto key = CsrTableKey(ep.catalog_name, ep.schema_name, ep.table_name);
			snapshot->source_write_generations.emplace(key, ReadCsrTableWriteGeneration(context, key));
			snapshot->source_destructive_generations.emplace(key, ReadCsrTableDestructiveGeneration(context, key));
			snapshot->source_topology_update_generations.emplace(key,
			                                                     ReadCsrTableTopologyUpdateGeneration(context, key));
		}
		LoadTypedCsrSlices(context, *snapshot);
	} else {
		snapshot->vertex_catalog_name = catalog_name;
		snapshot->edge_catalog_name = catalog_name;
		snapshot->vertex_table_key =
		    CsrTableKey(catalog_name, snapshot->vertex_schema_name, snapshot->vertex_table_name);
		snapshot->edge_table_key = CsrTableKey(catalog_name, snapshot->edge_schema_name, snapshot->edge_table_name);
	}
	snapshot->supports_delta = true;
	snapshot->loaded_from_disk = true;
	snapshot->write_generation = ReadCsrWriteGeneration(context);
	snapshot->vertex_write_generation = ReadCsrTableWriteGeneration(context, snapshot->vertex_table_key);
	snapshot->edge_write_generation = ReadCsrTableWriteGeneration(context, snapshot->edge_table_key);
	snapshot->vertex_destructive_generation = ReadCsrTableDestructiveGeneration(context, snapshot->vertex_table_key);
	snapshot->edge_destructive_generation = ReadCsrTableDestructiveGeneration(context, snapshot->edge_table_key);
	// Nothing says the tables are as they were, so the first read checks them.
	snapshot->synced_generation = NumericLimits<uint64_t>::Maximum();
	lock_guard<mutex> guard(storage.lock);
	auto &snapshots = storage.snapshots[graph_id];
	for (const auto &existing : snapshots) {
		if (existing->supports_delta) {
			return existing;
		}
	}
	snapshot->last_access_seq.store(storage.access_clock.fetch_add(1, std::memory_order_relaxed) + 1,
	                                std::memory_order_relaxed);
	snapshots.push_back(snapshot);
	EvictColdSnapshotsLocked(storage, CsrCacheMemoryBudget(context), snapshot.get());
	return snapshot;
}

struct GqlCsrLease {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
};

struct GqlCsrQueryLeases : ClientContextState {
	mutex lock;
	unordered_map<string, GqlCsrLease> leases;
	//! The MATCH being planned reads more of the CSR than fits in memory, so it is planned without one.
	atomic<bool> hidden_from_planner {false};

	void QueryEnd(ClientContext &context) override {
		hidden_from_planner = false;
		{
			lock_guard<mutex> guard(lock);
			leases.clear();
		}
		// Readers get a snapshot under the storage lock, so one held only by storage has no readers.
		auto storage = GetDerivedGraphStorageState(context);
		lock_guard<mutex> guard(storage->lock);
		for (const auto &graph : storage->snapshots) {
			for (const auto &snapshot : graph.second) {
				if (snapshot.use_count() == 1) {
					snapshot->ReleasePages();
				}
			}
		}
	}
};

// Builds and publishes one snapshot, unless another build of this graph is running, in
// which case it waits for that one. Returns whether it built. Callers look the result up,
// so that a write that raced construction invalidates it before anyone can lease it.
static bool BuildAndPublishTableSnapshot(ClientContext &context, GqlDerivedGraphStorageState &storage,
                                         uint64_t graph_id, const string &graph_name, GqlCsrCapabilities capabilities,
                                         const string &weight_property = string()) {
	{
		unique_lock<mutex> guard(storage.lock);
		if (storage.builds_in_progress.find(graph_id) != storage.builds_in_progress.end()) {
			storage.build_finished.wait(
			    guard, [&] { return storage.builds_in_progress.find(graph_id) == storage.builds_in_progress.end(); });
			return false;
		}
		storage.builds_in_progress.insert(graph_id);
	}
	try {
		PublishTableSnapshot(storage, BuildTableSnapshot(context, graph_name, capabilities, weight_property),
		                     CsrCacheMemoryBudget(context));
	} catch (...) {
		{
			lock_guard<mutex> guard(storage.lock);
			storage.builds_in_progress.erase(graph_id);
		}
		storage.build_finished.notify_all();
		throw;
	}
	{
		lock_guard<mutex> guard(storage.lock);
		storage.builds_in_progress.erase(graph_id);
	}
	storage.build_finished.notify_all();
	return true;
}

static idx_t CsrDeltaRowLimit(const GqlCsrSnapshot &snapshot) {
	return MaxValue<idx_t>(4096, snapshot.edge_count / 1024);
}

// Reads the rows past the watermarks. Every check that fails means rows a delta can't
// express, or that the table isn't laid out as assumed, and returns false for a rebuild.
// Comparing row counts covers anything the watermarks would miss: rows of a transaction
// that commits after one with higher row IDs, row IDs moved by a checkpoint, or a table
// replaced outside of this extension.
static bool ScanCsrDelta(ClientContext &context, const string &graph_name, const GqlCsrSnapshot &snapshot,
                         const shared_ptr<const GqlCsrDelta> &previous, shared_ptr<const GqlCsrDelta> &result) {
	GqlTableGraphBinding binding;
	if (!GqlTryLoadTableGraph(context, graph_name, binding)) {
		return false;
	}
	if (snapshot.partitioned_managed) {
		if (!binding.vertex.IsPartitionedManaged() || !binding.edge.IsPartitionedManaged() ||
		    binding.vertex.managed_partitions.size() != snapshot.vertex_partitions.size() ||
		    binding.edge.managed_partitions.size() != snapshot.edge_partitions.size()) {
			return false;
		}
		Connection connection(*context.db);
		connection.BeginTransaction();
		if (ReadCsrSchemaVersion(connection, snapshot.graph_id) != snapshot.schema_version) {
			connection.Rollback();
			return false;
		}
		const auto base_vertices = snapshot.vertex_ids.size();
		const bool force_check_all = snapshot.loaded_from_disk && !previous;
		auto get_part_watermark = [&](const GqlCsrPartitionMapping &pm) -> uint64_t {
			if (previous) {
				auto it = previous->partition_row_watermarks.find(pm.element_table_id);
				if (it != previous->partition_row_watermarks.end()) {
					return it->second;
				}
			}
			return pm.row_watermark;
		};
		auto get_part_known_rows = [&](const GqlCsrPartitionMapping &pm) -> uint64_t {
			if (previous) {
				auto it = previous->partition_row_counts.find(pm.element_table_id);
				if (it != previous->partition_row_counts.end()) {
					return it->second;
				}
			}
			return pm.row_count;
		};
		auto get_part_wgen = [&](const GqlCsrPartitionMapping &pm, const string &key) -> uint64_t {
			if (previous) {
				auto it = previous->partition_write_generations.find(pm.element_table_id);
				if (it != previous->partition_write_generations.end()) {
					return it->second;
				}
			}
			auto it = snapshot.source_write_generations.find(key);
			return it != snapshot.source_write_generations.end() ? it->second : 0;
		};
		auto get_part_dgen = [&](const GqlCsrPartitionMapping &pm, const string &key) -> uint64_t {
			if (previous) {
				auto it = previous->partition_destructive_generations.find(pm.element_table_id);
				if (it != previous->partition_destructive_generations.end()) {
					return it->second;
				}
			}
			auto it = snapshot.source_destructive_generations.find(key);
			return it != snapshot.source_destructive_generations.end() ? it->second : 0;
		};

		struct DirtyPart {
			idx_t part_idx;
			uint64_t total;
			uint64_t max_wm;
			uint64_t cur_wgen;
			uint64_t cur_dgen;
			bool destructive;
		};
		vector<DirtyPart> dirty_vparts;
		vector<DirtyPart> dirty_eparts;

		for (idx_t i = 0; i < snapshot.vertex_partitions.size(); i++) {
			const auto &vp = snapshot.vertex_partitions[i];
			const auto key = CsrTableKey(vp.catalog_name, vp.schema_name, vp.table_name);
			const auto cur_wgen = ReadCsrTableWriteGeneration(context, key);
			const auto cur_dgen = ReadCsrTableDestructiveGeneration(context, key);
			const auto cur_tgen = ReadCsrTableTopologyUpdateGeneration(context, key);
			auto tit = snapshot.source_topology_update_generations.find(key);
			if (tit != snapshot.source_topology_update_generations.end() && tit->second != cur_tgen) {
				connection.Rollback();
				return false;
			}
			const auto known_wgen = get_part_wgen(vp, key);
			const auto known_dgen = get_part_dgen(vp, key);
			if (!force_check_all && cur_wgen == known_wgen && cur_dgen == known_dgen) {
				continue;
			}
			auto qualified = GqlQuoteIdentifier(vp.catalog_name) + "." + GqlQuoteIdentifier(vp.schema_name) + "." +
			                 GqlQuoteIdentifier(vp.table_name);
			auto meta = GqlQuery(connection,
			                     "SELECT count(*)::UBIGINT, coalesce(max(rowid) + 1, 0)::UBIGINT FROM " + qualified);
			const auto total = meta->GetValue(0, 0).GetValue<uint64_t>();
			const auto max_wm = meta->GetValue(1, 0).GetValue<uint64_t>();
			const auto known = get_part_known_rows(vp);
			const auto wm = get_part_watermark(vp);
			const bool destructive = (cur_dgen != known_dgen) || (total < known) || (max_wm < wm);
			if (total != known || max_wm != wm || cur_wgen != known_wgen || cur_dgen != known_dgen) {
				dirty_vparts.push_back({i, total, max_wm, cur_wgen, cur_dgen, destructive});
			}
		}
		for (idx_t i = 0; i < snapshot.edge_partitions.size(); i++) {
			const auto &ep = snapshot.edge_partitions[i];
			const auto key = CsrTableKey(ep.catalog_name, ep.schema_name, ep.table_name);
			const auto cur_wgen = ReadCsrTableWriteGeneration(context, key);
			const auto cur_dgen = ReadCsrTableDestructiveGeneration(context, key);
			const auto cur_tgen = ReadCsrTableTopologyUpdateGeneration(context, key);
			auto tit = snapshot.source_topology_update_generations.find(key);
			if (tit != snapshot.source_topology_update_generations.end() && tit->second != cur_tgen) {
				connection.Rollback();
				return false;
			}
			const auto known_wgen = get_part_wgen(ep, key);
			const auto known_dgen = get_part_dgen(ep, key);
			if (!force_check_all && cur_wgen == known_wgen && cur_dgen == known_dgen) {
				continue;
			}
			auto qualified = GqlQuoteIdentifier(ep.catalog_name) + "." + GqlQuoteIdentifier(ep.schema_name) + "." +
			                 GqlQuoteIdentifier(ep.table_name);
			auto meta = GqlQuery(connection,
			                     "SELECT count(*)::UBIGINT, coalesce(max(rowid) + 1, 0)::UBIGINT FROM " + qualified);
			const auto total = meta->GetValue(0, 0).GetValue<uint64_t>();
			const auto max_wm = meta->GetValue(1, 0).GetValue<uint64_t>();
			const auto known = get_part_known_rows(ep);
			const auto wm = get_part_watermark(ep);
			const bool destructive = (cur_dgen != known_dgen) || (total < known) || (max_wm < wm);
			if (total != known || max_wm != wm || cur_wgen != known_wgen || cur_dgen != known_dgen) {
				dirty_eparts.push_back({i, total, max_wm, cur_wgen, cur_dgen, destructive});
			}
		}
		if (dirty_vparts.empty() && dirty_eparts.empty()) {
			connection.Commit();
			result = previous;
			return true;
		}
		auto delta = previous ? make_shared_ptr<GqlCsrDelta>(*previous) : make_shared_ptr<GqlCsrDelta>();
		auto append_new_vertex = [&](idx_t part_idx, const GqlCsrPartitionMapping &vp, uint64_t id,
		                             uint64_t row_id) -> bool {
			idx_t existing = 0;
			if (GqlTryGetCsrOrdinal(snapshot, id, existing) || delta->ordinal_by_id.count(id) > 0) {
				return false;
			}
			for (const auto lid : vp.static_label_ids) {
				if (lid + 1 >= snapshot.vertex_label_posting_offsets.size() ||
				    snapshot.vertex_label_posting_offsets[lid] == snapshot.vertex_label_posting_offsets[lid + 1]) {
					return false;
				}
				delta->vertex_ids_by_label[lid].push_back(id);
			}
			delta->ordinal_by_id.emplace(id, base_vertices + delta->vertex_ids.size());
			delta->vertex_ids.push_back(id);
			delta->vertex_row_ids.push_back(row_id);
			delta->vertex_partition_indices.push_back(NumericCast<uint32_t>(part_idx));
			delta->vertex_labels.push_back(vp.static_label_ids);
			return true;
		};
		for (const auto &entry : dirty_vparts) {
			const auto part_idx = entry.part_idx;
			const auto &vp = snapshot.vertex_partitions[part_idx];
			const auto known = get_part_known_rows(vp);
			auto wm = get_part_watermark(vp);
			auto qualified = GqlQuoteIdentifier(vp.catalog_name) + "." + GqlQuoteIdentifier(vp.schema_name) + "." +
			                 GqlQuoteIdentifier(vp.table_name);
			if (entry.total == known && entry.max_wm == wm) {
				// Pure in-place property update (SET): IDs and physical rowids are untouched.
				delta->partition_write_generations[vp.element_table_id] = entry.cur_wgen;
				delta->partition_destructive_generations[vp.element_table_id] = entry.cur_dgen;
				continue;
			}
			if (!entry.destructive) {
				if (entry.total < known) {
					connection.Rollback();
					return false;
				}
				if (entry.total > known) {
					auto rows = GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(vp.key_column) +
					                                     " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified +
					                                     " WHERE rowid >= " + to_string(wm) + " ORDER BY rowid");
					if (known + rows->RowCount() != entry.total) {
						connection.Rollback();
						return false;
					}
					for (idx_t r = 0; r < rows->RowCount(); r++) {
						if (rows->GetValue(0, r).IsNull()) {
							connection.Rollback();
							return false;
						}
						const auto id = rows->GetValue(0, r).GetValue<uint64_t>();
						const auto row_id = rows->GetValue(1, r).GetValue<uint64_t>();
						if (!append_new_vertex(part_idx, vp, id, row_id)) {
							connection.Rollback();
							return false;
						}
						wm = row_id + 1;
					}
				}
				delta->partition_row_watermarks[vp.element_table_id] = wm;
				delta->partition_row_counts[vp.element_table_id] = entry.total;
				delta->partition_write_generations[vp.element_table_id] = entry.cur_wgen;
				delta->partition_destructive_generations[vp.element_table_id] = entry.cur_dgen;
				continue;
			}
			// Fast path for indexed-column UPDATE (delete+insert preserving vertex ID): total unchanged, watermark
			// advanced.
			bool handled_moved_only = false;
			if (entry.total == known && entry.max_wm > wm) {
				auto moved = GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(vp.key_column) +
				                                      " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified +
				                                      " WHERE rowid >= " + to_string(wm) + " ORDER BY rowid");
				bool all_existing = moved->RowCount() > 0;
				for (idx_t r = 0; r < moved->RowCount() && all_existing; r++) {
					if (moved->GetValue(0, r).IsNull()) {
						all_existing = false;
						break;
					}
					const auto id = moved->GetValue(0, r).GetValue<uint64_t>();
					idx_t ord = 0;
					if (!CsrTryGetOrdinal(snapshot, delta.get(), id, ord)) {
						all_existing = false;
					}
				}
				if (all_existing) {
					for (idx_t r = 0; r < moved->RowCount(); r++) {
						const auto id = moved->GetValue(0, r).GetValue<uint64_t>();
						const auto row_id = moved->GetValue(1, r).GetValue<uint64_t>();
						auto dit = delta->ordinal_by_id.find(id);
						if (dit != delta->ordinal_by_id.end() && dit->second >= base_vertices) {
							delta->vertex_row_ids[dit->second - base_vertices] = row_id;
						} else {
							delta->updated_vertex_row_ids[id] = {NumericCast<uint32_t>(part_idx), row_id};
						}
					}
					delta->partition_row_watermarks[vp.element_table_id] = entry.max_wm;
					delta->partition_row_counts[vp.element_table_id] = entry.total;
					delta->partition_write_generations[vp.element_table_id] = entry.cur_wgen;
					delta->partition_destructive_generations[vp.element_table_id] = entry.cur_dgen;
					handled_moved_only = true;
				}
			}
			if (handled_moved_only) {
				continue;
			}
			// Single-partition diff for DELETE (or mixed DELETE+INSERT/UPDATE) on this vertex partition only.
			if (!vp.ids_match_rowids && !snapshot.vertex_partitions_disjoint) {
				connection.Rollback();
				return false;
			}
			vector<uint8_t> seen_contig;
			unordered_set<uint64_t> seen_base_ids;
			unordered_set<uint64_t> seen_delta_ids;
			if (vp.ids_match_rowids) {
				seen_contig.assign(NumericCast<idx_t>(vp.row_count), 0);
			}
			auto stream = make_uniq<QueryResultStream<>>(
			    connection.Submit("SELECT CAST(" + GqlQuoteIdentifier(vp.key_column) +
			                      " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified));
			while (auto chunk = FetchCsrRows(*stream)) {
				UnifiedVectorFormat id_fmt, rid_fmt;
				chunk->data[0].ToUnifiedFormat(chunk->size(), id_fmt);
				chunk->data[1].ToUnifiedFormat(chunk->size(), rid_fmt);
				const auto ids = UnifiedVectorFormat::GetData<uint64_t>(id_fmt);
				const auto rids = UnifiedVectorFormat::GetData<uint64_t>(rid_fmt);
				for (idx_t r = 0; r < chunk->size(); r++) {
					const auto ii = id_fmt.sel->get_index(r);
					const auto ri = rid_fmt.sel->get_index(r);
					if (!id_fmt.validity.RowIsValid(ii)) {
						connection.Rollback();
						return false;
					}
					const auto id = ids[ii];
					const auto row_id = rids[ri];
					if (vp.ids_match_rowids && vp.row_count > 0 && id >= vp.min_id && id <= vp.max_id) {
						seen_contig[NumericCast<idx_t>(id - vp.min_id)] = 1;
						if (row_id != id - vp.min_id) {
							delta->updated_vertex_row_ids[id] = {NumericCast<uint32_t>(part_idx), row_id};
						}
					} else {
						idx_t base_ord = 0;
						if (GqlTryGetCsrOrdinal(snapshot, id, base_ord)) {
							seen_base_ids.insert(id);
							delta->updated_vertex_row_ids[id] = {NumericCast<uint32_t>(part_idx), row_id};
						} else {
							auto dit = delta->ordinal_by_id.find(id);
							if (dit != delta->ordinal_by_id.end()) {
								seen_delta_ids.insert(id);
								if (dit->second >= base_vertices) {
									delta->vertex_row_ids[dit->second - base_vertices] = row_id;
								}
							} else {
								if (!append_new_vertex(part_idx, vp, id, row_id)) {
									connection.Rollback();
									return false;
								}
								seen_delta_ids.insert(id);
							}
						}
					}
				}
			}
			if (vp.ids_match_rowids) {
				for (uint64_t k = 0; k < vp.row_count; k++) {
					if (!seen_contig[NumericCast<idx_t>(k)]) {
						delta->deleted_vertex_ids.insert(vp.min_id + k);
					}
				}
			} else {
				for (uint64_t k = 0; k < vp.row_count; k++) {
					const auto vid = snapshot.vertex_ids[NumericCast<idx_t>(vp.base_ordinal + k)];
					if (seen_base_ids.find(vid) == seen_base_ids.end()) {
						delta->deleted_vertex_ids.insert(vid);
					}
				}
			}
			for (idx_t k = 0; k < delta->vertex_ids.size(); k++) {
				if (delta->vertex_partition_indices[k] == part_idx &&
				    seen_delta_ids.find(delta->vertex_ids[k]) == seen_delta_ids.end()) {
					delta->deleted_vertex_ids.insert(delta->vertex_ids[k]);
				}
			}
			delta->partition_row_watermarks[vp.element_table_id] = entry.max_wm;
			delta->partition_row_counts[vp.element_table_id] = entry.total;
			delta->partition_write_generations[vp.element_table_id] = entry.cur_wgen;
			delta->partition_destructive_generations[vp.element_table_id] = entry.cur_dgen;
		}
		for (const auto &entry : dirty_eparts) {
			const auto part_idx = entry.part_idx;
			const auto &ep = snapshot.edge_partitions[part_idx];
			if (ep.static_label_ids.size() != 1) {
				connection.Rollback();
				return false;
			}
			const auto edge_label_id = ep.static_label_ids[0];
			if (edge_label_id >= snapshot.edge_label_stats.size() ||
			    snapshot.edge_label_stats[edge_label_id].edge_count == 0) {
				connection.Rollback();
				return false;
			}
			const auto known = get_part_known_rows(ep);
			auto wm = get_part_watermark(ep);
			auto qualified = GqlQuoteIdentifier(ep.catalog_name) + "." + GqlQuoteIdentifier(ep.schema_name) + "." +
			                 GqlQuoteIdentifier(ep.table_name);
			if (entry.total == known && entry.max_wm == wm) {
				// Pure in-place property update (SET) on edge partition.
				delta->partition_write_generations[ep.element_table_id] = entry.cur_wgen;
				delta->partition_destructive_generations[ep.element_table_id] = entry.cur_dgen;
				continue;
			}
			if (!entry.destructive) {
				if (entry.total < known) {
					connection.Rollback();
					return false;
				}
				if (entry.total > known) {
					auto rows = GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(ep.key_column) +
					                                     " AS UBIGINT), CAST(" + GqlQuoteIdentifier(ep.source_column) +
					                                     " AS UBIGINT), CAST(" + GqlQuoteIdentifier(ep.target_column) +
					                                     " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified +
					                                     " WHERE rowid >= " + to_string(wm) + " ORDER BY rowid");
					if (known + rows->RowCount() != entry.total) {
						connection.Rollback();
						return false;
					}
					for (idx_t r = 0; r < rows->RowCount(); r++) {
						if (rows->GetValue(0, r).IsNull() || rows->GetValue(1, r).IsNull() ||
						    rows->GetValue(2, r).IsNull()) {
							connection.Rollback();
							return false;
						}
						const auto edge_id = rows->GetValue(0, r).GetValue<uint64_t>();
						const auto src_id = rows->GetValue(1, r).GetValue<uint64_t>();
						const auto dst_id = rows->GetValue(2, r).GetValue<uint64_t>();
						const auto row_id = rows->GetValue(3, r).GetValue<uint64_t>();
						idx_t source = 0;
						idx_t target = 0;
						if (!CsrTryGetOrdinal(snapshot, delta.get(), src_id, source) ||
						    !CsrTryGetOrdinal(snapshot, delta.get(), dst_id, target)) {
							connection.Rollback();
							return false;
						}
						delta->outgoing[source].push_back({target, edge_id, edge_label_id});
						delta->incoming[target].push_back({source, edge_id, edge_label_id});
						delta->edge_partition_row_ids[edge_id] = {NumericCast<uint32_t>(part_idx), row_id};
						delta->edge_count++;
						wm = row_id + 1;
					}
				}
				delta->partition_row_watermarks[ep.element_table_id] = wm;
				delta->partition_row_counts[ep.element_table_id] = entry.total;
				delta->partition_write_generations[ep.element_table_id] = entry.cur_wgen;
				delta->partition_destructive_generations[ep.element_table_id] = entry.cur_dgen;
				continue;
			}
			// Fast path for indexed-column UPDATE on edge partition: total unchanged, watermark advanced.
			auto is_base_edge_of_part = [&](uint64_t eid) -> bool {
				if (ep.ids_match_rowids) {
					return ep.row_count > 0 && eid >= ep.min_id && eid <= ep.max_id;
				}
				auto it = snapshot.noncontiguous_edge_row_ids.find(eid);
				return it != snapshot.noncontiguous_edge_row_ids.end() && it->second.first == part_idx;
			};
			bool handled_moved_only = false;
			if (entry.total == known && entry.max_wm > wm) {
				auto moved = GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(ep.key_column) +
				                                      " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified +
				                                      " WHERE rowid >= " + to_string(wm) + " ORDER BY rowid");
				bool all_existing = moved->RowCount() > 0;
				for (idx_t r = 0; r < moved->RowCount() && all_existing; r++) {
					if (moved->GetValue(0, r).IsNull()) {
						all_existing = false;
						break;
					}
					const auto eid = moved->GetValue(0, r).GetValue<uint64_t>();
					if (delta->IsEdgeDeleted(eid) ||
					    (!is_base_edge_of_part(eid) &&
					     delta->edge_partition_row_ids.find(eid) == delta->edge_partition_row_ids.end())) {
						all_existing = false;
					}
				}
				if (all_existing) {
					for (idx_t r = 0; r < moved->RowCount(); r++) {
						const auto eid = moved->GetValue(0, r).GetValue<uint64_t>();
						const auto row_id = moved->GetValue(1, r).GetValue<uint64_t>();
						delta->edge_partition_row_ids[eid] = {NumericCast<uint32_t>(part_idx), row_id};
					}
					delta->partition_row_watermarks[ep.element_table_id] = entry.max_wm;
					delta->partition_row_counts[ep.element_table_id] = entry.total;
					delta->partition_write_generations[ep.element_table_id] = entry.cur_wgen;
					delta->partition_destructive_generations[ep.element_table_id] = entry.cur_dgen;
					handled_moved_only = true;
				}
			}
			if (handled_moved_only) {
				continue;
			}
			// Single-partition bitvector diff for DELETE (or mixed DELETE+INSERT/UPDATE) on this edge partition only.
			vector<uint8_t> seen_contig;
			unordered_set<uint64_t> seen_base_eids;
			unordered_set<uint64_t> seen_delta_eids;
			if (ep.ids_match_rowids) {
				seen_contig.assign(NumericCast<idx_t>(ep.row_count), 0);
			}
			auto stream = make_uniq<QueryResultStream<>>(connection.Submit(
			    "SELECT CAST(" + GqlQuoteIdentifier(ep.key_column) + " AS UBIGINT), CAST(" +
			    GqlQuoteIdentifier(ep.source_column) + " AS UBIGINT), CAST(" + GqlQuoteIdentifier(ep.target_column) +
			    " AS UBIGINT), CAST(rowid AS UBIGINT) FROM " + qualified));
			while (auto chunk = FetchCsrRows(*stream)) {
				UnifiedVectorFormat eid_fmt, src_fmt, dst_fmt, rid_fmt;
				chunk->data[0].ToUnifiedFormat(chunk->size(), eid_fmt);
				chunk->data[1].ToUnifiedFormat(chunk->size(), src_fmt);
				chunk->data[2].ToUnifiedFormat(chunk->size(), dst_fmt);
				chunk->data[3].ToUnifiedFormat(chunk->size(), rid_fmt);
				const auto eids = UnifiedVectorFormat::GetData<uint64_t>(eid_fmt);
				const auto srcs = UnifiedVectorFormat::GetData<uint64_t>(src_fmt);
				const auto dsts = UnifiedVectorFormat::GetData<uint64_t>(dst_fmt);
				const auto rids = UnifiedVectorFormat::GetData<uint64_t>(rid_fmt);
				for (idx_t r = 0; r < chunk->size(); r++) {
					const auto ei = eid_fmt.sel->get_index(r);
					const auto si = src_fmt.sel->get_index(r);
					const auto di = dst_fmt.sel->get_index(r);
					const auto ri = rid_fmt.sel->get_index(r);
					if (!eid_fmt.validity.RowIsValid(ei) || !src_fmt.validity.RowIsValid(si) ||
					    !dst_fmt.validity.RowIsValid(di)) {
						connection.Rollback();
						return false;
					}
					const auto eid = eids[ei];
					const auto row_id = rids[ri];
					if (ep.ids_match_rowids && ep.row_count > 0 && eid >= ep.min_id && eid <= ep.max_id) {
						seen_contig[NumericCast<idx_t>(eid - ep.min_id)] = 1;
						if (row_id != eid - ep.min_id) {
							delta->edge_partition_row_ids[eid] = {NumericCast<uint32_t>(part_idx), row_id};
						}
					} else if (!ep.ids_match_rowids && is_base_edge_of_part(eid)) {
						seen_base_eids.insert(eid);
						delta->edge_partition_row_ids[eid] = {NumericCast<uint32_t>(part_idx), row_id};
					} else {
						auto dit = delta->edge_partition_row_ids.find(eid);
						if (dit != delta->edge_partition_row_ids.end()) {
							seen_delta_eids.insert(eid);
							dit->second = {NumericCast<uint32_t>(part_idx), row_id};
						} else {
							idx_t source = 0;
							idx_t target = 0;
							if (!CsrTryGetOrdinal(snapshot, delta.get(), srcs[si], source) ||
							    !CsrTryGetOrdinal(snapshot, delta.get(), dsts[di], target)) {
								connection.Rollback();
								return false;
							}
							delta->outgoing[source].push_back({target, eid, edge_label_id});
							delta->incoming[target].push_back({source, eid, edge_label_id});
							delta->edge_partition_row_ids[eid] = {NumericCast<uint32_t>(part_idx), row_id};
							delta->edge_count++;
							seen_delta_eids.insert(eid);
						}
					}
				}
			}
			if (ep.ids_match_rowids) {
				for (uint64_t k = 0; k < ep.row_count; k++) {
					if (!seen_contig[NumericCast<idx_t>(k)]) {
						delta->deleted_edge_ids.insert(ep.min_id + k);
					}
				}
			} else {
				for (const auto &kv : snapshot.noncontiguous_edge_row_ids) {
					if (kv.second.first == part_idx && seen_base_eids.find(kv.first) == seen_base_eids.end()) {
						delta->deleted_edge_ids.insert(kv.first);
					}
				}
			}
			for (const auto &kv : delta->edge_partition_row_ids) {
				if (kv.second.first == part_idx && !is_base_edge_of_part(kv.first) &&
				    seen_delta_eids.find(kv.first) == seen_delta_eids.end()) {
					delta->deleted_edge_ids.insert(kv.first);
				}
			}
			delta->partition_row_watermarks[ep.element_table_id] = entry.max_wm;
			delta->partition_row_counts[ep.element_table_id] = entry.total;
			delta->partition_write_generations[ep.element_table_id] = entry.cur_wgen;
			delta->partition_destructive_generations[ep.element_table_id] = entry.cur_dgen;
		}
		const auto total_delta_work = delta->vertex_ids.size() + delta->edge_count + delta->deleted_vertex_ids.size() +
		                              delta->deleted_edge_ids.size();
		if (total_delta_work > CsrDeltaRowLimit(snapshot)) {
			connection.Rollback();
			return false;
		}
		connection.Commit();
		result = std::move(delta);
		return true;
	}
	if (!StringUtil::CIEquals(binding.vertex.table_name, snapshot.vertex_table_name) ||
	    !StringUtil::CIEquals(binding.edge.table_name, snapshot.edge_table_name)) {
		return false;
	}
	const auto vertex_table = QualifiedTable(binding.vertex);
	const auto edge_table = QualifiedTable(binding.edge);
	const auto previous_vertices = previous ? previous->vertex_ids.size() : 0;
	const auto previous_edges = previous ? previous->edge_count : 0;
	const auto vertex_watermark = previous ? previous->vertex_row_watermark : snapshot.vertex_row_watermark;
	const auto edge_watermark = previous ? previous->edge_row_watermark : snapshot.edge_row_watermark;
	const auto base_vertices = snapshot.vertex_ids.size();

	Connection connection(*context.db);
	connection.BeginTransaction();
	if (ReadCsrSchemaVersion(connection, snapshot.graph_id) != snapshot.schema_version) {
		connection.Rollback();
		return false;
	}
	const auto vertex_total =
	    GqlQuery(connection, "SELECT count(*)::UBIGINT FROM " + vertex_table)->GetValue(0, 0).GetValue<uint64_t>();
	const auto edge_total =
	    GqlQuery(connection, "SELECT count(*)::UBIGINT FROM " + edge_table)->GetValue(0, 0).GetValue<uint64_t>();
	const auto known_vertices = base_vertices + previous_vertices;
	const auto known_edges = snapshot.edge_count + previous_edges;
	if (vertex_total < known_vertices || edge_total < known_edges ||
	    vertex_total - base_vertices + edge_total - snapshot.edge_count > CsrDeltaRowLimit(snapshot)) {
		connection.Rollback();
		return false;
	}
	unique_ptr<GqlQueryResult> new_vertices;
	unique_ptr<GqlQueryResult> new_edges;
	if (vertex_total > known_vertices) {
		new_vertices = GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(binding.vertex.key_column) +
		                                        " AS UBIGINT), " + CsrVertexLabelProjection(binding.vertex) +
		                                        ", CAST(rowid AS UBIGINT) FROM " + vertex_table +
		                                        " WHERE rowid >= " + to_string(vertex_watermark) + " ORDER BY rowid");
	}
	if (edge_total > known_edges) {
		new_edges =
		    GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(binding.edge.key_column) + " AS UBIGINT), CAST(" +
		                             GqlQuoteIdentifier(binding.edge_source_column) + " AS UBIGINT), CAST(" +
		                             GqlQuoteIdentifier(binding.edge_target_column) + " AS UBIGINT), " +
		                             CsrEdgeLabelProjection(binding.edge) + ", CAST(rowid AS UBIGINT) FROM " +
		                             edge_table + " WHERE rowid >= " + to_string(edge_watermark) + " ORDER BY rowid");
	}
	connection.Commit();
	const auto new_vertex_count = new_vertices ? new_vertices->RowCount() : 0;
	const auto new_edge_count = new_edges ? new_edges->RowCount() : 0;
	if (known_vertices + new_vertex_count != vertex_total || known_edges + new_edge_count != edge_total) {
		return false;
	}
	if (new_vertex_count == 0 && new_edge_count == 0) {
		result = previous;
		return true;
	}

	auto delta = previous ? make_shared_ptr<GqlCsrDelta>(*previous) : make_shared_ptr<GqlCsrDelta>();
	if (!previous) {
		delta->vertex_row_watermark = snapshot.vertex_row_watermark;
		delta->edge_row_watermark = snapshot.edge_row_watermark;
	}
	for (idx_t row = 0; row < new_vertex_count; row++) {
		const auto vertex_id = new_vertices->GetValue(0, row);
		const auto labels = new_vertices->GetValue(1, row);
		if (vertex_id.IsNull()) {
			return false;
		}
		const auto id = vertex_id.GetValue<uint64_t>();
		idx_t existing;
		if (CsrTryGetOrdinal(snapshot, delta.get(), id, existing)) {
			return false;
		}
		vector<uint32_t> label_ids;
		if (!labels.IsNull()) {
			for (const auto &label : ListValue::GetChildren(labels)) {
				if (label.IsNull() || label.GetValue<string>().empty()) {
					continue;
				}
				// A label with no vertices may be planned as an empty scan, so it needs new statistics.
				auto entry = snapshot.label_ids.find(StringUtil::Lower(label.GetValue<string>()));
				if (entry == snapshot.label_ids.end() ||
				    entry->second + 1 >= snapshot.vertex_label_posting_offsets.size() ||
				    snapshot.vertex_label_posting_offsets[entry->second] ==
				        snapshot.vertex_label_posting_offsets[entry->second + 1]) {
					return false;
				}
				if (std::find(label_ids.begin(), label_ids.end(), entry->second) == label_ids.end()) {
					label_ids.push_back(entry->second);
				}
			}
		}
		for (const auto label : label_ids) {
			delta->vertex_ids_by_label[label].push_back(id);
		}
		delta->ordinal_by_id.emplace(id, base_vertices + delta->vertex_ids.size());
		delta->vertex_ids.push_back(id);
		delta->vertex_row_ids.push_back(new_vertices->GetValue(2, row).GetValue<uint64_t>());
		delta->vertex_labels.push_back(std::move(label_ids));
		delta->vertex_row_watermark = delta->vertex_row_ids.back() + 1;
	}
	for (idx_t row = 0; row < new_edge_count; row++) {
		const auto edge_id = new_edges->GetValue(0, row);
		const auto source_id = new_edges->GetValue(1, row);
		const auto target_id = new_edges->GetValue(2, row);
		const auto label = new_edges->GetValue(3, row);
		const auto row_id = new_edges->GetValue(4, row).GetValue<uint64_t>();
		if (edge_id.IsNull() || source_id.IsNull() || target_id.IsNull() || label.IsNull()) {
			return false;
		}
		// Plans fetch edge rows by ID when the snapshot says they match row IDs.
		if (snapshot.edge_ids_match_rowids && edge_id.GetValue<uint64_t>() != row_id + 1) {
			return false;
		}
		auto entry = snapshot.label_ids.find(StringUtil::Lower(label.GetValue<string>()));
		idx_t source;
		idx_t target;
		if (entry == snapshot.label_ids.end() || entry->second >= snapshot.edge_label_stats.size() ||
		    snapshot.edge_label_stats[entry->second].edge_count == 0 ||
		    !CsrTryGetOrdinal(snapshot, delta.get(), source_id.GetValue<uint64_t>(), source) ||
		    !CsrTryGetOrdinal(snapshot, delta.get(), target_id.GetValue<uint64_t>(), target)) {
			return false;
		}
		delta->outgoing[source].push_back({target, edge_id.GetValue<uint64_t>(), entry->second});
		delta->incoming[target].push_back({source, edge_id.GetValue<uint64_t>(), entry->second});
		delta->edge_count++;
		delta->edge_row_watermark = row_id + 1;
	}
	result = std::move(delta);
	return true;
}

// Attempts incremental DuckLake Change Data Feed (CDF) catch-up between old_snapshot_id
// and new_snapshot_id so LIVE DuckLake graphs avoid full Parquet CSR rebuilds on small commits.
static bool TryCatchUpDuckLakeCsrCdf(ClientContext &context, const string &graph_name, const GqlCsrSnapshot &snapshot,
                                     uint64_t new_snapshot_id, const shared_ptr<const GqlCsrDelta> &previous,
                                     shared_ptr<const GqlCsrDelta> &result) {
	if (!snapshot.has_source_snapshot || snapshot.source_catalog.empty() ||
	    new_snapshot_id <= snapshot.source_snapshot_id) {
		return false;
	}
	GqlTableGraphBinding binding;
	// A delta names vertices and edges by their IDs, which only survive a commit when keys make them.
	if (!GqlTryLoadTableGraph(context, graph_name, binding) || !binding.keyed_ids ||
	    binding.source_snapshot_id != new_snapshot_id || !binding.capabilities.supports_cdf_delta ||
	    binding.vertex.referenced_sources.size() != 1 || binding.edge.referenced_sources.size() != 1) {
		return false;
	}
	const auto &vsrc = binding.vertex.referenced_sources[0];
	const auto &esrc = binding.edge.referenced_sources[0];
	if (esrc.labels.size() != 1 || esrc.key_column.empty()) {
		return false;
	}
	auto elabel_it = snapshot.label_ids.find(StringUtil::Lower(esrc.labels[0]));
	if (elabel_it == snapshot.label_ids.end()) {
		return false;
	}
	const uint32_t edge_label_id = elabel_it->second;
	vector<uint32_t> vlabel_ids;
	for (const auto &lbl : vsrc.labels) {
		auto it = snapshot.label_ids.find(StringUtil::Lower(lbl));
		if (it == snapshot.label_ids.end()) {
			return false;
		}
		vlabel_ids.push_back(it->second);
	}

	const auto delta_limit = CsrDeltaRowLimit(snapshot);
	auto delta = previous ? make_shared_ptr<GqlCsrDelta>(*previous) : make_shared_ptr<GqlCsrDelta>();
	const idx_t base_vertices = snapshot.vertex_ids.size();
	const auto old_snap = to_string(snapshot.source_snapshot_id);
	const auto new_snap = to_string(new_snapshot_id);

	try {
		Connection connection(*context.db);
		auto v_dels =
		    GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(vsrc.key_column) +
		                             " AS UBIGINT) FROM ducklake_table_deletions(" +
		                             GqlQuoteLiteral(vsrc.catalog_name) + ", " + GqlQuoteLiteral(vsrc.schema_name) +
		                             ", " + GqlQuoteLiteral(vsrc.table_name) + ", " + old_snap + ", " + new_snap + ")");
		auto v_ins =
		    GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(vsrc.key_column) +
		                             " AS UBIGINT) FROM ducklake_table_insertions(" +
		                             GqlQuoteLiteral(vsrc.catalog_name) + ", " + GqlQuoteLiteral(vsrc.schema_name) +
		                             ", " + GqlQuoteLiteral(vsrc.table_name) + ", " + old_snap + ", " + new_snap + ")");
		auto e_dels =
		    GqlQuery(connection, "SELECT CAST(" + GqlQuoteIdentifier(esrc.key_column) +
		                             " AS UBIGINT) FROM ducklake_table_deletions(" +
		                             GqlQuoteLiteral(esrc.catalog_name) + ", " + GqlQuoteLiteral(esrc.schema_name) +
		                             ", " + GqlQuoteLiteral(esrc.table_name) + ", " + old_snap + ", " + new_snap + ")");
		auto e_ins = GqlQuery(
		    connection, "SELECT CAST(" + GqlQuoteIdentifier(esrc.key_column) + " AS UBIGINT), CAST(" +
		                    GqlQuoteIdentifier(esrc.source_column) + " AS UBIGINT), CAST(" +
		                    GqlQuoteIdentifier(esrc.target_column) + " AS UBIGINT) FROM ducklake_table_insertions(" +
		                    GqlQuoteLiteral(esrc.catalog_name) + ", " + GqlQuoteLiteral(esrc.schema_name) + ", " +
		                    GqlQuoteLiteral(esrc.table_name) + ", " + old_snap + ", " + new_snap + ")");

		const idx_t total_changes = v_dels->RowCount() + v_ins->RowCount() + e_dels->RowCount() + e_ins->RowCount();
		if (total_changes > delta_limit) {
			return false;
		}
		for (idx_t r = 0; r < v_dels->RowCount(); r++) {
			if (!v_dels->GetValue(0, r).IsNull()) {
				delta->deleted_vertex_ids.insert(v_dels->GetValue(0, r).GetValue<uint64_t>());
			}
		}
		for (idx_t r = 0; r < v_ins->RowCount(); r++) {
			if (v_ins->GetValue(0, r).IsNull()) {
				return false;
			}
			const uint64_t vid = v_ins->GetValue(0, r).GetValue<uint64_t>();
			delta->deleted_vertex_ids.erase(vid);
			idx_t existing = 0;
			if (!GqlTryGetCsrOrdinal(snapshot, vid, existing) &&
			    delta->ordinal_by_id.find(vid) == delta->ordinal_by_id.end()) {
				const idx_t new_ord = base_vertices + delta->vertex_ids.size();
				delta->ordinal_by_id.emplace(vid, new_ord);
				delta->vertex_ids.push_back(vid);
				delta->vertex_labels.push_back(vlabel_ids);
				for (auto lid : vlabel_ids) {
					delta->vertex_ids_by_label[lid].push_back(vid);
				}
			}
		}
		for (idx_t r = 0; r < e_dels->RowCount(); r++) {
			if (!e_dels->GetValue(0, r).IsNull()) {
				delta->deleted_edge_ids.insert(e_dels->GetValue(0, r).GetValue<uint64_t>());
			}
		}
		for (idx_t r = 0; r < e_ins->RowCount(); r++) {
			if (e_ins->GetValue(0, r).IsNull() || e_ins->GetValue(1, r).IsNull() || e_ins->GetValue(2, r).IsNull()) {
				return false;
			}
			const uint64_t eid = e_ins->GetValue(0, r).GetValue<uint64_t>();
			// An updated edge is still in the base CSR under this ID, perhaps with other endpoints.
			if (delta->IsEdgeDeleted(eid)) {
				return false;
			}
			const uint64_t src_id = e_ins->GetValue(1, r).GetValue<uint64_t>();
			const uint64_t dst_id = e_ins->GetValue(2, r).GetValue<uint64_t>();
			idx_t src_ord = 0;
			idx_t dst_ord = 0;
			if (!CsrTryGetOrdinal(snapshot, delta.get(), src_id, src_ord) ||
			    !CsrTryGetOrdinal(snapshot, delta.get(), dst_id, dst_ord)) {
				return false;
			}
			delta->outgoing[src_ord].push_back({dst_ord, eid, edge_label_id});
			delta->incoming[dst_ord].push_back({src_ord, eid, edge_label_id});
			delta->edge_count++;
		}
		result = std::move(delta);
		return true;
	} catch (const std::exception &) {
		return false;
	}
}

static GqlCsrLease ResolveFullLease(ClientContext &context, const string &graph_name,
                                    GqlDerivedGraphStorageState &storage) {
	bool rebuilt = false;
	while (true) {
		// A cached binding implies a managed graph, which has no source snapshot.
		GraphVersion graph;
		if (!GqlTryGetCachedGraphVersion(context, graph_name, graph.graph_id, graph.graph_version)) {
			Connection connection(*context.db);
			graph = ReadGraphVersion(connection, graph_name);
		}
		shared_ptr<GqlCsrSnapshot> snapshot;
		{
			lock_guard<mutex> guard(storage.lock);
			snapshot = FindPreparedTableSnapshotLocked(context, storage, graph, GQL_CSR_FULL);
			if (!snapshot) {
				auto entry = storage.snapshots.find(graph.graph_id);
				if (entry != storage.snapshots.end()) {
					for (const auto &candidate : entry->second) {
						if (CsrSnapshotCanCatchUp(context, *candidate, graph)) {
							snapshot = candidate;
							break;
						}
					}
				}
			}
		}
		// DuckLake LIVE incremental CDF catch-up when snapshot advanced.
		if (!snapshot && graph.has_source_snapshot) {
			shared_ptr<GqlCsrSnapshot> stale_lake;
			shared_ptr<const GqlCsrDelta> prev_delta;
			{
				lock_guard<mutex> guard(storage.lock);
				auto entry = storage.snapshots.find(graph.graph_id);
				if (entry != storage.snapshots.end()) {
					for (const auto &candidate : entry->second) {
						if (candidate->has_source_snapshot &&
						    StringUtil::CIEquals(candidate->source_catalog, graph.source_catalog) &&
						    candidate->source_snapshot_id < graph.source_snapshot_id &&
						    (candidate->capabilities & GQL_CSR_FULL) == GQL_CSR_FULL) {
							stale_lake = candidate;
							prev_delta = candidate->delta;
							break;
						}
					}
				}
			}
			if (stale_lake) {
				lock_guard<mutex> catch_up(storage.delta_catch_up_lock);
				shared_ptr<const GqlCsrDelta> new_delta;
				if (TryCatchUpDuckLakeCsrCdf(context, graph_name, *stale_lake, graph.source_snapshot_id, prev_delta,
				                             new_delta)) {
					lock_guard<mutex> guard(storage.lock);
					stale_lake->delta = new_delta;
					stale_lake->source_snapshot_id = graph.source_snapshot_id;
					return {stale_lake, new_delta};
				}
			}
		}
		if (!snapshot) {
			snapshot = TryLoadSavedSnapshot(context, graph.graph_id, storage);
		}
		if (!snapshot) {
			throw InvalidInputException("CSR for table-backed graph '%s' has not been built in this database instance; "
			                            "run CALL gql_build_csr('%s') first",
			                            graph_name, graph_name);
		}
		if (!snapshot->supports_delta) {
			return {snapshot, nullptr};
		}
		bool caught_up = false;
		{
			lock_guard<mutex> catch_up(storage.delta_catch_up_lock);
			// Read before the scan: a write that commits during it advances this again,
			// so the next reader scans once more instead of missing the write's rows.
			const auto generation = GqlDatabaseWriteGeneration(context);
			shared_ptr<const GqlCsrDelta> previous;
			{
				lock_guard<mutex> guard(storage.lock);
				if (snapshot->synced_generation == generation) {
					return {snapshot, snapshot->delta};
				}
				previous = snapshot->delta;
			}
			shared_ptr<const GqlCsrDelta> delta;
			caught_up = ScanCsrDelta(context, graph_name, *snapshot, previous, delta);
			if (caught_up) {
				lock_guard<mutex> guard(storage.lock);
				snapshot->delta = delta;
				snapshot->synced_generation = generation;
				return {snapshot, delta};
			}
		}
		// Without progress after one rebuild, other writers are outrunning it.
		if (rebuilt) {
			throw InvalidInputException(
			    "Graph '%s' changed while its CSR snapshot was being built; retry the operation", graph_name);
		}
		BuildAndPublishTableSnapshot(context, storage, graph.graph_id, graph_name, snapshot->capabilities);
		rebuilt = true;
	}
}

static GqlCsrLease AcquireFullLease(ClientContext &context, const string &graph_name,
                                    GqlDerivedGraphStorageState &storage) {
	auto leases = context.registered_state->GetOrCreate<GqlCsrQueryLeases>("gql_csr_query_leases");
	lock_guard<mutex> guard(leases->lock);
	auto entry = leases->leases.find(graph_name);
	// Inserts committed during a statement don't end its lease, so it reads one version.
	if (entry != leases->leases.end() && entry->second.snapshot->write_generation == ReadCsrWriteGeneration(context) &&
	    entry->second.snapshot->vertex_destructive_generation ==
	        ReadCsrTableDestructiveGeneration(context, entry->second.snapshot->vertex_table_key) &&
	    entry->second.snapshot->edge_destructive_generation ==
	        ReadCsrTableDestructiveGeneration(context, entry->second.snapshot->edge_table_key)) {
		return entry->second;
	}
	auto lease = ResolveFullLease(context, graph_name, storage);
	// A managed graph's lease is shared by binding and physical operators only
	// within this statement. Recheck write generations on reuse and clear it at
	// QueryEnd. External LIVE snapshots retain their version checks on every
	// acquisition, since their changes need not pass through our write observer.
	if (lease.snapshot->supports_delta) {
		leases->leases[graph_name] = lease;
	}
	return lease;
}

static optional_ptr<DuckTableEntry> ResolveDuckTable(ClientContext &context, const string &catalog,
                                                     const string &schema, const string &table) {
	auto &cat = Catalog::GetCatalog(context, Identifier(catalog));
	auto entry = cat.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(schema), Identifier(table),
	                          OnEntryNotFound::RETURN_NULL);
	if (!entry || entry->type != CatalogType::TABLE_ENTRY || !entry->Cast<TableCatalogEntry>().IsDuckTable()) {
		return nullptr;
	}
	return &entry->Cast<DuckTableEntry>();
}

static bool FindDuckTableColumn(const DuckTableEntry &table, const string &column_name, StorageIndex &out_index,
                                LogicalType &out_type) {
	for (const auto &col : table.GetColumns().Logical()) {
		if (StringUtil::CIEquals(col.Name().GetIdentifierName(), column_name)) {
			out_index = StorageIndex(col.StorageOid());
			out_type = col.Type();
			return true;
		}
	}
	return false;
}

static uint64_t ReadUint64Cell(const Vector &vec, const UnifiedVectorFormat &fmt, idx_t row) {
	const auto idx = fmt.sel->get_index(row);
	switch (vec.GetType().id()) {
	case LogicalTypeId::UBIGINT:
		return UnifiedVectorFormat::GetData<uint64_t>(fmt)[idx];
	case LogicalTypeId::BIGINT:
		return static_cast<uint64_t>(UnifiedVectorFormat::GetData<int64_t>(fmt)[idx]);
	case LogicalTypeId::UINTEGER:
		return UnifiedVectorFormat::GetData<uint32_t>(fmt)[idx];
	case LogicalTypeId::INTEGER:
		return static_cast<uint64_t>(UnifiedVectorFormat::GetData<int32_t>(fmt)[idx]);
	default:
		return vec.GetValue(row).GetValue<uint64_t>();
	}
}

// Builds a transaction-local CSR overlay (base snapshot + uncommitted inserts/deletes
// visible to context's active DuckTransaction) without publishing anything to shared storage.
// Returns {nullptr, nullptr} when no compatible base CSR exists or the diff cannot be represented.
static GqlCsrLease TryBuildTransactionCsrLease(ClientContext &context, const string &graph_name,
                                               GqlDerivedGraphStorageState &storage) {
	GraphVersion graph;
	if (!GqlTryGetCachedGraphVersion(context, graph_name, graph.graph_id, graph.graph_version)) {
		try {
			Connection connection(*context.db);
			graph = ReadGraphVersion(connection, graph_name);
		} catch (const std::exception &) {
			return {nullptr, nullptr};
		}
	}

	shared_ptr<GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> base_delta;
	{
		lock_guard<mutex> guard(storage.lock);
		auto entry = storage.snapshots.find(graph.graph_id);
		if (entry != storage.snapshots.end()) {
			for (const auto &candidate : entry->second) {
				if (candidate->supports_delta && !candidate->has_source_snapshot &&
				    (candidate->capabilities & GQL_CSR_FULL) == GQL_CSR_FULL) {
					snapshot = candidate;
					base_delta = candidate->delta;
					break;
				}
			}
		}
	}
	if (!snapshot) {
		snapshot = TryLoadSavedSnapshot(context, graph.graph_id, storage);
		if (!snapshot || !snapshot->supports_delta || snapshot->has_source_snapshot) {
			return {nullptr, nullptr};
		}
		lock_guard<mutex> guard(storage.lock);
		base_delta = snapshot->delta;
	}

	auto observer = context.registered_state->Get<GqlCsrWriteObserverState>(GQL_CSR_WRITE_OBSERVER_STATE_KEY);
	const bool global_prepared_dirty = ReadCsrWriteGeneration(context) != snapshot->write_generation;

	if (snapshot->partitioned_managed) {
		vector<idx_t> dirty_vparts;
		vector<idx_t> dirty_eparts;

		for (idx_t p = 0; p < snapshot->vertex_partitions.size(); p++) {
			const auto &vp = snapshot->vertex_partitions[p];
			auto duck_table = ResolveDuckTable(context, vp.catalog_name, vp.schema_name, vp.table_name);
			if (!duck_table) {
				return {nullptr, nullptr};
			}
			const auto key = CsrTableKey(vp.catalog_name, vp.schema_name, vp.table_name);
			uint64_t synced_wgen = 0;
			if (base_delta) {
				auto it = base_delta->partition_write_generations.find(vp.element_table_id);
				if (it != base_delta->partition_write_generations.end()) {
					synced_wgen = it->second;
				} else {
					auto sit = snapshot->source_write_generations.find(key);
					if (sit != snapshot->source_write_generations.end()) {
						synced_wgen = sit->second;
					}
				}
			} else {
				auto sit = snapshot->source_write_generations.find(key);
				if (sit != snapshot->source_write_generations.end()) {
					synced_wgen = sit->second;
				}
			}
			const bool has_local =
			    LocalStorage::Get(context, duck_table->catalog).GetStorage(duck_table->GetStorage()) != nullptr;
			const bool planned_here = observer && observer->planned_table_writes.count(key) > 0;
			const bool committed_dirty = ReadCsrTableWriteGeneration(context, key) != synced_wgen;
			if (global_prepared_dirty || has_local || planned_here || committed_dirty) {
				dirty_vparts.push_back(p);
			}
		}

		for (idx_t p = 0; p < snapshot->edge_partitions.size(); p++) {
			const auto &ep = snapshot->edge_partitions[p];
			auto duck_table = ResolveDuckTable(context, ep.catalog_name, ep.schema_name, ep.table_name);
			if (!duck_table) {
				return {nullptr, nullptr};
			}
			const auto key = CsrTableKey(ep.catalog_name, ep.schema_name, ep.table_name);
			uint64_t synced_wgen = 0;
			if (base_delta) {
				auto it = base_delta->partition_write_generations.find(ep.element_table_id);
				if (it != base_delta->partition_write_generations.end()) {
					synced_wgen = it->second;
				} else {
					auto sit = snapshot->source_write_generations.find(key);
					if (sit != snapshot->source_write_generations.end()) {
						synced_wgen = sit->second;
					}
				}
			} else {
				auto sit = snapshot->source_write_generations.find(key);
				if (sit != snapshot->source_write_generations.end()) {
					synced_wgen = sit->second;
				}
			}
			const bool has_local =
			    LocalStorage::Get(context, duck_table->catalog).GetStorage(duck_table->GetStorage()) != nullptr;
			const bool planned_here = observer && observer->planned_table_writes.count(key) > 0;
			const bool committed_dirty = ReadCsrTableWriteGeneration(context, key) != synced_wgen;
			if (global_prepared_dirty || has_local || planned_here || committed_dirty) {
				dirty_eparts.push_back(p);
			}
		}

		if (dirty_vparts.empty() && dirty_eparts.empty()) {
			return {snapshot, base_delta};
		}

		auto tx_delta = base_delta ? make_shared_ptr<GqlCsrDelta>(*base_delta) : make_shared_ptr<GqlCsrDelta>();
		const idx_t base_vertices = snapshot->vertex_ids.size();

		for (const auto part_idx : dirty_vparts) {
			const auto &vp = snapshot->vertex_partitions[part_idx];
			auto duck_table = ResolveDuckTable(context, vp.catalog_name, vp.schema_name, vp.table_name);
			if (!duck_table) {
				return {nullptr, nullptr};
			}
			StorageIndex key_col_idx;
			LogicalType key_col_type;
			if (!FindDuckTableColumn(*duck_table, vp.key_column, key_col_idx, key_col_type)) {
				return {nullptr, nullptr};
			}
			vector<StorageIndex> storage_ids {key_col_idx, StorageIndex(COLUMN_IDENTIFIER_ROW_ID)};
			vector<LogicalType> scan_types {key_col_type, LogicalType::ROW_TYPE};
			auto &tx = DuckTransaction::Get(context, duck_table->catalog);
			TableScanState scan_state;
			duck_table->GetStorage().InitializeScan(context, tx, scan_state, storage_ids);
			DataChunk chunk;
			chunk.Initialize(context, scan_types);

			vector<uint8_t> seen_contig;
			unordered_set<uint64_t> seen_base_ids;
			unordered_set<uint64_t> seen_delta_ids;
			if (vp.ids_match_rowids && vp.row_count > 0) {
				seen_contig.assign(NumericCast<idx_t>(vp.row_count), 0);
			}

			while (true) {
				chunk.Reset();
				duck_table->GetStorage().Scan(tx, chunk, scan_state);
				if (chunk.size() == 0) {
					break;
				}
				UnifiedVectorFormat id_fmt;
				UnifiedVectorFormat rid_fmt;
				chunk.data[0].ToUnifiedFormat(id_fmt);
				chunk.data[1].ToUnifiedFormat(rid_fmt);
				for (idx_t r = 0; r < chunk.size(); r++) {
					const auto ii = id_fmt.sel->get_index(r);
					if (!id_fmt.validity.RowIsValid(ii)) {
						return {nullptr, nullptr};
					}
					const uint64_t id = ReadUint64Cell(chunk.data[0], id_fmt, r);
					const uint64_t row_id = ReadUint64Cell(chunk.data[1], rid_fmt, r);
					tx_delta->deleted_vertex_ids.erase(id);
					if (vp.ids_match_rowids && vp.row_count > 0 && id >= vp.min_id && id <= vp.max_id) {
						seen_contig[NumericCast<idx_t>(id - vp.min_id)] = 1;
						if (row_id != id - vp.min_id) {
							tx_delta->updated_vertex_row_ids[id] = {NumericCast<uint32_t>(part_idx), row_id};
						}
					} else {
						idx_t base_ord = 0;
						if (GqlTryGetCsrOrdinal(*snapshot, id, base_ord)) {
							seen_base_ids.insert(id);
							tx_delta->updated_vertex_row_ids[id] = {NumericCast<uint32_t>(part_idx), row_id};
						} else {
							auto dit = tx_delta->ordinal_by_id.find(id);
							if (dit != tx_delta->ordinal_by_id.end()) {
								seen_delta_ids.insert(id);
								if (dit->second >= base_vertices) {
									tx_delta->vertex_row_ids[dit->second - base_vertices] = row_id;
								}
							} else {
								const idx_t new_ord = base_vertices + tx_delta->vertex_ids.size();
								tx_delta->ordinal_by_id.emplace(id, new_ord);
								tx_delta->vertex_ids.push_back(id);
								tx_delta->vertex_row_ids.push_back(row_id);
								tx_delta->vertex_partition_indices.push_back(NumericCast<uint32_t>(part_idx));
								tx_delta->vertex_labels.push_back(vp.static_label_ids);
								for (auto lid : vp.static_label_ids) {
									tx_delta->vertex_ids_by_label[lid].push_back(id);
								}
								seen_delta_ids.insert(id);
							}
						}
					}
				}
			}

			if (vp.ids_match_rowids) {
				for (uint64_t k = 0; k < vp.row_count; k++) {
					if (!seen_contig[NumericCast<idx_t>(k)]) {
						tx_delta->deleted_vertex_ids.insert(vp.min_id + k);
					}
				}
			} else {
				for (uint64_t k = 0; k < vp.row_count; k++) {
					const auto vid = snapshot->vertex_ids[NumericCast<idx_t>(vp.base_ordinal + k)];
					if (seen_base_ids.find(vid) == seen_base_ids.end()) {
						tx_delta->deleted_vertex_ids.insert(vid);
					}
				}
			}
			for (idx_t k = 0; k < tx_delta->vertex_ids.size(); k++) {
				if (tx_delta->vertex_partition_indices[k] == part_idx &&
				    seen_delta_ids.find(tx_delta->vertex_ids[k]) == seen_delta_ids.end()) {
					tx_delta->deleted_vertex_ids.insert(tx_delta->vertex_ids[k]);
				}
			}
		}

		for (const auto part_idx : dirty_eparts) {
			const auto &ep = snapshot->edge_partitions[part_idx];
			if (ep.static_label_ids.size() != 1) {
				return {nullptr, nullptr};
			}
			const auto edge_label_id = ep.static_label_ids[0];
			auto duck_table = ResolveDuckTable(context, ep.catalog_name, ep.schema_name, ep.table_name);
			if (!duck_table) {
				return {nullptr, nullptr};
			}
			StorageIndex key_idx, src_idx, dst_idx;
			LogicalType key_type, src_type, dst_type;
			if (!FindDuckTableColumn(*duck_table, ep.key_column, key_idx, key_type) ||
			    !FindDuckTableColumn(*duck_table, ep.source_column, src_idx, src_type) ||
			    !FindDuckTableColumn(*duck_table, ep.target_column, dst_idx, dst_type)) {
				return {nullptr, nullptr};
			}
			vector<StorageIndex> storage_ids {key_idx, src_idx, dst_idx, StorageIndex(COLUMN_IDENTIFIER_ROW_ID)};
			vector<LogicalType> scan_types {key_type, src_type, dst_type, LogicalType::ROW_TYPE};
			auto &tx = DuckTransaction::Get(context, duck_table->catalog);
			TableScanState scan_state;
			duck_table->GetStorage().InitializeScan(context, tx, scan_state, storage_ids);
			DataChunk chunk;
			chunk.Initialize(context, scan_types);

			auto is_base_edge_of_part = [&](uint64_t eid) -> bool {
				if (ep.ids_match_rowids) {
					return ep.row_count > 0 && eid >= ep.min_id && eid <= ep.max_id;
				}
				auto it = snapshot->noncontiguous_edge_row_ids.find(eid);
				return it != snapshot->noncontiguous_edge_row_ids.end() && it->second.first == part_idx;
			};

			vector<uint8_t> seen_contig;
			unordered_set<uint64_t> seen_base_eids;
			unordered_set<uint64_t> seen_delta_eids;
			if (ep.ids_match_rowids && ep.row_count > 0) {
				seen_contig.assign(NumericCast<idx_t>(ep.row_count), 0);
			}

			while (true) {
				chunk.Reset();
				duck_table->GetStorage().Scan(tx, chunk, scan_state);
				if (chunk.size() == 0) {
					break;
				}
				UnifiedVectorFormat eid_fmt, src_fmt, dst_fmt, rid_fmt;
				chunk.data[0].ToUnifiedFormat(eid_fmt);
				chunk.data[1].ToUnifiedFormat(src_fmt);
				chunk.data[2].ToUnifiedFormat(dst_fmt);
				chunk.data[3].ToUnifiedFormat(rid_fmt);
				for (idx_t r = 0; r < chunk.size(); r++) {
					const auto ei = eid_fmt.sel->get_index(r);
					const auto si = src_fmt.sel->get_index(r);
					const auto di = dst_fmt.sel->get_index(r);
					if (!eid_fmt.validity.RowIsValid(ei) || !src_fmt.validity.RowIsValid(si) ||
					    !dst_fmt.validity.RowIsValid(di)) {
						return {nullptr, nullptr};
					}
					const uint64_t eid = ReadUint64Cell(chunk.data[0], eid_fmt, r);
					const uint64_t src_id = ReadUint64Cell(chunk.data[1], src_fmt, r);
					const uint64_t dst_id = ReadUint64Cell(chunk.data[2], dst_fmt, r);
					const uint64_t row_id = ReadUint64Cell(chunk.data[3], rid_fmt, r);
					tx_delta->deleted_edge_ids.erase(eid);
					if (is_base_edge_of_part(eid)) {
						if (ep.ids_match_rowids) {
							seen_contig[NumericCast<idx_t>(eid - ep.min_id)] = 1;
							if (row_id != eid - ep.min_id) {
								tx_delta->edge_partition_row_ids[eid] = {NumericCast<uint32_t>(part_idx), row_id};
							}
						} else {
							seen_base_eids.insert(eid);
							tx_delta->edge_partition_row_ids[eid] = {NumericCast<uint32_t>(part_idx), row_id};
						}
					} else {
						auto dit = tx_delta->edge_partition_row_ids.find(eid);
						if (dit != tx_delta->edge_partition_row_ids.end()) {
							seen_delta_eids.insert(eid);
							dit->second = {NumericCast<uint32_t>(part_idx), row_id};
						} else {
							idx_t src_ord = 0;
							idx_t dst_ord = 0;
							if (!CsrTryGetOrdinal(*snapshot, tx_delta.get(), src_id, src_ord) ||
							    !CsrTryGetOrdinal(*snapshot, tx_delta.get(), dst_id, dst_ord)) {
								return {nullptr, nullptr};
							}
							tx_delta->outgoing[src_ord].push_back({dst_ord, eid, edge_label_id});
							tx_delta->incoming[dst_ord].push_back({src_ord, eid, edge_label_id});
							tx_delta->edge_partition_row_ids[eid] = {NumericCast<uint32_t>(part_idx), row_id};
							seen_delta_eids.insert(eid);
							tx_delta->edge_count++;
						}
					}
				}
			}

			if (ep.ids_match_rowids) {
				for (uint64_t k = 0; k < ep.row_count; k++) {
					if (!seen_contig[NumericCast<idx_t>(k)]) {
						tx_delta->deleted_edge_ids.insert(ep.min_id + k);
					}
				}
			} else {
				for (const auto &entry : snapshot->noncontiguous_edge_row_ids) {
					if (entry.second.first == part_idx && seen_base_eids.find(entry.first) == seen_base_eids.end()) {
						tx_delta->deleted_edge_ids.insert(entry.first);
					}
				}
			}
			for (const auto &entry : tx_delta->edge_partition_row_ids) {
				if (entry.second.first == part_idx && !is_base_edge_of_part(entry.first) &&
				    seen_delta_eids.find(entry.first) == seen_delta_eids.end()) {
					tx_delta->deleted_edge_ids.insert(entry.first);
				}
			}
		}

		return {snapshot, tx_delta};
	}

	// Wide managed graph: fast O(1) reuse when no writes touched its tables in or before this transaction.
	auto v_table = ResolveDuckTable(context, snapshot->vertex_catalog_name, snapshot->vertex_schema_name,
	                                snapshot->vertex_table_name);
	auto e_table =
	    ResolveDuckTable(context, snapshot->edge_catalog_name, snapshot->edge_schema_name, snapshot->edge_table_name);
	if (!v_table || !e_table) {
		return {nullptr, nullptr};
	}
	const bool v_dirty =
	    global_prepared_dirty ||
	    LocalStorage::Get(context, v_table->catalog).GetStorage(v_table->GetStorage()) != nullptr ||
	    (observer && observer->planned_table_writes.count(snapshot->vertex_table_key) > 0) ||
	    ReadCsrTableWriteGeneration(context, snapshot->vertex_table_key) != snapshot->vertex_write_generation;
	const bool e_dirty =
	    global_prepared_dirty ||
	    LocalStorage::Get(context, e_table->catalog).GetStorage(e_table->GetStorage()) != nullptr ||
	    (observer && observer->planned_table_writes.count(snapshot->edge_table_key) > 0) ||
	    ReadCsrTableWriteGeneration(context, snapshot->edge_table_key) != snapshot->edge_write_generation;
	if (!v_dirty && !e_dirty) {
		return {snapshot, base_delta};
	}
	return {nullptr, nullptr};
}

static GqlCsrLease GqlGetCsrLease(ClientContext &context, const string &graph_name) {
	auto storage = GetDerivedGraphStorageState(context);
	storage->acquisition_count++;
	if (!context.transaction.IsAutoCommit()) {
		auto leases = context.registered_state->GetOrCreate<GqlCsrQueryLeases>("gql_csr_query_leases");
		{
			lock_guard<mutex> guard(leases->lock);
			auto entry = leases->leases.find(graph_name);
			if (entry != leases->leases.end()) {
				return entry->second;
			}
		}
		auto lease = TryBuildTransactionCsrLease(context, graph_name, *storage);
		if (!lease.snapshot) {
			throw NotImplementedException("CSR algorithms are not eligible inside an explicit transaction");
		}
		lock_guard<mutex> guard(leases->lock);
		leases->leases[graph_name] = lease;
		return lease;
	}
	return AcquireFullLease(context, graph_name, *storage);
}

shared_ptr<const GqlCsrSnapshot> GqlGetCsrSnapshot(ClientContext &context, const string &graph_name) {
	return GqlGetCsrLease(context, graph_name).snapshot;
}

shared_ptr<const GqlCsrSnapshot> GqlGetUnchangedCsrSnapshot(ClientContext &context, const string &graph_name) {
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("CSR algorithms are not eligible inside an explicit transaction");
	}
	auto storage = GetDerivedGraphStorageState(context);
	storage->acquisition_count++;
	return GetPreparedTableSnapshot(context, graph_name, *storage, GQL_CSR_FULL);
}

// Materializes a private, compact CSR snapshot merging a committed base snapshot with a
// transaction-local delta (inserts + vertex/edge tombstones) so graph algorithms can run
// inside explicit transactions without branching on deltas in their hot loops.
static shared_ptr<GqlCsrSnapshot> MaterializeSnapshotWithDelta(ClientContext &context, const GqlCsrSnapshot &base,
                                                               const GqlCsrDelta &delta,
                                                               GqlCsrCapabilities capabilities) {
	auto out = make_shared_ptr<GqlCsrSnapshot>();
	const auto most_vertices = base.vertex_ids.size() + delta.vertex_ids.size();
	const auto most_edges = base.edge_count + delta.edge_count;
	const auto purpose = "Reading a graph changed by this transaction";
	// Per vertex: its identifier, ordinal, offsets, degree and labels. Per edge and direction: its neighbor,
	// identifier and label.
	out->heap_memory.Grow(context, most_vertices * 96 + most_edges * 2 * (2 * sizeof(uint64_t) + sizeof(uint32_t)),
	                      purpose);
	GqlMemoryReservation scratch;
	scratch.Grow(context, most_vertices * 64 + most_edges * 4 * sizeof(uint64_t), purpose);
	out->capabilities = base.capabilities | capabilities;
	out->graph_id = base.graph_id;
	out->graph_version = base.graph_version;
	out->schema_version = base.schema_version;
	out->label_ids = base.label_ids;
	out->supports_delta = false;

	const idx_t base_v = base.vertex_ids.size();
	const idx_t delta_v = delta.vertex_ids.size();
	const idx_t total_old_v = base_v + delta_v;
	vector<idx_t> old_to_new(total_old_v, DConstants::INVALID_INDEX);

	const bool check_del_v = delta.HasDeletedVertices();
	const bool check_del_e = delta.HasDeletedEdges();
	const bool has_vlabels = base.vertex_label_offsets.size() == base_v + 1;

	vector<vector<uint32_t>> new_vlabels;
	out->vertex_ids.reserve(total_old_v);
	new_vlabels.reserve(total_old_v);

	for (idx_t ord = 0; ord < base_v; ord++) {
		const uint64_t vid = base.vertex_ids[ord];
		if (check_del_v && delta.IsVertexDeleted(vid)) {
			continue;
		}
		const idx_t new_ord = out->vertex_ids.size();
		old_to_new[ord] = new_ord;
		out->vertex_ids.push_back(vid);
		out->ordinal_by_id.emplace(vid, new_ord);
		vector<uint32_t> labels;
		if (has_vlabels) {
			const auto ls = base.vertex_label_offsets[ord];
			const auto le = base.vertex_label_offsets[ord + 1];
			labels.reserve(le - ls);
			for (idx_t p = ls; p < le; p++) {
				labels.push_back(base.vertex_label_ids[p]);
			}
		}
		new_vlabels.push_back(std::move(labels));
	}
	for (idx_t d = 0; d < delta_v; d++) {
		const uint64_t vid = delta.vertex_ids[d];
		if (check_del_v && delta.IsVertexDeleted(vid)) {
			continue;
		}
		const idx_t new_ord = out->vertex_ids.size();
		old_to_new[base_v + d] = new_ord;
		out->vertex_ids.push_back(vid);
		out->ordinal_by_id.emplace(vid, new_ord);
		new_vlabels.push_back(d < delta.vertex_labels.size() ? delta.vertex_labels[d] : vector<uint32_t>());
	}

	const idx_t new_v = out->vertex_ids.size();
	out->vertex_label_offsets.resize(new_v + 1);
	idx_t label_cursor = 0;
	for (idx_t v = 0; v < new_v; v++) {
		out->vertex_label_offsets[v] = label_cursor;
		for (auto lid : new_vlabels[v]) {
			out->vertex_label_ids.push_back(lid);
			label_cursor++;
		}
	}
	out->vertex_label_offsets[new_v] = label_cursor;

	struct LiveEdge {
		idx_t src;
		idx_t dst;
		uint64_t eid;
		uint32_t lid;
	};
	vector<LiveEdge> live_edges;
	live_edges.reserve(base.edge_count + delta.edge_count);

	const bool has_eids = !base.outgoing_edge_ids.empty();
	const bool has_elabels = base.outgoing_label_ids.size() == base.edge_count;
	for (idx_t old_src = 0; old_src < base_v; old_src++) {
		const idx_t new_src = old_to_new[old_src];
		if (new_src == DConstants::INVALID_INDEX) {
			continue;
		}
		const idx_t es = base.outgoing_offsets[old_src];
		const idx_t ee = base.outgoing_offsets[old_src + 1];
		for (idx_t p = es; p < ee; p++) {
			const idx_t old_dst = base.outgoing_neighbors[p];
			const idx_t new_dst = old_dst < total_old_v ? old_to_new[old_dst] : DConstants::INVALID_INDEX;
			if (new_dst == DConstants::INVALID_INDEX) {
				continue;
			}
			const uint64_t eid = has_eids ? base.outgoing_edge_ids[p] : 0;
			if (check_del_e && has_eids && delta.IsEdgeDeleted(eid)) {
				continue;
			}
			const uint32_t lid = has_elabels ? base.outgoing_label_ids[p] : 0;
			live_edges.push_back({new_src, new_dst, eid, lid});
		}
	}
	for (const auto &entry : delta.outgoing) {
		const idx_t old_src = entry.first;
		const idx_t new_src = old_src < total_old_v ? old_to_new[old_src] : DConstants::INVALID_INDEX;
		if (new_src == DConstants::INVALID_INDEX) {
			continue;
		}
		for (const auto &edge : entry.second) {
			const idx_t new_dst = edge.neighbor < total_old_v ? old_to_new[edge.neighbor] : DConstants::INVALID_INDEX;
			if (new_dst == DConstants::INVALID_INDEX) {
				continue;
			}
			if (check_del_e && delta.IsEdgeDeleted(edge.edge_id)) {
				continue;
			}
			live_edges.push_back({new_src, new_dst, edge.edge_id, edge.label_id});
		}
	}

	const idx_t new_e = live_edges.size();
	out->edge_count = new_e;
	const bool compact_nbrs = new_v <= NumericLimits<uint32_t>::Maximum();
	out->outgoing_offsets.assign(new_v + 1, 0);
	out->incoming_offsets.assign(new_v + 1, 0);
	out->outgoing_degrees.Resize(new_v, compact_nbrs);
	for (const auto &e : live_edges) {
		out->outgoing_offsets[e.src + 1]++;
		out->incoming_offsets[e.dst + 1]++;
	}
	for (idx_t v = 0; v < new_v; v++) {
		out->outgoing_degrees.Set(v, out->outgoing_offsets[v + 1]);
		out->outgoing_offsets[v + 1] += out->outgoing_offsets[v];
		out->incoming_offsets[v + 1] += out->incoming_offsets[v];
	}
	out->outgoing_neighbors.Resize(new_e, compact_nbrs);
	out->incoming_neighbors.Resize(new_e, compact_nbrs);
	out->outgoing_edge_ids.Resize(new_e, false);
	out->incoming_edge_ids.Resize(new_e, false);
	out->outgoing_label_ids.Reset(new_e, false, 0);
	out->incoming_label_ids.Reset(new_e, false, 0);

	vector<uint64_t> out_cursor(new_v);
	vector<uint64_t> in_cursor(new_v);
	for (idx_t v = 0; v < new_v; v++) {
		out_cursor[v] = out->outgoing_offsets[v];
		in_cursor[v] = out->incoming_offsets[v];
	}
	for (const auto &e : live_edges) {
		const auto op = out_cursor[e.src]++;
		out->outgoing_neighbors.Set(op, e.dst);
		out->outgoing_edge_ids.Set(op, e.eid);
		out->outgoing_label_ids.Set(op, e.lid);
		const auto ip = in_cursor[e.dst]++;
		out->incoming_neighbors.Set(ip, e.src);
		out->incoming_edge_ids.Set(ip, e.eid);
		out->incoming_label_ids.Set(ip, e.lid);
	}
	out->memory_bytes = out->outgoing_offsets.AllocatedBytes() + out->outgoing_neighbors.AllocatedBytes() +
	                    out->incoming_offsets.AllocatedBytes() + out->incoming_neighbors.AllocatedBytes();
	return out;
}

shared_ptr<const GqlCsrSnapshot> GqlGetOrBuildCsrSnapshot(ClientContext &context, const string &graph_name,
                                                          GqlCsrCapabilities capabilities, bool *built,
                                                          const string &weight_property) {
	capabilities = NormalizeCsrCapabilities(capabilities);
	if (built) {
		*built = false;
	}
	auto storage = GetDerivedGraphStorageState(context);
	storage->acquisition_count++;
	if (!context.transaction.IsAutoCommit()) {
		if (!weight_property.empty()) {
			throw NotImplementedException("CSR algorithms are not eligible inside an explicit transaction");
		}
		auto lease = TryBuildTransactionCsrLease(context, graph_name, *storage);
		if (!lease.snapshot) {
			throw NotImplementedException("CSR algorithms are not eligible inside an explicit transaction");
		}
		const bool has_delta = lease.delta && (lease.delta->HasDeletedVertices() || lease.delta->HasDeletedEdges() ||
		                                       !lease.delta->vertex_ids.empty() || lease.delta->edge_count > 0);
		if (!has_delta && CsrHasCapabilities(lease.snapshot->capabilities, capabilities)) {
			return lease.snapshot;
		}
		if (!has_delta) {
			GqlCsrDelta empty_delta;
			return MaterializeSnapshotWithDelta(context, *lease.snapshot, empty_delta, capabilities);
		}
		return MaterializeSnapshotWithDelta(context, *lease.snapshot, *lease.delta, capabilities);
	}
	bool performed_build = false;
	bool tried_saved = false;
	while (true) {
		Connection connection(*context.db);
		auto graph = ReadGraphVersion(connection, graph_name);
		{
			lock_guard<mutex> guard(storage->lock);
			auto snapshot = FindPreparedTableSnapshotLocked(context, *storage, graph, capabilities,
			                                                StringUtil::Lower(weight_property));
			if (snapshot) {
				if (built) {
					*built = performed_build;
				}
				return snapshot;
			}
		}
		// A saved CSR is the same as a build when no write has followed it.
		const auto usable = weight_property.empty() && (GQL_CSR_FULL & capabilities) == capabilities;
		if (usable && !tried_saved && TryLoadSavedSnapshot(context, graph.graph_id, *storage)) {
			tried_saved = true;
			continue;
		}
		performed_build |=
		    BuildAndPublishTableSnapshot(context, *storage, graph.graph_id, graph_name, capabilities, weight_property);
	}
}

bool GqlCsrFitsMemory(ClientContext &context, const GqlCsrSnapshot &snapshot) {
	// The rest of the query, which can spill, runs in the other half.
	return snapshot.memory_bytes <= BufferManager::GetBufferManager(context).GetMaxMemory() / 2;
}

void GqlHideCsrFromPlanner(ClientContext &context, bool hidden) {
	context.registered_state->GetOrCreate<GqlCsrQueryLeases>("gql_csr_query_leases")->hidden_from_planner = hidden;
}

shared_ptr<const GqlCsrSnapshot> GqlTryGetCsrSnapshot(ClientContext &context, const string &graph_name) {
	if (context.registered_state->GetOrCreate<GqlCsrQueryLeases>("gql_csr_query_leases")->hidden_from_planner) {
		return nullptr;
	}
	auto storage = GetDerivedGraphStorageState(context);
	if (!context.transaction.IsAutoCommit()) {
		try {
			return GqlGetCsrLease(context, graph_name).snapshot;
		} catch (const Exception &) {
			return nullptr;
		}
	}
	try {
		return AcquireFullLease(context, graph_name, *storage).snapshot;
	} catch (const InvalidInputException &) {
		return nullptr;
	}
}

struct CsrBindData : TableFunctionData {
	bool endpoint_statistics = false;
	bool persist = true;
	string graph_name;
	string weight_property;
	uint64_t vertex_id = 0;
	string direction;
};

struct CsrVerticesBindData : TableFunctionData {
	string graph_name;
	string label;
	idx_t estimated_count = 0;
};

static bool TryCsrVertexLabelRange(const GqlCsrSnapshot &snapshot, const string &label, idx_t &start, idx_t &end) {
	auto entry = snapshot.label_ids.find(StringUtil::Lower(label));
	if (entry == snapshot.label_ids.end() || entry->second + 1 >= snapshot.vertex_label_posting_offsets.size()) {
		start = 0;
		end = 0;
		return false;
	}
	start = NumericCast<idx_t>(snapshot.vertex_label_posting_offsets[entry->second]);
	end = NumericCast<idx_t>(snapshot.vertex_label_posting_offsets[entry->second + 1]);
	return true;
}

static unique_ptr<FunctionData> CsrVerticesBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<CsrVerticesBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	result->label = StringUtil::Lower(input.inputs[1].GetValue<string>());
	if (result->label.empty()) {
		throw BinderException("GQL CSR vertex lookup requires one node label");
	}
	auto snapshot = GqlGetCsrSnapshot(context, result->graph_name);
	idx_t start;
	idx_t end;
	TryCsrVertexLabelRange(*snapshot, result->label, start, end);
	result->estimated_count = end - start;
	names = {"__gql_id"};
	return_types = {LogicalType::UBIGINT};
	return std::move(result);
}

struct CsrVerticesState : GlobalTableFunctionState {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
	const vector<uint64_t> *delta_vertices = nullptr;
	idx_t cursor = 0;
	idx_t end = 0;
	idx_t delta_cursor = 0;
};

static unique_ptr<GlobalTableFunctionState> CsrVerticesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<CsrVerticesBindData>();
	auto result = make_uniq<CsrVerticesState>();
	auto lease = GqlGetCsrLease(context, data.graph_name);
	result->snapshot = lease.snapshot;
	result->delta = lease.delta;
	TryCsrVertexLabelRange(*result->snapshot, data.label, result->cursor, result->end);
	auto label = result->snapshot->label_ids.find(data.label);
	if (result->delta && label != result->snapshot->label_ids.end()) {
		auto vertices = result->delta->vertex_ids_by_label.find(label->second);
		if (vertices != result->delta->vertex_ids_by_label.end()) {
			result->delta_vertices = &vertices->second;
		}
	}
	return std::move(result);
}

static void CsrVerticesFunction(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CsrVerticesState>();
	const auto *delta = state.delta.get();
	const bool check_del = delta && delta->HasDeletedVertices();
	idx_t count = 0;
	if (!check_del) {
		count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.end - state.cursor);
		for (idx_t index = 0; index < count; index++) {
			auto vertex = state.snapshot->vertex_label_postings[state.cursor + index];
			output.SetValue(0, index, Value::UBIGINT(state.snapshot->vertex_ids[vertex]));
		}
		state.cursor += count;
		if (state.delta_vertices) {
			const auto delta_count =
			    MinValue<idx_t>(STANDARD_VECTOR_SIZE - count, state.delta_vertices->size() - state.delta_cursor);
			for (idx_t index = 0; index < delta_count; index++) {
				output.SetValue(0, count + index, Value::UBIGINT((*state.delta_vertices)[state.delta_cursor + index]));
			}
			state.delta_cursor += delta_count;
			count += delta_count;
		}
	} else {
		while (state.cursor < state.end && count < STANDARD_VECTOR_SIZE) {
			auto vertex = state.snapshot->vertex_label_postings[state.cursor++];
			auto vid = state.snapshot->vertex_ids[vertex];
			if (delta->IsVertexDeleted(vid)) {
				continue;
			}
			output.SetValue(0, count++, Value::UBIGINT(vid));
		}
		if (state.delta_vertices) {
			while (state.delta_cursor < state.delta_vertices->size() && count < STANDARD_VECTOR_SIZE) {
				auto vid = (*state.delta_vertices)[state.delta_cursor++];
				if (delta->IsVertexDeleted(vid)) {
					continue;
				}
				output.SetValue(0, count++, Value::UBIGINT(vid));
			}
		}
	}
	output.SetChildCardinality(count);
}

static unique_ptr<NodeStatistics> CsrVerticesCardinality(ClientContext &, const FunctionData *bind_data) {
	auto &data = bind_data->Cast<CsrVerticesBindData>();
	return make_uniq<NodeStatistics>(data.estimated_count, data.estimated_count);
}

static unique_ptr<FunctionData> NeighborsBind(ClientContext &, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<CsrBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	auto vertex_id = input.inputs[1].GetValue<int64_t>();
	if (vertex_id < 0) {
		throw BinderException("GQL vertex ID must be non-negative");
	}
	result->vertex_id = NumericCast<uint64_t>(vertex_id);
	result->direction = StringUtil::Lower(input.inputs[2].GetValue<string>());
	if (result->direction != "out" && result->direction != "in") {
		throw BinderException("GQL CSR direction must be 'out' or 'in'");
	}
	names = {"neighbor_id", "edge_id"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT};
	return std::move(result);
}

struct NeighborRowsState : GlobalTableFunctionState {
	bool initialized = false;
	idx_t offset = 0;
	vector<pair<uint64_t, uint64_t>> rows;
};

static unique_ptr<GlobalTableFunctionState> NeighborsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<NeighborRowsState>();
}

static void NeighborsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<NeighborRowsState>();
	if (!state.initialized) {
		auto &data = input.bind_data->Cast<CsrBindData>();
		auto lease = GqlGetCsrLease(context, data.graph_name);
		const auto &snapshot = lease.snapshot;
		const auto *delta = lease.delta.get();
		idx_t vertex;
		if (CsrTryGetOrdinal(*snapshot, delta, data.vertex_id, vertex)) {
			const bool outgoing = data.direction == "out";
			const bool check_del_v = delta && delta->HasDeletedVertices();
			const bool check_del_e = delta && delta->HasDeletedEdges();
			if (vertex < snapshot->vertex_ids.size()) {
				const auto &offsets = outgoing ? snapshot->outgoing_offsets : snapshot->incoming_offsets;
				const auto &neighbors = outgoing ? snapshot->outgoing_neighbors : snapshot->incoming_neighbors;
				const auto &edge_ids = outgoing ? snapshot->outgoing_edge_ids : snapshot->incoming_edge_ids;
				for (idx_t index = offsets[vertex]; index < offsets[vertex + 1]; index++) {
					const auto eid = edge_ids[index];
					if (check_del_e && delta->IsEdgeDeleted(eid)) {
						continue;
					}
					const auto nbr_id = snapshot->vertex_ids[neighbors[index]];
					if (check_del_v && delta->IsVertexDeleted(nbr_id)) {
						continue;
					}
					state.rows.emplace_back(nbr_id, eid);
				}
			}
			if (const auto *edges = CsrDeltaEdges(delta, vertex, outgoing)) {
				for (const auto &edge : *edges) {
					if (check_del_e && delta->IsEdgeDeleted(edge.edge_id)) {
						continue;
					}
					const auto nbr_id = CsrVertexId(*snapshot, delta, edge.neighbor);
					if (check_del_v && delta->IsVertexDeleted(nbr_id)) {
						continue;
					}
					state.rows.emplace_back(nbr_id, edge.edge_id);
				}
			}
		}
		state.initialized = true;
	}
	auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.offset);
	for (idx_t index = 0; index < count; index++) {
		output.SetValue(0, index, Value::UBIGINT(state.rows[state.offset + index].first));
		output.SetValue(1, index, Value::UBIGINT(state.rows[state.offset + index].second));
	}
	state.offset += count;
	output.SetChildCardinality(count);
}

struct CsrExpandLocalState : LocalTableFunctionState {
	CsrExpandLocalState() : selection(STANDARD_VECTOR_SIZE) {
	}

	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
	//! Delta edges of the current row, emitted after its adjacency range.
	const vector<GqlCsrDeltaEdge> *delta_edges = nullptr;
	idx_t delta_cursor = 0;
	string graph_name;
	string direction;
	string edge_label;
	string raw_edge_label;
	string raw_neighbor_label;
	//! Input row whose adjacency range is being emitted, and the next one to start.
	idx_t current_row = 0;
	idx_t next_row = 0;
	idx_t cursor = 0;
	idx_t end = 0;
	bool input_ready = false;
	bool active = false;
	bool outgoing = true;
	bool label_exists = true;
	uint32_t label_id = 0;
	bool filter_neighbors = false;
	bool neighbor_label_exists = true;
	vector<uint32_t> neighbor_label_ids;
	uint64_t vertex_id = 0;
	//! Active L2-resident typed CSR slices for the current seed row (partitioned managed fast path).
	bool using_typed_slices = false;
	vector<const GqlTypedCsrSlice *> active_slices;
	idx_t active_slice_pos = 0;
	uint32_t slice_cursor = 0;
	uint32_t slice_end = 0;
	//! Cached typed slices for the current (graph, edge_label, direction, neighbor_label) tuple.
	bool cached_slices_valid = false;
	bool cached_all_typed = false;
	vector<const GqlTypedCsrSlice *> cached_slices;
	bool chunk_uniform = false;
	SelectionVector selection;
};

static unique_ptr<FunctionData> CsrExpandBind(ClientContext &, TableFunctionBindInput &,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::VARCHAR};
	return make_uniq<GqlBatchedInOutBindData>();
}

struct CsrExpandGlobalState : GlobalTableFunctionState {
	// A physical expansion operator may receive many one-row lateral inputs and
	// may create several local states. Pin one immutable snapshot per graph for
	// the operator lifetime so seed processing never repeats catalog/version
	// validation.
	mutex lock;
	unordered_map<string, GqlCsrLease> leases;
	//! Graphs without a prepared CSR, whose path searches load what they walk.
	unordered_map<string, shared_ptr<const GqlTableGraphBinding>> topology_sources;
	idx_t neighborhoods = 0;
};

static unique_ptr<GlobalTableFunctionState> CsrExpandGlobalInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<CsrExpandGlobalState>();
}

static unique_ptr<LocalTableFunctionState> CsrExpandLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                              GlobalTableFunctionState *) {
	return make_uniq<CsrExpandLocalState>();
}

static GqlCsrLease AcquireCsrOperatorLease(ExecutionContext &context, CsrExpandGlobalState &global,
                                           const string &graph_name) {
	lock_guard<mutex> guard(global.lock);
	auto entry = global.leases.find(graph_name);
	if (entry != global.leases.end()) {
		return entry->second;
	}
	auto lease = GqlGetCsrLease(context.client, graph_name);
	global.leases.emplace(graph_name, lease);
	return lease;
}

// The topology for one path search: the prepared CSR if there is one, else on demand from DuckLake.
static GqlCsrLease AcquireCsrPathLease(ExecutionContext &context, CsrExpandGlobalState &global,
                                       const string &graph_name, const GqlTopologyRequest &request) {
	lock_guard<mutex> guard(global.lock);
	auto entry = global.leases.find(graph_name);
	if (entry != global.leases.end()) {
		return entry->second;
	}
	auto source = global.topology_sources.find(graph_name);
	if (source == global.topology_sources.end()) {
		auto graph = GqlGetTopologySource(context.client, graph_name);
		if (graph) {
			auto prepared = GqlTryGetCsrSnapshot(context.client, graph_name);
			if (prepared && prepared->source_snapshot_id == graph->source_snapshot_id) {
				graph.reset();
			}
		}
		if (!graph) {
			auto lease = GqlGetCsrLease(context.client, graph_name);
			global.leases.emplace(graph_name, lease);
			return lease;
		}
		source = global.topology_sources.emplace(graph_name, std::move(graph)).first;
	}
	return {GqlLoadTopology(context.client, *source->second, request, global.neighborhoods), nullptr};
}

static bool SameString(const string_t &value, const string &other) {
	return value.GetSize() == other.size() && memcmp(value.GetData(), other.data(), other.size()) == 0;
}

// Emits the input columns a lateral join expects back, aligned with the output.
static void EmitBatchedPassthrough(const GqlBatchedInOutBindData &bind, DataChunk &input, DataChunk &output,
                                   const SelectionVector &selection, idx_t count) {
	const auto base = output.ColumnCount() - bind.passthrough_input.size();
	for (idx_t index = 0; index < bind.passthrough_input.size(); index++) {
		output.data[base + index].Slice(input.data[bind.passthrough_input[index]], selection, count);
	}
}

//! Starts the adjacency range of one input row. Returns false when the row
//! changes the edge label, so the caller can flush its constant type column.
static void RefreshCachedTypedSlices(CsrExpandLocalState &state) {
	state.cached_slices.clear();
	state.cached_all_typed = false;
	state.cached_slices_valid = true;
	if (!state.snapshot || !state.label_exists || (state.filter_neighbors && !state.neighbor_label_exists)) {
		return;
	}
	const auto &snapshot = *state.snapshot;
	if (!snapshot.partitioned_managed || snapshot.typed_csr_slices.empty()) {
		return;
	}
	auto slice_it = snapshot.typed_csr_by_edge_label.find(state.label_id);
	if (slice_it == snapshot.typed_csr_by_edge_label.end()) {
		return;
	}
	for (const auto slice_idx : slice_it->second) {
		const auto &slice = snapshot.typed_csr_slices[slice_idx];
		const auto &offsets = state.outgoing ? slice.out_offsets : slice.in_offsets;
		if (offsets.empty()) {
			state.cached_slices.clear();
			return;
		}
		if (state.filter_neighbors) {
			const auto nbr_vpart_idx = state.outgoing ? slice.dst_vpart_idx : slice.src_vpart_idx;
			const auto &nbr_labels = snapshot.vertex_partitions[nbr_vpart_idx].static_label_ids;
			bool matches_all = true;
			for (const auto req_lbl : state.neighbor_label_ids) {
				if (std::find(nbr_labels.begin(), nbr_labels.end(), req_lbl) == nbr_labels.end()) {
					matches_all = false;
					break;
				}
			}
			if (!matches_all) {
				continue;
			}
		}
		state.cached_slices.push_back(&slice);
	}
	state.cached_all_typed = true;
}

static void ConfigureCsrExpansionMeta(ExecutionContext &context, CsrExpandGlobalState &global,
                                      CsrExpandLocalState &state, const string_t &raw_graph,
                                      const string_t &raw_direction, const string_t &raw_label, bool has_neighbor_col,
                                      bool neighbor_valid, const string_t *raw_neighbor) {
	bool meta_changed = false;
	if (!SameString(raw_direction, state.direction)) {
		state.direction = raw_direction.GetString();
		auto direction = StringUtil::Lower(state.direction);
		if (direction != "out" && direction != "in") {
			throw InvalidInputException("GQL CSR expansion direction must be 'out' or 'in'");
		}
		state.outgoing = direction == "out";
		meta_changed = true;
	}
	if (!state.snapshot || !SameString(raw_graph, state.graph_name)) {
		state.graph_name = raw_graph.GetString();
		auto lease = AcquireCsrOperatorLease(context, global, state.graph_name);
		state.snapshot = lease.snapshot;
		state.delta = lease.delta;
		state.raw_edge_label.clear();
		state.edge_label.clear();
		state.raw_neighbor_label.clear();
		state.filter_neighbors = false;
		state.neighbor_label_exists = true;
		meta_changed = true;
	}
	if (state.edge_label.empty() || !SameString(raw_label, state.raw_edge_label)) {
		state.raw_edge_label = raw_label.GetString();
		state.edge_label = StringUtil::Lower(state.raw_edge_label);
		if (state.edge_label.empty()) {
			throw InvalidInputException("GQL CSR expansion requires one edge label");
		}
		auto label = state.snapshot->label_ids.find(state.edge_label);
		state.label_exists = label != state.snapshot->label_ids.end();
		state.label_id = state.label_exists ? label->second : 0;
		meta_changed = true;
	}
	if (has_neighbor_col && !neighbor_valid) {
		if (!state.raw_neighbor_label.empty() || state.filter_neighbors) {
			state.raw_neighbor_label.clear();
			state.filter_neighbors = false;
			state.neighbor_label_exists = true;
			meta_changed = true;
		}
	} else if (has_neighbor_col && raw_neighbor) {
		if (!SameString(*raw_neighbor, state.raw_neighbor_label)) {
			state.raw_neighbor_label = raw_neighbor->GetString();
			const auto &snapshot = *state.snapshot;
			state.neighbor_label_exists = true;
			state.neighbor_label_ids.clear();
			for (const auto &name : StringUtil::Split(state.raw_neighbor_label, ';')) {
				auto label = snapshot.label_ids.find(StringUtil::Lower(name));
				state.neighbor_label_exists &= label != snapshot.label_ids.end();
				if (label != snapshot.label_ids.end()) {
					state.neighbor_label_ids.push_back(label->second);
				}
			}
			state.filter_neighbors = GqlCsrHasVertexLabels(snapshot);
			meta_changed = true;
		}
	}
	if (meta_changed || !state.cached_slices_valid) {
		RefreshCachedTypedSlices(state);
	}
}

static bool BeginCsrExpansionRow(ExecutionContext &context, const DataChunk &input, idx_t row, idx_t emitted,
                                 CsrExpandGlobalState &global, CsrExpandLocalState &state) {
	state.active = false;
	if (!FlatVector::Validity(input.data[0]).RowIsValid(row)) {
		return true;
	}
	auto &fields = StructVector::GetEntries(input.data[0]);
	if (fields.size() < 4 || !FlatVector::Validity(fields[0]).RowIsValid(row) ||
	    !FlatVector::Validity(fields[2]).RowIsValid(row) || !FlatVector::Validity(fields[3]).RowIsValid(row)) {
		throw InvalidInputException("GQL CSR expansion requires graph, direction, and edge label");
	}
	const auto &raw_label = FlatVector::GetData<string_t>(fields[3])[row];
	if (emitted > 0 && !SameString(raw_label, state.raw_edge_label)) {
		return false;
	}
	const bool has_nbr = fields.size() >= 5;
	const bool nbr_valid = has_nbr && FlatVector::Validity(fields[4]).RowIsValid(row);
	const string_t *raw_nbr = nbr_valid ? &FlatVector::GetData<string_t>(fields[4])[row] : nullptr;
	ConfigureCsrExpansionMeta(context, global, state, FlatVector::GetData<string_t>(fields[0])[row],
	                          FlatVector::GetData<string_t>(fields[2])[row], raw_label, has_nbr, nbr_valid, raw_nbr);
	if (!FlatVector::Validity(fields[1]).RowIsValid(row)) {
		return true;
	}
	state.vertex_id = FlatVector::GetData<uint64_t>(fields[1])[row];
	idx_t vertex;
	if (!CsrTryGetOrdinal(*state.snapshot, state.delta.get(), state.vertex_id, vertex)) {
		return true;
	}
	state.using_typed_slices = false;
	state.active_slices.clear();
	state.active_slice_pos = 0;
	state.slice_cursor = 0;
	state.slice_end = 0;
	const bool in_base = vertex < state.snapshot->vertex_ids.size();
	const auto &snapshot = *state.snapshot;
	if (in_base && state.cached_all_typed) {
		state.using_typed_slices = true;
		for (const auto *slice : state.cached_slices) {
			const auto base_id = state.outgoing ? slice->src_base_id : slice->dst_base_id;
			const auto cnt = state.outgoing ? slice->src_count : slice->dst_count;
			if (state.vertex_id < base_id || state.vertex_id >= base_id + cnt) {
				continue;
			}
			const auto &offsets = state.outgoing ? slice->out_offsets : slice->in_offsets;
			const auto local_v = NumericCast<uint32_t>(state.vertex_id - base_id);
			if (offsets[local_v] < offsets[local_v + 1]) {
				state.active_slices.push_back(slice);
			}
		}
		if (!state.active_slices.empty()) {
			const auto *first = state.active_slices[0];
			const auto base_id = state.outgoing ? first->src_base_id : first->dst_base_id;
			const auto &offsets = state.outgoing ? first->out_offsets : first->in_offsets;
			const auto local_v = NumericCast<uint32_t>(state.vertex_id - base_id);
			state.slice_cursor = offsets[local_v];
			state.slice_end = offsets[local_v + 1];
			if (row + 4 < input.size() && FlatVector::Validity(fields[1]).RowIsValid(row + 4)) {
				const auto next_id = FlatVector::GetData<uint64_t>(fields[1])[row + 4];
				const auto cnt = state.outgoing ? first->src_count : first->dst_count;
				if (next_id >= base_id && next_id < base_id + cnt) {
					GqlPrefetchRead(&offsets[next_id - base_id]);
				}
			}
		}
	}
	if (!state.using_typed_slices) {
		const auto &offsets = state.outgoing ? snapshot.outgoing_offsets : snapshot.incoming_offsets;
		state.cursor = in_base ? offsets[vertex] : 0;
		state.end = in_base ? offsets[vertex + 1] : 0;
	} else {
		state.cursor = 0;
		state.end = 0;
	}
	state.delta_edges = CsrDeltaEdges(state.delta.get(), vertex, state.outgoing);
	state.delta_cursor = 0;
	state.active = state.label_exists && (!state.filter_neighbors || state.neighbor_label_exists) &&
	               ((state.using_typed_slices && !state.active_slices.empty()) || state.cursor < state.end ||
	                (state.delta_edges && !state.delta_edges->empty()));
	state.current_row = row;
	return true;
}

// Emits whole vectors across input rows. Stopping after each seed would make all
// downstream operators run a vectorized loop per seed instead of per 2048 rows.
static OperatorResultType CsrExpandFunction(ExecutionContext &context, TableFunctionInput &data_p, DataChunk &input,
                                            DataChunk &output) {
	auto &state = data_p.local_state->Cast<CsrExpandLocalState>();
	auto &global = data_p.global_state->Cast<CsrExpandGlobalState>();
	auto &bind = data_p.bind_data->Cast<GqlBatchedInOutBindData>();
	if (input.ColumnCount() < 1) {
		throw InternalException("GQL CSR expansion requires a struct input column");
	}
	if (!state.input_ready) {
		state.chunk_uniform = false;
		if (input.size() > 0 && (input.data[0].GetVectorType() == VectorType::FLAT_VECTOR ||
		                         input.data[0].GetVectorType() == VectorType::CONSTANT_VECTOR)) {
			auto &raw_fields = StructVector::GetEntries(input.data[0]);
			if (raw_fields.size() >= 4 && raw_fields[0].GetVectorType() == VectorType::CONSTANT_VECTOR &&
			    raw_fields[2].GetVectorType() == VectorType::CONSTANT_VECTOR &&
			    raw_fields[3].GetVectorType() == VectorType::CONSTANT_VECTOR &&
			    (raw_fields.size() < 5 || raw_fields[4].GetVectorType() == VectorType::CONSTANT_VECTOR) &&
			    !ConstantVector::IsNull(raw_fields[0]) && !ConstantVector::IsNull(raw_fields[2]) &&
			    !ConstantVector::IsNull(raw_fields[3])) {
				const bool has_nbr = raw_fields.size() >= 5;
				const bool nbr_valid = has_nbr && !ConstantVector::IsNull(raw_fields[4]);
				const string_t *raw_nbr = nbr_valid ? ConstantVector::GetData<string_t>(raw_fields[4]) : nullptr;
				ConfigureCsrExpansionMeta(context, global, state, *ConstantVector::GetData<string_t>(raw_fields[0]),
				                          *ConstantVector::GetData<string_t>(raw_fields[2]),
				                          *ConstantVector::GetData<string_t>(raw_fields[3]), has_nbr, nbr_valid,
				                          raw_nbr);
				state.chunk_uniform = true;
			}
		}
		input.data[0].Flatten();
		state.next_row = 0;
		state.active = false;
		state.input_ready = true;
	}
	auto edge_output = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto source_output = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
	auto target_output = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	idx_t count = 0;
	bool label_changed = false;

	// Fast path: uniform chunk metadata, clean snapshot (no delta), single matching L2 typed CSR slice.
	// Eliminates per-row string checks, hash lookups, CsrTryGetOrdinal, and vector bookkeeping.
	if (state.chunk_uniform && state.cached_all_typed && state.cached_slices.size() == 1 && !state.delta &&
	    state.label_exists && (!state.filter_neighbors || state.neighbor_label_exists)) {
		const auto *slice = state.cached_slices[0];
		const bool outgoing = state.outgoing;
		const auto *offsets = (outgoing ? slice->out_offsets : slice->in_offsets).data();
		const auto *nbrs = (outgoing ? slice->out_neighbors : slice->in_neighbors).data();
		const auto &eids_vec = outgoing ? slice->out_edge_ids : slice->in_edge_ids;
		const auto *eids = eids_vec.empty() ? nullptr : eids_vec.data();
		const uint64_t base_id = outgoing ? slice->src_base_id : slice->dst_base_id;
		const uint64_t cnt = outgoing ? slice->src_count : slice->dst_count;
		const uint64_t nbr_base = outgoing ? slice->dst_base_id : slice->src_base_id;
		auto &fields = StructVector::GetEntries(input.data[0]);
		const auto *vid_data = FlatVector::GetData<uint64_t>(fields[1]);
		const auto &vid_validity = FlatVector::Validity(fields[1]);
		const auto &struct_validity = FlatVector::Validity(input.data[0]);
		const bool all_valid = vid_validity.AllValid() && struct_validity.AllValid();
		const idx_t input_size = input.size();
		while (count < STANDARD_VECTOR_SIZE) {
			if (!state.active) {
				while (state.next_row < input_size) {
					const idx_t r = state.next_row++;
					if (!all_valid && (!struct_validity.RowIsValid(r) || !vid_validity.RowIsValid(r))) {
						continue;
					}
					const uint64_t vid = vid_data[r];
					if (vid < base_id || vid >= base_id + cnt) {
						continue;
					}
					if (r + 8 < input_size) {
						const uint64_t pvid = vid_data[r + 8];
						if (pvid >= base_id && pvid < base_id + cnt) {
							GqlPrefetchRead(&offsets[pvid - base_id]);
						}
					}
					const uint32_t lv = static_cast<uint32_t>(vid - base_id);
					const uint32_t s = offsets[lv];
					const uint32_t e = offsets[lv + 1];
					if (s < e) {
						state.vertex_id = vid;
						state.current_row = r;
						state.slice_cursor = s;
						state.slice_end = e;
						state.active = true;
						break;
					}
				}
				if (!state.active) {
					break;
				}
			}
			const uint32_t avail = state.slice_end - state.slice_cursor;
			const idx_t take = MinValue<idx_t>(avail, STANDARD_VECTOR_SIZE - count);
			const uint32_t start = state.slice_cursor;
			const uint64_t vid = state.vertex_id;
			const idx_t cur_row = state.current_row;
			if (outgoing) {
				for (idx_t i = 0; i < take; i++) {
					const uint32_t idx = start + static_cast<uint32_t>(i);
					edge_output[count] = eids ? eids[idx] : 0;
					source_output[count] = vid;
					target_output[count] = nbr_base + nbrs[idx];
					state.selection.set_index(count, cur_row);
					count++;
				}
			} else {
				for (idx_t i = 0; i < take; i++) {
					const uint32_t idx = start + static_cast<uint32_t>(i);
					edge_output[count] = eids ? eids[idx] : 0;
					source_output[count] = nbr_base + nbrs[idx];
					target_output[count] = vid;
					state.selection.set_index(count, cur_row);
					count++;
				}
			}
			state.slice_cursor = start + static_cast<uint32_t>(take);
			if (state.slice_cursor >= state.slice_end) {
				state.active = false;
			}
		}
		if (count > 0) {
			output.data[3].Reference(Value(state.edge_label), count_t(count));
			EmitBatchedPassthrough(bind, input, output, state.selection, count);
		}
		output.SetChildCardinality(count);
		if (state.active || state.next_row < input_size) {
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
		state.input_ready = false;
		return OperatorResultType::NEED_MORE_INPUT;
	}

	while (count < STANDARD_VECTOR_SIZE) {
		if (!state.active) {
			if (state.next_row >= input.size()) {
				break;
			}
			if (!BeginCsrExpansionRow(context, input, state.next_row, count, global, state)) {
				label_changed = true;
				break;
			}
			state.next_row++;
			if (!state.active) {
				continue;
			}
		}
		const auto &snapshot = *state.snapshot;
		const auto *delta_ptr = state.delta.get();
		const bool has_deletions = delta_ptr && (delta_ptr->HasDeletedEdges() || delta_ptr->HasDeletedVertices());
		if (state.using_typed_slices) {
			while (state.active_slice_pos < state.active_slices.size() && count < STANDARD_VECTOR_SIZE) {
				const auto *slice = state.active_slices[state.active_slice_pos];
				const auto &nbrs = state.outgoing ? slice->out_neighbors : slice->in_neighbors;
				const auto &eids = state.outgoing ? slice->out_edge_ids : slice->in_edge_ids;
				const auto nbr_base = state.outgoing ? slice->dst_base_id : slice->src_base_id;
				const bool has_eids = !eids.empty();
				if (!has_deletions) {
					while (state.slice_cursor < state.slice_end && count < STANDARD_VECTOR_SIZE) {
						const auto idx = state.slice_cursor++;
						const auto neighbor_id = nbr_base + nbrs[idx];
						edge_output[count] = has_eids ? eids[idx] : 0;
						source_output[count] = state.outgoing ? state.vertex_id : neighbor_id;
						target_output[count] = state.outgoing ? neighbor_id : state.vertex_id;
						state.selection.set_index(count, state.current_row);
						count++;
					}
				} else {
					while (state.slice_cursor < state.slice_end && count < STANDARD_VECTOR_SIZE) {
						const auto idx = state.slice_cursor++;
						const auto eid = has_eids ? eids[idx] : 0;
						const auto neighbor_id = nbr_base + nbrs[idx];
						if ((has_eids && delta_ptr->IsEdgeDeleted(eid)) || delta_ptr->IsVertexDeleted(neighbor_id)) {
							continue;
						}
						edge_output[count] = eid;
						source_output[count] = state.outgoing ? state.vertex_id : neighbor_id;
						target_output[count] = state.outgoing ? neighbor_id : state.vertex_id;
						state.selection.set_index(count, state.current_row);
						count++;
					}
				}
				if (state.slice_cursor >= state.slice_end) {
					state.active_slice_pos++;
					if (state.active_slice_pos < state.active_slices.size()) {
						const auto *next = state.active_slices[state.active_slice_pos];
						const auto base_id = state.outgoing ? next->src_base_id : next->dst_base_id;
						const auto &offsets = state.outgoing ? next->out_offsets : next->in_offsets;
						const auto local_v = NumericCast<uint32_t>(state.vertex_id - base_id);
						state.slice_cursor = offsets[local_v];
						state.slice_end = offsets[local_v + 1];
					}
				}
			}
		} else {
			const auto &neighbors = state.outgoing ? snapshot.outgoing_neighbors : snapshot.incoming_neighbors;
			const auto &edge_ids = state.outgoing ? snapshot.outgoing_edge_ids : snapshot.incoming_edge_ids;
			const auto &label_ids = state.outgoing ? snapshot.outgoing_label_ids : snapshot.incoming_label_ids;
			while (state.cursor < state.end && count < STANDARD_VECTOR_SIZE) {
				auto index = state.cursor++;
				if (label_ids[index] != state.label_id) {
					continue;
				}
				const auto eid = edge_ids[index];
				if (has_deletions && delta_ptr->IsEdgeDeleted(eid)) {
					continue;
				}
				const auto neighbor = neighbors[index];
				auto neighbor_id = snapshot.vertex_ids[neighbor];
				if (has_deletions && delta_ptr->IsVertexDeleted(neighbor_id)) {
					continue;
				}
				if (state.filter_neighbors) {
					if (!CsrVertexHasLabels(snapshot, nullptr, neighbor, state.neighbor_label_ids)) {
						continue;
					}
				}
				edge_output[count] = eid;
				source_output[count] = state.outgoing ? state.vertex_id : neighbor_id;
				target_output[count] = state.outgoing ? neighbor_id : state.vertex_id;
				state.selection.set_index(count, state.current_row);
				count++;
			}
		}
		const bool base_done = state.using_typed_slices ? (state.active_slice_pos >= state.active_slices.size())
		                                                : (state.cursor >= state.end);
		if (state.delta_edges && base_done) {
			const auto *delta = state.delta.get();
			while (state.delta_cursor < state.delta_edges->size() && count < STANDARD_VECTOR_SIZE) {
				const auto &edge = (*state.delta_edges)[state.delta_cursor++];
				if (edge.label_id != state.label_id || (has_deletions && delta->IsEdgeDeleted(edge.edge_id)) ||
				    (state.filter_neighbors &&
				     !CsrVertexHasLabels(snapshot, delta, edge.neighbor, state.neighbor_label_ids))) {
					continue;
				}
				auto neighbor_id = CsrVertexId(snapshot, delta, edge.neighbor);
				if (has_deletions && delta->IsVertexDeleted(neighbor_id)) {
					continue;
				}
				edge_output[count] = edge.edge_id;
				source_output[count] = state.outgoing ? state.vertex_id : neighbor_id;
				target_output[count] = state.outgoing ? neighbor_id : state.vertex_id;
				state.selection.set_index(count, state.current_row);
				count++;
			}
		}
		state.active = !base_done || (state.delta_edges && state.delta_cursor < state.delta_edges->size());
	}
	if (count > 0) {
		output.data[3].Reference(Value(state.edge_label), count_t(count));
		EmitBatchedPassthrough(bind, input, output, state.selection, count);
	}
	output.SetChildCardinality(count);
	if (label_changed || state.active || state.next_row < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	state.input_ready = false;
	return OperatorResultType::NEED_MORE_INPUT;
}

static constexpr idx_t GQL_FETCH_COL_ABSENT = DConstants::INVALID_INDEX;
static constexpr idx_t GQL_FETCH_COL_STATIC_LABEL = DConstants::INVALID_INDEX - 1;
static constexpr idx_t GQL_FETCH_COL_CANONICAL_ID = DConstants::INVALID_INDEX - 2;

struct ElementFetchBindData : GqlBatchedInOutBindData {
	ElementFetchBindData(string graph_name_p, string element_kind_p, TableCatalogEntry *table_p)
	    : graph_name(std::move(graph_name_p)), element_kind(std::move(element_kind_p)), table(table_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<ElementFetchBindData>(graph_name, element_kind, table);
		result->column_ids = column_ids;
		result->projected = projected;
		result->partitioned = partitioned;
		result->partition_tables = partition_tables;
		result->partition_column_ids = partition_column_ids;
		result->partition_label_values = partition_label_values;
		result->output_types = output_types;
		result->passthrough_input = passthrough_input;
		return std::move(result);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<ElementFetchBindData>();
		return graph_name == other.graph_name && element_kind == other.element_kind && table == other.table &&
		       column_ids == other.column_ids && projected == other.projected && partitioned == other.partitioned &&
		       partition_tables == other.partition_tables && partition_column_ids == other.partition_column_ids &&
		       passthrough_input == other.passthrough_input;
	}

	string graph_name;
	string element_kind;
	TableCatalogEntry *table = nullptr;
	vector<idx_t> column_ids;
	bool projected = false;
	bool partitioned = false;
	vector<TableCatalogEntry *> partition_tables;
	vector<vector<idx_t>> partition_column_ids;
	vector<Value> partition_label_values;
	vector<LogicalType> output_types;
};

static Value MakePartitionStaticLabelValue(const vector<string> &static_labels, bool is_vertex) {
	if (is_vertex) {
		vector<Value> items;
		items.reserve(static_labels.size());
		for (const auto &lbl : static_labels) {
			items.push_back(Value(lbl));
		}
		return Value::LIST(LogicalType::VARCHAR, std::move(items));
	}
	return static_labels.empty() ? Value(LogicalType::VARCHAR) : Value(static_labels[0]);
}

static unique_ptr<FunctionData> ElementFetchBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto graph_name = GqlGetSelectedGraph(context);
	const bool projected = input.table_function.GetName() == "gql_vertex_fetch_projected";
	string element_kind = input.table_function.GetName() == "gql_vertex_fetch" || projected ? "vertex" : "edge";

	// The prepared snapshot already records the native managed table(s). Reloading
	// all graph metadata here repeats catalog SQL for every projected fetch.
	auto snapshot = GqlGetCsrSnapshot(context, graph_name);
	const bool vertex = element_kind == "vertex";
	auto has_row_ids = vertex ? snapshot->HasVertexRowIds() : snapshot->HasEdgeRowIds();

	unordered_set<string> requested;
	vector<string> requested_order;
	if (projected) {
		if (input.input_table_types.size() != 1 || input.input_table_types[0].id() != LogicalTypeId::STRUCT) {
			throw BinderException("Projected vertex fetch requires an ID and column-schema struct");
		}
		const auto &fields = StructType::GetChildTypes(input.input_table_types[0]);
		if (fields.size() != 2 || fields[0].first != "vertex_id" || fields[0].second != LogicalType::UBIGINT ||
		    fields[1].first != "columns" || fields[1].second.id() != LogicalTypeId::STRUCT) {
			throw BinderException("Projected vertex fetch requires vertex_id UBIGINT and columns STRUCT");
		}
		for (const auto &field : StructType::GetChildTypes(fields[1].second)) {
			auto col_name = field.first.GetIdentifierName();
			if (requested.insert(StringUtil::Lower(col_name)).second) {
				requested_order.push_back(std::move(col_name));
			}
		}
	}

	if (snapshot->partitioned_managed) {
		const auto &parts = vertex ? snapshot->vertex_partitions : snapshot->edge_partitions;
		if (parts.empty() || !has_row_ids) {
			throw BinderException("GQL element fetch requires a managed graph with a current physical row mapping");
		}
		auto result = make_uniq<ElementFetchBindData>(std::move(graph_name), std::move(element_kind), nullptr);
		result->projected = projected;
		result->partitioned = true;
		result->partition_tables.reserve(parts.size());
		result->partition_label_values.reserve(parts.size());
		for (const auto &pm : parts) {
			auto &catalog = Catalog::GetCatalog(context, Identifier(pm.catalog_name));
			auto table_entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(pm.schema_name),
			                                    Identifier(pm.table_name), OnEntryNotFound::THROW_EXCEPTION);
			auto &tbl = table_entry->Cast<TableCatalogEntry>();
			if (!tbl.IsDuckTable()) {
				throw BinderException("GQL element fetch requires native DuckDB table storage");
			}
			result->partition_tables.push_back(&tbl);
			result->partition_label_values.push_back(MakePartitionStaticLabelValue(pm.static_labels, vertex));
		}
		const string label_col_name = vertex ? "__gql_label" : "__gql_type";
		const LogicalType label_col_type = vertex ? LogicalType::LIST(LogicalType::VARCHAR) : LogicalType::VARCHAR;
		// Discover unified column schema across all partitions.
		unordered_map<string, LogicalType> col_types;
		vector<string> col_names;
		auto register_col = [&](const string &name, const LogicalType &type) {
			auto low = StringUtil::Lower(name);
			if (col_types.emplace(low, type).second) {
				col_names.push_back(name);
			}
		};
		register_col(vertex ? "__gql_id" : "__gql_edge_id", LogicalType::UBIGINT);
		if (!vertex) {
			register_col("__gql_source_id", LogicalType::UBIGINT);
			register_col("__gql_target_id", LogicalType::UBIGINT);
		}
		register_col(label_col_name, label_col_type);
		for (auto *tbl : result->partition_tables) {
			for (const auto &column : tbl->GetColumns().Logical()) {
				register_col(column.Name().GetIdentifierName(), column.Type());
			}
		}
		const auto &selected_names = projected ? requested_order : col_names;
		for (const auto &cname : selected_names) {
			auto it = col_types.find(StringUtil::Lower(cname));
			if (it == col_types.end()) {
				throw BinderException("Unknown projected vertex column '%s'", cname);
			}
			names.push_back(Identifier(cname));
			return_types.push_back(it->second);
			result->output_types.push_back(it->second);
		}
		const string id_col_name = vertex ? "__gql_id" : "__gql_edge_id";
		result->partition_column_ids.resize(result->partition_tables.size());
		for (idx_t p = 0; p < result->partition_tables.size(); p++) {
			auto *tbl = result->partition_tables[p];
			auto &pcols = result->partition_column_ids[p];
			pcols.reserve(names.size());
			for (const auto &out_name : names) {
				const auto &nm = out_name.GetIdentifierName();
				if (StringUtil::CIEquals(nm, label_col_name)) {
					pcols.push_back(GQL_FETCH_COL_STATIC_LABEL);
				} else if (StringUtil::CIEquals(nm, id_col_name)) {
					pcols.push_back(GQL_FETCH_COL_CANONICAL_ID);
				} else if (tbl->ColumnExists(Identifier(nm))) {
					pcols.push_back(tbl->GetColumn(Identifier(nm)).Logical().index);
				} else {
					pcols.push_back(GQL_FETCH_COL_ABSENT);
				}
			}
		}
		return std::move(result);
	}

	const auto &catalog_name = vertex ? snapshot->vertex_catalog_name : snapshot->edge_catalog_name;
	const auto &schema_name = vertex ? snapshot->vertex_schema_name : snapshot->edge_schema_name;
	const auto &table_name = vertex ? snapshot->vertex_table_name : snapshot->edge_table_name;
	if (table_name.empty() || !has_row_ids) {
		throw BinderException("GQL element fetch requires a managed graph with a current physical row mapping");
	}

	auto &catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
	auto table_entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(schema_name),
	                                    Identifier(table_name), OnEntryNotFound::THROW_EXCEPTION);
	auto &table = table_entry->Cast<TableCatalogEntry>();
	if (!table.IsDuckTable()) {
		throw BinderException("GQL element fetch requires native DuckDB table storage");
	}
	auto result = make_uniq<ElementFetchBindData>(std::move(graph_name), std::move(element_kind), &table);
	result->projected = projected;
	for (const auto &column : table.GetColumns().Logical()) {
		if (projected && requested.erase(StringUtil::Lower(column.Name().GetIdentifierName())) == 0) {
			continue;
		}
		names.push_back(column.Name());
		return_types.push_back(column.Type());
		result->output_types.push_back(column.Type());
		result->column_ids.push_back(column.Logical().index);
	}
	if (!requested.empty()) {
		throw BinderException("Unknown projected vertex column '%s'", *requested.begin());
	}
	return std::move(result);
}

struct ElementFetchGlobalState : GlobalTableFunctionState {
	explicit ElementFetchGlobalState(TableCatalogEntry *table_p) : table(table_p) {
	}

	TableCatalogEntry *table = nullptr;
	vector<StorageIndex> column_ids;
	//! Partitioned managed fetch state: for each partition, the storage column IDs to fetch
	//! and the corresponding output column positions.
	vector<vector<StorageIndex>> partition_storage_ids;
	vector<vector<idx_t>> partition_out_positions;
	vector<vector<LogicalType>> partition_fetch_types;
	vector<idx_t> active_output_indices;
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
};

static unique_ptr<GlobalTableFunctionState> ElementFetchGlobalInit(ClientContext &context,
                                                                   TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<ElementFetchBindData>();
	auto result = make_uniq<ElementFetchGlobalState>(data.table);
	// Validate once per execution, then pin the immutable identity mapping for
	// all lateral batches. Writes invalidate the snapshot before the next query.
	auto lease = GqlGetCsrLease(context, data.graph_name);
	result->snapshot = lease.snapshot;
	result->delta = lease.delta;
	if (data.partitioned) {
		result->active_output_indices.reserve(input.column_indexes.size());
		for (const auto &column : input.column_indexes) {
			if (column.IsVirtualColumn()) {
				throw NotImplementedException("GQL element fetch does not expose virtual columns");
			}
			result->active_output_indices.push_back(column.GetPrimaryIndex());
		}
		const auto pcount = data.partition_tables.size();
		result->partition_storage_ids.resize(pcount);
		result->partition_out_positions.resize(pcount);
		result->partition_fetch_types.resize(pcount);
		for (idx_t p = 0; p < pcount; p++) {
			auto *tbl = data.partition_tables[p];
			for (idx_t out_pos = 0; out_pos < result->active_output_indices.size(); out_pos++) {
				const auto logical_out = result->active_output_indices[out_pos];
				const auto pcol = data.partition_column_ids[p][logical_out];
				if (pcol == GQL_FETCH_COL_ABSENT || pcol == GQL_FETCH_COL_STATIC_LABEL ||
				    pcol == GQL_FETCH_COL_CANONICAL_ID) {
					continue;
				}
				result->partition_storage_ids[p].push_back(tbl->GetStorageIndex(ColumnIndex(pcol)));
				result->partition_out_positions[p].push_back(out_pos);
				result->partition_fetch_types[p].push_back(data.output_types[logical_out]);
			}
		}
		return std::move(result);
	}
	for (const auto &column : input.column_indexes) {
		if (column.IsVirtualColumn()) {
			throw NotImplementedException("GQL element fetch does not expose virtual columns");
		}
		auto mapped = ColumnIndex(data.column_ids.at(column.GetPrimaryIndex()), column.GetChildIndexes());
		result->column_ids.push_back(data.table->GetStorageIndex(mapped));
	}
	return std::move(result);
}

struct ElementFetchLocalState : LocalTableFunctionState {
	ElementFetchLocalState() : selection(STANDARD_VECTOR_SIZE) {
	}

	struct PartitionRequest {
		uint32_t part_idx;
		row_t row_id;
		sel_t input_row;
		bool operator<(const PartitionRequest &other) const {
			if (part_idx != other.part_idx) {
				return part_idx < other.part_idx;
			}
			return row_id < other.row_id;
		}
	};

	ColumnFetchState fetch_state;
	//! Held by pointer: a ColumnFetchState cannot be copied, and MSVC copies when a vector grows.
	vector<unique_ptr<ColumnFetchState>> part_fetch_states;
	vector<unique_ptr<DataChunk>> part_fetched_chunks;
	vector<unique_ptr<DataChunk>> part_single_chunks;
	vector<pair<row_t, sel_t>> requests;
	vector<PartitionRequest> part_requests;
	vector<row_t> row_ids;
	vector<row_t> unique_row_ids;
	vector<idx_t> request_to_unique;
	SelectionVector selection;
	bool emitted = false;
};

static unique_ptr<LocalTableFunctionState> ElementFetchLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                 GlobalTableFunctionState *) {
	return make_uniq<ElementFetchLocalState>();
}

// Storage merges consecutive row IDs of one row group, so a sorted, deduplicated
// batch decodes each segment once. A chunk stays bounded by the vector size of its input.
static OperatorResultType ElementFetchFunction(ExecutionContext &context, TableFunctionInput &data_p, DataChunk &input,
                                               DataChunk &output) {
	auto &local = data_p.local_state->Cast<ElementFetchLocalState>();
	auto &bind = data_p.bind_data->Cast<ElementFetchBindData>();
	auto &global = data_p.global_state->Cast<ElementFetchGlobalState>();
	// A constant-argument call repeats on the same input until a call returns no
	// rows, so every chunk of rows must be followed by an empty NEED_MORE_INPUT.
	if (local.emitted) {
		local.emitted = false;
		output.SetChildCardinality(0);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	input.data[0].Flatten();
	const auto &id_vector = bind.projected ? StructVector::GetEntries(input.data[0])[0] : input.data[0];
	const auto ids = FlatVector::GetData<uint64_t>(id_vector);
	const auto &id_validity = FlatVector::Validity(id_vector);
	const auto &input_validity = FlatVector::Validity(input.data[0]);
	const bool vertex = bind.element_kind == "vertex";

	if (bind.partitioned) {
		const auto &snapshot = *global.snapshot;
		const auto *delta = global.delta.get();
		local.part_requests.clear();
		for (idx_t row = 0; row < input.size(); row++) {
			if (!input_validity.RowIsValid(row) || !id_validity.RowIsValid(row)) {
				continue;
			}
			const auto canonical_id = ids[row];
			idx_t part_idx = 0;
			uint64_t local_row_id = 0;
			bool found = false;
			if (vertex) {
				if (delta && delta->IsVertexDeleted(canonical_id)) {
					continue;
				}
				if (delta && !delta->updated_vertex_row_ids.empty()) {
					auto uit = delta->updated_vertex_row_ids.find(canonical_id);
					if (uit != delta->updated_vertex_row_ids.end()) {
						part_idx = uit->second.first;
						local_row_id = uit->second.second;
						found = true;
					}
				}
				if (!found && snapshot.vertex_partitions_disjoint &&
				    snapshot.TryFindVertexPartition(canonical_id, part_idx) &&
				    snapshot.vertex_partitions[part_idx].ids_match_rowids) {
					local_row_id = canonical_id - snapshot.vertex_partitions[part_idx].min_id;
					found = true;
				}
				if (!found && !snapshot.noncontiguous_vertex_row_ids.empty()) {
					auto nit = snapshot.noncontiguous_vertex_row_ids.find(canonical_id);
					if (nit != snapshot.noncontiguous_vertex_row_ids.end()) {
						part_idx = nit->second.first;
						local_row_id = nit->second.second;
						found = true;
					}
				}
				if (!found && delta) {
					auto it = delta->ordinal_by_id.find(canonical_id);
					if (it != delta->ordinal_by_id.end() && it->second >= snapshot.vertex_ids.size()) {
						const auto delta_idx = it->second - snapshot.vertex_ids.size();
						if (delta_idx < delta->vertex_partition_indices.size()) {
							part_idx = delta->vertex_partition_indices[delta_idx];
							local_row_id = delta->vertex_row_ids[delta_idx];
							found = true;
						}
					}
				}
			} else if (canonical_id != 0) {
				if (delta && delta->IsEdgeDeleted(canonical_id)) {
					continue;
				}
				if (delta && !delta->edge_partition_row_ids.empty()) {
					auto it = delta->edge_partition_row_ids.find(canonical_id);
					if (it != delta->edge_partition_row_ids.end()) {
						part_idx = it->second.first;
						local_row_id = it->second.second;
						found = true;
					}
				}
				if (!found && snapshot.edge_partitions_disjoint &&
				    snapshot.TryFindEdgePartition(canonical_id, part_idx) &&
				    snapshot.edge_partitions[part_idx].ids_match_rowids) {
					local_row_id = canonical_id - snapshot.edge_partitions[part_idx].min_id;
					found = true;
				}
				if (!found && !snapshot.noncontiguous_edge_row_ids.empty()) {
					auto nit = snapshot.noncontiguous_edge_row_ids.find(canonical_id);
					if (nit != snapshot.noncontiguous_edge_row_ids.end()) {
						part_idx = nit->second.first;
						local_row_id = nit->second.second;
						found = true;
					}
				}
			}
			if (found && part_idx < bind.partition_tables.size()) {
				local.part_requests.push_back(
				    {NumericCast<uint32_t>(part_idx), NumericCast<row_t>(local_row_id), NumericCast<sel_t>(row)});
			}
		}
		if (local.part_requests.empty()) {
			output.SetChildCardinality(0);
			return OperatorResultType::NEED_MORE_INPUT;
		}
		std::sort(local.part_requests.begin(), local.part_requests.end());
		idx_t total_out = 0;
		idx_t pos = 0;
		while (pos < local.part_requests.size()) {
			const auto p = local.part_requests[pos].part_idx;
			idx_t end = pos + 1;
			while (end < local.part_requests.size() && local.part_requests[end].part_idx == p) {
				end++;
			}
			// Deduplicate consecutive equal row_ids within this partition so each row/segment is fetched once.
			local.unique_row_ids.clear();
			local.request_to_unique.clear();
			for (idx_t i = pos; i < end; i++) {
				if (local.unique_row_ids.empty() || local.unique_row_ids.back() != local.part_requests[i].row_id) {
					local.unique_row_ids.push_back(local.part_requests[i].row_id);
				}
				local.request_to_unique.push_back(local.unique_row_ids.size() - 1);
			}
			auto &tbl = bind.partition_tables[p]->Cast<DuckTableEntry>();
			auto &storage = tbl.GetStorage();
			auto &transaction = DuckTransaction::Get(context.client, tbl.catalog);
			const auto &p_storage_ids = global.partition_storage_ids[p];
			const auto &p_out_pos = global.partition_out_positions[p];
			const auto &p_types = global.partition_fetch_types[p];
			const auto group_count = end - pos;

			if (!p_storage_ids.empty()) {
				if (local.part_fetch_states.size() < bind.partition_tables.size()) {
					const auto pcount = bind.partition_tables.size();
					local.part_fetch_states.resize(pcount);
					local.part_fetched_chunks.resize(pcount);
					local.part_single_chunks.resize(pcount);
				}
				if (!local.part_fetched_chunks[p]) {
					local.part_fetched_chunks[p] = make_uniq<DataChunk>();
					local.part_fetched_chunks[p]->Initialize(Allocator::Get(context.client), p_types);
				} else {
					local.part_fetched_chunks[p]->Reset();
				}
				auto &fetched = *local.part_fetched_chunks[p];
				Vector rids(LogicalType::ROW_TYPE, data_ptr_cast(local.unique_row_ids.data()),
				            local.unique_row_ids.size());
				if (!local.part_fetch_states[p]) {
					local.part_fetch_states[p] = make_uniq<ColumnFetchState>();
				}
				auto &part_fetch_state = *local.part_fetch_states[p];
				storage.Fetch(transaction, fetched, p_storage_ids, rids, local.unique_row_ids.size(), part_fetch_state);
				if (fetched.size() == local.unique_row_ids.size()) {
					SelectionVector scatter_sel(group_count);
					for (idx_t i = 0; i < group_count; i++) {
						scatter_sel.set_index(i, NumericCast<sel_t>(local.request_to_unique[i]));
						local.selection.set_index(total_out + i, local.part_requests[pos + i].input_row);
					}
					for (idx_t c = 0; c < p_out_pos.size(); c++) {
						VectorOperations::Copy(fetched.data[c], output.data[p_out_pos[c]], scatter_sel, group_count, 0,
						                       total_out);
					}
					for (idx_t out_c = 0; out_c < global.active_output_indices.size(); out_c++) {
						const auto logical_out = global.active_output_indices[out_c];
						const auto pcol = bind.partition_column_ids[p][logical_out];
						if (pcol == GQL_FETCH_COL_ABSENT) {
							for (idx_t i = 0; i < group_count; i++) {
								FlatVector::SetNull(output.data[out_c], total_out + i, true);
							}
						} else if (pcol == GQL_FETCH_COL_STATIC_LABEL) {
							for (idx_t i = 0; i < group_count; i++) {
								output.data[out_c].SetValue(total_out + i, bind.partition_label_values[p]);
							}
						} else if (pcol == GQL_FETCH_COL_CANONICAL_ID) {
							auto *out_ids = FlatVector::GetDataMutable<uint64_t>(output.data[out_c]);
							for (idx_t i = 0; i < group_count; i++) {
								out_ids[total_out + i] = ids[local.part_requests[pos + i].input_row];
							}
						}
					}
					total_out += group_count;
				} else {
					// Recover row-to-seed alignment if any row was invisible to this transaction.
					if (!local.part_single_chunks[p]) {
						local.part_single_chunks[p] = make_uniq<DataChunk>();
						local.part_single_chunks[p]->Initialize(Allocator::Get(context.client), p_types);
					}
					auto &single = *local.part_single_chunks[p];
					for (idx_t i = 0; i < group_count; i++) {
						single.Reset();
						Vector single_rid(LogicalType::ROW_TYPE, data_ptr_cast(&local.part_requests[pos + i].row_id),
						                  1);
						storage.Fetch(transaction, single, p_storage_ids, single_rid, 1, part_fetch_state);
						if (single.size() == 0) {
							continue;
						}
						for (idx_t c = 0; c < p_out_pos.size(); c++) {
							VectorOperations::Copy(single.data[c], output.data[p_out_pos[c]], 1, 0, total_out);
						}
						for (idx_t out_c = 0; out_c < global.active_output_indices.size(); out_c++) {
							const auto logical_out = global.active_output_indices[out_c];
							const auto pcol = bind.partition_column_ids[p][logical_out];
							if (pcol == GQL_FETCH_COL_ABSENT) {
								FlatVector::SetNull(output.data[out_c], total_out, true);
							} else if (pcol == GQL_FETCH_COL_STATIC_LABEL) {
								output.data[out_c].SetValue(total_out, bind.partition_label_values[p]);
							} else if (pcol == GQL_FETCH_COL_CANONICAL_ID) {
								FlatVector::GetDataMutable<uint64_t>(output.data[out_c])[total_out] =
								    ids[local.part_requests[pos + i].input_row];
							}
						}
						local.selection.set_index(total_out, local.part_requests[pos + i].input_row);
						total_out++;
					}
				}
			} else {
				for (idx_t i = 0; i < group_count; i++) {
					for (idx_t out_c = 0; out_c < global.active_output_indices.size(); out_c++) {
						const auto logical_out = global.active_output_indices[out_c];
						const auto pcol = bind.partition_column_ids[p][logical_out];
						if (pcol == GQL_FETCH_COL_STATIC_LABEL) {
							output.data[out_c].SetValue(total_out, bind.partition_label_values[p]);
						} else if (pcol == GQL_FETCH_COL_CANONICAL_ID) {
							FlatVector::GetDataMutable<uint64_t>(output.data[out_c])[total_out] =
							    ids[local.part_requests[pos + i].input_row];
						} else {
							FlatVector::SetNull(output.data[out_c], total_out, true);
						}
					}
					local.selection.set_index(total_out, local.part_requests[pos + i].input_row);
					total_out++;
				}
			}
			pos = end;
		}
		output.SetChildCardinality(total_out);
		if (total_out == 0) {
			return OperatorResultType::NEED_MORE_INPUT;
		}
		EmitBatchedPassthrough(bind, input, output, local.selection, total_out);
		output.SetChildCardinality(total_out);
		local.emitted = true;
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}

	local.requests.clear();
	for (idx_t row = 0; row < input.size(); row++) {
		if (!input_validity.RowIsValid(row) || !id_validity.RowIsValid(row)) {
			continue;
		}
		const auto canonical_id = ids[row];
		if (vertex) {
			idx_t ordinal;
			if (!CsrTryGetOrdinal(*global.snapshot, global.delta.get(), canonical_id, ordinal)) {
				continue;
			}
			auto row_id = CsrVertexRowId(*global.snapshot, global.delta.get(), ordinal);
			local.requests.emplace_back(NumericCast<row_t>(row_id), NumericCast<sel_t>(row));
		} else if (canonical_id != 0) {
			local.requests.emplace_back(NumericCast<row_t>(canonical_id - 1), NumericCast<sel_t>(row));
		}
	}
	if (local.requests.empty()) {
		output.SetChildCardinality(0);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	std::sort(local.requests.begin(), local.requests.end());
	local.unique_row_ids.clear();
	local.request_to_unique.clear();
	for (idx_t index = 0; index < local.requests.size(); index++) {
		if (local.unique_row_ids.empty() || local.unique_row_ids.back() != local.requests[index].first) {
			local.unique_row_ids.push_back(local.requests[index].first);
		}
		local.request_to_unique.push_back(local.unique_row_ids.size() - 1);
		local.selection.set_index(index, local.requests[index].second);
	}

	auto &table = global.table->Cast<DuckTableEntry>();
	auto &storage = table.GetStorage();
	auto &transaction = DuckTransaction::Get(context.client, table.catalog);
	idx_t count = 0;
	if (local.unique_row_ids.size() == local.requests.size()) {
		Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(local.unique_row_ids.data()), local.unique_row_ids.size());
		storage.Fetch(transaction, output, global.column_ids, row_ids, local.unique_row_ids.size(), local.fetch_state);
		count = output.size();
	} else {
		// Deduplicated fetch: decode each unique row_id once, then scatter to duplicate input rows.
		vector<LogicalType> fetched_types;
		fetched_types.reserve(global.column_ids.size());
		for (idx_t column = 0; column < global.column_ids.size(); column++) {
			fetched_types.push_back(output.data[column].GetType());
		}
		DataChunk unique_out;
		unique_out.Initialize(Allocator::Get(context.client), fetched_types);
		Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(local.unique_row_ids.data()), local.unique_row_ids.size());
		storage.Fetch(transaction, unique_out, global.column_ids, row_ids, local.unique_row_ids.size(),
		              local.fetch_state);
		if (unique_out.size() == local.unique_row_ids.size()) {
			SelectionVector scatter_sel(local.requests.size());
			for (idx_t index = 0; index < local.requests.size(); index++) {
				scatter_sel.set_index(index, NumericCast<sel_t>(local.request_to_unique[index]));
			}
			for (idx_t column = 0; column < fetched_types.size(); column++) {
				VectorOperations::Copy(unique_out.data[column], output.data[column], scatter_sel, local.requests.size(),
				                       0, 0);
			}
			count = local.requests.size();
		} else {
			count = 0;
		}
	}
	if (count != local.requests.size() && !bind.passthrough_input.empty()) {
		// Fetch packs its result when a row is invisible to this transaction, which
		// loses the row-to-seed alignment. Recover it by fetching rows individually.
		vector<LogicalType> fetched_types;
		for (idx_t column = 0; column < global.column_ids.size(); column++) {
			fetched_types.push_back(output.data[column].GetType());
		}
		DataChunk single;
		single.Initialize(Allocator::Get(context.client), fetched_types);
		count = 0;
		for (idx_t index = 0; index < local.requests.size(); index++) {
			single.Reset();
			Vector single_row_id(LogicalType::ROW_TYPE, data_ptr_cast(&local.requests[index].first), 1);
			storage.Fetch(transaction, single, global.column_ids, single_row_id, 1, local.fetch_state);
			if (single.size() == 0) {
				continue;
			}
			for (idx_t column = 0; column < fetched_types.size(); column++) {
				VectorOperations::Copy(single.data[column], output.data[column], 1, 0, count);
			}
			local.selection.set_index(count, local.requests[index].second);
			count++;
		}
	}
	output.SetChildCardinality(count);
	if (count == 0) {
		return OperatorResultType::NEED_MORE_INPUT;
	}
	EmitBatchedPassthrough(bind, input, output, local.selection, count);
	output.SetChildCardinality(count);
	local.emitted = true;
	return OperatorResultType::HAVE_MORE_OUTPUT;
}

// ANY SHORTEST: one row per reached vertex with its distance, instead of every path.
// A breadth-first search is exact here, because all edges cost one hop. Below the
// minimum length a vertex may be revisited, since a longer walk can still qualify.
struct CsrShortestLocalState : LocalTableFunctionState {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
	string edge_label;
	bool outgoing = true;
	uint64_t start_id = 0;
	bool searched = false;
	vector<pair<idx_t, uint32_t>> reached;
	idx_t cursor = 0;
	//! The last start searched for one target, and the distances of a later full search from it.
	optional_idx targeted_start;
	optional_idx distances_start;
	unordered_map<idx_t, uint32_t> distances;
	//! Reusable L1-cache-friendly generation arrays for homogeneous typed CSR slices.
	vector<uint32_t> typed_settled_gen;
	vector<uint32_t> typed_level_gen;
	vector<uint32_t> typed_bwd_gen;
	GqlMemoryReservation typed_memory;
	uint32_t typed_gen = 0;
	vector<uint32_t> typed_fwd_frontier;
	vector<uint32_t> typed_bwd_frontier;
	vector<uint32_t> typed_next;
};

static const GqlTypedCsrSlice *TryGetHomogeneousTypedSlice(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta,
                                                           uint32_t label_id) {
	if (!snapshot.partitioned_managed || !snapshot.vertex_partitions_disjoint || snapshot.typed_csr_slices.empty()) {
		return nullptr;
	}
	if (delta && (delta->HasDeletedVertices() || delta->HasDeletedEdges() || !delta->outgoing.empty() ||
	              !delta->incoming.empty())) {
		return nullptr;
	}
	auto slice_it = snapshot.typed_csr_by_edge_label.find(label_id);
	if (slice_it == snapshot.typed_csr_by_edge_label.end() || slice_it->second.size() != 1) {
		return nullptr;
	}
	idx_t non_empty_parts = 0;
	for (const auto &ep : snapshot.edge_partitions) {
		if (ep.row_count == 0) {
			continue;
		}
		for (const auto lid : ep.static_label_ids) {
			if (lid == label_id) {
				non_empty_parts++;
				break;
			}
		}
	}
	if (non_empty_parts != 1) {
		return nullptr;
	}
	const auto &slice = snapshot.typed_csr_slices[slice_it->second[0]];
	if (slice.src_vpart_idx != slice.dst_vpart_idx || slice.out_offsets.empty() || slice.src_count == 0) {
		return nullptr;
	}
	return &slice;
}

static unique_ptr<FunctionData> CsrShortestBind(ClientContext &, TableFunctionBindInput &,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type", "__gql_length"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::VARCHAR,
	                LogicalType::UBIGINT};
	return make_uniq<TableFunctionData>();
}

static unique_ptr<LocalTableFunctionState> CsrShortestLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                GlobalTableFunctionState *) {
	return make_uniq<CsrShortestLocalState>();
}

// A set of ordinals that moves to a bitmap once it is large. Most searches are short, and
// shouldn't pay for a bitmap of the whole graph, but hashing a graph-wide search is far slower.
class CsrVisitedSet {
public:
	explicit CsrVisitedSet(idx_t vertex_count_p) : vertex_count(vertex_count_p) {
	}

	bool Contains(idx_t ordinal) const {
		return dense.empty() ? sparse.count(ordinal) != 0 : bool(dense[ordinal]);
	}

	//! Whether the ordinal was absent.
	bool Insert(idx_t ordinal) {
		if (!dense.empty()) {
			if (dense[ordinal]) {
				return false;
			}
			dense[ordinal] = true;
			return true;
		}
		if (!sparse.insert(ordinal).second) {
			return false;
		}
		if (sparse.size() > MAX_SPARSE) {
			dense.assign(vertex_count, false);
			for (const auto entry : sparse) {
				dense[entry] = true;
			}
			sparse.clear();
		}
		return true;
	}

	void Clear() {
		sparse.clear();
		if (!dense.empty()) {
			std::fill(dense.begin(), dense.end(), false);
		}
	}

private:
	static constexpr idx_t MAX_SPARSE = 16384;
	idx_t vertex_count;
	unordered_set<idx_t> sparse;
	vector<bool> dense;
};

static void SearchCsrShortest(ExecutionContext &context, DataChunk &input, CsrExpandGlobalState &global,
                              CsrShortestLocalState &state) {
	state.reached.clear();
	state.cursor = 0;
	if (input.size() != 1 || input.ColumnCount() < 1) {
		throw InternalException("GQL shortest expansion requires one lateral input row");
	}
	auto packed = input.data[0].GetValue(0);
	if (packed.IsNull()) {
		return;
	}
	auto &fields = StructValue::GetChildren(packed);
	if (fields.size() != 8 || fields[0].IsNull() || fields[2].IsNull() || fields[3].IsNull() || fields[4].IsNull() ||
	    fields[5].IsNull() || fields[6].IsNull()) {
		throw InvalidInputException("GQL shortest expansion requires a graph, direction, label, and bounds");
	}
	if (fields[1].IsNull()) {
		return;
	}
	const auto direction = StringUtil::Lower(fields[2].GetValue<string>());
	if (direction != "out" && direction != "in") {
		throw InvalidInputException("GQL shortest expansion direction must be 'out' or 'in'");
	}
	state.outgoing = direction == "out";
	state.edge_label = StringUtil::Lower(fields[3].GetValue<string>());
	state.start_id = fields[1].GetValue<uint64_t>();
	GqlTopologyRequest request;
	request.edge_label = state.edge_label;
	request.outgoing = state.outgoing;
	request.start_id = state.start_id;
	request.has_target = !fields[7].IsNull() && fields[4].GetValue<uint64_t>() <= 1;
	request.target_id = request.has_target ? fields[7].GetValue<uint64_t>() : 0;
	request.maximum_depth = fields[5].GetValue<uint64_t>();
	request.unbounded = fields[6].GetValue<bool>();
	auto lease = AcquireCsrPathLease(context, global, fields[0].GetValue<string>(), request);
	if (lease.snapshot != state.snapshot) {
		// Ordinals, and so what was remembered of the last start, belong to one snapshot.
		state.targeted_start = optional_idx();
		state.distances_start = optional_idx();
	}
	state.snapshot = lease.snapshot;
	state.delta = lease.delta;
	const auto &snapshot = *state.snapshot;
	const auto *delta = state.delta.get();
	const auto label = snapshot.label_ids.find(state.edge_label);
	idx_t start;
	if (label == snapshot.label_ids.end() || !CsrTryGetOrdinal(snapshot, delta, state.start_id, start)) {
		return;
	}
	const auto minimum = fields[4].GetValue<uint64_t>();
	const auto maximum = fields[5].GetValue<uint64_t>();
	const auto unbounded = fields[6].GetValue<bool>();
	// With a target, nothing else is reported, so the search ends on reaching it. A second
	// target from one start is many to come, which one full search answers more cheaply.
	bool has_target = !fields[7].IsNull();
	idx_t target = 0;
	if (has_target && !CsrTryGetOrdinal(snapshot, delta, fields[7].GetValue<uint64_t>(), target)) {
		return;
	}
	const bool wanted_target = has_target;
	if (has_target && state.distances_start.IsValid() && state.distances_start.GetIndex() == start) {
		auto entry = state.distances.find(target);
		if (entry != state.distances.end()) {
			state.reached.emplace_back(target, entry->second);
		}
		return;
	}
	if (has_target && state.targeted_start.IsValid() && state.targeted_start.GetIndex() == start) {
		has_target = false;
	}
	state.targeted_start = start;
	if (const auto *slice = TryGetHomogeneousTypedSlice(snapshot, delta, label->second)) {
		const auto base_ord = slice->src_base_ordinal;
		const auto n = NumericCast<idx_t>(slice->src_count);
		if (start < base_ord || start >= base_ord + n) {
			return;
		}
		if (has_target && (target < base_ord || target >= base_ord + n)) {
			return;
		}
		const auto &fwd_offsets = state.outgoing ? slice->out_offsets : slice->in_offsets;
		const auto &fwd_nbrs = state.outgoing ? slice->out_neighbors : slice->in_neighbors;
		const auto &rev_offsets = state.outgoing ? slice->in_offsets : slice->out_offsets;
		const auto &rev_nbrs = state.outgoing ? slice->in_neighbors : slice->out_neighbors;
		if (!fwd_offsets.empty()) {
			const auto start_l = NumericCast<uint32_t>(start - base_ord);
			const auto target_l = has_target ? NumericCast<uint32_t>(target - base_ord) : uint32_t(0);
			if (state.typed_settled_gen.size() < n) {
				state.typed_memory.Grow(context.client, (n - state.typed_settled_gen.size()) * 3 * sizeof(uint32_t),
				                        "A shortest path search");
				state.typed_settled_gen.assign(n, 0);
				state.typed_level_gen.assign(n, 0);
				state.typed_bwd_gen.assign(n, 0);
				state.typed_gen = 0;
			}
			// Bidirectional BFS when searching for a single distinct target with minimum == 1.
			if (has_target && minimum == 1 && start != target && !rev_offsets.empty()) {
				if (state.typed_gen >= std::numeric_limits<uint32_t>::max() - 4) {
					std::fill(state.typed_settled_gen.begin(), state.typed_settled_gen.end(), 0);
					std::fill(state.typed_bwd_gen.begin(), state.typed_bwd_gen.end(), 0);
					state.typed_gen = 0;
				}
				const auto gen = ++state.typed_gen;
				state.typed_settled_gen[start_l] = gen;
				state.typed_bwd_gen[target_l] = gen;
				state.typed_fwd_frontier.clear();
				state.typed_bwd_frontier.clear();
				state.typed_fwd_frontier.push_back(start_l);
				state.typed_bwd_frontier.push_back(target_l);
				uint64_t depth_f = 0;
				uint64_t depth_b = 0;
				while (!state.typed_fwd_frontier.empty() && !state.typed_bwd_frontier.empty() &&
				       (unbounded || depth_f + depth_b < maximum)) {
					context.client.InterruptCheck();
					state.typed_next.clear();
					if (state.typed_fwd_frontier.size() <= state.typed_bwd_frontier.size()) {
						depth_f++;
						for (const auto v : state.typed_fwd_frontier) {
							for (auto pos = fwd_offsets[v]; pos < fwd_offsets[v + 1]; pos++) {
								const auto nb = fwd_nbrs[pos];
								if (state.typed_bwd_gen[nb] == gen) {
									state.reached.emplace_back(target, NumericCast<uint32_t>(depth_f + depth_b));
									return;
								}
								if (state.typed_settled_gen[nb] != gen) {
									state.typed_settled_gen[nb] = gen;
									state.typed_next.push_back(nb);
								}
							}
						}
						state.typed_fwd_frontier.swap(state.typed_next);
					} else {
						depth_b++;
						for (const auto v : state.typed_bwd_frontier) {
							for (auto pos = rev_offsets[v]; pos < rev_offsets[v + 1]; pos++) {
								const auto nb = rev_nbrs[pos];
								if (state.typed_settled_gen[nb] == gen) {
									state.reached.emplace_back(target, NumericCast<uint32_t>(depth_f + depth_b));
									return;
								}
								if (state.typed_bwd_gen[nb] != gen) {
									state.typed_bwd_gen[nb] = gen;
									state.typed_next.push_back(nb);
								}
							}
						}
						state.typed_bwd_frontier.swap(state.typed_next);
					}
				}
				return;
			}
			// Flat-array unidirectional BFS for bounded/multi-target searches.
			if (state.typed_gen >= std::numeric_limits<uint32_t>::max() - 64) {
				std::fill(state.typed_settled_gen.begin(), state.typed_settled_gen.end(), 0);
				std::fill(state.typed_level_gen.begin(), state.typed_level_gen.end(), 0);
				state.typed_gen = 0;
			}
			const auto settled_gen = ++state.typed_gen;
			state.typed_fwd_frontier.clear();
			state.typed_fwd_frontier.push_back(start_l);
			for (uint64_t depth = 1; !state.typed_fwd_frontier.empty() && (unbounded || depth <= maximum); depth++) {
				context.client.InterruptCheck();
				state.typed_next.clear();
				const auto lvl_gen = ++state.typed_gen;
				bool found = false;
				for (const auto v : state.typed_fwd_frontier) {
					for (auto pos = fwd_offsets[v]; pos < fwd_offsets[v + 1]; pos++) {
						const auto nb = fwd_nbrs[pos];
						if (state.typed_settled_gen[nb] == settled_gen || state.typed_level_gen[nb] == lvl_gen) {
							continue;
						}
						state.typed_level_gen[nb] = lvl_gen;
						state.typed_next.push_back(nb);
						if (depth >= minimum && (!has_target || nb == target_l)) {
							state.reached.emplace_back(base_ord + nb, NumericCast<uint32_t>(depth));
							if (has_target) {
								found = true;
								break;
							}
						}
					}
					if (found) {
						return;
					}
				}
				if (depth >= minimum) {
					for (const auto nb : state.typed_next) {
						state.typed_settled_gen[nb] = settled_gen;
					}
				}
				state.typed_fwd_frontier.swap(state.typed_next);
			}
			if (wanted_target && !has_target) {
				state.distances.clear();
				state.distances.insert(state.reached.begin(), state.reached.end());
				state.distances_start = start;
				state.reached.clear();
				auto entry = state.distances.find(target);
				if (entry != state.distances.end()) {
					state.reached.emplace_back(target, entry->second);
				}
			}
			return;
		}
	}
	const auto vertex_count = snapshot.vertex_ids.size() + (delta ? delta->vertex_ids.size() : 0);
	CsrVisitedSet settled(vertex_count);
	CsrVisitedSet level(vertex_count);
	vector<idx_t> frontier {start};
	for (uint64_t depth = 1; !frontier.empty() && (unbounded || depth <= maximum); depth++) {
		context.client.InterruptCheck();
		vector<idx_t> next;
		level.Clear();
		bool found = false;
		for (const auto vertex : frontier) {
			CsrForEachNeighbor(snapshot, delta, vertex, state.outgoing, label->second, [&](idx_t neighbor) {
				if (found || settled.Contains(neighbor) || !level.Insert(neighbor)) {
					return;
				}
				next.push_back(neighbor);
				if (depth >= minimum && (!has_target || neighbor == target)) {
					state.reached.emplace_back(neighbor, NumericCast<uint32_t>(depth));
					found = has_target;
				}
			});
			if (found) {
				return;
			}
		}
		if (depth >= minimum) {
			for (const auto vertex : next) {
				settled.Insert(vertex);
			}
		}
		frontier = std::move(next);
	}
	if (wanted_target && !has_target) {
		state.distances.clear();
		state.distances.insert(state.reached.begin(), state.reached.end());
		state.distances_start = start;
		state.reached.clear();
		auto entry = state.distances.find(target);
		if (entry != state.distances.end()) {
			state.reached.emplace_back(target, entry->second);
		}
	}
}

static OperatorResultType CsrShortestFunction(ExecutionContext &context, TableFunctionInput &data_p, DataChunk &input,
                                              DataChunk &output) {
	auto &state = data_p.local_state->Cast<CsrShortestLocalState>();
	if (!state.searched) {
		SearchCsrShortest(context, input, data_p.global_state->Cast<CsrExpandGlobalState>(), state);
		state.searched = true;
	}
	const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.reached.size() - state.cursor);
	if (count == 0) {
		state.searched = false;
		output.SetChildCardinality(0);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto edges = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto sources = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
	auto targets = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	auto lengths = FlatVector::GetDataMutable<uint64_t>(output.data[4]);
	output.data[3].Reference(Value(state.edge_label), count_t(count));
	for (idx_t index = 0; index < count; index++) {
		const auto &entry = state.reached[state.cursor + index];
		const auto end_id = CsrVertexId(*state.snapshot, state.delta.get(), entry.first);
		edges[index] = 0;
		sources[index] = state.outgoing ? state.start_id : end_id;
		targets[index] = state.outgoing ? end_id : state.start_id;
		lengths[index] = entry.second;
	}
	state.cursor += count;
	output.SetChildCardinality(count);
	return OperatorResultType::HAVE_MORE_OUTPUT;
}

// ALL SHORTEST between two given vertices. A breadth-first search records each vertex's
// predecessors up to the target's level, and only paths back from the target are built,
// so the cost follows the paths between the endpoints and not all paths from the source.
struct CsrAllShortestBindData : TableFunctionData {
	explicit CsrAllShortestBindData(TableCatalogEntry *table_p) : table(table_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<CsrAllShortestBindData>(table);
		result->has_value = has_value;
		result->value_column = value_column;
		result->value_type = value_type;
		result->partitioned = partitioned;
		result->partition_tables = partition_tables;
		result->partition_value_columns = partition_value_columns;
		result->keyed_value_column = keyed_value_column;
		return std::move(result);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<CsrAllShortestBindData>();
		return table == other.table && has_value == other.has_value && value_column == other.value_column &&
		       partitioned == other.partitioned && partition_tables == other.partition_tables &&
		       partition_value_columns == other.partition_value_columns &&
		       keyed_value_column == other.keyed_value_column;
	}

	TableCatalogEntry *table;
	bool has_value = false;
	optional_idx value_column;
	LogicalType value_type;
	bool partitioned = false;
	vector<TableCatalogEntry *> partition_tables;
	vector<optional_idx> partition_value_columns;
	//! Graphs with keyed IDs only: values are read by key from the vertex tables.
	string keyed_value_column;
};

struct CsrAllShortestStep {
	idx_t vertex;
	idx_t neighbor;
	uint64_t edge_id;
};

struct CsrAllShortestRow {
	uint64_t edge_id;
	uint64_t source_id;
	uint64_t target_id;
	idx_t path;
};

struct CsrAllShortestLocalState : LocalTableFunctionState {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
	string edge_label;
	bool searched = false;
	uint64_t length = 0;
	vector<CsrAllShortestRow> rows;
	vector<Value> values;
	idx_t cursor = 0;
	ColumnFetchState fetch_state;
};

static unique_ptr<FunctionData> CsrAllShortestBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type", "__gql_length"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::VARCHAR,
	                LogicalType::UBIGINT};
	if (input.input_table_types.size() != 1 || input.input_table_types[0].id() != LogicalTypeId::STRUCT) {
		throw BinderException("GQL ALL SHORTEST requires a struct argument");
	}
	const auto &fields = StructType::GetChildTypes(input.input_table_types[0]);
	if (fields.size() != 9 && fields.size() != 10) {
		throw BinderException("GQL ALL SHORTEST received an invalid argument");
	}
	if (fields.size() == 9) {
		return make_uniq<CsrAllShortestBindData>(nullptr);
	}
	const auto column_name = StructType::GetChildTypes(fields[9].second)[0].first;
	if (const auto keyed = GqlGetTopologySource(context, GqlGetSelectedGraph(context))) {
		auto result = make_uniq<CsrAllShortestBindData>(nullptr);
		result->has_value = true;
		result->keyed_value_column = Identifier(column_name).GetIdentifierName();
		result->value_type = GqlVertexPropertyType(context, *keyed, result->keyed_value_column);
		names.emplace_back("__gql_node_values");
		return_types.push_back(LogicalType::LIST(result->value_type));
		return std::move(result);
	}
	GqlTableGraphBinding binding;
	if (!GqlTryLoadTableGraph(context, GqlGetSelectedGraph(context), binding) ||
	    !StringUtil::CIEquals(binding.vertex.ownership, "MANAGED")) {
		throw NotImplementedException("GQL path node values require a managed or DuckLake graph");
	}
	if (binding.vertex.IsPartitionedManaged()) {
		auto result = make_uniq<CsrAllShortestBindData>(nullptr);
		result->partitioned = true;
		result->has_value = true;
		bool found_col = false;
		for (const auto &vp : binding.vertex.managed_partitions) {
			auto &vp_catalog = Catalog::GetCatalog(context, Identifier(vp.catalog_name));
			auto vp_entry = vp_catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(vp.schema_name),
			                                    Identifier(vp.table_name), OnEntryNotFound::THROW_EXCEPTION);
			auto &vp_table = vp_entry->Cast<TableCatalogEntry>();
			result->partition_tables.push_back(&vp_table);
			if (vp_table.ColumnExists(Identifier(column_name))) {
				auto &col = vp_table.GetColumn(Identifier(column_name));
				result->partition_value_columns.push_back(col.Logical().index);
				if (!found_col) {
					result->value_type = col.Type();
					found_col = true;
				}
			} else {
				result->partition_value_columns.emplace_back();
			}
		}
		if (!found_col) {
			throw BinderException("Unknown GQL path node property '%s'", column_name);
		}
		names.emplace_back("__gql_node_values");
		return_types.push_back(LogicalType::LIST(result->value_type));
		return std::move(result);
	}
	auto &catalog = Catalog::GetCatalog(context, Identifier(binding.vertex.catalog_name));
	auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(binding.vertex.schema_name),
	                              Identifier(binding.vertex.table_name), OnEntryNotFound::THROW_EXCEPTION);
	auto &table = entry->Cast<TableCatalogEntry>();
	auto result = make_uniq<CsrAllShortestBindData>(&table);
	auto &column = table.GetColumn(column_name);
	result->has_value = true;
	result->value_column = column.Logical().index;
	result->value_type = column.Type();
	names.emplace_back("__gql_node_values");
	return_types.push_back(LogicalType::LIST(column.Type()));
	return std::move(result);
}

static unique_ptr<LocalTableFunctionState> CsrAllShortestLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                   GlobalTableFunctionState *) {
	return make_uniq<CsrAllShortestLocalState>();
}

static void SearchCsrAllShortest(ExecutionContext &context, DataChunk &input, const CsrAllShortestBindData &bind,
                                 CsrExpandGlobalState &global, CsrAllShortestLocalState &state) {
	state.rows.clear();
	state.values.clear();
	state.cursor = 0;
	if (input.size() != 1 || input.ColumnCount() < 1) {
		throw InternalException("GQL ALL SHORTEST requires one lateral input row");
	}
	auto packed = input.data[0].GetValue(0);
	if (packed.IsNull()) {
		return;
	}
	auto &fields = StructValue::GetChildren(packed);
	if (fields[1].IsNull() || fields[2].IsNull()) {
		return;
	}
	const auto outgoing = StringUtil::CIEquals(fields[3].GetValue<string>(), "out");
	state.edge_label = StringUtil::Lower(fields[4].GetValue<string>());
	const auto maximum = fields[5].GetValue<uint64_t>();
	const auto unbounded = fields[6].GetValue<bool>();
	const auto per_step = fields[7].GetValue<bool>();
	const auto from_left = fields[8].GetValue<bool>();
	GqlTopologyRequest request;
	request.edge_label = state.edge_label;
	request.outgoing = outgoing;
	request.edge_ids = true;
	request.start_id = fields[1].GetValue<uint64_t>();
	request.has_target = true;
	request.target_id = fields[2].GetValue<uint64_t>();
	request.maximum_depth = maximum;
	request.unbounded = unbounded;
	auto lease = AcquireCsrPathLease(context, global, fields[0].GetValue<string>(), request);
	state.snapshot = lease.snapshot;
	state.delta = lease.delta;
	const auto &snapshot = *state.snapshot;
	const auto *delta = state.delta.get();
	const auto label = snapshot.label_ids.find(state.edge_label);
	idx_t start, target;
	if (label == snapshot.label_ids.end() ||
	    !CsrTryGetOrdinal(snapshot, delta, fields[1].GetValue<uint64_t>(), start) ||
	    !CsrTryGetOrdinal(snapshot, delta, fields[2].GetValue<uint64_t>(), target)) {
		return;
	}
	// Fast flat-array typed-slice BFS for homogeneous partitions when start != target.
	vector<vector<idx_t>> node_paths;
	const auto *typed_slice = start != target ? TryGetHomogeneousTypedSlice(snapshot, delta, label->second) : nullptr;
	const bool use_typed_all =
	    typed_slice != nullptr && !typed_slice->in_offsets.empty() &&
	    (!per_step || !(outgoing ? typed_slice->in_edge_ids.empty() : typed_slice->out_edge_ids.empty()));
	if (use_typed_all) {
		const auto base_ord = typed_slice->src_base_ordinal;
		const auto n = NumericCast<idx_t>(typed_slice->src_count);
		if (start < base_ord || start >= base_ord + n || target < base_ord || target >= base_ord + n) {
			return;
		}
		const auto start_l = NumericCast<uint32_t>(start - base_ord);
		const auto target_l = NumericCast<uint32_t>(target - base_ord);
		const auto &fwd_offsets = outgoing ? typed_slice->out_offsets : typed_slice->in_offsets;
		const auto &fwd_nbrs = outgoing ? typed_slice->out_neighbors : typed_slice->in_neighbors;
		const auto &rev_offsets = outgoing ? typed_slice->in_offsets : typed_slice->out_offsets;
		const auto &rev_nbrs = outgoing ? typed_slice->in_neighbors : typed_slice->out_neighbors;
		const auto &rev_eids = outgoing ? typed_slice->in_edge_ids : typed_slice->out_edge_ids;
		const bool has_eids = !rev_eids.empty();

		vector<int32_t> dist(n, -1);
		dist[start_l] = 0;
		vector<uint32_t> frontier {start_l};
		vector<uint32_t> next;
		uint64_t depth = 0;
		bool found = false;
		while (!found && !frontier.empty() && (unbounded || depth < maximum)) {
			context.client.InterruptCheck();
			depth++;
			const auto next_d = NumericCast<int32_t>(depth);
			next.clear();
			for (const auto v : frontier) {
				for (auto pos = fwd_offsets[v]; pos < fwd_offsets[v + 1]; pos++) {
					const auto nb = fwd_nbrs[pos];
					if (dist[nb] == -1) {
						dist[nb] = next_d;
						if (nb == target_l) {
							found = true;
						}
						next.push_back(nb);
					}
				}
			}
			frontier.swap(next);
		}
		if (!found) {
			return;
		}
		state.length = depth;
		vector<CsrAllShortestStep> path(depth);
		idx_t path_index = 0;
		std::function<void(uint32_t, uint64_t)> walk_typed = [&](uint32_t v_l, uint64_t level) {
			if ((path_index & 1023) == 0) {
				context.client.InterruptCheck();
			}
			if (level == 0) {
				if (v_l != start_l) {
					return;
				}
				vector<idx_t> nodes {start};
				for (const auto &step : path) {
					nodes.push_back(step.neighbor);
				}
				if (!from_left) {
					std::reverse(nodes.begin(), nodes.end());
				}
				if (bind.has_value) {
					node_paths.push_back(std::move(nodes));
				}
				if (!per_step) {
					state.rows.push_back(
					    {0, CsrVertexId(snapshot, delta, start), CsrVertexId(snapshot, delta, target), path_index});
				} else {
					for (const auto &step : path) {
						const auto from = CsrVertexId(snapshot, delta, step.vertex);
						const auto to = CsrVertexId(snapshot, delta, step.neighbor);
						state.rows.push_back({step.edge_id, outgoing ? from : to, outgoing ? to : from, path_index});
					}
				}
				path_index++;
				return;
			}
			const auto want_d = NumericCast<int32_t>(level - 1);
			for (auto pos = rev_offsets[v_l]; pos < rev_offsets[v_l + 1]; pos++) {
				const auto prev_l = rev_nbrs[pos];
				if (dist[prev_l] == want_d) {
					path[level - 1] = {base_ord + prev_l, base_ord + v_l, has_eids ? rev_eids[pos] : uint64_t(0)};
					walk_typed(prev_l, level - 1);
				}
			}
		};
		walk_typed(target_l, depth);
	} else {
		// The start is not settled, so that it can be its own target through a cycle.
		unordered_map<idx_t, vector<CsrAllShortestStep>> predecessors;
		vector<idx_t> frontier {start};
		uint64_t depth = 0;
		bool found = false;
		while (!found && !frontier.empty() && (unbounded || depth < maximum)) {
			context.client.InterruptCheck();
			depth++;
			unordered_map<idx_t, vector<CsrAllShortestStep>> level;
			for (const auto vertex : frontier) {
				CsrForEachEdge(snapshot, delta, vertex, outgoing, label->second, [&](idx_t neighbor, uint64_t edge_id) {
					if (predecessors.count(neighbor) == 0) {
						level[neighbor].push_back({vertex, neighbor, edge_id});
					}
				});
			}
			frontier.clear();
			for (auto &entry : level) {
				found = found || entry.first == target;
				frontier.push_back(entry.first);
				predecessors.emplace(entry.first, std::move(entry.second));
			}
		}
		if (!found) {
			return;
		}
		state.length = depth;
		// Walks back from the target. A start reached again above level zero has no paths
		// through it, because anything it could reach was settled at level one.
		vector<CsrAllShortestStep> path(depth);
		idx_t path_index = 0;
		std::function<void(idx_t, uint64_t)> walk = [&](idx_t vertex, uint64_t level) {
			if ((path_index & 1023) == 0) {
				context.client.InterruptCheck();
			}
			if (level == 0) {
				if (vertex != start) {
					return;
				}
				vector<idx_t> nodes {start};
				for (const auto &step : path) {
					nodes.push_back(step.neighbor);
				}
				if (!from_left) {
					std::reverse(nodes.begin(), nodes.end());
				}
				if (bind.has_value) {
					node_paths.push_back(std::move(nodes));
				}
				if (!per_step) {
					state.rows.push_back(
					    {0, CsrVertexId(snapshot, delta, start), CsrVertexId(snapshot, delta, target), path_index});
				} else {
					for (const auto &step : path) {
						const auto from = CsrVertexId(snapshot, delta, step.vertex);
						const auto to = CsrVertexId(snapshot, delta, step.neighbor);
						state.rows.push_back({step.edge_id, outgoing ? from : to, outgoing ? to : from, path_index});
					}
				}
				path_index++;
				return;
			}
			auto entry = predecessors.find(vertex);
			if (entry == predecessors.end()) {
				return;
			}
			for (const auto &step : entry->second) {
				path[level - 1] = step;
				walk(step.vertex, level - 1);
			}
		};
		walk(target, depth);
	}
	if (!bind.has_value) {
		return;
	}
	// Each vertex's value is fetched once, however many paths it lies on.
	unordered_map<idx_t, Value> value_by_vertex;
	if (!bind.keyed_value_column.empty()) {
		const auto graph = GqlGetTopologySource(context.client, fields[0].GetValue<string>());
		if (!graph) {
			throw InvalidInputException("Graph '%s' changed while a path search was reading it",
			                            fields[0].GetValue<string>());
		}
		vector<uint64_t> ids;
		for (const auto &nodes : node_paths) {
			for (const auto node : nodes) {
				if (value_by_vertex.emplace(node, Value(bind.value_type)).second) {
					ids.push_back(CsrVertexId(snapshot, delta, node));
				}
			}
		}
		const auto loaded =
		    GqlLoadVertexProperty(context.client, *graph, bind.keyed_value_column, bind.value_type, ids);
		for (auto &entry : value_by_vertex) {
			auto value = loaded.find(CsrVertexId(snapshot, delta, entry.first));
			if (value != loaded.end()) {
				entry.second = value->second;
			}
		}
	} else if (bind.partitioned) {
		struct PartNodeRequest {
			idx_t part_idx;
			row_t row_id;
			idx_t node;
			bool operator<(const PartNodeRequest &o) const {
				return part_idx != o.part_idx ? part_idx < o.part_idx : row_id < o.row_id;
			}
		};
		vector<PartNodeRequest> part_requests;
		for (const auto &nodes : node_paths) {
			for (const auto node : nodes) {
				if (!value_by_vertex.emplace(node, Value(bind.value_type)).second) {
					continue;
				}
				const auto canonical_id = CsrVertexId(snapshot, delta, node);
				idx_t part_idx = 0;
				uint64_t local_row_id = 0;
				bool found = false;
				if (delta && !delta->updated_vertex_row_ids.empty()) {
					auto uit = delta->updated_vertex_row_ids.find(canonical_id);
					if (uit != delta->updated_vertex_row_ids.end()) {
						part_idx = uit->second.first;
						local_row_id = uit->second.second;
						found = true;
					}
				}
				if (!found && snapshot.vertex_partitions_disjoint &&
				    snapshot.TryFindVertexPartition(canonical_id, part_idx) &&
				    snapshot.vertex_partitions[part_idx].ids_match_rowids) {
					local_row_id = canonical_id - snapshot.vertex_partitions[part_idx].min_id;
					found = true;
				}
				if (!found && !snapshot.noncontiguous_vertex_row_ids.empty()) {
					auto nit = snapshot.noncontiguous_vertex_row_ids.find(canonical_id);
					if (nit != snapshot.noncontiguous_vertex_row_ids.end()) {
						part_idx = nit->second.first;
						local_row_id = nit->second.second;
						found = true;
					}
				}
				if (!found && delta && node >= snapshot.vertex_ids.size()) {
					const auto delta_idx = node - snapshot.vertex_ids.size();
					if (delta_idx < delta->vertex_partition_indices.size()) {
						part_idx = delta->vertex_partition_indices[delta_idx];
						local_row_id = delta->vertex_row_ids[delta_idx];
						found = true;
					}
				}
				if (found && part_idx < bind.partition_tables.size() &&
				    bind.partition_value_columns[part_idx].IsValid()) {
					part_requests.push_back({part_idx, NumericCast<row_t>(local_row_id), node});
				}
			}
		}
		std::sort(part_requests.begin(), part_requests.end());
		DataChunk fetched;
		fetched.Initialize(Allocator::Get(context.client), {bind.value_type});
		idx_t pos = 0;
		while (pos < part_requests.size()) {
			const auto p = part_requests[pos].part_idx;
			idx_t end = pos + 1;
			while (end < part_requests.size() && part_requests[end].part_idx == p) {
				end++;
			}
			auto &tbl = bind.partition_tables[p]->Cast<DuckTableEntry>();
			auto &transaction = DuckTransaction::Get(context.client, tbl.catalog);
			vector<StorageIndex> column_ids {
			    tbl.GetStorageIndex(ColumnIndex(bind.partition_value_columns[p].GetIndex()))};
			ColumnFetchState part_fetch_state;
			for (idx_t i = pos; i < end; i++) {
				fetched.Reset();
				auto row_id = part_requests[i].row_id;
				Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(&row_id), 1);
				tbl.GetStorage().Fetch(transaction, fetched, column_ids, row_ids, 1, part_fetch_state);
				if (fetched.size() == 1) {
					value_by_vertex[part_requests[i].node] = fetched.GetValue(0, 0);
				}
			}
			pos = end;
		}
	} else {
		vector<pair<row_t, idx_t>> requests;
		for (const auto &nodes : node_paths) {
			for (const auto node : nodes) {
				if (value_by_vertex.emplace(node, Value(bind.value_type)).second) {
					const auto row_id = CsrVertexRowId(snapshot, delta, node);
					requests.emplace_back(NumericCast<row_t>(row_id), node);
				}
			}
		}
		std::sort(requests.begin(), requests.end());
		auto &table = bind.table->Cast<DuckTableEntry>();
		auto &transaction = DuckTransaction::Get(context.client, table.catalog);
		vector<StorageIndex> column_ids {table.GetStorageIndex(ColumnIndex(bind.value_column.GetIndex()))};
		DataChunk fetched;
		fetched.Initialize(Allocator::Get(context.client), {bind.value_type});
		for (idx_t index = 0; index < requests.size(); index++) {
			fetched.Reset();
			auto row_id = requests[index].first;
			Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(&row_id), 1);
			table.GetStorage().Fetch(transaction, fetched, column_ids, row_ids, 1, state.fetch_state);
			if (fetched.size() == 1) {
				value_by_vertex[requests[index].second] = fetched.GetValue(0, 0);
			}
		}
	}
	for (const auto &nodes : node_paths) {
		vector<Value> values;
		for (const auto node : nodes) {
			values.push_back(value_by_vertex.at(node));
		}
		state.values.push_back(Value::LIST(bind.value_type, std::move(values)));
	}
}

static OperatorResultType CsrAllShortestFunction(ExecutionContext &context, TableFunctionInput &data_p,
                                                 DataChunk &input, DataChunk &output) {
	auto &state = data_p.local_state->Cast<CsrAllShortestLocalState>();
	auto &bind = data_p.bind_data->Cast<CsrAllShortestBindData>();
	if (!state.searched) {
		SearchCsrAllShortest(context, input, bind, data_p.global_state->Cast<CsrExpandGlobalState>(), state);
		state.searched = true;
	}
	const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.cursor);
	if (count == 0) {
		state.searched = false;
		output.SetChildCardinality(0);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto edges = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto sources = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
	auto targets = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	auto lengths = FlatVector::GetDataMutable<uint64_t>(output.data[4]);
	output.data[3].Reference(Value(state.edge_label), count_t(count));
	for (idx_t index = 0; index < count; index++) {
		const auto &row = state.rows[state.cursor + index];
		edges[index] = row.edge_id;
		sources[index] = row.source_id;
		targets[index] = row.target_id;
		lengths[index] = state.length;
		if (bind.has_value) {
			output.data[5].SetValue(index, state.values[row.path]);
		}
	}
	state.cursor += count;
	output.SetChildCardinality(count);
	return OperatorResultType::HAVE_MORE_OUTPUT;
}

struct VertexLookupBindData : ElementFetchBindData {
	using ElementFetchBindData::ElementFetchBindData;

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<VertexLookupBindData>(graph_name, element_kind, table);
		result->column_ids = column_ids;
		result->projected = projected;
		result->partitioned = partitioned;
		result->partition_tables = partition_tables;
		result->partition_column_ids = partition_column_ids;
		result->partition_label_values = partition_label_values;
		result->output_types = output_types;
		result->index_column = index_column;
		return std::move(result);
	}

	bool Equals(const FunctionData &other_p) const override {
		return ElementFetchBindData::Equals(other_p) &&
		       index_column == other_p.Cast<VertexLookupBindData>().index_column;
	}

	string index_column;
};

static unique_ptr<FunctionData> VertexLookupBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto graph_name = GqlGetSelectedGraph(context);
	GqlTableGraphBinding binding;
	if (!GqlTryLoadTableGraph(context, graph_name, binding) ||
	    !StringUtil::CIEquals(binding.vertex.ownership, "MANAGED")) {
		throw BinderException("GQL vertex lookup requires a managed graph");
	}
	if (input.input_table_types.size() != 1 || input.input_table_types[0].id() != LogicalTypeId::STRUCT) {
		throw BinderException("GQL vertex lookup requires a value, index, and column-schema struct");
	}
	const auto &fields = StructType::GetChildTypes(input.input_table_types[0]);
	if ((fields.size() != 3 && fields.size() != 4) || fields[0].first != "value" || fields[1].first != "index" ||
	    fields[1].second.id() != LogicalTypeId::STRUCT || fields[2].first != "columns" ||
	    fields[2].second.id() != LogicalTypeId::STRUCT) {
		throw BinderException("GQL vertex lookup requires value, index STRUCT, and columns STRUCT");
	}
	string index_column = StructType::GetChildTypes(fields[1].second)[0].first.GetIdentifierName();
	string label_spec;
	if (fields.size() == 4 && fields[3].first == "labels" && fields[3].second.id() == LogicalTypeId::STRUCT &&
	    !StructType::GetChildTypes(fields[3].second).empty()) {
		label_spec = StructType::GetChildTypes(fields[3].second)[0].first.GetIdentifierName();
	}
	vector<string> requested_order;
	unordered_set<string> requested;
	for (const auto &field : StructType::GetChildTypes(fields[2].second)) {
		auto nm = field.first.GetIdentifierName();
		if (requested.insert(StringUtil::Lower(nm)).second) {
			requested_order.push_back(std::move(nm));
		}
	}

	if (binding.vertex.IsPartitionedManaged()) {
		auto matched = binding.vertex.MatchingManagedPartitions(label_spec);
		auto result = make_uniq<VertexLookupBindData>(std::move(graph_name), "vertex", nullptr);
		result->projected = true;
		result->partitioned = true;
		result->index_column = std::move(index_column);
		unordered_map<string, LogicalType> col_types;
		col_types.emplace("__gql_id", LogicalType::UBIGINT);
		col_types.emplace("__gql_label", LogicalType::LIST(LogicalType::VARCHAR));
		for (const auto *part : matched) {
			auto &catalog = Catalog::GetCatalog(context, Identifier(part->catalog_name));
			auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(part->schema_name),
			                              Identifier(part->table_name), OnEntryNotFound::THROW_EXCEPTION);
			auto &tbl = entry->Cast<TableCatalogEntry>();
			if (!tbl.IsDuckTable()) {
				throw BinderException("GQL vertex lookup requires native DuckDB table storage");
			}
			for (const auto &column : tbl.GetColumns().Logical()) {
				col_types.emplace(StringUtil::Lower(column.Name().GetIdentifierName()), column.Type());
			}
			if (tbl.ColumnExists(Identifier(result->index_column))) {
				result->partition_tables.push_back(&tbl);
				result->partition_label_values.push_back(MakePartitionStaticLabelValue(part->static_labels, true));
			}
		}
		for (const auto &cname : requested_order) {
			auto it = col_types.find(StringUtil::Lower(cname));
			if (it == col_types.end()) {
				throw BinderException("Unknown GQL vertex lookup column '%s'", cname);
			}
			names.push_back(Identifier(cname));
			return_types.push_back(it->second);
			result->output_types.push_back(it->second);
		}
		result->partition_column_ids.resize(result->partition_tables.size());
		for (idx_t p = 0; p < result->partition_tables.size(); p++) {
			auto *tbl = result->partition_tables[p];
			auto &pcols = result->partition_column_ids[p];
			pcols.reserve(names.size());
			for (const auto &out_name : names) {
				const auto &nm = out_name.GetIdentifierName();
				if (StringUtil::CIEquals(nm, "__gql_label")) {
					pcols.push_back(GQL_FETCH_COL_STATIC_LABEL);
				} else if (tbl->ColumnExists(Identifier(nm))) {
					pcols.push_back(tbl->GetColumn(Identifier(nm)).Logical().index);
				} else {
					pcols.push_back(GQL_FETCH_COL_ABSENT);
				}
			}
		}
		return std::move(result);
	}

	auto &catalog = Catalog::GetCatalog(context, Identifier(binding.vertex.catalog_name));
	auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(binding.vertex.schema_name),
	                              Identifier(binding.vertex.table_name), OnEntryNotFound::THROW_EXCEPTION);
	auto &table = entry->Cast<TableCatalogEntry>();
	if (!table.IsDuckTable()) {
		throw BinderException("GQL vertex lookup requires native DuckDB table storage");
	}
	auto result = make_uniq<VertexLookupBindData>(std::move(graph_name), "vertex", &table);
	result->projected = true;
	result->index_column = std::move(index_column);
	for (const auto &column : table.GetColumns().Logical()) {
		if (requested.erase(StringUtil::Lower(column.Name().GetIdentifierName())) == 0) {
			continue;
		}
		names.push_back(column.Name());
		return_types.push_back(column.Type());
		result->output_types.push_back(column.Type());
		result->column_ids.push_back(column.Logical().index);
	}
	if (!requested.empty()) {
		throw BinderException("Unknown GQL vertex lookup column '%s'", *requested.begin());
	}
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> VertexLookupGlobalInit(ClientContext &, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<VertexLookupBindData>();
	auto result = make_uniq<ElementFetchGlobalState>(data.table);
	if (data.partitioned) {
		result->active_output_indices.reserve(input.column_indexes.size());
		for (const auto &column : input.column_indexes) {
			if (column.IsVirtualColumn()) {
				throw NotImplementedException("GQL vertex lookup does not expose virtual columns");
			}
			result->active_output_indices.push_back(column.GetPrimaryIndex());
		}
		const auto pcount = data.partition_tables.size();
		result->partition_storage_ids.resize(pcount);
		result->partition_out_positions.resize(pcount);
		result->partition_fetch_types.resize(pcount);
		for (idx_t p = 0; p < pcount; p++) {
			auto *tbl = data.partition_tables[p];
			for (idx_t out_pos = 0; out_pos < result->active_output_indices.size(); out_pos++) {
				const auto logical_out = result->active_output_indices[out_pos];
				const auto pcol = data.partition_column_ids[p][logical_out];
				if (pcol == GQL_FETCH_COL_ABSENT || pcol == GQL_FETCH_COL_STATIC_LABEL ||
				    pcol == GQL_FETCH_COL_CANONICAL_ID) {
					continue;
				}
				result->partition_storage_ids[p].push_back(tbl->GetStorageIndex(ColumnIndex(pcol)));
				result->partition_out_positions[p].push_back(out_pos);
				result->partition_fetch_types[p].push_back(data.output_types[logical_out]);
			}
		}
		return std::move(result);
	}
	for (const auto &column : input.column_indexes) {
		if (column.IsVirtualColumn()) {
			throw NotImplementedException("GQL vertex lookup does not expose virtual columns");
		}
		auto mapped = ColumnIndex(data.column_ids.at(column.GetPrimaryIndex()), column.GetChildIndexes());
		result->column_ids.push_back(data.table->GetStorageIndex(mapped));
	}
	return std::move(result);
}

struct VertexLookupLocalState : LocalTableFunctionState {
	ColumnFetchState fetch_state;
	vector<row_t> row_ids;
	vector<pair<uint32_t, row_t>> part_row_ids;
	idx_t cursor = 0;
	bool probed = false;
};

static unique_ptr<LocalTableFunctionState> VertexLookupLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                 GlobalTableFunctionState *) {
	return make_uniq<VertexLookupLocalState>();
}

// Candidates only: Fetch applies visibility and the MATCH predicate stays above this.
static OperatorResultType VertexLookupFunction(ExecutionContext &context, TableFunctionInput &data_p, DataChunk &input,
                                               DataChunk &output) {
	auto &local = data_p.local_state->Cast<VertexLookupLocalState>();
	auto &bind = data_p.bind_data->Cast<VertexLookupBindData>();
	auto &global = data_p.global_state->Cast<ElementFetchGlobalState>();
	if (bind.partitioned) {
		if (!local.probed) {
			local.probed = true;
			local.part_row_ids.clear();
			local.cursor = 0;
			input.data[0].Flatten();
			const auto &values = StructVector::GetEntries(input.data[0])[0];
			vector<idx_t> matches;
			for (idx_t p = 0; p < bind.partition_tables.size(); p++) {
				auto &tbl = bind.partition_tables[p]->Cast<DuckTableEntry>();
				for (idx_t row = 0; row < input.size(); row++) {
					auto value = values.GetValue(row);
					if (value.IsNull()) {
						continue;
					}
					matches.clear();
					if (!GqlProbePropertyIndex(context.client, tbl, bind.index_column, value,
					                           NumericLimits<idx_t>::Maximum(), matches)) {
						throw InvalidInputException(
						    "GQL property index on '%s' is unavailable; prepare the statement again",
						    bind.index_column);
					}
					for (const auto match : matches) {
						local.part_row_ids.emplace_back(NumericCast<uint32_t>(p), NumericCast<row_t>(match));
					}
				}
			}
			std::sort(local.part_row_ids.begin(), local.part_row_ids.end());
			local.part_row_ids.erase(std::unique(local.part_row_ids.begin(), local.part_row_ids.end()),
			                         local.part_row_ids.end());
		}
		while (local.cursor < local.part_row_ids.size()) {
			const auto p = local.part_row_ids[local.cursor].first;
			idx_t end = local.cursor + 1;
			while (end < local.part_row_ids.size() && local.part_row_ids[end].first == p &&
			       end - local.cursor < STANDARD_VECTOR_SIZE) {
				end++;
			}
			const auto count = end - local.cursor;
			local.row_ids.resize(count);
			for (idx_t i = 0; i < count; i++) {
				local.row_ids[i] = local.part_row_ids[local.cursor + i].second;
			}
			local.cursor = end;
			auto &tbl = bind.partition_tables[p]->Cast<DuckTableEntry>();
			auto &transaction = DuckTransaction::Get(context.client, tbl.catalog);
			const auto &p_storage_ids = global.partition_storage_ids[p];
			const auto &p_out_pos = global.partition_out_positions[p];
			const auto &p_types = global.partition_fetch_types[p];
			idx_t emitted = count;
			if (!p_storage_ids.empty()) {
				DataChunk fetched;
				fetched.Initialize(Allocator::Get(context.client), p_types);
				Vector rids(LogicalType::ROW_TYPE, data_ptr_cast(local.row_ids.data()), count);
				ColumnFetchState pstate;
				tbl.GetStorage().Fetch(transaction, fetched, p_storage_ids, rids, count, pstate);
				emitted = fetched.size();
				if (emitted == 0) {
					continue;
				}
				for (idx_t c = 0; c < p_out_pos.size(); c++) {
					VectorOperations::Copy(fetched.data[c], output.data[p_out_pos[c]], emitted, 0, 0);
				}
			}
			for (idx_t out_c = 0; out_c < global.active_output_indices.size(); out_c++) {
				const auto logical_out = global.active_output_indices[out_c];
				const auto pcol = bind.partition_column_ids[p][logical_out];
				if (pcol == GQL_FETCH_COL_ABSENT) {
					for (idx_t i = 0; i < emitted; i++) {
						FlatVector::SetNull(output.data[out_c], i, true);
					}
				} else if (pcol == GQL_FETCH_COL_STATIC_LABEL) {
					for (idx_t i = 0; i < emitted; i++) {
						output.data[out_c].SetValue(i, bind.partition_label_values[p]);
					}
				}
			}
			output.SetChildCardinality(emitted);
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
		local.probed = false;
		output.SetChildCardinality(0);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto &table = global.table->Cast<DuckTableEntry>();
	if (!local.probed) {
		local.probed = true;
		local.row_ids.clear();
		local.cursor = 0;
		input.data[0].Flatten();
		const auto &values = StructVector::GetEntries(input.data[0])[0];
		vector<idx_t> matches;
		for (idx_t row = 0; row < input.size(); row++) {
			auto value = values.GetValue(row);
			if (value.IsNull()) {
				continue;
			}
			matches.clear();
			if (!GqlProbePropertyIndex(context.client, table, bind.index_column, value, NumericLimits<idx_t>::Maximum(),
			                           matches)) {
				throw InvalidInputException("GQL property index on '%s' is unavailable; prepare the statement again",
				                            bind.index_column);
			}
			for (const auto match : matches) {
				local.row_ids.push_back(NumericCast<row_t>(match));
			}
		}
		std::sort(local.row_ids.begin(), local.row_ids.end());
		local.row_ids.erase(std::unique(local.row_ids.begin(), local.row_ids.end()), local.row_ids.end());
	}
	// Each call that emits rows is followed by another, which ends this input when empty.
	while (local.cursor < local.row_ids.size()) {
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, local.row_ids.size() - local.cursor);
		Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(local.row_ids.data() + local.cursor), count);
		auto &transaction = DuckTransaction::Get(context.client, table.catalog);
		table.GetStorage().Fetch(transaction, output, global.column_ids, row_ids, count, local.fetch_state);
		local.cursor += count;
		if (output.size() > 0) {
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
	}
	local.probed = false;
	output.SetChildCardinality(0);
	return OperatorResultType::NEED_MORE_INPUT;
}

// A cursor at or past base_end indexes delta_edges.
struct CsrPathFrame {
	idx_t vertex = 0;
	idx_t cursor = 0;
	idx_t end = 0;
	idx_t base_end = 0;
	const vector<GqlCsrDeltaEdge> *delta_edges = nullptr;
};

struct CsrPathExpandLocalState : LocalTableFunctionState {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
	string graph_name;
	string edge_label;
	vector<CsrPathFrame> frames;
	vector<uint64_t> edge_ids;
	// Short trails avoid hash-table overhead. Once a trail reaches the threshold,
	// keep membership in sync through backtracking until this input is exhausted.
	unordered_set<uint64_t> active_edge_ids;
	bool indexed_edges = false;
	bool initialized = false;
	bool active = false;
	bool outgoing = true;
	bool label_exists = true;
	bool unbounded = false;
	bool zero_pending = false;
	uint32_t label_id = 0;
	idx_t minimum_repetitions = 1;
	idx_t maximum_repetitions = 1;
	uint64_t start_id = 0;
	uint64_t current_end_id = 0;
};

static unique_ptr<FunctionData> CsrPathExpandBind(ClientContext &, TableFunctionBindInput &,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type", "__gql_length"};
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::VARCHAR,
	                LogicalType::UBIGINT};
	return make_uniq<TableFunctionData>();
}

static unique_ptr<LocalTableFunctionState> CsrPathExpandLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                  GlobalTableFunctionState *) {
	return make_uniq<CsrPathExpandLocalState>();
}

static void ResetCsrPathExpansionInput(CsrPathExpandLocalState &state) {
	state.frames.clear();
	state.edge_ids.clear();
	state.active_edge_ids.clear();
	state.indexed_edges = false;
	state.initialized = false;
	state.active = false;
	state.outgoing = true;
	state.unbounded = false;
	state.zero_pending = false;
	state.minimum_repetitions = 1;
	state.maximum_repetitions = 1;
	state.start_id = 0;
	state.current_end_id = 0;
}

static CsrPathFrame MakeCsrPathFrame(const CsrPathExpandLocalState &state, idx_t vertex) {
	CsrPathFrame frame;
	frame.vertex = vertex;
	if (vertex < state.snapshot->vertex_ids.size()) {
		const auto &offsets = state.outgoing ? state.snapshot->outgoing_offsets : state.snapshot->incoming_offsets;
		frame.cursor = NumericCast<idx_t>(offsets[vertex]);
		frame.base_end = NumericCast<idx_t>(offsets[vertex + 1]);
	}
	frame.delta_edges = CsrDeltaEdges(state.delta.get(), vertex, state.outgoing);
	frame.end = frame.base_end + (frame.delta_edges ? frame.delta_edges->size() : 0);
	return frame;
}

static void InitializeCsrPathExpansion(ExecutionContext &context, DataChunk &input, CsrExpandGlobalState &global,
                                       CsrPathExpandLocalState &state) {
	if (input.size() != 1 || input.ColumnCount() != 1) {
		throw InternalException("GQL CSR path expansion requires one lateral input row");
	}
	auto packed = input.data[0].GetValue(0);
	if (packed.IsNull()) {
		state.initialized = true;
		return;
	}
	auto &fields = StructValue::GetChildren(packed);
	if (fields.size() != 7 || fields[0].IsNull() || fields[2].IsNull() || fields[3].IsNull() || fields[4].IsNull() ||
	    fields[5].IsNull() || fields[6].IsNull()) {
		throw InvalidInputException("GQL CSR path expansion requires graph, direction, label, and bounds");
	}
	auto graph_name = fields[0].GetValue<string>();
	auto direction = StringUtil::Lower(fields[2].GetValue<string>());
	auto edge_label = StringUtil::Lower(fields[3].GetValue<string>());
	state.minimum_repetitions = NumericCast<idx_t>(fields[4].GetValue<uint64_t>());
	state.maximum_repetitions = NumericCast<idx_t>(fields[5].GetValue<uint64_t>());
	state.unbounded = fields[6].GetValue<bool>();
	if (direction != "out" && direction != "in") {
		throw InvalidInputException("GQL CSR path expansion direction must be 'out' or 'in'");
	}
	if (edge_label.empty() || (!state.unbounded && state.minimum_repetitions == 0) ||
	    (!state.unbounded && state.minimum_repetitions > state.maximum_repetitions)) {
		throw InvalidInputException("GQL CSR path expansion has an invalid label or repetition range");
	}
	state.outgoing = direction == "out";
	if (fields[1].IsNull()) {
		state.initialized = true;
		return;
	}
	state.start_id = fields[1].GetValue<uint64_t>();
	if (!state.snapshot || state.snapshot->on_demand || state.graph_name != graph_name) {
		GqlTopologyRequest request;
		request.edge_label = edge_label;
		request.outgoing = state.outgoing;
		request.edge_ids = true;
		request.start_id = state.start_id;
		request.maximum_depth = state.maximum_repetitions;
		request.unbounded = state.unbounded;
		auto lease = AcquireCsrPathLease(context, global, graph_name, request);
		state.snapshot = lease.snapshot;
		state.delta = lease.delta;
		state.graph_name = std::move(graph_name);
		state.edge_label.clear();
	}
	if (state.edge_label != edge_label) {
		state.edge_label = std::move(edge_label);
		auto label = state.snapshot->label_ids.find(state.edge_label);
		state.label_exists = label != state.snapshot->label_ids.end();
		state.label_id = state.label_exists ? label->second : 0;
	}
	state.zero_pending = state.minimum_repetitions == 0;
	idx_t vertex;
	if (!CsrTryGetOrdinal(*state.snapshot, state.delta.get(), state.start_id, vertex)) {
		// An on-demand topology leaves out vertices without edges, which still end an empty path.
		state.active = state.snapshot->on_demand && state.zero_pending;
		state.initialized = true;
		return;
	}
	state.frames.push_back(MakeCsrPathFrame(state, vertex));
	state.active = state.label_exists;
	state.initialized = true;
}

static bool NextCsrPath(CsrPathExpandLocalState &state) {
	if (state.zero_pending) {
		state.zero_pending = false;
		state.current_end_id = state.start_id;
		return true;
	}
	const auto &neighbors = state.outgoing ? state.snapshot->outgoing_neighbors : state.snapshot->incoming_neighbors;
	const auto &edge_ids = state.outgoing ? state.snapshot->outgoing_edge_ids : state.snapshot->incoming_edge_ids;
	const auto &label_ids = state.outgoing ? state.snapshot->outgoing_label_ids : state.snapshot->incoming_label_ids;
	while (!state.frames.empty()) {
		auto &frame = state.frames.back();
		if (frame.cursor >= frame.end) {
			state.frames.pop_back();
			if (!state.edge_ids.empty() && state.edge_ids.size() >= state.frames.size()) {
				if (state.indexed_edges) {
					state.active_edge_ids.erase(state.edge_ids.back());
				}
				state.edge_ids.pop_back();
			}
			continue;
		}
		auto edge_offset = frame.cursor++;
		const bool in_base = edge_offset < frame.base_end;
		const auto *delta_edge = in_base ? nullptr : &(*frame.delta_edges)[edge_offset - frame.base_end];
		if ((in_base ? label_ids[edge_offset] : delta_edge->label_id) != state.label_id) {
			continue;
		}
		auto edge_id = in_base ? edge_ids[edge_offset] : delta_edge->edge_id;
		idx_t neighbor = in_base ? neighbors[edge_offset] : delta_edge->neighbor;
		if (state.delta && (state.delta->IsEdgeDeleted(edge_id) ||
		                    state.delta->IsVertexDeleted(CsrVertexId(*state.snapshot, state.delta.get(), neighbor)))) {
			continue;
		}
		static constexpr idx_t EDGE_MEMBERSHIP_THRESHOLD = 64;
		if (!state.indexed_edges && state.edge_ids.size() >= EDGE_MEMBERSHIP_THRESHOLD) {
			state.active_edge_ids.insert(state.edge_ids.begin(), state.edge_ids.end());
			state.indexed_edges = true;
		}
		if (state.indexed_edges) {
			if (!state.active_edge_ids.insert(edge_id).second) {
				continue;
			}
		} else {
			if (std::find(state.edge_ids.begin(), state.edge_ids.end(), edge_id) != state.edge_ids.end()) {
				continue;
			}
		}
		state.edge_ids.push_back(edge_id);
		auto depth = state.edge_ids.size();
		auto descend = state.unbounded || depth < state.maximum_repetitions;
		CsrPathFrame next;
		next.vertex = neighbor;
		state.frames.push_back(descend ? MakeCsrPathFrame(state, neighbor) : next);
		state.current_end_id = CsrVertexId(*state.snapshot, state.delta.get(), neighbor);
		if (depth >= state.minimum_repetitions) {
			return true;
		}
	}
	return false;
}

static OperatorResultType CsrPathExpandFunction(ExecutionContext &context, TableFunctionInput &data_p, DataChunk &input,
                                                DataChunk &output) {
	auto &state = data_p.local_state->Cast<CsrPathExpandLocalState>();
	if (!state.initialized) {
		auto &global = data_p.global_state->Cast<CsrExpandGlobalState>();
		InitializeCsrPathExpansion(context, input, global, state);
	}
	if (!state.active) {
		ResetCsrPathExpansionInput(state);
		return OperatorResultType::NEED_MORE_INPUT;
	}

	auto result_edges = FlatVector::GetDataMutable<uint64_t>(output.data[0]);
	auto result_sources = FlatVector::GetDataMutable<uint64_t>(output.data[1]);
	auto result_targets = FlatVector::GetDataMutable<uint64_t>(output.data[2]);
	output.data[3].Reference(Value(state.edge_label), count_t(STANDARD_VECTOR_SIZE));
	auto result_lengths = FlatVector::GetDataMutable<uint64_t>(output.data[4]);
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && NextCsrPath(state)) {
		auto edge_id = state.edge_ids.empty() ? 0 : state.edge_ids.back();
		result_edges[count] = edge_id;
		result_sources[count] = state.outgoing ? state.start_id : state.current_end_id;
		result_targets[count] = state.outgoing ? state.current_end_id : state.start_id;
		result_lengths[count] = state.edge_ids.size();
		count++;
	}
	output.SetChildCardinality(count);
	// A standalone table scan consumes this in/out function until it emits an
	// empty chunk (it does not honor NEED_MORE_INPUT). Preserve the exhausted
	// state after the last nonempty chunk so that call cannot restart the seed.
	if (count > 0) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	ResetCsrPathExpansionInput(state);
	return OperatorResultType::NEED_MORE_INPUT;
}

static unique_ptr<FunctionData> CsrStatsBind(ClientContext &, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<CsrBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	auto weight = input.named_parameters.find("weight_property");
	if (weight != input.named_parameters.end() && !weight->second.IsNull()) {
		result->weight_property = StringUtil::Lower(weight->second.GetValue<string>());
	}
	names = {"graph_name",
	         "graph_version",
	         "vertex_count",
	         "edge_count",
	         "memory_bytes",
	         "build_count",
	         "cached",
	         "neighbor_width_bytes",
	         "vertex_ids_explicit",
	         "edge_labels_uniform",
	         "topology_bytes",
	         "identity_bytes",
	         "label_bytes",
	         "auxiliary_bytes",
	         "build_auxiliary_bytes",
	         "capability_mask",
	         "has_outgoing",
	         "has_incoming",
	         "has_edge_ids",
	         "has_edge_labels",
	         "has_vertex_labels",
	         "has_vertex_label_postings",
	         "has_edge_stats",
	         "has_out_degrees",
	         "snapshot_acquisition_count",
	         "source_catalog",
	         "source_snapshot_id",
	         "has_label_fanout_stats",
	         "label_fanout_pairs",
	         "endpoint_statistics_status",
	         "endpoint_label_groups",
	         "endpoint_combinations",
	         "endpoint_statistics_bytes",
	         "delta_vertex_count",
	         "delta_edge_count",
	         "loaded_from_disk"};
	return_types = {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::BOOLEAN, LogicalType::UBIGINT,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::UBIGINT, LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::BOOLEAN,
	                LogicalType::UBIGINT, LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::BOOLEAN};
	return std::move(result);
}

struct SingleRowState : GlobalTableFunctionState {
	bool done = false;
};

static unique_ptr<GlobalTableFunctionState> SingleRowInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SingleRowState>();
}

static void BuildCsrFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("CSR construction is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CsrBindData>();
	{
		// Migrate catalog-only additions before loading an existing graph. This
		// keeps CALL gql_build_csr usable as the first command after opening a
		// database created by an older DuckGQL build.
		Connection storage_connection(*context.db);
		GqlEnsureStorage(storage_connection);
	}
	auto storage = GetDerivedGraphStorageState(context);
	GqlTableGraphBinding binding;
	if (!GqlTryLoadTableGraph(context, data.graph_name, binding)) {
		throw InvalidInputException("Graph '%s' has no native tables; load it with "
		                            "COPY GRAPH before building CSR",
		                            data.graph_name);
	}
	PublishTableSnapshot(*storage,
	                     BuildTableSnapshot(context, data.graph_name,
	                                        GQL_CSR_FULL | (data.endpoint_statistics ? GQL_CSR_ENDPOINT_STATS : 0)),
	                     CsrCacheMemoryBudget(context));
	// Publication is followed by the same acquisition used by consumers. If a write
	// raced construction, CALL must not report a stale projection as successfully
	// prepared, unless a delta follows it.
	auto snapshot = AcquireFullLease(context, data.graph_name, *storage).snapshot;
	auto &database_manager = DatabaseManager::Get(context);
	auto database = database_manager.GetDatabase(database_manager.GetDefaultDatabase());
	if (database && !database->IsReadOnly() && !database->GetStorageManager().InMemory() && snapshot->supports_delta) {
		if (data.persist) {
			try {
				SaveCsrSnapshot(context, *snapshot);
			} catch (const std::exception &ex) {
				// The CSR is as usable without having been saved, and is built again after a restart.
				if (ErrorData(ex).Type() != ExceptionType::OUT_OF_MEMORY) {
					throw;
				}
			}
		} else {
			DropSavedCsrs(context, snapshot->vertex_table_key);
		}
	}
	auto build_count = ReadCsrBuildCount(*storage);

	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(data.graph_name));
	output.SetValue(1, 0, Value::UBIGINT(snapshot->graph_version));
	output.SetValue(2, 0, Value::UBIGINT(snapshot->vertex_ids.size()));
	output.SetValue(3, 0, Value::UBIGINT(snapshot->edge_count));
	output.SetValue(4, 0, Value::UBIGINT(snapshot->memory_bytes));
	output.SetValue(5, 0, Value::UBIGINT(build_count));
	state.done = true;
}

static void CsrStatsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto &data = input.bind_data->Cast<CsrBindData>();
	auto storage = GetDerivedGraphStorageState(context);
	shared_ptr<const GqlCsrSnapshot> snapshot;
	shared_ptr<const GqlCsrDelta> delta;
	try {
		snapshot = GetPreparedTableSnapshot(context, data.graph_name, *storage, 0, data.weight_property);
	} catch (const InvalidInputException &) {
		// The only CSR left may be one that a delta extends.
		if (!data.weight_property.empty()) {
			throw;
		}
		auto lease = AcquireFullLease(context, data.graph_name, *storage);
		snapshot = lease.snapshot;
		delta = lease.delta;
	}
	auto build_count = ReadCsrBuildCount(*storage);
	const idx_t delta_vertices = delta ? delta->vertex_ids.size() : 0;
	const idx_t delta_edges = delta ? delta->edge_count : 0;
	const idx_t deleted_vertices = delta ? delta->deleted_vertex_ids.size() : 0;
	const idx_t deleted_edges = delta ? delta->deleted_edge_ids.size() : 0;
	const idx_t live_vertices = snapshot->vertex_ids.size() + delta_vertices >= deleted_vertices
	                                ? snapshot->vertex_ids.size() + delta_vertices - deleted_vertices
	                                : 0;
	const idx_t live_edges =
	    snapshot->edge_count + delta_edges >= deleted_edges ? snapshot->edge_count + delta_edges - deleted_edges : 0;
	output.SetChildCardinality(1);
	output.data[0].SetValue(0, Value(data.graph_name));
	output.data[1].SetValue(0, Value::UBIGINT(snapshot->graph_version));
	output.data[2].SetValue(0, Value::UBIGINT(live_vertices));
	output.data[3].SetValue(0, Value::UBIGINT(live_edges));
	output.data[4].SetValue(0, Value::UBIGINT(snapshot->memory_bytes));
	output.data[5].SetValue(0, Value::UBIGINT(build_count));
	output.data[6].SetValue(0, Value(true));
	output.data[7].SetValue(0, Value::UBIGINT((snapshot->capabilities & GQL_CSR_OUTGOING)
	                                              ? snapshot->outgoing_neighbors.WidthBytes()
	                                              : snapshot->incoming_neighbors.WidthBytes()));
	output.data[8].SetValue(0, Value(!snapshot->vertex_ids.IsImplicitDense()));
	output.data[9].SetValue(0, Value(snapshot->outgoing_label_ids.IsUniform()));
	output.data[10].SetValue(0, Value::UBIGINT(snapshot->topology_bytes));
	output.data[11].SetValue(0, Value::UBIGINT(snapshot->identity_bytes));
	output.data[12].SetValue(0, Value::UBIGINT(snapshot->label_bytes));
	output.data[13].SetValue(0, Value::UBIGINT(snapshot->auxiliary_bytes));
	output.data[14].SetValue(0, Value::UBIGINT(snapshot->build_auxiliary_bytes));
	output.data[15].SetValue(0, Value::UBIGINT(snapshot->capabilities));
	output.data[16].SetValue(0, Value::BOOLEAN(snapshot->capabilities & GQL_CSR_OUTGOING));
	output.data[17].SetValue(0, Value::BOOLEAN(snapshot->capabilities & GQL_CSR_INCOMING));
	output.data[18].SetValue(0, Value::BOOLEAN(snapshot->capabilities & GQL_CSR_EDGE_IDS));
	output.data[19].SetValue(0, Value::BOOLEAN(snapshot->capabilities & GQL_CSR_EDGE_LABELS));
	output.data[20].SetValue(0, Value::BOOLEAN(snapshot->capabilities & GQL_CSR_VERTEX_LABELS));
	output.data[21].SetValue(0, Value::BOOLEAN(snapshot->capabilities & GQL_CSR_VERTEX_LABEL_POSTINGS));
	output.data[22].SetValue(0, Value::BOOLEAN(snapshot->capabilities & GQL_CSR_EDGE_STATS));
	output.data[27].SetValue(0, Value::BOOLEAN(snapshot->has_label_fanout_stats));
	output.data[28].SetValue(0, Value::UBIGINT(snapshot->label_fanout_stats.size()));
	output.data[29].SetValue(0, Value(snapshot->endpoint_statistics_status));
	output.data[30].SetValue(
	    0, Value::UBIGINT(snapshot->endpoint_statistics ? snapshot->endpoint_statistics->groups.size() : 0));
	output.data[31].SetValue(
	    0, Value::UBIGINT(snapshot->endpoint_statistics ? snapshot->endpoint_statistics->counts.size() : 0));
	output.data[32].SetValue(
	    0, Value::UBIGINT(snapshot->endpoint_statistics ? snapshot->endpoint_statistics->AllocatedBytes() : 0));
	output.data[23].SetValue(0, Value::BOOLEAN((snapshot->capabilities & GQL_CSR_OUT_DEGREES) ||
	                                           (snapshot->capabilities & GQL_CSR_OUTGOING)));
	output.data[24].SetValue(0, Value::UBIGINT(storage->acquisition_count.load()));
	output.data[25].SetValue(0, snapshot->has_source_snapshot ? Value(snapshot->source_catalog) : Value());
	output.data[26].SetValue(0, snapshot->has_source_snapshot ? Value::UBIGINT(snapshot->source_snapshot_id) : Value());
	output.data[33].SetValue(0, Value::UBIGINT(delta_vertices));
	output.data[34].SetValue(0, Value::UBIGINT(delta_edges));
	output.data[35].SetValue(0, Value::BOOLEAN(snapshot->loaded_from_disk));
	state.done = true;
}

struct CsrEdgeStatsState : GlobalTableFunctionState {
	shared_ptr<const GqlCsrSnapshot> snapshot;
	vector<pair<string, uint32_t>> labels;
	idx_t offset = 0;
};

static unique_ptr<FunctionData> CsrEdgeStatsBind(ClientContext &, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<CsrBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	names = {"edge_label",          "edge_count",          "outgoing_vertex_count", "incoming_vertex_count",
	         "avg_outgoing_degree", "avg_incoming_degree", "max_outgoing_degree",   "max_incoming_degree"};
	return_types = {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::UBIGINT, LogicalType::UBIGINT};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> CsrEdgeStatsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<CsrBindData>();
	auto result = make_uniq<CsrEdgeStatsState>();
	result->snapshot = GqlGetCsrSnapshot(context, data.graph_name);
	for (const auto &entry : result->snapshot->label_ids) {
		if (entry.second < result->snapshot->edge_label_stats.size() &&
		    result->snapshot->edge_label_stats[entry.second].edge_count > 0) {
			result->labels.emplace_back(entry.first, entry.second);
		}
	}
	std::sort(result->labels.begin(), result->labels.end());
	return std::move(result);
}

static void CsrEdgeStatsFunction(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CsrEdgeStatsState>();
	auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.labels.size() - state.offset);
	for (idx_t index = 0; index < count; index++) {
		const auto &label = state.labels[state.offset + index];
		const auto &stats = state.snapshot->edge_label_stats[label.second];
		output.data[0].SetValue(index, Value(label.first));
		output.data[1].SetValue(index, Value::UBIGINT(stats.edge_count));
		output.data[2].SetValue(index, Value::UBIGINT(stats.outgoing_vertex_count));
		output.data[3].SetValue(index, Value::UBIGINT(stats.incoming_vertex_count));
		output.data[4].SetValue(index, Value(stats.outgoing_vertex_count == 0 ? 0.0
		                                                                      : static_cast<double>(stats.edge_count) /
		                                                                            stats.outgoing_vertex_count));
		output.data[5].SetValue(index, Value(stats.incoming_vertex_count == 0 ? 0.0
		                                                                      : static_cast<double>(stats.edge_count) /
		                                                                            stats.incoming_vertex_count));
		output.data[6].SetValue(index, Value::UBIGINT(stats.max_outgoing_degree));
		output.data[7].SetValue(index, Value::UBIGINT(stats.max_incoming_degree));
	}
	state.offset += count;
	output.SetChildCardinality(count);
}

TableFunction GqlNeighborsFunction() {
	TableFunction function("gql_neighbors", {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::VARCHAR},
	                       NeighborsFunction);
	function.bind = NeighborsBind;
	function.init_global = NeighborsInit;
	return function;
}

TableFunction GqlCsrVerticesFunction() {
	TableFunction function("gql_csr_vertices", {LogicalType::VARCHAR, LogicalType::VARCHAR}, CsrVerticesFunction);
	function.bind = CsrVerticesBind;
	function.init_global = CsrVerticesInit;
	function.cardinality = CsrVerticesCardinality;
	return function;
}

TableFunctionSet GqlCsrExpandFunctions() {
	TableFunctionSet functions("gql_csr_expand");
	child_list_t<LogicalType> fields {{"graph_name", LogicalType::VARCHAR},
	                                  {"vertex_id", LogicalType::UBIGINT},
	                                  {"direction", LogicalType::VARCHAR},
	                                  {"edge_label", LogicalType::VARCHAR}};
	auto add_overload = [&]() {
		TableFunction function("gql_csr_expand", {LogicalType::STRUCT(fields)}, nullptr, CsrExpandBind,
		                       CsrExpandGlobalInit, CsrExpandLocalInit);
		function.in_out_function = CsrExpandFunction;
		functions.AddFunction(std::move(function));
	};
	add_overload();
	// Lowering passes a label the pattern requires, so the rows dropped here would
	// otherwise be expanded, joined, and only then rejected by the label predicate.
	fields.emplace_back("neighbor_label", LogicalType::VARCHAR);
	add_overload();
	// How many rows the graph optimizer expects, which DuckDB's join ordering reads from the plan.
	fields.emplace_back("estimated_rows", LogicalType::UBIGINT);
	add_overload();
	return functions;
}

idx_t GqlLabelPostingSize(const GqlCsrSnapshot &snapshot, const string &label) {
	auto entry = snapshot.label_ids.find(StringUtil::Lower(label));
	if (entry == snapshot.label_ids.end() || entry->second + 1 >= snapshot.vertex_label_posting_offsets.size()) {
		return 0;
	}
	auto start = snapshot.vertex_label_posting_offsets[entry->second];
	auto end = snapshot.vertex_label_posting_offsets[entry->second + 1];
	return NumericCast<idx_t>(end - start);
}

bool GqlLabelPostingBeatsScan(const GqlCsrSnapshot &snapshot, const string &label) {
	auto threshold = MaxValue<idx_t>(1024, snapshot.vertex_ids.size() / 16);
	return GqlLabelPostingSize(snapshot, label) <= threshold;
}

bool GqlCsrHasVertexLabels(const GqlCsrSnapshot &snapshot) {
	return snapshot.vertex_label_offsets.size() == snapshot.vertex_ids.size() + 1;
}

bool GqlCsrLabelIdRange(const GqlCsrSnapshot &snapshot, const string &label, uint64_t &low, uint64_t &high) {
	idx_t start, end;
	if (!TryCsrVertexLabelRange(snapshot, label, start, end) || start >= end) {
		return false;
	}
	// Postings list each label's vertices in ordinal order, and ordinals follow vertex IDs.
	low = snapshot.vertex_ids[snapshot.vertex_label_postings[start]];
	high = snapshot.vertex_ids[snapshot.vertex_label_postings[end - 1]];
	return true;
}

bool GqlCsrUnchangedSinceBuild(ClientContext &context, const GqlCsrSnapshot &snapshot) {
	if (snapshot.write_generation != ReadCsrWriteGeneration(context)) {
		return false;
	}
	// A loaded snapshot is unchecked until its first read, and a delta holds vertices it does not list.
	auto storage = GetDerivedGraphStorageState(context);
	lock_guard<mutex> guard(storage->lock);
	return snapshot.synced_generation != NumericLimits<uint64_t>::Maximum() &&
	       (!snapshot.delta || snapshot.delta->vertex_ids.empty());
}

// A label check costs cache misses per row, so it must remove enough rows to pay.
static constexpr double GQL_NEIGHBOR_LABEL_MAX_MATCHING = 0.9;

bool GqlNeighborLabelIsSelective(const GqlCsrSnapshot &snapshot, const string &edge_label, const string &direction,
                                 const string &neighbor_label) {
	if (!snapshot.has_label_fanout_stats) {
		return true;
	}
	auto edge = snapshot.label_ids.find(StringUtil::Lower(edge_label));
	auto vertex = snapshot.label_ids.find(StringUtil::Lower(neighbor_label));
	if (edge == snapshot.label_ids.end() || vertex == snapshot.label_ids.end() ||
	    edge->second >= snapshot.edge_label_stats.size()) {
		return true;
	}
	auto stats = snapshot.label_fanout_stats.find(GqlCsrLabelFanoutKey(vertex->second, edge->second));
	if (stats == snapshot.label_fanout_stats.end()) {
		return true;
	}
	// The neighbor is the far endpoint: the target of an outgoing expansion.
	const auto matching = direction == "out" ? stats->second.incoming_edges : stats->second.outgoing_edges;
	return static_cast<double>(matching) <
	       GQL_NEIGHBOR_LABEL_MAX_MATCHING * static_cast<double>(snapshot.edge_label_stats[edge->second].edge_count);
}

TableFunction GqlCsrPathExpandFunction() {
	auto input_type = LogicalType::STRUCT({{"graph_name", LogicalType::VARCHAR},
	                                       {"vertex_id", LogicalType::UBIGINT},
	                                       {"direction", LogicalType::VARCHAR},
	                                       {"edge_label", LogicalType::VARCHAR},
	                                       {"minimum_repetitions", LogicalType::UBIGINT},
	                                       {"maximum_repetitions", LogicalType::UBIGINT},
	                                       {"unbounded", LogicalType::BOOLEAN}});
	TableFunction function("gql_csr_path_expand", {input_type}, nullptr, CsrPathExpandBind, CsrExpandGlobalInit,
	                       CsrPathExpandLocalInit);
	function.in_out_function = CsrPathExpandFunction;
	return function;
}

static TableFunction GqlElementFetchFunction(const string &name) {
	TableFunction function(Identifier(name), {LogicalType::UBIGINT}, nullptr, ElementFetchBind, ElementFetchGlobalInit,
	                       ElementFetchLocalInit);
	function.in_out_function = ElementFetchFunction;
	function.projection_pushdown = true;
	return function;
}

TableFunction GqlVertexFetchFunction() {
	return GqlElementFetchFunction("gql_vertex_fetch");
}

TableFunction GqlProjectedVertexFetchFunction() {
	auto function = GqlElementFetchFunction("gql_vertex_fetch_projected");
	function.GetSignature() = FunctionSignature(vector<LogicalType> {LogicalType::ANY}, function.GetReturnType());
	return function;
}

TableFunction GqlEdgeFetchFunction() {
	return GqlElementFetchFunction("gql_edge_fetch");
}

TableFunction GqlCsrAllShortestFunction() {
	TableFunction function("gql_csr_all_shortest", {LogicalType::ANY}, nullptr, CsrAllShortestBind, CsrExpandGlobalInit,
	                       CsrAllShortestLocalInit);
	function.in_out_function = CsrAllShortestFunction;
	return function;
}

TableFunction GqlCsrShortestExpandFunction() {
	auto input_type = LogicalType::STRUCT({{"graph_name", LogicalType::VARCHAR},
	                                       {"vertex_id", LogicalType::UBIGINT},
	                                       {"direction", LogicalType::VARCHAR},
	                                       {"edge_label", LogicalType::VARCHAR},
	                                       {"minimum_repetitions", LogicalType::UBIGINT},
	                                       {"maximum_repetitions", LogicalType::UBIGINT},
	                                       {"unbounded", LogicalType::BOOLEAN},
	                                       {"target_id", LogicalType::UBIGINT}});
	TableFunction function("gql_csr_shortest_expand", {input_type}, nullptr, CsrShortestBind, CsrExpandGlobalInit,
	                       CsrShortestLocalInit);
	function.in_out_function = CsrShortestFunction;
	return function;
}

TableFunction GqlVertexLookupFunction() {
	TableFunction function(Identifier("gql_vertex_lookup"), {LogicalType::ANY}, nullptr, VertexLookupBind,
	                       VertexLookupGlobalInit, VertexLookupLocalInit);
	function.in_out_function = VertexLookupFunction;
	function.projection_pushdown = true;
	return function;
}

TableFunction GqlBuildCsrFunction() {
	TableFunction function("gql_build_csr", {LogicalType::VARCHAR}, BuildCsrFunction);
	function.bind = [](ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
	                   vector<Identifier> &names) -> unique_ptr<FunctionData> {
		auto result = make_uniq<CsrBindData>();
		result->graph_name = input.inputs[0].GetValue<string>();
		auto endpoint = input.named_parameters.find("endpoint_statistics");
		if (endpoint != input.named_parameters.end()) {
			if (endpoint->second.IsNull())
				throw BinderException("endpoint_statistics must be a non-NULL BOOLEAN");
			result->endpoint_statistics = endpoint->second.GetValue<bool>();
		}
		auto persist = input.named_parameters.find("persist");
		if (persist != input.named_parameters.end()) {
			if (persist->second.IsNull())
				throw BinderException("persist must be a non-NULL BOOLEAN");
			result->persist = persist->second.GetValue<bool>();
		}
		names = {"graph_name", "graph_version", "vertex_count", "edge_count", "memory_bytes", "build_count"};
		return_types = {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT,
		                LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT};
		return std::move(result);
	};
	function.init_global = SingleRowInit;
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("endpoint_statistics", LogicalType::BOOLEAN);
		options.Add("persist", LogicalType::BOOLEAN);
	});
	return function;
}

TableFunction GqlCsrStatsFunction() {
	TableFunction function("gql_csr_stats", {LogicalType::VARCHAR}, CsrStatsFunction);
	function.bind = CsrStatsBind;
	function.GetSignature().WithTypedKwargs(
	    "options", [](TypedKwargs &options) { options.Add("weight_property", LogicalType::VARCHAR); });
	function.init_global = SingleRowInit;
	return function;
}

TableFunction GqlCsrEdgeStatsFunction() {
	TableFunction function("gql_csr_edge_stats", {LogicalType::VARCHAR}, CsrEdgeStatsFunction, CsrEdgeStatsBind,
	                       CsrEdgeStatsInit);
	return function;
}

static inline bool SortedContainsU32(const uint32_t *data, uint32_t begin, uint32_t end, uint32_t target) {
	const uint32_t count = end - begin;
	if (count == 0) {
		return false;
	}
	const uint32_t *first = data + begin;
	const uint32_t *last = data + end;
	if (count <= 8) {
		for (const uint32_t *ptr = first; ptr < last; ++ptr) {
			if (*ptr == target) {
				return true;
			}
			if (*ptr > target) {
				return false;
			}
		}
		return false;
	}
	return std::binary_search(first, last, target);
}

static inline bool SortedContainsLiveU32(const uint32_t *data, const vector<uint64_t> &eids, uint32_t begin,
                                         uint32_t end, uint32_t target, const GqlCsrDelta *delta) {
	if (!delta || !delta->HasDeletedEdges() || eids.empty()) {
		return SortedContainsU32(data, begin, end, target);
	}
	const uint32_t *first = data + begin;
	const uint32_t *last = data + end;
	const uint32_t *it = std::lower_bound(first, last, target);
	while (it < last && *it == target) {
		const auto pos = static_cast<idx_t>(it - data);
		if (!delta->IsEdgeDeleted(eids[pos])) {
			return true;
		}
		++it;
	}
	return false;
}

static inline bool TypedSliceHasDirectedEdge(const GqlTypedCsrSlice &slice, uint64_t src_id, uint64_t dst_id,
                                             const GqlCsrDelta *delta = nullptr) {
	if (delta && (delta->IsVertexDeleted(src_id) || delta->IsVertexDeleted(dst_id))) {
		return false;
	}
	if (src_id < slice.src_base_id || src_id - slice.src_base_id >= slice.src_count || dst_id < slice.dst_base_id ||
	    dst_id - slice.dst_base_id >= slice.dst_count) {
		return false;
	}
	const auto local_src = static_cast<uint32_t>(src_id - slice.src_base_id);
	const auto local_dst = static_cast<uint32_t>(dst_id - slice.dst_base_id);
	const uint32_t out_s = slice.out_offsets[local_src];
	const uint32_t out_e = slice.out_offsets[local_src + 1];
	const uint32_t out_deg = out_e - out_s;
	if (out_deg == 0) {
		return false;
	}
	if (!slice.in_offsets.empty()) {
		const uint32_t in_s = slice.in_offsets[local_dst];
		const uint32_t in_e = slice.in_offsets[local_dst + 1];
		const uint32_t in_deg = in_e - in_s;
		if (in_deg == 0) {
			return false;
		}
		if (in_deg < out_deg) {
			return SortedContainsLiveU32(slice.in_neighbors.data(), slice.in_edge_ids, in_s, in_e, local_src, delta);
		}
	}
	return SortedContainsLiveU32(slice.out_neighbors.data(), slice.out_edge_ids, out_s, out_e, local_dst, delta);
}

static inline bool DeltaHasDirectedEdge(const GqlCsrDelta &delta, idx_t src_ord, idx_t dst_ord, bool has_label,
                                        uint32_t label_id) {
	auto it = delta.outgoing.find(src_ord);
	if (it == delta.outgoing.end()) {
		return false;
	}
	const bool check_del_e = delta.HasDeletedEdges();
	for (const auto &edge : it->second) {
		if (edge.neighbor == dst_ord && (!has_label || edge.label_id == label_id) &&
		    (!check_del_e || !delta.IsEdgeDeleted(edge.edge_id))) {
			return true;
		}
	}
	return false;
}

static inline bool WideCsrHasDirectedEdge(const GqlCsrSnapshot &snapshot, const GqlCsrDelta *delta, uint64_t src_id,
                                          uint64_t dst_id, bool has_label, uint32_t label_id) {
	if (delta && (delta->IsVertexDeleted(src_id) || delta->IsVertexDeleted(dst_id))) {
		return false;
	}
	idx_t src_ord = 0;
	idx_t dst_ord = 0;
	if (!CsrTryGetOrdinal(snapshot, delta, src_id, src_ord) || !CsrTryGetOrdinal(snapshot, delta, dst_id, dst_ord)) {
		return false;
	}
	const bool check_del_e = delta && delta->HasDeletedEdges();
	const idx_t base_vertices = snapshot.vertex_ids.size();
	if (src_ord < base_vertices && dst_ord < base_vertices) {
		const idx_t out_s = snapshot.outgoing_offsets[src_ord];
		const idx_t out_e = snapshot.outgoing_offsets[src_ord + 1];
		const idx_t out_deg = out_e - out_s;
		if (out_deg > 0) {
			const bool has_in = snapshot.incoming_offsets.size() == base_vertices + 1;
			if (has_in) {
				const idx_t in_s = snapshot.incoming_offsets[dst_ord];
				const idx_t in_e = snapshot.incoming_offsets[dst_ord + 1];
				const idx_t in_deg = in_e - in_s;
				if (in_deg == 0) {
					goto check_delta;
				}
				if (in_deg < out_deg) {
					for (idx_t pos = in_s; pos < in_e; pos++) {
						if (snapshot.incoming_neighbors[pos] == src_ord &&
						    (!has_label || snapshot.incoming_label_ids[pos] == label_id) &&
						    (!check_del_e || !delta->IsEdgeDeleted(snapshot.incoming_edge_ids[pos]))) {
							return true;
						}
					}
					goto check_delta;
				}
			}
			for (idx_t pos = out_s; pos < out_e; pos++) {
				if (snapshot.outgoing_neighbors[pos] == dst_ord &&
				    (!has_label || snapshot.outgoing_label_ids[pos] == label_id) &&
				    (!check_del_e || !delta->IsEdgeDeleted(snapshot.outgoing_edge_ids[pos]))) {
					return true;
				}
			}
		}
	}
check_delta:
	if (delta && delta->edge_count > 0) {
		return DeltaHasDirectedEdge(*delta, src_ord, dst_ord, has_label, label_id);
	}
	return false;
}

struct CsrHasEdgeLocalState : FunctionLocalState {
	string graph_name;
	GqlCsrLease lease;
};

static unique_ptr<FunctionLocalState> CsrHasEdgeInitLocalState(ExpressionState &, const BoundFunctionExpression &,
                                                               FunctionData *) {
	return make_uniq<CsrHasEdgeLocalState>();
}

static void CsrHasEdgeExecute(DataChunk &args, ExpressionState &state, Vector &result) {
	const auto count = args.size();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto output = FlatVector::GetDataMutable<bool>(result);
	FlatVector::ValidityMutable(result).SetAllValid(count);
	if (count == 0) {
		return;
	}

	auto graph_val = args.data[0].GetValue(0);
	auto label_val = args.data[3].GetValue(0);
	auto dir_val = args.data[4].GetValue(0);
	if (graph_val.IsNull() || dir_val.IsNull()) {
		memset(output, 0, count * sizeof(bool));
		return;
	}
	const auto graph_name = graph_val.GetValue<string>();
	const auto edge_label = label_val.IsNull() ? string() : label_val.GetValue<string>();
	const auto direction = StringUtil::Lower(dir_val.GetValue<string>());
	const bool check_out = direction == "out" || direction == "any";
	const bool check_in = direction == "in" || direction == "any";

	auto &local = ExecuteFunctionState::GetFunctionState(state)->Cast<CsrHasEdgeLocalState>();
	if (!local.lease.snapshot || local.graph_name != graph_name) {
		auto &context = state.GetContext();
		local.lease = GqlGetCsrLease(context, graph_name);
		local.graph_name = graph_name;
	}
	const auto &snapshot = *local.lease.snapshot;
	const auto *delta = local.lease.delta.get();

	const bool has_label = !edge_label.empty();
	uint32_t label_id = 0;
	if (has_label) {
		auto it = snapshot.label_ids.find(edge_label);
		if (it == snapshot.label_ids.end()) {
			memset(output, 0, count * sizeof(bool));
			return;
		}
		label_id = it->second;
	}

	UnifiedVectorFormat src_fmt;
	UnifiedVectorFormat dst_fmt;
	args.data[1].ToUnifiedFormat(src_fmt);
	args.data[2].ToUnifiedFormat(dst_fmt);
	const auto src_data = UnifiedVectorFormat::GetData<uint64_t>(src_fmt);
	const auto dst_data = UnifiedVectorFormat::GetData<uint64_t>(dst_fmt);
	const bool all_valid = src_fmt.validity.CannotHaveNull() && dst_fmt.validity.CannotHaveNull();
	const bool has_delta = delta && delta->edge_count > 0;

	if (snapshot.partitioned_managed && !snapshot.typed_csr_slices.empty()) {
		vector<const GqlTypedCsrSlice *> slices;
		if (has_label) {
			auto it = snapshot.typed_csr_by_edge_label.find(label_id);
			if (it != snapshot.typed_csr_by_edge_label.end()) {
				slices.reserve(it->second.size());
				for (auto idx : it->second) {
					slices.push_back(&snapshot.typed_csr_slices[idx]);
				}
			}
		} else {
			slices.reserve(snapshot.typed_csr_slices.size());
			for (const auto &slice : snapshot.typed_csr_slices) {
				slices.push_back(&slice);
			}
		}

		auto check_delta_pair = [&](uint64_t u_id, uint64_t v_id) -> bool {
			idx_t u_ord = 0;
			idx_t v_ord = 0;
			if (!CsrTryGetOrdinal(snapshot, delta, u_id, u_ord) || !CsrTryGetOrdinal(snapshot, delta, v_id, v_ord)) {
				return false;
			}
			return DeltaHasDirectedEdge(*delta, u_ord, v_ord, has_label, label_id);
		};

		const bool has_deletions = delta && (delta->HasDeletedVertices() || delta->HasDeletedEdges());
		if (slices.size() == 1 && !has_delta && !has_deletions) {
			const auto &slice = *slices[0];
			if (all_valid && !src_fmt.sel->IsSet() && !dst_fmt.sel->IsSet()) {
				for (idx_t row = 0; row < count; row++) {
					const uint64_t u = src_data[row];
					const uint64_t v = dst_data[row];
					bool found = false;
					if (check_out) {
						found = TypedSliceHasDirectedEdge(slice, u, v);
					}
					if (!found && check_in) {
						found = TypedSliceHasDirectedEdge(slice, v, u);
					}
					output[row] = found;
				}
				return;
			}
			for (idx_t row = 0; row < count; row++) {
				const auto si = src_fmt.sel->get_index(row);
				const auto di = dst_fmt.sel->get_index(row);
				if (!all_valid && (!src_fmt.validity.RowIsValid(si) || !dst_fmt.validity.RowIsValid(di))) {
					output[row] = false;
					continue;
				}
				const uint64_t u = src_data[si];
				const uint64_t v = dst_data[di];
				bool found = false;
				if (check_out) {
					found = TypedSliceHasDirectedEdge(slice, u, v);
				}
				if (!found && check_in) {
					found = TypedSliceHasDirectedEdge(slice, v, u);
				}
				output[row] = found;
			}
			return;
		}

		for (idx_t row = 0; row < count; row++) {
			const auto si = src_fmt.sel->get_index(row);
			const auto di = dst_fmt.sel->get_index(row);
			if (!all_valid && (!src_fmt.validity.RowIsValid(si) || !dst_fmt.validity.RowIsValid(di))) {
				output[row] = false;
				continue;
			}
			const uint64_t u = src_data[si];
			const uint64_t v = dst_data[di];
			bool found = false;
			for (const auto *slice : slices) {
				if (check_out && TypedSliceHasDirectedEdge(*slice, u, v, delta)) {
					found = true;
					break;
				}
				if (check_in && TypedSliceHasDirectedEdge(*slice, v, u, delta)) {
					found = true;
					break;
				}
			}
			if (!found && has_delta && (!has_deletions || (!delta->IsVertexDeleted(u) && !delta->IsVertexDeleted(v)))) {
				if (check_out && check_delta_pair(u, v)) {
					found = true;
				} else if (check_in && check_delta_pair(v, u)) {
					found = true;
				}
			}
			output[row] = found;
		}
		return;
	}

	for (idx_t row = 0; row < count; row++) {
		const auto si = src_fmt.sel->get_index(row);
		const auto di = dst_fmt.sel->get_index(row);
		if (!all_valid && (!src_fmt.validity.RowIsValid(si) || !dst_fmt.validity.RowIsValid(di))) {
			output[row] = false;
			continue;
		}
		const uint64_t u = src_data[si];
		const uint64_t v = dst_data[di];
		bool found = false;
		if (check_out) {
			found = WideCsrHasDirectedEdge(snapshot, delta, u, v, has_label, label_id);
		}
		if (!found && check_in) {
			found = WideCsrHasDirectedEdge(snapshot, delta, v, u, has_label, label_id);
		}
		output[row] = found;
	}
}

ScalarFunction GqlCsrHasEdgeFunction() {
	ScalarFunction function(
	    "gql_csr_has_edge",
	    {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR},
	    LogicalType::BOOLEAN, CsrHasEdgeExecute, nullptr, nullptr, CsrHasEdgeInitLocalState);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	return function;
}

struct CsrNodeGroupsState : GlobalTableFunctionState {
	struct Row {
		uint32_t edge_partition_idx;
		string edge_label;
		uint32_t node_group_id;
		uint32_t vertex_start;
		uint32_t vertex_count;
		uint32_t out_edge_count;
		uint32_t in_edge_count;
		uint64_t estimated_bytes;
	};
	vector<Row> rows;
	idx_t offset = 0;
};

static unique_ptr<FunctionData> CsrNodeGroupsBind(ClientContext &, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 1 || input.inputs[0].IsNull()) {
		throw BinderException("gql_csr_node_groups requires a graph name");
	}
	auto result = make_uniq<CsrBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	names = {"edge_partition_idx", "edge_label",     "node_group_id", "vertex_start",
	         "vertex_count",       "out_edge_count", "in_edge_count", "estimated_bytes"};
	return_types = {LogicalType::UINTEGER, LogicalType::VARCHAR,  LogicalType::UINTEGER, LogicalType::UINTEGER,
	                LogicalType::UINTEGER, LogicalType::UINTEGER, LogicalType::UINTEGER, LogicalType::UBIGINT};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> CsrNodeGroupsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<CsrBindData>();
	auto lease = GqlGetCsrLease(context, data.graph_name);
	const auto &snapshot = *lease.snapshot;
	auto state = make_uniq<CsrNodeGroupsState>();

	unordered_map<uint32_t, string> label_by_id;
	for (const auto &entry : snapshot.label_ids) {
		label_by_id[entry.second] = entry.first;
	}
	for (const auto &slice : snapshot.typed_csr_slices) {
		auto it = label_by_id.find(slice.edge_label_id);
		const string label = it != label_by_id.end() ? it->second : string();
		const uint64_t eid_bytes = slice.out_edge_ids.empty() ? 0 : sizeof(uint64_t);
		for (const auto &ng : slice.node_groups) {
			const uint64_t bytes =
			    static_cast<uint64_t>(ng.vertex_count + 1) * sizeof(uint32_t) * (slice.in_offsets.empty() ? 1 : 2) +
			    static_cast<uint64_t>(ng.out_edge_count) * (sizeof(uint32_t) + eid_bytes) +
			    static_cast<uint64_t>(ng.in_edge_count) * (sizeof(uint32_t) + eid_bytes);
			state->rows.push_back({slice.edge_partition_idx, label, ng.node_group_id, ng.vertex_start, ng.vertex_count,
			                       ng.out_edge_count, ng.in_edge_count, bytes});
		}
	}
	return std::move(state);
}

static void CsrNodeGroupsExecute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CsrNodeGroupsState>();
	const auto remaining = state.rows.size() - state.offset;
	const auto count = MinValue<idx_t>(remaining, STANDARD_VECTOR_SIZE);
	if (count == 0) {
		output.SetCardinality(0);
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		const auto &r = state.rows[state.offset + i];
		output.data[0].SetValue(i, Value::UINTEGER(r.edge_partition_idx));
		output.data[1].SetValue(i, Value(r.edge_label));
		output.data[2].SetValue(i, Value::UINTEGER(r.node_group_id));
		output.data[3].SetValue(i, Value::UINTEGER(r.vertex_start));
		output.data[4].SetValue(i, Value::UINTEGER(r.vertex_count));
		output.data[5].SetValue(i, Value::UINTEGER(r.out_edge_count));
		output.data[6].SetValue(i, Value::UINTEGER(r.in_edge_count));
		output.data[7].SetValue(i, Value::UBIGINT(r.estimated_bytes));
	}
	state.offset += count;
	output.SetCardinality(count);
}

TableFunction GqlCsrNodeGroupsFunction() {
	return TableFunction("gql_csr_node_groups", {LogicalType::VARCHAR}, CsrNodeGroupsExecute, CsrNodeGroupsBind,
	                     CsrNodeGroupsInit);
}

struct ExportCsrParquetBindData : TableFunctionData {
	string graph_name;
	string output_prefix;
};

struct ExportCsrParquetState : GlobalTableFunctionState {
	struct Row {
		string edge_label;
		uint32_t node_group_count;
		uint64_t edge_count;
		string edges_path;
		string offsets_path;
	};
	vector<Row> rows;
	idx_t offset = 0;
};

static unique_ptr<FunctionData> ExportCsrParquetBind(ClientContext &, TableFunctionBindInput &input,
                                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("gql_export_csr_parquet requires (graph_name, output_prefix)");
	}
	auto result = make_uniq<ExportCsrParquetBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	result->output_prefix = input.inputs[1].GetValue<string>();
	names = {"edge_label", "node_group_count", "edge_count", "edges_path", "offsets_path"};
	return_types = {LogicalType::VARCHAR, LogicalType::UINTEGER, LogicalType::UBIGINT, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> ExportCsrParquetInit(ClientContext &context,
                                                                 TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<ExportCsrParquetBindData>();
	auto lease = GqlGetCsrLease(context, data.graph_name);
	const auto &snapshot = *lease.snapshot;
	auto state = make_uniq<ExportCsrParquetState>();

	unordered_map<uint32_t, string> label_by_id;
	for (const auto &entry : snapshot.label_ids) {
		label_by_id[entry.second] = entry.first;
	}

	Connection connection(*context.db);
	for (idx_t sidx = 0; sidx < snapshot.typed_csr_slices.size(); sidx++) {
		const auto &slice = snapshot.typed_csr_slices[sidx];
		auto it = label_by_id.find(slice.edge_label_id);
		const string label = it != label_by_id.end() ? it->second : ("edge_" + to_string(sidx));
		const string safe_label = StringUtil::Replace(label, "/", "_");
		const string edges_path =
		    data.output_prefix + "_csr_edges_" + safe_label + "_p" + to_string(slice.edge_partition_idx) + ".parquet";
		const string offsets_path =
		    data.output_prefix + "_csr_offsets_" + safe_label + "_p" + to_string(slice.edge_partition_idx) + ".parquet";

		GqlQuery(connection, "CREATE TEMP TABLE __gql_export_edges (node_group_id UINTEGER, src_local_id UINTEGER, "
		                     "dst_local_id UINTEGER, edge_id UBIGINT)");
		GqlQuery(connection, "CREATE TEMP TABLE __gql_export_offsets (node_group_id UINTEGER, src_local_id UINTEGER, "
		                     "out_offset UINTEGER, out_degree UINTEGER)");
		{
			Appender eapp(connection, "temp", "main", "__gql_export_edges");
			Appender oapp(connection, "temp", "main", "__gql_export_offsets");
			const bool has_eids = !slice.out_edge_ids.empty();
			for (uint32_t v = 0; v < slice.src_count; v++) {
				const uint32_t ng = v >> GQL_CSR_NODE_GROUP_SHIFT;
				const uint32_t os = slice.out_offsets[v];
				const uint32_t oe = slice.out_offsets[v + 1];
				oapp.BeginRow();
				oapp.Append<uint32_t>(ng);
				oapp.Append<uint32_t>(v);
				oapp.Append<uint32_t>(os);
				oapp.Append<uint32_t>(oe - os);
				oapp.EndRow();
				for (uint32_t p = os; p < oe; p++) {
					eapp.BeginRow();
					eapp.Append<uint32_t>(ng);
					eapp.Append<uint32_t>(v);
					eapp.Append<uint32_t>(slice.out_neighbors[p]);
					eapp.Append<uint64_t>(has_eids ? slice.out_edge_ids[p] : 0);
					eapp.EndRow();
				}
			}
			eapp.Close();
			oapp.Close();
		}
		GqlQuery(connection,
		         "COPY (SELECT * FROM __gql_export_edges ORDER BY node_group_id, src_local_id, dst_local_id) "
		         "TO " +
		             GqlQuoteLiteral(edges_path) + " (FORMAT PARQUET, COMPRESSION ZSTD)");
		GqlQuery(connection, "COPY (SELECT * FROM __gql_export_offsets ORDER BY node_group_id, src_local_id) "
		                     "TO " +
		                         GqlQuoteLiteral(offsets_path) + " (FORMAT PARQUET, COMPRESSION ZSTD)");
		GqlQuery(connection, "DROP TABLE __gql_export_edges");
		GqlQuery(connection, "DROP TABLE __gql_export_offsets");

		state->rows.push_back({label, static_cast<uint32_t>(slice.node_groups.size()),
		                       static_cast<uint64_t>(slice.out_neighbors.size()), edges_path, offsets_path});
	}
	return std::move(state);
}

static void ExportCsrParquetExecute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ExportCsrParquetState>();
	const auto remaining = state.rows.size() - state.offset;
	const auto count = MinValue<idx_t>(remaining, STANDARD_VECTOR_SIZE);
	if (count == 0) {
		output.SetCardinality(0);
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		const auto &r = state.rows[state.offset + i];
		output.data[0].SetValue(i, Value(r.edge_label));
		output.data[1].SetValue(i, Value::UINTEGER(r.node_group_count));
		output.data[2].SetValue(i, Value::UBIGINT(r.edge_count));
		output.data[3].SetValue(i, Value(r.edges_path));
		output.data[4].SetValue(i, Value(r.offsets_path));
	}
	state.offset += count;
	output.SetCardinality(count);
}

TableFunction GqlExportCsrParquetFunction() {
	return TableFunction("gql_export_csr_parquet", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                     ExportCsrParquetExecute, ExportCsrParquetBind, ExportCsrParquetInit);
}

} // namespace duckdb
