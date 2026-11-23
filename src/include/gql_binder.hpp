#pragma once

#include "gql_ir.hpp"

namespace duckdb {

class GqlBinder {
public:
	GqlLogicalPlan Bind(const GqlMatchStatement &statement);
	vector<GqlLogicalPlan> BindAlternatives(const GqlMatchStatement &statement);
	//! The result columns of the query a NEXT statement reads, in order.
	void SetInputColumns(vector<pair<string, GqlType>> columns);
	//! The visible result columns of a bound query.
	static vector<pair<string, GqlType>> ResultColumns(const GqlLogicalPlan &plan);

private:
	struct BindingScope {
		idx_t parent = DConstants::INVALID_INDEX;
		unordered_map<string, idx_t> bindings;
	};

	shared_ptr<GqlBoundExpression> BindExpression(const GqlExpression &expression);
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
};

} // namespace duckdb
