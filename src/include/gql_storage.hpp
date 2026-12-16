#pragma once

#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"

namespace duckdb {

class ClientContext;
class Connection;

void GqlEnsureStorage(Connection &connection);
TableFunction GqlCreateGraphFunction();
TableFunction GqlDropGraphFunction();
TableFunction GqlSetGraphFunction();
TableFunction GqlResetGraphFunction();
TableFunction GqlGraphsFunction();
TableFunction GqlCreatePropertyIndexFunction();
TableFunction GqlDropPropertyIndexFunction();
TableFunction GqlPropertyIndexesFunction();
TableFunction GqlMutationControlFunction();
TableFunction GqlCompactGraphFunction();
TableFunction GqlPublishGraphCatalogFunction();
TableFunction GqlSyncGraphCatalogFunction();
ScalarFunction GqlNextPartitionIdFunction();
uint64_t GqlPartitionSlabSize(uint64_t row_count);
void GqlCreatePartitionSequence(Connection &connection, const string &table_name, uint64_t start_id, uint64_t max_id);
TableFunction GqlCreateSchemaFunction();
TableFunction GqlDropSchemaFunction();
TableFunction GqlSetSchemaFunction();
TableFunction GqlResetSchemaFunction();
TableFunction GqlResetSessionFunction();
TableFunction GqlCreateGraphTypeFunction();
TableFunction GqlDropGraphTypeFunction();
TableFunction GqlSchemasFunction();
TableFunction GqlGraphTypesFunction();
TableFunction GqlFocusGraphFunction();
TableFunction GqlSetSessionValueFunction();
TableFunction GqlResetSessionParametersFunction();
//! The session parameters set with SESSION SET VALUE, by name.
unordered_map<string, Value> GqlGetSessionParameters(ClientContext &context);

//! The session's graph, or the graph a USE clause focuses the running statement on.
string GqlGetSelectedGraph(ClientContext &context);
//! Whether a graph exists, reading committed catalog metadata; false before any graph was created.
bool GqlGraphExists(ClientContext &context, const string &graph_name);
//! The session's current schema as an absolute path; "/" is the home schema.
string GqlGetSessionSchema(ClientContext &context);
//! Resolves a schema reference (empty, ".", "/a/b" or "../a") against an absolute base schema.
string GqlResolveSchemaPath(const string &base, const string &reference);
//! The absolute schema that unqualified names in a statement resolve against: its AT schema, else the session's.
string GqlStatementSchema(ClientContext &context, const string &at_schema, bool has_at_schema);
//! The catalog name of an object in a schema: bare in the home schema, else "/schema/path/name".
string GqlCatalogObjectName(const string &schema, const string &name);
//! Sets condition to SQL that holds when an edge's endpoints have the node types its edge type names, given SQL
//! for the edge's type and its endpoints' label lists. Returns false for an open graph, whose edges may join any nodes.
//! Whether each edge label of a typed graph names an undirected edge type; empty for a graph without a type.
case_insensitive_map_t<bool> GqlEdgeTypeDirections(ClientContext &context, const string &graph_name);
bool GqlTypedEdgeEndpointCondition(ClientContext &context, uint64_t graph_id, const string &edge_type,
                                   const string &source_labels, const string &target_labels, string &condition);

struct GqlClientState;

//! Focuses the session on a graph while a USE statement is lowered, then restores the prior focus.
class GqlGraphFocus {
public:
	GqlGraphFocus(ClientContext &context, const string &graph_name);
	~GqlGraphFocus();

private:
	shared_ptr<GqlClientState> state;
	string previous_graph;
	bool previous_lowering;
};

} // namespace duckdb
