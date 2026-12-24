#pragma once

#include "duckdb/function/table_function.hpp"

#include <functional>

namespace duckdb {

class ClientContext;
class Connection;

string GqlTypedPropertyDuckType(const string &gql_type);

struct GqlSourceTable {
	string catalog_name;
	string schema_name;
	string table_name;
};

// Physical source identity is table-qualified; properties remain authoritative
// in this source. Cached ordinal maps contain keys only, never property rows.
struct GqlReferencedSource {
	uint64_t element_table_id = 0;
	string catalog_name;
	string schema_name;
	string table_name;
	string key_column;
	vector<string> labels;
	unordered_map<string, string> property_columns;
	//! Edges only: endpoint key columns and the vertex tables they reference.
	string source_column;
	string target_column;
	uint64_t source_table_id = 0;
	uint64_t target_table_id = 0;
	//! Each row's ID as MATCH assigns it within a transaction, with its row ID and key.
	string identity_sql;
	//! Keyed IDs only: what this table adds to a key to make a graph-wide ID, and the key's type.
	uint64_t id_base = 0;
	LogicalType key_type;
	//! Keyed IDs only: the table's size, when its catalog knows it.
	optional_idx row_count;
	//! Keyed IDs only: this table in the shape of the graph's relation, plus the unconverted key
	//! columns below. DuckDB passes join filters to a DuckLake scan only through bare columns.
	string scan_sql;
};

static constexpr const char *GQL_RAW_KEY = "__gql_raw_id";
static constexpr const char *GQL_RAW_SOURCE_KEY = "__gql_raw_source_id";
static constexpr const char *GQL_RAW_TARGET_KEY = "__gql_raw_target_id";

struct GqlManagedPartition {
	uint64_t element_table_id = 0;
	string catalog_name;
	string schema_name;
	string table_name;
	string key_column;
	vector<string> static_labels;
	unordered_map<string, string> property_columns;
	unordered_map<string, string> property_indexes;
	//! Edges only: endpoint key columns and vertex partition table IDs.
	string source_column;
	string target_column;
	uint64_t source_table_id = 0;
	uint64_t target_table_id = 0;
};

struct GqlManagedPartitionSpec {
	string qualified_table;
	string key_column;
	vector<string> static_labels;
	//! Edges only.
	string source_column;
	string target_column;
	idx_t source_vertex_index = 0;
	idx_t target_vertex_index = 0;
};

struct GqlElementTableBinding {
	uint64_t graph_id = 0;
	uint64_t element_table_id = 0;
	bool has_dynamic_labels = false;
	string catalog_name;
	string schema_name;
	string table_name;
	string key_column;
	string ownership;
	string label_column;
	bool label_is_list = false;
	vector<string> static_labels;
	unordered_map<string, string> property_columns;
	unordered_map<string, string> property_indexes;
	//! Non-empty for a referenced graph or partitioned managed graph. This SELECT
	//! is a canonical, zero-copy union over the physical element tables.
	string relation_sql;
	//! Cached ordinal join for selective fetch and CSR preparation only. With keyed IDs, the
	//! edge relation as stored, including edges whose endpoints do not exist.
	string referenced_fetch_sql;
	vector<GqlSourceTable> source_tables;
	vector<GqlReferencedSource> referenced_sources;
	//! Non-empty for a partitioned managed graph (one physical table per label-set / edge type).
	vector<GqlManagedPartition> managed_partitions;
	//! Logical (property_name, duck_type) pairs across all partitions, for narrowed UNION ALLs.
	vector<pair<string, string>> logical_property_types;

	bool IsPartitionedManaged() const {
		return !managed_partitions.empty();
	}
	vector<const GqlManagedPartition *> MatchingManagedPartitions(const string &label_spec) const;
};

//! Explicit physical storage capability contract shared across managed (wide/partitioned)
//! and external (DuckDB/DuckLake referenced) graphs.
struct GqlStorageCapabilities {
	bool partitioned = false;
	bool owns_tables = false;
	bool dense_slab_ids = false;
	bool has_art_indexes = false;
	bool has_dynamic_labels = false;
	bool supports_cdf_delta = false;
	bool supports_time_travel = false;
};

struct GqlTableGraphBinding {
	uint64_t graph_id = 0;
	uint64_t graph_version = 0;
	uint64_t source_catalog_id = 0;
	GqlStorageCapabilities capabilities;
	GqlElementTableBinding vertex;
	GqlElementTableBinding edge;
	string edge_source_column;
	string edge_target_column;
	string source_kind;
	string source_catalog;
	string snapshot_policy;
	bool has_pinned_snapshot = false;
	uint64_t pinned_snapshot_id = 0;
	string access_mode;
	bool cached_reference_ids = false;
	//! IDs derive from source keys, so neither a scan nor a join has to number the rows of a table.
	bool keyed_ids = false;
	//! Keyed IDs only: the largest key a vertex or edge table may hold.
	uint64_t vertex_key_limit = 0;
	uint64_t edge_key_limit = 0;
	uint64_t source_snapshot_id = 0;
};

struct GqlPropertyColumnMapping {
	string source_column;
	string property_name;
};

struct GqlReferencedElementMapping {
	string kind;
	string table;
	string schema_type;
	string key;
	string source;
	string target;
	string source_schema_type;
	string target_schema_type;
	vector<GqlPropertyColumnMapping> properties;
};

struct GqlReferencedTableMapping {
	vector<GqlReferencedElementMapping> elements;
	string snapshot_policy = "LIVE";
	string access_mode = "READ_ONLY";
	bool validate = true;
};

//! Returns true when the graph has native table storage. Throws when native
//! metadata is incomplete or inconsistent.
bool GqlTryLoadTableGraph(ClientContext &context, const string &graph_name, GqlTableGraphBinding &result);

//! Reads the graph's version from an unexpired cached binding without running
//! metadata SQL. Returns false when the caller must read it from the catalog.
bool GqlTryGetCachedGraphVersion(ClientContext &context, const string &graph_name, uint64_t &graph_id,
                                 uint64_t &graph_version);

//! Expires cached graph metadata and plans. Call when a write is planned and after it commits.
void GqlInvalidateTableGraphCache(ClientContext &context);
//! A graph's edge type directions, loaded once and kept until the next write expires cached metadata.
case_insensitive_map_t<bool>
GqlCachedEdgeTypeDirections(ClientContext &context, const string &graph_name,
                            const std::function<case_insensitive_map_t<bool>(ClientContext &, const string &)> &load);
//! Advances whenever cached metadata or plans may have been outdated by a write.
uint64_t GqlDatabaseWriteGeneration(ClientContext &context);

// A one-table referenced key is unique in its snapshot, unlike an arbitrary
// property. This proves selectivity only; it does not impose a result limit.
bool GqlReferencedKeyIsUnique(const GqlElementTableBinding &table, const string &property);

//! The referenced tables whose elements have every label of a semicolon-separated list.
vector<idx_t> GqlMatchingReferencedSources(const GqlElementTableBinding &table, const string &label_spec);
//! Keyed IDs only: how many elements have these labels and, with a property, one value of it. Unknown
//! sizes give INVALID_INDEX.
idx_t GqlEstimateReferencedRows(const GqlElementTableBinding &table, const string &label_spec,
                                const string &equal_property = string());

//! Attach graph-owned wide tables to an existing empty graph. The caller owns
//! the transaction and must create the tables before calling this function.
void GqlAttachManagedGraphTables(Connection &connection, const string &graph_name, const string &vertex_table,
                                 const string &vertex_key, const string &vertex_label, const string &edge_table,
                                 const string &edge_key, const string &edge_source, const string &edge_target,
                                 const string &edge_label, bool validate);

//! Attach per-label vertex tables and per-edge-type edge tables to an existing empty graph.
void GqlAttachPartitionedManagedGraphTables(Connection &connection, const string &graph_name,
                                            const vector<GqlManagedPartitionSpec> &vertex_tables,
                                            const vector<GqlManagedPartitionSpec> &edge_tables);

//! Builds a canonical SELECT / UNION ALL SQL over the given managed partitions.
string GqlBuildManagedPartitionUnionSql(const GqlElementTableBinding &table,
                                        const vector<const GqlManagedPartition *> &partitions, bool is_vertex);

//! Attach read-only external tables to an existing typed graph. DuckGQL owns
//! only the mappings and never drops or mutates the referenced source tables.
void GqlAttachReferencedGraphTables(Connection &connection, const string &graph_name,
                                    const GqlReferencedTableMapping &mapping);
string GqlBuildReferencedSchemaFingerprint(Connection &connection, uint64_t graph_id, const string &source_kind);

} // namespace duckdb
