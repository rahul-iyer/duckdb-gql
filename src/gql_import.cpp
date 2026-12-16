#include "gql_import.hpp"

#include "gql_catalog.hpp"
#include "gql_sql_utils.hpp"
#include "gql_storage.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"

namespace duckdb {

static constexpr const char *IMPORT_ROW_ID = "__gql_import_row_id";

enum class GraphHeaderFieldRole : uint8_t { PROPERTY, ID, LABEL, START_ID, END_ID, TYPE };

struct GraphHeaderField {
	string column_name;
	string property_name;
	string declared_type;
	string id_group;
	LogicalType source_type;
	GraphHeaderFieldRole role = GraphHeaderFieldRole::PROPERTY;
};

struct GraphHeaderSchema {
	GraphHeaderField id;
	GraphHeaderField start_id;
	GraphHeaderField end_id;
	vector<GraphHeaderField> labels;
	vector<GraphHeaderField> types;
	vector<GraphHeaderField> properties;
	bool has_id = false;
	bool has_start_id = false;
	bool has_end_id = false;
};

struct CopyGraphState : GlobalTableFunctionState {
	bool done = false;
};

static unique_ptr<GlobalTableFunctionState> CopyGraphInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<CopyGraphState>();
}

static string Trimmed(string value) {
	StringUtil::Trim(value);
	return value;
}

static idx_t ScalarCount(Connection &connection, const string &sql) {
	auto result = GqlQuery(connection, sql);
	return result->GetValue(0, 0).GetValue<idx_t>();
}

static bool EndsWith(const string &value, const string &suffix) {
	return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static bool ParseSpecialField(const string &raw_name, const string &marker, string &prefix, string &group) {
	auto upper = StringUtil::Upper(raw_name);
	auto marker_position = upper.find(marker);
	if (marker_position == string::npos) {
		return false;
	}
	auto suffix_position = marker_position + marker.size();
	if (suffix_position < upper.size() && upper[suffix_position] == '(') {
		auto close = upper.find(')', suffix_position + 1);
		if (close == string::npos || close + 1 != upper.size()) {
			return false;
		}
		group = Trimmed(raw_name.substr(suffix_position + 1, close - suffix_position - 1));
		suffix_position = close + 1;
	}
	if (suffix_position != upper.size()) {
		return false;
	}
	prefix = Trimmed(raw_name.substr(0, marker_position));
	return true;
}

static GraphHeaderField ParseField(const string &column_name, const LogicalType &source_type) {
	GraphHeaderField result;
	result.column_name = column_name;
	result.source_type = source_type;
	string header = Trimmed(column_name);
	auto options = header.find('{');
	if (options != string::npos) {
		if (header.back() != '}') {
			throw InvalidInputException("Invalid graph-header field '%s'", column_name);
		}
		header = Trimmed(header.substr(0, options));
	}

	string prefix;
	string group;
	if (ParseSpecialField(header, ":START_ID", prefix, group)) {
		result.role = GraphHeaderFieldRole::START_ID;
		result.id_group = group;
		return result;
	}
	if (ParseSpecialField(header, ":END_ID", prefix, group)) {
		result.role = GraphHeaderFieldRole::END_ID;
		result.id_group = group;
		return result;
	}
	if (ParseSpecialField(header, ":LABEL", prefix, group)) {
		result.role = GraphHeaderFieldRole::LABEL;
		return result;
	}
	if (ParseSpecialField(header, ":TYPE", prefix, group)) {
		result.role = GraphHeaderFieldRole::TYPE;
		return result;
	}
	if (ParseSpecialField(header, ":ID", prefix, group)) {
		result.role = GraphHeaderFieldRole::ID;
		result.property_name = StringUtil::Lower(prefix);
		result.id_group = group;
		return result;
	}

	auto separator = header.rfind(':');
	if (separator == string::npos) {
		result.property_name = StringUtil::Lower(header);
	} else {
		result.property_name = StringUtil::Lower(Trimmed(header.substr(0, separator)));
		result.declared_type = StringUtil::Lower(Trimmed(header.substr(separator + 1)));
	}
	if (result.property_name.empty()) {
		throw InvalidInputException("Graph-header property field '%s' has no property name", column_name);
	}
	return result;
}

static GraphHeaderSchema ReadSchema(Connection &connection, const string &table_name, bool relationships) {
	auto result = GqlQuery(connection, "SELECT * FROM " + GqlQuoteIdentifier(table_name) + " LIMIT 0");
	GraphHeaderSchema schema;
	for (idx_t index = 0; index < result->GetNames().size(); index++) {
		if (result->GetNames()[index] == IMPORT_ROW_ID) {
			continue;
		}
		auto field = ParseField(result->GetNames()[index].GetIdentifierName(), result->GetTypes()[index]);
		if (field.role != GraphHeaderFieldRole::PROPERTY && field.source_type.IsNested()) {
			throw InvalidInputException("Graph structural field '%s' must be scalar in the initial importer",
			                            field.column_name);
		}
		switch (field.role) {
		case GraphHeaderFieldRole::ID:
			if (relationships) {
				throw InvalidInputException("Relationship :ID fields are not supported by the graph-header importer");
			}
			if (schema.has_id) {
				throw InvalidInputException("Graph-header node input must contain exactly one :ID field");
			}
			schema.id = field;
			schema.has_id = true;
			if (!field.property_name.empty()) {
				schema.properties.push_back(field);
			}
			break;
		case GraphHeaderFieldRole::START_ID:
			if (!relationships || schema.has_start_id) {
				throw InvalidInputException("Graph-header relationship input must contain exactly one :START_ID field");
			}
			schema.start_id = field;
			schema.has_start_id = true;
			break;
		case GraphHeaderFieldRole::END_ID:
			if (!relationships || schema.has_end_id) {
				throw InvalidInputException("Graph-header relationship input must contain exactly one :END_ID field");
			}
			schema.end_id = field;
			schema.has_end_id = true;
			break;
		case GraphHeaderFieldRole::LABEL:
			if (relationships) {
				throw InvalidInputException("Use :TYPE, not :LABEL, for graph-header relationships");
			}
			schema.labels.push_back(field);
			break;
		case GraphHeaderFieldRole::TYPE:
			if (!relationships) {
				throw InvalidInputException("Graph-header node input cannot contain a :TYPE field");
			}
			schema.types.push_back(field);
			break;
		case GraphHeaderFieldRole::PROPERTY:
			schema.properties.push_back(field);
			break;
		}
	}
	if (!relationships && !schema.has_id) {
		throw InvalidInputException("Graph-header node input requires one :ID field");
	}
	if (relationships && (!schema.has_start_id || !schema.has_end_id || schema.types.size() != 1)) {
		throw InvalidInputException(
		    "Graph-header relationship input requires :START_ID, :END_ID, and exactly one :TYPE field");
	}
	return schema;
}

static string ScanExpression(const string &path, const string &format) {
	if (format == "csv") {
		return "read_csv(" + GqlQuoteLiteral(path) + ", header = true, auto_detect = true, all_varchar = true)";
	}
	return "read_parquet(" + GqlQuoteLiteral(path) + ")";
}

static void CreateRawTable(Connection &connection, const string &table_name, const string &path, const string &format) {
	GqlQuery(connection, "CREATE TEMP TABLE " + GqlQuoteIdentifier(table_name) +
	                         " AS SELECT row_number() OVER ()::UBIGINT AS " + GqlQuoteIdentifier(IMPORT_ROW_ID) +
	                         ", * FROM " + ScanExpression(path, format));
}

static string Column(const string &alias, const GraphHeaderField &field) {
	return alias + "." + GqlQuoteIdentifier(field.column_name);
}

static string ExternalId(const string &alias, const GraphHeaderField &field) {
	return "CAST(" + Column(alias, field) + " AS VARCHAR)";
}

struct CopyGraphBindData : TableFunctionData {
	CopyGraphBindData(string graph_name_p, string vertex_path_p, string edge_path_p, bool validate_p)
	    : graph_name(std::move(graph_name_p)), vertex_path(std::move(vertex_path_p)), edge_path(std::move(edge_path_p)),
	      validate(validate_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<CopyGraphBindData>(graph_name, vertex_path, edge_path, validate);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto other = dynamic_cast<const CopyGraphBindData *>(&other_p);
		return other && graph_name == other->graph_name && vertex_path == other->vertex_path &&
		       edge_path == other->edge_path && validate == other->validate;
	}

	string graph_name;
	string vertex_path;
	string edge_path;
	bool validate;
};

static unique_ptr<FunctionData> CopyGraphBind(ClientContext &, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 4 || input.inputs[0].IsNull() || input.inputs[1].IsNull() || input.inputs[2].IsNull() ||
	    input.inputs[3].IsNull()) {
		throw BinderException("COPY GRAPH requires a graph, vertex file, edge file, and validation mode");
	}
	auto graph_name = input.inputs[0].GetValue<string>();
	auto vertex_path = input.inputs[1].GetValue<string>();
	auto edge_path = input.inputs[2].GetValue<string>();
	if (graph_name.empty() || vertex_path.empty() || edge_path.empty()) {
		throw BinderException("COPY GRAPH graph and file names cannot be empty");
	}
	names = {"success", "graph_name", "vertex_count", "edge_count"};
	return_types = {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT};
	return make_uniq<CopyGraphBindData>(graph_name, vertex_path, edge_path, input.inputs[3].GetValue<bool>());
}

static string InferFileFormat(const string &path) {
	auto lower = StringUtil::Lower(path);
	if (EndsWith(lower, ".parquet")) {
		return "parquet";
	}
	if (EndsWith(lower, ".csv") || EndsWith(lower, ".csv.gz") || EndsWith(lower, ".csv.zst")) {
		return "csv";
	}
	throw InvalidInputException("COPY GRAPH cannot infer the format of '%s'; expected CSV, CSV.GZ, CSV.ZST, or "
	                            "Parquet",
	                            path);
}

static string NativeValueExpression(const GraphHeaderField &field, const string &alias) {
	auto source = Column(alias, field);
	auto type = StringUtil::Lower(field.declared_type);
	if (EndsWith(type, "[]")) {
		auto element_type = type.substr(0, type.size() - 2);
		string target_type;
		if (element_type == "boolean" || element_type == "bool") {
			target_type = "BOOLEAN";
		} else if (element_type == "byte" || element_type == "short" || element_type == "int" ||
		           element_type == "integer" || element_type == "long") {
			target_type = "BIGINT";
		} else if (element_type == "float" || element_type == "double") {
			target_type = "DOUBLE";
		} else if (element_type == "string" || element_type == "char") {
			target_type = "VARCHAR";
		} else {
			throw InvalidInputException("COPY GRAPH list property type '%s' is not supported yet", field.declared_type);
		}
		if (field.source_type.id() == LogicalTypeId::LIST) {
			return "CAST(" + source + " AS " + target_type + "[])";
		}
		return "CASE WHEN " + source + " IS NULL THEN NULL WHEN " + source + " = '' THEN []::" + target_type +
		       "[] ELSE list_transform(string_split(" + source + ", ';'), lambda item: CAST(item AS " + target_type +
		       ")) END";
	}
	if (type.empty()) {
		return "CAST(" + source + " AS " + field.source_type.ToString() + ")";
	}
	if (type == "boolean" || type == "bool") {
		return "CAST(" + source + " AS BOOLEAN)";
	}
	if (type == "byte" || type == "short" || type == "int" || type == "integer" || type == "long") {
		return "CAST(" + source + " AS BIGINT)";
	}
	if (type == "float" || type == "double") {
		return "CAST(" + source + " AS DOUBLE)";
	}
	if (type == "string" || type == "char") {
		return "CAST(" + source + " AS VARCHAR)";
	}
	if (type == "variant") {
		auto payload = "substring(" + source + ", 3)";
		return "CASE WHEN " + source + " IS NULL THEN NULL WHEN left(" + source + ", 2) = 'i:' THEN CAST(CAST(" +
		       payload + " AS BIGINT) AS VARIANT) WHEN left(" + source + ", 2) = 'd:' THEN CAST(CAST(" + payload +
		       " AS DOUBLE) AS VARIANT) WHEN left(" + source + ", 2) = 'b:' THEN CAST(CAST(" + payload +
		       " AS BOOLEAN) AS VARIANT) WHEN left(" + source + ", 2) = 's:' THEN CAST(" + payload +
		       " AS VARIANT) ELSE error('Invalid COPY GRAPH VARIANT encoding') END";
	}
	if (type == "date") {
		return "CAST(" + source + " AS DATE)";
	}
	if (type == "localtime") {
		return "CAST(" + source + " AS TIME_NS)";
	}
	if (type == "localdatetime") {
		return "CAST(" + source + " AS TIMESTAMP_NS)";
	}
	if (type == "datetime") {
		return "CAST(" + source + " AS TIMESTAMPTZ)";
	}
	throw InvalidInputException("COPY GRAPH property type '%s' is not supported yet", field.declared_type);
}

static void ValidateNativeProperties(const vector<GraphHeaderField> &properties, const char *kind) {
	unordered_set<string> names;
	for (const auto &property : properties) {
		if (StringUtil::StartsWith(property.property_name, "__gql_")) {
			throw InvalidInputException("COPY GRAPH %s property '%s' uses the reserved __gql_ prefix", kind,
			                            property.property_name);
		}
		if (!names.insert(property.property_name).second) {
			throw InvalidInputException("COPY GRAPH %s property '%s' is declared more than once", kind,
			                            property.property_name);
		}
	}
}

static string NativePropertyProjection(const vector<GraphHeaderField> &properties, const string &alias) {
	string result;
	for (const auto &property : properties) {
		result += ", " + NativeValueExpression(property, alias) + " AS " + GqlQuoteIdentifier(property.property_name);
	}
	return result;
}

static string NativeLabelExpression(const GraphHeaderSchema &schema, const string &alias) {
	if (schema.labels.empty()) {
		return "[]::VARCHAR[]";
	}
	auto label = "CAST(" + Column(alias, schema.labels[0]) + " AS VARCHAR)";
	return "CASE WHEN " + label + " IS NULL OR trim(" + label +
	       ") = '' THEN []::VARCHAR[] ELSE list_filter(list_transform(string_split(" + label +
	       ", ';'), lambda item: lower(trim(item))), lambda item: item <> '') END";
}

static void ValidateNativeInput(Connection &connection, const GraphHeaderSchema &nodes,
                                const GraphHeaderSchema &edges) {
	if (nodes.labels.size() > 1) {
		throw InvalidInputException("COPY GRAPH currently supports at most one node :LABEL column");
	}
	auto node_id = ExternalId("n", nodes.id);
	auto node_validation =
	    GqlQuery(connection, "SELECT count(*), count(*) FILTER (WHERE " + node_id + " IS NULL OR trim(" + node_id +
	                             ") = ''), count(DISTINCT " + node_id + ") FROM gql_copy_nodes n");
	auto node_count = node_validation->GetValue(0, 0).GetValue<int64_t>();
	if (node_validation->GetValue(1, 0).GetValue<int64_t>() != 0) {
		throw InvalidInputException("Graph-header node :ID values must be non-null and non-empty");
	}
	if (node_validation->GetValue(2, 0).GetValue<int64_t>() != node_count) {
		throw InvalidInputException("Graph-header node :ID values must be unique");
	}
	auto relationship_type = ExternalId("r", edges.types[0]);
	auto start_id = ExternalId("r", edges.start_id);
	auto end_id = ExternalId("r", edges.end_id);
	auto edge_validation = GqlQuery(
	    connection, "SELECT count(*) FILTER (WHERE " + relationship_type + " IS NULL OR trim(" + relationship_type +
	                    ") = '' OR contains(" + relationship_type + ", ';')), count(*) FILTER (WHERE " + start_id +
	                    " IS NULL OR " + end_id + " IS NULL OR n." + GqlQuoteIdentifier(IMPORT_ROW_ID) +
	                    " IS NULL OR n2." + GqlQuoteIdentifier(IMPORT_ROW_ID) +
	                    " IS NULL) FROM gql_copy_edges r LEFT JOIN gql_copy_nodes n ON " + start_id + " = " + node_id +
	                    " LEFT JOIN gql_copy_nodes n2 ON " + end_id + " = " + ExternalId("n2", nodes.id));
	if (edge_validation->GetValue(0, 0).GetValue<int64_t>() != 0) {
		throw InvalidInputException("COPY GRAPH relationship :TYPE values must contain exactly one non-empty type");
	}
	if (edge_validation->GetValue(1, 0).GetValue<int64_t>() != 0) {
		throw InvalidInputException("COPY GRAPH relationship endpoints must reference imported node :ID values");
	}
}

GqlFanoutStatistics GqlLoadFanoutStatistics(ClientContext &context, uint64_t graph_id) {
	GqlFanoutStatistics result;
	// A separate connection cannot observe the caller's uncommitted mutations.
	if (!context.transaction.IsAutoCommit()) {
		return result;
	}
	Connection connection(*context.db);
	auto rows =
	    GqlQuery(connection, "SELECT edge_label, edge_count, source_count, target_count, max_out_degree, max_in_degree "
	                         "FROM gql_internal.graph_fanout_statistics s JOIN gql_internal.graphs g "
	                         "ON s.graph_id = g.graph_id AND s.graph_version = g.graph_version WHERE s.graph_id = " +
	                             to_string(graph_id));
	for (idx_t row = 0; row < rows->RowCount(); row++) {
		auto &stats = result[rows->GetValue(0, row).GetValue<string>()];
		stats.edge_count = rows->GetValue(1, row).GetValue<uint64_t>();
		stats.outgoing_vertex_count = rows->GetValue(2, row).GetValue<uint64_t>();
		stats.incoming_vertex_count = rows->GetValue(3, row).GetValue<uint64_t>();
		stats.max_outgoing_degree = rows->GetValue(4, row).GetValue<uint64_t>();
		stats.max_incoming_degree = rows->GetValue(5, row).GetValue<uint64_t>();
	}
	return result;
}

// Use the import transaction so COPY publishes data and statistics together.
static idx_t AnalyzeGraphTables(Connection &connection, const string &graph_name) {
	auto graph = GqlQuery(connection, "SELECT graph_id, graph_version FROM gql_internal.graphs WHERE graph_name = " +
	                                      GqlQuoteLiteral(graph_name));
	if (graph->RowCount() == 0) {
		throw InvalidInputException("Graph '%s' does not exist", graph_name);
	}
	auto tables = GqlQuery(connection, "SELECT DISTINCT catalog_name, schema_name, table_name, ownership, element_kind, "
	                                   "element_table_id FROM gql_internal.graph_element_tables WHERE graph_id = " +
	                                       graph->GetValue(0, 0).ToString());
	for (idx_t row = 0; row < tables->RowCount(); row++) {
		if (tables->GetValue(3, row).GetValue<string>() == "REFERENCED") {
			throw NotImplementedException(
			    "ANALYZE GRAPH supports managed graphs; analyze referenced source tables directly");
		}
	}
	for (idx_t row = 0; row < tables->RowCount(); row++) {
		GqlQuery(connection, "ANALYZE " + GqlQuoteIdentifier(tables->GetValue(0, row).GetValue<string>()) + "." +
		                         GqlQuoteIdentifier(tables->GetValue(1, row).GetValue<string>()) + "." +
		                         GqlQuoteIdentifier(tables->GetValue(2, row).GetValue<string>()));
	}
	auto graph_id = graph->GetValue(0, 0).ToString();
	GqlQuery(connection, "DELETE FROM gql_internal.graph_fanout_statistics WHERE graph_id = " + graph_id);
	vector<string> edge_unions;
	for (idx_t row = 0; row < tables->RowCount(); row++) {
		if (tables->GetValue(4, row).GetValue<string>() != "EDGE") {
			continue;
		}
		auto table = GqlQuoteIdentifier(tables->GetValue(0, row).GetValue<string>()) + "." +
		             GqlQuoteIdentifier(tables->GetValue(1, row).GetValue<string>()) + "." +
		             GqlQuoteIdentifier(tables->GetValue(2, row).GetValue<string>());
		auto element_table_id = tables->GetValue(5, row).ToString();
		auto label_meta = GqlQuery(connection, "SELECT mapping_kind, column_name, label_name FROM "
		                                       "gql_internal.graph_label_mappings WHERE element_table_id = " +
		                                           element_table_id);
		if (label_meta->RowCount() == 0) {
			continue;
		}
		string label_expr = "__gql_type";
		if (label_meta->RowCount() == 1 && label_meta->GetValue(0, 0).GetValue<string>() == "STATIC") {
			label_expr = GqlQuoteLiteral(label_meta->GetValue(2, 0).GetValue<string>());
		} else if (label_meta->RowCount() == 1 && !label_meta->GetValue(1, 0).IsNull()) {
			label_expr = GqlQuoteIdentifier(label_meta->GetValue(1, 0).GetValue<string>());
		}
		edge_unions.push_back("SELECT " + label_expr + " AS label, __gql_source_id, __gql_target_id FROM " + table);
	}
	if (!edge_unions.empty()) {
		auto all_edges = "(" + StringUtil::Join(edge_unions, " UNION ALL ") + ")";
		// Aggregate each direction independently: no adjacency build and no
		// source/target cross product. Parallel edges and self loops count.
		GqlQuery(
		    connection,
		    "INSERT INTO gql_internal.graph_fanout_statistics "
		    "WITH all_e AS " +
		        all_edges +
		        ", outgoing AS (SELECT label, __gql_source_id, count(*) AS degree FROM all_e "
		        "GROUP BY 1, 2), incoming AS (SELECT label, __gql_target_id, count(*) AS degree FROM all_e "
		        "GROUP BY 1, 2), o AS (SELECT label, sum(degree) AS edges, count(*) AS sources, max(degree) AS "
		        "max_degree "
		        "FROM outgoing GROUP BY label), i AS (SELECT label, count(*) AS targets, max(degree) AS max_degree "
		        "FROM incoming GROUP BY label) SELECT " +
		        graph_id + ", " + graph->GetValue(1, 0).ToString() +
		        ", o.label, o.edges, o.sources, i.targets, o.max_degree, i.max_degree FROM o JOIN i USING (label)");
	}
	return tables->RowCount();
}

struct AnalyzeGraphBindData : TableFunctionData {
	explicit AnalyzeGraphBindData(string name) : graph_name(std::move(name)) {
	}
	string graph_name;
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<AnalyzeGraphBindData>(graph_name);
	}
	bool Equals(const FunctionData &other) const override {
		auto data = dynamic_cast<const AnalyzeGraphBindData *>(&other);
		return data && data->graph_name == graph_name;
	}
};

static unique_ptr<FunctionData> AnalyzeGraphBind(ClientContext &, TableFunctionBindInput &input,
                                                 vector<LogicalType> &types, vector<Identifier> &names) {
	names = {"success", "graph_name", "tables_analyzed"};
	types = {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::UBIGINT};
	return make_uniq<AnalyzeGraphBindData>(input.inputs[0].GetValue<string>());
}

static void AnalyzeGraph(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CopyGraphState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("ANALYZE GRAPH is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<AnalyzeGraphBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	connection.BeginTransaction();
	idx_t table_count;
	try {
		table_count = AnalyzeGraphTables(connection, data.graph_name);
		connection.Commit();
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(true));
	output.SetValue(1, 0, Value(data.graph_name));
	output.SetValue(2, 0, Value::UBIGINT(table_count));
	state.done = true;
}

TableFunction GqlAnalyzeGraphFunction() {
	TableFunction function("gql_analyze_graph_native", {LogicalType::VARCHAR}, AnalyzeGraph);
	function.bind = AnalyzeGraphBind;
	function.init_global = CopyGraphInit;
	return function;
}

static void CopyGraph(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CopyGraphState>();
	if (state.done) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException("COPY GRAPH is not eligible inside an explicit transaction");
	}
	auto &data = input.bind_data->Cast<CopyGraphBindData>();
	Connection connection(*context.db);
	GqlEnsureStorage(connection);
	idx_t vertex_count = 0;
	idx_t edge_count = 0;
	string qualified_vertex;
	string qualified_edge;
	connection.BeginTransaction();
	try {
		auto graph =
		    GqlQuery(connection, "SELECT g.graph_id, gs.storage_mode, "
		                         "(SELECT count(*) FROM gql_internal.graph_element_tables et WHERE et.graph_id = "
		                         "g.graph_id) FROM gql_internal.graphs g JOIN gql_internal.graph_storage gs "
		                         "USING (graph_id) WHERE g.graph_name = " +
		                             GqlQuoteLiteral(data.graph_name));
		if (graph->RowCount() == 0) {
			throw InvalidInputException("Graph '%s' does not exist; create it before COPY GRAPH", data.graph_name);
		}
		if (graph->GetValue(1, 0).GetValue<string>() != "EMPTY" || graph->GetValue(2, 0).GetValue<int64_t>() != 0) {
			throw InvalidInputException("Graph '%s' must be empty before COPY GRAPH", data.graph_name);
		}
		auto graph_id = graph->GetValue(0, 0).GetValue<uint64_t>();
		CreateRawTable(connection, "gql_copy_nodes", data.vertex_path, InferFileFormat(data.vertex_path));
		CreateRawTable(connection, "gql_copy_edges", data.edge_path, InferFileFormat(data.edge_path));
		auto nodes = ReadSchema(connection, "gql_copy_nodes", false);
		auto edges = ReadSchema(connection, "gql_copy_edges", true);
		if (edges.start_id.id_group != nodes.id.id_group || edges.end_id.id_group != nodes.id.id_group) {
			throw InvalidInputException("COPY GRAPH relationship ID groups must match the node :ID group");
		}
		if (nodes.labels.size() > 1) {
			throw InvalidInputException("COPY GRAPH currently supports at most one node :LABEL column");
		}
		ValidateNativeProperties(nodes.properties, "vertex");
		ValidateNativeProperties(edges.properties, "edge");
		if (data.validate) {
			ValidateNativeInput(connection, nodes, edges);
		}

		GqlQuery(connection, "CREATE SCHEMA IF NOT EXISTS gql_data");
		auto current_catalog = GqlQuery(connection, "SELECT current_database()")->GetValue(0, 0).GetValue<string>();
		string managed_storage = "partitioned";
		context.TryGetCurrentSetting("gql_managed_storage", managed_storage);

		auto start_id = ExternalId("r", edges.start_id);
		auto end_id = ExternalId("r", edges.end_id);
		auto relationship_type = ExternalId("r", edges.types[0]);
		auto normalized_relationship_type =
		    "CASE WHEN " + relationship_type + " IS NULL OR trim(" + relationship_type + ") = '' OR contains(" +
		    relationship_type +
		    ", ';') THEN error('COPY GRAPH relationship :TYPE values must contain exactly one non-empty type') "
		    "ELSE lower(trim(" +
		    relationship_type + ")) END";

		if (managed_storage == "partitioned") {
			auto label_expr = NativeLabelExpression(nodes, "n");
			auto format_label_list = [](const vector<string> &labels) {
				string out = "[";
				for (idx_t i = 0; i < labels.size(); i++) {
					if (i > 0) {
						out += ", ";
					}
					out += GqlQuoteLiteral(labels[i]);
				}
				out += "]::VARCHAR[]";
				return out;
			};
			auto is_temporal_type = [](const LogicalType &type) {
				switch (type.id()) {
				case LogicalTypeId::DATE:
				case LogicalTypeId::TIMESTAMP:
				case LogicalTypeId::TIMESTAMP_TZ:
				case LogicalTypeId::TIMESTAMP_MS:
				case LogicalTypeId::TIMESTAMP_NS:
				case LogicalTypeId::TIMESTAMP_SEC:
					return true;
				default:
					return false;
				}
			};
			auto pick_temporal_or_numeric_col = [&](const vector<GraphHeaderField> &props, const string &alias,
			                                        bool allow_numeric) -> string {
				for (const auto &prop : props) {
					if (is_temporal_type(prop.source_type)) {
						return alias + "." + GqlQuoteIdentifier(prop.column_name);
					}
				}
				if (allow_numeric) {
					for (const auto &prop : props) {
						if (prop.source_type.IsNumeric()) {
							return alias + "." + GqlQuoteIdentifier(prop.column_name);
						}
					}
				}
				return string();
			};

			// Single-pass discovery of vertex label groups, row counts, and non-null property columns.
			string node_prop_counts;
			for (const auto &prop : nodes.properties) {
				node_prop_counts += ", count(n." + GqlQuoteIdentifier(prop.column_name) + ")::UBIGINT";
			}
			// Order smaller partitions first so parent partitions receive contiguous low IDs
			// (enabling PerfectHashJoin & tighter bitpacking) and are materialized before larger children.
			auto label_groups =
			    GqlQuery(connection, "SELECT " + label_expr + " AS labels, count(*)::UBIGINT AS cnt" + node_prop_counts +
			                             " FROM gql_copy_nodes n GROUP BY 1 ORDER BY cnt ASC, 1 ASC");

			struct VertexPartitionPlan {
				vector<string> labels;
				uint64_t row_count = 0;
				vector<GraphHeaderField> kept_props;
				bool is_overflow = false;
			};
			vector<VertexPartitionPlan> vplans;
			for (idx_t row = 0; row < label_groups->RowCount(); row++) {
				VertexPartitionPlan plan;
				auto label_val = label_groups->GetValue(0, row);
				for (const auto &child : ListValue::GetChildren(label_val)) {
					if (!child.IsNull()) {
						plan.labels.push_back(child.GetValue<string>());
					}
				}
				plan.row_count = label_groups->GetValue(1, row).GetValue<uint64_t>();
				for (idx_t p = 0; p < nodes.properties.size(); p++) {
					if (label_groups->GetValue(2 + p, row).GetValue<uint64_t>() > 0) {
						plan.kept_props.push_back(nodes.properties[p]);
					}
				}
				vplans.push_back(std::move(plan));
			}

			// Emergent-schema cap (Pham, Erling & Boncz, WWW 2015): prevent powerset table
			// explosion on multi-label ANY graphs by keeping the top 31 most populous label-sets
			// as dedicated partitions and folding long-tail combinations into one overflow table
			// whose labels are recorded in gql_internal.graph_dynamic_labels.
			static constexpr idx_t GQL_MAX_ANY_VERTEX_PARTITIONS = 32;
			idx_t overflow_vpart_idx = DConstants::INVALID_INDEX;
			if (vplans.size() > GQL_MAX_ANY_VERTEX_PARTITIONS) {
				std::stable_sort(vplans.begin(), vplans.end(),
				                 [](const VertexPartitionPlan &a, const VertexPartitionPlan &b) {
					                 return a.row_count > b.row_count;
				                 });
				VertexPartitionPlan overflow;
				overflow.is_overflow = true;
				unordered_set<string> kept_prop_names;
				for (idx_t i = GQL_MAX_ANY_VERTEX_PARTITIONS - 1; i < vplans.size(); i++) {
					overflow.row_count += vplans[i].row_count;
					for (const auto &prop : vplans[i].kept_props) {
						if (kept_prop_names.insert(StringUtil::Lower(prop.column_name)).second) {
							overflow.kept_props.push_back(prop);
						}
					}
				}
				vplans.resize(GQL_MAX_ANY_VERTEX_PARTITIONS - 1);
				std::stable_sort(vplans.begin(), vplans.end(),
				                 [](const VertexPartitionPlan &a, const VertexPartitionPlan &b) {
					                 return a.row_count < b.row_count;
				                 });
				overflow_vpart_idx = vplans.size();
				vplans.push_back(std::move(overflow));
			}

			// Map every node's external ID to (orig_row_id, vpart_idx) once, and stage edges with
			// raw endpoints so we can compute hierarchical vertex clustering + edge triple stats in one pass.
			string vpart_case = "CASE";
			for (idx_t idx = 0; idx < vplans.size(); idx++) {
				if (vplans[idx].is_overflow) {
					continue;
				}
				vpart_case += " WHEN " + label_expr + " = " + format_label_list(vplans[idx].labels) + " THEN " +
				              to_string(idx) + "::UBIGINT";
			}
			vpart_case += " ELSE " + to_string(overflow_vpart_idx != DConstants::INVALID_INDEX ? overflow_vpart_idx : 0) +
			              "::UBIGINT END";
			GqlQuery(connection, "CREATE TEMP TABLE gql_copy_node_parts AS SELECT " + ExternalId("n", nodes.id) +
			                         " AS __ext_id, n." + GqlQuoteIdentifier(IMPORT_ROW_ID) + " AS __orig_id, " +
			                         vpart_case + " AS __vpart FROM gql_copy_nodes n");
			string edge_raw_cols;
			string edge_prop_counts;
			for (const auto &prop : edges.properties) {
				edge_raw_cols += ", r." + GqlQuoteIdentifier(prop.column_name);
				edge_prop_counts += ", count(r." + GqlQuoteIdentifier(prop.column_name) + ")::UBIGINT";
			}
			GqlQuery(connection, "CREATE TEMP TABLE gql_copy_edges_stage AS SELECT s.__orig_id AS __src_orig_id, "
			                     "s.__vpart AS __src_vpart, t.__orig_id AS __dst_orig_id, t.__vpart AS __dst_vpart, " +
			                         normalized_relationship_type + " AS __edge_type" + edge_raw_cols +
			                         " FROM gql_copy_edges r LEFT JOIN gql_copy_node_parts s ON " + start_id +
			                         " = s.__ext_id LEFT JOIN gql_copy_node_parts t ON " + end_id + " = t.__ext_id");

			auto edge_triples = GqlQuery(
			    connection,
			    "SELECT __edge_type, __src_vpart, __dst_vpart, count(*)::UBIGINT, "
			    "approx_count_distinct(__src_orig_id)::UBIGINT, approx_count_distinct(__dst_orig_id)::UBIGINT" +
			        edge_prop_counts + " FROM gql_copy_edges_stage r GROUP BY 1, 2, 3 ORDER BY 1, 2, 3");

			struct EdgeTriplePlan {
				string etype;
				idx_t src_vpart = 0;
				idx_t dst_vpart = 0;
				uint64_t edge_count = 0;
				uint64_t distinct_src = 0;
				uint64_t distinct_dst = 0;
				vector<GraphHeaderField> kept_props;
			};
			vector<EdgeTriplePlan> eplans;
			for (idx_t row = 0; row < edge_triples->RowCount(); row++) {
				EdgeTriplePlan plan;
				plan.etype = edge_triples->GetValue(0, row).GetValue<string>();
				plan.src_vpart = edge_triples->GetValue(1, row).IsNull()
				                     ? idx_t(0)
				                     : NumericCast<idx_t>(edge_triples->GetValue(1, row).GetValue<uint64_t>());
				plan.dst_vpart = edge_triples->GetValue(2, row).IsNull()
				                     ? idx_t(0)
				                     : NumericCast<idx_t>(edge_triples->GetValue(2, row).GetValue<uint64_t>());
				plan.edge_count = edge_triples->GetValue(3, row).GetValue<uint64_t>();
				plan.distinct_src = edge_triples->GetValue(4, row).GetValue<uint64_t>();
				plan.distinct_dst = edge_triples->GetValue(5, row).GetValue<uint64_t>();
				for (idx_t p = 0; p < edges.properties.size(); p++) {
					if (edge_triples->GetValue(6 + p, row).GetValue<uint64_t>() > 0) {
						plan.kept_props.push_back(edges.properties[p]);
					}
				}
				eplans.push_back(std::move(plan));
			}

			// Materialize vertex partitions with contiguous dense IDs (__gql_id = base + rowid)
			// and hierarchical cache-friendly row clustering:
			//   1. Functional/many-to-one child partitions co-cluster by (parent __gql_id, temporal col).
			//   2. Homogeneous self-edge partitions cluster via O(V+E) hub-neighbor locality.
			//   3. Standalone partitions cluster by temporal/numeric range column.
			GqlQuery(connection, "CREATE TEMP TABLE gql_copy_node_id_map (__orig_id UBIGINT, __gql_id UBIGINT)");
			vector<GqlManagedPartitionSpec> vertex_specs;
			uint64_t next_v_slab = 1;
			if (vplans.empty()) {
				auto vtable = "graph_" + to_string(graph_id) + "_v_0";
				auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(vtable);
				GqlQuery(connection, "CREATE TABLE " + qualified + " AS SELECT n." +
				                         GqlQuoteIdentifier(IMPORT_ROW_ID) + " AS \"__gql_id\"" +
				                         NativePropertyProjection(nodes.properties, "n") +
				                         " FROM gql_copy_nodes n WHERE false");
				const auto slab_size = GqlPartitionSlabSize(0);
				GqlCreatePartitionSequence(connection, vtable, next_v_slab, next_v_slab + slab_size - 1);
				next_v_slab += slab_size;
				vertex_specs.push_back({qualified, "__gql_id", {}, "", "", 0, 0});
			} else {
				for (idx_t vidx = 0; vidx < vplans.size(); vidx++) {
					const auto &vp = vplans[vidx];
					const auto slab_start = next_v_slab;
					const auto slab_size = GqlPartitionSlabSize(vp.row_count);
					const auto slab_end = slab_start + slab_size - 1;
					const auto slab_base = slab_start - 1;
					next_v_slab = slab_end + 1;
					auto vtable = "graph_" + to_string(graph_id) + "_v_" + to_string(vidx);
					auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(vtable);
					auto label_filter = vp.is_overflow
					                        ? ("n." + GqlQuoteIdentifier(IMPORT_ROW_ID) +
					                           " IN (SELECT __orig_id FROM gql_copy_node_parts WHERE __vpart = " +
					                           to_string(vidx) + "::UBIGINT)")
					                        : (label_expr + " = " + format_label_list(vp.labels));
					auto temporal_col = pick_temporal_or_numeric_col(vp.kept_props, "n", false);
					auto sort_fallback_col = pick_temporal_or_numeric_col(vp.kept_props, "n", true);

					// Apply parent/self-edge clustering only to compact partitions (<= 1 row group).
					// Multi-row-group fact/event partitions (e.g. millions of messages/comments) typically
					// arrive in natural temporal/thread/container order; re-sorting them by a low-cardinality
					// foreign key scatters multi-hop joins and inflates COPY GRAPH load time.
					const bool allow_recluster = vp.row_count <= DEFAULT_ROW_GROUP_SIZE;
					const EdgeTriplePlan *parent_edge = nullptr;
					if (allow_recluster) {
						for (const auto &ep : eplans) {
							if (ep.src_vpart == vidx && ep.dst_vpart < vidx && ep.edge_count > 0 &&
							    vplans[ep.dst_vpart].row_count * 4 <= vp.row_count &&
							    ep.edge_count <= vp.row_count + vp.row_count / 5 + 1 &&
							    ep.distinct_src * 2 >= vp.row_count) {
								if (!parent_edge || ep.distinct_src > parent_edge->distinct_src ||
								    (ep.distinct_src == parent_edge->distinct_src &&
								     vplans[ep.dst_vpart].row_count > vplans[parent_edge->dst_vpart].row_count)) {
									parent_edge = &ep;
								}
							}
						}
					}
					// Otherwise check for a homogeneous self-edge partition (e.g. Person -[:KNOWS]-> Person).
					const EdgeTriplePlan *self_edge = nullptr;
					if (allow_recluster && !parent_edge) {
						for (const auto &ep : eplans) {
							if (ep.src_vpart == vidx && ep.dst_vpart == vidx && ep.edge_count > 0) {
								if (!self_edge || ep.edge_count > self_edge->edge_count) {
									self_edge = &ep;
								}
							}
						}
					}

					string order_query;
					if (parent_edge) {
						string order_cols = "p.__parent_id NULLS LAST";
						if (!temporal_col.empty()) {
							order_cols += ", " + temporal_col + " NULLS LAST";
						}
						order_cols += ", n." + GqlQuoteIdentifier(IMPORT_ROW_ID);
						order_query =
						    "WITH parent_map AS ("
						    "SELECT e.__src_orig_id AS __orig_id, min(m.__gql_id) AS __parent_id "
						    "FROM gql_copy_edges_stage e "
						    "JOIN gql_copy_node_id_map m ON e.__dst_orig_id = m.__orig_id "
						    "WHERE e.__edge_type = " +
						    GqlQuoteLiteral(parent_edge->etype) + " AND e.__src_vpart = " + to_string(vidx) +
						    "::UBIGINT AND e.__dst_vpart = " + to_string(parent_edge->dst_vpart) +
						    "::UBIGINT GROUP BY 1) "
						    "SELECT n." +
						    GqlQuoteIdentifier(IMPORT_ROW_ID) + " AS __orig_id, (" + to_string(slab_base) +
						    "::UBIGINT + row_number() OVER (ORDER BY " + order_cols +
						    ")::UBIGINT) AS __gql_id FROM gql_copy_nodes n "
						    "LEFT JOIN parent_map p ON n." +
						    GqlQuoteIdentifier(IMPORT_ROW_ID) + " = p.__orig_id WHERE " + label_filter;
					} else if (self_edge && vp.row_count >= 16) {
						// Lightweight O(V+E) hub-cluster ordering: assign each vertex to its highest-degree
						// neighbor's hub rank so communities receive contiguous __gql_id ranges.
						string edge_where = "e.__edge_type = " + GqlQuoteLiteral(self_edge->etype) +
						                    " AND e.__src_vpart = " + to_string(vidx) +
						                    "::UBIGINT AND e.__dst_vpart = " + to_string(vidx) + "::UBIGINT";
						order_query =
						    "WITH undir AS ("
						    "SELECT __src_orig_id AS u, __dst_orig_id AS v FROM gql_copy_edges_stage e WHERE " +
						    edge_where +
						    " UNION ALL "
						    "SELECT __dst_orig_id AS u, __src_orig_id AS v FROM gql_copy_edges_stage e WHERE " +
						    edge_where +
						    "), deg AS ("
						    "SELECT u, count(*)::UBIGINT AS d FROM undir GROUP BY 1"
						    "), hub_rank AS ("
						    "SELECT u, d, row_number() OVER (ORDER BY d DESC, u ASC)::UBIGINT AS hrank FROM deg"
						    "), cluster_key AS ("
						    "SELECT undir.u, min(hr.hrank) AS ckey FROM undir JOIN hub_rank hr ON undir.v = hr.u "
						    "GROUP BY 1) "
						    "SELECT n." +
						    GqlQuoteIdentifier(IMPORT_ROW_ID) + " AS __orig_id, (" + to_string(slab_base) +
						    "::UBIGINT + row_number() OVER (ORDER BY ck.ckey NULLS LAST, hr.d DESC NULLS LAST, n." +
						    GqlQuoteIdentifier(IMPORT_ROW_ID) +
						    ")::UBIGINT) AS __gql_id FROM gql_copy_nodes n "
						    "LEFT JOIN cluster_key ck ON n." +
						    GqlQuoteIdentifier(IMPORT_ROW_ID) +
						    " = ck.u "
						    "LEFT JOIN hub_rank hr ON n." +
						    GqlQuoteIdentifier(IMPORT_ROW_ID) + " = hr.u WHERE " + label_filter;
					} else {
						string order_cols;
						if (allow_recluster && !sort_fallback_col.empty()) {
							order_cols = sort_fallback_col + " NULLS LAST, ";
						}
						order_cols += "n." + GqlQuoteIdentifier(IMPORT_ROW_ID);
						order_query = "SELECT n." + GqlQuoteIdentifier(IMPORT_ROW_ID) + " AS __orig_id, (" +
						              to_string(slab_base) + "::UBIGINT + row_number() OVER (ORDER BY " + order_cols +
						              ")::UBIGINT) AS __gql_id FROM gql_copy_nodes n WHERE " + label_filter;
					}

					GqlQuery(connection, "CREATE TEMP TABLE gql_copy_vpart_order AS " + order_query);
					GqlQuery(connection,
					         "INSERT INTO gql_copy_node_id_map SELECT __orig_id, __gql_id FROM gql_copy_vpart_order");
					GqlQuery(connection, "CREATE TABLE " + qualified + " AS SELECT o.__gql_id AS \"__gql_id\"" +
					                         NativePropertyProjection(vp.kept_props, "n") +
					                         " FROM gql_copy_vpart_order o JOIN gql_copy_nodes n ON o.__orig_id = n." +
					                         GqlQuoteIdentifier(IMPORT_ROW_ID) + " ORDER BY o.__gql_id");
					if (vp.is_overflow) {
						GqlQuery(connection,
						         "INSERT OR REPLACE INTO gql_internal.graph_dynamic_labels "
						         "(graph_id, vertex_id, label, op) "
						         "SELECT " + to_string(graph_id) + "::UBIGINT, o.__gql_id, unnest(" + label_expr +
						             "), 1::UTINYINT FROM gql_copy_vpart_order o JOIN gql_copy_nodes n ON "
						             "o.__orig_id = n." + GqlQuoteIdentifier(IMPORT_ROW_ID) + " WHERE len(" +
						             label_expr + ") > 0");
					}
					GqlQuery(connection, "DROP TABLE gql_copy_vpart_order");
					GqlCreatePartitionSequence(connection, vtable, slab_start + vp.row_count, slab_end);
					vertex_count += vp.row_count;
					vertex_specs.push_back({qualified, "__gql_id", vp.labels, "", "", 0, 0});
				}
			}
			GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
			                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_vertex_id_seq") + " START " +
			                         to_string(next_v_slab));

			// Materialize each edge partition sorted by its higher-cardinality endpoint first
			// via a single pre-mapped, partition-clustered staging pass (1 scan + 2 vertex ID joins total
			// instead of E full scans and 2E joins) with compact headroom slabs and per-partition sequences.
			vector<GqlManagedPartitionSpec> edge_specs;
			uint64_t next_e_slab = 1;
			if (eplans.empty()) {
				auto etable = "graph_" + to_string(graph_id) + "_e_0";
				auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(etable);
				GqlQuery(connection, "CREATE TABLE " + qualified +
				                         " AS SELECT CAST(NULL AS UBIGINT) AS \"__gql_edge_id\", "
				                         "CAST(NULL AS UBIGINT) AS \"__gql_source_id\", "
				                         "CAST(NULL AS UBIGINT) AS \"__gql_target_id\"" +
				                         NativePropertyProjection(edges.properties, "r") +
				                         " FROM gql_copy_edges r WHERE false");
				const auto slab_size = GqlPartitionSlabSize(0);
				GqlCreatePartitionSequence(connection, etable, next_e_slab, next_e_slab + slab_size - 1);
				next_e_slab += slab_size;
				edge_specs.push_back({qualified, "__gql_edge_id", {}, "__gql_source_id", "__gql_target_id", 0, 0});
			} else {
				GqlQuery(connection, "CREATE TEMP TABLE gql_copy_epart_plan ("
				                     "__edge_type VARCHAR, __src_vpart UBIGINT, __dst_vpart UBIGINT, "
				                     "__epart_idx UINTEGER, __sort_dst_first BOOLEAN)");
				string plan_values;
				for (idx_t row = 0; row < eplans.size(); row++) {
					const auto &ep = eplans[row];
					const bool sort_target_first = ep.distinct_dst > ep.distinct_src * 2;
					if (row > 0) {
						plan_values += ", ";
					}
					plan_values += "(" + GqlQuoteLiteral(ep.etype) + ", " + to_string(ep.src_vpart) + "::UBIGINT, " +
					               to_string(ep.dst_vpart) + "::UBIGINT, " + to_string(row) + "::UINTEGER, " +
					               (sort_target_first ? "true" : "false") + ")";
				}
				GqlQuery(connection, "INSERT INTO gql_copy_epart_plan VALUES " + plan_values);

				string all_raw_edge_props;
				for (const auto &prop : edges.properties) {
					all_raw_edge_props += ", r." + GqlQuoteIdentifier(prop.column_name);
				}
				GqlQuery(connection,
				         "CREATE TEMP TABLE gql_copy_edges_mapped AS "
				         "SELECT p.__epart_idx, ms.__gql_id AS __gql_source_id, mt.__gql_id AS __gql_target_id" +
				             all_raw_edge_props +
				             " FROM gql_copy_edges_stage r "
				             "JOIN gql_copy_epart_plan p ON r.__edge_type = p.__edge_type "
				             "AND r.__src_vpart IS NOT DISTINCT FROM p.__src_vpart "
				             "AND r.__dst_vpart IS NOT DISTINCT FROM p.__dst_vpart "
				             "LEFT JOIN gql_copy_node_id_map ms ON r.__src_orig_id = ms.__orig_id "
				             "LEFT JOIN gql_copy_node_id_map mt ON r.__dst_orig_id = mt.__orig_id "
				             "ORDER BY p.__epart_idx, "
				             "CASE WHEN p.__sort_dst_first THEN mt.__gql_id ELSE ms.__gql_id END, "
				             "CASE WHEN p.__sort_dst_first THEN ms.__gql_id ELSE mt.__gql_id END");
				GqlQuery(connection, "DROP TABLE IF EXISTS gql_copy_epart_plan");

				for (idx_t row = 0; row < eplans.size(); row++) {
					const auto &ep = eplans[row];
					const auto slab_start = next_e_slab;
					const auto slab_size = GqlPartitionSlabSize(ep.edge_count);
					const auto slab_end = slab_start + slab_size - 1;
					const auto slab_base = slab_start - 1;
					next_e_slab = slab_end + 1;
					auto etable = "graph_" + to_string(graph_id) + "_e_" + to_string(row);
					auto qualified = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(etable);
					const bool sort_target_first = ep.distinct_dst > ep.distinct_src * 2;
					const string sort_expr = sort_target_first ? "sub.__gql_target_id, sub.__gql_source_id"
					                                           : "sub.__gql_source_id, sub.__gql_target_id";
					GqlQuery(connection,
					         "CREATE TABLE " + qualified + " AS SELECT (" + to_string(slab_base) +
					             "::UBIGINT + row_number() OVER (ORDER BY " + sort_expr +
					             ")::UBIGINT) AS \"__gql_edge_id\", sub.__gql_source_id, sub.__gql_target_id" +
					             NativePropertyProjection(ep.kept_props, "sub") +
					             " FROM gql_copy_edges_mapped sub WHERE sub.__epart_idx = " + to_string(row) +
					             "::UINTEGER ORDER BY \"__gql_edge_id\"");
					GqlCreatePartitionSequence(connection, etable, slab_start + ep.edge_count, slab_end);
					edge_count += ep.edge_count;
					edge_specs.push_back({qualified, "__gql_edge_id", {ep.etype}, "__gql_source_id", "__gql_target_id",
					                      ep.src_vpart, ep.dst_vpart});
				}
				GqlQuery(connection, "DROP TABLE IF EXISTS gql_copy_edges_mapped");
			}
			GqlQuery(connection, "DROP TABLE IF EXISTS gql_copy_node_id_map");
			GqlQuery(connection, "DROP TABLE IF EXISTS gql_copy_edges_stage");
			GqlQuery(connection, "DROP TABLE IF EXISTS gql_copy_node_parts");
			GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
			                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_edge_id_seq") + " START " +
			                         to_string(next_e_slab));
			GqlAttachPartitionedManagedGraphTables(connection, data.graph_name, vertex_specs, edge_specs);
			AnalyzeGraphTables(connection, data.graph_name);
		} else {
			auto vertex_table = "graph_" + to_string(graph_id) + "_vertices";
			auto edge_table = "graph_" + to_string(graph_id) + "_edges";
			qualified_vertex = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(vertex_table);
			qualified_edge = GqlQuoteIdentifier(current_catalog) + ".gql_data." + GqlQuoteIdentifier(edge_table);

			GqlQuery(connection, "CREATE TABLE " + qualified_vertex + " AS SELECT n." +
			                         GqlQuoteIdentifier(IMPORT_ROW_ID) + " AS " + GqlQuoteIdentifier("__gql_id") +
			                         ", " + NativeLabelExpression(nodes, "n") + " AS " +
			                         GqlQuoteIdentifier("__gql_label") +
			                         NativePropertyProjection(nodes.properties, "n") + " FROM gql_copy_nodes n");
			vertex_count = ScalarCount(connection, "SELECT count(*) FROM " + qualified_vertex);
			GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
			                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_vertex_id_seq") + " START " +
			                         to_string(vertex_count + 1));

			GqlQuery(connection, "CREATE TABLE " + qualified_edge + " AS SELECT row_number() OVER ()::UBIGINT AS " +
			                         GqlQuoteIdentifier("__gql_edge_id") + ", s." + GqlQuoteIdentifier(IMPORT_ROW_ID) +
			                         " AS " + GqlQuoteIdentifier("__gql_source_id") + ", t." +
			                         GqlQuoteIdentifier(IMPORT_ROW_ID) + " AS " + GqlQuoteIdentifier("__gql_target_id") +
			                         ", " + normalized_relationship_type + " AS " + GqlQuoteIdentifier("__gql_type") +
			                         NativePropertyProjection(edges.properties, "r") +
			                         " FROM gql_copy_edges r LEFT JOIN gql_copy_nodes s ON " + start_id + " = " +
			                         ExternalId("s", nodes.id) + " LEFT JOIN gql_copy_nodes t ON " + end_id + " = " +
			                         ExternalId("t", nodes.id));
			edge_count = ScalarCount(connection, "SELECT count(*) FROM " + qualified_edge);
			GqlQuery(connection, "CREATE SEQUENCE gql_internal." +
			                         GqlQuoteIdentifier("graph_" + to_string(graph_id) + "_edge_id_seq") + " START " +
			                         to_string(edge_count + 1));

			GqlAttachManagedGraphTables(connection, data.graph_name, qualified_vertex, "__gql_id", "__gql_label",
			                            qualified_edge, "__gql_edge_id", "__gql_source_id", "__gql_target_id",
			                            "__gql_type", false);
			AnalyzeGraphTables(connection, data.graph_name);
		}
		connection.Commit();
	} catch (...) {
		if (connection.HasActiveTransaction()) {
			connection.Rollback();
		}
		throw;
	}
	output.SetChildCardinality(1);
	output.SetValue(0, 0, Value(true));
	output.SetValue(1, 0, Value(data.graph_name));
	output.SetValue(2, 0, Value::UBIGINT(vertex_count));
	output.SetValue(3, 0, Value::UBIGINT(edge_count));
	state.done = true;
}

TableFunction GqlCopyGraphFunction() {
	TableFunction function("gql_copy_graph_native",
	                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
	                       CopyGraph);
	function.bind = CopyGraphBind;
	function.init_global = CopyGraphInit;
	return function;
}

} // namespace duckdb
