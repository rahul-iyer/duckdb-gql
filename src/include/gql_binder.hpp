#pragma once

#include "gql_ir.hpp"

namespace duckdb {

struct GqlPartitionVertexSchema {
	uint64_t table_id = 0;
	vector<string> static_labels;
};

struct GqlPartitionEdgeEndpoints {
	uint64_t source_table_id = 0;
	uint64_t target_table_id = 0;
};

//! The edge types of the graph a query reads. In a typed graph each edge label names one edge type, which is
//! directed or undirected; a graph without a type has only directed edges.
struct GqlEdgeTypes {
	//! Whether each edge label's type is undirected, by label.
	case_insensitive_map_t<bool> undirected;
	//! Structural partition schema for partitioned managed graphs (empty for unpartitioned/referenced).
	vector<GqlPartitionVertexSchema> vertex_partitions;
	case_insensitive_map_t<vector<GqlPartitionEdgeEndpoints>> edge_partition_endpoints;
};

class GqlBinder {
public:
	GqlLogicalPlan Bind(const GqlMatchStatement &statement);
	vector<GqlLogicalPlan> BindAlternatives(const GqlMatchStatement &statement);
	//! The result columns of the query a NEXT statement reads, in order.
	void SetInputColumns(vector<pair<string, GqlType>> columns);
	//! The edge types that decide which edges directed and undirected edge patterns match.
	void SetEdgeTypes(GqlEdgeTypes types);
	//! The visible result columns of a bound query.
	static vector<pair<string, GqlType>> ResultColumns(const GqlLogicalPlan &plan);

private:
	struct BindingScope {
		idx_t parent = DConstants::INVALID_INDEX;
		unordered_map<string, idx_t> bindings;
	};

	shared_ptr<GqlBoundExpression> BindExpression(const GqlExpression &expression);
	//! Binds IS DIRECTED, IS SOURCE OF, IS DESTINATION OF, ALL_DIFFERENT, and SAME, or returns null.
	shared_ptr<GqlBoundExpression> BindElementPredicate(const GqlExpression &expression);
	//! Binds value IS TYPED type.
	shared_ptr<GqlBoundExpression> BindTypePredicate(const GqlExpression &expression);
	const GqlExpression &ResolveValueExpression(const GqlExpression &expression) const;
	void ValidateLetExpression(const GqlExpression &expression);
	GqlBinding &Resolve(const GqlIdentifier &identifier);
	idx_t ResolveIndex(const GqlIdentifier &identifier) const;
	idx_t FindBindingIndex(const string &name) const;
	idx_t DefineBinding(GqlBinding binding);
	void ResetScopes();
	void PushScope();
	string ProjectionName(const GqlProjection &projection, const GqlBoundExpression &expression) const;

	vector<GqlBinding> bindings;
	GqlEdgeTypes edge_types;
	//! The source and target node bindings of each edge a pattern binds, in its stored direction.
	unordered_map<idx_t, pair<idx_t, idx_t>> edge_endpoints;
	vector<BindingScope> scopes;
	idx_t current_scope = DConstants::INVALID_INDEX;
	unordered_map<idx_t, vector<GqlBoundPatternElement>> path_bindings;
	unordered_map<string, const GqlExpression *> let_bindings;

	//! A FOR value or position variable. Its references carry binding_source FOR and a
	//! slot above every graph binding index until the FOR lowering renumbers them.
	struct ForVariable {
		idx_t slot = 0;
		GqlType type;
		bool offset = false;
	};
	unordered_map<string, ForVariable> for_variables;
	vector<pair<string, GqlType>> input_columns;
	//! Element identity predicates for patterns that match incoming nodes or edges again.
	vector<shared_ptr<GqlBoundExpression>> external_joins;
	//! Incoming NEXT/WITH node bindings that can seed inner MATCH / OPTIONAL MATCH directly.
	vector<GqlExternalSeed> external_node_seeds;
	//! Active lambda variable names while binding list comprehension / quantifier bodies.
	vector<string> lambda_variables;
};

} // namespace duckdb
