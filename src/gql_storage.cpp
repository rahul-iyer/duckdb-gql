#include "gql_storage.hpp"

#include "gql_catalog.hpp"
#include "gql_sql_utils.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {

static constexpr const char *GQL_STATE_KEY = "gql_client_state";

struct GqlClientState : ClientContextState {
	void QueryBegin(ClientContext &context) override {
		running_query = context.GetCurrentQuery();
	}

	void QueryEnd(ClientContext &context, optional_ptr<ErrorData> error) override {
		running_query.clear();
		if (!error || !error->HasError()) {
			return;
		}
		focus_graph.clear();
		focus_query.clear();
		auto owned_transaction = mutation_owned_transaction;
		mutation_owned_transaction = false;
		mutation_command_id.clear();
		if (owned_transaction && context.transaction.HasActiveTransaction()) {
			context.transaction.Rollback(error);
		}
	}

	string graph_name;
	//! The session's current schema; the home schema is the root.
	string schema_name = "/";
	//! Session parameters set with SESSION SET VALUE, by name as written.
	unordered_map<string, Value> parameters;
	string running_query;
	//! A USE focus holds while the statements lowered from its query run: as one query when
	//! DuckDB runs the expansion together, or as several queries sharing its text otherwise.
	string focus_graph;
	string focus_query;
	//! Set while a USE statement is lowered.
	bool lowering_focus = false;
	string mutation_command_id;
	bool mutation_owned_transaction = false;
};

static shared_ptr<GqlClientState> GetClientState(ClientContext &context) {
	return context.registered_state->GetOrCreate<GqlClientState>(GQL_STATE_KEY);
}

string GqlGetSelectedGraph(ClientContext &context) {
	auto state = GetClientState(context);
	if (state->lowering_focus || (!state->focus_query.empty() && state->focus_query == state->running_query)) {
		return state->focus_graph;
	}
	return state->graph_name;
}

unordered_map<string, Value> GqlGetSessionParameters(ClientContext &context) {
	return GetClientState(context)->parameters;
}

string GqlGetSessionSchema(ClientContext &context) {
	return GetClientState(context)->schema_name;
}

GqlGraphFocus::GqlGraphFocus(ClientContext &context, const string &graph_name) : state(GetClientState(context)) {
	previous_graph = state->focus_graph;
	previous_lowering = state->lowering_focus;
	state->focus_graph = graph_name;
	state->lowering_focus = true;
}

GqlGraphFocus::~GqlGraphFocus() {
	state->focus_graph = std::move(previous_graph);
	state->lowering_focus = previous_lowering;
}

bool GqlGraphExists(ClientContext &context, const string &graph_name) {
	Connection connection(*context.db);
	auto catalog = GqlQuery(connection, "SELECT count(*) FROM duckdb_tables() WHERE database_name = current_database() "
	                                    "AND schema_name = 'gql_internal' AND table_name = 'graphs'");
	if (catalog->GetValue(0, 0).GetValue<int64_t>() == 0) {
		return false;
	}
	return GqlQuery(connection,
	                "SELECT count(*) FROM gql_internal.graphs WHERE graph_name = " + GqlQuoteLiteral(graph_name))
	           ->GetValue(0, 0)
	           .GetValue<int64_t>() != 0;
}

string GqlResolveSchemaPath(const string &base, const string &reference) {
	if (reference.empty() || reference == ".") {
		return base;
	}
	if (reference[0] == '/') {
		return reference;
	}
	vector<string> segments;
	for (auto &part : StringUtil::Split(base, '/')) {
		if (!part.empty()) {
			segments.push_back(std::move(part));
		}
	}
	for (const auto &part : StringUtil::Split(reference, '/')) {
		if (part.empty()) {
			continue;
		}
		if (part == "..") {
			if (segments.empty()) {
				throw InvalidInputException("Schema reference '%s' leads above the root directory", reference);
			}
			segments.pop_back();
		} else {
			segments.push_back(part);
		}
	}
	return "/" + StringUtil::Join(segments, "/");
}

string GqlStatementSchema(ClientContext &context, const string &at_schema, bool has_at_schema) {
	auto session = GqlGetSessionSchema(context);
	return has_at_schema ? GqlResolveSchemaPath(session, at_schema) : session;
}

string GqlCatalogObjectName(const string &schema, const string &name) {
	// Objects in the home schema keep their bare names, as graphs had before schemas.
	return schema == "/" ? name : schema + "/" + name;
}

//! The schema an object's catalog name places it in.
static string CatalogObjectSchema(const string &object_name) {
	if (object_name.empty() || object_name[0] != '/') {
		return "/";
	}
	auto slash = object_name.rfind('/');
	return slash == 0 ? "/" : object_name.substr(0, slash);
}

static constexpr const char *GRAPH_SOURCES_COLUMNS =
    "(graph_id UBIGINT PRIMARY KEY, source_kind VARCHAR NOT NULL, "
    "source_catalog VARCHAR NOT NULL, snapshot_policy VARCHAR NOT NULL, "
    "pinned_snapshot_id UBIGINT, access_mode VARCHAR NOT NULL, registered_snapshot_id UBIGINT, "
    "last_validated_snapshot_id UBIGINT, schema_fingerprint VARCHAR NOT NULL, "
    "CHECK (source_kind IN ('DUCKDB', 'DUCKLAKE')), "
    "CHECK (snapshot_policy IN ('LIVE', 'PINNED')), CHECK (access_mode IN ('READ_ONLY', 'READ_WRITE')), "
    "CHECK ((snapshot_policy = 'LIVE' AND pinned_snapshot_id IS NULL) OR "
    "(snapshot_policy = 'PINNED' AND pinned_snapshot_id IS NOT NULL)))";

//! Recreates graph_sources with the current columns and constraints, keeping its rows.
static void RebuildGraphSources(Connection &connection, const string &pinned_snapshot) {
	const bool own_transaction = !connection.HasActiveTransaction();
	if (own_transaction) {
		connection.BeginTransaction();
	}
	try {
		GqlQuery(connection, "CREATE TABLE gql_internal.graph_sources_rebuilt " + string(GRAPH_SOURCES_COLUMNS));
		GqlQuery(connection,
		         "INSERT INTO gql_internal.graph_sources_rebuilt "
		         "SELECT graph_id, source_kind, source_catalog, snapshot_policy, " +
		             pinned_snapshot +
		             ", access_mode, registered_snapshot_id, last_validated_snapshot_id, schema_fingerprint "
		             "FROM gql_internal.graph_sources");
		GqlQuery(connection, "DROP TABLE gql_internal.graph_sources");
		GqlQuery(connection, "ALTER TABLE gql_internal.graph_sources_rebuilt RENAME TO graph_sources");
		if (own_transaction) {
			connection.Commit();
		}
	} catch (...) {
		if (own_transaction && connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
}

void GqlEnsureStorage(Connection &connection) {
	// A read-only file can't be migrated, and is read with the metadata it has.
	auto &manager = DatabaseManager::Get(*connection.context);
	auto database = manager.GetDatabase(manager.GetDefaultDatabase());
	if (database && database->IsReadOnly()) {
		return;
	}
	GqlQuery(connection, "CREATE SCHEMA IF NOT EXISTS gql_internal");
	GqlQuery(connection, "CREATE SEQUENCE IF NOT EXISTS gql_internal.graph_id_seq START 1");
	GqlQuery(connection, "CREATE SEQUENCE IF NOT EXISTS gql_internal.element_table_id_seq START 1");
	GqlQuery(connection, "CREATE SEQUENCE IF NOT EXISTS gql_internal.label_mapping_id_seq START 1");
	GqlQuery(connection, "CREATE SEQUENCE IF NOT EXISTS gql_internal.property_index_id_seq START 1");
	GqlQuery(connection, "CREATE SEQUENCE IF NOT EXISTS gql_internal.schema_element_id_seq START 1");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graphs ("
	                     "graph_id UBIGINT PRIMARY KEY DEFAULT nextval('gql_internal.graph_id_seq'), "
	                     "graph_name VARCHAR NOT NULL UNIQUE, "
	                     "graph_version UBIGINT NOT NULL DEFAULT 0, "
	                     "created_at TIMESTAMP NOT NULL DEFAULT current_timestamp)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.csr_snapshots ("
	                     "snapshot_id UBIGINT NOT NULL, graph_id UBIGINT NOT NULL, metadata BLOB NOT NULL)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.csr_pages ("
	                     "snapshot_id UBIGINT NOT NULL, array_id UINTEGER NOT NULL, page UINTEGER NOT NULL, "
	                     // Compression covers many rows at once, and each read wants one page.
	                     "data BLOB USING COMPRESSION UNCOMPRESSED NOT NULL)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_dynamic_labels ("
	                     "graph_id UBIGINT NOT NULL, vertex_id UBIGINT NOT NULL, label VARCHAR NOT NULL, "
	                     "op UTINYINT NOT NULL, PRIMARY KEY (graph_id, vertex_id, label))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_fanout_statistics ("
	                     "graph_id UBIGINT NOT NULL, graph_version UBIGINT NOT NULL, edge_label VARCHAR NOT NULL, "
	                     "edge_count UBIGINT NOT NULL, source_count UBIGINT NOT NULL, target_count UBIGINT NOT NULL, "
	                     "max_out_degree UBIGINT NOT NULL, max_in_degree UBIGINT NOT NULL, "
	                     "PRIMARY KEY (graph_id, edge_label))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_storage ("
	                     "graph_id UBIGINT PRIMARY KEY, "
	                     "storage_mode VARCHAR NOT NULL, "
	                     "default_catalog VARCHAR, "
	                     "default_schema VARCHAR, "
	                     "schema_version UBIGINT NOT NULL DEFAULT 0, "
	                     "csr_policy VARCHAR NOT NULL DEFAULT 'DISABLED', "
	                     "CHECK (storage_mode IN ('EMPTY', 'TABLE_BACKED')), "
	                     "CHECK (csr_policy IN ('DISABLED', 'MANUAL', 'AUTO')))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_schemas ("
	                     "graph_id UBIGINT PRIMARY KEY, "
	                     "schema_kind VARCHAR NOT NULL, "
	                     "is_typed BOOLEAN NOT NULL, "
	                     "CHECK (schema_kind IN ('ANY', 'INLINE')))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_schema_elements ("
	                     "schema_element_id UBIGINT PRIMARY KEY DEFAULT "
	                     "nextval('gql_internal.schema_element_id_seq'), "
	                     "graph_id UBIGINT NOT NULL, "
	                     "element_ordinal UBIGINT NOT NULL, "
	                     "element_kind VARCHAR NOT NULL, "
	                     "type_name VARCHAR NOT NULL, "
	                     "local_alias VARCHAR, "
	                     "source_alias VARCHAR, "
	                     "target_alias VARCHAR, "
	                     "direction VARCHAR NOT NULL, "
	                     "UNIQUE(graph_id, element_kind, type_name), "
	                     "UNIQUE(graph_id, element_ordinal), "
	                     "CHECK (element_kind IN ('NODE', 'EDGE')), "
	                     "CHECK (direction IN ('NONE', 'RIGHT', 'LEFT', 'ANY')))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_schema_labels ("
	                     "schema_element_id UBIGINT NOT NULL, "
	                     "label_ordinal UBIGINT NOT NULL, "
	                     "label_name VARCHAR NOT NULL, "
	                     "PRIMARY KEY(schema_element_id, label_name), "
	                     "UNIQUE(schema_element_id, label_ordinal))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_schema_properties ("
	                     "schema_element_id UBIGINT NOT NULL, "
	                     "property_ordinal UBIGINT NOT NULL, "
	                     "property_name VARCHAR NOT NULL, "
	                     "gql_type VARCHAR NOT NULL, "
	                     "nullable BOOLEAN NOT NULL, "
	                     "PRIMARY KEY(schema_element_id, property_name), "
	                     "UNIQUE(schema_element_id, property_ordinal))");
	auto native_storage_schema = GqlQuery(
	    connection, "SELECT count(*) FROM duckdb_constraints() WHERE schema_name = 'gql_internal' AND "
	                "table_name = 'graph_storage' AND constraint_type = 'CHECK' AND constraint_text LIKE '%EMPTY%'");
	if (native_storage_schema->GetValue(0, 0).GetValue<int64_t>() == 0) {
		throw InvalidInputException(
		    "This database uses the removed legacy EAV graph catalog; create a fresh database and reload graphs with "
		    "COPY GRAPH");
	}
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_element_tables ("
	                     "element_table_id UBIGINT PRIMARY KEY DEFAULT nextval('gql_internal.element_table_id_seq'), "
	                     "graph_id UBIGINT NOT NULL, "
	                     "element_kind VARCHAR NOT NULL, "
	                     "catalog_name VARCHAR NOT NULL, "
	                     "schema_name VARCHAR NOT NULL, "
	                     "table_name VARCHAR NOT NULL, "
	                     "key_columns VARCHAR[] NOT NULL, "
	                     "ownership VARCHAR NOT NULL, "
	                     "access_mode VARCHAR NOT NULL, "
	                     "extra_properties_column VARCHAR, "
	                     "UNIQUE(graph_id, catalog_name, schema_name, table_name), "
	                     "CHECK (element_kind IN ('VERTEX', 'EDGE')), "
	                     "CHECK (ownership IN ('MANAGED', 'REFERENCED')), "
	                     "CHECK (access_mode IN ('READ_ONLY', 'READ_WRITE')))");
	auto referenced_ownership =
	    GqlQuery(connection, "SELECT count(*) FROM duckdb_constraints() WHERE schema_name = 'gql_internal' AND "
	                         "table_name = 'graph_element_tables' AND constraint_type = 'CHECK' AND "
	                         "constraint_text LIKE '%REFERENCED%'");
	if (referenced_ownership->GetValue(0, 0).GetValue<int64_t>() == 0) {
		const bool own_transaction = !connection.HasActiveTransaction();
		if (own_transaction) {
			connection.BeginTransaction();
		}
		try {
			GqlQuery(connection, "CREATE TABLE gql_internal.graph_element_tables_v2 ("
			                     "element_table_id UBIGINT PRIMARY KEY DEFAULT "
			                     "nextval('gql_internal.element_table_id_seq'), "
			                     "graph_id UBIGINT NOT NULL, element_kind VARCHAR NOT NULL, "
			                     "catalog_name VARCHAR NOT NULL, schema_name VARCHAR NOT NULL, "
			                     "table_name VARCHAR NOT NULL, key_columns VARCHAR[] NOT NULL, "
			                     "ownership VARCHAR NOT NULL, access_mode VARCHAR NOT NULL, "
			                     "extra_properties_column VARCHAR, "
			                     "UNIQUE(graph_id, catalog_name, schema_name, table_name), "
			                     "CHECK (element_kind IN ('VERTEX', 'EDGE')), "
			                     "CHECK (ownership IN ('MANAGED', 'REFERENCED')), "
			                     "CHECK (access_mode IN ('READ_ONLY', 'READ_WRITE')))");
			GqlQuery(connection, "INSERT INTO gql_internal.graph_element_tables_v2 SELECT * FROM "
			                     "gql_internal.graph_element_tables");
			GqlQuery(connection, "DROP TABLE gql_internal.graph_element_tables");
			GqlQuery(connection, "ALTER TABLE gql_internal.graph_element_tables_v2 RENAME TO graph_element_tables");
			if (own_transaction) {
				connection.Commit();
			}
		} catch (...) {
			if (own_transaction && connection.HasActiveTransaction()) {
				connection.Rollback();
			}
			throw;
		}
	}
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_edge_endpoints ("
	                     "edge_table_id UBIGINT PRIMARY KEY, "
	                     "source_vertex_table_id UBIGINT NOT NULL, "
	                     "target_vertex_table_id UBIGINT NOT NULL, "
	                     "source_columns VARCHAR[] NOT NULL, "
	                     "target_columns VARCHAR[] NOT NULL, "
	                     "source_key_columns VARCHAR[] NOT NULL, "
	                     "target_key_columns VARCHAR[] NOT NULL)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_label_mappings ("
	                     "label_mapping_id UBIGINT PRIMARY KEY DEFAULT nextval('gql_internal.label_mapping_id_seq'), "
	                     "element_table_id UBIGINT NOT NULL, "
	                     "label_name VARCHAR, "
	                     "mapping_kind VARCHAR NOT NULL, "
	                     "column_name VARCHAR, "
	                     "CHECK ((mapping_kind = 'STATIC' AND label_name IS NOT NULL AND column_name IS NULL) OR "
	                     "(mapping_kind IN ('SCALAR_COLUMN', 'LIST_COLUMN') AND label_name IS NULL AND "
	                     "column_name IS NOT NULL)))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_property_mappings ("
	                     "element_table_id UBIGINT NOT NULL, "
	                     "property_name VARCHAR NOT NULL, "
	                     "column_name VARCHAR NOT NULL, "
	                     "gql_type VARCHAR NOT NULL, "
	                     "nullable BOOLEAN NOT NULL, "
	                     "writable BOOLEAN NOT NULL, "
	                     "PRIMARY KEY(element_table_id, property_name))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_property_indexes ("
	                     "property_index_id UBIGINT PRIMARY KEY, "
	                     "element_table_id UBIGINT NOT NULL, "
	                     "property_name VARCHAR NOT NULL, "
	                     "column_name VARCHAR NOT NULL, "
	                     "index_name VARCHAR NOT NULL UNIQUE, "
	                     "created_at TIMESTAMP NOT NULL DEFAULT current_timestamp, "
	                     "UNIQUE(element_table_id, property_name))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_sources " + string(GRAPH_SOURCES_COLUMNS));
	auto pinned_snapshot_column =
	    GqlQuery(connection, "SELECT count(*) FROM duckdb_columns() WHERE database_name = current_database() AND "
	                         "schema_name = 'gql_internal' AND "
	                         "table_name = 'graph_sources' AND column_name = 'pinned_snapshot_id'");
	if (pinned_snapshot_column->GetValue(0, 0).GetValue<int64_t>() == 0) {
		RebuildGraphSources(connection, "NULL");
	}
	// Graph sources once allowed only READ_ONLY, and DuckDB can't drop a CHECK in place.
	auto read_only_check =
	    GqlQuery(connection, "SELECT count(*) FROM duckdb_constraints() WHERE database_name = "
	                         "current_database() AND schema_name = 'gql_internal' AND table_name = "
	                         "'graph_sources' AND constraint_text LIKE '%access_mode = ''READ_ONLY''%'");
	if (read_only_check->GetValue(0, 0).GetValue<int64_t>() > 0) {
		RebuildGraphSources(connection, "pinned_snapshot_id");
	}
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_element_type_mappings ("
	                     "element_table_id UBIGINT NOT NULL, schema_element_id UBIGINT NOT NULL, "
	                     "discriminator_kind VARCHAR NOT NULL, discriminator_value VARCHAR, "
	                     "PRIMARY KEY(element_table_id, schema_element_id), "
	                     "CHECK (discriminator_kind = 'STATIC' AND discriminator_value IS NULL))");
	GqlQuery(connection, "CREATE SEQUENCE IF NOT EXISTS gql_internal.graph_type_id_seq START 1");
	// GQL catalog schemas other than the home schema "/", which always exists.
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.schemas ("
	                     "schema_name VARCHAR PRIMARY KEY, "
	                     "created_at TIMESTAMP NOT NULL DEFAULT current_timestamp)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_types ("
	                     "graph_type_id UBIGINT PRIMARY KEY DEFAULT nextval('gql_internal.graph_type_id_seq'), "
	                     "graph_type_name VARCHAR NOT NULL UNIQUE, "
	                     "created_at TIMESTAMP NOT NULL DEFAULT current_timestamp)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_type_elements ("
	                     "graph_type_id UBIGINT NOT NULL, "
	                     "element_ordinal UBIGINT NOT NULL, "
	                     "element_kind VARCHAR NOT NULL, "
	                     "type_name VARCHAR NOT NULL, "
	                     "local_alias VARCHAR, "
	                     "source_alias VARCHAR, "
	                     "target_alias VARCHAR, "
	                     "direction VARCHAR NOT NULL, "
	                     "PRIMARY KEY(graph_type_id, element_ordinal), "
	                     "UNIQUE(graph_type_id, element_kind, type_name), "
	                     "CHECK (element_kind IN ('NODE', 'EDGE')), "
	                     "CHECK (direction IN ('NONE', 'RIGHT', 'LEFT', 'ANY')))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_type_labels ("
	                     "graph_type_id UBIGINT NOT NULL, "
	                     "element_ordinal UBIGINT NOT NULL, "
	                     "label_ordinal UBIGINT NOT NULL, "
	                     "label_name VARCHAR NOT NULL, "
	                     "is_key BOOLEAN NOT NULL, "
	                     "PRIMARY KEY(graph_type_id, element_ordinal, label_name))");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_type_properties ("
	                     "graph_type_id UBIGINT NOT NULL, "
	                     "element_ordinal UBIGINT NOT NULL, "
	                     "property_ordinal UBIGINT NOT NULL, "
	                     "property_name VARCHAR NOT NULL, "
	                     "gql_type VARCHAR NOT NULL, "
	                     "nullable BOOLEAN NOT NULL, "
	                     "PRIMARY KEY(graph_type_id, element_ordinal, property_name))");
	// A graph created with a named graph type depends on it until the graph is dropped.
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_type_bindings ("
	                     "graph_id UBIGINT PRIMARY KEY, "
	                     "graph_type_id UBIGINT NOT NULL)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS gql_internal.graph_schema_key_labels ("
	                     "schema_element_id UBIGINT NOT NULL, "
	                     "label_name VARCHAR NOT NULL, "
	                     "PRIMARY KEY(schema_element_id, label_name))");
	GqlQuery(connection, "INSERT INTO gql_internal.graph_storage (graph_id, storage_mode, schema_version, csr_policy) "
	                     "SELECT graph_id, 'EMPTY', 0, 'DISABLED' FROM gql_internal.graphs ON CONFLICT DO NOTHING");
	GqlQuery(connection, "INSERT INTO gql_internal.graph_schemas (graph_id, schema_kind, is_typed) "
	                     "SELECT graph_id, 'ANY', false FROM gql_internal.graphs ON CONFLICT DO NOTHING");
}

static bool GraphExists(Connection &connection, const string &graph_name) {
	auto result = GqlQuery(connection, "SELECT count(*) FROM gql_internal.graphs WHERE graph_name = " +
	                                       GqlQuoteLiteral(graph_name));
	return result->GetValue(0, 0).GetValue<int64_t>() != 0;
}

struct CommandBindData : TableFunctionData {
	CommandBindData(string graph_name_p, bool conditional_p)
	    : graph_name(std::move(graph_name_p)), conditional(conditional_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<CommandBindData>(graph_name, conditional);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const CommandBindData *>(&other_p);
		return other && graph_name == other->graph_name && conditional == other->conditional;
	}

	string graph_name;
	bool conditional;
};

struct GraphSchemaProperty {
	string name;
	string gql_type;
	bool nullable;

	bool operator==(const GraphSchemaProperty &other) const {
		return name == other.name && gql_type == other.gql_type && nullable == other.nullable;
	}
};

struct GraphSchemaElement {
	string kind;
	string type_name;
	string local_alias;
	string source_alias;
	string target_alias;
	string direction;
	vector<string> labels;
	//! The labels that identify the element type, a subset of labels; empty without a key label set.
	vector<string> key_labels;
	vector<GraphSchemaProperty> properties;

	bool operator==(const GraphSchemaElement &other) const {
		return kind == other.kind && type_name == other.type_name && local_alias == other.local_alias &&
		       source_alias == other.source_alias && target_alias == other.target_alias &&
		       direction == other.direction && labels == other.labels && key_labels == other.key_labels &&
		       properties == other.properties;
	}
};

string GqlTypedPropertyDuckType(const string &gql_type) {
	auto type = StringUtil::Upper(gql_type);
	static const unordered_map<string, string> TYPE_MAP = {
	    {"BOOL", "BOOLEAN"},
	    {"BOOLEAN", "BOOLEAN"},
	    {"STRING", "VARCHAR"},
	    {"CHAR", "VARCHAR"},
	    {"VARCHAR", "VARCHAR"},
	    {"BYTES", "BLOB"},
	    {"BINARY", "BLOB"},
	    {"VARBINARY", "BLOB"},
	    {"INT8", "TINYINT"},
	    {"INTEGER8", "TINYINT"},
	    {"INT16", "SMALLINT"},
	    {"INTEGER16", "SMALLINT"},
	    {"SMALLINT", "SMALLINT"},
	    {"SMALLINTEGER", "SMALLINT"},
	    {"INT32", "INTEGER"},
	    {"INTEGER32", "INTEGER"},
	    {"INT", "INTEGER"},
	    {"INTEGER", "INTEGER"},
	    {"INT64", "BIGINT"},
	    {"INTEGER64", "BIGINT"},
	    {"BIGINT", "BIGINT"},
	    {"BIGINTEGER", "BIGINT"},
	    {"INT128", "HUGEINT"},
	    {"INTEGER128", "HUGEINT"},
	    {"UINT8", "UTINYINT"},
	    {"UINT16", "USMALLINT"},
	    {"USMALLINT", "USMALLINT"},
	    {"UINT32", "UINTEGER"},
	    {"UINT", "UINTEGER"},
	    {"UINT64", "UBIGINT"},
	    {"UBIGINT", "UBIGINT"},
	    {"UINT128", "UHUGEINT"},
	    {"FLOAT32", "FLOAT"},
	    {"REAL", "FLOAT"},
	    {"FLOAT", "FLOAT"},
	    {"FLOAT64", "DOUBLE"},
	    {"DOUBLE", "DOUBLE"},
	    {"DOUBLEPRECISION", "DOUBLE"},
	    {"DATE", "DATE"},
	    {"TIME", "TIME"},
	    {"LOCALTIME", "TIME"},
	    {"ZONEDTIME", "TIME WITH TIME ZONE"},
	    {"TIMEWITHTIMEZONE", "TIME WITH TIME ZONE"},
	    {"LOCALDATETIME", "TIMESTAMP"},
	    {"TIMESTAMP", "TIMESTAMP"},
	    {"TIMESTAMPWITHOUTTIMEZONE", "TIMESTAMP"},
	    {"ZONEDDATETIME", "TIMESTAMP WITH TIME ZONE"},
	    {"TIMESTAMPWITHTIMEZONE", "TIMESTAMP WITH TIME ZONE"},
	};
	auto entry = TYPE_MAP.find(type);
	if (entry != TYPE_MAP.end()) {
		return entry->second;
	}
	if (type == "DECIMAL" || type == "DEC") {
		return "DECIMAL";
	}
	if (StringUtil::StartsWith(type, "DECIMAL(") || StringUtil::StartsWith(type, "DEC(")) {
		auto open = type.find('(');
		if (type.back() == ')' && open != string::npos) {
			auto parameters = type.substr(open + 1, type.size() - open - 2);
			bool valid = !parameters.empty();
			idx_t commas = 0;
			for (auto character : parameters) {
				if (character == ',') {
					commas++;
				} else if (character < '0' || character > '9') {
					valid = false;
				}
			}
			if (valid && commas <= 1) {
				return "DECIMAL(" + parameters + ")";
			}
		}
	}
	throw BinderException("Typed graph property type '%s' cannot be materialized as a DuckDB column", gql_type);
}

struct TypedPhysicalProperty {
	string name;
	string gql_type;
	string duck_type;
};

static vector<TypedPhysicalProperty> CollectTypedProperties(const vector<GraphSchemaElement> &elements,
                                                            const string &kind) {
	vector<TypedPhysicalProperty> result;
	unordered_map<string, idx_t> indexes;
	for (const auto &element : elements) {
		if (element.kind != kind) {
			continue;
		}
		for (const auto &property : element.properties) {
			auto duck_type = GqlTypedPropertyDuckType(property.gql_type);
			auto inserted = indexes.emplace(property.name, result.size());
			if (inserted.second) {
				result.push_back({property.name, property.gql_type, std::move(duck_type)});
			} else if (result[inserted.first->second].duck_type != duck_type) {
				throw BinderException("Typed graph property '%s' has incompatible types '%s' and '%s'", property.name,
				                      result[inserted.first->second].gql_type, property.gql_type);
			}
		}
	}
	return result;
}

static vector<string> TypedNodeLabels(const GraphSchemaElement &element) {
	if (!element.labels.empty()) {
		return element.labels;
	}
	return {element.type_name};
}

static string TypedNodeCondition(const GraphSchemaElement &element,
                                 const string &label_column = GqlQuoteIdentifier("__gql_label")) {
	auto labels = TypedNodeLabels(element);
	string result = "len(" + label_column + ") = " + to_string(labels.size());
	for (const auto &label : labels) {
		result += " AND list_contains(" + label_column + ", " + GqlQuoteLiteral(label) + ")";
	}
	return "(" + result + ")";
}

static string TypedEdgeLabel(const GraphSchemaElement &element) {
	return element.labels.empty() ? element.type_name : element.labels[0];
}

static string TypedElementCondition(const GraphSchemaElement &element) {
	if (element.kind == "NODE") {
		return TypedNodeCondition(element);
	}
	return GqlQuoteIdentifier("__gql_type") + " = " + GqlQuoteLiteral(TypedEdgeLabel(element));
}

//! A graph over existing tables keeps each edge type in its own table, so its edge types may share a
//! label. Managed storage tells edge types apart by their label alone.
static void ValidateTypedMaterialization(const vector<GraphSchemaElement> &elements, bool referenced = false) {
	unordered_set<string> node_discriminators;
	unordered_set<string> edge_discriminators;
	for (const auto &element : elements) {
		for (const auto &property : element.properties) {
			if (StringUtil::StartsWith(property.name, "__gql_")) {
				throw BinderException("Typed graph property '%s' conflicts with a reserved storage column",
				                      property.name);
			}
			GqlTypedPropertyDuckType(property.gql_type);
		}
		if (element.kind == "NODE") {
			auto labels = TypedNodeLabels(element);
			std::sort(labels.begin(), labels.end());
			auto discriminator = StringUtil::Join(labels, "\x1f");
			if (!node_discriminators.insert(discriminator).second) {
				throw BinderException("Typed graph node types must have distinct label sets");
			}
		} else {
			if (element.labels.size() > 1) {
				throw BinderException(
				    "Typed graph edge '%s' has multiple labels, but native edge storage supports one type",
				    element.type_name);
			}
			if (!edge_discriminators.insert(TypedEdgeLabel(element)).second && !referenced) {
				throw BinderException("Typed graph edge types must have distinct labels");
			}
		}
	}
	CollectTypedProperties(elements, "NODE");
	CollectTypedProperties(elements, "EDGE");
}

static string TypedPropertyConstraints(const vector<GraphSchemaElement> &elements, const string &kind,
                                       const vector<TypedPhysicalProperty> &properties) {
	string result;
	for (const auto &element : elements) {
		if (element.kind != kind) {
			continue;
		}
		auto condition = TypedElementCondition(element);
		unordered_map<string, bool> declared;
		for (const auto &property : element.properties) {
			declared.emplace(property.name, property.nullable);
			if (!property.nullable) {
				result += ", CHECK (NOT " + condition + " OR " + GqlQuoteIdentifier(property.name) + " IS NOT NULL)";
			}
		}
		for (const auto &property : properties) {
			if (declared.find(property.name) == declared.end()) {
				result += ", CHECK (NOT " + condition + " OR " + GqlQuoteIdentifier(property.name) + " IS NULL)";
			}
		}
	}
	return result;
}

static string TypedDiscriminatorConstraint(const vector<GraphSchemaElement> &elements, const string &kind) {
	string expression;
	for (const auto &element : elements) {
		if (element.kind != kind) {
			continue;
		}
		if (!expression.empty()) {
			expression += " OR ";
		}
		expression += TypedElementCondition(element);
	}
	return ", CHECK (" + (expression.empty() ? "false" : expression) + ")";
}

static string TypedPropertyColumns(const vector<TypedPhysicalProperty> &properties) {
	string result;
	for (const auto &property : properties) {
		result += ", " + GqlQuoteIdentifier(property.name) + " " + property.duck_type;
	}
	return result;
}

static void MaterializeTypedGraph(Connection &connection, uint64_t graph_id, const string &graph_name,
                                  const vector<GraphSchemaElement> &elements, bool partitioned = false) {
	GqlQuery(connection, "CREATE SCHEMA IF NOT EXISTS gql_data");
	auto current_catalog = GqlQuery(connection, "SELECT current_database()")->GetValue(0, 0).GetValue<string>();
	if (partitioned) {
		vector<GqlManagedPartitionSpec> vertex_specs;
		vector<GqlManagedPartitionSpec> edge_specs;
		unordered_map<string, idx_t> node_alias_index;
		idx_t v_idx = 0;
		for (const auto &element : elements) {
			if (element.kind != "NODE") {
				continue;
			}
			auto table_name = "graph_" + to_string(graph_id) + "_v_" + to_string(v_idx);
			auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(table_name);
			string cols = GqlQuoteIdentifier("__gql_id") + " UBIGINT PRIMARY KEY";
			for (const auto &prop : element.properties) {
				cols += ", " + GqlQuoteIdentifier(prop.name) + " " + GqlTypedPropertyDuckType(prop.gql_type) +
				        (prop.nullable ? "" : " NOT NULL");
			}
			GqlQuery(connection, "CREATE TABLE " + qualified + " (" + cols + ")");
			if (!element.local_alias.empty()) {
				node_alias_index[StringUtil::Lower(element.local_alias)] = v_idx;
			}
			if (!element.type_name.empty()) {
				node_alias_index[StringUtil::Lower(element.type_name)] = v_idx;
			}
			vector<string> lower_labels;
			lower_labels.reserve(element.labels.size());
			for (const auto &lbl : element.labels) {
				lower_labels.push_back(StringUtil::Lower(lbl));
			}
			vertex_specs.push_back({qualified, "__gql_id", std::move(lower_labels), "", "", 0, 0});
			v_idx++;
		}
		if (vertex_specs.empty()) {
			auto table_name = "graph_" + to_string(graph_id) + "_v_0";
			auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(table_name);
			GqlQuery(connection, "CREATE TABLE " + qualified + " (\"__gql_id\" UBIGINT PRIMARY KEY, CHECK (false))");
			vertex_specs.push_back({qualified, "__gql_id", {}, "", "", 0, 0});
		}
		idx_t e_idx = 0;
		for (const auto &element : elements) {
			if (element.kind != "EDGE") {
				continue;
			}
			auto table_name = "graph_" + to_string(graph_id) + "_e_" + to_string(e_idx);
			auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(table_name);
			string cols = GqlQuoteIdentifier("__gql_edge_id") + " UBIGINT PRIMARY KEY, " +
			              GqlQuoteIdentifier("__gql_source_id") + " UBIGINT NOT NULL, " +
			              GqlQuoteIdentifier("__gql_target_id") + " UBIGINT NOT NULL";
			for (const auto &prop : element.properties) {
				cols += ", " + GqlQuoteIdentifier(prop.name) + " " + GqlTypedPropertyDuckType(prop.gql_type) +
				        (prop.nullable ? "" : " NOT NULL");
			}
			GqlQuery(connection, "CREATE TABLE " + qualified + " (" + cols + ")");
			idx_t src_idx = 0;
			idx_t dst_idx = 0;
			auto src_it = node_alias_index.find(StringUtil::Lower(element.source_alias));
			if (src_it != node_alias_index.end()) {
				src_idx = src_it->second;
			}
			auto dst_it = node_alias_index.find(StringUtil::Lower(element.target_alias));
			if (dst_it != node_alias_index.end()) {
				dst_idx = dst_it->second;
			}
			vector<string> lower_labels;
			lower_labels.reserve(element.labels.size());
			for (const auto &lbl : element.labels) {
				lower_labels.push_back(StringUtil::Lower(lbl));
			}
			edge_specs.push_back({qualified, "__gql_edge_id", std::move(lower_labels), "__gql_source_id",
			                      "__gql_target_id", src_idx, dst_idx});
			e_idx++;
		}
		if (edge_specs.empty()) {
			auto table_name = "graph_" + to_string(graph_id) + "_e_0";
			auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(table_name);
			GqlQuery(connection, "CREATE TABLE " + qualified +
			                         " (\"__gql_edge_id\" UBIGINT PRIMARY KEY, \"__gql_source_id\" UBIGINT NOT NULL, "
			                         "\"__gql_target_id\" UBIGINT NOT NULL, CHECK (false))");
			edge_specs.push_back({qualified, "__gql_edge_id", {}, "__gql_source_id", "__gql_target_id", 0, 0});
		}
		uint64_t next_v_slab = 1;
		vector<pair<string, pair<uint64_t, uint64_t>>> v_seqs;
		for (idx_t i = 0; i < vertex_specs.size(); i++) {
			const auto slab_start = next_v_slab;
			const auto slab_size = GqlPartitionSlabSize(0);
			const auto slab_end = slab_start + slab_size - 1;
			auto tname = "graph_" + to_string(graph_id) + "_v_" + to_string(i);
			v_seqs.push_back({tname, {slab_start, slab_end}});
			next_v_slab = slab_end + 1;
		}
		uint64_t next_e_slab = 1;
		vector<pair<string, pair<uint64_t, uint64_t>>> e_seqs;
		for (idx_t i = 0; i < edge_specs.size(); i++) {
			const auto slab_start = next_e_slab;
			const auto slab_size = GqlPartitionSlabSize(0);
			const auto slab_end = slab_start + slab_size - 1;
			auto tname = "graph_" + to_string(graph_id) + "_e_" + to_string(i);
			e_seqs.push_back({tname, {slab_start, slab_end}});
			next_e_slab = slab_end + 1;
		}
		for (const auto &entry : v_seqs) {
			GqlCreatePartitionSequence(connection, entry.first, entry.second.first, entry.second.second);
		}
		for (const auto &entry : e_seqs) {
			GqlCreatePartitionSequence(connection, entry.first, entry.second.first, entry.second.second);
		}
		GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
		                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_vertex_id_seq") + " START " +
		                         to_string(next_v_slab));
		GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
		                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_edge_id_seq") + " START " +
		                         to_string(next_e_slab));
		GqlAttachPartitionedManagedGraphTables(connection, graph_name, vertex_specs, edge_specs);
		return;
	}
	auto vertex_properties = CollectTypedProperties(elements, "NODE");
	auto edge_properties = CollectTypedProperties(elements, "EDGE");
	auto vertex_table = "graph_" + to_string(graph_id) + "_vertices";
	auto edge_table = "graph_" + to_string(graph_id) + "_edges";
	auto qualified_vertex = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(vertex_table);
	auto qualified_edge = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(edge_table);

	GqlQuery(connection, "CREATE TABLE " + qualified_vertex + " (" + GqlQuoteIdentifier("__gql_id") +
	                         " UBIGINT PRIMARY KEY, " + GqlQuoteIdentifier("__gql_label") + " VARCHAR[] NOT NULL" +
	                         TypedPropertyColumns(vertex_properties) + TypedDiscriminatorConstraint(elements, "NODE") +
	                         TypedPropertyConstraints(elements, "NODE", vertex_properties) + ")");
	GqlQuery(connection, "CREATE TABLE " + qualified_edge + " (" + GqlQuoteIdentifier("__gql_edge_id") +
	                         " UBIGINT PRIMARY KEY, " + GqlQuoteIdentifier("__gql_source_id") + " UBIGINT NOT NULL, " +
	                         GqlQuoteIdentifier("__gql_target_id") + " UBIGINT NOT NULL, " +
	                         GqlQuoteIdentifier("__gql_type") + " VARCHAR NOT NULL" +
	                         TypedPropertyColumns(edge_properties) + TypedDiscriminatorConstraint(elements, "EDGE") +
	                         TypedPropertyConstraints(elements, "EDGE", edge_properties) + ")");
	GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
	                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_vertex_id_seq") + " START 1");
	GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
	                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_edge_id_seq") + " START 1");
	GqlAttachManagedGraphTables(connection, graph_name, qualified_vertex, "__gql_id", "__gql_label", qualified_edge,
	                            "__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type", false);
}

struct CreateGraphBindData : TableFunctionData {
	CreateGraphBindData(string graph_name_p, bool conditional_p, string schema_kind_p, bool typed_p,
	                    vector<GraphSchemaElement> elements_p, bool referenced_p,
	                    GqlReferencedTableMapping referenced_mapping_p)
	    : graph_name(std::move(graph_name_p)), conditional(conditional_p), schema_kind(std::move(schema_kind_p)),
	      typed(typed_p), elements(std::move(elements_p)), referenced(referenced_p),
	      referenced_mapping(std::move(referenced_mapping_p)) {
	}

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<CreateGraphBindData>(graph_name, conditional, schema_kind, typed, elements, referenced,
		                                             referenced_mapping);
		result->or_replace = or_replace;
		result->schema_source = schema_source;
		result->schema_source_name = schema_source_name;
		result->copy_source = copy_source;
		return std::move(result);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const CreateGraphBindData *>(&other_p);
		return other && graph_name == other->graph_name && conditional == other->conditional &&
		       schema_kind == other->schema_kind && typed == other->typed && elements == other->elements &&
		       referenced == other->referenced && or_replace == other->or_replace &&
		       schema_source == other->schema_source && schema_source_name == other->schema_source_name &&
		       copy_source == other->copy_source;
	}

	string graph_name;
	bool conditional;
	string schema_kind;
	bool typed;
	vector<GraphSchemaElement> elements;
	bool referenced;
	GqlReferencedTableMapping referenced_mapping;
	bool or_replace = false;
	//! DECLARED, GRAPH_TYPE or LIKE_GRAPH; the latter two copy schema_source_name's element types.
	string schema_source = "DECLARED";
	string schema_source_name;
	//! The graph whose nodes and edges are copied into the new graph; empty for none.
	string copy_source;
};

struct CreateGraphTypeBindData : TableFunctionData {
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<CreateGraphTypeBindData>(*this);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const CreateGraphTypeBindData *>(&other_p);
		return other && graph_type_name == other->graph_type_name && conditional == other->conditional &&
		       or_replace == other->or_replace && source == other->source && source_name == other->source_name &&
		       elements == other->elements;
	}

	string graph_type_name;
	bool conditional = false;
	bool or_replace = false;
	//! DECLARED, COPY_OF_GRAPH_TYPE or LIKE_GRAPH.
	string source;
	string source_name;
	vector<GraphSchemaElement> elements;
};

struct PropertyIndexBindData : TableFunctionData {
	PropertyIndexBindData(string graph_name_p, string property_name_p)
	    : graph_name(std::move(graph_name_p)), property_name(std::move(property_name_p)) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PropertyIndexBindData>(graph_name, property_name);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const PropertyIndexBindData *>(&other_p);
		return other && graph_name == other->graph_name && property_name == other->property_name;
	}

	string graph_name;
	string property_name;
};

struct SingleRowState : GlobalTableFunctionState {
	bool done = false;
};

struct MutationControlBindData : TableFunctionData {
	MutationControlBindData(string command_id_p, bool begin_p) : command_id(std::move(command_id_p)), begin(begin_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<MutationControlBindData>(command_id, begin);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const MutationControlBindData *>(&other_p);
		return other && command_id == other->command_id && begin == other->begin;
	}

	string command_id;
	bool begin;
};

static unique_ptr<GlobalTableFunctionState> SingleRowInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SingleRowState>();
}

static unique_ptr<FunctionData> CommandBind(ClientContext &, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.empty() || input.inputs[0].IsNull()) {
		throw BinderException("A graph name is required");
	}
	names = {"success", "graph_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	return make_uniq<CommandBindData>(input.inputs[0].GetValue<string>(), input.inputs.size() > 1 &&
	                                                                          !input.inputs[1].IsNull() &&
	                                                                          input.inputs[1].GetValue<bool>());
}

static vector<string> ReadCreateGraphStrings(const Value &value) {
	vector<string> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		if (entry.IsNull()) {
			throw BinderException("Typed graph schema values cannot be NULL");
		}
		result.push_back(entry.GetValue<string>());
	}
	return result;
}

static vector<uint64_t> ReadCreateGraphIndices(const Value &value) {
	vector<uint64_t> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		if (entry.IsNull()) {
			throw BinderException("Typed graph schema element indices cannot be NULL");
		}
		result.push_back(entry.GetValue<uint64_t>());
	}
	return result;
}

static vector<bool> ReadCreateGraphBooleans(const Value &value) {
	vector<bool> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		if (entry.IsNull()) {
			throw BinderException("Typed graph schema flags cannot be NULL");
		}
		result.push_back(entry.GetValue<bool>());
	}
	return result;
}

//! Checks that element types are well formed: distinct type names and node aliases,
//! and edges whose endpoints name declared node types.
static void ValidateSchemaElements(const vector<GraphSchemaElement> &elements) {
	std::unordered_set<string> element_names;
	std::unordered_set<string> node_aliases;
	for (const auto &element : elements) {
		if ((element.kind != "NODE" && element.kind != "EDGE") || element.type_name.empty() ||
		    (element.direction != "NONE" && element.direction != "RIGHT" && element.direction != "LEFT" &&
		     element.direction != "ANY") ||
		    !element_names.insert(element.kind + ":" + element.type_name).second) {
			throw BinderException("Invalid or duplicate typed graph element type '%s'", element.type_name);
		}
		if (element.kind == "NODE") {
			if (element.direction != "NONE" || element.local_alias.empty() || !element.source_alias.empty() ||
			    !element.target_alias.empty() || !node_aliases.insert(element.local_alias).second) {
				throw BinderException("Invalid or duplicate typed graph node alias '%s'", element.local_alias);
			}
		} else if (element.direction == "NONE" || element.source_alias.empty() || element.target_alias.empty()) {
			throw BinderException("Typed graph edge '%s' requires source and target node aliases", element.type_name);
		}
		std::unordered_set<string> labels(element.labels.begin(), element.labels.end());
		for (const auto &key : element.key_labels) {
			if (labels.find(key) == labels.end()) {
				throw BinderException("Typed graph element '%s' key label '%s' is not one of its labels",
				                      element.type_name, key);
			}
		}
	}
	for (const auto &element : elements) {
		if (element.kind == "EDGE" && (node_aliases.find(element.source_alias) == node_aliases.end() ||
		                               node_aliases.find(element.target_alias) == node_aliases.end())) {
			throw BinderException("Typed graph edge '%s' references an unknown node alias", element.type_name);
		}
	}
}

//! Reads the element type payload the planner encodes as parallel lists: twelve lists
//! starting at offset, then key label element indices and names starting at key_offset.
static vector<GraphSchemaElement> ReadSchemaElements(const vector<Value> &inputs, idx_t offset, idx_t key_offset) {
	auto element_kinds = ReadCreateGraphStrings(inputs[offset]);
	auto type_names = ReadCreateGraphStrings(inputs[offset + 1]);
	auto local_aliases = ReadCreateGraphStrings(inputs[offset + 2]);
	auto source_aliases = ReadCreateGraphStrings(inputs[offset + 3]);
	auto target_aliases = ReadCreateGraphStrings(inputs[offset + 4]);
	auto directions = ReadCreateGraphStrings(inputs[offset + 5]);
	auto element_count = element_kinds.size();
	if (type_names.size() != element_count || local_aliases.size() != element_count ||
	    source_aliases.size() != element_count || target_aliases.size() != element_count ||
	    directions.size() != element_count) {
		throw BinderException("Invalid typed graph element schema");
	}
	vector<GraphSchemaElement> elements(element_count);
	for (idx_t index = 0; index < element_count; index++) {
		auto &element = elements[index];
		element.kind = element_kinds[index];
		element.type_name = type_names[index];
		element.local_alias = local_aliases[index];
		element.source_alias = source_aliases[index];
		element.target_alias = target_aliases[index];
		element.direction = directions[index];
	}

	auto label_indices = ReadCreateGraphIndices(inputs[offset + 6]);
	auto label_names = ReadCreateGraphStrings(inputs[offset + 7]);
	if (label_indices.size() != label_names.size()) {
		throw BinderException("Invalid typed graph label schema");
	}
	vector<std::unordered_set<string>> labels_seen(element_count);
	for (idx_t index = 0; index < label_indices.size(); index++) {
		if (label_indices[index] >= element_count || label_names[index].empty() ||
		    !labels_seen[label_indices[index]].insert(label_names[index]).second) {
			throw BinderException("Invalid or duplicate typed graph label '%s'", label_names[index]);
		}
		elements[label_indices[index]].labels.push_back(label_names[index]);
	}

	auto property_indices = ReadCreateGraphIndices(inputs[offset + 8]);
	auto property_names = ReadCreateGraphStrings(inputs[offset + 9]);
	auto property_types = ReadCreateGraphStrings(inputs[offset + 10]);
	auto property_nullables = ReadCreateGraphBooleans(inputs[offset + 11]);
	if (property_names.size() != property_indices.size() || property_types.size() != property_indices.size() ||
	    property_nullables.size() != property_indices.size()) {
		throw BinderException("Invalid typed graph property schema");
	}
	vector<std::unordered_set<string>> properties_seen(element_count);
	for (idx_t index = 0; index < property_indices.size(); index++) {
		if (property_indices[index] >= element_count || property_names[index].empty() ||
		    property_types[index].empty() ||
		    !properties_seen[property_indices[index]].insert(property_names[index]).second) {
			throw BinderException("Invalid or duplicate typed graph property '%s'", property_names[index]);
		}
		elements[property_indices[index]].properties.push_back(
		    {property_names[index], property_types[index], property_nullables[index]});
	}

	auto key_indices = ReadCreateGraphIndices(inputs[key_offset]);
	auto key_names = ReadCreateGraphStrings(inputs[key_offset + 1]);
	if (key_indices.size() != key_names.size()) {
		throw BinderException("Invalid typed graph key label schema");
	}
	for (idx_t index = 0; index < key_indices.size(); index++) {
		if (key_indices[index] >= element_count) {
			throw BinderException("Invalid typed graph key label element index");
		}
		elements[key_indices[index]].key_labels.push_back(key_names[index]);
	}
	return elements;
}

static unique_ptr<FunctionData> CreateGraphBind(ClientContext &, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 37 || input.inputs[0].IsNull() || input.inputs[1].IsNull() || input.inputs[2].IsNull() ||
	    input.inputs[3].IsNull() || input.inputs[31].IsNull() || input.inputs[32].IsNull() ||
	    input.inputs[33].IsNull() || input.inputs[34].IsNull()) {
		throw BinderException("Invalid CREATE GRAPH schema payload");
	}
	auto graph_name = input.inputs[0].GetValue<string>();
	auto conditional = input.inputs[1].GetValue<bool>();
	auto schema_kind = input.inputs[2].GetValue<string>();
	auto typed = input.inputs[3].GetValue<bool>();
	auto schema_source = input.inputs[32].GetValue<string>();
	if (graph_name.empty()) {
		throw BinderException("A graph name is required");
	}
	if (schema_source != "DECLARED" && schema_source != "GRAPH_TYPE" && schema_source != "LIKE_GRAPH") {
		throw BinderException("Invalid CREATE GRAPH schema source");
	}
	auto elements = ReadSchemaElements(input.inputs, 4, 35);
	const bool declared = schema_source == "DECLARED";
	if ((schema_kind != "ANY" && schema_kind != "INLINE") || (schema_kind == "ANY" && typed) ||
	    (schema_kind == "INLINE" && !typed)) {
		throw BinderException("Invalid CREATE GRAPH schema kind");
	}
	if ((schema_kind == "ANY" && !elements.empty()) || (declared && schema_kind == "INLINE" && elements.empty()) ||
	    (!declared && !elements.empty())) {
		throw BinderException("Invalid typed graph element schema");
	}
	ValidateSchemaElements(elements);
	auto referenced = input.inputs[16].GetValue<bool>();
	if (typed && declared) {
		ValidateTypedMaterialization(elements, referenced);
	}

	GqlReferencedTableMapping referenced_mapping;
	if (referenced) {
		if (!typed) {
			throw BinderException("Referenced graphs require an inline typed schema");
		}
		auto mapping_kinds = ReadCreateGraphStrings(input.inputs[17]);
		auto mapping_tables = ReadCreateGraphStrings(input.inputs[18]);
		auto mapping_schema_types = ReadCreateGraphStrings(input.inputs[19]);
		auto mapping_keys = ReadCreateGraphStrings(input.inputs[20]);
		auto mapping_sources = ReadCreateGraphStrings(input.inputs[21]);
		auto mapping_targets = ReadCreateGraphStrings(input.inputs[22]);
		auto mapping_source_schema_types = ReadCreateGraphStrings(input.inputs[23]);
		auto mapping_target_schema_types = ReadCreateGraphStrings(input.inputs[24]);
		auto mapping_property_indices = ReadCreateGraphIndices(input.inputs[25]);
		auto mapping_property_columns = ReadCreateGraphStrings(input.inputs[26]);
		auto mapping_property_names = ReadCreateGraphStrings(input.inputs[27]);
		referenced_mapping.snapshot_policy = input.inputs[28].GetValue<string>();
		referenced_mapping.access_mode = input.inputs[29].GetValue<string>();
		referenced_mapping.validate = input.inputs[30].GetValue<bool>();
		auto mapping_count = mapping_kinds.size();
		if (mapping_count == 0 || mapping_tables.size() != mapping_count ||
		    mapping_schema_types.size() != mapping_count || mapping_keys.size() != mapping_count ||
		    mapping_sources.size() != mapping_count || mapping_targets.size() != mapping_count ||
		    mapping_source_schema_types.size() != mapping_count ||
		    mapping_target_schema_types.size() != mapping_count ||
		    mapping_property_indices.size() != mapping_property_columns.size() ||
		    mapping_property_indices.size() != mapping_property_names.size()) {
			throw BinderException("Invalid referenced graph mapping payload");
		}
		for (idx_t index = 0; index < mapping_count; index++) {
			if ((mapping_kinds[index] != "VERTEX" && mapping_kinds[index] != "EDGE") || mapping_tables[index].empty() ||
			    mapping_schema_types[index].empty() ||
			    (mapping_kinds[index] == "VERTEX" && mapping_keys[index].empty())) {
				throw BinderException("Invalid referenced graph element mapping payload");
			}
			referenced_mapping.elements.push_back({mapping_kinds[index],
			                                       mapping_tables[index],
			                                       mapping_schema_types[index],
			                                       mapping_keys[index],
			                                       mapping_sources[index],
			                                       mapping_targets[index],
			                                       mapping_source_schema_types[index],
			                                       mapping_target_schema_types[index],
			                                       {}});
		}
		for (idx_t index = 0; index < mapping_property_indices.size(); index++) {
			if (mapping_property_indices[index] >= mapping_count) {
				throw BinderException("Invalid referenced graph property mapping index");
			}
			referenced_mapping.elements[mapping_property_indices[index]].properties.push_back(
			    {mapping_property_columns[index], mapping_property_names[index]});
		}
	}

	names = {"success", "graph_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	auto result = make_uniq<CreateGraphBindData>(std::move(graph_name), conditional, std::move(schema_kind), typed,
	                                             std::move(elements), referenced, std::move(referenced_mapping));
	result->or_replace = input.inputs[31].GetValue<bool>();
	result->schema_source = std::move(schema_source);
	result->schema_source_name = input.inputs[33].GetValue<string>();
	result->copy_source = input.inputs[34].GetValue<string>();
	if (!result->copy_source.empty() && result->referenced) {
		throw BinderException("AS COPY OF cannot be combined with FROM TABLES");
	}
	return std::move(result);
}

static unique_ptr<FunctionData> CreateGraphTypeBind(ClientContext &, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 19) {
		throw BinderException("Invalid CREATE GRAPH TYPE payload");
	}
	for (idx_t index = 0; index < 5; index++) {
		if (input.inputs[index].IsNull()) {
			throw BinderException("Invalid CREATE GRAPH TYPE payload");
		}
	}
	auto result = make_uniq<CreateGraphTypeBindData>();
	result->graph_type_name = input.inputs[0].GetValue<string>();
	result->conditional = input.inputs[1].GetValue<bool>();
	result->or_replace = input.inputs[2].GetValue<bool>();
	result->source = input.inputs[3].GetValue<string>();
	result->source_name = input.inputs[4].GetValue<string>();
	result->elements = ReadSchemaElements(input.inputs, 5, 17);
	if (result->graph_type_name.empty()) {
		throw BinderException("A graph type name is required");
	}
	if (result->source == "DECLARED") {
		if (result->elements.empty()) {
			throw BinderException("A graph type requires at least one element type");
		}
		ValidateSchemaElements(result->elements);
		ValidateTypedMaterialization(result->elements);
	} else if ((result->source != "COPY_OF_GRAPH_TYPE" && result->source != "LIKE_GRAPH") ||
	           !result->elements.empty() || result->source_name.empty()) {
		throw BinderException("Invalid CREATE GRAPH TYPE source");
	}
	names = {"success", "graph_type_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	return std::move(result);
}

static unique_ptr<FunctionData> SetGraphBind(ClientContext &, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.empty() || input.inputs[0].IsNull()) {
		throw BinderException("A graph name is required");
	}
	names = {"success", "graph_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	return make_uniq<CommandBindData>(input.inputs[0].GetValue<string>(), false);
}

static unique_ptr<FunctionData> ResetGraphBind(ClientContext &, TableFunctionBindInput &,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"success", "graph_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	return nullptr;
}

static unique_ptr<FunctionData> PropertyIndexBind(ClientContext &, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("A graph name and vertex property name are required");
	}
	auto graph_name = input.inputs[0].GetValue<string>();
	auto property_name = input.inputs[1].GetValue<string>();
	if (graph_name.empty() || property_name.empty()) {
		throw BinderException("Graph and vertex property names must be non-empty");
	}
	names = {"success", "graph_name", "property_name", "index_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	return make_uniq<PropertyIndexBindData>(std::move(graph_name), std::move(property_name));
}

static unique_ptr<FunctionData> MutationControlBind(ClientContext &, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("GQL mutation control requires a command id and phase");
	}
	names = {"success"};
	return_types = {LogicalType::BOOLEAN};
	return make_uniq<MutationControlBindData>(input.inputs[0].GetValue<string>(), input.inputs[1].GetValue<bool>());
}

static void MutationControl(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &row_state = input.global_state->Cast<SingleRowState>();
	if (row_state.done) {
		return;
	}
	auto &data = input.bind_data->Cast<MutationControlBindData>();
	auto state = context.registered_state->GetOrCreate<GqlClientState>(GQL_STATE_KEY);
	if (data.begin) {
		if (!state->mutation_command_id.empty()) {
			throw InternalException("A GQL mutation command is already active");
		}
		state->mutation_command_id = data.command_id;
		state->mutation_owned_transaction = context.transaction.IsAutoCommit();
		if (state->mutation_owned_transaction) {
			// BeginQueryInternal has already opened the autocommit transaction.
			// Disabling autocommit carries it across every generated DML statement.
			context.transaction.SetAutoCommit(false);
		}
	} else {
		if (state->mutation_command_id != data.command_id) {
			throw InternalException("GQL mutation command envelope mismatch");
		}
		auto owned_transaction = state->mutation_owned_transaction;
		state->mutation_owned_transaction = false;
		state->mutation_command_id.clear();
		if (owned_transaction) {
			// EndQueryInternal commits after this function finishes.
			context.transaction.SetAutoCommit(true);
		}
	}
	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(true));
	row_state.done = true;
}

static void EmitCommandResult(DataChunk &output, SingleRowState &state, const string &graph_name) {
	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(true));
	output.SetValue(1, 0, Value(graph_name));
	state.done = true;
}

static string NullableLiteral(const string &value) {
	return value.empty() ? "NULL" : GqlQuoteLiteral(value);
}

static bool SchemaExists(Connection &connection, const string &schema_name) {
	if (schema_name == "/") {
		return true;
	}
	return GqlQuery(connection,
	                "SELECT count(*) FROM gql_internal.schemas WHERE schema_name = " + GqlQuoteLiteral(schema_name))
	           ->GetValue(0, 0)
	           .GetValue<int64_t>() != 0;
}

static void RequireObjectSchema(Connection &connection, const string &object_name) {
	auto schema_name = CatalogObjectSchema(object_name);
	if (!SchemaExists(connection, schema_name)) {
		throw InvalidInputException("Schema '%s' does not exist", schema_name);
	}
}

static bool TryGetGraphId(Connection &connection, const string &graph_name, uint64_t &graph_id) {
	auto result = GqlQuery(connection, "SELECT graph_id FROM gql_internal.graphs WHERE graph_name = " +
	                                       GqlQuoteLiteral(graph_name));
	if (result->RowCount() == 0) {
		return false;
	}
	graph_id = result->GetValue(0, 0).GetValue<uint64_t>();
	return true;
}

static bool TryGetGraphTypeId(Connection &connection, const string &graph_type_name, uint64_t &graph_type_id) {
	auto result = GqlQuery(connection, "SELECT graph_type_id FROM gql_internal.graph_types WHERE graph_type_name = " +
	                                       GqlQuoteLiteral(graph_type_name));
	if (result->RowCount() == 0) {
		return false;
	}
	graph_type_id = result->GetValue(0, 0).GetValue<uint64_t>();
	return true;
}

//! Reads element types stored for a graph (graph_schema_*) or a graph type (graph_type_*).
static vector<GraphSchemaElement> LoadSchemaElements(Connection &connection, bool graph_type, uint64_t id) {
	vector<GraphSchemaElement> elements;
	auto owner = graph_type ? "graph_type_id" : "graph_id";
	auto element_table = graph_type ? "gql_internal.graph_type_elements" : "gql_internal.graph_schema_elements";
	auto rows =
	    GqlQuery(connection, string("SELECT element_ordinal, element_kind, type_name, coalesce(local_alias, ''), "
	                                "coalesce(source_alias, ''), coalesce(target_alias, ''), direction") +
	                             (graph_type ? ", element_ordinal" : ", schema_element_id") + " FROM " + element_table +
	                             " WHERE " + owner + " = " + to_string(id) + " ORDER BY element_ordinal");
	vector<uint64_t> keys;
	for (idx_t row = 0; row < rows->RowCount(); row++) {
		GraphSchemaElement element;
		element.kind = rows->GetValue(1, row).GetValue<string>();
		element.type_name = rows->GetValue(2, row).GetValue<string>();
		element.local_alias = rows->GetValue(3, row).GetValue<string>();
		element.source_alias = rows->GetValue(4, row).GetValue<string>();
		element.target_alias = rows->GetValue(5, row).GetValue<string>();
		element.direction = rows->GetValue(6, row).GetValue<string>();
		keys.push_back(rows->GetValue(7, row).GetValue<uint64_t>());
		elements.push_back(std::move(element));
	}
	for (idx_t index = 0; index < elements.size(); index++) {
		auto &element = elements[index];
		auto element_filter =
		    graph_type ? "graph_type_id = " + to_string(id) + " AND element_ordinal = " + to_string(keys[index])
		               : "schema_element_id = " + to_string(keys[index]);
		auto labels = GqlQuery(
		    connection, string("SELECT label_name, ") +
		                    (graph_type ? "is_key"
		                                : "EXISTS (SELECT 1 FROM gql_internal.graph_schema_key_labels "
		                                  "k WHERE k.schema_element_id = l.schema_element_id AND "
		                                  "k.label_name = l.label_name)") +
		                    " FROM " +
		                    (graph_type ? "gql_internal.graph_type_labels" : "gql_internal.graph_schema_labels") +
		                    " l WHERE " + element_filter + " ORDER BY label_ordinal");
		for (idx_t row = 0; row < labels->RowCount(); row++) {
			auto label = labels->GetValue(0, row).GetValue<string>();
			if (labels->GetValue(1, row).GetValue<bool>()) {
				element.key_labels.push_back(label);
			}
			element.labels.push_back(std::move(label));
		}
		auto properties = GqlQuery(connection, string("SELECT property_name, gql_type, nullable FROM ") +
		                                           (graph_type ? "gql_internal.graph_type_properties"
		                                                       : "gql_internal.graph_schema_properties") +
		                                           " WHERE " + element_filter + " ORDER BY property_ordinal");
		for (idx_t row = 0; row < properties->RowCount(); row++) {
			element.properties.push_back({properties->GetValue(0, row).GetValue<string>(),
			                              properties->GetValue(1, row).GetValue<string>(),
			                              properties->GetValue(2, row).GetValue<bool>()});
		}
	}
	return elements;
}

static void InsertGraphSchemaElements(Connection &connection, uint64_t graph_id,
                                      const vector<GraphSchemaElement> &elements) {
	for (idx_t element_index = 0; element_index < elements.size(); element_index++) {
		auto &element = elements[element_index];
		auto schema_element_id =
		    GqlQuery(connection,
		             "INSERT INTO gql_internal.graph_schema_elements "
		             "(graph_id, element_ordinal, element_kind, type_name, local_alias, source_alias, "
		             "target_alias, direction) VALUES (" +
		                 to_string(graph_id) + ", " + to_string(element_index) + ", " + GqlQuoteLiteral(element.kind) +
		                 ", " + GqlQuoteLiteral(element.type_name) + ", " + NullableLiteral(element.local_alias) +
		                 ", " + NullableLiteral(element.source_alias) + ", " + NullableLiteral(element.target_alias) +
		                 ", " + GqlQuoteLiteral(element.direction) + ") RETURNING schema_element_id")
		        ->GetValue(0, 0)
		        .GetValue<uint64_t>();
		for (idx_t label_index = 0; label_index < element.labels.size(); label_index++) {
			GqlQuery(connection, "INSERT INTO gql_internal.graph_schema_labels "
			                     "(schema_element_id, label_ordinal, label_name) VALUES (" +
			                         to_string(schema_element_id) + ", " + to_string(label_index) + ", " +
			                         GqlQuoteLiteral(element.labels[label_index]) + ")");
		}
		for (const auto &key : element.key_labels) {
			GqlQuery(connection, "INSERT INTO gql_internal.graph_schema_key_labels (schema_element_id, label_name) "
			                     "VALUES (" +
			                         to_string(schema_element_id) + ", " + GqlQuoteLiteral(key) + ")");
		}
		for (idx_t property_index = 0; property_index < element.properties.size(); property_index++) {
			auto &property = element.properties[property_index];
			GqlQuery(connection, "INSERT INTO gql_internal.graph_schema_properties "
			                     "(schema_element_id, property_ordinal, property_name, gql_type, nullable) VALUES (" +
			                         to_string(schema_element_id) + ", " + to_string(property_index) + ", " +
			                         GqlQuoteLiteral(property.name) + ", " + GqlQuoteLiteral(property.gql_type) + ", " +
			                         (property.nullable ? "true" : "false") + ")");
		}
	}
}

static void InsertGraphTypeElements(Connection &connection, uint64_t graph_type_id,
                                    const vector<GraphSchemaElement> &elements) {
	for (idx_t element_index = 0; element_index < elements.size(); element_index++) {
		auto &element = elements[element_index];
		auto prefix = to_string(graph_type_id) + ", " + to_string(element_index) + ", ";
		GqlQuery(connection, "INSERT INTO gql_internal.graph_type_elements (graph_type_id, element_ordinal, "
		                     "element_kind, type_name, local_alias, source_alias, target_alias, direction) VALUES (" +
		                         prefix + GqlQuoteLiteral(element.kind) + ", " + GqlQuoteLiteral(element.type_name) +
		                         ", " + NullableLiteral(element.local_alias) + ", " +
		                         NullableLiteral(element.source_alias) + ", " + NullableLiteral(element.target_alias) +
		                         ", " + GqlQuoteLiteral(element.direction) + ")");
		std::unordered_set<string> keys(element.key_labels.begin(), element.key_labels.end());
		for (idx_t label_index = 0; label_index < element.labels.size(); label_index++) {
			auto &label = element.labels[label_index];
			GqlQuery(connection, "INSERT INTO gql_internal.graph_type_labels (graph_type_id, element_ordinal, "
			                     "label_ordinal, label_name, is_key) VALUES (" +
			                         prefix + to_string(label_index) + ", " + GqlQuoteLiteral(label) + ", " +
			                         (keys.count(label) ? "true" : "false") + ")");
		}
		for (idx_t property_index = 0; property_index < element.properties.size(); property_index++) {
			auto &property = element.properties[property_index];
			GqlQuery(connection, "INSERT INTO gql_internal.graph_type_properties (graph_type_id, element_ordinal, "
			                     "property_ordinal, property_name, gql_type, nullable) VALUES (" +
			                         prefix + to_string(property_index) + ", " + GqlQuoteLiteral(property.name) + ", " +
			                         GqlQuoteLiteral(property.gql_type) + ", " +
			                         (property.nullable ? "true" : "false") + ")");
		}
	}
}

static void DeleteGraphType(Connection &connection, uint64_t graph_type_id) {
	for (auto table : {"graph_type_properties", "graph_type_labels", "graph_type_elements", "graph_types"}) {
		GqlQuery(connection,
		         "DELETE FROM gql_internal." + string(table) + " WHERE graph_type_id = " + to_string(graph_type_id));
	}
}

//! Names the graphs created with a graph type, which keep it from being dropped or replaced.
static vector<string> GraphTypeDependents(Connection &connection, uint64_t graph_type_id) {
	auto rows = GqlQuery(connection, "SELECT g.graph_name FROM gql_internal.graph_type_bindings b JOIN "
	                                 "gql_internal.graphs g USING (graph_id) WHERE b.graph_type_id = " +
	                                     to_string(graph_type_id) + " ORDER BY g.graph_name");
	vector<string> result;
	for (idx_t row = 0; row < rows->RowCount(); row++) {
		result.push_back(rows->GetValue(0, row).GetValue<string>());
	}
	return result;
}

//! The element types of a graph and whether it is closed (typed); an open graph has none.
static vector<GraphSchemaElement> LoadGraphElementTypes(Connection &connection, const string &graph_name, bool &typed) {
	auto graph =
	    GqlQuery(connection, "SELECT g.graph_id, coalesce(s.is_typed, false) FROM gql_internal.graphs g LEFT JOIN "
	                         "gql_internal.graph_schemas s USING (graph_id) WHERE g.graph_name = " +
	                             GqlQuoteLiteral(graph_name));
	if (graph->RowCount() == 0) {
		throw InvalidInputException("Graph '%s' does not exist", graph_name);
	}
	typed = graph->GetValue(1, 0).GetValue<bool>();
	if (!typed) {
		return {};
	}
	return LoadSchemaElements(connection, false, graph->GetValue(0, 0).GetValue<uint64_t>());
}

static vector<GraphSchemaElement> LoadGraphTypeElements(Connection &connection, const string &graph_type_name,
                                                        uint64_t &graph_type_id) {
	if (!TryGetGraphTypeId(connection, graph_type_name, graph_type_id)) {
		throw InvalidInputException("Graph type '%s' does not exist", graph_type_name);
	}
	return LoadSchemaElements(connection, true, graph_type_id);
}

static case_insensitive_map_t<bool> LoadEdgeTypeDirections(ClientContext &context, const string &graph_name) {
	case_insensitive_map_t<bool> result;
	if (!GqlGraphExists(context, graph_name)) {
		return result;
	}
	Connection connection(*context.db);
	bool typed;
	for (const auto &element : LoadGraphElementTypes(connection, graph_name, typed)) {
		if (element.kind == "EDGE") {
			result[TypedEdgeLabel(element)] = element.direction == "ANY";
		}
	}
	return result;
}

case_insensitive_map_t<bool> GqlEdgeTypeDirections(ClientContext &context, const string &graph_name) {
	if (graph_name.empty()) {
		return {};
	}
	return GqlCachedEdgeTypeDirections(context, graph_name, LoadEdgeTypeDirections);
}

bool GqlTypedEdgeEndpointCondition(ClientContext &context, uint64_t graph_id, const string &edge_type,
                                   const string &source_labels, const string &target_labels, string &condition) {
	Connection connection(*context.db);
	auto typed =
	    GqlQuery(connection, "SELECT is_typed FROM gql_internal.graph_schemas WHERE graph_id = " + to_string(graph_id));
	if (typed->RowCount() == 0 || !typed->GetValue(0, 0).GetValue<bool>()) {
		return false;
	}
	auto elements = LoadSchemaElements(connection, false, graph_id);
	unordered_map<string, const GraphSchemaElement *> nodes;
	for (const auto &element : elements) {
		if (element.kind == "NODE") {
			nodes.emplace(element.local_alias, &element);
		}
	}
	vector<string> rules;
	for (const auto &element : elements) {
		if (element.kind != "EDGE") {
			continue;
		}
		auto source = nodes.find(element.source_alias);
		auto target = nodes.find(element.target_alias);
		if (source == nodes.end() || target == nodes.end()) {
			throw InternalException("Typed graph edge '%s' references an unknown node alias", element.type_name);
		}
		auto endpoints = TypedNodeCondition(*source->second, source_labels) + " AND " +
		                 TypedNodeCondition(*target->second, target_labels);
		// An undirected edge type allows its endpoints in either order.
		if (element.direction == "ANY") {
			endpoints = "(" + endpoints + ") OR (" + TypedNodeCondition(*source->second, target_labels) + " AND " +
			            TypedNodeCondition(*target->second, source_labels) + ")";
		}
		rules.push_back("(" + edge_type + " = " + GqlQuoteLiteral(TypedEdgeLabel(element)) + " AND (" + endpoints +
		                "))");
	}
	condition = rules.empty() ? "false" : StringUtil::Join(rules, " OR ");
	return true;
}

//! Removes a graph, its storage, and all of its metadata. The caller owns the transaction.
static void DropGraphInTransaction(Connection &connection, uint64_t graph_id) {
	auto id = to_string(graph_id);
	auto element_tables =
	    "(SELECT element_table_id FROM gql_internal.graph_element_tables WHERE graph_id = " + id + ")";
	auto schema_elements =
	    "(SELECT schema_element_id FROM gql_internal.graph_schema_elements WHERE graph_id = " + id + ")";
	GqlQuery(connection,
	         "DROP SEQUENCE IF EXISTS gql_internal." + GqlQuoteIdentifier("graph_" + id + "_vertex_id_seq"));
	GqlQuery(connection, "DROP SEQUENCE IF EXISTS gql_internal." + GqlQuoteIdentifier("graph_" + id + "_edge_id_seq"));
	GqlQuery(connection, "DELETE FROM gql_internal.csr_pages WHERE snapshot_id IN (SELECT snapshot_id FROM "
	                     "gql_internal.csr_snapshots WHERE graph_id = " +
	                         id + ")");
	GqlQuery(connection, "DELETE FROM gql_internal.csr_snapshots WHERE graph_id = " + id);
	try {
		GqlQuery(connection, "DELETE FROM gql_internal.graph_dynamic_labels WHERE graph_id = " + id);
	} catch (const std::exception &) {
	}
	auto managed =
	    GqlQuery(connection, "SELECT catalog_name, schema_name, table_name FROM "
	                         "gql_internal.graph_element_tables WHERE ownership = 'MANAGED' AND graph_id = " +
	                             id + " ORDER BY element_kind");
	for (idx_t row = 0; row < managed->RowCount(); row++) {
		auto tbl_name = managed->GetValue(2, row).GetValue<string>();
		auto table = GqlQuoteIdentifier(managed->GetValue(0, row).GetValue<string>()) + "." +
		             GqlQuoteIdentifier(managed->GetValue(1, row).GetValue<string>()) + "." +
		             GqlQuoteIdentifier(tbl_name);
		GqlQuery(connection, "DROP TABLE IF EXISTS " + table);
		GqlQuery(connection, "DROP SEQUENCE IF EXISTS gql_internal." + GqlQuoteIdentifier(tbl_name + "_seq"));
	}
	GqlQuery(connection,
	         "DELETE FROM gql_internal.graph_property_mappings WHERE element_table_id IN " + element_tables);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_property_indexes WHERE element_table_id IN " + element_tables);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_label_mappings WHERE element_table_id IN " + element_tables);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_edge_endpoints WHERE edge_table_id IN " + element_tables);
	GqlQuery(connection,
	         "DELETE FROM gql_internal.graph_element_type_mappings WHERE element_table_id IN " + element_tables);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_element_tables WHERE graph_id = " + id);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_sources WHERE graph_id = " + id);
	GqlQuery(connection,
	         "DELETE FROM gql_internal.graph_schema_properties WHERE schema_element_id IN " + schema_elements);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_schema_labels WHERE schema_element_id IN " + schema_elements);
	GqlQuery(connection,
	         "DELETE FROM gql_internal.graph_schema_key_labels WHERE schema_element_id IN " + schema_elements);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_schema_elements WHERE graph_id = " + id);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_schemas WHERE graph_id = " + id);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_type_bindings WHERE graph_id = " + id);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_fanout_statistics WHERE graph_id = " + id);
	GqlQuery(connection, "DELETE FROM gql_internal.graph_storage WHERE graph_id = " + id);
	GqlQuery(connection, "DELETE FROM gql_internal.graphs WHERE graph_id = " + id);
}

static string CopySourceRelation(const GqlElementTableBinding &table) {
	if (!table.relation_sql.empty()) {
		return "(" + table.relation_sql + ")";
	}
	return GqlQuoteIdentifier(table.catalog_name) + "." + GqlQuoteIdentifier(table.schema_name) + "." +
	       GqlQuoteIdentifier(table.table_name);
}

static string QuotedList(const vector<string> &values) {
	vector<string> quoted;
	for (const auto &value : values) {
		quoted.push_back(GqlQuoteLiteral(value));
	}
	return "[" + StringUtil::Join(quoted, ", ") + "]::VARCHAR[]";
}

//! A node's labels as a list, or an edge's single label, read from a copy source row "s".
static string CopySourceLabels(const GqlElementTableBinding &table, bool vertex) {
	if (table.label_column.empty()) {
		if (vertex) {
			return QuotedList(table.static_labels);
		}
		return table.static_labels.empty() ? "NULL::VARCHAR" : GqlQuoteLiteral(table.static_labels[0]);
	}
	auto column = "s." + GqlQuoteIdentifier(table.label_column);
	if (vertex) {
		return table.label_is_list ? column
		                           : "CASE WHEN " + column + " IS NULL THEN []::VARCHAR[] ELSE [" + column + "] END";
	}
	return table.label_is_list ? column + "[1]" : column;
}

//! Copies one element table of a source graph. A closed target keeps only its declared
//! properties, and a source property it lacks must be NULL on every copied row.
static void CopyElementRows(Connection &connection, const GqlElementTableBinding &source, bool vertex,
                            const GqlTableGraphBinding &source_graph, const string &target_table, bool typed,
                            const vector<TypedPhysicalProperty> &typed_properties) {
	auto relation = CopySourceRelation(source);
	vector<string> target_columns;
	vector<string> source_columns;
	auto key = "s." + GqlQuoteIdentifier(source.key_column) + "::UBIGINT";
	if (vertex) {
		target_columns = {"__gql_id", "__gql_label"};
		source_columns = {key, CopySourceLabels(source, true)};
	} else {
		target_columns = {"__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type"};
		source_columns = {key, "s." + GqlQuoteIdentifier(source_graph.edge_source_column) + "::UBIGINT",
		                  "s." + GqlQuoteIdentifier(source_graph.edge_target_column) + "::UBIGINT",
		                  CopySourceLabels(source, false)};
	}
	// Sorted so that an open target's columns do not depend on hash order.
	vector<std::pair<string, string>> properties(source.property_columns.begin(), source.property_columns.end());
	std::sort(properties.begin(), properties.end());
	if (typed) {
		unordered_map<string, string> by_name(properties.begin(), properties.end());
		for (const auto &property : typed_properties) {
			target_columns.push_back(property.name);
			auto entry = by_name.find(property.name);
			source_columns.push_back(entry == by_name.end()
			                             ? "NULL::" + property.duck_type
			                             : "s." + GqlQuoteIdentifier(entry->second) + "::" + property.duck_type);
		}
		for (const auto &property : properties) {
			bool declared = false;
			for (const auto &typed_property : typed_properties) {
				declared = declared || typed_property.name == property.first;
			}
			if (declared) {
				continue;
			}
			auto values = GqlQuery(connection,
			                       "SELECT count(" + GqlQuoteIdentifier(property.second) + ") FROM " + relation + " s")
			                  ->GetValue(0, 0)
			                  .GetValue<int64_t>();
			if (values != 0) {
				throw InvalidInputException("Cannot copy %s property '%s': the target graph type does not declare it",
				                            vertex ? "node" : "edge", property.first);
			}
		}
	} else {
		for (const auto &property : properties) {
			target_columns.push_back(property.first);
			source_columns.push_back("s." + GqlQuoteIdentifier(property.second));
		}
	}
	vector<string> projections;
	vector<string> quoted_targets;
	for (idx_t index = 0; index < target_columns.size(); index++) {
		quoted_targets.push_back(GqlQuoteIdentifier(target_columns[index]));
		projections.push_back(source_columns[index] + " AS " + GqlQuoteIdentifier(target_columns[index]));
	}
	auto select = "SELECT " + StringUtil::Join(projections, ", ") + " FROM " + relation + " s";
	if (typed) {
		GqlQuery(connection,
		         "INSERT INTO " + target_table + " (" + StringUtil::Join(quoted_targets, ", ") + ") " + select);
	} else {
		GqlQuery(connection, "CREATE TABLE " + target_table + " AS " + select);
	}
}

static void ResetElementSequence(Connection &connection, uint64_t graph_id, const string &suffix, const string &table,
                                 const string &key) {
	auto next =
	    GqlQuery(connection, "SELECT coalesce(max(" + GqlQuoteIdentifier(key) + "), 0)::UBIGINT + 1 FROM " + table)
	        ->GetValue(0, 0)
	        .GetValue<uint64_t>();
	auto sequence = "gql_internal." + GqlQuoteIdentifier("graph_" + to_string(graph_id) + suffix);
	GqlQuery(connection, "DROP SEQUENCE IF EXISTS " + sequence);
	GqlQuery(connection, "CREATE SEQUENCE " + sequence + " START " + to_string(next));
}

//! Fills a newly created graph with a copy of another graph's nodes and edges, keeping
//! their element IDs. A closed target's constraints check every copied element.
static void CopyGraphData(Connection &connection, const GqlTableGraphBinding &source, uint64_t graph_id,
                          const string &graph_name, bool typed, const vector<GraphSchemaElement> &elements) {
	auto current_catalog = GqlQuery(connection, "SELECT current_database()")->GetValue(0, 0).GetValue<string>();
	auto vertex_table = GqlQuoteIdentifier(current_catalog) + ".gql_data." +
	                    GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_vertices");
	auto edge_table = GqlQuoteIdentifier(current_catalog) + ".gql_data." +
	                  GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_edges");
	if (!typed) {
		GqlQuery(connection, "CREATE SCHEMA IF NOT EXISTS gql_data");
	}
	CopyElementRows(connection, source.vertex, true, source, vertex_table, typed,
	                typed ? CollectTypedProperties(elements, "NODE") : vector<TypedPhysicalProperty>());
	CopyElementRows(connection, source.edge, false, source, edge_table, typed,
	                typed ? CollectTypedProperties(elements, "EDGE") : vector<TypedPhysicalProperty>());
	ResetElementSequence(connection, graph_id, "_vertex_id_seq", vertex_table, "__gql_id");
	ResetElementSequence(connection, graph_id, "_edge_id_seq", edge_table, "__gql_edge_id");
	if (!typed) {
		GqlAttachManagedGraphTables(connection, graph_name, vertex_table, "__gql_id", "__gql_label", edge_table,
		                            "__gql_edge_id", "__gql_source_id", "__gql_target_id", "__gql_type", true);
	}
}

static void CreateGraph(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("CREATE GRAPH is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CreateGraphBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	RequireObjectSchema(connection, data.graph_name);
	uint64_t existing_graph_id = 0;
	auto exists = TryGetGraphId(connection, data.graph_name, existing_graph_id);
	if (exists && !data.or_replace) {
		if (!data.conditional) {
			throw InvalidInputException("Graph '%s' already exists", data.graph_name);
		}
		EmitCommandResult(output, state, data.graph_name);
		return;
	}

	// Element types and source data are read before a replaced graph is dropped.
	auto schema_kind = data.schema_kind;
	auto typed = data.typed;
	auto elements = data.elements;
	uint64_t graph_type_id = 0;
	bool has_graph_type = false;
	if (data.schema_source == "GRAPH_TYPE") {
		elements = LoadGraphTypeElements(connection, data.schema_source_name, graph_type_id);
		has_graph_type = true;
	} else if (data.schema_source == "LIKE_GRAPH") {
		elements = LoadGraphElementTypes(connection, data.schema_source_name, typed);
		schema_kind = typed ? "INLINE" : "ANY";
		if (!typed && data.referenced) {
			throw InvalidInputException("Graph '%s' is open and cannot type a graph FROM TABLES",
			                            data.schema_source_name);
		}
	}
	if (data.schema_source != "DECLARED" && typed) {
		ValidateSchemaElements(elements);
		ValidateTypedMaterialization(elements, data.referenced);
	}
	GqlTableGraphBinding copy_binding;
	bool copy_data = false;
	if (!data.copy_source.empty()) {
		if (data.copy_source == data.graph_name) {
			throw InvalidInputException("Graph '%s' cannot be replaced by a copy of itself", data.graph_name);
		}
		if (!GraphExists(connection, data.copy_source)) {
			throw InvalidInputException("Graph '%s' does not exist", data.copy_source);
		}
		copy_data = GqlTryLoadTableGraph(context, data.copy_source, copy_binding);
	}

	connection.BeginTransaction();
	try {
		if (exists) {
			DropGraphInTransaction(connection, existing_graph_id);
		}
		auto graph_id = GqlQuery(connection, "INSERT INTO gql_internal.graphs (graph_name) VALUES (" +
		                                         GqlQuoteLiteral(data.graph_name) + ") RETURNING graph_id")
		                    ->GetValue(0, 0)
		                    .GetValue<uint64_t>();
		GqlQuery(connection, "INSERT INTO gql_internal.graph_storage "
		                     "(graph_id, storage_mode, schema_version, csr_policy) VALUES (" +
		                         to_string(graph_id) + ", 'EMPTY', 0, 'DISABLED')");
		GqlQuery(connection, "INSERT INTO gql_internal.graph_schemas (graph_id, schema_kind, is_typed) VALUES (" +
		                         to_string(graph_id) + ", " + GqlQuoteLiteral(schema_kind) + ", " +
		                         (typed ? "true" : "false") + ")");
		InsertGraphSchemaElements(connection, graph_id, elements);
		if (has_graph_type) {
			GqlQuery(connection, "INSERT INTO gql_internal.graph_type_bindings (graph_id, graph_type_id) VALUES (" +
			                         to_string(graph_id) + ", " + to_string(graph_type_id) + ")");
		}
		if (data.referenced) {
			GqlAttachReferencedGraphTables(connection, data.graph_name, data.referenced_mapping);
		} else if (typed) {
			string managed_storage = "partitioned";
			context.TryGetCurrentSetting("gql_managed_storage", managed_storage);
			MaterializeTypedGraph(connection, graph_id, data.graph_name, elements,
			                      !copy_data && managed_storage == "partitioned");
		}
		if (copy_data) {
			CopyGraphData(connection, copy_binding, graph_id, data.graph_name, typed, elements);
		}
		connection.Commit();
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
	if (exists || copy_data) {
		GqlInvalidateTableGraphCache(context);
	}
	EmitCommandResult(output, state, data.graph_name);
}

static void DropGraph(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("DROP GRAPH is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CommandBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	uint64_t graph_id;
	if (!TryGetGraphId(connection, data.graph_name, graph_id)) {
		if (!data.conditional) {
			throw InvalidInputException("Graph '%s' does not exist", data.graph_name);
		}
		EmitCommandResult(output, state, data.graph_name);
		return;
	}
	connection.BeginTransaction();
	try {
		DropGraphInTransaction(connection, graph_id);
		connection.Commit();
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
	auto gql_state = GetClientState(context);
	if (gql_state->graph_name == data.graph_name) {
		gql_state->graph_name.clear();
	}
	EmitCommandResult(output, state, data.graph_name);
}

static void CreateGraphType(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("CREATE GRAPH TYPE is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CreateGraphTypeBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	RequireObjectSchema(connection, data.graph_type_name);
	uint64_t existing_id = 0;
	auto exists = TryGetGraphTypeId(connection, data.graph_type_name, existing_id);
	if (exists && !data.or_replace) {
		if (!data.conditional) {
			throw InvalidInputException("Graph type '%s' already exists", data.graph_type_name);
		}
		EmitCommandResult(output, state, data.graph_type_name);
		return;
	}
	if (exists) {
		auto dependents = GraphTypeDependents(connection, existing_id);
		if (!dependents.empty()) {
			throw InvalidInputException("Graph type '%s' cannot be replaced while graph '%s' depends on it",
			                            data.graph_type_name, dependents[0]);
		}
	}
	auto elements = data.elements;
	if (data.source == "COPY_OF_GRAPH_TYPE") {
		uint64_t source_id;
		elements = LoadGraphTypeElements(connection, data.source_name, source_id);
	} else if (data.source == "LIKE_GRAPH") {
		bool typed;
		elements = LoadGraphElementTypes(connection, data.source_name, typed);
		if (!typed) {
			throw InvalidInputException("Graph '%s' is open (ANY) and has no graph type to copy", data.source_name);
		}
	}
	connection.BeginTransaction();
	try {
		if (exists) {
			DeleteGraphType(connection, existing_id);
		}
		auto graph_type_id =
		    GqlQuery(connection, "INSERT INTO gql_internal.graph_types (graph_type_name) VALUES (" +
		                             GqlQuoteLiteral(data.graph_type_name) + ") RETURNING graph_type_id")
		        ->GetValue(0, 0)
		        .GetValue<uint64_t>();
		InsertGraphTypeElements(connection, graph_type_id, elements);
		connection.Commit();
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
	EmitCommandResult(output, state, data.graph_type_name);
}

static void DropGraphType(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("DROP GRAPH TYPE is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CommandBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	uint64_t graph_type_id;
	if (!TryGetGraphTypeId(connection, data.graph_name, graph_type_id)) {
		if (!data.conditional) {
			throw InvalidInputException("Graph type '%s' does not exist", data.graph_name);
		}
		EmitCommandResult(output, state, data.graph_name);
		return;
	}
	auto dependents = GraphTypeDependents(connection, graph_type_id);
	if (!dependents.empty()) {
		throw InvalidInputException("Graph type '%s' cannot be dropped while graph '%s' depends on it", data.graph_name,
		                            dependents[0]);
	}
	connection.BeginTransaction();
	try {
		DeleteGraphType(connection, graph_type_id);
		connection.Commit();
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
	EmitCommandResult(output, state, data.graph_name);
}

//! Names a schema's graphs and graph types; a schema can only be dropped once it has none.
static vector<string> SchemaObjects(Connection &connection, const string &schema_name) {
	vector<string> result;
	auto prefix = GqlQuoteLiteral(schema_name + "/");
	auto rows =
	    GqlQuery(connection, "SELECT graph_name FROM gql_internal.graphs WHERE starts_with(graph_name, " + prefix +
	                             ") UNION ALL SELECT graph_type_name FROM gql_internal.graph_types "
	                             "WHERE starts_with(graph_type_name, " +
	                             prefix + ") ORDER BY 1");
	for (idx_t row = 0; row < rows->RowCount(); row++) {
		auto name = rows->GetValue(0, row).GetValue<string>();
		if (CatalogObjectSchema(name) == schema_name) {
			result.push_back(std::move(name));
		}
	}
	return result;
}

static unique_ptr<FunctionData> SchemaCommandBind(ClientContext &, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"success", "schema_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	if (input.inputs.empty()) {
		return make_uniq<CommandBindData>("/", false);
	}
	if (input.inputs[0].IsNull()) {
		throw BinderException("A schema name is required");
	}
	auto schema_name = input.inputs[0].GetValue<string>();
	if (schema_name.empty() || schema_name[0] != '/') {
		throw BinderException("A schema name must be an absolute path");
	}
	return make_uniq<CommandBindData>(std::move(schema_name), input.inputs.size() > 1 && !input.inputs[1].IsNull() &&
	                                                              input.inputs[1].GetValue<bool>());
}

static void CreateSchema(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("CREATE SCHEMA is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CommandBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	if (SchemaExists(connection, data.graph_name)) {
		if (!data.conditional) {
			throw InvalidInputException("Schema '%s' already exists", data.graph_name);
		}
	} else {
		GqlQuery(connection,
		         "INSERT INTO gql_internal.schemas (schema_name) VALUES (" + GqlQuoteLiteral(data.graph_name) + ")");
	}
	EmitCommandResult(output, state, data.graph_name);
}

static void DropSchema(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("DROP SCHEMA is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CommandBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	if (data.graph_name == "/") {
		throw InvalidInputException("The home schema '/' cannot be dropped");
	}
	if (!SchemaExists(connection, data.graph_name)) {
		if (!data.conditional) {
			throw InvalidInputException("Schema '%s' does not exist", data.graph_name);
		}
		EmitCommandResult(output, state, data.graph_name);
		return;
	}
	auto objects = SchemaObjects(connection, data.graph_name);
	if (!objects.empty()) {
		throw InvalidInputException("Schema '%s' is not empty; drop '%s' first", data.graph_name, objects[0]);
	}
	GqlQuery(connection, "DELETE FROM gql_internal.schemas WHERE schema_name = " + GqlQuoteLiteral(data.graph_name));
	auto gql_state = GetClientState(context);
	if (gql_state->schema_name == data.graph_name) {
		gql_state->schema_name = "/";
	}
	EmitCommandResult(output, state, data.graph_name);
}

static void SetSchema(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto &data = input.bind_data->Cast<CommandBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	if (!SchemaExists(connection, data.graph_name)) {
		throw InvalidInputException("Schema '%s' does not exist", data.graph_name);
	}
	GetClientState(context)->schema_name = data.graph_name;
	EmitCommandResult(output, state, data.graph_name);
}

static void ResetSchema(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	GetClientState(context)->schema_name = "/";
	EmitCommandResult(output, state, "/");
}

static void ResetSession(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto gql_state = GetClientState(context);
	gql_state->schema_name = "/";
	gql_state->graph_name.clear();
	gql_state->parameters.clear();
	EmitCommandResult(output, state, "/");
}

struct SessionValueBindData : TableFunctionData {
	SessionValueBindData(string name_p, Value value_p, bool conditional_p)
	    : name(std::move(name_p)), value(std::move(value_p)), conditional(conditional_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<SessionValueBindData>(name, value, conditional);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const SessionValueBindData *>(&other_p);
		return other && name == other->name && Value::NotDistinctFrom(value, other->value) &&
		       conditional == other->conditional;
	}

	string name;
	Value value;
	bool conditional;
};

static unique_ptr<FunctionData> SessionValueBind(ClientContext &, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 3 || input.inputs[0].IsNull() || input.inputs[2].IsNull()) {
		throw BinderException("A session parameter name and value are required");
	}
	names = {"success", "parameter_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	return make_uniq<SessionValueBindData>(input.inputs[0].GetValue<string>(), input.inputs[1],
	                                       input.inputs[2].GetValue<bool>());
}

static void SetSessionValue(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto &data = input.bind_data->Cast<SessionValueBindData>();
	auto &parameters = GetClientState(context)->parameters;
	// IF NOT EXISTS keeps a value already set.
	if (!data.conditional || parameters.find(data.name) == parameters.end()) {
		parameters[data.name] = data.value;
	}
	EmitCommandResult(output, state, data.name);
}

static unique_ptr<FunctionData> ResetParametersBind(ClientContext &, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"success", "parameter_name"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	return make_uniq<CommandBindData>(
	    input.inputs.empty() || input.inputs[0].IsNull() ? string() : input.inputs[0].GetValue<string>(), false);
}

static void ResetParameters(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto &data = input.bind_data->Cast<CommandBindData>();
	auto &parameters = GetClientState(context)->parameters;
	if (data.graph_name.empty()) {
		parameters.clear();
	} else {
		parameters.erase(data.graph_name);
	}
	EmitCommandResult(output, state, data.graph_name);
}

struct FocusGraphBindData : TableFunctionData {
	FocusGraphBindData(string graph_name_p, idx_t statements_p)
	    : graph_name(std::move(graph_name_p)), statements(statements_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<FocusGraphBindData>(graph_name, statements);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const FocusGraphBindData *>(&other_p);
		return other && graph_name == other->graph_name && statements == other->statements;
	}

	string graph_name;
	idx_t statements;
};

static unique_ptr<FunctionData> FocusGraphBind(ClientContext &, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("GQL graph focus requires a graph name and statement count");
	}
	names = {"success"};
	return_types = {LogicalType::BOOLEAN};
	return make_uniq<FocusGraphBindData>(input.inputs[0].GetValue<string>(), input.inputs[1].GetValue<uint64_t>());
}

//! Runs first among the statements lowered from a GQL statement with USE, focusing the
//! statements of the same query on its graph. A failed statement ends the focus.
static void FocusGraph(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto &data = input.bind_data->Cast<FocusGraphBindData>();
	{
		Connection connection(*context.db);
		GqlEnsureStorage(connection);
		if (!GraphExists(connection, data.graph_name)) {
			throw InvalidInputException("Graph '%s' does not exist", data.graph_name);
		}
	}
	auto gql_state = GetClientState(context);
	gql_state->focus_graph = data.graph_name;
	gql_state->focus_query = gql_state->running_query;
	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(true));
	state.done = true;
}

static void SetGraph(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto &data = input.bind_data->Cast<CommandBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	auto mode = GqlQuery(connection, "SELECT storage_mode FROM gql_internal.graph_storage gs JOIN "
	                                 "gql_internal.graphs g USING (graph_id) WHERE g.graph_name = " +
	                                     GqlQuoteLiteral(data.graph_name));
	if (mode->RowCount() == 0) {
		throw InvalidInputException("Graph '%s' does not exist", data.graph_name);
	}
	auto gql_state = context.registered_state->GetOrCreate<GqlClientState>(GQL_STATE_KEY);
	gql_state->graph_name = data.graph_name;
	EmitCommandResult(output, state, data.graph_name);
}

static void ResetGraph(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	auto gql_state = context.registered_state->GetOrCreate<GqlClientState>(GQL_STATE_KEY);
	auto previous_graph = std::move(gql_state->graph_name);
	gql_state->graph_name.clear();
	EmitCommandResult(output, state, previous_graph);
}

struct PropertyIndexTarget {
	uint64_t graph_id;
	uint64_t element_table_id;
	string property_name;
	string column_name;
	string catalog_name;
	string schema_name;
	string table_name;
	string ownership;
};

static vector<PropertyIndexTarget> ResolvePropertyIndexTargets(Connection &connection, const string &graph_name,
                                                               const string &property_name) {
	auto target = GqlQuery(connection, "SELECT g.graph_id, et.element_table_id, pm.property_name, pm.column_name, "
	                                   "et.catalog_name, et.schema_name, et.table_name, et.ownership "
	                                   "FROM gql_internal.graphs g "
	                                   "JOIN gql_internal.graph_storage gs USING (graph_id) "
	                                   "JOIN gql_internal.graph_element_tables et USING (graph_id) "
	                                   "JOIN gql_internal.graph_property_mappings pm USING (element_table_id) "
	                                   "WHERE g.graph_name = " +
	                                       GqlQuoteLiteral(graph_name) +
	                                       " AND gs.storage_mode = 'TABLE_BACKED' AND et.element_kind = 'VERTEX' AND "
	                                       "lower(pm.property_name) = lower(" +
	                                       GqlQuoteLiteral(property_name) + ") ORDER BY et.element_table_id");
	if (target->RowCount() == 0) {
		auto graph = GqlQuery(connection, "SELECT count(*) FROM gql_internal.graphs WHERE graph_name = " +
		                                      GqlQuoteLiteral(graph_name));
		if (graph->GetValue(0, 0).GetValue<int64_t>() == 0) {
			throw InvalidInputException("Graph '%s' does not exist", graph_name);
		}
		throw InvalidInputException("Graph '%s' has no vertex property '%s'", graph_name, property_name);
	}
	vector<PropertyIndexTarget> results;
	results.reserve(target->RowCount());
	for (idx_t row = 0; row < target->RowCount(); row++) {
		results.push_back({target->GetValue(0, row).GetValue<uint64_t>(), target->GetValue(1, row).GetValue<uint64_t>(),
		                   target->GetValue(2, row).GetValue<string>(), target->GetValue(3, row).GetValue<string>(),
		                   target->GetValue(4, row).GetValue<string>(), target->GetValue(5, row).GetValue<string>(),
		                   target->GetValue(6, row).GetValue<string>(), target->GetValue(7, row).GetValue<string>()});
	}
	return results;
}

static bool PhysicalIndexExists(Connection &connection, const PropertyIndexTarget &target, const string &index_name) {
	auto count =
	    GqlQuery(connection,
	             "SELECT count(*) FROM duckdb_indexes() WHERE database_name = " + GqlQuoteLiteral(target.catalog_name) +
	                 " AND schema_name = " + GqlQuoteLiteral(target.schema_name) + " AND table_name = " +
	                 GqlQuoteLiteral(target.table_name) + " AND index_name = " + GqlQuoteLiteral(index_name));
	return count->GetValue(0, 0).GetValue<int64_t>() != 0;
}

static void EmitPropertyIndexResult(DataChunk &output, SingleRowState &state, const PropertyIndexBindData &data,
                                    const string &property_name, const string &index_name) {
	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(true));
	output.SetValue(1, 0, Value(data.graph_name));
	output.SetValue(2, 0, Value(property_name));
	output.SetValue(3, 0, Value(index_name));
	state.done = true;
}

static void CreatePropertyIndex(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("CREATE PROPERTY INDEX is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<PropertyIndexBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	auto targets = ResolvePropertyIndexTargets(connection, data.graph_name, data.property_name);
	for (const auto &target : targets) {
		if (!StringUtil::CIEquals(target.ownership, "MANAGED")) {
			throw InvalidInputException("Graph '%s' is a referenced graph; property indexes are not supported",
			                            data.graph_name);
		}
	}

	string first_index_name;
	connection.BeginTransaction();
	try {
		for (const auto &target : targets) {
			auto existing = GqlQuery(connection, "SELECT index_name FROM gql_internal.graph_property_indexes WHERE "
			                                     "element_table_id = " +
			                                         to_string(target.element_table_id) +
			                                         " AND property_name = " + GqlQuoteLiteral(target.property_name));
			if (existing->RowCount() == 1) {
				auto index_name = existing->GetValue(0, 0).GetValue<string>();
				if (PhysicalIndexExists(connection, target, index_name)) {
					if (first_index_name.empty()) {
						first_index_name = index_name;
					}
					continue;
				}
				GqlQuery(connection, "DELETE FROM gql_internal.graph_property_indexes WHERE element_table_id = " +
				                         to_string(target.element_table_id) +
				                         " AND property_name = " + GqlQuoteLiteral(target.property_name));
			}
			auto property_index_id =
			    GqlQuery(connection, "SELECT nextval('gql_internal.property_index_id_seq')::UBIGINT")
			        ->GetValue(0, 0)
			        .GetValue<uint64_t>();
			auto index_name = "gql_property_index_" + to_string(property_index_id);
			auto qualified_table = GqlQuoteIdentifier(target.catalog_name) + "." +
			                       GqlQuoteIdentifier(target.schema_name) + "." + GqlQuoteIdentifier(target.table_name);
			GqlQuery(connection, "CREATE INDEX " + GqlQuoteIdentifier(index_name) + " ON " + qualified_table + " (" +
			                         GqlQuoteIdentifier(target.column_name) + ")");
			GqlQuery(connection,
			         "INSERT INTO gql_internal.graph_property_indexes "
			         "(property_index_id, element_table_id, property_name, column_name, index_name) VALUES (" +
			             to_string(property_index_id) + ", " + to_string(target.element_table_id) + ", " +
			             GqlQuoteLiteral(target.property_name) + ", " + GqlQuoteLiteral(target.column_name) + ", " +
			             GqlQuoteLiteral(index_name) + ")");
			if (first_index_name.empty()) {
				first_index_name = index_name;
			}
		}
		connection.Commit();
		GqlInvalidateTableGraphCache(context);
		EmitPropertyIndexResult(output, state, data, targets[0].property_name, first_index_name);
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
}

static void DropPropertyIndex(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("DROP PROPERTY INDEX is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<PropertyIndexBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	auto targets = ResolvePropertyIndexTargets(connection, data.graph_name, data.property_name);
	string first_index_name;
	connection.BeginTransaction();
	try {
		for (const auto &target : targets) {
			auto existing = GqlQuery(connection, "SELECT index_name FROM gql_internal.graph_property_indexes WHERE "
			                                     "element_table_id = " +
			                                         to_string(target.element_table_id) +
			                                         " AND property_name = " + GqlQuoteLiteral(target.property_name));
			if (existing->RowCount() == 0) {
				continue;
			}
			auto index_name = existing->GetValue(0, 0).GetValue<string>();
			if (first_index_name.empty()) {
				first_index_name = index_name;
			}
			auto qualified_index = GqlQuoteIdentifier(target.catalog_name) + "." +
			                       GqlQuoteIdentifier(target.schema_name) + "." + GqlQuoteIdentifier(index_name);
			GqlQuery(connection, "DROP INDEX IF EXISTS " + qualified_index);
			GqlQuery(connection, "DELETE FROM gql_internal.graph_property_indexes WHERE element_table_id = " +
			                         to_string(target.element_table_id) +
			                         " AND property_name = " + GqlQuoteLiteral(target.property_name));
		}
		connection.Commit();
		GqlInvalidateTableGraphCache(context);
		EmitPropertyIndexResult(output, state, data, targets[0].property_name, first_index_name);
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
}

struct GraphRow {
	Value graph_id;
	Value graph_name;
	Value graph_version;
	Value vertex_count;
	Value edge_count;
	Value created_at;
};

struct PropertyIndexRow {
	Value graph_name;
	Value property_name;
	Value index_name;
	Value catalog_name;
	Value schema_name;
	Value table_name;
	Value column_name;
};

struct PropertyIndexRowsState : GlobalTableFunctionState {
	bool initialized = false;
	idx_t offset = 0;
	vector<PropertyIndexRow> rows;
};

struct GraphRowsState : GlobalTableFunctionState {
	bool initialized = false;
	idx_t offset = 0;
	vector<GraphRow> rows;
};

static unique_ptr<FunctionData> GraphsBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                           vector<Identifier> &names) {
	names = {"graph_id", "graph_name", "graph_version", "vertex_count", "edge_count", "created_at"};
	return_types = {LogicalType::UBIGINT, LogicalType::VARCHAR, LogicalType::UBIGINT,
	                LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::TIMESTAMP};
	return nullptr;
}

static unique_ptr<GlobalTableFunctionState> GraphsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<GraphRowsState>();
}

static unique_ptr<FunctionData> PropertyIndexesBind(ClientContext &, TableFunctionBindInput &,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"graph_name", "property_name", "index_name", "catalog_name", "schema_name", "table_name", "column_name"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	return nullptr;
}

static unique_ptr<GlobalTableFunctionState> PropertyIndexesInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PropertyIndexRowsState>();
}

static void PropertyIndexesFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<PropertyIndexRowsState>();
	if (!state.initialized) {
		Connection connection(*context.db);
		GqlEnsureStorage(connection);
		auto indexes = GqlQuery(
		    connection,
		    "SELECT g.graph_name, pi.property_name, pi.index_name, et.catalog_name, et.schema_name, et.table_name, "
		    "pi.column_name FROM gql_internal.graph_property_indexes pi "
		    "JOIN gql_internal.graph_element_tables et USING (element_table_id) "
		    "JOIN gql_internal.graphs g USING (graph_id) ORDER BY g.graph_name, pi.property_name");
		for (idx_t row = 0; row < indexes->RowCount(); row++) {
			state.rows.push_back({indexes->GetValue(0, row), indexes->GetValue(1, row), indexes->GetValue(2, row),
			                      indexes->GetValue(3, row), indexes->GetValue(4, row), indexes->GetValue(5, row),
			                      indexes->GetValue(6, row)});
		}
		state.initialized = true;
	}
	auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.offset);
	for (idx_t index = 0; index < count; index++) {
		auto &row = state.rows[state.offset + index];
		output.SetValue(0, index, row.graph_name);
		output.SetValue(1, index, row.property_name);
		output.SetValue(2, index, row.index_name);
		output.SetValue(3, index, row.catalog_name);
		output.SetValue(4, index, row.schema_name);
		output.SetValue(5, index, row.table_name);
		output.SetValue(6, index, row.column_name);
	}
	state.offset += count;
	output.SetChildCardinality(count);
}

static void LoadGraphRows(ClientContext &context, GraphRowsState &state) {
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	auto graphs = GqlQuery(connection, "SELECT g.graph_id, g.graph_name, g.graph_version, g.created_at "
	                                   "FROM gql_internal.graphs g ORDER BY g.graph_name");
	for (idx_t row = 0; row < graphs->RowCount(); row++) {
		auto graph_id = graphs->GetValue(0, row).GetValue<uint64_t>();
		auto tables = GqlQuery(connection, "SELECT element_kind, catalog_name, schema_name, table_name FROM "
		                                   "gql_internal.graph_element_tables WHERE graph_id = " +
		                                       to_string(graph_id));
		uint64_t vertex_count = 0;
		uint64_t edge_count = 0;
		for (idx_t table_row = 0; table_row < tables->RowCount(); table_row++) {
			auto qualified = GqlQuoteIdentifier(tables->GetValue(1, table_row).GetValue<string>()) + "." +
			                 GqlQuoteIdentifier(tables->GetValue(2, table_row).GetValue<string>()) + "." +
			                 GqlQuoteIdentifier(tables->GetValue(3, table_row).GetValue<string>());
			auto count =
			    GqlQuery(connection, "SELECT count(*)::UBIGINT FROM " + qualified)->GetValue(0, 0).GetValue<uint64_t>();
			if (tables->GetValue(0, table_row).GetValue<string>() == "VERTEX") {
				vertex_count += count;
			} else {
				edge_count += count;
			}
		}
		state.rows.push_back({graphs->GetValue(0, row), graphs->GetValue(1, row), graphs->GetValue(2, row),
		                      Value::UBIGINT(vertex_count), Value::UBIGINT(edge_count), graphs->GetValue(3, row)});
	}
	state.initialized = true;
}

static void GraphsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<GraphRowsState>();
	if (!state.initialized) {
		LoadGraphRows(context, state);
	}
	auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.offset);
	for (idx_t index = 0; index < count; index++) {
		auto &row = state.rows[state.offset + index];
		output.SetValue(0, index, row.graph_id);
		output.SetValue(1, index, row.graph_name);
		output.SetValue(2, index, row.graph_version);
		output.SetValue(3, index, row.vertex_count);
		output.SetValue(4, index, row.edge_count);
		output.SetValue(5, index, row.created_at);
	}
	state.offset += count;
	output.SetChildCardinality(count);
}

//! Writes an element type list in GQL syntax that CREATE GRAPH TYPE accepts back.
static string RenderGraphTypeDefinition(const vector<GraphSchemaElement> &elements) {
	// Names are stored as GQL folds them; only other names need delimiting.
	auto identifier = [](const string &name) {
		bool regular = !name.empty() && (std::islower(static_cast<unsigned char>(name[0])) || name[0] == '_');
		for (auto character : name) {
			regular = regular && (std::islower(static_cast<unsigned char>(character)) ||
			                      std::isdigit(static_cast<unsigned char>(character)) || character == '_');
		}
		return regular ? name : "`" + StringUtil::Replace(name, "`", "``") + "`";
	};
	auto filler = [&](const GraphSchemaElement &element) {
		string result;
		std::unordered_set<string> keys(element.key_labels.begin(), element.key_labels.end());
		vector<string> key_labels;
		vector<string> labels;
		for (const auto &label : element.labels) {
			(keys.count(label) ? key_labels : labels).push_back(identifier(label));
		}
		if (!key_labels.empty()) {
			result += " :" + StringUtil::Join(key_labels, " & ") + " IMPLIES";
		}
		if (!labels.empty()) {
			result += " :" + StringUtil::Join(labels, " & ");
		}
		if (!element.properties.empty()) {
			vector<string> properties;
			for (const auto &property : element.properties) {
				properties.push_back(identifier(property.name) + " " + property.gql_type +
				                     (property.nullable ? "" : " NOT NULL"));
			}
			result += " {" + StringUtil::Join(properties, ", ") + "}";
		}
		return result;
	};
	vector<string> rendered;
	for (const auto &element : elements) {
		if (element.kind == "NODE") {
			// A node type's name defaults to its alias.
			auto prefix =
			    element.type_name == element.local_alias ? "" : "NODE TYPE " + identifier(element.type_name) + " ";
			rendered.push_back(prefix + "(" + identifier(element.local_alias) + filler(element) + ")");
			continue;
		}
		auto source = "(" + identifier(element.source_alias) + ")";
		auto target = "(" + identifier(element.target_alias) + ")";
		auto arc = filler(element);
		if (!arc.empty()) {
			arc = arc.substr(1);
		}
		// An edge type's name defaults to its first label.
		auto default_name = element.key_labels.empty() ? element.labels : element.key_labels;
		auto prefix = !default_name.empty() && default_name[0] == element.type_name
		                  ? string()
		                  : string(element.direction == "ANY" ? "UNDIRECTED" : "DIRECTED") + " EDGE TYPE " +
		                        identifier(element.type_name) + " ";
		if (element.direction == "RIGHT") {
			rendered.push_back(prefix + source + "-[" + arc + "]->" + target);
		} else if (element.direction == "LEFT") {
			rendered.push_back(prefix + target + "<-[" + arc + "]-" + source);
		} else {
			rendered.push_back(prefix + source + "~[" + arc + "]~" + target);
		}
	}
	return "{" + StringUtil::Join(rendered, ", ") + "}";
}

struct CatalogRowsState : GlobalTableFunctionState {
	bool initialized = false;
	idx_t offset = 0;
	vector<vector<Value>> rows;
};

static unique_ptr<GlobalTableFunctionState> CatalogRowsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<CatalogRowsState>();
}

static void EmitCatalogRows(CatalogRowsState &state, DataChunk &output) {
	auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.offset);
	for (idx_t index = 0; index < count; index++) {
		auto &row = state.rows[state.offset + index];
		for (idx_t column = 0; column < row.size(); column++) {
			output.SetValue(column, index, row[column]);
		}
	}
	state.offset += count;
	output.SetChildCardinality(count);
}

static unique_ptr<FunctionData> SchemasBind(ClientContext &, TableFunctionBindInput &,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"schema_name", "graph_count", "graph_type_count", "created_at"};
	return_types = {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::TIMESTAMP};
	return nullptr;
}

static void SchemasFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CatalogRowsState>();
	if (!state.initialized) {
		Connection connection(*context.db);
		GqlEnsureStorage(connection);
		vector<std::pair<string, Value>> schemas {{"/", Value(LogicalType::TIMESTAMP)}};
		auto rows = GqlQuery(connection, "SELECT schema_name, created_at FROM gql_internal.schemas");
		for (idx_t row = 0; row < rows->RowCount(); row++) {
			schemas.emplace_back(rows->GetValue(0, row).GetValue<string>(), rows->GetValue(1, row));
		}
		std::sort(schemas.begin(), schemas.end(),
		          [](const std::pair<string, Value> &left, const std::pair<string, Value> &right) {
			          return left.first < right.first;
		          });
		unordered_map<string, uint64_t> graph_counts;
		unordered_map<string, uint64_t> type_counts;
		auto graphs = GqlQuery(connection, "SELECT graph_name FROM gql_internal.graphs");
		for (idx_t row = 0; row < graphs->RowCount(); row++) {
			graph_counts[CatalogObjectSchema(graphs->GetValue(0, row).GetValue<string>())]++;
		}
		auto types = GqlQuery(connection, "SELECT graph_type_name FROM gql_internal.graph_types");
		for (idx_t row = 0; row < types->RowCount(); row++) {
			type_counts[CatalogObjectSchema(types->GetValue(0, row).GetValue<string>())]++;
		}
		for (auto &schema : schemas) {
			state.rows.push_back({Value(schema.first), Value::UBIGINT(graph_counts[schema.first]),
			                      Value::UBIGINT(type_counts[schema.first]), schema.second});
		}
		state.initialized = true;
	}
	EmitCatalogRows(state, output);
}

static unique_ptr<FunctionData> GraphTypesBind(ClientContext &, TableFunctionBindInput &,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"graph_type_name", "schema_name", "node_type_count", "edge_type_count",
	         "graph_count",     "definition",  "created_at"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::UBIGINT,  LogicalType::UBIGINT,
	                LogicalType::UBIGINT, LogicalType::VARCHAR, LogicalType::TIMESTAMP};
	return nullptr;
}

static void GraphTypesFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CatalogRowsState>();
	if (!state.initialized) {
		Connection connection(*context.db);
		GqlEnsureStorage(connection);
		auto types = GqlQuery(connection, "SELECT graph_type_id, graph_type_name, created_at FROM "
		                                  "gql_internal.graph_types ORDER BY graph_type_name");
		for (idx_t row = 0; row < types->RowCount(); row++) {
			auto graph_type_id = types->GetValue(0, row).GetValue<uint64_t>();
			auto name = types->GetValue(1, row).GetValue<string>();
			auto elements = LoadSchemaElements(connection, true, graph_type_id);
			uint64_t nodes = 0;
			for (const auto &element : elements) {
				nodes += element.kind == "NODE";
			}
			state.rows.push_back({Value(name), Value(CatalogObjectSchema(name)), Value::UBIGINT(nodes),
			                      Value::UBIGINT(elements.size() - nodes),
			                      Value::UBIGINT(GraphTypeDependents(connection, graph_type_id).size()),
			                      Value(RenderGraphTypeDefinition(elements)), types->GetValue(2, row)});
		}
		state.initialized = true;
	}
	EmitCatalogRows(state, output);
}

static TableFunction SingleRowCommand(const char *name, vector<LogicalType> arguments, table_function_t function,
                                      table_function_bind_t bind) {
	TableFunction result(name, std::move(arguments), function);
	result.bind = bind;
	result.init_global = SingleRowInit;
	return result;
}

TableFunction GqlCreateSchemaFunction() {
	return SingleRowCommand("gql_create_schema", {LogicalType::VARCHAR, LogicalType::BOOLEAN}, CreateSchema,
	                        SchemaCommandBind);
}

TableFunction GqlDropSchemaFunction() {
	return SingleRowCommand("gql_drop_schema", {LogicalType::VARCHAR, LogicalType::BOOLEAN}, DropSchema,
	                        SchemaCommandBind);
}

TableFunction GqlSetSchemaFunction() {
	return SingleRowCommand("gql_set_schema", {LogicalType::VARCHAR}, SetSchema, SchemaCommandBind);
}

TableFunction GqlResetSchemaFunction() {
	return SingleRowCommand("gql_reset_schema", {}, ResetSchema, SchemaCommandBind);
}

TableFunction GqlResetSessionFunction() {
	return SingleRowCommand("gql_reset_session", {}, ResetSession, SchemaCommandBind);
}

TableFunction GqlCreateGraphTypeFunction() {
	auto strings = LogicalType::LIST(LogicalType::VARCHAR);
	auto indices = LogicalType::LIST(LogicalType::UBIGINT);
	return SingleRowCommand("gql_create_graph_type",
	                        {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::VARCHAR,
	                         LogicalType::VARCHAR, strings, strings, strings, strings, strings, strings, indices,
	                         strings, indices, strings, strings, LogicalType::LIST(LogicalType::BOOLEAN), indices,
	                         strings},
	                        CreateGraphType, CreateGraphTypeBind);
}

static unique_ptr<FunctionData> GraphTypeCommandBind(ClientContext &context, TableFunctionBindInput &input,
                                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = CommandBind(context, input, return_types, names);
	names = {"success", "graph_type_name"};
	return result;
}

TableFunction GqlDropGraphTypeFunction() {
	return SingleRowCommand("gql_drop_graph_type", {LogicalType::VARCHAR, LogicalType::BOOLEAN}, DropGraphType,
	                        GraphTypeCommandBind);
}

TableFunction GqlSetSessionValueFunction() {
	return SingleRowCommand("gql_set_session_value", {LogicalType::VARCHAR, LogicalType::ANY, LogicalType::BOOLEAN},
	                        SetSessionValue, SessionValueBind);
}

TableFunction GqlResetSessionParametersFunction() {
	return SingleRowCommand("gql_reset_session_parameters", {LogicalType::VARCHAR}, ResetParameters,
	                        ResetParametersBind);
}

TableFunction GqlFocusGraphFunction() {
	return SingleRowCommand("gql_focus_graph", {LogicalType::VARCHAR, LogicalType::UBIGINT}, FocusGraph,
	                        FocusGraphBind);
}

TableFunction GqlSchemasFunction() {
	TableFunction function("gql_schemas", {}, SchemasFunction);
	function.bind = SchemasBind;
	function.init_global = CatalogRowsInit;
	return function;
}

TableFunction GqlGraphTypesFunction() {
	TableFunction function("gql_graph_types", {}, GraphTypesFunction);
	function.bind = GraphTypesBind;
	function.init_global = CatalogRowsInit;
	return function;
}

TableFunction GqlCreateGraphFunction() {
	TableFunction function("gql_create_graph",
	                       {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::BOOLEAN,
	                        LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::UBIGINT), LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::UBIGINT), LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::BOOLEAN)},
	                       CreateGraph);
	for (const auto &type : vector<LogicalType> {
	         LogicalType::BOOLEAN, LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	         LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	         LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	         LogicalType::LIST(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR),
	         LogicalType::LIST(LogicalType::UBIGINT), LogicalType::LIST(LogicalType::VARCHAR),
	         LogicalType::LIST(LogicalType::VARCHAR), LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN,
	         // OR REPLACE, schema source, its name, AS COPY OF graph, and key labels.
	         LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::LIST(LogicalType::UBIGINT), LogicalType::LIST(LogicalType::VARCHAR)}) {
		function.GetSignature().AddParameter(type);
	}
	function.bind = CreateGraphBind;
	function.init_global = SingleRowInit;
	return function;
}

TableFunction GqlDropGraphFunction() {
	TableFunction function("gql_drop_graph", {LogicalType::VARCHAR, LogicalType::BOOLEAN}, DropGraph);
	function.bind = CommandBind;
	function.init_global = SingleRowInit;
	return function;
}

TableFunction GqlSetGraphFunction() {
	TableFunction function("gql_set_graph", {LogicalType::VARCHAR}, SetGraph);
	function.bind = SetGraphBind;
	function.init_global = SingleRowInit;
	return function;
}

TableFunction GqlResetGraphFunction() {
	TableFunction function("gql_reset_graph", {}, ResetGraph);
	function.bind = ResetGraphBind;
	function.init_global = SingleRowInit;
	return function;
}

TableFunction GqlGraphsFunction() {
	TableFunction function("gql_graphs", {}, GraphsFunction);
	function.bind = GraphsBind;
	function.init_global = GraphsInit;
	return function;
}

TableFunction GqlCreatePropertyIndexFunction() {
	TableFunction function("gql_create_property_index", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                       CreatePropertyIndex);
	function.bind = PropertyIndexBind;
	function.init_global = SingleRowInit;
	return function;
}

TableFunction GqlDropPropertyIndexFunction() {
	TableFunction function("gql_drop_property_index", {LogicalType::VARCHAR, LogicalType::VARCHAR}, DropPropertyIndex);
	function.bind = PropertyIndexBind;
	function.init_global = SingleRowInit;
	return function;
}

TableFunction GqlPropertyIndexesFunction() {
	TableFunction function("gql_property_indexes", {}, PropertyIndexesFunction);
	function.bind = PropertyIndexesBind;
	function.init_global = PropertyIndexesInit;
	return function;
}

TableFunction GqlMutationControlFunction() {
	TableFunction function("gql_mutation_control", {LogicalType::VARCHAR, LogicalType::BOOLEAN}, MutationControl);
	function.bind = MutationControlBind;
	function.init_global = SingleRowInit;
	return function;
}

uint64_t GqlPartitionSlabSize(uint64_t row_count) {
	// Compact headroom slab: >= 2x initial rows and >= 16384, rounded to power-of-2.
	// Keeps small partitions within USMALLINT (< 65536) and multi-partition unions within UINTEGER (< 2^32)
	// so live appends preserve disjoint ranges, PerfectHashJoin, and ids_match_rowids without widening keys.
	const uint64_t target = MaxValue<uint64_t>(row_count * 2, uint64_t(16384));
	uint64_t slab = 16384;
	while (slab < target && slab < (uint64_t(1) << 31)) {
		slab <<= 1;
	}
	return MaxValue<uint64_t>(slab, row_count + 16384);
}

void GqlCreatePartitionSequence(Connection &connection, const string &table_name, uint64_t start_id, uint64_t max_id) {
	auto seq_name = GqlQuoteIdentifier(table_name + "_seq");
	GqlQuery(connection, "DROP SEQUENCE IF EXISTS gql_internal." + seq_name);
	if (start_id <= max_id) {
		GqlQuery(connection, "CREATE SEQUENCE gql_internal." + seq_name + " START " + to_string(start_id) +
		                         " MINVALUE " + to_string(start_id) + " MAXVALUE " + to_string(max_id) + " NO CYCLE");
	}
}

static void NextPartitionIdExecute(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	UnifiedVectorFormat part_fmt;
	UnifiedVectorFormat fallback_fmt;
	args.data[0].ToUnifiedFormat(args.size(), part_fmt);
	args.data[1].ToUnifiedFormat(args.size(), fallback_fmt);
	const auto part_strs = UnifiedVectorFormat::GetData<string_t>(part_fmt);
	const auto fallback_strs = UnifiedVectorFormat::GetData<string_t>(fallback_fmt);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto out = FlatVector::GetDataMutable<uint64_t>(result);

	string cached_part_name;
	optional_ptr<SequenceCatalogEntry> cached_part_seq;
	string cached_fb_name;
	optional_ptr<SequenceCatalogEntry> cached_fb_seq;

	auto lookup_seq = [&](const string &seq_name) -> optional_ptr<SequenceCatalogEntry> {
		auto &catalog = Catalog::GetCatalog(context, Identifier(INVALID_CATALOG));
		auto entry = catalog.GetEntry(context, CatalogType::SEQUENCE_ENTRY, Identifier("gql_internal"),
		                              Identifier(seq_name), OnEntryNotFound::RETURN_NULL);
		if (!entry) {
			return nullptr;
		}
		return &entry->Cast<SequenceCatalogEntry>();
	};

	for (idx_t row = 0; row < args.size(); row++) {
		const auto p_idx = part_fmt.sel->get_index(row);
		const auto f_idx = fallback_fmt.sel->get_index(row);
		auto p_name = part_strs[p_idx].GetString();
		auto f_name = fallback_strs[f_idx].GetString();
		if (p_name != cached_part_name) {
			cached_part_name = p_name;
			cached_part_seq = lookup_seq(p_name);
		}
		bool allocated = false;
		if (cached_part_seq) {
			auto &tx = DuckTransaction::Get(context, cached_part_seq->catalog);
			try {
				out[row] = NumericCast<uint64_t>(cached_part_seq->NextValue(tx));
				allocated = true;
			} catch (const SequenceException &) {
				// Partition headroom slab exhausted; fall back to global high-water sequence.
				cached_part_seq = nullptr;
			}
		}
		if (!allocated) {
			if (f_name != cached_fb_name) {
				cached_fb_name = f_name;
				cached_fb_seq = lookup_seq(f_name);
			}
			if (!cached_fb_seq) {
				throw CatalogException("GQL ID sequence 'gql_internal.%s' does not exist", f_name);
			}
			auto &tx = DuckTransaction::Get(context, cached_fb_seq->catalog);
			out[row] = NumericCast<uint64_t>(cached_fb_seq->NextValue(tx));
		}
	}
}

ScalarFunction GqlNextPartitionIdFunction() {
	ScalarFunction fn("gql_next_partition_id", {LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::UBIGINT,
	                  NextPartitionIdExecute);
	fn.SetVolatile();
	return fn;
}

struct CompactGraphBindData : TableFunctionData {
	string graph_name;
};

static unique_ptr<FunctionData> CompactGraphBind(ClientContext &, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<CompactGraphBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	names = {"graph_name", "vertices_compacted", "edges_compacted", "csr_rebuilt"};
	return_types = {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::BOOLEAN};
	return std::move(result);
}

static void CompactGraphExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	state.done = true;
	const auto &graph_name = data_p.bind_data->Cast<CompactGraphBindData>().graph_name;
	GqlTableGraphBinding binding;
	if (!GqlTryLoadTableGraph(context, graph_name, binding)) {
		throw InvalidInputException("Graph '%s' does not exist or has no table storage", graph_name);
	}
	if (!binding.vertex.IsPartitionedManaged() || !binding.edge.IsPartitionedManaged()) {
		throw InvalidInputException("gql_compact_graph currently supports partitioned managed graphs");
	}

	Connection connection(*context.db);
	// Check whether any vertex partition is non-contiguous or overlapping; only remap vertex IDs if needed.
	bool need_vertex_remap = false;
	struct VInfo {
		const GqlManagedPartition *part;
		uint64_t count = 0;
		uint64_t min_id = 0;
		uint64_t max_id = 0;
		bool contiguous = true;
	};
	vector<VInfo> vinfos;
	vinfos.reserve(binding.vertex.managed_partitions.size());
	uint64_t total_vertices = 0;
	for (const auto &vp : binding.vertex.managed_partitions) {
		auto qual = GqlQuoteIdentifier(vp.schema_name) + "." + GqlQuoteIdentifier(vp.table_name);
		auto key = GqlQuoteIdentifier(vp.key_column);
		auto r =
		    GqlQuery(connection, "SELECT count(*)::UBIGINT, coalesce(min(" + key +
		                             "), 0)::UBIGINT, "
		                             "coalesce(max(" +
		                             key +
		                             "), 0)::UBIGINT, "
		                             "coalesce(bool_and(" +
		                             key +
		                             "::UBIGINT = min_id + rowid::UBIGINT), true) "
		                             "FROM (SELECT " +
		                             key + ", rowid, min(" + key + "::UBIGINT) OVER () AS min_id FROM " + qual + ")");
		VInfo info;
		info.part = &vp;
		info.count = r->GetValue(0, 0).GetValue<uint64_t>();
		info.min_id = r->GetValue(1, 0).GetValue<uint64_t>();
		info.max_id = r->GetValue(2, 0).GetValue<uint64_t>();
		info.contiguous =
		    info.count == 0 || (r->GetValue(3, 0).GetValue<bool>() && info.max_id - info.min_id + 1 == info.count);
		total_vertices += info.count;
		if (!info.contiguous) {
			need_vertex_remap = true;
		}
		vinfos.push_back(info);
	}
	// Check pairwise disjointness of non-empty vertex partitions.
	vector<pair<uint64_t, uint64_t>> ranges;
	for (const auto &vi : vinfos) {
		if (vi.count > 0) {
			ranges.emplace_back(vi.min_id, vi.max_id);
		}
	}
	std::sort(ranges.begin(), ranges.end());
	for (idx_t i = 1; i < ranges.size(); i++) {
		if (ranges[i].first <= ranges[i - 1].second) {
			need_vertex_remap = true;
			break;
		}
	}

	// Collect existing property indexes on this graph so we can recreate them after rewriting tables.
	auto idx_rows = GqlQuery(
	    connection, "SELECT DISTINCT gpi.property_name FROM gql_internal.graph_property_indexes gpi "
	                "JOIN gql_internal.graph_element_tables get ON gpi.element_table_id = get.element_table_id "
	                "WHERE get.graph_id = " +
	                    to_string(binding.graph_id));
	vector<string> indexed_props;
	for (idx_t row = 0; row < idx_rows->RowCount(); row++) {
		indexed_props.push_back(idx_rows->GetValue(0, row).GetValue<string>());
	}

	// Drop existing property indexes cleanly before rewriting partition tables.
	for (const auto &prop : indexed_props) {
		GqlQuery(connection,
		         "CALL gql_drop_property_index(" + GqlQuoteLiteral(graph_name) + ", " + GqlQuoteLiteral(prop) + ")");
	}

	uint64_t next_v_slab = 1;
	if (need_vertex_remap) {
		GqlQuery(connection, "CREATE TEMP TABLE gql_compact_vmap (__old_id UBIGINT, __new_id UBIGINT)");
		for (const auto &vi : vinfos) {
			const auto &vp = *vi.part;
			const auto slab_start = next_v_slab;
			const auto slab_size = GqlPartitionSlabSize(vi.count);
			const auto slab_end = slab_start + slab_size - 1;
			next_v_slab = slab_end + 1;
			auto qual = GqlQuoteIdentifier(vp.schema_name) + "." + GqlQuoteIdentifier(vp.table_name);
			auto tmp = GqlQuoteIdentifier(vp.schema_name) + "." + GqlQuoteIdentifier(vp.table_name + "__compact_tmp");
			auto key = GqlQuoteIdentifier(vp.key_column);
			string prop_cols;
			for (const auto &entry : vp.property_columns) {
				prop_cols += ", t." + GqlQuoteIdentifier(entry.second);
			}
			GqlQuery(connection, "CREATE TEMP TABLE gql_compact_vpart AS SELECT t." + key + " AS __old_id, (" +
			                         to_string(slab_start - 1) + "::UBIGINT + row_number() OVER (ORDER BY t." + key +
			                         ")::UBIGINT) AS __new_id FROM " + qual + " t");
			GqlQuery(connection, "INSERT INTO gql_compact_vmap SELECT __old_id, __new_id FROM gql_compact_vpart");
			GqlQuery(connection, "CREATE TABLE " + tmp + " AS SELECT m.__new_id AS " + key + prop_cols +
			                         " FROM gql_compact_vpart m JOIN " + qual + " t ON m.__old_id = t." + key +
			                         " ORDER BY m.__new_id");
			GqlQuery(connection, "DROP TABLE " + qual);
			GqlQuery(connection, "ALTER TABLE " + tmp + " RENAME TO " + GqlQuoteIdentifier(vp.table_name));
			GqlQuery(connection, "DROP TABLE gql_compact_vpart");
			GqlCreatePartitionSequence(connection, vp.table_name, slab_start + vi.count, slab_end);
		}
		GqlQuery(connection, "DROP SEQUENCE IF EXISTS gql_internal." +
		                         GqlQuoteIdentifier("graph_" + to_string(binding.graph_id) + "_vertex_id_seq"));
		GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
		                         GqlQuoteIdentifier("graph_" + to_string(binding.graph_id) + "_vertex_id_seq") +
		                         " START " + to_string(next_v_slab));
	}

	uint64_t total_edges = 0;
	uint64_t next_e_slab = 1;
	for (const auto &ep : binding.edge.managed_partitions) {
		auto qual = GqlQuoteIdentifier(ep.schema_name) + "." + GqlQuoteIdentifier(ep.table_name);
		auto tmp = GqlQuoteIdentifier(ep.schema_name) + "." + GqlQuoteIdentifier(ep.table_name + "__compact_tmp");
		auto key = GqlQuoteIdentifier(ep.key_column);
		auto src = GqlQuoteIdentifier(ep.source_column);
		auto dst = GqlQuoteIdentifier(ep.target_column);
		auto stats = GqlQuery(connection, "SELECT count(*)::UBIGINT, approx_count_distinct(" + src +
		                                      ")::UBIGINT, approx_count_distinct(" + dst + ")::UBIGINT FROM " + qual);
		const auto cnt = stats->GetValue(0, 0).GetValue<uint64_t>();
		const auto d_src = stats->GetValue(1, 0).GetValue<uint64_t>();
		const auto d_dst = stats->GetValue(2, 0).GetValue<uint64_t>();
		total_edges += cnt;
		const auto slab_start = next_e_slab;
		const auto slab_size = GqlPartitionSlabSize(cnt);
		const auto slab_end = slab_start + slab_size - 1;
		next_e_slab = slab_end + 1;
		const bool sort_target_first = d_dst > d_src * 2;
		const string sort_expr = sort_target_first ? "sub." + dst + ", sub." + src : "sub." + src + ", sub." + dst;
		string prop_cols;
		string raw_prop_cols;
		for (const auto &entry : ep.property_columns) {
			prop_cols += ", sub." + GqlQuoteIdentifier(entry.second);
			raw_prop_cols += ", e." + GqlQuoteIdentifier(entry.second);
		}
		string sub_sql;
		if (need_vertex_remap) {
			sub_sql = "SELECT ms.__new_id AS " + src + ", mt.__new_id AS " + dst + raw_prop_cols + " FROM " + qual +
			          " e JOIN gql_compact_vmap ms ON e." + src +
			          " = ms.__old_id "
			          "JOIN gql_compact_vmap mt ON e." +
			          dst + " = mt.__old_id";
		} else {
			sub_sql = "SELECT e." + src + ", e." + dst + raw_prop_cols + " FROM " + qual + " e";
		}
		GqlQuery(connection, "CREATE TABLE " + tmp + " AS SELECT (" + to_string(slab_start - 1) +
		                         "::UBIGINT + row_number() OVER (ORDER BY " + sort_expr + ")::UBIGINT) AS " + key +
		                         ", sub." + src + ", sub." + dst + prop_cols + " FROM (" + sub_sql + ") sub ORDER BY " +
		                         key);
		GqlQuery(connection, "DROP TABLE " + qual);
		GqlQuery(connection, "ALTER TABLE " + tmp + " RENAME TO " + GqlQuoteIdentifier(ep.table_name));
		GqlCreatePartitionSequence(connection, ep.table_name, slab_start + cnt, slab_end);
	}
	if (binding.vertex.has_dynamic_labels) {
		const auto gid = to_string(binding.graph_id);
		if (need_vertex_remap) {
			GqlQuery(connection, "CREATE TEMP TABLE gql_compact_dynlabels AS "
			                     "SELECT dl.graph_id, m.__new_id AS vertex_id, dl.label, dl.op "
			                     "FROM gql_internal.graph_dynamic_labels dl "
			                     "JOIN gql_compact_vmap m ON dl.vertex_id = m.__old_id "
			                     "WHERE dl.graph_id = " +
			                         gid);
			GqlQuery(connection, "DELETE FROM gql_internal.graph_dynamic_labels WHERE graph_id = " + gid);
			GqlQuery(connection, "INSERT INTO gql_internal.graph_dynamic_labels SELECT * FROM gql_compact_dynlabels");
			GqlQuery(connection, "DROP TABLE gql_compact_dynlabels");
		}
		// Prune redundant no-op label deltas (adding an already-static label or removing a non-static label).
		for (const auto &vp : binding.vertex.managed_partitions) {
			auto qual = GqlQuoteIdentifier(vp.schema_name) + "." + GqlQuoteIdentifier(vp.table_name);
			auto key = GqlQuoteIdentifier(vp.key_column);
			string static_list = "[";
			for (idx_t l = 0; l < vp.static_labels.size(); l++) {
				if (l > 0) {
					static_list += ", ";
				}
				static_list += GqlQuoteLiteral(vp.static_labels[l]);
			}
			static_list += "]::VARCHAR[]";
			GqlQuery(connection, "DELETE FROM gql_internal.graph_dynamic_labels WHERE graph_id = " + gid +
			                         " AND vertex_id IN ("
			                         "SELECT " +
			                         key + " FROM " + qual + ") AND ((op = 1 AND list_contains(" + static_list +
			                         ", label)) OR (op = 0 AND NOT list_contains(" + static_list + ", label)))");
		}
	}
	if (need_vertex_remap) {
		GqlQuery(connection, "DROP TABLE IF EXISTS gql_compact_vmap");
	}
	GqlQuery(connection, "DROP SEQUENCE IF EXISTS gql_internal." +
	                         GqlQuoteIdentifier("graph_" + to_string(binding.graph_id) + "_edge_id_seq"));
	GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
	                         GqlQuoteIdentifier("graph_" + to_string(binding.graph_id) + "_edge_id_seq") + " START " +
	                         to_string(next_e_slab));

	// Recreate property indexes and ANALYZE all compacted tables.
	for (const auto &prop : indexed_props) {
		GqlQuery(connection,
		         "CALL gql_create_property_index(" + GqlQuoteLiteral(graph_name) + ", " + GqlQuoteLiteral(prop) + ")");
	}
	for (const auto &vp : binding.vertex.managed_partitions) {
		GqlQuery(connection, "ANALYZE " + GqlQuoteIdentifier(vp.schema_name) + "." + GqlQuoteIdentifier(vp.table_name));
	}
	for (const auto &ep : binding.edge.managed_partitions) {
		GqlQuery(connection, "ANALYZE " + GqlQuoteIdentifier(ep.schema_name) + "." + GqlQuoteIdentifier(ep.table_name));
	}
	GqlQuery(connection, "UPDATE gql_internal.graphs SET graph_version = graph_version + 1 WHERE graph_id = " +
	                         to_string(binding.graph_id));
	GqlInvalidateTableGraphCache(context);

	// Rebuild persisted CSR snapshot if one existed for this graph.
	bool csr_rebuilt = false;
	auto has_csr = GqlQuery(connection, "SELECT count(*) FROM gql_internal.csr_snapshots WHERE graph_id = " +
	                                        to_string(binding.graph_id));
	if (has_csr->RowCount() == 1 && has_csr->GetValue(0, 0).GetValue<int64_t>() > 0) {
		GqlQuery(connection, "CALL gql_build_csr(" + GqlQuoteLiteral(graph_name) + ")");
		csr_rebuilt = true;
	}

	output.data[0].SetValue(0, Value(graph_name));
	output.data[1].SetValue(0, Value::UBIGINT(total_vertices));
	output.data[2].SetValue(0, Value::UBIGINT(total_edges));
	output.data[3].SetValue(0, Value::BOOLEAN(csr_rebuilt));
	output.SetChildCardinality(1);
}

TableFunction GqlCompactGraphFunction() {
	TableFunction function("gql_compact_graph", {LogicalType::VARCHAR}, CompactGraphExecute);
	function.bind = CompactGraphBind;
	function.init_global = SingleRowInit;
	return function;
}

struct PublishCatalogBindData : TableFunctionData {
	string graph_name;
	string target_catalog;
};

static unique_ptr<FunctionData> PublishCatalogBind(ClientContext &, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("gql_publish_graph_catalog requires (graph_name, target_catalog)");
	}
	auto result = make_uniq<PublishCatalogBindData>();
	result->graph_name = input.inputs[0].GetValue<string>();
	result->target_catalog = input.inputs[1].GetValue<string>();
	names = {"graph_name", "target_catalog", "element_tables_published"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::UBIGINT};
	return std::move(result);
}

static void EnsureSharedCatalogTables(Connection &connection, const string &target_catalog) {
	auto qcat = GqlQuoteIdentifier(target_catalog);
	GqlQuery(connection, "CREATE SCHEMA IF NOT EXISTS " + qcat + ".__duckgql");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS " + qcat +
	                         ".__duckgql.graph_definitions ("
	                         "graph_name VARCHAR, "
	                         "storage_mode VARCHAR, "
	                         "schema_kind VARCHAR, "
	                         "is_typed BOOLEAN, "
	                         "source_kind VARCHAR, "
	                         "source_catalog VARCHAR, "
	                         "snapshot_policy VARCHAR, "
	                         "access_mode VARCHAR, "
	                         "schema_fingerprint VARCHAR)");
	GqlQuery(connection, "CREATE TABLE IF NOT EXISTS " + qcat +
	                         ".__duckgql.graph_element_mappings ("
	                         "graph_name VARCHAR, "
	                         "element_kind VARCHAR, "
	                         "catalog_name VARCHAR, "
	                         "schema_name VARCHAR, "
	                         "table_name VARCHAR, "
	                         "key_column VARCHAR, "
	                         "ownership VARCHAR, "
	                         "access_mode VARCHAR, "
	                         "static_labels VARCHAR[], "
	                         "label_column VARCHAR, "
	                         "label_is_list BOOLEAN, "
	                         "source_column VARCHAR, "
	                         "target_column VARCHAR, "
	                         "property_names VARCHAR[], "
	                         "property_columns VARCHAR[])");
}

static void PublishCatalogExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SingleRowState>();
	if (state.done) {
		return;
	}
	state.done = true;
	auto &data = input.bind_data->Cast<PublishCatalogBindData>();
	GqlTableGraphBinding binding;
	if (!GqlTryLoadTableGraph(context, data.graph_name, binding)) {
		throw InvalidInputException("Graph '%s' does not exist or has no table storage", data.graph_name);
	}
	Connection connection(*context.db);
	EnsureSharedCatalogTables(connection, data.target_catalog);
	auto qcat = GqlQuoteIdentifier(data.target_catalog);
	auto qname = GqlQuoteLiteral(data.graph_name);

	auto schema_row = GqlQuery(connection, "SELECT coalesce(gs.storage_mode, 'TABLE_BACKED'), "
	                                       "coalesce(sc.schema_kind, 'ANY'), coalesce(sc.is_typed, false), "
	                                       "coalesce(src.schema_fingerprint, '') "
	                                       "FROM gql_internal.graphs g "
	                                       "LEFT JOIN gql_internal.graph_storage gs USING (graph_id) "
	                                       "LEFT JOIN gql_internal.graph_schemas sc USING (graph_id) "
	                                       "LEFT JOIN gql_internal.graph_sources src USING (graph_id) "
	                                       "WHERE g.graph_id = " +
	                                           to_string(binding.graph_id));
	const string storage_mode =
	    schema_row->RowCount() > 0 ? schema_row->GetValue(0, 0).GetValue<string>() : "TABLE_BACKED";
	const string schema_kind = schema_row->RowCount() > 0 ? schema_row->GetValue(1, 0).GetValue<string>() : "ANY";
	const bool is_typed = schema_row->RowCount() > 0 ? schema_row->GetValue(2, 0).GetValue<bool>() : false;
	const string schema_fingerprint = schema_row->RowCount() > 0 ? schema_row->GetValue(3, 0).GetValue<string>() : "";

	auto format_str_list = [](const vector<string> &items) {
		string s = "[";
		for (idx_t i = 0; i < items.size(); i++) {
			if (i > 0) {
				s += ", ";
			}
			s += GqlQuoteLiteral(items[i]);
		}
		s += "]::VARCHAR[]";
		return s;
	};

	GqlQuery(connection, "DELETE FROM " + qcat + ".__duckgql.graph_element_mappings WHERE graph_name = " + qname);
	GqlQuery(connection, "DELETE FROM " + qcat + ".__duckgql.graph_definitions WHERE graph_name = " + qname);
	GqlQuery(connection, "INSERT INTO " + qcat + ".__duckgql.graph_definitions VALUES (" + qname + ", " +
	                         GqlQuoteLiteral(storage_mode) + ", " + GqlQuoteLiteral(schema_kind) + ", " +
	                         (is_typed ? "true" : "false") + ", " + GqlQuoteLiteral(binding.source_kind) + ", " +
	                         GqlQuoteLiteral(binding.source_catalog) + ", " + GqlQuoteLiteral(binding.snapshot_policy) +
	                         ", " + GqlQuoteLiteral(binding.access_mode) + ", " + GqlQuoteLiteral(schema_fingerprint) +
	                         ")");

	uint64_t published_tables = 0;
	auto insert_mapping = [&](const char *kind, const string &cat, const string &sch, const string &tbl,
	                          const string &key_col, const string &ownership, const string &access,
	                          const vector<string> &static_labels, const string &label_col, bool label_is_list,
	                          const string &src_col, const string &dst_col,
	                          const unordered_map<string, string> &props) {
		vector<string> pnames, pcols;
		for (const auto &entry : props) {
			pnames.push_back(entry.first);
			pcols.push_back(entry.second);
		}
		GqlQuery(connection, "INSERT INTO " + qcat + ".__duckgql.graph_element_mappings VALUES (" + qname + ", " +
		                         GqlQuoteLiteral(kind) + ", " + GqlQuoteLiteral(cat) + ", " + GqlQuoteLiteral(sch) +
		                         ", " + GqlQuoteLiteral(tbl) + ", " + GqlQuoteLiteral(key_col) + ", " +
		                         GqlQuoteLiteral(ownership) + ", " + GqlQuoteLiteral(access) + ", " +
		                         format_str_list(static_labels) + ", " + GqlQuoteLiteral(label_col) + ", " +
		                         (label_is_list ? "true" : "false") + ", " + GqlQuoteLiteral(src_col) + ", " +
		                         GqlQuoteLiteral(dst_col) + ", " + format_str_list(pnames) + ", " +
		                         format_str_list(pcols) + ")");
		published_tables++;
	};

	auto publish_element = [&](const char *kind, const GqlElementTableBinding &elem, bool is_edge) {
		if (!elem.referenced_sources.empty()) {
			for (const auto &rs : elem.referenced_sources) {
				insert_mapping(kind, rs.catalog_name, rs.schema_name, rs.table_name, rs.key_column, elem.ownership,
				               binding.access_mode.empty() ? "READ_ONLY" : binding.access_mode, rs.labels, "", false,
				               rs.source_column, rs.target_column, rs.property_columns);
			}
		} else if (elem.IsPartitionedManaged()) {
			for (const auto &mp : elem.managed_partitions) {
				insert_mapping(kind, mp.catalog_name, mp.schema_name, mp.table_name, mp.key_column, elem.ownership,
				               "READ_WRITE", mp.static_labels, "", false, mp.source_column, mp.target_column,
				               mp.property_columns);
			}
		} else {
			insert_mapping(kind, elem.catalog_name, elem.schema_name, elem.table_name, elem.key_column, elem.ownership,
			               "READ_WRITE", elem.static_labels, elem.label_column, elem.label_is_list,
			               is_edge ? binding.edge_source_column : "", is_edge ? binding.edge_target_column : "",
			               elem.property_columns);
		}
	};
	publish_element("VERTEX", binding.vertex, false);
	publish_element("EDGE", binding.edge, true);

	output.data[0].SetValue(0, Value(data.graph_name));
	output.data[1].SetValue(0, Value(data.target_catalog));
	output.data[2].SetValue(0, Value::UBIGINT(published_tables));
	output.SetCardinality(1);
}

TableFunction GqlPublishGraphCatalogFunction() {
	TableFunction function("gql_publish_graph_catalog", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                       PublishCatalogExecute, PublishCatalogBind, SingleRowInit);
	return function;
}

struct SyncCatalogBindData : TableFunctionData {
	string source_catalog;
};

struct SyncCatalogState : GlobalTableFunctionState {
	vector<pair<string, string>> rows;
	idx_t offset = 0;
};

static unique_ptr<FunctionData> SyncCatalogBind(ClientContext &, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 1 || input.inputs[0].IsNull()) {
		throw BinderException("gql_sync_graph_catalog requires a catalog name");
	}
	auto result = make_uniq<SyncCatalogBindData>();
	result->source_catalog = input.inputs[0].GetValue<string>();
	names = {"graph_name", "status"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> SyncCatalogInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<SyncCatalogBindData>();
	auto state = make_uniq<SyncCatalogState>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	auto qcat = GqlQuoteIdentifier(data.source_catalog);
	auto defs = GqlQuery(connection, "SELECT graph_name, storage_mode, schema_kind, is_typed, source_kind, "
	                                 "source_catalog, snapshot_policy, access_mode, schema_fingerprint FROM " +
	                                     qcat + ".__duckgql.graph_definitions ORDER BY graph_name");
	for (idx_t r = 0; r < defs->RowCount(); r++) {
		const auto gname = defs->GetValue(0, r).GetValue<string>();
		uint64_t existing_id = 0;
		if (TryGetGraphId(connection, gname, existing_id)) {
			state->rows.emplace_back(gname, "already_exists");
			continue;
		}
		const auto storage_mode = defs->GetValue(1, r).GetValue<string>();
		const auto schema_kind = defs->GetValue(2, r).GetValue<string>();
		const bool is_typed = defs->GetValue(3, r).GetValue<bool>();
		const auto source_kind = defs->GetValue(4, r).IsNull() ? string() : defs->GetValue(4, r).GetValue<string>();
		const auto src_cat = defs->GetValue(5, r).IsNull() ? string() : defs->GetValue(5, r).GetValue<string>();
		const auto snap_policy = defs->GetValue(6, r).IsNull() ? string() : defs->GetValue(6, r).GetValue<string>();
		const auto access_mode = defs->GetValue(7, r).IsNull() ? string() : defs->GetValue(7, r).GetValue<string>();

		auto maps = GqlQuery(
		    connection, "SELECT element_kind, catalog_name, schema_name, table_name, key_column, ownership, "
		                "access_mode, static_labels, label_column, label_is_list, source_column, target_column, "
		                "property_names, property_columns FROM " +
		                    qcat + ".__duckgql.graph_element_mappings WHERE graph_name = " + GqlQuoteLiteral(gname));
		connection.BeginTransaction();
		try {
			auto gid = GqlQuery(connection, "INSERT INTO gql_internal.graphs (graph_name) VALUES (" +
			                                    GqlQuoteLiteral(gname) + ") RETURNING graph_id")
			               ->GetValue(0, 0)
			               .GetValue<uint64_t>();
			GqlQuery(connection, "INSERT INTO gql_internal.graph_storage (graph_id, storage_mode, schema_version, "
			                     "csr_policy) VALUES (" +
			                         to_string(gid) + ", " + GqlQuoteLiteral(storage_mode) + ", 1, 'MANUAL')");
			GqlQuery(connection, "INSERT INTO gql_internal.graph_schemas (graph_id, schema_kind, is_typed) VALUES (" +
			                         to_string(gid) + ", " + GqlQuoteLiteral(schema_kind) + ", " +
			                         (is_typed ? "true" : "false") + ")");
			vector<pair<uint64_t, string>> vertex_etids;
			struct PendingEdge {
				uint64_t etid;
				string src_col;
				string dst_col;
				string key_col;
			};
			vector<PendingEdge> pending_edges;
			for (idx_t m = 0; m < maps->RowCount(); m++) {
				const auto kind = maps->GetValue(0, m).GetValue<string>();
				const auto cat = maps->GetValue(1, m).GetValue<string>();
				const auto sch = maps->GetValue(2, m).GetValue<string>();
				const auto tbl = maps->GetValue(3, m).GetValue<string>();
				const auto key_col = maps->GetValue(4, m).GetValue<string>();
				const auto ownership = maps->GetValue(5, m).GetValue<string>();
				const auto acc = maps->GetValue(6, m).GetValue<string>();
				const auto static_labels_val = maps->GetValue(7, m);
				const auto label_col =
				    maps->GetValue(8, m).IsNull() ? string() : maps->GetValue(8, m).GetValue<string>();
				const bool label_is_list = !maps->GetValue(9, m).IsNull() && maps->GetValue(9, m).GetValue<bool>();
				const auto src_col =
				    maps->GetValue(10, m).IsNull() ? string() : maps->GetValue(10, m).GetValue<string>();
				const auto dst_col =
				    maps->GetValue(11, m).IsNull() ? string() : maps->GetValue(11, m).GetValue<string>();
				const auto pnames_val = maps->GetValue(12, m);
				const auto pcols_val = maps->GetValue(13, m);

				auto key_arr = key_col.empty() ? "[]" : "[" + GqlQuoteLiteral(key_col) + "]";
				auto etid =
				    GqlQuery(connection, "INSERT INTO gql_internal.graph_element_tables (graph_id, element_kind, "
				                         "catalog_name, schema_name, table_name, key_columns, ownership, access_mode) "
				                         "VALUES (" +
				                             to_string(gid) + ", " + GqlQuoteLiteral(kind) + ", " +
				                             GqlQuoteLiteral(cat) + ", " + GqlQuoteLiteral(sch) + ", " +
				                             GqlQuoteLiteral(tbl) + ", " + key_arr + ", " + GqlQuoteLiteral(ownership) +
				                             ", " + GqlQuoteLiteral(acc) + ") RETURNING element_table_id")
				        ->GetValue(0, 0)
				        .GetValue<uint64_t>();
				if (!label_col.empty()) {
					GqlQuery(connection, "INSERT INTO gql_internal.graph_label_mappings (element_table_id, "
					                     "mapping_kind, column_name) VALUES (" +
					                         to_string(etid) + ", " +
					                         GqlQuoteLiteral(label_is_list ? "LIST_COLUMN" : "SCALAR_COLUMN") + ", " +
					                         GqlQuoteLiteral(label_col) + ")");
				} else if (!static_labels_val.IsNull()) {
					for (const auto &lbl : ListValue::GetChildren(static_labels_val)) {
						if (!lbl.IsNull()) {
							GqlQuery(connection, "INSERT INTO gql_internal.graph_label_mappings (element_table_id, "
							                     "mapping_kind, label_name) VALUES (" +
							                         to_string(etid) + ", 'STATIC', " +
							                         GqlQuoteLiteral(lbl.GetValue<string>()) + ")");
						}
					}
				}
				if (!pnames_val.IsNull() && !pcols_val.IsNull()) {
					const auto &pnames = ListValue::GetChildren(pnames_val);
					const auto &pcols = ListValue::GetChildren(pcols_val);
					for (idx_t p = 0; p < MinValue(pnames.size(), pcols.size()); p++) {
						GqlQuery(connection,
						         "INSERT INTO gql_internal.graph_property_mappings (element_table_id, property_name, "
						         "column_name, gql_type, nullable, writable) VALUES (" +
						             to_string(etid) + ", " + GqlQuoteLiteral(pnames[p].GetValue<string>()) + ", " +
						             GqlQuoteLiteral(pcols[p].GetValue<string>()) + ", 'VARCHAR', true, " +
						             (StringUtil::CIEquals(acc, "READ_WRITE") ? "true" : "false") + ")");
					}
				}
				if (kind == "VERTEX") {
					vertex_etids.emplace_back(etid, key_col);
				} else {
					pending_edges.push_back({etid, src_col, dst_col, key_col});
				}
			}
			const uint64_t default_v_etid = vertex_etids.empty() ? 0 : vertex_etids[0].first;
			const string default_v_key =
			    (vertex_etids.empty() || vertex_etids[0].second.empty()) ? "__gql_id" : vertex_etids[0].second;
			for (const auto &pe : pending_edges) {
				if (default_v_etid > 0 && !pe.src_col.empty() && !pe.dst_col.empty()) {
					GqlQuery(connection,
					         "INSERT INTO gql_internal.graph_edge_endpoints (edge_table_id, source_vertex_table_id, "
					         "target_vertex_table_id, source_columns, target_columns, source_key_columns, "
					         "target_key_columns) VALUES (" +
					             to_string(pe.etid) + ", " + to_string(default_v_etid) + ", " +
					             to_string(default_v_etid) + ", [" + GqlQuoteLiteral(pe.src_col) + "], [" +
					             GqlQuoteLiteral(pe.dst_col) + "], [" + GqlQuoteLiteral(default_v_key) + "], [" +
					             GqlQuoteLiteral(default_v_key) + "])");
				}
			}
			if (!source_kind.empty()) {
				const auto fp = GqlBuildReferencedSchemaFingerprint(connection, gid, source_kind);
				GqlQuery(connection, "INSERT INTO gql_internal.graph_sources (graph_id, source_kind, source_catalog, "
				                     "snapshot_policy, access_mode, schema_fingerprint) VALUES (" +
				                         to_string(gid) + ", " + GqlQuoteLiteral(source_kind) + ", " +
				                         GqlQuoteLiteral(src_cat) + ", " +
				                         GqlQuoteLiteral(snap_policy.empty() ? "LIVE" : snap_policy) + ", " +
				                         GqlQuoteLiteral(access_mode.empty() ? "READ_ONLY" : access_mode) + ", " +
				                         GqlQuoteLiteral(fp) + ")");
			}
			connection.Commit();
			state->rows.emplace_back(gname, "synced");
		} catch (...) {
			if (connection.HasActiveTransaction()) {
				connection.Rollback();
			}
			throw;
		}
	}
	GqlInvalidateTableGraphCache(context);
	return std::move(state);
}

static void SyncCatalogExecute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SyncCatalogState>();
	const auto remaining = state.rows.size() - state.offset;
	const auto count = MinValue<idx_t>(remaining, STANDARD_VECTOR_SIZE);
	if (count == 0) {
		output.SetCardinality(0);
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		output.data[0].SetValue(i, Value(state.rows[state.offset + i].first));
		output.data[1].SetValue(i, Value(state.rows[state.offset + i].second));
	}
	state.offset += count;
	output.SetCardinality(count);
}

TableFunction GqlSyncGraphCatalogFunction() {
	return TableFunction("gql_sync_graph_catalog", {LogicalType::VARCHAR}, SyncCatalogExecute, SyncCatalogBind,
	                     SyncCatalogInit);
}

} // namespace duckdb
