#include "gql_catalog.hpp"

#include "gql_sql_utils.hpp"
#include "gql_storage.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/main/table_description.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/table_storage_info.hpp"

#include <algorithm>

namespace duckdb {

static string QualifiedTable(const TableDescription &table) {
	return GqlQuoteIdentifier(table.qualified_name.Catalog().GetIdentifierName()) + "." +
	       GqlQuoteIdentifier(table.qualified_name.Schema().GetIdentifierName()) + "." +
	       GqlQuoteIdentifier(table.qualified_name.Name().GetIdentifierName());
}

static unique_ptr<TableDescription> ResolveTable(Connection &connection, const string &input) {
	auto qualified = QualifiedName::Parse(input);
	if (qualified.Name().empty()) {
		throw BinderException("A registered graph table name cannot be empty");
	}
	auto catalog = qualified.Catalog();
	auto schema = qualified.Schema();
	if (catalog.empty() || schema.empty()) {
		auto defaults = GqlQuery(connection, "SELECT current_database(), current_schema()");
		if (catalog.empty()) {
			catalog = Identifier(defaults->GetValue(0, 0).GetValue<string>());
		}
		if (schema.empty()) {
			schema = Identifier(defaults->GetValue(1, 0).GetValue<string>());
		}
	}
	auto resolved = QualifiedName(catalog, schema, qualified.Name());
	auto table = connection.TableInfo(catalog, schema, qualified.Name());
	if (!table) {
		throw BinderException("Registered graph table '%s' does not exist", input);
	}
	// Store resolved names rather than relying on a future connection's search path.
	table->qualified_name = std::move(resolved);
	return table;
}

static const ColumnDefinition &ResolveColumn(const TableDescription &table, const string &requested) {
	for (const auto &column : table.columns) {
		if (StringUtil::CIEquals(column.Name().GetIdentifierName(), requested)) {
			return column;
		}
	}
	throw BinderException("Column '%s' does not exist in registered graph table %s.%s", requested,
	                      table.qualified_name.Schema().GetIdentifierName(),
	                      table.qualified_name.Name().GetIdentifierName());
}

static bool ValidateLabelColumn(const TableDescription &table, const ColumnDefinition &column, bool allow_list) {
	if (column.Type().id() == LogicalTypeId::VARCHAR) {
		return false;
	}
	if (allow_list && column.Type() == LogicalType::LIST(LogicalType::VARCHAR)) {
		return true;
	}
	throw BinderException("Graph label/type column '%s' in %s.%s must be %s, found %s",
	                      column.Name().GetIdentifierName(), table.qualified_name.Schema().GetIdentifierName(),
	                      table.qualified_name.Name().GetIdentifierName(),
	                      allow_list ? "VARCHAR or VARCHAR[]" : "VARCHAR", column.Type().ToString());
}

static void ValidateKey(Connection &connection, const TableDescription &table, const ColumnDefinition &key) {
	auto column = GqlQuoteIdentifier(key.Name().GetIdentifierName());
	auto result = GqlQuery(connection, "SELECT count(*)::UBIGINT, count(" + column + ")::UBIGINT, count(DISTINCT " +
	                                       column + ")::UBIGINT FROM " + QualifiedTable(table));
	auto rows = result->GetValue(0, 0).GetValue<uint64_t>();
	auto non_null = result->GetValue(1, 0).GetValue<uint64_t>();
	auto distinct = result->GetValue(2, 0).GetValue<uint64_t>();
	if (rows != non_null) {
		throw InvalidInputException("Registered graph key %s.%s.%s contains NULL values",
		                            table.qualified_name.Schema().GetIdentifierName(),
		                            table.qualified_name.Name().GetIdentifierName(), key.Name().GetIdentifierName());
	}
	if (rows != distinct) {
		throw InvalidInputException("Registered graph key %s.%s.%s is not unique",
		                            table.qualified_name.Schema().GetIdentifierName(),
		                            table.qualified_name.Name().GetIdentifierName(), key.Name().GetIdentifierName());
	}
}

static void ValidateEndpoint(Connection &connection, const TableDescription &edge, const ColumnDefinition &endpoint,
                             const TableDescription &vertex, const ColumnDefinition &key, const char *role) {
	auto edge_column = GqlQuoteIdentifier(endpoint.Name().GetIdentifierName());
	auto vertex_column = GqlQuoteIdentifier(key.Name().GetIdentifierName());
	auto sql = "SELECT count(*)::UBIGINT FROM " + QualifiedTable(edge) + " e LEFT JOIN " + QualifiedTable(vertex) +
	           " v ON e." + edge_column + " = v." + vertex_column + " WHERE e." + edge_column + " IS NULL OR v." +
	           vertex_column + " IS NULL";
	auto result = GqlQuery(connection, sql);
	if (result->GetValue(0, 0).GetValue<uint64_t>() != 0) {
		throw InvalidInputException("Registered graph %s endpoints contain NULL or missing vertex keys", role);
	}
}

static bool IsStructuralColumn(const string &name, const vector<string> &structural) {
	for (const auto &candidate : structural) {
		if (!candidate.empty() && StringUtil::CIEquals(name, candidate)) {
			return true;
		}
	}
	return false;
}

static void InsertProperties(Connection &connection, uint64_t element_table_id, const TableDescription &table,
                             const vector<string> &structural) {
	for (const auto &column : table.columns) {
		if (column.Generated() || IsStructuralColumn(column.Name().GetIdentifierName(), structural)) {
			continue;
		}
		GqlQuery(connection, "INSERT INTO gql_internal.graph_property_mappings "
		                     "(element_table_id, property_name, column_name, "
		                     "gql_type, nullable, writable) VALUES (" +
		                         to_string(element_table_id) + ", " +
		                         GqlQuoteLiteral(column.Name().GetIdentifierName()) + ", " +
		                         GqlQuoteLiteral(column.Name().GetIdentifierName()) + ", " +
		                         GqlQuoteLiteral(column.Type().ToString()) + ", true, " +
		                         (table.readonly ? "false" : "true") + ")");
	}
}

static uint64_t InsertElementTable(Connection &connection, uint64_t graph_id, const char *kind,
                                   const TableDescription &table, const string &key_column, const char *ownership) {
	auto key_columns = key_column.empty() ? "[]" : "[" + GqlQuoteLiteral(key_column) + "]";
	auto result =
	    GqlQuery(connection, "INSERT INTO gql_internal.graph_element_tables "
	                         "(graph_id, element_kind, catalog_name, schema_name, "
	                         "table_name, key_columns, "
	                         "ownership, access_mode) VALUES (" +
	                             to_string(graph_id) + ", " + GqlQuoteLiteral(kind) + ", " +
	                             GqlQuoteLiteral(table.qualified_name.Catalog().GetIdentifierName()) + ", " +
	                             GqlQuoteLiteral(table.qualified_name.Schema().GetIdentifierName()) + ", " +
	                             GqlQuoteLiteral(table.qualified_name.Name().GetIdentifierName()) + ", " + key_columns +
	                             ", " + GqlQuoteLiteral(ownership) + ", " +
	                             (table.readonly ? "'READ_ONLY'" : "'READ_WRITE'") + ") RETURNING element_table_id");
	return result->GetValue(0, 0).GetValue<uint64_t>();
}

static void InsertLabelMapping(Connection &connection, uint64_t element_table_id, const string &column_name,
                               bool is_list) {
	if (column_name.empty()) {
		return;
	}
	GqlQuery(connection, "INSERT INTO gql_internal.graph_label_mappings "
	                     "(element_table_id, mapping_kind, column_name) VALUES (" +
	                         to_string(element_table_id) + ", " +
	                         GqlQuoteLiteral(is_list ? "LIST_COLUMN" : "SCALAR_COLUMN") + ", " +
	                         GqlQuoteLiteral(column_name) + ")");
}

void GqlAttachManagedGraphTables(Connection &connection, const string &graph_name, const string &vertex_table,
                                 const string &vertex_key, const string &vertex_label, const string &edge_table,
                                 const string &edge_key, const string &edge_source, const string &edge_target,
                                 const string &edge_label, bool validate) {
	GqlEnsureStorage(connection);
	auto vertex = ResolveTable(connection, vertex_table);
	auto edge = ResolveTable(connection, edge_table);
	auto &resolved_vertex_key = ResolveColumn(*vertex, vertex_key);
	auto &resolved_edge_key = ResolveColumn(*edge, edge_key);
	auto &resolved_edge_source = ResolveColumn(*edge, edge_source);
	auto &resolved_edge_target = ResolveColumn(*edge, edge_target);
	auto &resolved_vertex_label = ResolveColumn(*vertex, vertex_label);
	auto &resolved_edge_label = ResolveColumn(*edge, edge_label);
	auto vertex_label_is_list = ValidateLabelColumn(*vertex, resolved_vertex_label, true);
	auto edge_label_is_list = ValidateLabelColumn(*edge, resolved_edge_label, false);
	if (resolved_edge_source.Type() != resolved_vertex_key.Type() ||
	    resolved_edge_target.Type() != resolved_vertex_key.Type()) {
		throw BinderException("Graph edge endpoint types must exactly match the vertex key type (%s)",
		                      resolved_vertex_key.Type().ToString());
	}
	if (validate) {
		ValidateKey(connection, *vertex, resolved_vertex_key);
		ValidateKey(connection, *edge, resolved_edge_key);
		ValidateEndpoint(connection, *edge, resolved_edge_source, *vertex, resolved_vertex_key, "source");
		ValidateEndpoint(connection, *edge, resolved_edge_target, *vertex, resolved_vertex_key, "destination");
	}

	auto graph = GqlQuery(connection, "SELECT g.graph_id, coalesce(gs.storage_mode, 'EMPTY'), "
	                                  "(SELECT count(*) FROM gql_internal.graph_element_tables et WHERE et.graph_id = "
	                                  "g.graph_id) FROM gql_internal.graphs g LEFT JOIN "
	                                  "gql_internal.graph_storage gs USING (graph_id) WHERE g.graph_name = " +
	                                      GqlQuoteLiteral(graph_name));
	if (graph->RowCount() == 0) {
		throw InvalidInputException("Graph '%s' does not exist; create it before COPY GRAPH", graph_name);
	}
	auto graph_id = graph->GetValue(0, 0).GetValue<uint64_t>();
	auto storage_mode = graph->GetValue(1, 0).GetValue<string>();
	auto element_tables = graph->GetValue(2, 0).GetValue<int64_t>();
	if (storage_mode == "TABLE_BACKED" || element_tables != 0) {
		throw InvalidInputException("Graph '%s' already has native table storage", graph_name);
	}
	if (storage_mode != "EMPTY") {
		throw InvalidInputException("Graph '%s' uses unsupported legacy storage mode '%s'; recreate and reload it with "
		                            "COPY GRAPH",
		                            graph_name, storage_mode);
	}

	auto vertex_id = InsertElementTable(connection, graph_id, "VERTEX", *vertex,
	                                    resolved_vertex_key.Name().GetIdentifierName(), "MANAGED");
	auto edge_id = InsertElementTable(connection, graph_id, "EDGE", *edge, resolved_edge_key.Name().GetIdentifierName(),
	                                  "MANAGED");
	InsertLabelMapping(connection, vertex_id, resolved_vertex_label.Name().GetIdentifierName(), vertex_label_is_list);
	InsertLabelMapping(connection, edge_id, resolved_edge_label.Name().GetIdentifierName(), edge_label_is_list);
	InsertProperties(
	    connection, vertex_id, *vertex,
	    {resolved_vertex_key.Name().GetIdentifierName(), resolved_vertex_label.Name().GetIdentifierName()});
	InsertProperties(connection, edge_id, *edge,
	                 {resolved_edge_key.Name().GetIdentifierName(), resolved_edge_source.Name().GetIdentifierName(),
	                  resolved_edge_target.Name().GetIdentifierName(), resolved_edge_label.Name().GetIdentifierName()});
	GqlQuery(connection, "INSERT INTO gql_internal.graph_edge_endpoints "
	                     "(edge_table_id, source_vertex_table_id, target_vertex_table_id, source_columns, "
	                     "target_columns, source_key_columns, target_key_columns) VALUES (" +
	                         to_string(edge_id) + ", " + to_string(vertex_id) + ", " + to_string(vertex_id) + ", [" +
	                         GqlQuoteLiteral(resolved_edge_source.Name().GetIdentifierName()) + "], [" +
	                         GqlQuoteLiteral(resolved_edge_target.Name().GetIdentifierName()) + "], [" +
	                         GqlQuoteLiteral(resolved_vertex_key.Name().GetIdentifierName()) + "], [" +
	                         GqlQuoteLiteral(resolved_vertex_key.Name().GetIdentifierName()) + "])");
	GqlQuery(
	    connection,
	    "UPDATE gql_internal.graph_storage SET storage_mode = 'TABLE_BACKED', default_catalog = " +
	        GqlQuoteLiteral(vertex->qualified_name.Catalog().GetIdentifierName()) +
	        ", default_schema = " + GqlQuoteLiteral(vertex->qualified_name.Schema().GetIdentifierName()) +
	        ", schema_version = schema_version + 1, csr_policy = 'MANUAL' WHERE graph_id = " + to_string(graph_id));
	GqlQuery(connection, "UPDATE gql_internal.graphs SET graph_version = graph_version + 1 WHERE graph_id = " +
	                         to_string(graph_id));
}

static void InsertStaticLabelMapping(Connection &connection, uint64_t element_table_id, const string &label_name) {
	GqlQuery(connection, "INSERT INTO gql_internal.graph_label_mappings "
	                     "(element_table_id, label_name, mapping_kind) VALUES (" +
	                         to_string(element_table_id) + ", " + GqlQuoteLiteral(label_name) + ", 'STATIC')");
}

void GqlAttachPartitionedManagedGraphTables(Connection &connection, const string &graph_name,
                                            const vector<GqlManagedPartitionSpec> &vertex_tables,
                                            const vector<GqlManagedPartitionSpec> &edge_tables) {
	GqlEnsureStorage(connection);
	if (vertex_tables.empty() || edge_tables.empty()) {
		throw InvalidInputException("Partitioned managed graph '%s' requires at least one vertex and one edge table",
		                            graph_name);
	}
	auto graph = GqlQuery(connection, "SELECT g.graph_id, coalesce(gs.storage_mode, 'EMPTY'), "
	                                  "(SELECT count(*) FROM gql_internal.graph_element_tables et WHERE et.graph_id = "
	                                  "g.graph_id) FROM gql_internal.graphs g LEFT JOIN "
	                                  "gql_internal.graph_storage gs USING (graph_id) WHERE g.graph_name = " +
	                                      GqlQuoteLiteral(graph_name));
	if (graph->RowCount() == 0) {
		throw InvalidInputException("Graph '%s' does not exist; create it before attaching managed tables", graph_name);
	}
	auto graph_id = graph->GetValue(0, 0).GetValue<uint64_t>();
	auto storage_mode = graph->GetValue(1, 0).GetValue<string>();
	auto element_tables = graph->GetValue(2, 0).GetValue<int64_t>();
	if (storage_mode == "TABLE_BACKED" || element_tables != 0) {
		throw InvalidInputException("Graph '%s' already has native table storage", graph_name);
	}
	if (storage_mode != "EMPTY") {
		throw InvalidInputException("Graph '%s' uses unsupported legacy storage mode '%s'", graph_name, storage_mode);
	}

	vector<uint64_t> vertex_ids;
	vector<string> vertex_keys;
	string default_catalog;
	string default_schema;
	vertex_ids.reserve(vertex_tables.size());
	vertex_keys.reserve(vertex_tables.size());
	for (const auto &spec : vertex_tables) {
		auto table = ResolveTable(connection, spec.qualified_table);
		auto &key = ResolveColumn(*table, spec.key_column);
		if (default_catalog.empty()) {
			default_catalog = table->qualified_name.Catalog().GetIdentifierName();
			default_schema = table->qualified_name.Schema().GetIdentifierName();
		}
		auto id = InsertElementTable(connection, graph_id, "VERTEX", *table, key.Name().GetIdentifierName(), "MANAGED");
		for (const auto &label : spec.static_labels) {
			if (!label.empty()) {
				InsertStaticLabelMapping(connection, id, label);
			}
		}
		InsertProperties(connection, id, *table, {key.Name().GetIdentifierName()});
		vertex_ids.push_back(id);
		vertex_keys.push_back(key.Name().GetIdentifierName());
	}

	for (const auto &spec : edge_tables) {
		auto table = ResolveTable(connection, spec.qualified_table);
		auto &key = ResolveColumn(*table, spec.key_column);
		auto &source = ResolveColumn(*table, spec.source_column);
		auto &target = ResolveColumn(*table, spec.target_column);
		auto src_idx = spec.source_vertex_index < vertex_ids.size() ? spec.source_vertex_index : idx_t(0);
		auto dst_idx = spec.target_vertex_index < vertex_ids.size() ? spec.target_vertex_index : idx_t(0);
		auto id = InsertElementTable(connection, graph_id, "EDGE", *table, key.Name().GetIdentifierName(), "MANAGED");
		for (const auto &label : spec.static_labels) {
			if (!label.empty()) {
				InsertStaticLabelMapping(connection, id, label);
			}
		}
		InsertProperties(
		    connection, id, *table,
		    {key.Name().GetIdentifierName(), source.Name().GetIdentifierName(), target.Name().GetIdentifierName()});
		GqlQuery(connection,
		         "INSERT INTO gql_internal.graph_edge_endpoints "
		         "(edge_table_id, source_vertex_table_id, target_vertex_table_id, source_columns, "
		         "target_columns, source_key_columns, target_key_columns) VALUES (" +
		             to_string(id) + ", " + to_string(vertex_ids[src_idx]) + ", " + to_string(vertex_ids[dst_idx]) +
		             ", [" + GqlQuoteLiteral(source.Name().GetIdentifierName()) + "], [" +
		             GqlQuoteLiteral(target.Name().GetIdentifierName()) + "], [" +
		             GqlQuoteLiteral(vertex_keys[src_idx]) + "], [" + GqlQuoteLiteral(vertex_keys[dst_idx]) + "])");
	}

	GqlQuery(
	    connection,
	    "UPDATE gql_internal.graph_storage SET storage_mode = 'TABLE_BACKED', default_catalog = " +
	        GqlQuoteLiteral(default_catalog) + ", default_schema = " + GqlQuoteLiteral(default_schema) +
	        ", schema_version = schema_version + 1, csr_policy = 'MANUAL' WHERE graph_id = " + to_string(graph_id));
	GqlQuery(connection, "UPDATE gql_internal.graphs SET graph_version = graph_version + 1 WHERE graph_id = " +
	                         to_string(graph_id));
}

static bool IsReferencedKeyType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
		return true;
	default:
		return false;
	}
}

static uint64_t FindSchemaElement(Connection &connection, uint64_t graph_id, const string &kind,
                                  const string &type_name) {
	auto result = GqlQuery(connection, "SELECT schema_element_id FROM gql_internal.graph_schema_elements WHERE "
	                                   "graph_id = " +
	                                       to_string(graph_id) + " AND element_kind = " + GqlQuoteLiteral(kind) +
	                                       " AND lower(type_name) = " + GqlQuoteLiteral(StringUtil::Lower(type_name)));
	if (result->RowCount() != 1) {
		throw BinderException("Referenced graph mapping names unknown %s type '%s'", StringUtil::Lower(kind),
		                      type_name);
	}
	return result->GetValue(0, 0).GetValue<uint64_t>();
}

static void InsertStaticLabels(Connection &connection, uint64_t element_table_id, uint64_t schema_element_id,
                               const string &fallback) {
	auto labels = GqlQuery(connection, "SELECT label_name FROM gql_internal.graph_schema_labels WHERE "
	                                   "schema_element_id = " +
	                                       to_string(schema_element_id) + " ORDER BY label_ordinal");
	if (labels->RowCount() == 0) {
		GqlQuery(connection, "INSERT INTO gql_internal.graph_label_mappings "
		                     "(element_table_id, label_name, mapping_kind) VALUES (" +
		                         to_string(element_table_id) + ", " + GqlQuoteLiteral(fallback) + ", 'STATIC')");
		return;
	}
	for (idx_t row = 0; row < labels->RowCount(); row++) {
		GqlQuery(connection, "INSERT INTO gql_internal.graph_label_mappings "
		                     "(element_table_id, label_name, mapping_kind) VALUES (" +
		                         to_string(element_table_id) + ", " +
		                         GqlQuoteLiteral(labels->GetValue(0, row).GetValue<string>()) + ", 'STATIC')");
	}
}

static void InsertReferencedProperties(Connection &connection, uint64_t element_table_id, uint64_t schema_element_id,
                                       const TableDescription &table, const vector<GqlPropertyColumnMapping> &mappings,
                                       bool validate) {
	auto properties = GqlQuery(connection, "SELECT property_name, gql_type, nullable FROM "
	                                       "gql_internal.graph_schema_properties WHERE schema_element_id = " +
	                                           to_string(schema_element_id) + " ORDER BY property_ordinal");
	if (properties->RowCount() != mappings.size()) {
		throw BinderException("Referenced table %s.%s must map every declared property exactly once",
		                      table.qualified_name.Schema().GetIdentifierName(),
		                      table.qualified_name.Name().GetIdentifierName());
	}
	unordered_set<string> mapped_properties;
	for (const auto &mapping : mappings) {
		auto normalized = StringUtil::Lower(mapping.property_name);
		if (!mapped_properties.insert(normalized).second) {
			throw BinderException("Duplicate referenced property mapping '%s'", mapping.property_name);
		}
		idx_t schema_row = DConstants::INVALID_INDEX;
		for (idx_t row = 0; row < properties->RowCount(); row++) {
			if (StringUtil::CIEquals(properties->GetValue(0, row).GetValue<string>(), mapping.property_name)) {
				schema_row = row;
				break;
			}
		}
		if (schema_row == DConstants::INVALID_INDEX) {
			throw BinderException("Property '%s' is not declared by the mapped graph type", mapping.property_name);
		}
		auto &column = ResolveColumn(table, mapping.source_column);
		auto gql_type = properties->GetValue(1, schema_row).GetValue<string>();
		auto expected = GqlTypedPropertyDuckType(gql_type);
		if (!StringUtil::CIEquals(column.Type().ToString(), expected)) {
			throw BinderException("Referenced property '%s' expects %s but column %s.%s.%s has type %s",
			                      mapping.property_name, expected, table.qualified_name.Schema().GetIdentifierName(),
			                      table.qualified_name.Name().GetIdentifierName(), column.Name().GetIdentifierName(),
			                      column.Type().ToString());
		}
		auto nullable = properties->GetValue(2, schema_row).GetValue<bool>();
		if (validate && !nullable) {
			auto nulls = GqlQuery(connection, "SELECT count(*)::UBIGINT FROM " + QualifiedTable(table) + " WHERE " +
			                                      GqlQuoteIdentifier(column.Name().GetIdentifierName()) + " IS NULL");
			if (nulls->GetValue(0, 0).GetValue<uint64_t>() != 0) {
				throw InvalidInputException("Referenced property %s.%s.%s violates NOT NULL graph schema",
				                            table.qualified_name.Schema().GetIdentifierName(),
				                            table.qualified_name.Name().GetIdentifierName(),
				                            column.Name().GetIdentifierName());
			}
		}
		GqlQuery(connection, "INSERT INTO gql_internal.graph_property_mappings "
		                     "(element_table_id, property_name, column_name, gql_type, nullable, writable) VALUES (" +
		                         to_string(element_table_id) + ", " + GqlQuoteLiteral(mapping.property_name) + ", " +
		                         GqlQuoteLiteral(column.Name().GetIdentifierName()) + ", " + GqlQuoteLiteral(expected) +
		                         ", " + (nullable ? "true" : "false") + ", false)");
	}
}

static void AppendFingerprintField(string &fingerprint, const string &value) {
	fingerprint += to_string(value.size()) + ":" + value + ";";
}

static string ReadSingleColumn(const Value &value, const char *description);

static uint64_t ReadSourceTableOid(Connection &connection, const TableDescription &table) {
	auto result = GqlQuery(connection,
	                       "SELECT table_oid::UBIGINT FROM duckdb_tables() WHERE "
	                       "lower(database_name) = " +
	                           GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Catalog().GetIdentifierName())) +
	                           " AND lower(schema_name) = " +
	                           GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Schema().GetIdentifierName())) +
	                           " AND lower(table_name) = " +
	                           GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Name().GetIdentifierName())));
	if (result->RowCount() != 1 || result->GetValue(0, 0).IsNull()) {
		throw BinderException("Referenced source table %s.%s.%s is not an attached base table",
		                      table.qualified_name.Catalog().GetIdentifierName(),
		                      table.qualified_name.Schema().GetIdentifierName(),
		                      table.qualified_name.Name().GetIdentifierName());
	}
	return result->GetValue(0, 0).GetValue<uint64_t>();
}

static string ReadDuckLakeTableUuid(Connection &connection, const TableDescription &table) {
	auto result =
	    GqlQuery(connection, "SELECT table_uuid::VARCHAR FROM " +
	                             GqlQuoteIdentifier(table.qualified_name.Catalog().GetIdentifierName()) +
	                             ".table_info() WHERE lower(table_name) = " +
	                             GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Name().GetIdentifierName())));
	if (result->RowCount() == 0 || result->GetValue(0, 0).IsNull()) {
		throw BinderException("Referenced DuckLake table %s.%s.%s has no persistent table UUID",
		                      table.qualified_name.Catalog().GetIdentifierName(),
		                      table.qualified_name.Schema().GetIdentifierName(),
		                      table.qualified_name.Name().GetIdentifierName());
	}
	if (result->RowCount() != 1) {
		throw NotImplementedException("DuckLake table name '%s' is ambiguous across source schemas; referenced "
		                              "graphs currently require mapped table names to be unique within the catalog",
		                              table.qualified_name.Name().GetIdentifierName());
	}
	return result->GetValue(0, 0).GetValue<string>();
}

static string ReadSourceTableIdentity(Connection &connection, const TableDescription &table,
                                      const string &source_kind) {
	if (StringUtil::CIEquals(source_kind, "DUCKLAKE")) {
		auto database = GqlQuery(
		    connection, "SELECT lower(type) FROM duckdb_databases() WHERE lower(database_name) = " +
		                    GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Catalog().GetIdentifierName())));
		if (database->RowCount() == 1 && !database->GetValue(0, 0).IsNull() &&
		    database->GetValue(0, 0).GetValue<string>() == "ducklake") {
			return "uuid:" + ReadDuckLakeTableUuid(connection, table);
		}
	}
	return "oid:" + to_string(ReadSourceTableOid(connection, table));
}

static uint64_t ReadReferencedDuckLakeSnapshot(Connection &connection, const string &catalog) {
	auto result =
	    GqlQuery(connection, "SELECT id::UBIGINT FROM " + GqlQuoteIdentifier(catalog) + ".current_snapshot()");
	if (result->RowCount() != 1 || result->GetValue(0, 0).IsNull()) {
		throw InvalidInputException("DuckLake catalog '%s' did not expose a current snapshot", catalog);
	}
	return result->GetValue(0, 0).GetValue<uint64_t>();
}

static bool ReadSourceColumnNullable(Connection &connection, const TableDescription &table, const string &column_name) {
	auto result = GqlQuery(connection,
	                       "SELECT is_nullable FROM duckdb_columns() WHERE lower(database_name) = " +
	                           GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Catalog().GetIdentifierName())) +
	                           " AND lower(schema_name) = " +
	                           GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Schema().GetIdentifierName())) +
	                           " AND lower(table_name) = " +
	                           GqlQuoteLiteral(StringUtil::Lower(table.qualified_name.Name().GetIdentifierName())) +
	                           " AND lower(column_name) = " + GqlQuoteLiteral(StringUtil::Lower(column_name)));
	if (result->RowCount() != 1 || result->GetValue(0, 0).IsNull()) {
		throw BinderException("Referenced source column %s.%s.%s.%s no longer exists",
		                      table.qualified_name.Catalog().GetIdentifierName(),
		                      table.qualified_name.Schema().GetIdentifierName(),
		                      table.qualified_name.Name().GetIdentifierName(), column_name);
	}
	return result->GetValue(0, 0).GetValue<bool>();
}

static void AppendSourceColumnFingerprint(Connection &connection, string &fingerprint, const TableDescription &table,
                                          const string &role, const string &column_name) {
	auto &column = ResolveColumn(table, column_name);
	AppendFingerprintField(fingerprint, role);
	AppendFingerprintField(fingerprint, StringUtil::Lower(column.Name().GetIdentifierName()));
	AppendFingerprintField(fingerprint, column.Type().ToString());
	AppendFingerprintField(fingerprint, ReadSourceColumnNullable(connection, table, column.Name().GetIdentifierName())
	                                        ? "NULL"
	                                        : "NOT_NULL");
}

// This is intentionally based only on graph-visible source structure. Adding
// an unmapped/private source column must not invalidate a referenced graph.
// Persistent DuckLake table UUIDs (and native DuckDB table OIDs) distinguish a
// compatible table from a new table recreated under the same qualified name.
string GqlBuildReferencedSchemaFingerprint(Connection &connection, uint64_t graph_id, const string &source_kind) {
	string fingerprint = "v1|";
	auto tables = GqlQuery(connection, "SELECT element_table_id, element_kind, catalog_name, schema_name, table_name, "
	                                   "key_columns FROM gql_internal.graph_element_tables WHERE graph_id = " +
	                                       to_string(graph_id) +
	                                       " AND ownership = 'REFERENCED' ORDER BY element_kind, element_table_id");
	if (tables->RowCount() < 2) {
		throw InvalidInputException("Referenced graph metadata must contain vertex and edge tables");
	}
	for (idx_t row = 0; row < tables->RowCount(); row++) {
		auto element_table_id = tables->GetValue(0, row).GetValue<uint64_t>();
		auto kind = tables->GetValue(1, row).GetValue<string>();
		auto catalog = tables->GetValue(2, row).GetValue<string>();
		auto schema = tables->GetValue(3, row).GetValue<string>();
		auto table_name = tables->GetValue(4, row).GetValue<string>();
		auto table = ResolveTable(connection, GqlQuoteIdentifier(catalog) + "." + GqlQuoteIdentifier(schema) + "." +
		                                          GqlQuoteIdentifier(table_name));
		AppendFingerprintField(fingerprint, kind);
		AppendFingerprintField(fingerprint, StringUtil::Lower(table->qualified_name.Catalog().GetIdentifierName()));
		AppendFingerprintField(fingerprint, StringUtil::Lower(table->qualified_name.Schema().GetIdentifierName()));
		AppendFingerprintField(fingerprint, StringUtil::Lower(table->qualified_name.Name().GetIdentifierName()));
		AppendFingerprintField(fingerprint, ReadSourceTableIdentity(connection, *table, source_kind));
		auto key_columns_value = tables->GetValue(5, row);
		const auto &key_columns = ListValue::GetChildren(key_columns_value);
		if (key_columns.empty() && kind == "EDGE") {
			AppendFingerprintField(fingerprint, "GENERATED_KEY");
		} else {
			AppendSourceColumnFingerprint(connection, fingerprint, *table, "KEY",
			                              ReadSingleColumn(tables->GetValue(5, row), "element key"));
		}

		if (kind == "EDGE") {
			auto endpoints = GqlQuery(connection, "SELECT source_columns, target_columns FROM "
			                                      "gql_internal.graph_edge_endpoints WHERE edge_table_id = " +
			                                          to_string(element_table_id));
			if (endpoints->RowCount() != 1) {
				throw InvalidInputException("Referenced graph contains invalid edge endpoint metadata");
			}
			AppendSourceColumnFingerprint(connection, fingerprint, *table, "SOURCE",
			                              ReadSingleColumn(endpoints->GetValue(0, 0), "edge source"));
			AppendSourceColumnFingerprint(connection, fingerprint, *table, "TARGET",
			                              ReadSingleColumn(endpoints->GetValue(1, 0), "edge destination"));
		}

		auto labels =
		    GqlQuery(connection, "SELECT mapping_kind, coalesce(label_name, ''), coalesce(column_name, '') "
		                         "FROM gql_internal.graph_label_mappings WHERE element_table_id = " +
		                             to_string(element_table_id) + " ORDER BY mapping_kind, label_name, column_name");
		for (idx_t label = 0; label < labels->RowCount(); label++) {
			auto mapping_kind = labels->GetValue(0, label).GetValue<string>();
			AppendFingerprintField(fingerprint, "LABEL");
			AppendFingerprintField(fingerprint, mapping_kind);
			AppendFingerprintField(fingerprint, labels->GetValue(1, label).GetValue<string>());
			auto column_name = labels->GetValue(2, label).GetValue<string>();
			if (!column_name.empty()) {
				AppendSourceColumnFingerprint(connection, fingerprint, *table, "LABEL_COLUMN", column_name);
			}
		}

		auto types = GqlQuery(connection, "SELECT se.element_kind, se.type_name, tm.discriminator_kind, "
		                                  "coalesce(tm.discriminator_value, '') FROM "
		                                  "gql_internal.graph_element_type_mappings tm JOIN "
		                                  "gql_internal.graph_schema_elements se USING (schema_element_id) WHERE "
		                                  "tm.element_table_id = " +
		                                      to_string(element_table_id) + " ORDER BY se.element_kind, se.type_name");
		for (idx_t type = 0; type < types->RowCount(); type++) {
			AppendFingerprintField(fingerprint, "TYPE");
			for (idx_t column = 0; column < 4; column++) {
				AppendFingerprintField(fingerprint, types->GetValue(column, type).GetValue<string>());
			}
		}

		auto properties = GqlQuery(connection, "SELECT property_name, column_name, gql_type, nullable FROM "
		                                       "gql_internal.graph_property_mappings WHERE element_table_id = " +
		                                           to_string(element_table_id) + " ORDER BY property_name");
		for (idx_t property = 0; property < properties->RowCount(); property++) {
			AppendFingerprintField(fingerprint, "PROPERTY");
			AppendFingerprintField(fingerprint, properties->GetValue(0, property).GetValue<string>());
			AppendFingerprintField(fingerprint, properties->GetValue(2, property).GetValue<string>());
			AppendFingerprintField(fingerprint,
			                       properties->GetValue(3, property).GetValue<bool>() ? "NULL" : "NOT_NULL");
			AppendSourceColumnFingerprint(connection, fingerprint, *table, "PROPERTY_COLUMN",
			                              properties->GetValue(1, property).GetValue<string>());
		}
	}
	return fingerprint;
}

void GqlAttachReferencedGraphTables(Connection &connection, const string &graph_name,
                                    const GqlReferencedTableMapping &mapping) {
	GqlEnsureStorage(connection);
	if (mapping.elements.empty()) {
		throw BinderException("Referenced graph requires element table mappings");
	}
	struct ResolvedMapping {
		const GqlReferencedElementMapping *mapping;
		unique_ptr<TableDescription> table;
		const ColumnDefinition *key;
		const ColumnDefinition *source = nullptr;
		const ColumnDefinition *target = nullptr;
		uint64_t schema_id;
		uint64_t table_id = 0;
	};
	vector<ResolvedMapping> resolved;
	unordered_map<string, idx_t> vertices_by_type;
	idx_t vertex_count = 0;
	idx_t edge_count = 0;
	string source_catalog;
	for (const auto &element : mapping.elements) {
		if (element.kind != "VERTEX" && element.kind != "EDGE") {
			throw BinderException("Referenced graph element kind must be VERTEX or EDGE");
		}
		auto table = ResolveTable(connection, element.table);
		if (source_catalog.empty()) {
			source_catalog = table->qualified_name.Catalog().GetIdentifierName();
		} else if (!StringUtil::CIEquals(source_catalog, table->qualified_name.Catalog().GetIdentifierName())) {
			throw BinderException("All referenced graph tables must use the same catalog");
		}
		const ColumnDefinition *key = nullptr;
		if (!element.key.empty()) {
			key = &ResolveColumn(*table, element.key);
			if (!IsReferencedKeyType(key->Type())) {
				throw BinderException("Referenced graph keys must use integer types");
			}
		} else if (element.kind == "VERTEX") {
			throw BinderException("Referenced vertex mappings require a source key");
		}
		ResolvedMapping entry {&element, std::move(table), key};
		if (element.kind == "VERTEX") {
			auto normalized_type = StringUtil::Lower(element.schema_type);
			if (!vertices_by_type.emplace(normalized_type, resolved.size()).second) {
				throw BinderException("Node type '%s' is mapped by more than one vertex table", element.schema_type);
			}
			entry.schema_id = 0;
			vertex_count++;
		} else {
			entry.source = &ResolveColumn(*entry.table, element.source);
			entry.target = &ResolveColumn(*entry.table, element.target);
			entry.schema_id = 0;
			edge_count++;
		}
		resolved.push_back(std::move(entry));
	}
	if (vertex_count == 0 || edge_count == 0) {
		throw BinderException("Referenced graph requires at least one vertex and one edge table mapping");
	}

	auto graph =
	    GqlQuery(connection, "SELECT g.graph_id, gs.storage_mode, g.graph_version FROM gql_internal.graphs g JOIN "
	                         "gql_internal.graph_storage gs USING (graph_id) WHERE g.graph_name = " +
	                             GqlQuoteLiteral(graph_name));
	if (graph->RowCount() != 1 || graph->GetValue(1, 0).GetValue<string>() != "EMPTY") {
		throw InvalidInputException("Graph '%s' must be empty before attaching referenced tables", graph_name);
	}
	auto graph_id = graph->GetValue(0, 0).GetValue<uint64_t>();
	for (auto &entry : resolved) {
		entry.schema_id = FindSchemaElement(connection, graph_id, entry.mapping->kind == "VERTEX" ? "NODE" : "EDGE",
		                                    entry.mapping->schema_type);
		if (mapping.validate && entry.key) {
			ValidateKey(connection, *entry.table, *entry.key);
		}
	}
	for (auto &entry : resolved) {
		if (entry.mapping->kind != "EDGE") {
			continue;
		}
		auto source_entry = vertices_by_type.find(StringUtil::Lower(entry.mapping->source_schema_type));
		auto target_entry = vertices_by_type.find(StringUtil::Lower(entry.mapping->target_schema_type));
		if (source_entry == vertices_by_type.end() || target_entry == vertices_by_type.end()) {
			throw BinderException("Referenced edge type '%s' names an unmapped source or destination node type",
			                      entry.mapping->schema_type);
		}
		auto &source_vertex = resolved[source_entry->second];
		auto &target_vertex = resolved[target_entry->second];
		if (entry.source->Type() != source_vertex.key->Type() || entry.target->Type() != target_vertex.key->Type()) {
			throw BinderException("Referenced edge type '%s' endpoint types must exactly match node keys (%s, %s)",
			                      entry.mapping->schema_type, source_vertex.key->Type().ToString(),
			                      target_vertex.key->Type().ToString());
		}
		if (mapping.validate) {
			ValidateEndpoint(connection, *entry.table, *entry.source, *source_vertex.table, *source_vertex.key,
			                 "source");
			ValidateEndpoint(connection, *entry.table, *entry.target, *target_vertex.table, *target_vertex.key,
			                 "destination");
		}
	}
	for (auto &entry : resolved) {
		entry.table_id = InsertElementTable(connection, graph_id, entry.mapping->kind.c_str(), *entry.table,
		                                    entry.key ? entry.key->Name().GetIdentifierName() : string(), "REFERENCED");
		GqlQuery(connection,
		         "UPDATE gql_internal.graph_element_tables SET access_mode = " + GqlQuoteLiteral(mapping.access_mode) +
		             " WHERE element_table_id = " + to_string(entry.table_id));
		InsertStaticLabels(connection, entry.table_id, entry.schema_id, entry.mapping->schema_type);
		InsertReferencedProperties(connection, entry.table_id, entry.schema_id, *entry.table, entry.mapping->properties,
		                           mapping.validate);
		GqlQuery(connection, "INSERT INTO gql_internal.graph_element_type_mappings "
		                     "(element_table_id, schema_element_id, discriminator_kind) VALUES (" +
		                         to_string(entry.table_id) + ", " + to_string(entry.schema_id) + ", 'STATIC')");
	}
	for (const auto &entry : resolved) {
		if (entry.mapping->kind != "EDGE") {
			continue;
		}
		auto &source_vertex = resolved[vertices_by_type.at(StringUtil::Lower(entry.mapping->source_schema_type))];
		auto &target_vertex = resolved[vertices_by_type.at(StringUtil::Lower(entry.mapping->target_schema_type))];
		GqlQuery(connection, "INSERT INTO gql_internal.graph_edge_endpoints "
		                     "(edge_table_id, source_vertex_table_id, target_vertex_table_id, source_columns, "
		                     "target_columns, source_key_columns, target_key_columns) VALUES (" +
		                         to_string(entry.table_id) + ", " + to_string(source_vertex.table_id) + ", " +
		                         to_string(target_vertex.table_id) + ", [" +
		                         GqlQuoteLiteral(entry.source->Name().GetIdentifierName()) + "], [" +
		                         GqlQuoteLiteral(entry.target->Name().GetIdentifierName()) + "], [" +
		                         GqlQuoteLiteral(source_vertex.key->Name().GetIdentifierName()) + "], [" +
		                         GqlQuoteLiteral(target_vertex.key->Name().GetIdentifierName()) + "])");
	}

	auto database = GqlQuery(connection, "SELECT lower(type) FROM duckdb_databases() WHERE database_name = " +
	                                         GqlQuoteLiteral(source_catalog));
	if (database->RowCount() != 1) {
		throw BinderException("Referenced source catalog '%s' is not attached", source_catalog);
	}
	auto database_type = database->GetValue(0, 0).GetValue<string>();
	string source_kind;
	if (database_type == "ducklake") {
		source_kind = "DUCKLAKE";
	} else if (database_type == "duckdb") {
		source_kind = "DUCKDB";
	} else {
		throw NotImplementedException("Referenced graphs do not yet support catalog type '%s'", database_type);
	}
	if (StringUtil::CIEquals(mapping.snapshot_policy, "PINNED") &&
	    StringUtil::CIEquals(mapping.access_mode, "READ_WRITE")) {
		throw BinderException("ACCESS_MODE 'READ_WRITE' requires SNAPSHOT_POLICY 'LIVE'");
	}
	string snapshot = "NULL";
	if (source_kind == "DUCKLAKE") {
		snapshot = to_string(ReadReferencedDuckLakeSnapshot(connection, source_catalog));
	} else if (StringUtil::CIEquals(mapping.snapshot_policy, "PINNED")) {
		throw BinderException("SNAPSHOT_POLICY 'PINNED' requires a DuckLake source catalog attached with "
		                      "SNAPSHOT_VERSION");
	}
	auto pinned_snapshot = StringUtil::CIEquals(mapping.snapshot_policy, "PINNED") ? snapshot : "NULL";
	auto fingerprint = GqlBuildReferencedSchemaFingerprint(connection, graph_id, source_kind);
	GqlQuery(connection, "INSERT INTO gql_internal.graph_sources "
	                     "(graph_id, source_kind, source_catalog, snapshot_policy, pinned_snapshot_id, access_mode, "
	                     "registered_snapshot_id, last_validated_snapshot_id, schema_fingerprint) VALUES (" +
	                         to_string(graph_id) + ", " + GqlQuoteLiteral(source_kind) + ", " +
	                         GqlQuoteLiteral(source_catalog) + ", " + GqlQuoteLiteral(mapping.snapshot_policy) + ", " +
	                         pinned_snapshot + ", " + GqlQuoteLiteral(mapping.access_mode) + ", " + snapshot + ", " +
	                         (mapping.validate ? snapshot : "NULL") + ", " + GqlQuoteLiteral(fingerprint) + ")");
	GqlQuery(connection, "UPDATE gql_internal.graph_storage SET storage_mode = 'TABLE_BACKED', default_catalog = " +
	                         GqlQuoteLiteral(source_catalog) + ", default_schema = " +
	                         GqlQuoteLiteral(resolved[0].table->qualified_name.Schema().GetIdentifierName()) +
	                         ", schema_version = schema_version + 1, "
	                         "csr_policy = 'MANUAL' WHERE graph_id = " +
	                         to_string(graph_id));
	GqlQuery(connection, "UPDATE gql_internal.graphs SET graph_version = graph_version + 1 WHERE graph_id = " +
	                         to_string(graph_id));
}

static string ReadSingleColumn(const Value &value, const char *description) {
	const auto &children = ListValue::GetChildren(value);
	if (children.size() != 1 || children[0].IsNull()) {
		throw InvalidInputException("Table-backed graph %s must contain exactly one column", description);
	}
	return children[0].GetValue<string>();
}

static void LoadProperties(Connection &connection, GqlElementTableBinding &table) {
	auto result = GqlQuery(connection, "SELECT property_name, column_name FROM "
	                                   "gql_internal.graph_property_mappings WHERE element_table_id = " +
	                                       to_string(table.element_table_id));
	for (idx_t row = 0; row < result->RowCount(); row++) {
		table.property_columns.emplace(result->GetValue(0, row).GetValue<string>(),
		                               result->GetValue(1, row).GetValue<string>());
	}
}

static void LoadPropertyIndexes(Connection &connection, GqlElementTableBinding &table) {
	auto result = GqlQuery(connection, "SELECT property_name, index_name FROM "
	                                   "gql_internal.graph_property_indexes WHERE element_table_id = " +
	                                       to_string(table.element_table_id));
	for (idx_t row = 0; row < result->RowCount(); row++) {
		table.property_indexes.emplace(result->GetValue(0, row).GetValue<string>(),
		                               result->GetValue(1, row).GetValue<string>());
	}
}

static const string *FindPropertyColumn(const GqlElementTableBinding &table, const string &property) {
	for (const auto &entry : table.property_columns) {
		if (StringUtil::CIEquals(entry.first, property)) {
			return &entry.second;
		}
	}
	return nullptr;
}

static vector<pair<string, string>> ReadLogicalProperties(Connection &connection, uint64_t graph_id,
                                                          const string &element_kind) {
	auto properties =
	    GqlQuery(connection, "SELECT pm.property_name, pm.gql_type FROM "
	                         "gql_internal.graph_property_mappings pm JOIN "
	                         "gql_internal.graph_element_tables et USING (element_table_id) WHERE "
	                         "et.graph_id = " +
	                             to_string(graph_id) + " AND et.element_kind = " + GqlQuoteLiteral(element_kind) +
	                             " GROUP BY pm.property_name, pm.gql_type ORDER BY lower(pm.property_name)");
	vector<pair<string, string>> result;
	for (idx_t row = 0; row < properties->RowCount(); row++) {
		result.emplace_back(properties->GetValue(0, row).GetValue<string>(),
		                    properties->GetValue(1, row).GetValue<string>());
	}
	return result;
}

struct ReferencedPhysicalBinding {
	GqlElementTableBinding table;
	uint64_t source_table_id = 0;
	uint64_t target_table_id = 0;
	string source_column;
	string target_column;
	//! Keyed IDs only; see GqlReferencedSource.
	uint64_t id_base = 0;
	LogicalType key_type;
	optional_idx row_count;
};

static string QualifiedReferencedTable(const GqlElementTableBinding &table, bool pinned = false,
                                       uint64_t snapshot = 0) {
	auto name = GqlQuoteIdentifier(table.catalog_name) + "." + GqlQuoteIdentifier(table.schema_name) + "." +
	            GqlQuoteIdentifier(table.table_name);
	if (!pinned)
		return name;
	// The wrapper exposes anonymous edge rowids and permits aliases after it.
	return "(SELECT *, rowid FROM " + name + " AT (VERSION => " + to_string(snapshot) + "))";
}

static string ReferencedDenseId(const vector<ReferencedPhysicalBinding> &tables, idx_t table_index,
                                const string &table_alias, bool pinned, uint64_t snapshot) {
	string expression = "CAST(";
	for (idx_t index = 0; index < table_index; index++) {
		expression += "(SELECT count(*)::UBIGINT FROM " +
		              QualifiedReferencedTable(tables[index].table, pinned, snapshot) + ") + ";
	}
	auto order_column =
	    tables[table_index].table.key_column.empty() ? string("rowid") : tables[table_index].table.key_column;
	expression += "row_number() OVER (ORDER BY " + GqlQuoteIdentifier(table_alias) + "." +
	              GqlQuoteIdentifier(order_column) + ") AS UBIGINT)";
	return expression;
}

static string ReferencedVertexLookup(const vector<ReferencedPhysicalBinding> &vertices, idx_t vertex_index,
                                     const string &lookup_alias, bool pinned, uint64_t snapshot) {
	auto base_alias = lookup_alias + "_base";
	return "(SELECT " + GqlQuoteIdentifier(base_alias) + "." +
	       GqlQuoteIdentifier(vertices[vertex_index].table.key_column) + " AS " +
	       GqlQuoteIdentifier("__gql_source_key") + ", " +
	       ReferencedDenseId(vertices, vertex_index, base_alias, pinned, snapshot) + " AS " +
	       GqlQuoteIdentifier("__gql_id") + " FROM " +
	       QualifiedReferencedTable(vertices[vertex_index].table, pinned, snapshot) + " AS " +
	       GqlQuoteIdentifier(base_alias) + ") AS " + GqlQuoteIdentifier(lookup_alias);
}

static idx_t FindReferencedVertex(const vector<ReferencedPhysicalBinding> &vertices, uint64_t element_table_id) {
	for (idx_t index = 0; index < vertices.size(); index++) {
		if (vertices[index].table.element_table_id == element_table_id) {
			return index;
		}
	}
	throw InvalidInputException("Referenced edge endpoint names an unknown vertex mapping");
}

static GqlElementTableBinding BuildReferencedUnion(Connection &connection, uint64_t graph_id, const string &kind,
                                                   const vector<ReferencedPhysicalBinding> &tables,
                                                   const vector<ReferencedPhysicalBinding> &vertices,
                                                   const string &graph_name, bool cached_ids, uint64_t snapshot_id,
                                                   bool pinned = false) {
	GqlElementTableBinding result;
	result.catalog_name = tables[0].table.catalog_name;
	result.schema_name = "gql_internal";
	result.table_name = "graph_" + to_string(graph_id) + "_referenced_" + StringUtil::Lower(kind) + "_union";
	result.ownership = "REFERENCED";
	result.key_column = kind == "VERTEX" ? "__gql_id" : "__gql_edge_id";
	result.label_column = kind == "VERTEX" ? "__gql_label" : "__gql_type";
	result.label_is_list = kind == "VERTEX";
	auto properties = ReadLogicalProperties(connection, graph_id, kind);
	for (const auto &property : properties) {
		result.property_columns.emplace(property.first, property.first);
	}
	for (idx_t index = 0; index < tables.size(); index++) {
		const auto &entry = tables[index];
		GqlReferencedSource source {entry.table.element_table_id, entry.table.catalog_name, entry.table.schema_name,
		                            entry.table.table_name,       entry.table.key_column,   entry.table.static_labels,
		                            entry.table.property_columns};
		source.source_column = entry.source_column;
		source.target_column = entry.target_column;
		source.source_table_id = entry.source_table_id;
		source.target_table_id = entry.target_table_id;
		// The numbering of MATCH outside the per-snapshot key cache, as writes see it.
		const auto alias = "gql_identity_" + to_string(index);
		const auto key = entry.table.key_column.empty() ? string("rowid") : entry.table.key_column;
		source.identity_sql = "(SELECT " + GqlQuoteIdentifier(alias) + ".rowid AS gql_rowid, " +
		                      GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(key) + " AS gql_key, " +
		                      ReferencedDenseId(tables, index, alias, false, 0) + " AS __gql_id FROM " +
		                      QualifiedReferencedTable(entry.table) + " AS " + GqlQuoteIdentifier(alias) + ")";
		result.referenced_sources.push_back(std::move(source));
	}
	if (cached_ids) {
		auto mapping = [&](uint64_t id, const string &alias) {
			return "gql_referenced_keys(" + GqlQuoteLiteral(graph_name) + ", " + to_string(id) + "::UBIGINT, " +
			       to_string(snapshot_id) + "::UBIGINT) AS " + GqlQuoteIdentifier(alias);
		};
		for (idx_t index = 0; index < tables.size(); index++) {
			const auto &entry = tables[index];
			const auto alias = "gql_referenced_" + StringUtil::Lower(kind) + "_" + to_string(index);
			const auto ids = alias + "_ids";
			if (index)
				result.relation_sql += " UNION ALL ";
			result.relation_sql +=
			    "SELECT " + GqlQuoteIdentifier(ids) + ".__gql_id AS " + GqlQuoteIdentifier(result.key_column);
			if (kind == "VERTEX") {
				result.relation_sql += ", [";
				for (idx_t label = 0; label < entry.table.static_labels.size(); label++) {
					if (label)
						result.relation_sql += ", ";
					result.relation_sql += GqlQuoteLiteral(entry.table.static_labels[label]);
				}
				result.relation_sql += "]::VARCHAR[] AS " + GqlQuoteIdentifier(result.label_column);
			} else {
				result.relation_sql +=
				    ", " + GqlQuoteLiteral(entry.table.static_labels[0]) +
				    " AS __gql_type, src.__gql_id AS __gql_source_id, dst.__gql_id AS __gql_target_id";
			}
			for (const auto &property : properties) {
				auto column = FindPropertyColumn(entry.table, property.first);
				result.relation_sql += ", " +
				                       (column ? GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(*column)
				                               : "CAST(NULL AS " + property.second + ")") +
				                       " AS " + GqlQuoteIdentifier(property.first);
			}
			auto key = entry.table.key_column.empty() ? string("rowid") : entry.table.key_column;
			result.relation_sql += " FROM " + QualifiedReferencedTable(entry.table) + " AS " +
			                       GqlQuoteIdentifier(alias) + " AT (VERSION => " + to_string(snapshot_id) + ")";
			result.relation_sql += " JOIN " + mapping(entry.table.element_table_id, ids) + " ON " +
			                       GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(key) + " = " +
			                       GqlQuoteIdentifier(ids) + ".source_key";
			if (kind == "EDGE") {
				result.relation_sql += " LEFT JOIN " + mapping(entry.source_table_id, "src") + " ON " +
				                       GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(entry.source_column) +
				                       " = src.source_key";
				result.relation_sql += " LEFT JOIN " + mapping(entry.target_table_id, "dst") + " ON " +
				                       GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(entry.target_column) +
				                       " = dst.source_key";
			}
			result.source_tables.push_back({entry.table.catalog_name, entry.table.schema_name, entry.table.table_name});
		}
		return result;
	}

	for (idx_t table_index = 0; table_index < tables.size(); table_index++) {
		auto &entry = tables[table_index];
		result.source_tables.push_back({entry.table.catalog_name, entry.table.schema_name, entry.table.table_name});
		if (entry.table.ownership != "REFERENCED") {
			throw InvalidInputException("Heterogeneous table-backed graphs require referenced element tables");
		}
		if (!result.relation_sql.empty()) {
			result.relation_sql += " UNION ALL ";
		}
		auto table_alias = "gql_referenced_" + StringUtil::Lower(kind) + "_" + to_string(table_index);
		result.relation_sql += "SELECT " + ReferencedDenseId(tables, table_index, table_alias, pinned, snapshot_id) +
		                       " AS " + GqlQuoteIdentifier(result.key_column);
		if (kind == "VERTEX") {
			result.relation_sql += ", [";
			for (idx_t label = 0; label < entry.table.static_labels.size(); label++) {
				if (label > 0) {
					result.relation_sql += ", ";
				}
				result.relation_sql += GqlQuoteLiteral(entry.table.static_labels[label]);
			}
			result.relation_sql += "]::VARCHAR[] AS " + GqlQuoteIdentifier(result.label_column);
		} else {
			if (entry.table.static_labels.size() != 1 || entry.source_column.empty() || entry.target_column.empty()) {
				throw InvalidInputException("Referenced edge table contains invalid type or endpoint metadata");
			}
			result.relation_sql += ", " + GqlQuoteLiteral(entry.table.static_labels[0]) + " AS " +
			                       GqlQuoteIdentifier(result.label_column) + ", " +
			                       GqlQuoteIdentifier("gql_referenced_source") + "." + GqlQuoteIdentifier("__gql_id") +
			                       " AS " + GqlQuoteIdentifier("__gql_source_id") + ", " +
			                       GqlQuoteIdentifier("gql_referenced_target") + "." + GqlQuoteIdentifier("__gql_id") +
			                       " AS " + GqlQuoteIdentifier("__gql_target_id");
		}
		for (const auto &property : properties) {
			auto column = FindPropertyColumn(entry.table, property.first);
			result.relation_sql += ", ";
			if (column) {
				result.relation_sql += GqlQuoteIdentifier(table_alias) + "." + GqlQuoteIdentifier(*column);
			} else {
				result.relation_sql += "CAST(NULL AS " + property.second + ")";
			}
			result.relation_sql += " AS " + GqlQuoteIdentifier(property.first);
		}
		result.relation_sql += " FROM " + QualifiedReferencedTable(entry.table, pinned, snapshot_id) + " AS " +
		                       GqlQuoteIdentifier(table_alias);
		if (kind == "EDGE") {
			auto source_index = FindReferencedVertex(vertices, entry.source_table_id);
			auto target_index = FindReferencedVertex(vertices, entry.target_table_id);
			result.relation_sql +=
			    " LEFT JOIN " +
			    ReferencedVertexLookup(vertices, source_index, "gql_referenced_source", pinned, snapshot_id) + " ON " +
			    GqlQuoteIdentifier(table_alias) + "." + GqlQuoteIdentifier(entry.source_column) + " = " +
			    GqlQuoteIdentifier("gql_referenced_source") + "." + GqlQuoteIdentifier("__gql_source_key") +
			    " LEFT JOIN " +
			    ReferencedVertexLookup(vertices, target_index, "gql_referenced_target", pinned, snapshot_id) + " ON " +
			    GqlQuoteIdentifier(table_alias) + "." + GqlQuoteIdentifier(entry.target_column) + " = " +
			    GqlQuoteIdentifier("gql_referenced_target") + "." + GqlQuoteIdentifier("__gql_source_key");
		}
	}
	return result;
}

static string PinnedReferencedTable(const GqlElementTableBinding &table, const string &alias, uint64_t snapshot) {
	return QualifiedReferencedTable(table) + " AS " + GqlQuoteIdentifier(alias) + " AT (VERSION => " +
	       to_string(snapshot) + ")";
}

// The bounds of a key column. DuckLake's own statistics answer without reading data, even when a
// table has deletes; they may be wider than the data, which only makes the range check stricter.
static bool ReferencedKeyRange(Connection &connection, const GqlElementTableBinding &table, uint64_t snapshot,
                               hugeint_t &low, hugeint_t &high, bool &empty, LogicalType &type,
                               optional_idx &row_count) {
	empty = false;
	auto &context = *connection.context;
	bool found = false;
	context.RunFunctionInTransaction([&]() {
		auto &catalog = Catalog::GetCatalog(context, Identifier(table.catalog_name));
		auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(table.schema_name),
		                              Identifier(table.table_name), OnEntryNotFound::RETURN_NULL);
		if (!entry) {
			return;
		}
		auto &source = entry->Cast<TableCatalogEntry>();
		row_count = source.GetStorageInfo(context).cardinality;
		if (table.key_column.empty()) {
			found = true;
			return;
		}
		if (!source.ColumnExists(Identifier(table.key_column))) {
			return;
		}
		auto &column = source.GetColumn(Identifier(table.key_column));
		type = column.Type();
		auto stats = source.GetStatistics(context, column.Logical().index);
		if (!stats || !column.Type().IsIntegral() || stats->GetStatsType() != StatisticsType::NUMERIC_STATS ||
		    !NumericStats::HasMinMax(*stats)) {
			return;
		}
		low = NumericStats::Min(*stats).GetValue<hugeint_t>();
		high = NumericStats::Max(*stats).GetValue<hugeint_t>();
		found = true;
	});
	if (found) {
		return true;
	}
	auto key = GqlQuoteIdentifier(table.key_column);
	auto bounds = GqlQuery(connection, "SELECT CAST(min(" + key + ") AS HUGEINT), CAST(max(" + key +
	                                       ") AS HUGEINT) FROM " + PinnedReferencedTable(table, "gql_keys", snapshot));
	if (!type.IsIntegral()) {
		return false;
	}
	empty = bounds->GetValue(0, 0).IsNull();
	if (!empty) {
		low = bounds->GetValue(0, 0).GetValue<hugeint_t>();
		high = bounds->GetValue(1, 0).GetValue<hugeint_t>();
	}
	return true;
}

// Splits the 64-bit ID space evenly between the tables of one element kind. Returns false when a
// key does not fit its table's share, in which case the graph numbers its rows instead.
static bool AssignKeyedIds(Connection &connection, vector<ReferencedPhysicalBinding> &tables, uint64_t snapshot,
                           uint64_t &key_limit) {
	idx_t bits = 0;
	while ((idx_t(1) << bits) < tables.size()) {
		bits++;
	}
	key_limit = NumericLimits<uint64_t>::Maximum() >> bits;
	for (idx_t index = 0; index < tables.size(); index++) {
		auto &entry = tables[index];
		entry.id_base = bits ? static_cast<uint64_t>(index) << (64 - bits) : 0;
		hugeint_t low(0), high(0);
		bool empty;
		if (!ReferencedKeyRange(connection, entry.table, snapshot, low, high, empty, entry.key_type, entry.row_count)) {
			return false;
		}
		if (entry.table.key_column.empty()) {
			// Row IDs, which DuckLake counts up from zero.
			entry.key_type = LogicalType::BIGINT;
			continue;
		}
		if (!empty && (low < hugeint_t(0) || high > Hugeint::Convert(key_limit))) {
			return false;
		}
	}
	return true;
}

static string KeyedId(const string &column, uint64_t base) {
	auto id = "CAST(" + column + " AS UBIGINT)";
	return base ? id + " + " + to_string(base) + "::UBIGINT" : id;
}

// A referenced graph's elements identified by their source keys. Unlike numbered rows this needs no
// window or key lookup, so each table is an ordinary scan that filters and projections reach.
static void BuildKeyedRelation(Connection &connection, uint64_t graph_id, const string &kind,
                               const vector<ReferencedPhysicalBinding> &tables,
                               const vector<ReferencedPhysicalBinding> &vertices, uint64_t snapshot,
                               GqlElementTableBinding &result) {
	auto properties = ReadLogicalProperties(connection, graph_id, kind);
	const bool is_vertex = kind == "VERTEX";
	result.relation_sql.clear();
	result.referenced_fetch_sql.clear();
	for (idx_t index = 0; index < tables.size(); index++) {
		const auto &entry = tables[index];
		auto &source = result.referenced_sources[index];
		const auto alias = "gql_referenced_" + StringUtil::Lower(kind) + "_" + to_string(index);
		auto column = [&](const string &name) {
			return GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(name);
		};
		const auto key = column(entry.table.key_column.empty() ? string("rowid") : entry.table.key_column);
		string columns = KeyedId(key, entry.id_base) + " AS " + GqlQuoteIdentifier(result.key_column);
		string raw = key + " AS " + GQL_RAW_KEY;
		string existing;
		if (is_vertex) {
			vector<string> labels;
			for (const auto &label : entry.table.static_labels) {
				labels.push_back(GqlQuoteLiteral(label));
			}
			columns +=
			    ", [" + StringUtil::Join(labels, ", ") + "]::VARCHAR[] AS " + GqlQuoteIdentifier(result.label_column);
		} else {
			const auto &from = vertices[FindReferencedVertex(vertices, entry.source_table_id)];
			const auto &to = vertices[FindReferencedVertex(vertices, entry.target_table_id)];
			columns += ", " + GqlQuoteLiteral(entry.table.static_labels[0]) + " AS " +
			           GqlQuoteIdentifier(result.label_column) + ", " +
			           KeyedId(column(entry.source_column), from.id_base) + " AS __gql_source_id, " +
			           KeyedId(column(entry.target_column), to.id_base) + " AS __gql_target_id";
			raw += ", " + column(entry.source_column) + " AS " + GQL_RAW_SOURCE_KEY + ", " +
			       column(entry.target_column) + " AS " + GQL_RAW_TARGET_KEY;
			existing = " WHERE " + column(entry.source_column) + " IN (SELECT gql_from." +
			           GqlQuoteIdentifier(from.table.key_column) + " FROM " +
			           PinnedReferencedTable(from.table, "gql_from", snapshot) + ") AND " +
			           column(entry.target_column) + " IN (SELECT gql_to." + GqlQuoteIdentifier(to.table.key_column) +
			           " FROM " + PinnedReferencedTable(to.table, "gql_to", snapshot) + ")";
		}
		for (const auto &property : properties) {
			auto property_column = FindPropertyColumn(entry.table, property.first);
			columns += ", " + (property_column ? column(*property_column) : "CAST(NULL AS " + property.second + ")") +
			           " AS " + GqlQuoteIdentifier(property.first);
		}
		const auto from = " FROM " + PinnedReferencedTable(entry.table, alias, snapshot);
		source.id_base = entry.id_base;
		source.key_type = entry.key_type;
		source.row_count = entry.row_count;
		source.scan_sql = "SELECT " + columns + ", " + raw + from;
		const string separator = index ? " UNION ALL " : "";
		result.relation_sql += separator + "SELECT " + columns + from + existing;
		result.referenced_fetch_sql += separator + "SELECT " + columns + from;
	}
}

static void LoadLabel(Connection &connection, GqlElementTableBinding &table) {
	auto result = GqlQuery(connection, "SELECT mapping_kind, column_name, label_name FROM "
	                                   "gql_internal.graph_label_mappings WHERE "
	                                   "element_table_id = " +
	                                       to_string(table.element_table_id));
	if (result->RowCount() == 0) {
		return;
	}
	for (idx_t row = 0; row < result->RowCount(); row++) {
		auto mapping_kind = result->GetValue(0, row).GetValue<string>();
		if (mapping_kind == "STATIC") {
			if (!table.label_column.empty() || result->GetValue(2, row).IsNull()) {
				throw InvalidInputException("Table-backed graph contains inconsistent static label metadata");
			}
			table.static_labels.push_back(result->GetValue(2, row).GetValue<string>());
			continue;
		}
		if ((mapping_kind != "SCALAR_COLUMN" && mapping_kind != "LIST_COLUMN") || result->RowCount() != 1 ||
		    !table.static_labels.empty()) {
			throw NotImplementedException("Table-backed MATCH does not support mixed label mapping kind '%s'",
			                              mapping_kind);
		}
		table.label_is_list = mapping_kind == "LIST_COLUMN";
		table.label_column = result->GetValue(1, row).GetValue<string>();
	}
}

// Binding a MATCH otherwise repeats a dozen catalog queries per statement. Only
// managed graphs are cached: referenced graphs must revalidate external sources.
struct GqlTableGraphCache : ObjectCacheEntry {
	static string ObjectType() {
		return "gql_table_graph_cache";
	}

	string GetObjectType() override {
		return ObjectType();
	}

	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	struct Entry {
		uint64_t generation = 0;
		weak_ptr<AttachedDatabase> database;
		GqlTableGraphBinding binding;
	};

	struct EdgeTypesEntry {
		uint64_t generation = 0;
		weak_ptr<AttachedDatabase> database;
		case_insensitive_map_t<bool> undirected;
	};

	mutex lock;
	uint64_t generation = 0;
	unordered_map<string, Entry> entries;
	//! DuckLake graphs read outside a transaction, valid while the source stays at one snapshot.
	unordered_map<string, Entry> snapshot_entries;
	unordered_map<string, EdgeTypesEntry> edge_types;
};

static shared_ptr<GqlTableGraphCache> GetTableGraphCache(ClientContext &context) {
	return ObjectCache::GetObjectCache(context).GetOrCreate<GqlTableGraphCache>("gql_table_graph_cache");
}

// Metadata connections resolve gql_internal in the instance default database.
static shared_ptr<AttachedDatabase> MetadataDatabase(ClientContext &context) {
	auto &manager = DatabaseManager::Get(context);
	return manager.GetDatabase(manager.GetDefaultDatabase());
}

static optional_ptr<const GqlTableGraphBinding> FindCachedTableGraph(const GqlTableGraphCache &cache,
                                                                     const string &graph_name,
                                                                     const shared_ptr<AttachedDatabase> &database) {
	auto entry = cache.entries.find(graph_name);
	if (entry == cache.entries.end() || entry->second.generation != cache.generation || !database ||
	    entry->second.database.lock() != database) {
		return nullptr;
	}
	return entry->second.binding;
}

void GqlInvalidateTableGraphCache(ClientContext &context) {
	auto cache = GetTableGraphCache(context);
	lock_guard<mutex> guard(cache->lock);
	cache->generation++;
	cache->entries.clear();
	cache->snapshot_entries.clear();
	cache->edge_types.clear();
}

case_insensitive_map_t<bool>
GqlCachedEdgeTypeDirections(ClientContext &context, const string &graph_name,
                            const std::function<case_insensitive_map_t<bool>(ClientContext &, const string &)> &load) {
	auto cache = GetTableGraphCache(context);
	auto database = MetadataDatabase(context);
	uint64_t generation;
	{
		lock_guard<mutex> guard(cache->lock);
		auto entry = cache->edge_types.find(graph_name);
		if (entry != cache->edge_types.end() && entry->second.generation == cache->generation && database &&
		    entry->second.database.lock() == database) {
			return entry->second.undirected;
		}
		// Captured before reading: a commit racing the load then expires this entry.
		generation = cache->generation;
	}
	auto result = load(context, graph_name);
	lock_guard<mutex> guard(cache->lock);
	if (generation == cache->generation) {
		cache->edge_types[graph_name] = {generation, database, result};
	}
	return result;
}

uint64_t GqlDatabaseWriteGeneration(ClientContext &context) {
	auto cache = GetTableGraphCache(context);
	lock_guard<mutex> guard(cache->lock);
	return cache->generation;
}

bool GqlTryGetCachedGraphVersion(ClientContext &context, const string &graph_name, uint64_t &graph_id,
                                 uint64_t &graph_version) {
	auto cache = GetTableGraphCache(context);
	auto database = MetadataDatabase(context);
	lock_guard<mutex> guard(cache->lock);
	auto binding = FindCachedTableGraph(*cache, graph_name, database);
	if (!binding) {
		return false;
	}
	graph_id = binding->graph_id;
	graph_version = binding->graph_version;
	return true;
}

static bool LoadTableGraph(ClientContext &context, const string &graph_name, GqlTableGraphBinding &result);

// A DuckLake snapshot never changes, nor does the schema it was validated against, so a graph's
// binding holds until its source has another snapshot or a write expires the graph metadata.
static bool TryLoadSnapshotGraph(ClientContext &context, GqlTableGraphCache &cache, const string &graph_name,
                                 const shared_ptr<AttachedDatabase> &database, GqlTableGraphBinding &result) {
	GqlTableGraphBinding candidate;
	{
		lock_guard<mutex> guard(cache.lock);
		auto entry = cache.snapshot_entries.find(graph_name);
		if (entry == cache.snapshot_entries.end() || entry->second.generation != cache.generation || !database ||
		    entry->second.database.lock() != database) {
			return false;
		}
		candidate = entry->second.binding;
	}
	auto source = DatabaseManager::Get(context).GetDatabase(Identifier(candidate.source_catalog));
	if (!source || source->oid != candidate.source_catalog_id) {
		return false;
	}
	Connection connection(*context.db);
	if (ReadReferencedDuckLakeSnapshot(connection, candidate.source_catalog) != candidate.source_snapshot_id) {
		return false;
	}
	result = std::move(candidate);
	return true;
}

bool GqlTryLoadTableGraph(ClientContext &context, const string &graph_name, GqlTableGraphBinding &result) {
	auto cache = GetTableGraphCache(context);
	auto database = MetadataDatabase(context);
	uint64_t generation;
	{
		lock_guard<mutex> guard(cache->lock);
		auto binding = FindCachedTableGraph(*cache, graph_name, database);
		if (binding) {
			result = *binding;
			return true;
		}
		// Captured before reading: a commit racing the load then expires this entry.
		generation = cache->generation;
	}
	const bool autocommit = context.transaction.IsAutoCommit();
	if (autocommit && TryLoadSnapshotGraph(context, *cache, graph_name, database, result)) {
		return true;
	}
	if (!LoadTableGraph(context, graph_name, result)) {
		return false;
	}
	if (autocommit && result.cached_reference_ids) {
		lock_guard<mutex> guard(cache->lock);
		if (generation == cache->generation) {
			cache->snapshot_entries[graph_name] = {generation, database, result};
		}
	}
	if (result.source_kind.empty() && StringUtil::CIEquals(result.vertex.ownership, "MANAGED") &&
	    StringUtil::CIEquals(result.edge.ownership, "MANAGED")) {
		lock_guard<mutex> guard(cache->lock);
		if (generation == cache->generation) {
			cache->entries[graph_name] = {generation, database, result};
		}
	}
	return true;
}

static const string *FindPartitionPropertyColumn(const GqlManagedPartition &partition, const string &property) {
	for (const auto &entry : partition.property_columns) {
		if (StringUtil::CIEquals(entry.first, property)) {
			return &entry.second;
		}
	}
	return nullptr;
}

vector<const GqlManagedPartition *> GqlElementTableBinding::MatchingManagedPartitions(const string &label_spec) const {
	vector<const GqlManagedPartition *> result;
	if (has_dynamic_labels) {
		result.reserve(managed_partitions.size());
		for (const auto &partition : managed_partitions) {
			result.push_back(&partition);
		}
		return result;
	}
	vector<string> required;
	for (const auto &part : StringUtil::Split(label_spec, ';')) {
		if (!part.empty()) {
			required.push_back(part);
		}
	}
	for (const auto &partition : managed_partitions) {
		bool matches = true;
		for (const auto &req : required) {
			bool found = false;
			for (const auto &candidate : partition.static_labels) {
				if (StringUtil::CIEquals(candidate, req)) {
					found = true;
					break;
				}
			}
			if (!found) {
				matches = false;
				break;
			}
		}
		if (matches) {
			result.push_back(&partition);
		}
	}
	return result;
}

string GqlBuildManagedPartitionUnionSql(const GqlElementTableBinding &table,
                                        const vector<const GqlManagedPartition *> &partitions, bool is_vertex) {
	if (partitions.empty()) {
		string sql = "SELECT CAST(NULL AS UBIGINT) AS " + GqlQuoteIdentifier(table.key_column);
		if (is_vertex) {
			sql += ", CAST([] AS VARCHAR[]) AS " + GqlQuoteIdentifier(table.label_column);
		} else {
			sql += ", CAST(NULL AS VARCHAR) AS " + GqlQuoteIdentifier(table.label_column) +
			       ", CAST(NULL AS UBIGINT) AS \"__gql_source_id\", CAST(NULL AS UBIGINT) AS \"__gql_target_id\"";
		}
		for (const auto &property : table.logical_property_types) {
			sql += ", CAST(NULL AS " + property.second + ") AS " + GqlQuoteIdentifier(property.first);
		}
		sql += " WHERE false";
		return sql;
	}
	string sql;
	for (idx_t index = 0; index < partitions.size(); index++) {
		const auto &partition = *partitions[index];
		const auto alias = "gql_part_" + to_string(index);
		if (index > 0) {
			sql += " UNION ALL ";
		}
		sql += "SELECT " + GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(partition.key_column) + " AS " +
		       GqlQuoteIdentifier(table.key_column);
		if (is_vertex) {
			string static_list = "[";
			for (idx_t l = 0; l < partition.static_labels.size(); l++) {
				if (l > 0) {
					static_list += ", ";
				}
				static_list += GqlQuoteLiteral(partition.static_labels[l]);
			}
			static_list += "]::VARCHAR[]";
			if (table.has_dynamic_labels) {
				sql +=
				    ", list_distinct(list_concat(list_filter(" + static_list +
				    ", lambda __gql_l: NOT list_contains(COALESCE(__gql_dl.__gql_removed, []::VARCHAR[]), __gql_l)), "
				    "COALESCE(__gql_dl.__gql_added, []::VARCHAR[]))) AS " +
				    GqlQuoteIdentifier(table.label_column);
			} else {
				sql += ", " + static_list + " AS " + GqlQuoteIdentifier(table.label_column);
			}
		} else {
			auto edge_type = partition.static_labels.empty() ? string() : partition.static_labels[0];
			sql += ", " + GqlQuoteLiteral(edge_type) + "::VARCHAR AS " + GqlQuoteIdentifier(table.label_column) + ", " +
			       GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(partition.source_column) +
			       " AS \"__gql_source_id\", " + GqlQuoteIdentifier(alias) + "." +
			       GqlQuoteIdentifier(partition.target_column) + " AS \"__gql_target_id\"";
		}
		for (const auto &property : table.logical_property_types) {
			auto *col = FindPartitionPropertyColumn(partition, property.first);
			sql += ", " +
			       (col ? GqlQuoteIdentifier(alias) + "." + GqlQuoteIdentifier(*col)
			            : "CAST(NULL AS " + property.second + ")") +
			       " AS " + GqlQuoteIdentifier(property.first);
		}
		sql += " FROM " + GqlQuoteIdentifier(partition.catalog_name) + "." + GqlQuoteIdentifier(partition.schema_name) +
		       "." + GqlQuoteIdentifier(partition.table_name) + " AS " + GqlQuoteIdentifier(alias);
		if (is_vertex && table.has_dynamic_labels) {
			sql += " LEFT JOIN (SELECT vertex_id AS __gql_dl_vid, list(label) FILTER (WHERE op = 1) AS __gql_added, "
			       "list(label) FILTER (WHERE op = 0) AS __gql_removed FROM gql_internal.graph_dynamic_labels WHERE "
			       "graph_id = " +
			       to_string(table.graph_id) +
			       " GROUP BY vertex_id) AS __gql_dl ON __gql_dl.__gql_dl_vid = " + GqlQuoteIdentifier(alias) + "." +
			       GqlQuoteIdentifier(partition.key_column);
		}
	}
	return sql;
}

static GqlElementTableBinding BuildPartitionedManagedBinding(Connection &connection, uint64_t graph_id,
                                                             const string &kind,
                                                             const vector<ReferencedPhysicalBinding> &tables) {
	GqlElementTableBinding result;
	result.graph_id = graph_id;
	const bool is_vertex = kind == "VERTEX";
	if (is_vertex) {
		try {
			auto dyn = GqlQuery(connection, "SELECT 1 FROM gql_internal.graph_dynamic_labels WHERE graph_id = " +
			                                    to_string(graph_id) + " LIMIT 1");
			result.has_dynamic_labels = dyn->RowCount() > 0;
		} catch (const std::exception &) {
			result.has_dynamic_labels = false;
		}
	}
	result.catalog_name = tables[0].table.catalog_name;
	result.schema_name = tables[0].table.schema_name;
	result.table_name = "graph_" + to_string(graph_id) + "_partitioned_" + StringUtil::Lower(kind) + "_union";
	result.ownership = "MANAGED";
	result.key_column = is_vertex ? "__gql_id" : "__gql_edge_id";
	result.label_column = is_vertex ? "__gql_label" : "__gql_type";
	result.label_is_list = is_vertex;
	result.logical_property_types = ReadLogicalProperties(connection, graph_id, kind);
	for (const auto &property : result.logical_property_types) {
		result.property_columns.emplace(property.first, property.first);
	}
	vector<const GqlManagedPartition *> partition_ptrs;
	result.managed_partitions.reserve(tables.size());
	for (const auto &entry : tables) {
		GqlManagedPartition partition;
		partition.element_table_id = entry.table.element_table_id;
		partition.catalog_name = entry.table.catalog_name;
		partition.schema_name = entry.table.schema_name;
		partition.table_name = entry.table.table_name;
		partition.key_column = entry.table.key_column;
		partition.static_labels = entry.table.static_labels;
		partition.property_columns = entry.table.property_columns;
		partition.property_indexes = entry.table.property_indexes;
		partition.source_column = entry.source_column;
		partition.target_column = entry.target_column;
		partition.source_table_id = entry.source_table_id;
		partition.target_table_id = entry.target_table_id;
		for (const auto &idx : entry.table.property_indexes) {
			result.property_indexes.emplace(idx.first, idx.second);
		}
		result.source_tables.push_back({entry.table.catalog_name, entry.table.schema_name, entry.table.table_name});
		result.managed_partitions.push_back(std::move(partition));
	}
	for (const auto &partition : result.managed_partitions) {
		partition_ptrs.push_back(&partition);
	}
	result.relation_sql = GqlBuildManagedPartitionUnionSql(result, partition_ptrs, is_vertex);
	return result;
}

static bool LoadTableGraph(ClientContext &context, const string &graph_name, GqlTableGraphBinding &result) {
	Connection connection(*context.db);
	auto storage =
	    GqlQuery(connection, "SELECT g.graph_id, gs.storage_mode, g.graph_version FROM gql_internal.graphs g JOIN "
	                         "gql_internal.graph_storage gs USING (graph_id) WHERE g.graph_name = " +
	                             GqlQuoteLiteral(graph_name));
	if (storage->RowCount() == 0) {
		throw InvalidInputException("Graph '%s' does not exist", graph_name);
	}
	result.graph_id = storage->GetValue(0, 0).GetValue<uint64_t>();
	result.graph_version = storage->GetValue(2, 0).GetValue<uint64_t>();
	if (storage->GetValue(1, 0).GetValue<string>() != "TABLE_BACKED") {
		return false;
	}

	auto tables =
	    GqlQuery(connection, "SELECT element_table_id, element_kind, catalog_name, schema_name, "
	                         "table_name, "
	                         "key_columns, ownership FROM gql_internal.graph_element_tables WHERE graph_id = " +
	                             to_string(result.graph_id) + " ORDER BY element_kind, element_table_id");
	vector<ReferencedPhysicalBinding> vertex_tables;
	vector<ReferencedPhysicalBinding> edge_tables;
	// Batch label, property, index, and endpoint metadata across all element tables in 4 queries
	// instead of 4 * P separate catalog SQL queries on every cache miss.
	vector<string> all_table_id_strs;
	vector<string> edge_table_id_strs;
	all_table_id_strs.reserve(tables->RowCount());
	for (idx_t row = 0; row < tables->RowCount(); row++) {
		auto id_str = to_string(tables->GetValue(0, row).GetValue<uint64_t>());
		all_table_id_strs.push_back(id_str);
		if (tables->GetValue(1, row).GetValue<string>() == "EDGE") {
			edge_table_id_strs.push_back(id_str);
		}
	}
	const auto all_ids_in = StringUtil::Join(all_table_id_strs, ", ");
	unordered_map<uint64_t, vector<pair<string, string>>> props_by_table;
	unordered_map<uint64_t, vector<pair<string, string>>> indexes_by_table;
	struct LabelMetaRow {
		string mapping_kind;
		string column_name;
		string label_name;
		bool label_is_null = false;
	};
	unordered_map<uint64_t, vector<LabelMetaRow>> labels_by_table;
	struct EndpointMetaRow {
		uint64_t source_table_id = 0;
		uint64_t target_table_id = 0;
		string source_column;
		string target_column;
	};
	unordered_map<uint64_t, EndpointMetaRow> endpoints_by_edge;
	if (!all_table_id_strs.empty()) {
		auto lbl_res = GqlQuery(connection, "SELECT element_table_id, mapping_kind, column_name, label_name FROM "
		                                    "gql_internal.graph_label_mappings WHERE element_table_id IN (" +
		                                        all_ids_in + ")");
		for (idx_t r = 0; r < lbl_res->RowCount(); r++) {
			auto tid = lbl_res->GetValue(0, r).GetValue<uint64_t>();
			LabelMetaRow lr;
			lr.mapping_kind = lbl_res->GetValue(1, r).GetValue<string>();
			if (!lbl_res->GetValue(2, r).IsNull()) {
				lr.column_name = lbl_res->GetValue(2, r).GetValue<string>();
			}
			lr.label_is_null = lbl_res->GetValue(3, r).IsNull();
			if (!lr.label_is_null) {
				lr.label_name = lbl_res->GetValue(3, r).GetValue<string>();
			}
			labels_by_table[tid].push_back(std::move(lr));
		}
		auto prop_res = GqlQuery(connection, "SELECT element_table_id, property_name, column_name FROM "
		                                     "gql_internal.graph_property_mappings WHERE element_table_id IN (" +
		                                         all_ids_in + ")");
		for (idx_t r = 0; r < prop_res->RowCount(); r++) {
			props_by_table[prop_res->GetValue(0, r).GetValue<uint64_t>()].emplace_back(
			    StringUtil::Lower(prop_res->GetValue(1, r).GetValue<string>()),
			    prop_res->GetValue(2, r).GetValue<string>());
		}
		auto idx_res = GqlQuery(connection, "SELECT element_table_id, property_name, index_name FROM "
		                                    "gql_internal.graph_property_indexes WHERE element_table_id IN (" +
		                                        all_ids_in + ")");
		for (idx_t r = 0; r < idx_res->RowCount(); r++) {
			indexes_by_table[idx_res->GetValue(0, r).GetValue<uint64_t>()].emplace_back(
			    StringUtil::Lower(idx_res->GetValue(1, r).GetValue<string>()),
			    idx_res->GetValue(2, r).GetValue<string>());
		}
	}
	if (!edge_table_id_strs.empty()) {
		auto ep_res = GqlQuery(connection, "SELECT edge_table_id, source_vertex_table_id, target_vertex_table_id, "
		                                   "source_columns, target_columns FROM "
		                                   "gql_internal.graph_edge_endpoints WHERE edge_table_id IN (" +
		                                       StringUtil::Join(edge_table_id_strs, ", ") + ")");
		for (idx_t r = 0; r < ep_res->RowCount(); r++) {
			auto eid = ep_res->GetValue(0, r).GetValue<uint64_t>();
			if (endpoints_by_edge.count(eid)) {
				throw InvalidInputException("Table-backed graph '%s' has invalid endpoint metadata", graph_name);
			}
			EndpointMetaRow er;
			er.source_table_id = ep_res->GetValue(1, r).GetValue<uint64_t>();
			er.target_table_id = ep_res->GetValue(2, r).GetValue<uint64_t>();
			er.source_column = ReadSingleColumn(ep_res->GetValue(3, r), "edge source");
			er.target_column = ReadSingleColumn(ep_res->GetValue(4, r), "edge destination");
			endpoints_by_edge.emplace(eid, std::move(er));
		}
	}
	for (idx_t row = 0; row < tables->RowCount(); row++) {
		auto kind = tables->GetValue(1, row).GetValue<string>();
		if (kind != "VERTEX" && kind != "EDGE") {
			throw InvalidInputException("Table-backed graph '%s' contains invalid element table metadata", graph_name);
		}
		ReferencedPhysicalBinding physical;
		auto *target = &physical.table;
		target->element_table_id = tables->GetValue(0, row).GetValue<uint64_t>();
		target->catalog_name = tables->GetValue(2, row).GetValue<string>();
		target->schema_name = tables->GetValue(3, row).GetValue<string>();
		target->table_name = tables->GetValue(4, row).GetValue<string>();
		target->ownership = tables->GetValue(6, row).GetValue<string>();
		// Managed tables live beside this metadata, whose catalog is named after the file.
		if (target->ownership == "MANAGED") {
			target->catalog_name = MetadataDatabase(context)->GetName().GetIdentifierName();
		}
		auto key_columns_value = tables->GetValue(5, row);
		const auto &key_columns = ListValue::GetChildren(key_columns_value);
		if (kind == "EDGE" && target->ownership == "REFERENCED" && key_columns.empty()) {
			target->key_column.clear();
		} else {
			target->key_column = ReadSingleColumn(tables->GetValue(5, row), "element key");
		}
		auto lbl_it = labels_by_table.find(target->element_table_id);
		if (lbl_it != labels_by_table.end()) {
			const auto &lrows = lbl_it->second;
			for (const auto &lr : lrows) {
				if (lr.mapping_kind == "STATIC") {
					if (!target->label_column.empty() || lr.label_is_null) {
						throw InvalidInputException("Table-backed graph contains inconsistent static label metadata");
					}
					target->static_labels.push_back(lr.label_name);
					continue;
				}
				if ((lr.mapping_kind != "SCALAR_COLUMN" && lr.mapping_kind != "LIST_COLUMN") || lrows.size() != 1 ||
				    !target->static_labels.empty()) {
					throw NotImplementedException("Table-backed MATCH does not support mixed label mapping kind '%s'",
					                              lr.mapping_kind);
				}
				target->label_is_list = lr.mapping_kind == "LIST_COLUMN";
				target->label_column = lr.column_name;
			}
		}
		auto prop_it = props_by_table.find(target->element_table_id);
		if (prop_it != props_by_table.end()) {
			for (const auto &pr : prop_it->second) {
				target->property_columns.emplace(pr.first, pr.second);
			}
		}
		auto idx_it = indexes_by_table.find(target->element_table_id);
		if (idx_it != indexes_by_table.end()) {
			for (const auto &ir : idx_it->second) {
				target->property_indexes.emplace(ir.first, ir.second);
			}
		}
		if (kind == "EDGE") {
			auto ep_it = endpoints_by_edge.find(target->element_table_id);
			if (ep_it == endpoints_by_edge.end()) {
				throw InvalidInputException("Table-backed graph '%s' has invalid endpoint metadata", graph_name);
			}
			physical.source_table_id = ep_it->second.source_table_id;
			physical.target_table_id = ep_it->second.target_table_id;
			physical.source_column = ep_it->second.source_column;
			physical.target_column = ep_it->second.target_column;
			edge_tables.push_back(std::move(physical));
		} else {
			vertex_tables.push_back(std::move(physical));
		}
	}
	if (vertex_tables.empty() || edge_tables.empty()) {
		throw InvalidInputException("Table-backed graph '%s' must contain vertex and edge tables", graph_name);
	}
	unordered_set<uint64_t> vertex_table_ids;
	for (const auto &vertex : vertex_tables) {
		vertex_table_ids.insert(vertex.table.element_table_id);
	}
	for (const auto &edge : edge_tables) {
		if (vertex_table_ids.find(edge.source_table_id) == vertex_table_ids.end() ||
		    vertex_table_ids.find(edge.target_table_id) == vertex_table_ids.end()) {
			throw InvalidInputException("Table-backed graph '%s' has invalid endpoint table metadata", graph_name);
		}
	}
	auto source = GqlQuery(connection, "SELECT source_kind, source_catalog, snapshot_policy, pinned_snapshot_id, "
	                                   "access_mode, schema_fingerprint FROM "
	                                   "gql_internal.graph_sources WHERE graph_id = " +
	                                       to_string(result.graph_id));
	if (source->RowCount() == 1) {
		result.source_kind = source->GetValue(0, 0).GetValue<string>();
		result.source_catalog = source->GetValue(1, 0).GetValue<string>();
		result.snapshot_policy = source->GetValue(2, 0).GetValue<string>();
		if (!source->GetValue(3, 0).IsNull()) {
			result.has_pinned_snapshot = true;
			result.pinned_snapshot_id = source->GetValue(3, 0).GetValue<uint64_t>();
		}
		result.access_mode = source->GetValue(4, 0).GetValue<string>();
		auto registered_fingerprint = source->GetValue(5, 0).GetValue<string>();
		try {
			if (StringUtil::CIEquals(result.snapshot_policy, "PINNED")) {
				if (!StringUtil::CIEquals(result.source_kind, "DUCKLAKE") || !result.has_pinned_snapshot) {
					throw InvalidInputException("Pinned graph '%s' has incomplete DuckLake snapshot metadata",
					                            graph_name);
				}
				auto observed = ReadReferencedDuckLakeSnapshot(connection, result.source_catalog);
				if (observed != result.pinned_snapshot_id) {
					throw InvalidInputException(
					    "Pinned graph '%s' requires DuckLake catalog '%s' attached with SNAPSHOT_VERSION %llu; "
					    "observed snapshot %llu",
					    graph_name, result.source_catalog, result.pinned_snapshot_id, observed);
				}
			}
			auto current_fingerprint =
			    GqlBuildReferencedSchemaFingerprint(connection, result.graph_id, result.source_kind);
			if (registered_fingerprint != current_fingerprint) {
				throw InvalidInputException("Referenced graph '%s' source schema or table identity changed; recreate "
				                            "the graph mapping",
				                            graph_name);
			}
		} catch (const InvalidInputException &) {
			throw;
		} catch (const std::exception &error) {
			throw InvalidInputException("Referenced graph '%s' source schema validation failed: %s", graph_name,
			                            error.what());
		}
	} else if (source->RowCount() != 0) {
		throw InvalidInputException("Table-backed graph '%s' contains duplicate source metadata", graph_name);
	}
	if (StringUtil::CIEquals(result.source_kind, "DUCKLAKE") && context.transaction.IsAutoCommit()) {
		auto type =
		    GqlQuery(connection,
		             "SELECT lower(type), database_oid::UBIGINT FROM duckdb_databases() WHERE lower(database_name)=" +
		                 GqlQuoteLiteral(StringUtil::Lower(result.source_catalog)));
		if (type->RowCount() == 1 && type->GetValue(0, 0).GetValue<string>() == "ducklake") {
			result.cached_reference_ids = true;
			result.source_catalog_id = type->GetValue(1, 0).GetValue<uint64_t>();
			result.source_snapshot_id = ReadReferencedDuckLakeSnapshot(connection, result.source_catalog);
		}
	}

	const bool referenced = vertex_tables[0].table.ownership == "REFERENCED";
	const bool partitioned_managed =
	    !referenced && (vertex_tables.size() > 1 || edge_tables.size() > 1 ||
	                    !vertex_tables[0].table.static_labels.empty() || !edge_tables[0].table.static_labels.empty() ||
	                    vertex_tables[0].table.label_column.empty() || edge_tables[0].table.label_column.empty());
	if (!referenced && !partitioned_managed) {
		result.vertex = std::move(vertex_tables[0].table);
		result.edge = std::move(edge_tables[0].table);
		result.edge_source_column = edge_tables[0].source_column;
		result.edge_target_column = edge_tables[0].target_column;
	} else if (partitioned_managed) {
		result.vertex = BuildPartitionedManagedBinding(connection, result.graph_id, "VERTEX", vertex_tables);
		result.edge = BuildPartitionedManagedBinding(connection, result.graph_id, "EDGE", edge_tables);
		result.edge_source_column = "__gql_source_id";
		result.edge_target_column = "__gql_target_id";
	} else {
		result.vertex = BuildReferencedUnion(connection, result.graph_id, "VERTEX", vertex_tables, vertex_tables,
		                                     graph_name, false, result.source_snapshot_id, result.cached_reference_ids);
		result.edge = BuildReferencedUnion(connection, result.graph_id, "EDGE", edge_tables, vertex_tables, graph_name,
		                                   false, result.source_snapshot_id, result.cached_reference_ids);
		result.keyed_ids =
		    result.cached_reference_ids &&
		    AssignKeyedIds(connection, vertex_tables, result.source_snapshot_id, result.vertex_key_limit) &&
		    AssignKeyedIds(connection, edge_tables, result.source_snapshot_id, result.edge_key_limit);
		if (result.keyed_ids) {
			BuildKeyedRelation(connection, result.graph_id, "VERTEX", vertex_tables, vertex_tables,
			                   result.source_snapshot_id, result.vertex);
			BuildKeyedRelation(connection, result.graph_id, "EDGE", edge_tables, vertex_tables,
			                   result.source_snapshot_id, result.edge);
		} else if (result.cached_reference_ids) {
			result.vertex.referenced_fetch_sql =
			    BuildReferencedUnion(connection, result.graph_id, "VERTEX", vertex_tables, vertex_tables, graph_name,
			                         true, result.source_snapshot_id)
			        .relation_sql;
		}
		result.edge_source_column = "__gql_source_id";
		result.edge_target_column = "__gql_target_id";
	}
	const bool is_ducklake = StringUtil::CIEquals(result.source_kind, "DUCKLAKE");
	const bool is_managed = StringUtil::CIEquals(result.vertex.ownership, "MANAGED") &&
	                        StringUtil::CIEquals(result.edge.ownership, "MANAGED");
	result.capabilities.partitioned =
	    result.vertex.IsPartitionedManaged() || result.vertex.referenced_sources.size() > 1;
	result.capabilities.owns_tables = is_managed;
	result.capabilities.dense_slab_ids = is_managed && result.vertex.IsPartitionedManaged();
	result.capabilities.has_art_indexes = !is_ducklake;
	result.capabilities.has_dynamic_labels = result.vertex.has_dynamic_labels;
	result.capabilities.supports_cdf_delta = is_ducklake;
	result.capabilities.supports_time_travel = is_ducklake;
	return true;
}

bool GqlReferencedKeyIsUnique(const GqlElementTableBinding &table, const string &property) {
	if (table.referenced_sources.size() != 1)
		return false;
	const auto &source = table.referenced_sources[0];
	for (const auto &entry : source.property_columns) {
		if (StringUtil::CIEquals(entry.first, property) && StringUtil::CIEquals(entry.second, source.key_column))
			return true;
	}
	return false;
}

vector<idx_t> GqlMatchingReferencedSources(const GqlElementTableBinding &table, const string &label_spec) {
	vector<idx_t> result;
	const auto required = StringUtil::Split(label_spec, ';');
	for (idx_t index = 0; index < table.referenced_sources.size(); index++) {
		const auto &labels = table.referenced_sources[index].labels;
		const bool matches = std::all_of(required.begin(), required.end(), [&](const string &label) {
			return label.empty() || std::any_of(labels.begin(), labels.end(), [&](const string &candidate) {
				       return StringUtil::CIEquals(candidate, label);
			       });
		});
		if (matches) {
			result.push_back(index);
		}
	}
	return result;
}

idx_t GqlEstimateReferencedRows(const GqlElementTableBinding &table, const string &label_spec,
                                const string &equal_property) {
	//! The share of a table that one value of an ordinary property is taken to select.
	static constexpr idx_t VALUES_PER_PROPERTY = 100;
	idx_t result = 0;
	for (const auto index : GqlMatchingReferencedSources(table, label_spec)) {
		const auto &source = table.referenced_sources[index];
		if (!source.row_count.IsValid()) {
			return DConstants::INVALID_INDEX;
		}
		auto rows = source.row_count.GetIndex();
		if (!equal_property.empty()) {
			bool mapped = false, is_key = false;
			for (const auto &entry : source.property_columns) {
				if (StringUtil::CIEquals(entry.first, equal_property)) {
					mapped = true;
					is_key = StringUtil::CIEquals(entry.second, source.key_column);
				}
			}
			rows = !mapped ? 0 : is_key ? MinValue<idx_t>(rows, 1) : MinValue(rows, rows / VALUES_PER_PROPERTY + 1);
		}
		result += rows;
	}
	return result;
}

} // namespace duckdb
