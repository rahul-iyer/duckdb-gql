#include "gql_optimizer.hpp"
#include "gql_optimizer_internal.hpp"

#include "gql_catalog.hpp"
#include "gql_csr.hpp"
#include "gql_import.hpp"
#include "gql_layout.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/table_index_list.hpp"
#include "duckdb/storage/table/scan_state.hpp"

#include "duckdb/common/unordered_set.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {

static vector<bool> EmptyBindingSet(idx_t binding_count) {
	return vector<bool>(binding_count, false);
}

static void UnionInto(vector<bool> &target, const vector<bool> &source) {
	if (target.size() != source.size()) {
		throw InternalException("Incompatible GQL logical binding sets");
	}
	for (idx_t index = 0; index < target.size(); index++) {
		target[index] = target[index] || source[index];
	}
}

static vector<bool> Intersection(const vector<bool> &left, const vector<bool> &right) {
	if (left.size() != right.size()) {
		throw InternalException("Incompatible GQL logical binding sets");
	}
	vector<bool> result(left.size(), false);
	for (idx_t index = 0; index < left.size(); index++) {
		result[index] = left[index] && right[index];
	}
	return result;
}

static bool IsSubset(const vector<bool> &subset, const vector<bool> &superset) {
	if (subset.size() != superset.size()) {
		throw InternalException("Incompatible GQL logical binding sets");
	}
	for (idx_t index = 0; index < subset.size(); index++) {
		if (subset[index] && !superset[index]) {
			return false;
		}
	}
	return true;
}

static vector<bool> ExpressionBindings(const GqlBoundExpression &expression, idx_t binding_count) {
	auto result = EmptyBindingSet(binding_count);
	auto collect = [&](auto &self, const GqlBoundExpression &entry) -> void {
		if (entry.binding_index != DConstants::INVALID_INDEX && entry.binding_source == GqlBinding::Source::GRAPH) {
			if (entry.binding_index >= binding_count) {
				throw InternalException("GQL expression binding is outside the plan");
			}
			result[entry.binding_index] = true;
		}
		if (entry.left) {
			self(self, *entry.left);
		}
		if (entry.right) {
			self(self, *entry.right);
		}
		for (const auto &argument : entry.arguments) {
			if (!argument) {
				throw InternalException("GQL expression contains an empty argument");
			}
			self(self, *argument);
		}
	};
	collect(collect, expression);
	return result;
}

static const GqlLogicalProperties &InferProperties(const shared_ptr<GqlLogicalOperator> &operation,
                                                   idx_t binding_count) {
	if (!operation) {
		throw InternalException("Cannot infer properties for an empty GQL plan");
	}
	if (operation->properties_valid) {
		return operation->properties;
	}
	GqlLogicalProperties result;
	result.output_bindings = EmptyBindingSet(binding_count);
	result.required_bindings = EmptyBindingSet(binding_count);
	result.nullable_bindings = EmptyBindingSet(binding_count);
	result.correlated_bindings = EmptyBindingSet(binding_count);

	switch (operation->type) {
	case GqlLogicalOperatorType::UNIT:
		if (operation->child) {
			throw InternalException("GQL UNIT cannot have a child");
		}
		result.minimum_cardinality = 1;
		break;
	case GqlLogicalOperatorType::MATCH: {
		const auto &match = operation->Cast<GqlLogicalMatch>();
		if (operation->child || match.patterns.empty()) {
			throw InternalException("Invalid GQL MATCH stage");
		}
		for (const auto &pattern : match.patterns) {
			for (const auto &element : pattern.elements) {
				if (element.binding_index >= binding_count) {
					throw InternalException("GQL MATCH binding is outside the plan");
				}
				result.output_bindings[element.binding_index] = true;
			}
		}
		break;
	}
	case GqlLogicalOperatorType::FILTER: {
		const auto &filter = operation->Cast<GqlLogicalFilter>();
		if (!filter.predicate) {
			throw InternalException("GQL FILTER has no predicate");
		}
		const auto &child = InferProperties(filter.child, binding_count);
		result = child;
		auto dependencies = ExpressionBindings(*filter.predicate, binding_count);
		for (idx_t index = 0; index < binding_count; index++) {
			if (dependencies[index] && !child.output_bindings[index]) {
				result.required_bindings[index] = true;
			}
		}
		result.minimum_cardinality = 0;
		break;
	}
	case GqlLogicalOperatorType::INNER_APPLY:
	case GqlLogicalOperatorType::LEFT_APPLY: {
		const shared_ptr<GqlLogicalOperator> *right_ptr;
		if (operation->type == GqlLogicalOperatorType::INNER_APPLY) {
			right_ptr = &operation->Cast<GqlLogicalInnerApply>().right;
		} else {
			right_ptr = &operation->Cast<GqlLogicalLeftApply>().right;
		}
		const auto &left = InferProperties(operation->child, binding_count);
		const auto &right = InferProperties(*right_ptr, binding_count);
		auto right_dependencies = right.required_bindings;
		auto right_output_correlations = Intersection(left.output_bindings, right.output_bindings);
		auto right_required_correlations = Intersection(left.output_bindings, right_dependencies);
		result.correlated_bindings = std::move(right_output_correlations);
		UnionInto(result.correlated_bindings, right_required_correlations);
		for (idx_t index = 0; index < binding_count; index++) {
			if (right_dependencies[index] && !left.output_bindings[index]) {
				throw InternalException("GQL APPLY right side requires an unavailable binding");
			}
		}
		result.output_bindings = left.output_bindings;
		UnionInto(result.output_bindings, right.output_bindings);
		result.required_bindings = left.required_bindings;
		result.nullable_bindings = left.nullable_bindings;
		UnionInto(result.nullable_bindings, right.nullable_bindings);
		if (operation->type == GqlLogicalOperatorType::LEFT_APPLY) {
			for (idx_t index = 0; index < binding_count; index++) {
				if (right.output_bindings[index] && !left.output_bindings[index]) {
					result.nullable_bindings[index] = true;
				}
			}
			result.minimum_cardinality = left.minimum_cardinality;
		}
		break;
	}
	case GqlLogicalOperatorType::CALL: {
		const auto &call = operation->Cast<GqlLogicalCall>();
		if (!call.child || call.output_names.empty() || call.output_names.size() != call.output_types.size()) {
			throw InternalException("Invalid GQL CALL operator");
		}
		// CALL is a relation-replacement barrier. Its child is still part of this
		// plan and transaction, but graph bindings are not visible after a
		// blocking batch/no-input procedure unless a future contract explicitly
		// declares preservation.
		(void)InferProperties(call.child, binding_count);
		result.minimum_cardinality = 0;
		break;
	}
	case GqlLogicalOperatorType::PROJECT: {
		const auto &project = operation->Cast<GqlLogicalProject>();
		const auto &child = InferProperties(project.child, binding_count);
		result = child;
		for (const auto &projection : project.projections) {
			if (!projection.expression ||
			    !IsSubset(ExpressionBindings(*projection.expression, binding_count), child.output_bindings)) {
				throw InternalException("GQL projection requires an unavailable binding");
			}
		}
		for (const auto &order : project.order_by) {
			if (!order.expression ||
			    !IsSubset(ExpressionBindings(*order.expression, binding_count), child.output_bindings)) {
				throw InternalException("GQL ordering requires an unavailable binding");
			}
		}
		break;
	}
	}
	operation->properties = std::move(result);
	operation->properties_valid = true;
	return operation->properties;
}

static void ClearProperties(const shared_ptr<GqlLogicalOperator> &operation) {
	if (!operation) {
		return;
	}
	operation->properties_valid = false;
	ClearProperties(operation->child);
	if (operation->type == GqlLogicalOperatorType::INNER_APPLY) {
		ClearProperties(operation->Cast<GqlLogicalInnerApply>().right);
	} else if (operation->type == GqlLogicalOperatorType::LEFT_APPLY) {
		ClearProperties(operation->Cast<GqlLogicalLeftApply>().right);
	}
}

static shared_ptr<GqlLogicalOperator> PushFilter(const shared_ptr<GqlLogicalOperator> &filter_operation,
                                                 idx_t binding_count) {
	auto &filter = filter_operation->Cast<GqlLogicalFilter>();
	auto dependencies = ExpressionBindings(*filter.predicate, binding_count);
	auto child = filter.child;
	if (!child ||
	    (child->type != GqlLogicalOperatorType::INNER_APPLY && child->type != GqlLogicalOperatorType::LEFT_APPLY)) {
		return filter_operation;
	}

	shared_ptr<GqlLogicalOperator> right;
	if (child->type == GqlLogicalOperatorType::INNER_APPLY) {
		right = child->Cast<GqlLogicalInnerApply>().right;
	} else {
		right = child->Cast<GqlLogicalLeftApply>().right;
	}
	const auto &left_properties = InferProperties(child->child, binding_count);
	if (IsSubset(dependencies, left_properties.output_bindings)) {
		filter.child = child->child;
		filter_operation->properties_valid = false;
		child->child = PushFilter(filter_operation, binding_count);
		child->properties_valid = false;
		return child;
	}

	// A predicate that touches the null-extended side must remain above a
	// LEFT_APPLY. Moving it into the join condition would preserve rows that the
	// original post-join filter rejects.
	if (child->type == GqlLogicalOperatorType::LEFT_APPLY) {
		return filter_operation;
	}

	filter.child = right;
	filter_operation->properties_valid = false;
	child->Cast<GqlLogicalInnerApply>().right = PushFilter(filter_operation, binding_count);
	child->properties_valid = false;
	return child;
}

static shared_ptr<GqlLogicalOperator> RewritePredicates(shared_ptr<GqlLogicalOperator> operation, idx_t binding_count) {
	if (!operation) {
		throw InternalException("Cannot optimize an empty GQL logical operator");
	}
	operation->child = operation->child ? RewritePredicates(operation->child, binding_count) : nullptr;
	if (operation->type == GqlLogicalOperatorType::INNER_APPLY) {
		auto &apply = operation->Cast<GqlLogicalInnerApply>();
		apply.right = RewritePredicates(apply.right, binding_count);
	} else if (operation->type == GqlLogicalOperatorType::LEFT_APPLY) {
		auto &apply = operation->Cast<GqlLogicalLeftApply>();
		apply.right = RewritePredicates(apply.right, binding_count);
	}
	operation->properties_valid = false;
	if (operation->type != GqlLogicalOperatorType::FILTER) {
		return operation;
	}
	return PushFilter(operation, binding_count);
}

void GqlOptimize(GqlLogicalPlan &plan) {
	if (!plan.root || plan.binding_count == 0) {
		throw InternalException("Cannot optimize an empty GQL logical plan");
	}
	plan.root = RewritePredicates(std::move(plan.root), plan.binding_count);
	ClearProperties(plan.root);
	const auto &properties = InferProperties(plan.root, plan.binding_count);
	for (const auto required : properties.required_bindings) {
		if (required) {
			throw InternalException("GQL logical plan has an unresolved binding dependency");
		}
	}

	// Do not reorder mandatory MATCH stages here. Fixed table-backed regions are
	// lowered into one native DuckDB join graph, where DuckDB can use table and
	// column statistics for join enumeration. This pass owns graph semantics and
	// barriers such as LEFT_APPLY; graph-specific costing belongs only to
	// physical alternatives DuckDB cannot see, such as recursive path engines.
}

void CollectLiteralEqualityConjuncts(const GqlExpressionProgram &program, idx_t node, idx_t binding_index,
                                     vector<GqlLiteralEquality> &result) {
	if (node >= program.node_types.size() ||
	    static_cast<GqlExpressionType>(program.node_types[node]) != GqlExpressionType::BINARY) {
		return;
	}
	auto operation = static_cast<GqlBinaryOperator>(program.operators[node]);
	auto left = node + 1;
	auto right = GqlExpressionEnd(program, left);
	if (operation == GqlBinaryOperator::AND) {
		CollectLiteralEqualityConjuncts(program, left, binding_index, result);
		CollectLiteralEqualityConjuncts(program, right, binding_index, result);
		return;
	}
	if (operation != GqlBinaryOperator::EQUAL) {
		return;
	}
	auto is_binding_property = [&](idx_t root) {
		return root < program.node_types.size() &&
		       static_cast<GqlExpressionType>(program.node_types[root]) == GqlExpressionType::PROPERTY_REFERENCE &&
		       program.binding_indices[root] == binding_index;
	};
	auto is_literal = [&](idx_t root) {
		return root < program.node_types.size() &&
		       static_cast<GqlExpressionType>(program.node_types[root]) == GqlExpressionType::LITERAL;
	};
	idx_t property_root;
	idx_t literal_root;
	if (is_binding_property(left) && is_literal(right)) {
		property_root = left;
		literal_root = right;
	} else if (is_literal(left) && is_binding_property(right)) {
		property_root = right;
		literal_root = left;
	} else {
		return;
	}
	result.push_back({program.properties[property_root], static_cast<GqlLiteralType>(program.operators[literal_root]),
	                  program.values[literal_root]});
}

bool TryFindCaseInsensitive(const unordered_map<string, string> &entries, const string &requested, string &value) {
	for (const auto &entry : entries) {
		if (StringUtil::CIEquals(entry.first, requested)) {
			value = entry.second;
			return true;
		}
	}
	value.clear();
	return false;
}

bool ProgramReadsBindingProperty(const GqlExpressionProgram &program, idx_t binding_index) {
	for (idx_t node = 0; node < program.node_types.size(); node++) {
		auto type = static_cast<GqlExpressionType>(program.node_types[node]);
		if ((type == GqlExpressionType::PROPERTY_REFERENCE || type == GqlExpressionType::LABELED) &&
		    program.binding_indices[node] == binding_index) {
			return true;
		}
	}
	return false;
}

bool ProgramProjectsGraphValue(const GqlExpressionProgram &program, idx_t binding_index) {
	if (program.result_types.empty()) {
		throw InternalException("GQL projection has no result type");
	}
	auto result_type = static_cast<GqlTypeId>(program.result_types[0]);
	if (result_type != GqlTypeId::EDGE && result_type != GqlTypeId::PATH) {
		return false;
	}
	for (const auto index : program.binding_indices) {
		if (index == binding_index) {
			return true;
		}
	}
	return false;
}

bool ContainsLabel(const vector<string> &labels, const string &candidate) {
	for (const auto &label : labels) {
		if (StringUtil::CIEquals(label, candidate)) {
			return true;
		}
	}
	return false;
}

const GqlCsrEdgeLabelStats *TryEdgeLabelStats(const GqlFanoutStatistics &statistics, const string &label) {
	auto entry = statistics.find(StringUtil::Lower(label));
	return entry == statistics.end() ? nullptr : &entry->second;
}

idx_t ClampCardinality(long double value) {
	const auto maximum = static_cast<long double>(DConstants::INVALID_INDEX - 1);
	if (value >= maximum) {
		return DConstants::INVALID_INDEX - 1;
	}
	return static_cast<idx_t>(std::ceil(value));
}

static idx_t EstimateFixedExpansionRows(const GqlFanoutStatistics &statistics, const string &label,
                                        const string &direction, idx_t seed_rows) {
	if (seed_rows == DConstants::INVALID_INDEX) {
		return DConstants::INVALID_INDEX;
	}
	auto stats = TryEdgeLabelStats(statistics, label);
	if (!stats) {
		return DConstants::INVALID_INDEX;
	}
	auto active_vertices = direction == "out" ? stats->outgoing_vertex_count : stats->incoming_vertex_count;
	if (active_vertices == 0 || seed_rows == 0) {
		return 0;
	}
	auto estimate = static_cast<long double>(seed_rows) * stats->edge_count / active_vertices;
	// A bag of seeds may visit the same edge many times. Edge count is not
	// an upper bound unless seed uniqueness has been proved.
	return ClampCardinality(estimate);
}

static idx_t EstimateBoundedPathRows(const GqlFanoutStatistics &statistics, const GqlBindingAccessPath &path,
                                     idx_t seed_rows) {
	if (seed_rows == DConstants::INVALID_INDEX) {
		return DConstants::INVALID_INDEX;
	}
	if (path.unbounded) {
		auto stats = TryEdgeLabelStats(statistics, path.edge_label);
		if (!stats) {
			return DConstants::INVALID_INDEX;
		}
		auto maximum_degree =
		    path.expansion_direction == "out" ? stats->max_outgoing_degree : stats->max_incoming_degree;
		if (maximum_degree > 1) {
			return DConstants::INVALID_INDEX;
		}
		// Functional relationships such as REPLY_OF produce one chain per
		// seed rather than a branching traversal. Four rows per seed is a
		// conservative small-frontier estimate; it affects only the choice
		// between direct row fetch and bulk scan, never query semantics.
		auto estimate = static_cast<long double>(seed_rows) * 4;
		return ClampCardinality(estimate);
	}
	// Cost estimation must have bounded planning work even for a very large
	// user-supplied repetition bound. This does not restrict execution semantics.
	if (path.maximum_repetitions > 64)
		return DConstants::INVALID_INDEX;
	idx_t frontier = seed_rows;
	idx_t result = 0;
	for (idx_t depth = 1; depth <= path.maximum_repetitions; depth++) {
		frontier = EstimateFixedExpansionRows(statistics, path.edge_label, path.expansion_direction, frontier);
		if (frontier == DConstants::INVALID_INDEX) {
			return frontier;
		}
		if (depth >= path.minimum_repetitions) {
			result = ClampCardinality(static_cast<long double>(result) + frontier);
		}
	}
	return result;
}

// Statistics are read through the caller's catalog/transaction, never by
// executing aggregate queries while binding. Referenced relations without a
// single native table deliberately retain an unknown estimate.
bool GqlProbePropertyIndex(ClientContext &context, TableCatalogEntry &table, const string &column, const Value &literal,
                           idx_t limit, vector<idx_t> &rowids) {
	auto &storage = table.Cast<DuckTableEntry>().GetStorage();
	auto &info = storage.GetDataTableInfo();
	info->BindIndexes(context, ART::TYPE_NAME);
	auto &definition = table.GetColumn(Identifier(column));
	Value value;
	try {
		value = literal.DefaultCastAs(definition.Type());
	} catch (const Exception &) {
		return false;
	}
	if (value.IsNull())
		return false;
	for (auto entry : info->GetIndexes().IndexEntries()) {
		if (entry->GetBindState() != IndexBindState::BOUND || entry->GetIndexType() != ART::TYPE_NAME)
			continue;
		auto art = entry->GetReadHandle<ART>();
		if (art->UnboundExpressionCount() != 1 || art->GetColumnIds().size() != 1 ||
		    art->GetColumnIds()[0] != definition.StorageOid())
			continue;
		auto expression = art->CopyUnboundExpression(0);
		// Expression indexes are not equivalent to a property equality.
		if (expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF)
			continue;
		auto predicate = BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, expression->Copy(),
		                                                   make_uniq<BoundConstantExpression>(value));
		auto scan = art->TryInitializeScan(*expression, *predicate);
		set<row_t> matches;
		if (!scan || !art->Scan(*scan, limit, matches))
			return false;
		for (auto delta : {IndexDeltaType::DELETED_ROWS_IN_USE, IndexDeltaType::ADDED_DATA_DURING_CHECKPOINT}) {
			auto extra = art.FindDelta(delta);
			if (!extra)
				continue;
			auto delta_scan = extra->TryInitializeScan(*expression, *predicate);
			if (!delta_scan || !extra->Scan(*delta_scan, limit, matches))
				return false;
		}
		for (auto row : matches) {
			if (row < 0)
				return false;
			rowids.push_back(static_cast<idx_t>(row));
		}
		return true;
	}
	return false;
}

class GqlNativeStatistics {
public:
	GqlNativeStatistics(ClientContext &context_p, const GqlElementTableBinding &binding) : context(context_p) {
		if (!binding.relation_sql.empty())
			return;
		InitFromTable(binding.catalog_name, binding.schema_name, binding.table_name);
	}

	GqlNativeStatistics(ClientContext &context_p, const string &catalog_name, const string &schema_name,
	                    const string &table_name)
	    : context(context_p) {
		InitFromTable(catalog_name, schema_name, table_name);
	}

	void InitFromTable(const string &catalog_name, const string &schema_name, const string &table_name) {
		auto &catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
		auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(schema_name),
		                              Identifier(table_name), OnEntryNotFound::RETURN_NULL);
		if (!entry || !entry->Cast<TableCatalogEntry>().IsDuckTable())
			return;
		table = &entry->Cast<TableCatalogEntry>();
		auto info = table->GetStorageInfo(context);
		if (info.cardinality.IsValid())
			rows = info.cardinality.GetIndex();
		for (const auto &index : info.index_info) {
			if (index.column_set.size() == 1) {
				auto column = *index.column_set.begin();
				indexed.insert(column);
				if (index.is_unique)
					unique.insert(column);
			}
		}
	}

	bool HasIndex(const string &column, bool require_unique = false) const {
		if (!table || !table->ColumnExists(Identifier(column)))
			return false;
		auto physical = table->GetColumn(Identifier(column)).StorageOid();
		return (require_unique ? unique : indexed).count(physical) > 0;
	}

	idx_t Distinct(const string &column) {
		auto key = StringUtil::Lower(column);
		auto found = distinct.find(key);
		if (found != distinct.end())
			return found->second;
		idx_t count = DConstants::INVALID_INDEX;
		if (table && table->ColumnExists(Identifier(column))) {
			auto &definition = table->GetColumn(Identifier(column));
			auto stats = table->GetStatistics(context, definition.Logical().index);
			if (stats && stats->GetDistinctCount() > 0)
				count = stats->GetDistinctCount();
		}
		distinct[key] = count;
		return count;
	}

	// A bounded ART probe supplies cost information for literal seeds without
	// executing a planning-time SQL query or scanning a property column. The
	// caller uses rowids only when the current CSR proves their identity mapping.
	bool Probe(const string &column, const Value &literal, vector<idx_t> &rowids) {
		return table && HasIndex(column) && GqlProbePropertyIndex(context, *table, column, literal, 64, rowids);
	}

	double Selectivity(const GqlExpressionProgram &program, idx_t node, idx_t binding,
	                   const GqlElementTableBinding &mapping, bool intersect_bounds) {
		if (!table)
			return 1;
		if (!intersect_bounds && node < program.node_types.size() &&
		    static_cast<GqlExpressionType>(program.node_types[node]) == GqlExpressionType::BINARY &&
		    static_cast<GqlBinaryOperator>(program.operators[node]) == GqlBinaryOperator::AND) {
			auto left = node + 1, right = GqlExpressionEnd(program, left);
			return MinValue<double>(Selectivity(program, left, binding, mapping, false),
			                        Selectivity(program, right, binding, mapping, false));
		}
		struct Interval {
			double low, high;
			double lower = -std::numeric_limits<double>::infinity();
			double upper = std::numeric_limits<double>::infinity();
			bool lower_inclusive = true, upper_inclusive = true;
			idx_t ndv;
		};
		unordered_map<string, Interval> intervals;
		double selectivity = 1;
		auto numeric = [](Value value) {
			switch (value.type().id()) {
			case LogicalTypeId::DATE:
			case LogicalTypeId::TIMESTAMP:
			case LogicalTypeId::TIMESTAMP_SEC:
			case LogicalTypeId::TIMESTAMP_MS:
			case LogicalTypeId::TIMESTAMP_NS:
			case LogicalTypeId::TIMESTAMP_TZ:
				return static_cast<double>(value.DefaultCastAs(LogicalType::TIMESTAMP).GetValue<timestamp_t>().value);
			default:
				return value.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
			}
		};
		auto collect = [&](auto &self, idx_t cursor) -> void {
			if (cursor >= program.node_types.size() ||
			    static_cast<GqlExpressionType>(program.node_types[cursor]) != GqlExpressionType::BINARY)
				return;
			auto op = static_cast<GqlBinaryOperator>(program.operators[cursor]);
			auto left = cursor + 1, right = GqlExpressionEnd(program, left);
			if (op == GqlBinaryOperator::AND) {
				self(self, left);
				self(self, right);
				return;
			}
			auto property = [&](idx_t index) {
				return static_cast<GqlExpressionType>(program.node_types[index]) ==
				           GqlExpressionType::PROPERTY_REFERENCE &&
				       program.binding_indices[index] == binding;
			};
			auto literal = [&](idx_t index) {
				return static_cast<GqlExpressionType>(program.node_types[index]) == GqlExpressionType::LITERAL;
			};
			bool reversed = false;
			if (!(property(left) && literal(right))) {
				if (!(literal(left) && property(right)))
					return;
				std::swap(left, right);
				reversed = true;
			}
			string column;
			if (!TryFindCaseInsensitive(mapping.property_columns, program.properties[left], column) ||
			    !table->ColumnExists(Identifier(column)))
				return;
			if (op == GqlBinaryOperator::EQUAL) {
				auto ndv = Distinct(column);
				if (ndv != DConstants::INVALID_INDEX)
					selectivity = MinValue<double>(selectivity, 1.0 / MaxValue<idx_t>(1, ndv));
				return;
			}
			if (op != GqlBinaryOperator::LESS_THAN && op != GqlBinaryOperator::LESS_THAN_OR_EQUAL &&
			    op != GqlBinaryOperator::GREATER_THAN && op != GqlBinaryOperator::GREATER_THAN_OR_EQUAL)
				return;
			// A parameter's value is unknown here, so its range stays unknown too.
			if (static_cast<GqlLiteralType>(program.operators[right]) == GqlLiteralType::PARAMETER)
				return;
			auto &definition = table->GetColumn(Identifier(column));
			auto stats = table->GetStatistics(context, definition.Logical().index);
			if (!stats || stats->GetStatsType() != StatisticsType::NUMERIC_STATS || !NumericStats::HasMinMax(*stats))
				return;
			// Unsupported casts remain unknown; ordinary binding reports user errors.
			try {
				auto value = numeric(Value(program.values[right]).DefaultCastAs(definition.Type()));
				auto low = numeric(NumericStats::Min(*stats)), high = numeric(NumericStats::Max(*stats));
				if (!std::isfinite(value) || !std::isfinite(low) || !std::isfinite(high) || high < low)
					return;
				auto found = intervals.find(column);
				if (found == intervals.end())
					found = intervals
					            .emplace(column, Interval {low, high, -std::numeric_limits<double>::infinity(),
					                                       std::numeric_limits<double>::infinity(), true, true,
					                                       Distinct(column)})
					            .first;
				auto &range = found->second;
				bool less = op == GqlBinaryOperator::LESS_THAN || op == GqlBinaryOperator::LESS_THAN_OR_EQUAL;
				if (reversed)
					less = !less;
				bool inclusive =
				    op == GqlBinaryOperator::LESS_THAN_OR_EQUAL || op == GqlBinaryOperator::GREATER_THAN_OR_EQUAL;
				if (less && value <= range.upper) {
					range.upper_inclusive = value < range.upper ? inclusive : range.upper_inclusive && inclusive;
					range.upper = value;
				} else if (!less && value >= range.lower) {
					range.lower_inclusive = value > range.lower ? inclusive : range.lower_inclusive && inclusive;
					range.lower = value;
				}
			} catch (const Exception &) {
			}
		};
		collect(collect, node);
		for (const auto &entry : intervals) {
			const auto &range = entry.second;
			auto low = MaxValue<double>(range.low, range.lower), high = MinValue<double>(range.high, range.upper);
			double fraction;
			if (low > high || (low == high && ((low == range.lower && !range.lower_inclusive) ||
			                                   (high == range.upper && !range.upper_inclusive))))
				fraction = 0;
			else if (range.high == range.low)
				fraction = 1;
			else if (low == high)
				fraction = range.ndv == DConstants::INVALID_INDEX ? 1 : 1.0 / MaxValue<idx_t>(1, range.ndv);
			else
				fraction = (high - low) / (range.high - range.low);
			// Bounds on one property form an interval. Separate properties still
			// use the conservative minimum rather than assuming independence.
			selectivity = MinValue<double>(selectivity, fraction);
		}
		return selectivity;
	}

	idx_t Width(const vector<string> &columns) const {
		idx_t width = 0;
		if (table) {
			for (const auto &column : table->GetColumns().Logical()) {
				if (!columns.empty() && std::none_of(columns.begin(), columns.end(), [&](const string &name) {
					    return StringUtil::CIEquals(name, column.Name().GetIdentifierName());
				    }))
					continue;
				switch (column.Type().id()) {
				case LogicalTypeId::VARCHAR:
					width += 32;
					break;
				case LogicalTypeId::LIST:
				case LogicalTypeId::STRUCT:
					width += 64;
					break;
				default:
					width += 8;
					break;
				}
			}
		}
		return MaxValue<idx_t>(8, width ? width : (columns.empty() ? 64 : columns.size() * 16));
	}

	idx_t rows = DConstants::INVALID_INDEX;

private:
	ClientContext &context;
	optional_ptr<TableCatalogEntry> table;
	unordered_map<string, idx_t> distinct;
	unordered_set<column_t> indexed;
	unordered_set<column_t> unique;
};

static GqlPlanCost AccessCost(const GqlCostModel &cost_model, const GqlBindingAccessPath &path, idx_t total_rows) {
	auto scan = cost_model.Scan(total_rows, path.cardinality.rows, path.cardinality.row_width);
	if (path.type == GqlBindingAccessPathType::LABEL_POSTING_FETCH) {
		return cost_model.Fetch(path.candidate_rows, path.cardinality.row_width);
	}

	if (path.type == GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP) {
		// The candidate relation guarantees its point predicate before traversal.
		// DuckDB may implement it with either ART or a scan; both are legal costs.
		auto lookup = cost_model.Lookup(total_rows, path.candidate_rows, path.cardinality.row_width);
		auto candidate_scan = cost_model.Scan(total_rows, path.candidate_rows, path.cardinality.row_width);
		auto result = lookup.Total() < candidate_scan.Total() ? lookup : candidate_scan;
		if (path.candidate_rows != DConstants::INVALID_INDEX) {
			result.join += cost_model.Join(0, 0, path.candidate_rows, 0).join;
			result.peak_memory_bytes = MaxValue<idx_t>(
			    result.peak_memory_bytes,
			    ClampCardinality(static_cast<long double>(path.candidate_rows) * path.cardinality.row_width));
		}
		return result;
	}
	if (path.native_index_filter) {
		auto lookup = cost_model.Lookup(total_rows, path.cardinality.rows, path.cardinality.row_width);
		return lookup.Total() < scan.Total() ? lookup : scan;
	}
	return scan;
}

static void PublishAccessPlan(ClientContext &context, const string &graph_name, const GqlAccessPathPlan &plan);

// The IDs a vertex can have given every label a stage requires of it. Bulk loads store each label's
// vertices together, so DuckDB skips the row groups outside this range by their min/max statistics.
// Only an unchanged snapshot's postings list every such vertex: an insert could add one elsewhere.
static bool VertexLabelIdRange(ClientContext &context, const shared_ptr<const GqlCsrSnapshot> &snapshot,
                               const GqlTableGraphBinding &graph, const GqlAccessMatchStage &stage, idx_t binding,
                               uint64_t &low, uint64_t &high) {
	if (!snapshot || !StringUtil::CIEquals(graph.vertex.ownership, "MANAGED") || graph.vertex.IsPartitionedManaged() ||
	    graph.vertex.key_column != "__gql_id" || !GqlCsrHasVertexLabels(*snapshot)) {
		return false;
	}
	bool constrained = false;
	low = 0;
	high = NumericLimits<uint64_t>::Maximum();
	for (const auto &pattern : stage.patterns) {
		for (const auto &element : pattern.elements) {
			if (element.binding_index != binding || element.type != GqlPatternElementType::VERTEX) {
				continue;
			}
			for (const auto &label : StringUtil::Split(element.label, ';')) {
				uint64_t label_low, label_high;
				if (label.empty()) {
					continue;
				}
				if (!GqlCsrLabelIdRange(*snapshot, label, label_low, label_high)) {
					return false;
				}
				// A vertex has every listed label, so its ID lies in each label's range.
				low = MaxValue(low, label_low);
				high = MinValue(high, label_high);
				constrained = true;
			}
		}
	}
	return constrained && GqlCsrUnchangedSinceBuild(context, *snapshot);
}

GqlAccessPathPlan GqlOptimizeAccessPathsLegacy(ClientContext &context, const string &graph_name,
                                               const GqlTableGraphBinding &graph, const GqlAccessPathInput &input);

static GqlAccessPathPlan GqlOptimizeAccessPathsCost(ClientContext &context, const string &graph_name,
                                                    const GqlTableGraphBinding &graph,
                                                    const GqlAccessPathInput &input) {
	if (input.root >= input.nodes.size() || input.binding_types.empty() || input.match_stages.empty()) {
		throw InternalException("Cannot optimize empty GQL graph access paths");
	}

	auto snapshot = GqlTryGetCsrSnapshot(context, graph_name);
	if (snapshot && graph.cached_reference_ids && snapshot->source_snapshot_id != graph.source_snapshot_id)
		snapshot.reset();
	// Keyed IDs need no lookup: a join with the source table finds them.
	const bool can_fetch_referenced = snapshot && graph.cached_reference_ids && !graph.keyed_ids;

	GqlFanoutStatistics statistics;
	// A valid CSR reflects table-write invalidation too, so prefer its fresh
	// statistics when available (including after direct SQL writes).
	if (snapshot) {
		for (const auto &label : snapshot->label_ids) {
			if (label.second < snapshot->edge_label_stats.size() &&
			    snapshot->edge_label_stats[label.second].edge_count > 0) {
				statistics[label.first] = snapshot->edge_label_stats[label.second];
			}
		}
	}
	if (statistics.empty()) {
		statistics = GqlLoadFanoutStatistics(context, graph.graph_id);
	}
	const bool can_use_vertex_postings = StringUtil::CIEquals(graph.vertex.key_column, "__gql_id") &&
	                                     StringUtil::CIEquals(graph.vertex.label_column, "__gql_label") &&
	                                     graph.vertex.label_is_list && snapshot;
	const bool can_use_edge_expansion = StringUtil::CIEquals(graph.edge.key_column, "__gql_edge_id") &&
	                                    StringUtil::CIEquals(graph.edge_source_column, "__gql_source_id") &&
	                                    StringUtil::CIEquals(graph.edge_target_column, "__gql_target_id") &&
	                                    StringUtil::CIEquals(graph.edge.label_column, "__gql_type") &&
	                                    !graph.edge.label_is_list && snapshot && snapshot->edge_labels_single;
	const bool can_fetch_vertices =
	    snapshot && snapshot->HasVertexRowIds() && StringUtil::CIEquals(graph.vertex.ownership, "MANAGED");
	const bool can_fetch_edges =
	    snapshot && snapshot->HasEdgeRowIds() && StringUtil::CIEquals(graph.edge.ownership, "MANAGED");

	vector<bool> edge_expandable(input.binding_types.size(), false);
	vector<bool> edge_requires_table(input.binding_types.size(), false);
	if (can_use_edge_expansion) {
		for (idx_t binding_index = 0; binding_index < input.binding_types.size(); binding_index++) {
			edge_expandable[binding_index] = input.binding_types[binding_index] == GqlPatternElementType::EDGE;
		}
		for (idx_t binding_index = 0; binding_index < input.binding_types.size(); binding_index++) {
			if (!edge_expandable[binding_index]) {
				continue;
			}
			for (const auto &program : input.predicates) {
				if (ProgramReadsBindingProperty(program, binding_index)) {
					edge_requires_table[binding_index] = true;
				}
			}
			for (const auto &program : input.projections) {
				if (ProgramReadsBindingProperty(program, binding_index) ||
				    ProgramProjectsGraphValue(program, binding_index)) {
					edge_requires_table[binding_index] = true;
				}
			}
		}
	}

	vector<vector<GqlLiteralEquality>> vertex_literal_equalities(input.binding_types.size());
	vector<bool> property_filtered(input.binding_types.size(), false);
	for (idx_t binding_index = 0; binding_index < input.binding_types.size(); binding_index++) {
		if (input.binding_types[binding_index] != GqlPatternElementType::VERTEX) {
			continue;
		}
		for (const auto &predicate : input.predicates) {
			CollectLiteralEqualityConjuncts(predicate, 0, binding_index, vertex_literal_equalities[binding_index]);
			for (idx_t node = 0; node < predicate.node_types.size(); node++) {
				if (static_cast<GqlExpressionType>(predicate.node_types[node]) ==
				        GqlExpressionType::PROPERTY_REFERENCE &&
				    predicate.binding_indices[node] == binding_index) {
					property_filtered[binding_index] = true;
				}
			}
		}
	}

	// Keep cardinality and physical costs on the same model. Without complete
	// endpoint analysis the established multi-edge estimator remains in use.
	const bool analyzed_domains = snapshot && snapshot->endpoint_statistics;
	GqlCostModel cost_model;
	GqlNativeStatistics vertex_statistics(context, graph.vertex);
	GqlNativeStatistics edge_statistics(context, graph.edge);
	vector<GqlNativeStatistics> vertex_partition_stats;
	vector<GqlNativeStatistics> edge_partition_stats;
	unordered_map<uint64_t, idx_t> vertex_partition_index;
	unordered_map<uint64_t, idx_t> edge_partition_index;
	idx_t partitioned_vertex_total = 0;
	bool partitioned_vertex_known = graph.vertex.IsPartitionedManaged();
	for (const auto &partition : graph.vertex.managed_partitions) {
		vertex_partition_index[partition.element_table_id] = vertex_partition_stats.size();
		vertex_partition_stats.emplace_back(context, partition.catalog_name, partition.schema_name,
		                                    partition.table_name);
		auto r = vertex_partition_stats.back().rows;
		if (r == DConstants::INVALID_INDEX) {
			partitioned_vertex_known = false;
		} else {
			partitioned_vertex_total += r;
		}
	}
	idx_t partitioned_edge_total = 0;
	bool partitioned_edge_known = graph.edge.IsPartitionedManaged();
	for (const auto &partition : graph.edge.managed_partitions) {
		edge_partition_index[partition.element_table_id] = edge_partition_stats.size();
		edge_partition_stats.emplace_back(context, partition.catalog_name, partition.schema_name, partition.table_name);
		auto r = edge_partition_stats.back().rows;
		if (r == DConstants::INVALID_INDEX) {
			partitioned_edge_known = false;
		} else {
			partitioned_edge_total += r;
		}
	}
	vector<string> binding_label_specs(input.binding_types.size());
	for (const auto &stage : input.match_stages) {
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (!element.label.empty()) {
					auto &spec = binding_label_specs[element.binding_index];
					spec += (spec.empty() ? "" : ";") + element.label;
				}
			}
		}
	}
	auto single_vertex_partition = [&](idx_t binding) -> const GqlManagedPartition * {
		if (!graph.vertex.IsPartitionedManaged()) {
			return nullptr;
		}
		auto matched = graph.vertex.MatchingManagedPartitions(binding_label_specs[binding]);
		return matched.size() == 1 ? matched[0] : nullptr;
	};
	auto single_edge_partition = [&](idx_t binding) -> const GqlManagedPartition * {
		if (!graph.edge.IsPartitionedManaged()) {
			return nullptr;
		}
		auto matched = graph.edge.MatchingManagedPartitions(binding_label_specs[binding]);
		return matched.size() == 1 ? matched[0] : nullptr;
	};
	auto stats_for_binding = [&](idx_t binding) -> GqlNativeStatistics & {
		if (input.binding_types[binding] == GqlPatternElementType::VERTEX) {
			if (auto *p = single_vertex_partition(binding)) {
				return vertex_partition_stats[vertex_partition_index[p->element_table_id]];
			}
			return vertex_statistics;
		}
		if (auto *p = single_edge_partition(binding)) {
			return edge_partition_stats[edge_partition_index[p->element_table_id]];
		}
		return edge_statistics;
	};
	auto partitioned_rows_for_label = [&](const GqlElementTableBinding &table, const string &label_spec,
	                                      const vector<GqlNativeStatistics> &pstats,
	                                      const unordered_map<uint64_t, idx_t> &pindex) -> idx_t {
		auto matched = table.MatchingManagedPartitions(label_spec);
		idx_t total = 0;
		for (const auto *p : matched) {
			auto r = pstats[pindex.at(p->element_table_id)].rows;
			if (r == DConstants::INVALID_INDEX) {
				return DConstants::INVALID_INDEX;
			}
			total += r;
		}
		return total;
	};
	const auto vertex_count = snapshot ? snapshot->vertex_ids.size()
	                                   : (partitioned_vertex_known ? partitioned_vertex_total : vertex_statistics.rows);
	const auto edge_count =
	    snapshot ? snapshot->edge_count : (partitioned_edge_known ? partitioned_edge_total : edge_statistics.rows);
	// Rows a scan filtered on one edge type reads: only the row groups holding that type.
	auto edge_scan_rows = [&](const string &label) {
		if (graph.edge.IsPartitionedManaged()) {
			auto r = partitioned_rows_for_label(graph.edge, label, edge_partition_stats, edge_partition_index);
			return r != DConstants::INVALID_INDEX ? r : edge_count;
		}
		auto stats = TryEdgeLabelStats(statistics, label);
		if (!stats || !stats->row_groups)
			return edge_count;
		return MinValue<idx_t>(edge_count, NumericCast<idx_t>(stats->row_groups) * DEFAULT_ROW_GROUP_SIZE);
	};
	// Each vertex label's edges of every type, per direction. A CSR expansion reads all of a
	// seed's edges in its direction and drops other types, so this is the work it walks.
	unordered_map<uint32_t, pair<uint64_t, uint64_t>> label_degree_totals;
	if (snapshot && snapshot->has_label_fanout_stats) {
		for (const auto &entry : snapshot->label_fanout_stats) {
			auto &totals = label_degree_totals[static_cast<uint32_t>(entry.first >> 32)];
			totals.first += entry.second.outgoing_edges;
			totals.second += entry.second.incoming_edges;
		}
	}

	vector<double> predicate_selectivity(input.binding_types.size(), 1);
	for (idx_t binding = 0; binding < input.binding_types.size(); binding++) {
		bool vertex = input.binding_types[binding] == GqlPatternElementType::VERTEX;
		auto &native = stats_for_binding(binding);
		for (const auto &program : input.predicates) {
			auto fraction =
			    native.Selectivity(program, 0, binding, vertex ? graph.vertex : graph.edge, analyzed_domains);
			predicate_selectivity[binding] = MinValue<double>(predicate_selectivity[binding], fraction);
		}
	}

	GqlAccessPathPlan compatibility_plan;
	if (std::any_of(input.nodes.begin(), input.nodes.end(), [](const GqlAccessLogicalNode &node) {
		    return node.type == GqlLogicalOperatorType::LEFT_APPLY || node.type == GqlLogicalOperatorType::INNER_APPLY;
	    })) {
		compatibility_plan = GqlOptimizeAccessPathsLegacy(context, graph_name, graph, input);
	}

	GqlAccessPathPlan result;
	result.stages.resize(input.match_stages.size());
	vector<bool> stage_planned(input.match_stages.size(), false);
	vector<GqlCardinalityEstimate> propagated_cardinality(input.binding_types.size());
	const auto memory_budget = BufferManager::GetBufferManager(context).GetMaxMemory();
	auto optimize_stage = [&](idx_t stage_index, const vector<bool> &available) {
		if (stage_index >= input.match_stages.size() || stage_planned[stage_index]) {
			throw InternalException("Invalid GQL access-path stage");
		}
		stage_planned[stage_index] = true;
		// The current lowering nests correlated sources as lateral trees. Their
		// actual invocation domain is not yet represented by our single-binding
		// cardinalities. Keep the established planner for these regions instead of
		// pretending that independent average fanouts cost their repeated execution.
		if (std::any_of(available.begin(), available.end(), [](bool value) { return value; })) {
			auto &fallback = result.stages[stage_index];
			fallback = compatibility_plan.stages[stage_index];
			for (idx_t binding = 0; binding < fallback.introduced.size(); binding++) {
				if (fallback.introduced[binding])
					propagated_cardinality[binding] = fallback.bindings[binding].cardinality;
			}
			return fallback.introduced;
		}

		const auto &stage = input.match_stages[stage_index];
		const bool stage_allows_element_fetch = stage.patterns.size() == 1;
		// Fetching a vertex by row costs far more than scanning one, so a stage seeded by an earlier
		// statement fetches only when the number of seeds is an estimate and not a guess.
		bool unknown_seeds = false;
		for (idx_t binding = 0; binding < input.external_seed_bindings.size(); binding++) {
			unknown_seeds |=
			    input.external_seed_bindings[binding] && input.external_seed_rows[binding] == DConstants::INVALID_INDEX;
		}
		auto &stage_plan = result.stages[stage_index];
		stage_plan.introduced.resize(input.binding_types.size(), false);
		stage_plan.bindings.resize(input.binding_types.size());
		for (idx_t binding_index = 0; binding_index < available.size(); binding_index++) {
			if (available[binding_index]) {
				stage_plan.bindings[binding_index].cardinality = propagated_cardinality[binding_index];
			}
		}
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (!available[element.binding_index]) {
					stage_plan.introduced[element.binding_index] = true;
				}
			}
		}
		// Rows a vertex table scan reads. Managed vertex IDs are row IDs + 1, so an ID range is a row
		// range, and DuckDB reads every row group that range overlaps in full.
		vector<idx_t> vertex_scan_rows(input.binding_types.size(), vertex_count);
		for (idx_t binding = 0; binding < input.binding_types.size(); binding++) {
			if (stage_plan.introduced[binding] && input.binding_types[binding] == GqlPatternElementType::VERTEX &&
			    graph.vertex.IsPartitionedManaged()) {
				auto r = partitioned_rows_for_label(graph.vertex, binding_label_specs[binding], vertex_partition_stats,
				                                    vertex_partition_index);
				if (r != DConstants::INVALID_INDEX) {
					vertex_scan_rows[binding] = r;
				}
				continue;
			}
			uint64_t low, high;
			if (stage_plan.introduced[binding] &&
			    VertexLabelIdRange(context, snapshot, graph, stage, binding, low, high)) {
				auto groups =
				    low > high ? 0 : (high - 1) / DEFAULT_ROW_GROUP_SIZE - (low - 1) / DEFAULT_ROW_GROUP_SIZE + 1;
				vertex_scan_rows[binding] =
				    MinValue<idx_t>(vertex_count, NumericCast<idx_t>(groups) * DEFAULT_ROW_GROUP_SIZE);
			}
		}
		auto vertex_access_cost = [&](const GqlBindingAccessPath &path, idx_t binding) {
			return AccessCost(cost_model, path,
			                  path.type == GqlBindingAccessPathType::TABLE_SCAN ? vertex_scan_rows[binding]
			                                                                    : vertex_count);
		};

		// Estimate scans and predicates independently of which physical access wins.
		// NDV is an estimate, never a uniqueness claim or a semantic row limit.
		for (idx_t binding = 0; binding < input.binding_types.size(); binding++) {
			auto &path = stage_plan.bindings[binding];
			auto is_vertex = input.binding_types[binding] == GqlPatternElementType::VERTEX;
			auto &native = stats_for_binding(binding);
			path.cardinality.row_width = native.Width(is_vertex && binding < input.vertex_fetch_columns.size()
			                                              ? input.vertex_fetch_columns[binding]
			                                              : vector<string>());
			if (available[binding])
				continue;
			if (is_vertex && graph.vertex.IsPartitionedManaged()) {
				path.cardinality.rows = vertex_scan_rows[binding];
			} else if (!is_vertex && graph.edge.IsPartitionedManaged()) {
				auto r = partitioned_rows_for_label(graph.edge, binding_label_specs[binding], edge_partition_stats,
				                                    edge_partition_index);
				path.cardinality.rows = r != DConstants::INVALID_INDEX ? r : edge_count;
			} else {
				path.cardinality.rows = is_vertex ? vertex_count : edge_count;
			}
			if (graph.keyed_ids && !snapshot) {
				path.cardinality.rows =
				    GqlEstimateReferencedRows(is_vertex ? graph.vertex : graph.edge, binding_label_specs[binding]);
			}
			path.cardinality.from_statistics = path.cardinality.rows != DConstants::INVALID_INDEX;
			if (is_vertex && binding < input.external_seed_bindings.size() && input.external_seed_bindings[binding]) {
				const auto seeds = input.external_seed_rows[binding];
				path.cardinality.rows =
				    MinValue<idx_t>(path.cardinality.rows, seeds == DConstants::INVALID_INDEX ? 32 : seeds);
				path.cardinality.from_statistics = true;
			}
			if (is_vertex) {
				for (const auto &equality : vertex_literal_equalities[binding]) {
					string column;
					if (!TryFindCaseInsensitive(graph.vertex.property_columns, equality.property_name, column))
						continue;
					path.native_index_filter |= native.HasIndex(column);
					if (graph.keyed_ids) {
						path.cardinality.rows = MinValue<idx_t>(
						    path.cardinality.rows, GqlEstimateReferencedRows(graph.vertex, binding_label_specs[binding],
						                                                     equality.property_name));
					}
					if (can_fetch_referenced && GqlReferencedKeyIsUnique(graph.vertex, equality.property_name))
						path.cardinality.rows = 1;
					if (native.HasIndex(column, true))
						path.cardinality.rows = MinValue<idx_t>(path.cardinality.rows, 1);
				}
			}
			for (const auto &pattern : stage.patterns) {
				for (const auto &element : pattern.elements) {
					if (element.binding_index != binding)
						continue;
					if (is_vertex && can_use_vertex_postings) {
						for (const auto &label : StringUtil::Split(element.label, ';')) {
							if (!label.empty())
								path.cardinality.rows =
								    MinValue<idx_t>(path.cardinality.rows, GqlLabelPostingSize(*snapshot, label));
						}
					} else if (!is_vertex) {
						path.edge_label = element.label;
						auto stats = TryEdgeLabelStats(statistics, element.label);
						if (stats)
							path.cardinality.rows = stats->edge_count;
					}
				}
			}
			if (predicate_selectivity[binding] < 1 && path.cardinality.rows != DConstants::INVALID_INDEX) {
				auto total = path.cardinality.rows;
				if (total != DConstants::INVALID_INDEX) {
					path.cardinality.rows =
					    MinValue<idx_t>(path.cardinality.rows, ClampCardinality(static_cast<long double>(total) *
					                                                            predicate_selectivity[binding]));
				}
			}

			path.cardinality.distinct_ids = path.cardinality.rows;
		}

		for (idx_t binding_index = 0; binding_index < input.binding_types.size(); binding_index++) {
			if (!stage_plan.introduced[binding_index] ||
			    input.binding_types[binding_index] != GqlPatternElementType::VERTEX) {
				continue;
			}
			const auto *single_part = single_vertex_partition(binding_index);
			const auto matched_parts = graph.vertex.IsPartitionedManaged()
			                               ? graph.vertex.MatchingManagedPartitions(binding_label_specs[binding_index])
			                               : vector<const GqlManagedPartition *>();
			const auto &prop_indexes = single_part ? single_part->property_indexes : graph.vertex.property_indexes;
			const auto &prop_columns = single_part ? single_part->property_columns : graph.vertex.property_columns;
			auto &native = stats_for_binding(binding_index);
			const auto table_rows =
			    single_part && native.rows != DConstants::INVALID_INDEX ? native.rows : vertex_count;
			for (const auto &equality : vertex_literal_equalities[binding_index]) {
				string index_name;
				string property_column;
				if (!TryFindCaseInsensitive(prop_indexes, equality.property_name, index_name) ||
				    !TryFindCaseInsensitive(prop_columns, equality.property_name, property_column)) {
					continue;
				}
				auto &path = stage_plan.bindings[binding_index];
				auto candidate = path;
				candidate.type = GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP;
				candidate.property_name = equality.property_name;
				candidate.property_column = property_column;
				candidate.property_index_name = index_name;
				candidate.literal_type = equality.literal_type;
				candidate.literal_value = equality.literal_value;
				if (graph.vertex.IsPartitionedManaged() && !single_part && !matched_parts.empty()) {
					// Aggregate candidate rows across all matching partitions that carry this indexed property.
					idx_t sum_candidates = 0;
					bool any_known = false;
					for (const auto *mp : matched_parts) {
						string p_idx_name, p_col;
						if (!TryFindCaseInsensitive(mp->property_indexes, equality.property_name, p_idx_name) ||
						    !TryFindCaseInsensitive(mp->property_columns, equality.property_name, p_col)) {
							continue;
						}
						auto &p_native = vertex_partition_stats[vertex_partition_index[mp->element_table_id]];
						auto p_rows = p_native.rows;
						auto p_ndv = p_native.Distinct(p_col);
						if (p_native.HasIndex(p_col, true)) {
							sum_candidates += 1;
							any_known = true;
						} else if (p_rows != DConstants::INVALID_INDEX && p_ndv != DConstants::INVALID_INDEX) {
							sum_candidates +=
							    ClampCardinality(static_cast<long double>(p_rows) / MaxValue<idx_t>(1, p_ndv));
							any_known = true;
						}
					}
					candidate.candidate_rows = any_known ? sum_candidates : table_rows;
				} else {
					auto ndv = native.Distinct(property_column);
					candidate.candidate_rows =
					    native.HasIndex(property_column, true) ? 1
					    : table_rows == DConstants::INVALID_INDEX || ndv == DConstants::INVALID_INDEX
					        ? table_rows
					        : ClampCardinality(static_cast<long double>(table_rows) / MaxValue<idx_t>(1, ndv));
				}
				if (path.type != GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP ||
				    vertex_access_cost(candidate, binding_index).Total() <
				        vertex_access_cost(path, binding_index).Total()) {
					path = std::move(candidate);
				}
			}
		}

		bool has_literal_seed = false;
		for (idx_t binding_index = 0; binding_index < stage_plan.introduced.size(); binding_index++) {
			has_literal_seed |=
			    stage_plan.introduced[binding_index] && !vertex_literal_equalities[binding_index].empty();
		}
		if (can_use_vertex_postings) {
			for (const auto &pattern : stage.patterns) {
				for (const auto &element : pattern.elements) {
					if (element.type != GqlPatternElementType::VERTEX || element.label.empty() ||
					    !stage_plan.introduced[element.binding_index] ||
					    stage_plan.bindings[element.binding_index].type ==
					        GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP) {
						continue;
					}
					auto &path = stage_plan.bindings[element.binding_index];
					for (const auto &label : StringUtil::Split(element.label, ';')) {
						if (vertex_literal_equalities[element.binding_index].empty()) {
							// Keep the existing selective single-pattern plan, including
							// native table indexes not registered as graph property indexes.
							if (stage_allows_element_fetch && pattern.elements.size() > 1 && has_literal_seed) {
								continue;
							}
							auto cardinality = GqlLabelPostingSize(*snapshot, label);
							// A small, selective posting is a bounded independent
							// frontier; fetch its requested columns, not the table.
							if (can_fetch_vertices && element.binding_index < input.vertex_fetch_columns.size() &&
							    !input.vertex_fetch_columns[element.binding_index].empty() &&
							    cost_model.Fetch(cardinality, path.cardinality.row_width).Total() <
							        vertex_access_cost(path, element.binding_index).Total() &&
							    (path.type != GqlBindingAccessPathType::LABEL_POSTING_FETCH ||
							     cardinality < path.candidate_rows)) {
								path.type = GqlBindingAccessPathType::LABEL_POSTING_FETCH;
								path.label_postings = {label};
								path.candidate_rows = cardinality;
								path.fetch_columns = input.vertex_fetch_columns[element.binding_index];
							}
							continue;
						}
						if (cost_model.Fetch(GqlLabelPostingSize(*snapshot, label), 8).Total() >=
						        vertex_access_cost(path, element.binding_index).Total() ||
						    ContainsLabel(path.label_postings, label)) {
							continue;
						}
						path.label_postings.push_back(label);
						auto cardinality = GqlLabelPostingSize(*snapshot, label);
						if (path.cardinality.rows == DConstants::INVALID_INDEX || cardinality < path.cardinality.rows) {
							path.cardinality.rows = cardinality;
						}
					}
				}
			}
		}

		// Search physical alternatives within this MATCH region. Correlation and
		// OPTIONAL boundaries are fixed by optimize_pipeline, not reordered here.
		struct SearchState {
			GqlStageAccessPlan plan;
			vector<bool> reachable;
			vector<bool> scheduled;
			vector<bool> completed;
			vector<bool> frontier;
			vector<idx_t> component;
			vector<GqlCardinalityEstimate> domain;
		};
		struct SearchEdge {
			GqlAccessPatternElement left;
			GqlAccessPatternElement edge;
			GqlAccessPatternElement right;
			bool expand_allowed;
		};
		vector<SearchEdge> edges;
		vector<bool> seen_edge(input.binding_types.size(), false);
		for (const auto &pattern : stage.patterns) {
			for (idx_t part = 1; part < pattern.elements.size(); part += 2) {
				const auto &edge = pattern.elements[part];
				if (seen_edge[edge.binding_index] || !stage_plan.introduced[edge.binding_index])
					continue;
				seen_edge[edge.binding_index] = true;
				// Quantified factors with sibling edges retain their established lowering;
				// enumerating them requires a path identity contract for TRAIL checks.
				const bool supported = !edge.label.empty() && edge.label.find(';') == string::npos &&
				                       (!edge.quantified || pattern.elements.size() == 3);
				edges.push_back({pattern.elements[part - 1], edge, pattern.elements[part + 1], supported});
			}
		}
		SearchState initial {stage_plan,
		                     available,
		                     vector<bool>(input.binding_types.size(), false),
		                     vector<bool>(edges.size(), false),
		                     vector<bool>(input.binding_types.size(), false),
		                     {},
		                     {}};
		// Marginal endpoint distributions do not describe the tuple domain of a
		// joined or quantified region. Keep the existing estimates there until a
		// joint-domain model can cost the complete region. This is a statistics
		// eligibility boundary, not a restriction on query execution or search.
		const bool use_population_stats = stage.patterns.size() == 1 && stage.patterns[0].elements.size() == 3 &&
		                                  !stage.patterns[0].elements[1].quantified;
		// Resolve populations once per binding, outside the bounded beam search.
		vector<string> population_labels(input.binding_types.size());
		vector<vector<uint32_t>> required_labels(input.binding_types.size());
		vector<idx_t> population_rows(input.binding_types.size(),
		                              snapshot ? snapshot->vertex_ids.size() : DConstants::INVALID_INDEX);
		vector<bool> label_constrained(input.binding_types.size(), false);
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (element.type != GqlPatternElementType::VERTEX)
					continue;
				auto binding = element.binding_index;
				for (const auto &name : StringUtil::Split(element.label, ';')) {
					if (name.empty())
						continue;
					label_constrained[binding] = true;
					if (snapshot) {
						auto id = snapshot->label_ids.find(StringUtil::Lower(name));
						required_labels[binding].push_back(
						    id == snapshot->label_ids.end() ? std::numeric_limits<uint32_t>::max() : id->second);
					}
					if (!can_use_vertex_postings)
						continue;
					auto count = GqlLabelPostingSize(*snapshot, name);
					if (population_labels[binding].empty() || count < population_rows[binding]) {
						population_labels[binding] = name;
						population_rows[binding] = count;
					}
				}
			}
		}
		vector<GqlEndpointSummary> endpoint_summaries(edges.size());
		vector<bool> endpoint_available(edges.size(), false);
		// Exact endpoint classes are valid for each fixed edge even when the
		// surrounding MATCH contains other edges. Joined tuple domains below
		// carry multiplicity separately from distinct endpoint participation.

		for (idx_t index = 0; index < edges.size(); index++) {
			const auto &entry = edges[index];
			if (!snapshot || !snapshot->endpoint_statistics || !entry.expand_allowed || entry.edge.quantified)
				continue;
			auto label = snapshot->label_ids.find(StringUtil::Lower(entry.edge.label));
			auto source = entry.edge.reverse ? entry.right.binding_index : entry.left.binding_index;
			auto target = entry.edge.reverse ? entry.left.binding_index : entry.right.binding_index;
			auto &summary = endpoint_summaries[index];
			endpoint_available[index] = GqlSummarizeEndpointStatistics(
			    *snapshot, required_labels[source],
			    label == snapshot->label_ids.end() ? std::numeric_limits<uint32_t>::max() : label->second,
			    required_labels[target], summary);
			if (!endpoint_available[index])
				continue;
			population_rows[source] = summary.source_population;
			population_rows[target] = summary.target_population;
			for (auto binding : {source, target}) {
				auto &cardinality = initial.plan.bindings[binding].cardinality;
				cardinality.rows = MinValue<idx_t>(cardinality.rows, population_rows[binding]);
				cardinality.distinct_ids = MinValue<idx_t>(cardinality.distinct_ids, cardinality.rows);
			}
			initial.plan.bindings[entry.edge.binding_index].endpoint_edges = summary.edges;
		}
		const bool joint_region = edges.size() > 1 && std::any_of(endpoint_available.begin(), endpoint_available.end(),
		                                                          [](bool value) { return value; });
		for (idx_t binding = 0; binding < input.binding_types.size(); binding++) {
			initial.component.push_back(binding);
			initial.domain.push_back(initial.plan.bindings[binding].cardinality);
		}
		struct SeedFanout {
			bool available = false;
			idx_t population = 0, edges = 0, matching = 0;
		};
		vector<SeedFanout> seed_fanouts(edges.size() * 2);
		if (edges.size() > 1 && can_fetch_vertices) {
			vector<vector<idx_t>> seeds(input.binding_types.size());
			vector<bool> probed(input.binding_types.size(), false);
			idx_t probes = 0, adjacency_budget = 1048576;
			auto matches_labels = [&](idx_t vertex, idx_t binding) {
				for (auto label : required_labels[binding]) {
					bool found = false;
					for (auto offset = snapshot->vertex_label_offsets[vertex];
					     offset < snapshot->vertex_label_offsets[vertex + 1]; offset++)
						found |= snapshot->vertex_label_ids[offset] == label;
					if (!found)
						return false;
				}
				return true;
			};
			for (idx_t binding = 0; binding < input.binding_types.size() && probes < 8; binding++) {
				if (!initial.plan.introduced[binding])
					continue;
				const auto *sp = single_vertex_partition(binding);
				auto &probe_stats = stats_for_binding(binding);
				const auto &pcols = sp ? sp->property_columns : graph.vertex.property_columns;
				uint64_t part_base_id = 0;
				bool part_contiguous = false;
				if (sp && snapshot->partitioned_managed) {
					for (const auto &vp : snapshot->vertex_partitions) {
						if (vp.element_table_id == sp->element_table_id && vp.ids_match_rowids && vp.row_count > 0) {
							part_base_id = vp.min_id;
							part_contiguous = true;
							break;
						}
					}
				}
				for (const auto &equality : vertex_literal_equalities[binding]) {
					string column;
					if (equality.literal_type == GqlLiteralType::NULL_VALUE ||
					    equality.literal_type == GqlLiteralType::PARAMETER ||
					    !TryFindCaseInsensitive(pcols, equality.property_name, column) || !probe_stats.HasIndex(column))
						continue;
					probes++;
					vector<idx_t> ids;
					if (!probe_stats.Probe(column, Value(equality.literal_value), ids))
						break;
					bool valid = !ids.empty();
					for (auto rowid : ids) {
						idx_t ordinal;
						const bool mapped =
						    snapshot->partitioned_managed
						        ? (part_contiguous &&
						           GqlTryGetCsrOrdinal(*snapshot, part_base_id + static_cast<uint64_t>(rowid), ordinal))
						        : GqlTryGetCsrOrdinalByRowId(*snapshot, static_cast<uint64_t>(rowid), ordinal);
						if (!mapped) {
							valid = false;
							break;
						}
						if (matches_labels(ordinal, binding))
							seeds[binding].push_back(ordinal);
					}
					probed[binding] = valid && !seeds[binding].empty();
					break;
				}
			}
			for (idx_t index = 0; index < edges.size(); index++) {
				const auto &entry = edges[index];
				if (!entry.expand_allowed || entry.edge.quantified)
					continue;
				auto label = snapshot->label_ids.find(StringUtil::Lower(entry.edge.label));
				if (label == snapshot->label_ids.end())
					continue;
				for (idx_t side = 0; side < 2; side++) {
					auto binding = side == 0 ? entry.left.binding_index : entry.right.binding_index;
					auto other = side == 0 ? entry.right.binding_index : entry.left.binding_index;
					if (!probed[binding])
						continue;
					auto outgoing = (side == 0) != entry.edge.reverse;
					const auto &offsets = outgoing ? snapshot->outgoing_offsets : snapshot->incoming_offsets;
					const auto &neighbors = outgoing ? snapshot->outgoing_neighbors : snapshot->incoming_neighbors;
					const auto &labels = outgoing ? snapshot->outgoing_label_ids : snapshot->incoming_label_ids;
					auto &fanout = seed_fanouts[index * 2 + side];
					idx_t visits = 0;
					bool within_budget = true;
					for (auto vertex : seeds[binding]) {
						auto degree = offsets[vertex + 1] - offsets[vertex];
						if (degree > adjacency_budget - visits) {
							within_budget = false;
							break;
						}
						visits += degree;
					}
					if (!within_budget)
						continue;
					adjacency_budget -= visits;
					fanout.available = true;
					fanout.population = seeds[binding].size();
					for (auto vertex : seeds[binding]) {
						for (idx_t offset = offsets[vertex]; offset < offsets[vertex + 1]; offset++) {
							if ((offset & 4095) == 0 && context.IsInterrupted())
								throw InterruptException();
							if (labels[offset] != label->second)
								continue;
							fanout.edges++;
							fanout.matching += matches_labels(neighbors[offset], other);
						}
					}
				}
			}
		}
		auto label_distribution = [&](idx_t binding, const string &label, GqlCsrLabelFanoutStats &result) {
			if (!use_population_stats || !snapshot || !snapshot->has_label_fanout_stats ||
			    population_labels[binding].empty())
				return false;
			auto vertex_label = snapshot->label_ids.find(StringUtil::Lower(population_labels[binding]));
			auto edge_label = snapshot->label_ids.find(StringUtil::Lower(label));
			if (vertex_label != snapshot->label_ids.end() && edge_label != snapshot->label_ids.end()) {
				auto found =
				    snapshot->label_fanout_stats.find(GqlCsrLabelFanoutKey(vertex_label->second, edge_label->second));
				if (found != snapshot->label_fanout_stats.end())
					result = found->second;
			}
			return true;
		};
		// Edges a CSR expansion from each seed walks in total, and of its edge type.
		auto seed_adjacency = [&](idx_t binding, const string &label, const string &direction) {
			pair<double, double> result {0, 0};
			if (!snapshot || snapshot->vertex_ids.empty())
				return result;
			const bool outgoing = direction == "out";
			result.first = static_cast<double>(snapshot->edge_count) / snapshot->vertex_ids.size();
			if (auto stats = TryEdgeLabelStats(statistics, label))
				result.second = static_cast<double>(stats->edge_count) / snapshot->vertex_ids.size();
			auto vertex_label = population_labels[binding].empty()
			                        ? snapshot->label_ids.end()
			                        : snapshot->label_ids.find(StringUtil::Lower(population_labels[binding]));
			auto totals = vertex_label == snapshot->label_ids.end() ? label_degree_totals.end()
			                                                        : label_degree_totals.find(vertex_label->second);
			if (totals == label_degree_totals.end() || population_rows[binding] == 0 ||
			    population_rows[binding] == DConstants::INVALID_INDEX)
				return result;
			const auto population = static_cast<double>(population_rows[binding]);
			result.first = (outgoing ? totals->second.first : totals->second.second) / population;
			auto edge_label = snapshot->label_ids.find(StringUtil::Lower(label));
			auto typed =
			    edge_label == snapshot->label_ids.end()
			        ? snapshot->label_fanout_stats.end()
			        : snapshot->label_fanout_stats.find(GqlCsrLabelFanoutKey(vertex_label->second, edge_label->second));
			result.second = typed == snapshot->label_fanout_stats.end()
			                    ? 0
			                    : (outgoing ? typed->second.outgoing_edges : typed->second.incoming_edges) / population;
			return result;
		};
		auto schedule = [&](SearchState &state, idx_t binding) {
			if (state.plan.introduced[binding] && !state.scheduled[binding]) {
				state.plan.source_order.push_back(binding);
				state.scheduled[binding] = true;
			}
		};
		auto seed = [&](SearchState &state, idx_t binding) {
			if (state.reachable[binding])
				return;
			auto &path = state.plan.bindings[binding];
			path.cost = vertex_access_cost(path, binding);
			path.cost.ApplyMemoryBudget(memory_budget);
			state.plan.cost.Add(path.cost);
			schedule(state, binding);
			state.reachable[binding] = true;
		};
		auto attach_vertex = [&](SearchState &state, idx_t binding, const SearchEdge &entry, idx_t fetch_rows) {
			if (state.reachable[binding])
				return;
			auto &path = state.plan.bindings[binding];
			auto fetch = cost_model.Fetch(fetch_rows, path.cardinality.row_width);
			auto scan = vertex_access_cost(path, binding);
			if ((can_fetch_vertices || can_fetch_referenced) && !unknown_seeds &&
			    (path.type == GqlBindingAccessPathType::TABLE_SCAN ||
			     path.type == GqlBindingAccessPathType::LABEL_POSTING_FETCH) &&
			    binding < input.vertex_fetch_columns.size() && !input.vertex_fetch_columns[binding].empty() &&
			    fetch.Total() < scan.Total()) {
				path.type = can_fetch_referenced ? GqlBindingAccessPathType::REFERENCED_ELEMENT_FETCH
				                                 : GqlBindingAccessPathType::BATCHED_ELEMENT_FETCH;
				path.label_postings.clear();
				path.fetch_columns = input.vertex_fetch_columns[binding];
				path.fetch_id_binding = entry.edge.binding_index;
				bool native =
				    state.plan.bindings[entry.edge.binding_index].type == GqlBindingAccessPathType::TABLE_SCAN;
				auto source_column = native ? graph.edge_source_column : "__gql_source_id";
				auto target_column = native ? graph.edge_target_column : "__gql_target_id";
				path.fetch_id_column = binding == entry.left.binding_index
				                           ? (entry.edge.reverse ? target_column : source_column)
				                           : (entry.edge.reverse ? source_column : target_column);
				path.cost = fetch;
				state.plan.cost.Add(fetch);
				schedule(state, binding);
				state.reachable[binding] = true;
			} else {
				seed(state, binding);
			}
		};

		// Access alternatives are seeded on demand. Eagerly scheduling all label
		// postings would expand entire labels even when a connected point frontier
		// can reach the same bindings much more cheaply.

		for (idx_t binding = 0; binding < initial.plan.bindings.size(); binding++) {
			if (initial.plan.bindings[binding].type == GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP)
				seed(initial, binding);
		}

		auto distinct_endpoints = [&](idx_t binding) {
			if (!input.duplicate_insensitive)
				return false;
			idx_t occurrences = 0;
			for (const auto &other_stage : input.match_stages) {
				for (const auto &pattern : other_stage.patterns) {
					for (const auto &element : pattern.elements)
						occurrences += element.binding_index == binding;
				}
			}
			if (occurrences != 1)
				return false;
			for (const auto &programs : {&input.projections, &input.predicates}) {
				for (const auto &program : *programs) {
					for (const auto index : program.binding_indices)
						if (index == binding)
							return false;
				}
			}
			return true;
		};
		// Known cardinalities precede unknown estimates only through cost; a missing
		// statistic is never interpreted as an empty graph or an unavailable path.
		constexpr idx_t BEAM_WIDTH = 16;
		constexpr idx_t SEARCH_BUDGET = 8192;
		idx_t considered = 0;
		bool bounded = false;
		vector<SearchState> beam;
		beam.push_back(std::move(initial));
		for (idx_t step = 0; step < edges.size(); step++) {
			vector<SearchState> next;
			for (const auto &state : beam) {
				bool greedy = considered >= SEARCH_BUDGET;
				for (idx_t index = 0; index < edges.size(); index++) {
					if (state.completed[index])
						continue;
					const auto &entry = edges[index];
					const auto &edge = entry.edge;
					const auto edge_binding = edge.binding_index;
					const bool has_endpoint_summary = endpoint_available[index];
					const auto &endpoint_summary = endpoint_summaries[index];
					auto seed_fanout = [&](idx_t binding) -> const SeedFanout * {
						if (state.frontier[binding])
							return nullptr;
						auto side = binding == entry.left.binding_index ? idx_t(0) : idx_t(1);
						const auto &fanout = seed_fanouts[index * 2 + side];
						return fanout.available ? &fanout : nullptr;
					};
					auto source_edges = [&](const string &direction) -> idx_t {
						return direction == "out" ? endpoint_summary.source_edges : endpoint_summary.target_edges;
					};
					auto endpoint_domain = [&](idx_t binding, const string &label, const string &direction,
					                           idx_t fallback) {
						if (has_endpoint_summary)
							return static_cast<idx_t>(direction == "out" ? endpoint_summary.source_active
							                                             : endpoint_summary.target_active);
						GqlCsrLabelFanoutStats distribution;
						if (!label_distribution(binding, label, distribution))
							return fallback;
						return static_cast<idx_t>(direction == "out" ? distribution.outgoing_vertices
						                                             : distribution.incoming_vertices);
					};
					auto estimate_expansion = [&](const SearchState &state, idx_t binding, const string &label,
					                              const string &direction, idx_t rows, GqlBindingAccessPath &path) {
						const auto stats = TryEdgeLabelStats(statistics, label);
						path.fanout_source = "unknown";
						if (rows == DConstants::INVALID_INDEX)
							return DConstants::INVALID_INDEX;
						if (!stats) {
							if (!has_endpoint_summary)
								return DConstants::INVALID_INDEX;
							path.fanout_source = "endpoint_population";
							path.fanout_population = population_rows[binding];
							path.fanout_edges = source_edges(direction);
							return idx_t(0);
						}
						path.fanout_source = "active_endpoints";
						path.fanout_population =
						    direction == "out" ? stats->outgoing_vertex_count : stats->incoming_vertex_count;
						path.fanout_edges = stats->edge_count;
						GqlCsrLabelFanoutStats distribution;
						const bool typed = label_distribution(binding, label, distribution);
						if (typed) {
							path.fanout_source = "label_active_endpoints";
							path.fanout_population =
							    direction == "out" ? distribution.outgoing_vertices : distribution.incoming_vertices;
							path.fanout_edges =
							    direction == "out" ? distribution.outgoing_edges : distribution.incoming_edges;
						}
						if (has_endpoint_summary) {
							path.fanout_edges = source_edges(direction);
							path.fanout_population =
							    direction == "out" ? endpoint_summary.source_active : endpoint_summary.target_active;
							path.fanout_source = "endpoint_active";
						}
						// Reached vertices are degree-biased, and property values can select hubs.
						// Use active endpoints for those domains; include zero-degree vertices only
						// for an independent population (or its known singleton).
						if ((use_population_stats || has_endpoint_summary) && snapshot && !state.frontier[binding] &&
						    (!property_filtered[binding] || population_rows[binding] <= 1)) {
							if (has_endpoint_summary) {
								path.fanout_source = "endpoint_population";
								path.fanout_population = population_rows[binding];
							} else if (typed) {
								path.fanout_source = "label_population";
								path.fanout_population = population_rows[binding];
							} else if (!label_constrained[binding]) {
								path.fanout_source = "vertex_population";
								path.fanout_population = population_rows[binding];
							}
						}
						if (auto seed = seed_fanout(binding)) {
							path.fanout_source = "indexed_seed";
							path.fanout_population = seed->population;
							path.fanout_edges = seed->edges;
						}
						if (rows == 0 || path.fanout_population == 0)
							return idx_t(0);
						if (joint_region && has_endpoint_summary && state.frontier[binding] && path.fanout_edges) {
							// Reached vertices are not a uniform sample. The size-biased
							// degree mean E[d^2]/E[d] models that uncertainty without
							// replacing it by a maximum degree or an arbitrary multiplier.
							auto squares = direction == "out" ? endpoint_summary.source_degree_squares
							                                  : endpoint_summary.target_degree_squares;
							auto mean =
							    MaxValue<double>(static_cast<double>(path.fanout_edges) / path.fanout_population,
							                     squares / path.fanout_edges);
							path.fanout_source = "endpoint_degree_biased";
							return ClampCardinality(static_cast<long double>(rows) * mean);
						}
						// The same size bias without endpoint analysis, from the cheap per-label sums. Reaching
						// a vertex over an edge says nothing of its degree in other edge types.
						bool reached_over_label = false;
						for (idx_t other = 0; other < edges.size(); other++) {
							reached_over_label |= state.completed[other] &&
							                      StringUtil::CIEquals(edges[other].edge.label, label) &&
							                      (edges[other].left.binding_index == binding ||
							                       edges[other].right.binding_index == binding);
						}
						const auto squares =
						    direction == "out" ? stats->outgoing_degree_squares : stats->incoming_degree_squares;
						if (!has_endpoint_summary && reached_over_label && stats->edge_count > 0 && squares > 0) {
							return ClampCardinality(static_cast<long double>(rows) * squares / stats->edge_count);
						}
						return ClampCardinality(static_cast<long double>(rows) * path.fanout_edges /
						                        path.fanout_population);
					};
					auto emit = [&](SearchState candidate) {
						candidate.completed[index] = true;
						candidate.frontier[entry.left.binding_index] = true;
						candidate.frontier[entry.right.binding_index] = true;
						auto &selected = candidate.plan.bindings[edge_binding];
						if (joint_region) {
							const auto left = entry.left.binding_index, right = entry.right.binding_index;
							const auto lc = state.component[left], rc = state.component[right];
							const auto output = selected.joined_rows;
							// Merge tuple domains without multiplying a component twice on
							// closing edges. NDVs can shrink but never grow through a join.
							for (idx_t binding = 0; binding < candidate.domain.size(); binding++) {
								if (state.component[binding] != lc && state.component[binding] != rc)
									continue;
								auto &domain = candidate.domain[binding];
								auto before = domain.rows;
								if (output != DConstants::INVALID_INDEX && before != DConstants::INVALID_INDEX &&
								    domain.distinct_ids != DConstants::INVALID_INDEX) {
									if (output < before)
										domain.distinct_ids =
										    before ? ClampCardinality(static_cast<long double>(domain.distinct_ids) *
										                              output / before)
										           : 0;
									domain.distinct_ids = MinValue<idx_t>(domain.distinct_ids, output);
								}
								if (has_endpoint_summary && (binding == left || binding == right)) {
									auto outgoing = (binding == left) != edge.reverse;
									domain.distinct_ids =
									    MinValue<idx_t>(domain.distinct_ids, outgoing ? endpoint_summary.source_active
									                                                  : endpoint_summary.target_active);
								}
								domain.rows = output;
								candidate.component[binding] = lc;
							}
						}
						if (selected.cardinality.distinct_ids != DConstants::INVALID_INDEX) {
							selected.cardinality.distinct_ids =
							    MinValue<idx_t>(selected.cardinality.distinct_ids, selected.cardinality.rows);
						}
						next.push_back(std::move(candidate));
						considered++;
						std::stable_sort(
						    next.begin(), next.end(), [](const SearchState &left, const SearchState &right) {
							    auto a = left.plan.cost.Total(), b = right.plan.cost.Total();
							    return a < b ||
							           (a == b && left.plan.cost.peak_memory_bytes < right.plan.cost.peak_memory_bytes);
						    });
						auto width = considered >= SEARCH_BUDGET ? idx_t(1) : BEAM_WIDTH;
						if (next.size() > width) {
							bounded = true;
							next.resize(width);
						}
					};
					// A fixed edge can always remain a native relational scan. Quantified
					// factors require path enumeration and have no single-edge scan substitute.
					if (!edge.quantified) {
						auto candidate = state;
						auto &path = candidate.plan.bindings[edge_binding];
						auto scan_rows = path.cardinality.rows;
						auto stats = TryEdgeLabelStats(statistics, edge.label);
						auto filtered_rows = scan_rows;
						if (has_endpoint_summary && !stats)
							filtered_rows = endpoint_summary.edges;
						if (stats && scan_rows != DConstants::INVALID_INDEX) {
							// Separate static endpoint-label coverage from filtering within
							// that population. Label marginals can be strongly correlated;
							// their overlap is not the product of their selectivities.
							auto ratio = [&](idx_t binding_id, const string &direction,
							                 idx_t domain) -> pair<double, double> {
								const auto &binding = candidate.plan.bindings[binding_id];
								const auto &cardinality = joint_region ? state.domain[binding_id] : binding.cardinality;
								GqlCsrLabelFanoutStats typed;
								double coverage = 1;
								if (label_distribution(binding_id, edge.label, typed)) {
									auto edge_rows = direction == "out" ? typed.outgoing_edges : typed.incoming_edges;
									coverage =
									    stats->edge_count ? static_cast<double>(edge_rows) / stats->edge_count : 0;
								}
								GqlBindingAccessPath distribution;
								estimate_expansion(state, binding_id, edge.label, direction, cardinality.rows,
								                   distribution);
								if (distribution.fanout_source == "label_population" ||
								    distribution.fanout_source == "endpoint_population" ||
								    distribution.fanout_source == "indexed_seed" ||
								    distribution.fanout_source == "vertex_population") {
									auto population = distribution.fanout_population;
									return {coverage,
									        population ? static_cast<double>(cardinality.rows) / population : 0};
								}
								domain = endpoint_domain(binding_id, edge.label, direction, domain);
								if (domain == 0)
									return {coverage, 0};
								auto ndv = cardinality.distinct_ids;
								if (ndv == DConstants::INVALID_INDEX || cardinality.rows == DConstants::INVALID_INDEX)
									return {coverage, 1};
								auto participation =
								    MinValue<double>(1, static_cast<double>(ndv) / MaxValue<idx_t>(1, domain));
								auto multiplicity =
								    ndv ? MaxValue<double>(1, static_cast<double>(cardinality.rows) / ndv) : 1;
								return {coverage, participation * multiplicity};
							};
							auto left_ratio =
							    ratio(entry.left.binding_index, edge.reverse ? "in" : "out",
							          edge.reverse ? stats->incoming_vertex_count : stats->outgoing_vertex_count);
							auto right_ratio =
							    ratio(entry.right.binding_index, edge.reverse ? "out" : "in",
							          edge.reverse ? stats->outgoing_vertex_count : stats->incoming_vertex_count);
							auto fraction = MinValue<double>(left_ratio.first, right_ratio.first) * left_ratio.second *
							                right_ratio.second;
							filtered_rows = ClampCardinality(static_cast<long double>(scan_rows) * fraction);
							if (has_endpoint_summary && stats->edge_count) {
								auto edge_fraction = static_cast<long double>(scan_rows) / stats->edge_count;
								filtered_rows = ClampCardinality(endpoint_summary.edges * edge_fraction *
								                                 left_ratio.second * right_ratio.second);
								for (idx_t side = 0; side < 2; side++) {
									auto binding = side == 0 ? entry.left.binding_index : entry.right.binding_index;
									auto seed = seed_fanout(binding);
									if (!seed)
										continue;
									auto fraction = side == 0 ? right_ratio.second : left_ratio.second;
									filtered_rows = ClampCardinality(
									    seed->matching * edge_fraction * fraction *
									    static_cast<long double>(state.domain[binding].rows) / seed->population);
									path.fanout_source = "indexed_seed";
									path.fanout_population = seed->population;
									path.fanout_edges = seed->edges;
									break;
								}
							}
						}
						if (joint_region &&
						    state.component[entry.left.binding_index] == state.component[entry.right.binding_index] &&
						    filtered_rows != DConstants::INVALID_INDEX) {
							auto tuples = state.domain[entry.left.binding_index].rows;
							filtered_rows = tuples == 0 ? 0
							                            : ClampCardinality(static_cast<long double>(filtered_rows) /
							                                               MaxValue<idx_t>(1, tuples));
						}
						path.joined_rows = filtered_rows;
						schedule(candidate, edge_binding);
						attach_vertex(candidate, entry.left.binding_index, entry, scan_rows);
						attach_vertex(candidate, entry.right.binding_index, entry, scan_rows);
						path.cost = cost_model.Scan(edge_scan_rows(edge.label), scan_rows, path.cardinality.row_width);
						path.cost.Add(cost_model.Join(
						    joint_region ? state.domain[entry.left.binding_index].rows
						                 : candidate.plan.bindings[entry.left.binding_index].cardinality.rows,
						    scan_rows, joint_region ? filtered_rows : scan_rows, path.cardinality.row_width));
						path.cost.ApplyMemoryBudget(memory_budget);
						candidate.plan.cost.Add(path.cost);
						path.cardinality.rows = filtered_rows;
						for (auto binding : {entry.left.binding_index, entry.right.binding_index}) {
							if (state.reachable[binding])
								continue;
							auto &neighbor = candidate.plan.bindings[binding];
							auto domain = stats ? (binding == entry.left.binding_index
							                           ? (edge.reverse ? stats->incoming_vertex_count
							                                           : stats->outgoing_vertex_count)
							                           : (edge.reverse ? stats->outgoing_vertex_count
							                                           : stats->incoming_vertex_count))
							                    : DConstants::INVALID_INDEX;
							auto role = binding == entry.left.binding_index ? (edge.reverse ? "in" : "out")
							                                                : (edge.reverse ? "out" : "in");
							domain = endpoint_domain(binding, edge.label, role, domain);
							neighbor.cardinality.distinct_ids = MinValue<idx_t>(neighbor.cardinality.distinct_ids,
							                                                    MinValue<idx_t>(filtered_rows, domain));
							neighbor.cardinality.rows = filtered_rows;
							candidate.frontier[binding] = true;
						}
						schedule(candidate, edge_binding);
						emit(std::move(candidate));
					}
					// Without a prepared CSR, a path search over keyed IDs loads the edges it walks.
					bool csr = (can_use_edge_expansion && (edge.quantified || edge_expandable[edge_binding])) ||
					           (edge.quantified && graph.keyed_ids);
					if (entry.expand_allowed && (csr || (edge.quantified && !edge.unbounded))) {
						for (const bool from_left : {true, false}) {
							auto candidate = state;
							auto seed_binding = from_left ? entry.left.binding_index : entry.right.binding_index;
							auto neighbor_binding = from_left ? entry.right.binding_index : entry.left.binding_index;
							seed(candidate, seed_binding);
							auto seed_rows = joint_region ? state.domain[seed_binding].distinct_ids
							                              : candidate.plan.bindings[seed_binding].cardinality.rows;
							auto &path = candidate.plan.bindings[edge_binding];
							path.type = edge.quantified ? (csr ? GqlBindingAccessPathType::CSR_PATH_EXPANSION
							                                   : GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION)
							                            : (edge_requires_table[edge_binding]
							                                   ? GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION
							                                   : GqlBindingAccessPathType::CSR_EXPANSION);
							path.expansion_vertex_binding = seed_binding;
							path.expansion_direction =
							    from_left ? (edge.reverse ? "in" : "out") : (edge.reverse ? "out" : "in");
							path.edge_label = edge.label;
							path.minimum_repetitions = edge.minimum_repetitions;
							path.maximum_repetitions = edge.maximum_repetitions;
							path.unbounded = edge.unbounded;
							path.distinct_endpoints = edge.quantified && csr && distinct_endpoints(edge_binding);
							path.cardinality.rows = edge.quantified
							                            ? EstimateBoundedPathRows(statistics, path, seed_rows)
							                            : estimate_expansion(state, seed_binding, edge.label,
							                                                 path.expansion_direction, seed_rows, path);
							path.cardinality.distinct_ids = edge.quantified
							                                    ? DConstants::INVALID_INDEX
							                                    : MinValue<idx_t>(path.cardinality.rows, edge_count);
							path.cardinality.from_statistics = path.cardinality.rows != DConstants::INVALID_INDEX;
							if (csr) {
								auto adjacency = seed_adjacency(seed_binding, edge.label, path.expansion_direction);
								auto seeds =
								    seed_rows == DConstants::INVALID_INDEX ? 0.0 : static_cast<double>(seed_rows);
								auto walked = seeds * adjacency.first;
								auto checked = label_constrained[neighbor_binding] ? seeds * adjacency.second : 0.0;
								if (edge.quantified && adjacency.second > 0 &&
								    path.cardinality.rows != DConstants::INVALID_INDEX) {
									// Every repetition walks its frontier's edges again.
									auto rows = static_cast<double>(path.cardinality.rows);
									walked = MaxValue<double>(walked, rows * adjacency.first / adjacency.second);
									checked =
									    label_constrained[neighbor_binding] ? MaxValue<double>(checked, rows) : 0.0;
								}
								path.cost = cost_model.Expand(seed_rows, walked, checked, path.cardinality.rows);
							} else {
								path.cost = cost_model.Scan(edge_scan_rows(edge.label), path.cardinality.rows,
								                            path.cardinality.row_width);
							}

							if (path.type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION) {
								auto fetch = cost_model.Fetch(path.cardinality.rows, edge_statistics.Width({}));
								auto scan = cost_model.Scan(edge_scan_rows(edge.label), path.cardinality.rows,
								                            path.cardinality.row_width);
								path.fetch_edge_properties = can_fetch_edges && fetch.Total() < scan.Total();
								path.cost.Add(path.fetch_edge_properties ? fetch : scan);
							}
							schedule(candidate, edge_binding);
							if (path.cardinality.rows != DConstants::INVALID_INDEX) {
								path.cardinality.rows =
								    ClampCardinality(static_cast<long double>(path.cardinality.rows) *
								                     predicate_selectivity[edge_binding]);
							}
							attach_vertex(candidate, neighbor_binding, entry, path.cardinality.rows);
							auto &neighbor = candidate.plan.bindings[neighbor_binding];
							const auto &neighbor_domain =
							    joint_region ? state.domain[neighbor_binding] : neighbor.cardinality;
							auto previous_distinct = neighbor_domain.distinct_ids;
							// Estimate the joined frontier, including repeated IDs on an already
							// bound side. A unique source can be multiplied by parallel edges.
							auto multiplicity =
							    previous_distinct != DConstants::INVALID_INDEX && previous_distinct > 0 &&
							            neighbor_domain.rows != DConstants::INVALID_INDEX
							        ? MaxValue<double>(1, static_cast<double>(neighbor_domain.rows) / previous_distinct)
							        : 1.0;
							auto endpoint_stats = TryEdgeLabelStats(statistics, edge.label);
							double fraction = 1;
							idx_t domain = DConstants::INVALID_INDEX;
							if (endpoint_stats && previous_distinct != DConstants::INVALID_INDEX) {
								domain = path.expansion_direction == "out" ? endpoint_stats->incoming_vertex_count
								                                           : endpoint_stats->outgoing_vertex_count;
								GqlCsrLabelFanoutStats neighbor_distribution;
								if (!edge.quantified &&
								    label_distribution(neighbor_binding, edge.label, neighbor_distribution)) {
									domain = path.expansion_direction == "out"
									             ? neighbor_distribution.incoming_vertices
									             : neighbor_distribution.outgoing_vertices;
									auto typed_edges = path.expansion_direction == "out"
									                       ? neighbor_distribution.incoming_edges
									                       : neighbor_distribution.outgoing_edges;
									// Cap the possible endpoint-label overlap before applying
									// within-label selectivity. A Country's incoming edges are
									// not all Organisations merely because every Organisation
									// has an edge of this type.
									if (path.fanout_edges != DConstants::INVALID_INDEX && path.fanout_edges > 0)
										fraction =
										    MinValue<double>(1, static_cast<double>(typed_edges) / path.fanout_edges);
								}
								if (has_endpoint_summary && !edge.quantified) {
									domain = !state.frontier[neighbor_binding] && !property_filtered[neighbor_binding]
									             ? population_rows[neighbor_binding]
									             : (path.expansion_direction == "out" ? endpoint_summary.target_active
									                                                  : endpoint_summary.source_active);
									if (path.fanout_edges != DConstants::INVALID_INDEX && path.fanout_edges > 0)
										fraction = static_cast<double>(endpoint_summary.edges) / path.fanout_edges;
									if (auto seed = seed_fanout(seed_binding))
										fraction = seed->edges ? static_cast<double>(seed->matching) / seed->edges : 0;
								}
								fraction *= domain == 0
								                ? 0
								                : MinValue<double>(1, static_cast<double>(previous_distinct) / domain);
							}
							neighbor.cardinality.rows =
							    path.cardinality.rows == DConstants::INVALID_INDEX
							        ? DConstants::INVALID_INDEX
							        : ClampCardinality(static_cast<long double>(path.cardinality.rows) * multiplicity *
							                           fraction);

							neighbor.cardinality.distinct_ids =
							    MinValue<idx_t>(previous_distinct, MinValue<idx_t>(domain, path.cardinality.rows));
							if (!state.reachable[neighbor_binding])
								candidate.frontier[neighbor_binding] = true;

							path.joined_rows = neighbor.cardinality.rows;
							if (joint_region && path.joined_rows != DConstants::INVALID_INDEX) {
								const auto &seed_domain = state.domain[seed_binding];
								auto seed_multiplicity = seed_rows && seed_rows != DConstants::INVALID_INDEX &&
								                                 seed_domain.rows != DConstants::INVALID_INDEX
								                             ? static_cast<long double>(seed_domain.rows) / seed_rows
								                             : 1;
								auto tuples = static_cast<long double>(path.joined_rows) * seed_multiplicity;
								if (state.component[seed_binding] == state.component[neighbor_binding]) {
									// Both endpoint bindings already describe the same tuple.
									// Do not join a second independent copy of that component.
									auto common = seed_domain.rows;
									tuples = common == 0 ? 0 : tuples / MaxValue<idx_t>(1, common);
								}
								path.joined_rows = ClampCardinality(tuples);
							}
							path.cost.Add(cost_model.Join(joint_region ? state.domain[seed_binding].rows : seed_rows,
							                              path.cardinality.rows,
							                              joint_region ? path.joined_rows : path.cardinality.rows, 32));
							path.cost.ApplyMemoryBudget(memory_budget);
							candidate.plan.cost.Add(path.cost);
							emit(std::move(candidate));
						}
					}
					if (greedy || considered >= SEARCH_BUDGET) {
						bounded = true;
						break;
					}
				}
			}
			if (next.empty())
				break;
			std::stable_sort(next.begin(), next.end(), [](const SearchState &left, const SearchState &right) {
				auto a = left.plan.cost.Total(), b = right.plan.cost.Total();
				return a < b || (a == b && left.plan.cost.peak_memory_bytes < right.plan.cost.peak_memory_bytes);
			});
			auto width = considered >= SEARCH_BUDGET ? idx_t(1) : BEAM_WIDTH;
			if (next.size() > width) {
				bounded = true;
				next.resize(width);
			}
			beam = std::move(next);
		}
		auto best = std::move(beam.front());
		// Isolated vertices and unsupported pattern shapes keep native execution.
		for (idx_t binding = 0; binding < best.plan.introduced.size(); binding++) {
			if (!best.plan.introduced[binding])
				continue;
			if (!best.scheduled[binding]) {
				auto &path = best.plan.bindings[binding];
				path.cost = input.binding_types[binding] == GqlPatternElementType::VERTEX
				                ? vertex_access_cost(path, binding)
				                : AccessCost(cost_model, path, edge_scan_rows(path.edge_label));
				path.cost.ApplyMemoryBudget(memory_budget);
				best.plan.cost.Add(path.cost);
				schedule(best, binding);
			}
			auto &path = best.plan.bindings[binding];

			propagated_cardinality[binding] = path.cardinality;
		}
		// Only graph-specific sources need an order: their seeds come first. A stage of native scans
		// is a plain join that DuckDB's optimizer orders, so give it the pattern's order unchanged.
		bool native_join = true;
		for (const auto binding : best.plan.source_order) {
			native_join &= best.plan.bindings[binding].type == GqlBindingAccessPathType::TABLE_SCAN;
		}
		if (native_join) {
			std::sort(best.plan.source_order.begin(), best.plan.source_order.end());
		}
		best.plan.costed = true;
		best.plan.alternatives_considered = considered;
		best.plan.search_bounded = bounded;
		stage_plan = std::move(best.plan);

		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (element.quantified &&
				    stage_plan.bindings[element.binding_index].type != GqlBindingAccessPathType::CSR_PATH_EXPANSION &&
				    stage_plan.bindings[element.binding_index].type !=
				        GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION) {
					if (pattern.elements.size() > 3) {
						throw NotImplementedException("A GQL quantified edge in a longer pattern must differ in type "
						                              "from the pattern's other edges");
					}
					throw InvalidInputException("Unbounded composed GQL paths require a current CSR snapshot; "
					                            "run CALL gql_build_csr('%s') first",
					                            graph_name);
				}
			}
		}
		return stage_plan.introduced;
	};

	auto optimize_right_stage = [&](auto &self, idx_t node_index, const vector<bool> &available) -> vector<bool> {
		if (node_index >= input.nodes.size()) {
			throw InternalException("Invalid GQL access-path right stage");
		}
		const auto &node = input.nodes[node_index];
		if (node.type == GqlLogicalOperatorType::MATCH) {
			return optimize_stage(node.payload, available);
		}
		if (node.type != GqlLogicalOperatorType::FILTER) {
			throw InternalException("GQL access-path APPLY right side is not one MATCH stage");
		}
		return self(self, node.child, available);
	};
	auto optimize_pipeline = [&](auto &self, idx_t node_index) -> vector<bool> {
		if (node_index >= input.nodes.size()) {
			throw InternalException("Invalid GQL access-path logical node");
		}
		const auto &node = input.nodes[node_index];
		switch (node.type) {
		case GqlLogicalOperatorType::UNIT:
			return vector<bool>(input.binding_types.size(), false);
		case GqlLogicalOperatorType::MATCH:
			return optimize_stage(node.payload, vector<bool>(input.binding_types.size(), false));
		case GqlLogicalOperatorType::FILTER:
			return self(self, node.child);
		case GqlLogicalOperatorType::INNER_APPLY:
		case GqlLogicalOperatorType::LEFT_APPLY: {
			auto available = self(self, node.child);
			auto introduced = optimize_right_stage(optimize_right_stage, node.right, available);
			for (idx_t index = 0; index < available.size(); index++) {
				available[index] = available[index] || introduced[index];
			}
			return available;
		}
		case GqlLogicalOperatorType::PROJECT:
		case GqlLogicalOperatorType::CALL:
			throw InternalException("Nested GQL operator in access-path pipeline");
		}
		throw InternalException("Unknown GQL access-path logical operator");
	};
	(void)optimize_pipeline(optimize_pipeline, input.root);
	for (const auto planned : stage_planned) {
		if (!planned) {
			throw InternalException("Unreachable GQL access-path stage");
		}
	}
	return result;
}

// A predicate-free, identity-only pipeline with branches from cycle vertices
// to one shared seed can be evaluated from its closing cycle outward. Restrict
// this heuristic to fixed managed scans; other pipelines retain native planning.
static bool UseCyclePipeline(const GqlAccessPathInput &match, const GqlTableGraphBinding &graph) {
	if (!match.predicates.empty() || match.match_stages.size() < 3 ||
	    !StringUtil::CIEquals(graph.vertex.ownership, "MANAGED") ||
	    !StringUtil::CIEquals(graph.edge.ownership, "MANAGED") || graph.vertex.key_column != "__gql_id" ||
	    graph.edge.key_column != "__gql_edge_id" || graph.edge.label_is_list || !graph.edge.static_labels.empty() ||
	    graph.edge.label_column.empty()) {
		return false;
	}
	const auto &first = match.match_stages.front().patterns;
	const auto &last = match.match_stages.back().patterns;
	if (first.size() != 1 || first[0].elements.size() != 1 || last.size() != 1 || last[0].elements.size() < 7 ||
	    last[0].elements.front().binding_index != last[0].elements.back().binding_index) {
		return false;
	}
	auto seed = first[0].elements[0].binding_index;
	unordered_set<idx_t> cycle_vertices;
	for (const auto &element : last[0].elements) {
		if (element.type == GqlPatternElementType::VERTEX) {
			cycle_vertices.insert(element.binding_index);
		}
	}
	if (cycle_vertices.count(seed)) {
		return false;
	}
	unordered_set<idx_t> edges;
	for (idx_t part = 1; part < match.match_stages.size(); part++) {
		const auto &patterns = match.match_stages[part].patterns;
		if (patterns.size() != 1 || patterns[0].elements.size() < 5) {
			return false;
		}
		const auto &elements = patterns[0].elements;
		unordered_set<idx_t> bindings;
		for (idx_t index = 0; index < elements.size(); index++) {
			const auto &element = elements[index];
			bool closing = part + 1 == match.match_stages.size() && index + 1 == elements.size();
			if (element.quantified || (!closing && !bindings.insert(element.binding_index).second)) {
				return false;
			}
			if (element.type == GqlPatternElementType::EDGE &&
			    (element.label.empty() || element.label.find(';') != string::npos ||
			     !edges.insert(element.binding_index).second)) {
				return false;
			}
		}
		if (part + 1 < match.match_stages.size() &&
		    (!cycle_vertices.count(elements.front().binding_index) || elements.back().binding_index != seed)) {
			return false;
		}
	}
	for (const auto &node : match.nodes) {
		if (node.type == GqlLogicalOperatorType::LEFT_APPLY || node.type == GqlLogicalOperatorType::CALL) {
			return false;
		}
	}
	for (const auto &program : match.projections) {
		for (idx_t node = 0; node < program.node_types.size(); node++) {
			if (static_cast<GqlExpressionType>(program.node_types[node]) == GqlExpressionType::VARIABLE_REFERENCE &&
			    (node == 0 ||
			     static_cast<GqlExpressionType>(program.node_types[node - 1]) != GqlExpressionType::ELEMENT_ID)) {
				return false;
			}
		}
	}
	return true;
}

// Sibling OPTIONAL MATCH branches join into a per-row product: n matches of one and
// m of the other give n*m rows, although each aggregate may only observe one branch.
// Returns the LEFT_APPLY chain, outermost first, when X |><| A |><| B can instead run
// as (X |><| A) UNION ALL (X |><| B) with the other branch's columns NULL. They are
// equivalent when:
// - no branch references another's bindings, and nothing filters above the branches;
// - grouping keys read only X, whose rows survive both forms via the LEFT join;
// - no projection reads a whole element, whose columns the union would not carry;
// - each aggregate reads one property, skips NULL, and ignores duplicates, so it sees
//   the same set of values whether they repeat m times or are padded with NULL rows.
static vector<idx_t> FindIndependentOptionalBranches(const GqlAccessPathInput &match, const GqlAccessPathPlan &plan) {
	vector<idx_t> chain;
	for (auto node = match.root; match.nodes[node].type == GqlLogicalOperatorType::LEFT_APPLY;
	     node = match.nodes[node].child) {
		chain.push_back(node);
	}
	if (chain.size() < 2) {
		return {};
	}
	vector<idx_t> binding_branch(match.binding_types.size(), DConstants::INVALID_INDEX);
	vector<idx_t> branch_stage(chain.size());
	vector<vector<idx_t>> branch_predicates(chain.size());
	for (idx_t branch = 0; branch < chain.size(); branch++) {
		auto right = match.nodes[chain[branch]].right;
		while (match.nodes[right].type == GqlLogicalOperatorType::FILTER) {
			branch_predicates[branch].push_back(match.nodes[right].payload);
			right = match.nodes[right].child;
		}
		if (match.nodes[right].type != GqlLogicalOperatorType::MATCH) {
			return {};
		}
		branch_stage[branch] = match.nodes[right].payload;
		const auto &introduced = plan.stages[branch_stage[branch]].introduced;
		bool any_binding = false;
		for (idx_t binding = 0; binding < introduced.size(); binding++) {
			if (introduced[binding]) {
				binding_branch[binding] = branch;
				any_binding = true;
			}
		}
		if (!any_binding) {
			return {};
		}
	}
	auto foreign_binding = [&](idx_t binding, idx_t branch) {
		return binding < binding_branch.size() && binding_branch[binding] != DConstants::INVALID_INDEX &&
		       binding_branch[binding] != branch;
	};
	for (idx_t branch = 0; branch < chain.size(); branch++) {
		for (const auto &pattern : match.match_stages[branch_stage[branch]].patterns) {
			for (const auto &element : pattern.elements) {
				if (foreign_binding(element.binding_index, branch)) {
					return {};
				}
			}
		}
		for (const auto predicate : branch_predicates[branch]) {
			for (const auto binding : match.predicates[predicate].binding_indices) {
				if (foreign_binding(binding, branch)) {
					return {};
				}
			}
		}
	}
	bool has_aggregate = false;
	for (const auto &program : match.projections) {
		for (idx_t node = 0; node < program.node_types.size(); node++) {
			// These read their path's columns, which the union carries, not whole elements.
			if (static_cast<GqlExpressionType>(program.node_types[node]) == GqlExpressionType::FUNCTION &&
			    (program.values[node] == "__gql_path_values" || program.values[node] == "path_length")) {
				node = GqlExpressionEnd(program, node) - 1;
				continue;
			}
			const auto type = static_cast<GqlTypeId>(program.result_types[node]);
			if (type != GqlTypeId::NODE && type != GqlTypeId::EDGE && type != GqlTypeId::PATH) {
				continue;
			}
			const auto previous =
			    node == 0 ? GqlExpressionType::LITERAL : static_cast<GqlExpressionType>(program.node_types[node - 1]);
			if (previous != GqlExpressionType::PROPERTY_REFERENCE && previous != GqlExpressionType::ELEMENT_ID &&
			    previous != GqlExpressionType::LABELED) {
				return {};
			}
		}
		for (idx_t node = 0; node < program.node_types.size();) {
			if (!program.aggregate[node]) {
				const auto binding = program.binding_indices[node];
				if (binding < binding_branch.size() && binding_branch[binding] != DConstants::INVALID_INDEX) {
					return {};
				}
				node++;
				continue;
			}
			const auto &name = program.values[node];
			const bool ignores_duplicates = name == "min" || name == "max" ||
			                                ((name == "count" || name == "collect_list") && program.distinct[node]);
			const auto argument = node + 1;
			if (!ignores_duplicates || program.child_counts[node] != 1 || argument >= program.node_types.size() ||
			    static_cast<GqlExpressionType>(program.node_types[argument]) != GqlExpressionType::PROPERTY_REFERENCE) {
				return {};
			}
			has_aggregate = true;
			node = GqlExpressionEnd(program, node);
		}
	}
	return has_aggregate ? chain : vector<idx_t>();
}

//! Each binding's one label and the stage naming it. Empty when it has none, several, or labels
//! in more than one stage.
static vector<string> SingleBindingLabels(const GqlAccessPathInput &match, vector<idx_t> &label_stage) {
	vector<string> labels(match.binding_types.size());
	vector<bool> several(match.binding_types.size(), false);
	label_stage.assign(match.binding_types.size(), DConstants::INVALID_INDEX);
	for (idx_t stage = 0; stage < match.match_stages.size(); stage++) {
		for (const auto &pattern : match.match_stages[stage].patterns) {
			for (const auto &element : pattern.elements) {
				auto binding = element.binding_index;
				if (element.label.empty()) {
					continue;
				}
				several[binding] =
				    several[binding] || element.label.find(';') != string::npos ||
				    (!labels[binding].empty() && !StringUtil::CIEquals(element.label, labels[binding])) ||
				    (label_stage[binding] != DConstants::INVALID_INDEX && label_stage[binding] != stage);
				labels[binding] = element.label;
				label_stage[binding] = stage;
			}
		}
	}
	for (idx_t binding = 0; binding < labels.size(); binding++) {
		if (several[binding]) {
			labels[binding].clear();
		}
	}
	return labels;
}

//! A vertex used only by its ID, with one label, reads that label's CSR posting list instead of
//! scanning and label-testing the whole vertex table. The list is smaller, and its exact size
//! reaches DuckDB's join ordering, where a label test on the table is only a fixed guess.
static void ReadIdOnlyVerticesFromPostings(ClientContext &context, const string &graph_name,
                                           const GqlTableGraphBinding &graph, const GqlAccessPathInput &match,
                                           GqlAccessPathPlan &access_plan) {
	const auto &vertex_row_read = match.vertex_row_read;
	if (!StringUtil::CIEquals(graph.vertex.ownership, "MANAGED") || graph.vertex.key_column != "__gql_id") {
		return;
	}
	auto snapshot = GqlTryGetCsrSnapshot(context, graph_name);
	if (!snapshot || !GqlCsrHasVertexLabels(*snapshot)) {
		return;
	}
	vector<idx_t> label_stage;
	auto labels = SingleBindingLabels(match, label_stage);
	for (idx_t stage_index = 0; stage_index < access_plan.stages.size(); stage_index++) {
		auto &stage = access_plan.stages[stage_index];
		// The ends of an edge bound by an earlier stage or expanded through the CSR are reached from
		// that edge, which is cheaper than any independent source.
		vector<bool> expansion_end(stage.bindings.size(), false);
		for (const auto &pattern : match.match_stages[stage_index].patterns) {
			for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
				auto edge = pattern.elements[index].binding_index;
				auto type = stage.bindings[edge].type;
				if (!stage.introduced[edge] || type == GqlBindingAccessPathType::CSR_EXPANSION ||
				    type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION ||
				    type == GqlBindingAccessPathType::CSR_PATH_EXPANSION) {
					expansion_end[pattern.elements[index - 1].binding_index] = true;
					expansion_end[pattern.elements[index + 1].binding_index] = true;
				}
			}
		}
		for (idx_t binding = 0; binding < stage.bindings.size(); binding++) {
			auto &path = stage.bindings[binding];
			// A label named in another stage is tested against the vertex table there.
			if (match.binding_types[binding] != GqlPatternElementType::VERTEX || !stage.introduced[binding] ||
			    expansion_end[binding] || label_stage[binding] != stage_index || vertex_row_read[binding] ||
			    path.type != GqlBindingAccessPathType::TABLE_SCAN || !path.label_postings.empty() ||
			    labels[binding].empty() || !GqlLabelPostingBeatsScan(*snapshot, labels[binding])) {
				continue;
			}
			path.type = GqlBindingAccessPathType::LABEL_POSTING_FETCH;
			path.label_postings = {labels[binding]};
			path.fetch_columns.clear();
		}
	}
}

// Relational hops cannot report a distance, so a path search always runs over a current CSR.
// Each relational hop of a long path is a join per repetition, which costs more than a build.
static void BuildCsrForPathSearches(ClientContext &context, const string &graph_name, const GqlTableGraphBinding &graph,
                                    const GqlAccessPathInput &input) {
	static constexpr idx_t MAX_RELATIONAL_PATH_HOPS = 4;
	// These path searches load the edges they walk.
	if (graph.keyed_ids) {
		return;
	}
	const bool can_build_for_paths = context.transaction.IsAutoCommit() &&
	                                 StringUtil::CIEquals(graph.vertex.ownership, "MANAGED") &&
	                                 StringUtil::CIEquals(graph.edge.ownership, "MANAGED");
	for (const auto &stage : input.match_stages) {
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				const bool long_path = element.quantified && can_build_for_paths &&
				                       (element.unbounded || element.maximum_repetitions > MAX_RELATIONAL_PATH_HOPS);
				if ((element.shortest || long_path) && !GqlTryGetCsrSnapshot(context, graph_name)) {
					GqlGetOrBuildCsrSnapshot(context, graph_name, GQL_CSR_FULL, nullptr, string());
				}
			}
		}
	}
}

// Whether a conjunct of this predicate, rooted at node, compares fewer than two bindings: it then
// narrows one vertex or edge instead of joining two.
static bool NarrowsOneBinding(const GqlExpressionProgram &program, idx_t node) {
	if (static_cast<GqlExpressionType>(program.node_types[node]) == GqlExpressionType::BINARY &&
	    static_cast<GqlBinaryOperator>(program.operators[node]) == GqlBinaryOperator::AND) {
		return NarrowsOneBinding(program, node + 1) || NarrowsOneBinding(program, GqlExpressionEnd(program, node + 1));
	}
	idx_t first = DConstants::INVALID_INDEX;
	for (auto index = node; index < GqlExpressionEnd(program, node); index++) {
		const auto binding = program.binding_indices[index];
		if (binding == NumericLimits<uint64_t>::Maximum()) {
			continue;
		}
		if (first != DConstants::INVALID_INDEX && binding != first) {
			return false;
		}
		first = binding;
	}
	return true;
}

// The layout of a pattern that is cheapest read by scanning each relationship once, or null.
//
// That is a pattern nothing anchors to a few vertices: every edge is one hop of one type and no
// predicate narrows a single vertex or edge. It matches across whole label populations, so any
// plan reads the edges between them. A correlated CSR expansion reads only those, where a scan
// also reads the rest of their row groups; but the expansion fixes the order its stage joins in
// before DuckDB can weigh it, and one misjudged order costs more than any scan. So while the
// scans read at most a fixed multiple of the edges that can match, every binding is scanned at
// the layout's exact sizes, and DuckDB orders the joins of all stages together.
static shared_ptr<const GqlGraphLayout> UnanchoredScanLayout(ClientContext &context, const string &graph_name,
                                                             const GqlTableGraphBinding &graph,
                                                             const GqlAccessPathInput &match) {
	//! Rows a scan may read per edge that can match before per-vertex expansion is considered.
	static constexpr double MAX_SCAN_ROWS_PER_MATCH = 16;
	//! Seeds whose number is unknown come from lists and aggregates, which rarely hold many rows.
	static constexpr double UNKNOWN_SEED_ROWS = 1000;
	for (const auto &program : match.predicates) {
		if (program.IsEmpty() || NarrowsOneBinding(program, 0)) {
			return nullptr;
		}
	}
	for (const auto &node : match.nodes) {
		if (node.type == GqlLogicalOperatorType::CALL) {
			return nullptr;
		}
	}
	vector<string> labels(match.binding_types.size());
	bool has_edge = false;
	for (const auto &stage : match.match_stages) {
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (element.type == GqlPatternElementType::VERTEX) {
					if (!element.label.empty()) {
						auto &all = labels[element.binding_index];
						all += (all.empty() ? "" : ";") + element.label;
					}
					continue;
				}
				if (element.quantified || element.shortest || element.all_shortest || element.label.empty() ||
				    element.label.find(';') != string::npos) {
					return nullptr;
				}
				has_edge = true;
			}
		}
	}
	if (!has_edge) {
		return nullptr;
	}
	auto layout = GqlTryGetGraphLayout(context, graph);
	auto snapshot = GqlTryGetCsrSnapshot(context, graph_name);
	// Without a CSR every plan scans, and only the sizes are in question.
	if (!layout || !snapshot) {
		return layout;
	}
	// How many vertices each binding could be, given its labels and the relationships it must have.
	vector<double> populations(labels.size());
	for (idx_t binding = 0; binding < labels.size(); binding++) {
		populations[binding] = labels[binding].empty() ? static_cast<double>(layout->vertex_count)
		                                               : layout->LabelPopulation(labels[binding]);
	}
	double scan_rows = 0, matching_edges = 0;
	for (const auto &stage : match.match_stages) {
		for (const auto &pattern : stage.patterns) {
			for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
				const auto &edge = pattern.elements[index];
				const auto &left = labels[pattern.elements[index - 1].binding_index];
				const auto &right = labels[pattern.elements[index + 1].binding_index];
				const auto estimate =
				    layout->EdgeEstimate(edge.label, edge.reverse ? right : left, edge.reverse ? left : right);
				scan_rows += estimate.scan_rows;
				matching_edges += estimate.edges;
				auto label = snapshot->label_ids.find(StringUtil::Lower(edge.label));
				if (label == snapshot->label_ids.end() || label->second >= snapshot->edge_label_stats.size()) {
					continue;
				}
				const auto &stats = snapshot->edge_label_stats[label->second];
				auto &source = populations[pattern.elements[edge.reverse ? index + 1 : index - 1].binding_index];
				auto &target = populations[pattern.elements[edge.reverse ? index - 1 : index + 1].binding_index];
				source = MinValue<double>(source, static_cast<double>(stats.outgoing_vertex_count));
				target = MinValue<double>(target, static_cast<double>(stats.incoming_vertex_count));
			}
		}
	}
	// Rows of an earlier statement anchor the pattern as a predicate would: only the edges of the
	// vertices they name can match.
	for (idx_t binding = 0; binding < match.external_seed_bindings.size(); binding++) {
		if (!match.external_seed_bindings[binding] || populations[binding] <= 0) {
			continue;
		}
		const auto rows = match.external_seed_rows[binding];
		const auto seeds = rows == DConstants::INVALID_INDEX ? UNKNOWN_SEED_ROWS : static_cast<double>(rows);
		matching_edges *= MinValue<double>(1, seeds / populations[binding]);
	}
	// One row group is the least any scan reads.
	if (scan_rows > MaxValue<double>(DEFAULT_ROW_GROUP_SIZE, MAX_SCAN_ROWS_PER_MATCH * matching_edges)) {
		return nullptr;
	}
	return layout;
}

// Structural strategies apply to whichever access paths the selected planner chose.
static void FinalizeAccessPlan(ClientContext &context, const string &graph_name, const GqlTableGraphBinding &graph,
                               const GqlAccessPathInput &input, GqlAccessPathPlan &plan) {
	auto scan_every_binding = [&]() {
		for (auto &stage : plan.stages) {
			for (auto &path : stage.bindings) {
				auto cardinality = path.cardinality;
				path = GqlBindingAccessPath();
				path.cardinality = cardinality;
			}
		}
	};
	plan.scan_layout = UnanchoredScanLayout(context, graph_name, graph, input);
	if (plan.scan_layout) {
		scan_every_binding();
		plan.independent_optional_branches = FindIndependentOptionalBranches(input, plan);
		return;
	}
	// The cycle pipeline joins each stage's tables to the closing cycle first. Per-binding CSR
	// sources would instead evaluate the stages one after another, before the cycle limits them.
	plan.cycle_pipeline = UseCyclePipeline(input, graph);
	if (plan.cycle_pipeline) {
		scan_every_binding();
		return;
	}
	ReadIdOnlyVerticesFromPostings(context, graph_name, graph, input, plan);
	plan.independent_optional_branches = FindIndependentOptionalBranches(input, plan);
	auto snapshot = GqlTryGetCsrSnapshot(context, graph_name);
	for (idx_t stage_index = 0; stage_index < plan.stages.size(); stage_index++) {
		auto &stage = plan.stages[stage_index];
		for (idx_t binding = 0; binding < stage.bindings.size(); binding++) {
			auto &path = stage.bindings[binding];
			if (stage.introduced[binding] && input.binding_types[binding] == GqlPatternElementType::VERTEX &&
			    path.type == GqlBindingAccessPathType::TABLE_SCAN) {
				path.id_range = VertexLabelIdRange(context, snapshot, graph, input.match_stages[stage_index], binding,
				                                   path.id_low, path.id_high);
			}
		}
	}
}

// Whether the expansions of this plan read more of the CSR than fits in memory. Pages stay pinned while a query
// runs, so such a plan fails where hash joins, which spill, succeed.
static bool CsrReadExceedsMemory(ClientContext &context, const string &graph_name, const GqlAccessPathInput &input,
                                 const GqlAccessPathPlan &plan) {
	for (const auto &stage : input.match_stages) {
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (element.shortest || element.quantified) {
					return false;
				}
			}
		}
	}
	auto snapshot = GqlTryGetCsrSnapshot(context, graph_name);
	if (!snapshot || GqlCsrFitsMemory(context, *snapshot)) {
		return false;
	}
	// Vertices follow no order the expansion could use, so each row may be on another page.
	auto &buffer_manager = BufferManager::GetBufferManager(context);
	const auto rows_in_room = buffer_manager.GetMaxMemory() / 2 / buffer_manager.GetBlockSize();
	idx_t rows = 0;
	for (const auto &stage : plan.stages) {
		for (idx_t binding = 0; binding < stage.bindings.size(); binding++) {
			const auto &path = stage.bindings[binding];
			if (binding < stage.introduced.size() && stage.introduced[binding] &&
			    (path.type == GqlBindingAccessPathType::CSR_EXPANSION ||
			     path.type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION ||
			     path.type == GqlBindingAccessPathType::LABEL_POSTING_FETCH)) {
				if (path.cardinality.rows > rows_in_room - rows) {
					return true;
				}
				rows += path.cardinality.rows;
			}
		}
	}
	return false;
}

GqlAccessPathPlan GqlOptimizeAccessPaths(ClientContext &context, const string &graph_name,
                                         const GqlTableGraphBinding &graph, const GqlAccessPathInput &input) {
	GqlHideCsrFromPlanner(context, false);
	BuildCsrForPathSearches(context, graph_name, graph, input);
	string mode = "cost";
	context.TryGetCurrentSetting("gql_optimizer", mode);
	auto optimize = [&]() {
		return mode == "cost" ? GqlOptimizeAccessPathsCost(context, graph_name, graph, input)
		                      : GqlOptimizeAccessPathsLegacy(context, graph_name, graph, input);
	};
	auto result = optimize();
	if (CsrReadExceedsMemory(context, graph_name, input, result)) {
		GqlHideCsrFromPlanner(context, true);
		result = optimize();
	}
	result.optimizer_mode = mode;
	FinalizeAccessPlan(context, graph_name, graph, input, result);
	PublishAccessPlan(context, graph_name, result);
	return result;
}

struct GqlColumnEstimateState : ClientContextState {
	//! Expected distinct values of each projection, by the MATCH that returns it.
	unordered_map<uint64_t, vector<idx_t>> columns;

	void QueryEnd() override {
		columns.clear();
	}
};

void GqlPublishColumnEstimates(ClientContext &context, uint64_t match_id, const GqlAccessPathInput &input,
                               const GqlAccessPathPlan &plan) {
	vector<idx_t> distinct(input.binding_types.size(), DConstants::INVALID_INDEX);
	for (const auto &stage : plan.stages) {
		for (idx_t binding = 0; binding < stage.introduced.size(); binding++) {
			if (stage.introduced[binding]) {
				const auto &cardinality = stage.bindings[binding].cardinality;
				distinct[binding] = MinValue<idx_t>(cardinality.distinct_ids, cardinality.rows);
			}
		}
	}
	vector<idx_t> columns;
	for (const auto &program : input.projections) {
		idx_t binding = DConstants::INVALID_INDEX;
		bool single = true;
		for (idx_t node = 0; node < program.node_types.size(); node++) {
			const auto read = program.binding_indices[node];
			single &= !program.aggregate[node];
			if (read >= distinct.size()) {
				continue;
			}
			single &= binding == DConstants::INVALID_INDEX || binding == read;
			binding = read;
		}
		columns.push_back(single && binding != DConstants::INVALID_INDEX ? distinct[binding]
		                                                                 : DConstants::INVALID_INDEX);
	}
	context.registered_state->GetOrCreate<GqlColumnEstimateState>("gql_column_estimates")->columns[match_id] =
	    std::move(columns);
}

idx_t GqlEstimateColumnSource(ClientContext &context, const GqlColumnSource &source) {
	auto state = context.registered_state->GetOrCreate<GqlColumnEstimateState>("gql_column_estimates");
	idx_t total = source.terms.empty() ? DConstants::INVALID_INDEX : 0;
	for (const auto &term : source.terms) {
		auto entry = state->columns.find(term.match_id);
		if (entry == state->columns.end() || term.projection >= entry->second.size() ||
		    entry->second[term.projection] == DConstants::INVALID_INDEX) {
			total = DConstants::INVALID_INDEX;
			break;
		}
		total += entry->second[term.projection];
	}
	return MinValue<idx_t>(total, source.limit);
}

struct GqlOptimizerClientState : ClientContextState {
	string graph_name;
	GqlAccessPathPlan plan;
};

static void PublishAccessPlan(ClientContext &context, const string &graph_name, const GqlAccessPathPlan &plan) {
	auto state = context.registered_state->GetOrCreate<GqlOptimizerClientState>("gql_optimizer_plan");
	state->graph_name = graph_name;
	state->plan = plan;
}

static const char *AccessPathName(GqlBindingAccessPathType type) {
	switch (type) {
	case GqlBindingAccessPathType::REFERENCED_ELEMENT_FETCH:
		return "REFERENCED_ELEMENT_FETCH";
	case GqlBindingAccessPathType::TABLE_SCAN:
		return "TABLE_SCAN";
	case GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP:
		return "PROPERTY_INDEX_LOOKUP";
	case GqlBindingAccessPathType::CSR_EXPANSION:
		return "CSR_EXPANSION";
	case GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION:
		return "CSR_EDGE_PROPERTY_EXPANSION";
	case GqlBindingAccessPathType::CSR_PATH_EXPANSION:
		return "CSR_PATH_EXPANSION";
	case GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION:
		return "RELATIONAL_PATH_EXPANSION";
	case GqlBindingAccessPathType::BATCHED_ELEMENT_FETCH:
		return "BATCHED_ELEMENT_FETCH";
	case GqlBindingAccessPathType::LABEL_POSTING_FETCH:
		return "LABEL_POSTING_FETCH";
	}
	throw InternalException("Invalid GQL access path");
}

struct GqlOptimizerPlanData : TableFunctionData {
	string graph_name;
	GqlAccessPathPlan plan;
};

struct GqlOptimizerPlanScan : GlobalTableFunctionState {
	idx_t stage = 0;
	idx_t position = 0;
};

static unique_ptr<FunctionData> OptimizerPlanBind(ClientContext &context, TableFunctionBindInput &,
                                                  vector<LogicalType> &types, vector<Identifier> &names) {
	auto state = context.registered_state->GetOrCreate<GqlOptimizerClientState>("gql_optimizer_plan");
	auto result = make_uniq<GqlOptimizerPlanData>();
	result->graph_name = state->graph_name;
	result->plan = state->plan;
	names = {"graph_name",
	         "stage_id",
	         "binding_id",
	         "source_position",
	         "access_path",
	         "direction",
	         "estimated_rows",
	         "estimated_distinct_ids",
	         "row_width",
	         "operator_cost",
	         "stage_cost",
	         "peak_memory_bytes",
	         "alternatives_considered",
	         "search_bounded",
	         "scan_cost",
	         "traversal_cost",
	         "fetch_cost",
	         "join_cost",
	         "from_statistics",
	         "edge_label",
	         "fetch_edge_properties",
	         "spill_cost",
	         "optimizer_mode",
	         "fanout_source",
	         "fanout_population",
	         "fanout_edges",
	         "endpoint_edges",
	         "joined_rows"};
	types = {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT,
	         LogicalType::UBIGINT, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::UBIGINT,
	         LogicalType::UBIGINT, LogicalType::BOOLEAN, LogicalType::DOUBLE,  LogicalType::DOUBLE,
	         LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::BOOLEAN, LogicalType::VARCHAR,
	         LogicalType::BOOLEAN, LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> OptimizerPlanInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<GqlOptimizerPlanScan>();
}

static Value EstimateValue(idx_t estimate) {
	return estimate == DConstants::INVALID_INDEX ? Value(LogicalType::UBIGINT) : Value::UBIGINT(estimate);
}

static void OptimizerPlanScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<GqlOptimizerPlanData>();
	auto &scan = input.global_state->Cast<GqlOptimizerPlanScan>();
	idx_t count = 0;
	while (scan.stage < data.plan.stages.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &stage = data.plan.stages[scan.stage];
		if (scan.position >= stage.source_order.size()) {
			scan.stage++;
			scan.position = 0;
			continue;
		}
		auto binding = stage.source_order[scan.position];
		const auto &path = stage.bindings[binding];
		output.data[0].SetValue(count, Value(data.graph_name));
		output.data[1].SetValue(count, Value::UBIGINT(scan.stage));
		output.data[2].SetValue(count, Value::UBIGINT(binding));
		output.data[3].SetValue(count, Value::UBIGINT(scan.position));
		output.data[4].SetValue(count, Value(AccessPathName(path.type)));
		output.data[5].SetValue(count, Value(path.expansion_direction));
		output.data[6].SetValue(count, EstimateValue(path.cardinality.rows));
		output.data[7].SetValue(count, EstimateValue(path.cardinality.distinct_ids));
		output.data[8].SetValue(count, Value::UBIGINT(path.cardinality.row_width));
		output.data[9].SetValue(count, Value(path.cost.Total()));
		output.data[10].SetValue(count, Value(stage.cost.Total()));
		output.data[11].SetValue(count, Value::UBIGINT(stage.cost.peak_memory_bytes));
		output.data[12].SetValue(count, Value::UBIGINT(stage.alternatives_considered));
		output.data[13].SetValue(count, Value::BOOLEAN(stage.search_bounded));
		output.data[14].SetValue(count, Value(path.cost.scan));
		output.data[15].SetValue(count, Value(path.cost.traversal));
		output.data[16].SetValue(count, Value(path.cost.fetch));
		output.data[17].SetValue(count, Value(path.cost.join));
		output.data[18].SetValue(count, Value::BOOLEAN(path.cardinality.from_statistics));
		output.data[19].SetValue(count, Value(path.edge_label));
		output.data[20].SetValue(count, Value::BOOLEAN(path.fetch_edge_properties));
		output.data[21].SetValue(count, Value(path.cost.spill));
		auto mode = data.plan.optimizer_mode == "cost" && !stage.costed ? "legacy_fallback" : data.plan.optimizer_mode;
		output.data[22].SetValue(count, Value(mode));
		output.data[23].SetValue(count,
		                         path.fanout_source.empty() ? Value(LogicalType::VARCHAR) : Value(path.fanout_source));
		output.data[24].SetValue(count, EstimateValue(path.fanout_population));
		output.data[25].SetValue(count, EstimateValue(path.fanout_edges));
		output.data[26].SetValue(count, EstimateValue(path.endpoint_edges));
		output.data[27].SetValue(count, EstimateValue(path.joined_rows));
		if (!stage.costed) {
			for (idx_t column : {idx_t(8), idx_t(9), idx_t(10), idx_t(11), idx_t(12), idx_t(13), idx_t(14), idx_t(15),
			                     idx_t(16), idx_t(17), idx_t(18), idx_t(20), idx_t(21)}) {
				output.data[column].SetValue(count, Value(output.data[column].GetType()));
			}
		}
		scan.position++;
		count++;
	}
	output.SetChildCardinality(count);
}

TableFunction GqlOptimizerPlanFunction() {
	TableFunction function("gql_optimizer_plan", {}, OptimizerPlanScan);
	function.bind = OptimizerPlanBind;
	function.init_global = OptimizerPlanInit;
	return function;
}

} // namespace duckdb
