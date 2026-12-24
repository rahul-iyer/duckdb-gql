#include "gql_relational.hpp"

#include "gql_ast.hpp"
#include "gql_catalog.hpp"
#include "gql_csr.hpp"
#include "gql_ir.hpp"
#include "gql_layout.hpp"
#include "gql_optimizer.hpp"
#include "gql_plan_reuse.hpp"
#include "gql_storage.hpp"
#include "gql_topology.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {

// Evaluate that element IDs differ as one predicate over all of them. A plain
// inequality would become a join edge, letting DuckDB join unrelated elements on it.
static void TrailUnique(DataChunk &args, ExpressionState &, Vector &result) {
	auto columns = args.ColumnCount();
	if (columns < 2) {
		throw InvalidInputException("gql_trail_unique requires at least two element IDs");
	}
	auto edge_count = columns;
	vector<UnifiedVectorFormat> formats(columns);
	vector<const uint64_t *> values(columns);
	for (idx_t col = 0; col < columns; col++) {
		args.data[col].ToUnifiedFormat(args.size(), formats[col]);
		values[col] = UnifiedVectorFormat::GetData<uint64_t>(formats[col]);
	}
	result.SetVectorType(VectorType::FLAT_VECTOR);
	FlatVector::SetSize(result, args.size());
	FlatVector::ValidityMutable(result).SetAllValid(args.size());
	auto output = FlatVector::GetDataMutable<bool>(result);
	bool all_valid = true;
	for (const auto &format : formats) {
		all_valid = all_valid && format.validity.AllValid();
	}
	if (all_valid && edge_count == 2) {
		auto left = values[0], right = values[1];
		if (formats[0].sel->IsSet() || formats[1].sel->IsSet()) {
			for (idx_t row = 0; row < args.size(); row++) {
				output[row] = left[formats[0].sel->get_index(row)] != right[formats[1].sel->get_index(row)];
			}
		} else {
			for (idx_t row = 0; row < args.size(); row++) {
				output[row] = left[row] != right[row];
			}
		}
		return;
	}
	if (all_valid && edge_count == 3) {
		for (idx_t row = 0; row < args.size(); row++) {
			auto a = values[0][formats[0].sel->get_index(row)];
			auto b = values[1][formats[1].sel->get_index(row)];
			auto c = values[2][formats[2].sel->get_index(row)];
			output[row] = a != b && a != c && b != c;
		}
		return;
	}
	for (idx_t row = 0; row < args.size(); row++) {
		bool unique = true;
		for (idx_t col = 0; col < columns && unique; col++) {
			auto index = formats[col].sel->get_index(row);
			if (!formats[col].validity.RowIsValid(index)) {
				unique = false;
				break;
			}
			for (idx_t prior = 0; prior < col; prior++) {
				if (values[col][index] == values[prior][formats[prior].sel->get_index(row)]) {
					unique = false;
					break;
				}
			}
		}
		output[row] = unique;
	}
}

ScalarFunction GqlTrailUniqueFunction() {
	ScalarFunction function("gql_trail_unique", vector<LogicalType>(2, LogicalType::UBIGINT), LogicalType::BOOLEAN,
	                        TrailUnique);
	function.GetSignature().AddArgs("args", LogicalType::UBIGINT);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	return function;
}

static void FloatCast(DataChunk &args, ExpressionState &, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		auto value = args.data[0].GetValue(row);
		if (value.IsNull()) {
			result.SetValue(row, Value(LogicalType::DOUBLE));
		} else if (value.type().id() == LogicalTypeId::INTERVAL) {
			// Compatibility with the published froGQL SNB formulation: a fixed
			// duration casts to milliseconds. Calendar months have no fixed size.
			auto interval = value.GetValue<interval_t>();
			if (interval.months != 0) {
				throw ConversionException("GQL numeric duration cast cannot convert calendar months to milliseconds");
			}
			result.SetValue(row, Value::DOUBLE(static_cast<double>(interval.days) * 86400000.0 +
			                                   static_cast<double>(interval.micros) / 1000.0));
		} else {
			result.SetValue(row, value.DefaultCastAs(LogicalType::DOUBLE));
		}
	}
}

ScalarFunction GqlFloatCastFunction() {
	auto function = ScalarFunction("gql_cast_float", {LogicalType::ANY}, LogicalType::DOUBLE, FloatCast);
	function.SetFallible();
	return function;
}

struct RelationalPatternElement {
	GqlPatternElementType type;
	idx_t binding_index;
	string label;
	bool reverse = false;
	bool quantified = false;
	bool unbounded = false;
	idx_t minimum_repetitions = 1;
	idx_t maximum_repetitions = 1;
	uint8_t shortest = 0;
};

struct RelationalPattern {
	vector<RelationalPatternElement> elements;
};

enum class TrailStrategy { PAIRWISE, LABELS_DISJOINT, COMPLETE_PATH, ADJACENT_OVERLAP };

static TrailStrategy SelectTrailStrategy(const RelationalPattern &pattern, const GqlTableGraphBinding &graph,
                                         bool has_closing_pattern) {
	if (pattern.elements.size() < 7) {
		return TrailStrategy::PAIRWISE;
	}
	bool disjoint = !graph.edge.label_is_list && graph.edge.static_labels.empty() && !graph.edge.label_column.empty();
	bool open = true;
	unordered_set<string> labels;
	unordered_set<idx_t> bindings;
	for (const auto &element : pattern.elements) {
		if (element.quantified) {
			return TrailStrategy::PAIRWISE;
		}
		open = bindings.insert(element.binding_index).second && open;
		if (element.type == GqlPatternElementType::EDGE &&
		    (element.label.empty() || element.label.find(';') != string::npos ||
		     !labels.insert(StringUtil::Lower(element.label)).second)) {
			disjoint = false;
		}
	}
	if (disjoint) {
		return TrailStrategy::LABELS_DISJOINT;
	}
	if (open && graph.edge.key_column == "__gql_edge_id" && graph.vertex.key_column == "__gql_id" &&
	    StringUtil::CIEquals(graph.edge.ownership, "MANAGED") &&
	    StringUtil::CIEquals(graph.vertex.ownership, "MANAGED")) {
		if (has_closing_pattern) {
			return TrailStrategy::COMPLETE_PATH;
		}

		// Retain comparisons between overlapping labels only when those edges
		// are adjacent. This removes redundant links to unrelated expansions
		// without changing the planning of non-adjacent repeated relations.
		bool adjacent_overlap =
		    !graph.edge.label_is_list && graph.edge.static_labels.empty() && !graph.edge.label_column.empty();
		for (idx_t index = 1; index < pattern.elements.size(); index += 2) {
			const auto &label = pattern.elements[index].label;
			if (label.empty() || label.find(';') != string::npos) {
				adjacent_overlap = false;
			}
			for (idx_t prior = 1; prior + 2 < index; prior += 2) {
				if (StringUtil::CIEquals(label, pattern.elements[prior].label)) {
					adjacent_overlap = false;
				}
			}
		}
		if (adjacent_overlap) {
			return TrailStrategy::ADJACENT_OVERLAP;
		}
	}
	return TrailStrategy::PAIRWISE;
}

struct RelationalMatchStage {
	vector<RelationalPattern> patterns;
};

// Only consider the complete-path predicate when another pattern closes a
// connection between two of this path's vertices. Unrelated comma patterns
// must not change its access strategy.
static bool HasClosingPattern(const RelationalPattern &path, const RelationalMatchStage &stage) {
	if (path.elements.size() < 7 || stage.patterns.size() < 2) {
		return false;
	}
	unordered_set<idx_t> vertices;
	for (const auto &element : path.elements) {
		if (element.type == GqlPatternElementType::VERTEX) {
			vertices.insert(element.binding_index);
		}
	}
	for (const auto &other : stage.patterns) {
		if (&other == &path) {
			continue;
		}
		unordered_set<idx_t> shared;
		for (const auto &element : other.elements) {
			if (element.type == GqlPatternElementType::VERTEX && vertices.count(element.binding_index)) {
				shared.insert(element.binding_index);
			}
		}
		if (shared.size() >= 2) {
			return true;
		}
	}
	return false;
}

struct RelationalLogicalNode {
	GqlLogicalOperatorType type;
	idx_t child = DConstants::INVALID_INDEX;
	idx_t right = DConstants::INVALID_INDEX;
	idx_t payload = DConstants::INVALID_INDEX;
};

struct RelationalResultModifiers {
	bool optional = false;
	bool distinct = false;
	vector<idx_t> order_indices;
	vector<bool> order_descending;
	vector<uint8_t> order_nulls;
	bool has_limit = false;
	idx_t limit = 0;
	bool has_offset = false;
	idx_t offset = 0;
};

struct RelationalExternalSeed {
	string cte_name;
	string cte_column;
	string property_name;
	GqlColumnSource source;
};

struct RelationalMatchInput {
	vector<RelationalMatchStage> match_stages;
	vector<RelationalLogicalNode> nodes;
	idx_t root = DConstants::INVALID_INDEX;
	vector<GqlPatternElementType> binding_types;
	vector<GqlExpressionProgram> projections;
	vector<string> projection_names;
	vector<GqlExpressionProgram> predicates;
	RelationalResultModifiers modifiers;
	unordered_map<idx_t, RelationalExternalSeed> external_seeds;
	uint64_t match_id = 0;
};

struct RecursiveMatchInput {
	idx_t binding_count;
	idx_t source_binding;
	idx_t edge_binding;
	idx_t target_binding;
	vector<string> source_labels;
	vector<string> edge_labels;
	vector<string> target_labels;
	bool reverse;
	idx_t minimum_repetitions;
	vector<GqlExpressionProgram> projections;
	vector<string> projection_names;
	vector<GqlExpressionProgram> predicates;
	RelationalResultModifiers modifiers;
	unordered_map<idx_t, pair<string, string>> external_seeds;
};

struct RelationalPropertyAccess {
	string table_alias;
	string column_name;
	bool is_list = false;
	vector<string> static_labels;
};

struct RelationalIdentityAccess {
	string table_alias;
	string column_name;
	//! For a shortest-path edge: the columns holding the path's length and node values.
	string length_column = string();
	string values_column = string();
	//! True when introduced by a LEFT_APPLY (OPTIONAL MATCH) and thus possibly NULL.
	bool nullable = false;
	//! Keyed IDs only: the one referenced table this alias scans, whose raw key columns are visible beside
	//! its IDs. Any other source of the identity leaves it unset.
	optional_idx keyed_source = optional_idx();
};

using RelationalPropertyMap = unordered_map<string, RelationalPropertyAccess>;

static vector<string> ReadStringList(const Value &value) {
	vector<string> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		result.push_back(entry.GetValue<string>());
	}
	return result;
}

static vector<uint64_t> ReadIndexList(const Value &value) {
	vector<uint64_t> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		result.push_back(entry.GetValue<uint64_t>());
	}
	return result;
}

static vector<uint8_t> ReadByteList(const Value &value) {
	vector<uint8_t> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		result.push_back(entry.GetValue<uint8_t>());
	}
	return result;
}

static vector<bool> ReadBooleanList(const Value &value) {
	vector<bool> result;
	for (const auto &entry : ListValue::GetChildren(value)) {
		result.push_back(entry.GetValue<bool>());
	}
	return result;
}

static RelationalResultModifiers ReadResultModifiers(TableFunctionBindInput &input, idx_t offset,
                                                     bool includes_optional = true) {
	RelationalResultModifiers result;
	if (includes_optional) {
		result.optional = input.inputs[offset++].GetValue<bool>();
	}
	result.distinct = input.inputs[offset].GetValue<bool>();
	for (const auto index : ReadIndexList(input.inputs[offset + 1])) {
		result.order_indices.push_back(NumericCast<idx_t>(index));
	}
	result.order_descending = ReadBooleanList(input.inputs[offset + 2]);
	result.order_nulls = ReadByteList(input.inputs[offset + 3]);
	result.has_limit = input.inputs[offset + 4].GetValue<bool>();
	result.limit = NumericCast<idx_t>(input.inputs[offset + 5].GetValue<uint64_t>());
	result.has_offset = input.inputs[offset + 6].GetValue<bool>();
	result.offset = NumericCast<idx_t>(input.inputs[offset + 7].GetValue<uint64_t>());
	if (result.order_indices.size() != result.order_descending.size() ||
	    result.order_indices.size() != result.order_nulls.size()) {
		throw BinderException("Invalid GQL result modifiers");
	}
	return result;
}

static void ValidateProgram(const GqlExpressionProgram &program, idx_t variable_count, bool predicate) {
	for (const auto index : program.binding_indices) {
		if (index != NumericLimits<uint64_t>::Maximum() && index >= variable_count) {
			throw BinderException("Invalid GQL MATCH expression variable");
		}
	}
	if (predicate) {
		auto result_type = static_cast<GqlTypeId>(program.result_types[0]);
		if (result_type != GqlTypeId::BOOLEAN && result_type != GqlTypeId::PROPERTY_VALUE) {
			throw BinderException("Invalid GQL MATCH predicate type");
		}
	}
}

static RelationalMatchInput ReadMatchInput(TableFunctionBindInput &input) {
	if (input.inputs.size() != 34) {
		throw BinderException("Invalid GQL relational MATCH input");
	}
	auto program_version = input.inputs[0].GetValue<uint8_t>();
	if (program_version != GQL_LOGICAL_PROGRAM_VERSION) {
		throw BinderException("Invalid GQL relational MATCH input");
	}
	RelationalMatchInput result;
	auto pattern_sizes = ReadIndexList(input.inputs[1]);
	auto element_types = ReadByteList(input.inputs[2]);
	auto binding_indices = ReadIndexList(input.inputs[3]);
	auto labels = ReadStringList(input.inputs[4]);
	auto reverses = ReadBooleanList(input.inputs[5]);
	auto quantified = ReadBooleanList(input.inputs[6]);
	auto unbounded = ReadBooleanList(input.inputs[7]);
	auto minimum_repetitions = ReadIndexList(input.inputs[8]);
	auto maximum_repetitions = ReadIndexList(input.inputs[9]);
	auto shortest = ReadByteList(input.inputs[27]);
	auto ext_seed_bindings = ReadIndexList(input.inputs[28]);
	auto ext_seed_ctes = ReadStringList(input.inputs[29]);
	auto ext_seed_cols = ReadStringList(input.inputs[30]);
	auto ext_seed_props = ReadStringList(input.inputs[31]);
	const auto &ext_seed_sources = ListValue::GetChildren(input.inputs[32]);
	result.match_id = UBigIntValue::Get(input.inputs[33]);
	if (ext_seed_bindings.size() != ext_seed_sources.size() || ext_seed_bindings.size() != ext_seed_ctes.size() ||
	    ext_seed_bindings.size() != ext_seed_cols.size() || ext_seed_bindings.size() != ext_seed_props.size()) {
		throw BinderException("Invalid GQL external seed metadata");
	}
	for (idx_t i = 0; i < ext_seed_bindings.size(); i++) {
		RelationalExternalSeed seed {ext_seed_ctes[i], ext_seed_cols[i], ext_seed_props[i], {}};
		const auto source = ReadIndexList(ext_seed_sources[i]);
		if (source.size() % 2 != 1) {
			throw BinderException("Invalid GQL external seed source");
		}
		seed.source.limit = source[0];
		for (idx_t term = 1; term < source.size(); term += 2) {
			seed.source.terms.push_back({source[term], source[term + 1]});
		}
		result.external_seeds[ext_seed_bindings[i]] = std::move(seed);
	}
	auto match_pattern_counts = ReadIndexList(input.inputs[10]);
	auto node_types = ReadByteList(input.inputs[11]);
	auto child_indices = ReadIndexList(input.inputs[12]);
	auto right_indices = ReadIndexList(input.inputs[13]);
	auto payload_indices = ReadIndexList(input.inputs[14]);
	result.root = NumericCast<idx_t>(input.inputs[15].GetValue<uint64_t>());
	result.projection_names = ReadStringList(input.inputs[17]);
	for (const auto &program : ListValue::GetChildren(input.inputs[16])) {
		result.projections.push_back(GqlDeserializeExpression(program));
	}
	for (const auto &program : ListValue::GetChildren(input.inputs[18])) {
		result.predicates.push_back(GqlDeserializeExpression(program));
	}
	result.modifiers = ReadResultModifiers(input, 19, false);
	if (result.projections.empty() || result.projections.size() != result.projection_names.size()) {
		throw BinderException("Invalid GQL MATCH projections");
	}
	if (pattern_sizes.empty() || match_pattern_counts.empty() || element_types.size() != binding_indices.size() ||
	    element_types.size() != labels.size() || element_types.size() != reverses.size() ||
	    element_types.size() != quantified.size() || element_types.size() != unbounded.size() ||
	    element_types.size() != minimum_repetitions.size() || element_types.size() != maximum_repetitions.size() ||
	    node_types.empty() || node_types.size() != child_indices.size() || node_types.size() != right_indices.size() ||
	    node_types.size() != payload_indices.size() || result.root >= node_types.size()) {
		throw BinderException("Invalid GQL MATCH patterns");
	}

	idx_t offset = 0;
	idx_t binding_count = 0;
	vector<RelationalPattern> patterns;
	for (idx_t pattern_index = 0; pattern_index < pattern_sizes.size(); pattern_index++) {
		auto pattern_size = NumericCast<idx_t>(pattern_sizes[pattern_index]);
		if (pattern_size == 0 || pattern_size % 2 == 0 || offset + pattern_size > element_types.size()) {
			throw BinderException("Invalid GQL fixed MATCH pattern");
		}
		RelationalPattern pattern;
		for (idx_t element_index = 0; element_index < pattern_size; element_index++) {
			auto flat_index = offset + element_index;
			auto type = static_cast<GqlPatternElementType>(element_types[flat_index]);
			if ((element_index % 2 == 0 && type != GqlPatternElementType::VERTEX) ||
			    (element_index % 2 == 1 && type != GqlPatternElementType::EDGE)) {
				throw BinderException("Invalid GQL fixed MATCH topology");
			}
			auto binding_index = NumericCast<idx_t>(binding_indices[flat_index]);
			binding_count = MaxValue<idx_t>(binding_count, binding_index + 1);
			auto minimum = NumericCast<idx_t>(minimum_repetitions[flat_index]);
			auto maximum = NumericCast<idx_t>(maximum_repetitions[flat_index]);
			if (quantified[flat_index] &&
			    (type != GqlPatternElementType::EDGE || (!unbounded[flat_index] && minimum == 0) ||
			     (!unbounded[flat_index] && minimum > maximum))) {
				throw BinderException("Invalid GQL quantified MATCH factor");
			}
			pattern.elements.push_back({type, binding_index, labels[flat_index], reverses[flat_index],
			                            quantified[flat_index], unbounded[flat_index], minimum, maximum,
			                            shortest[flat_index]});
		}
		patterns.push_back(std::move(pattern));
		offset += pattern_size;
	}
	if (offset != element_types.size()) {
		throw BinderException("Invalid GQL MATCH pattern elements");
	}

	idx_t pattern_offset = 0;
	for (const auto count_value : match_pattern_counts) {
		auto count = NumericCast<idx_t>(count_value);
		if (count == 0 || count > patterns.size() - pattern_offset) {
			throw BinderException("Invalid GQL MATCH stage pattern range");
		}
		RelationalMatchStage stage;
		for (idx_t index = 0; index < count; index++) {
			stage.patterns.push_back(std::move(patterns[pattern_offset++]));
		}
		result.match_stages.push_back(std::move(stage));
	}
	if (pattern_offset != patterns.size()) {
		throw BinderException("Unowned GQL MATCH patterns");
	}

	auto read_node_index = [&](uint64_t value) {
		return value == NumericLimits<uint64_t>::Maximum() ? DConstants::INVALID_INDEX : NumericCast<idx_t>(value);
	};
	for (idx_t index = 0; index < node_types.size(); index++) {
		auto type = static_cast<GqlLogicalOperatorType>(node_types[index]);
		if (type > GqlLogicalOperatorType::PROJECT) {
			throw BinderException("Invalid GQL logical operator type");
		}
		result.nodes.push_back({type, read_node_index(child_indices[index]), read_node_index(right_indices[index]),
		                        read_node_index(payload_indices[index])});
	}

	vector<uint8_t> visit_state(result.nodes.size(), 0);
	vector<bool> used_match_stages(result.match_stages.size(), false);
	vector<bool> used_predicates(result.predicates.size(), false);
	auto validate_node = [&](auto &self, idx_t node_index) -> void {
		if (node_index >= result.nodes.size()) {
			throw BinderException("Invalid GQL logical operator child");
		}
		if (visit_state[node_index] != 0) {
			throw BinderException(visit_state[node_index] == 1 ? "Cyclic GQL logical operator program"
			                                                   : "GQL logical operator program is not a tree");
		}
		visit_state[node_index] = 1;
		const auto &node = result.nodes[node_index];
		switch (node.type) {
		case GqlLogicalOperatorType::UNIT:
			if (node.child != DConstants::INVALID_INDEX || node.right != DConstants::INVALID_INDEX ||
			    node.payload != DConstants::INVALID_INDEX) {
				throw BinderException("Invalid GQL UNIT operator");
			}
			break;
		case GqlLogicalOperatorType::MATCH:
			if (node.child != DConstants::INVALID_INDEX || node.right != DConstants::INVALID_INDEX ||
			    node.payload >= result.match_stages.size() || used_match_stages[node.payload]) {
				throw BinderException("Invalid GQL MATCH operator");
			}
			used_match_stages[node.payload] = true;
			break;
		case GqlLogicalOperatorType::FILTER:
			if (node.child == DConstants::INVALID_INDEX || node.right != DConstants::INVALID_INDEX ||
			    node.payload >= result.predicates.size() || used_predicates[node.payload]) {
				throw BinderException("Invalid GQL FILTER operator");
			}
			used_predicates[node.payload] = true;
			self(self, node.child);
			break;
		case GqlLogicalOperatorType::INNER_APPLY:
			if (node.child == DConstants::INVALID_INDEX || node.right == DConstants::INVALID_INDEX ||
			    node.payload != DConstants::INVALID_INDEX) {
				throw BinderException("Invalid GQL INNER_APPLY operator");
			}
			self(self, node.child);
			self(self, node.right);
			break;
		case GqlLogicalOperatorType::LEFT_APPLY:
			if (node.child == DConstants::INVALID_INDEX || node.right == DConstants::INVALID_INDEX ||
			    node.payload != DConstants::INVALID_INDEX) {
				throw BinderException("Invalid GQL LEFT_APPLY operator");
			}
			self(self, node.child);
			self(self, node.right);
			break;
		case GqlLogicalOperatorType::PROJECT:
		case GqlLogicalOperatorType::CALL:
			throw BinderException("Nested GQL PROJECT operator");
		}
		visit_state[node_index] = 2;
	};
	validate_node(validate_node, result.root);
	for (const auto state : visit_state) {
		if (state != 2) {
			throw BinderException("Unreachable GQL logical operator");
		}
	}
	idx_t unit_index = DConstants::INVALID_INDEX;
	for (idx_t index = 0; index < result.nodes.size(); index++) {
		if (result.nodes[index].type != GqlLogicalOperatorType::UNIT) {
			continue;
		}
		if (unit_index != DConstants::INVALID_INDEX) {
			throw BinderException("Multiple GQL UNIT operators");
		}
		unit_index = index;
	}
	if (unit_index != DConstants::INVALID_INDEX) {
		idx_t leading_optional_inputs = 0;
		for (const auto &node : result.nodes) {
			if (node.type == GqlLogicalOperatorType::LEFT_APPLY && node.child == unit_index) {
				leading_optional_inputs++;
			}
		}
		if (leading_optional_inputs != 1) {
			throw BinderException("GQL UNIT is not a leading LEFT_APPLY input");
		}
	}
	for (const auto used : used_match_stages) {
		if (!used) {
			throw BinderException("Unreachable GQL MATCH stage");
		}
	}
	for (const auto used : used_predicates) {
		if (!used) {
			throw BinderException("Unreachable GQL predicate");
		}
	}

	result.binding_types.resize(binding_count);
	vector<bool> binding_seen(binding_count, false);
	for (const auto &stage : result.match_stages) {
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (binding_seen[element.binding_index] &&
				    result.binding_types[element.binding_index] != element.type) {
					throw BinderException("GQL MATCH binding has incompatible element types");
				}
				result.binding_types[element.binding_index] = element.type;
				binding_seen[element.binding_index] = true;
			}
		}
	}
	for (const auto seen : binding_seen) {
		if (!seen) {
			throw BinderException("Invalid GQL MATCH binding slots");
		}
	}
	for (const auto &program : result.projections) {
		ValidateProgram(program, binding_count, false);
	}
	for (const auto &program : result.predicates) {
		ValidateProgram(program, binding_count, true);
	}
	for (const auto index : result.modifiers.order_indices) {
		if (index >= result.projections.size()) {
			throw BinderException("Invalid GQL ORDER BY projection");
		}
	}
	return result;
}

static RecursiveMatchInput ReadRecursiveMatchInput(TableFunctionBindInput &input) {
	if (input.inputs.size() != 21) {
		throw BinderException("Invalid GQL recursive MATCH input");
	}
	RecursiveMatchInput result;
	result.binding_count = NumericCast<idx_t>(input.inputs[0].GetValue<uint64_t>());
	result.source_binding = NumericCast<idx_t>(input.inputs[1].GetValue<uint64_t>());
	result.edge_binding = NumericCast<idx_t>(input.inputs[2].GetValue<uint64_t>());
	result.target_binding = NumericCast<idx_t>(input.inputs[3].GetValue<uint64_t>());
	result.source_labels = ReadStringList(input.inputs[4]);
	result.edge_labels = ReadStringList(input.inputs[5]);
	result.target_labels = ReadStringList(input.inputs[6]);
	result.reverse = input.inputs[7].GetValue<bool>();
	result.minimum_repetitions = NumericCast<idx_t>(input.inputs[8].GetValue<uint64_t>());
	result.projection_names = ReadStringList(input.inputs[10]);
	for (const auto &program : ListValue::GetChildren(input.inputs[9])) {
		result.projections.push_back(GqlDeserializeExpression(program));
	}
	for (const auto &program : ListValue::GetChildren(input.inputs[11])) {
		result.predicates.push_back(GqlDeserializeExpression(program));
	}
	result.modifiers = ReadResultModifiers(input, 12);
	if (result.binding_count == 0 || result.source_binding >= result.binding_count ||
	    result.edge_binding >= result.binding_count || result.target_binding >= result.binding_count ||
	    result.edge_binding == result.source_binding || result.edge_binding == result.target_binding) {
		throw BinderException("Invalid GQL recursive MATCH binding slots");
	}
	if (result.projections.empty() || result.projections.size() != result.projection_names.size()) {
		throw BinderException("Invalid GQL recursive MATCH projections");
	}
	for (const auto &program : result.projections) {
		ValidateProgram(program, result.binding_count, false);
	}
	for (const auto &program : result.predicates) {
		ValidateProgram(program, result.binding_count, true);
	}
	for (const auto index : result.modifiers.order_indices) {
		if (index >= result.projections.size()) {
			throw BinderException("Invalid GQL ORDER BY projection");
		}
	}
	return result;
}

static unique_ptr<ParsedExpression> Column(const string &table, const string &column) {
	if (table.empty()) {
		return make_uniq<ColumnRefExpression>(Identifier(column));
	}
	return make_uniq<ColumnRefExpression>(Identifier(column), Identifier(table));
}

static unique_ptr<ParsedExpression> Constant(Value value) {
	return ConstantExpression::FromValue(std::move(value));
}

static unique_ptr<ParsedExpression> Compare(ExpressionType type, unique_ptr<ParsedExpression> left,
                                            unique_ptr<ParsedExpression> right) {
	return make_uniq<ComparisonExpression>(type, std::move(left), std::move(right));
}

static unique_ptr<ParsedExpression> Equal(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	return Compare(ExpressionType::COMPARE_EQUAL, std::move(left), std::move(right));
}

static unique_ptr<ParsedExpression> NotEqual(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	return Compare(ExpressionType::COMPARE_NOTEQUAL, std::move(left), std::move(right));
}

static bool IsIdentityColumn(const ParsedExpression &expression, const GqlTableGraphBinding &graph) {
	if (expression.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto &column = expression.Cast<ColumnRefExpression>();
	if (column.ColumnNames().size() != 2) {
		return false;
	}
	auto name = column.GetColumnName().GetIdentifierName();
	// A vertex without a source of its own is identified by an edge's endpoint.
	return name == graph.vertex.key_column || name == graph.edge.key_column || name == graph.edge_source_column ||
	       name == graph.edge_target_column;
}

static string ColumnTable(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return string();
	}
	auto &column = expression.Cast<ColumnRefExpression>();
	return column.ColumnNames().size() == 2 ? column.ColumnNames()[0].GetIdentifierName() : string();
}

using TableLinks = unordered_map<string, unordered_set<string>>;

//! Records which tables the conjuncts join directly on an equality.
static void CollectEqualityLinks(const vector<unique_ptr<ParsedExpression>> &filters, TableLinks &links) {
	for (const auto &filter : filters) {
		if (filter->GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
			CollectEqualityLinks(filter->Cast<ConjunctionExpression>().GetChildren(), links);
			continue;
		}
		if (filter->GetExpressionType() != ExpressionType::COMPARE_EQUAL) {
			continue;
		}
		auto &comparison = filter->Cast<ComparisonExpression>();
		auto left = ColumnTable(comparison.Left()), right = ColumnTable(comparison.Right());
		if (!left.empty() && !right.empty() && left != right) {
			links[left].insert(right);
			links[right].insert(left);
		}
	}
}

//! Records the equalities in the ON conditions of a join tree, without entering subqueries.
static void CollectJoinLinks(const TableRef &table, TableLinks &links) {
	if (table.type != TableReferenceType::JOIN) {
		return;
	}
	auto &join = table.Cast<JoinRef>();
	if (join.condition) {
		vector<unique_ptr<ParsedExpression>> condition;
		condition.push_back(join.condition->Copy());
		CollectEqualityLinks(condition, links);
	}
	CollectJoinLinks(*join.left, links);
	CollectJoinLinks(*join.right, links);
}

//! Whether two tables join on an equality directly or through one shared table.
static bool Linked(const TableLinks &links, const string &left, const string &right) {
	auto entry = links.find(left);
	if (entry == links.end()) {
		return false;
	}
	if (entry->second.count(right)) {
		return true;
	}
	auto other = links.find(right);
	if (other == links.end()) {
		return false;
	}
	for (const auto &shared : entry->second) {
		if (other->second.count(shared)) {
			return true;
		}
	}
	return false;
}

static void DeferIdentityInequalities(vector<unique_ptr<ParsedExpression>> &filters, const GqlTableGraphBinding &graph,
                                      const TableLinks &links) {
	for (auto &filter : filters) {
		if (filter->GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
			DeferIdentityInequalities(filter->Cast<ConjunctionExpression>().GetChildrenMutable(), graph, links);
			continue;
		}
		if (filter->GetExpressionType() != ExpressionType::COMPARE_NOTEQUAL) {
			continue;
		}
		auto &comparison = filter->Cast<ComparisonExpression>();
		if (!IsIdentityColumn(comparison.Left(), graph) || !IsIdentityColumn(comparison.Right(), graph)) {
			continue;
		}
		auto left = ColumnTable(comparison.Left()), right = ColumnTable(comparison.Right());
		// Vertices named by edge endpoints have no table between their edges, so edges that
		// share a neighbor are a hop further apart than tables that do.
		auto endpoint = [&](const ParsedExpression &expression) {
			auto name = expression.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName();
			return name == graph.edge_source_column || name == graph.edge_target_column;
		};
		const bool endpoints = endpoint(comparison.Left()) && endpoint(comparison.Right());
		auto direct = links.find(left);
		if (left == right ||
		    (endpoints ? direct != links.end() && direct->second.count(right) > 0 : Linked(links, left, right))) {
			continue;
		}
		vector<unique_ptr<ParsedExpression>> arguments;
		arguments.push_back(std::move(comparison.LeftMutable()));
		arguments.push_back(std::move(comparison.RightMutable()));
		filter = make_uniq<FunctionExpression>(Identifier("gql_trail_unique"), std::move(arguments));
	}
}

//! Keeps conjuncts saying two distant elements differ out of DuckDB's join graph. They reject
//! almost nothing, so as join edges they only let it join the far ends of a pattern on an
//! inequality alone. Elements already joined nearby keep the faster plain comparison.
static void DeferIdentityInequalities(vector<unique_ptr<ParsedExpression>> &filters, const TableRef &source,
                                      const GqlTableGraphBinding &graph) {
	TableLinks links;
	CollectEqualityLinks(filters, links);
	CollectJoinLinks(source, links);
	DeferIdentityInequalities(filters, graph, links);
}

static unique_ptr<ParsedExpression> And(vector<unique_ptr<ParsedExpression>> expressions) {
	if (expressions.empty()) {
		return nullptr;
	}
	if (expressions.size() == 1) {
		return std::move(expressions[0]);
	}
	return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(expressions));
}

static unique_ptr<TableRef> NamedTable(const string &name, const string &alias) {
	auto result = make_uniq<BaseTableRef>();
	result->SetTable(Identifier(name));
	result->alias = Identifier(alias);
	return std::move(result);
}

static unique_ptr<TableRef> SqlSubqueryTable(const string &sql, const string &alias) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw InternalException("Invalid graph union relation");
	}
	auto statement = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

static bool TryParseSimpleLogicalType(const string &type_str, LogicalType &out) {
	if (type_str.size() > 2 && type_str.compare(type_str.size() - 2, 2, "[]") == 0) {
		LogicalType child;
		if (!TryParseSimpleLogicalType(type_str.substr(0, type_str.size() - 2), child)) {
			return false;
		}
		out = LogicalType::LIST(std::move(child));
		return true;
	}
	auto tid = TransformStringToLogicalTypeId(type_str);
	switch (tid) {
	case LogicalTypeId::INVALID:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::LIST:
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::MAP:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::UNION:
	case LogicalTypeId::ENUM:
	case LogicalTypeId::ANY:
		return false;
	default:
		out = LogicalType(tid);
		return true;
	}
}

static const string *FindManagedPartitionPropertyCol(const GqlManagedPartition &partition, const string &logical_name) {
	for (const auto &entry : partition.property_columns) {
		if (StringUtil::CIEquals(entry.first, logical_name)) {
			return &entry.second;
		}
	}
	return nullptr;
}

static unique_ptr<TableRef> ManagedPartitionUnionTable(const GqlElementTableBinding &table,
                                                       const vector<const GqlManagedPartition *> &partitions,
                                                       bool is_vertex, const string &alias) {
	if (is_vertex && table.has_dynamic_labels) {
		return SqlSubqueryTable(GqlBuildManagedPartitionUnionSql(table, partitions, is_vertex), alias);
	}
	vector<LogicalType> prop_types;
	prop_types.reserve(table.logical_property_types.size());
	for (const auto &property : table.logical_property_types) {
		LogicalType parsed;
		if (!TryParseSimpleLogicalType(property.second, parsed)) {
			return SqlSubqueryTable(GqlBuildManagedPartitionUnionSql(table, partitions, is_vertex), alias);
		}
		prop_types.push_back(std::move(parsed));
	}

	auto aliased = [](unique_ptr<ParsedExpression> expr, const string &col_alias) {
		expr->SetAlias(Identifier(col_alias));
		return expr;
	};
	auto make_typed_null = [&](const LogicalType &type, const string &col_alias) {
		return aliased(make_uniq<CastExpression>(type, Constant(Value())), col_alias);
	};

	if (partitions.empty()) {
		auto select = make_uniq<SelectNode>();
		select->from_table = make_uniq<EmptyTableRef>();
		select->select_list.push_back(make_typed_null(LogicalType::UBIGINT, table.key_column));
		if (is_vertex) {
			select->select_list.push_back(aliased(Constant(Value::LIST(LogicalType::VARCHAR, {})), table.label_column));
		} else {
			select->select_list.push_back(make_typed_null(LogicalType::VARCHAR, table.label_column));
			select->select_list.push_back(make_typed_null(LogicalType::UBIGINT, "__gql_source_id"));
			select->select_list.push_back(make_typed_null(LogicalType::UBIGINT, "__gql_target_id"));
		}
		for (idx_t p = 0; p < table.logical_property_types.size(); p++) {
			select->select_list.push_back(make_typed_null(prop_types[p], table.logical_property_types[p].first));
		}
		select->where_clause = Constant(Value::BOOLEAN(false));
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(select);
		return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
	}

	vector<unique_ptr<QueryNode>> branches;
	branches.reserve(partitions.size());
	for (idx_t index = 0; index < partitions.size(); index++) {
		const auto &partition = *partitions[index];
		const auto part_alias = "gql_part_" + to_string(index);
		auto select = make_uniq<SelectNode>();
		auto base = make_uniq<BaseTableRef>();
		base->SetQualifiedName(Identifier(partition.catalog_name), Identifier(partition.schema_name),
		                       Identifier(partition.table_name));
		base->alias = Identifier(part_alias);
		select->from_table = std::move(base);

		select->select_list.push_back(aliased(Column(part_alias, partition.key_column), table.key_column));
		if (is_vertex) {
			vector<Value> labels;
			labels.reserve(partition.static_labels.size());
			for (const auto &lbl : partition.static_labels) {
				labels.push_back(Value(lbl));
			}
			select->select_list.push_back(
			    aliased(Constant(Value::LIST(LogicalType::VARCHAR, std::move(labels))), table.label_column));
		} else {
			auto edge_type = partition.static_labels.empty() ? string() : partition.static_labels[0];
			select->select_list.push_back(aliased(Constant(Value(edge_type)), table.label_column));
			select->select_list.push_back(aliased(Column(part_alias, partition.source_column), "__gql_source_id"));
			select->select_list.push_back(aliased(Column(part_alias, partition.target_column), "__gql_target_id"));
		}
		for (idx_t p = 0; p < table.logical_property_types.size(); p++) {
			const auto &prop_name = table.logical_property_types[p].first;
			if (const auto *col = FindManagedPartitionPropertyCol(partition, prop_name)) {
				select->select_list.push_back(aliased(Column(part_alias, *col), prop_name));
			} else {
				select->select_list.push_back(make_typed_null(prop_types[p], prop_name));
			}
		}
		branches.push_back(std::move(select));
	}

	unique_ptr<QueryNode> root;
	if (branches.size() == 1) {
		root = std::move(branches[0]);
	} else {
		auto union_node = make_uniq<SetOperationNode>();
		union_node->setop_type = SetOperationType::UNION;
		union_node->setop_all = true;
		for (auto &branch : branches) {
			union_node->children.push_back(std::move(branch));
		}
		root = std::move(union_node);
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(root);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

static unique_ptr<TableRef> ElementTable(const GqlElementTableBinding &table, const string &alias) {
	if (table.IsPartitionedManaged()) {
		vector<const GqlManagedPartition *> all_parts;
		all_parts.reserve(table.managed_partitions.size());
		for (const auto &p : table.managed_partitions) {
			all_parts.push_back(&p);
		}
		return ManagedPartitionUnionTable(table, all_parts, table.label_is_list, alias);
	}
	if (!table.relation_sql.empty()) {
		return SqlSubqueryTable(table.relation_sql, alias);
	}
	auto result = make_uniq<BaseTableRef>();
	result->SetQualifiedName(Identifier(table.catalog_name), Identifier(table.schema_name),
	                         Identifier(table.table_name));
	result->alias = Identifier(alias);
	return std::move(result);
}

// The given tables of a graph with keyed IDs, each with its raw key columns.
static unique_ptr<TableRef> KeyedElementTable(const GqlElementTableBinding &table, const vector<idx_t> &sources,
                                              const string &alias) {
	if (sources.empty()) {
		return SqlSubqueryTable("SELECT * FROM (" + table.referenced_sources[0].scan_sql + ") WHERE false", alias);
	}
	string sql;
	for (const auto source : sources) {
		sql += (sql.empty() ? "" : " UNION ALL ") + table.referenced_sources[source].scan_sql;
	}
	return SqlSubqueryTable(sql, alias);
}

// The source key behind an ID, in the key's own type, or NULL for an ID of another table. Comparing it
// with a raw key column finds the same rows as comparing IDs, and lets DuckDB skip the rest of the scan.
static unique_ptr<ParsedExpression> KeyedSourceKey(unique_ptr<ParsedExpression> id, const GqlReferencedSource &source,
                                                   uint64_t key_limit) {
	auto key = id->Copy();
	if (source.id_base) {
		vector<unique_ptr<ParsedExpression>> arguments;
		arguments.push_back(std::move(key));
		arguments.push_back(Constant(Value::UBIGINT(source.id_base)));
		auto subtract = make_uniq<FunctionExpression>("-", std::move(arguments));
		subtract->IsOperatorMutable() = true;
		key = std::move(subtract);
	}
	auto result = make_uniq<CaseExpression>();
	CaseCheck own;
	own.when_expr = make_uniq<BetweenExpression>(std::move(id), Constant(Value::UBIGINT(source.id_base)),
	                                             Constant(Value::UBIGINT(source.id_base + key_limit)));
	own.then_expr = make_uniq<CastExpression>(source.key_type, std::move(key));
	result->CaseChecksMutable().push_back(std::move(own));
	result->ElseMutable() = Constant(Value());
	return std::move(result);
}

static idx_t KeyedVertexSource(const GqlTableGraphBinding &graph, uint64_t table_id) {
	for (idx_t index = 0; index < graph.vertex.referenced_sources.size(); index++) {
		if (graph.vertex.referenced_sources[index].element_table_id == table_id) {
			return index;
		}
	}
	throw InternalException("Referenced edge endpoint names an unknown vertex mapping");
}

// Whether an edge ends in a vertex, with edge_column naming which end. Compares the source tables' own
// key columns where one side scans a known table, and IDs otherwise.
static unique_ptr<ParsedExpression> EdgeEndsIn(const GqlTableGraphBinding &graph, const RelationalIdentityAccess &edge,
                                               const string &edge_column, const RelationalIdentityAccess &vertex) {
	auto edge_id = Column(edge.table_alias, edge_column);
	auto vertex_id = Column(vertex.table_alias, vertex.column_name);
	const auto &vertices = graph.vertex.referenced_sources;
	if (edge.keyed_source.IsValid()) {
		const auto &source = graph.edge.referenced_sources[edge.keyed_source.GetIndex()];
		const bool is_source = edge_column == graph.edge_source_column;
		const auto end = KeyedVertexSource(graph, is_source ? source.source_table_id : source.target_table_id);
		auto raw = Column(edge.table_alias, is_source ? GQL_RAW_SOURCE_KEY : GQL_RAW_TARGET_KEY);
		if (!vertex.keyed_source.IsValid()) {
			return Equal(std::move(raw), KeyedSourceKey(std::move(vertex_id), vertices[end], graph.vertex_key_limit));
		}
		if (vertex.keyed_source.GetIndex() == end) {
			return Equal(std::move(raw), Column(vertex.table_alias, GQL_RAW_KEY));
		}
	} else if (vertex.keyed_source.IsValid()) {
		return Equal(
		    KeyedSourceKey(std::move(edge_id), vertices[vertex.keyed_source.GetIndex()], graph.vertex_key_limit),
		    Column(vertex.table_alias, GQL_RAW_KEY));
	}
	return Equal(std::move(edge_id), std::move(vertex_id));
}

static bool PartitionHasColumn(const GqlManagedPartition &partition, const string &column, bool is_vertex) {
	if (StringUtil::CIEquals(column, partition.key_column)) {
		return true;
	}
	if (!is_vertex && (StringUtil::CIEquals(column, partition.source_column) ||
	                   StringUtil::CIEquals(column, partition.target_column))) {
		return true;
	}
	for (const auto &entry : partition.property_columns) {
		if (StringUtil::CIEquals(entry.first, column) || StringUtil::CIEquals(entry.second, column)) {
			return true;
		}
	}
	return false;
}

static unique_ptr<TableRef> PartitionedElementTable(const GqlElementTableBinding &table, const string &label_spec,
                                                    bool is_vertex, const string &alias,
                                                    const vector<string> &required_columns = {}) {
	auto partitions = table.MatchingManagedPartitions(label_spec);
	// When exactly one partition matches and every referenced column exists natively on it
	// (no __gql_label / __gql_type or absent graph properties needed), emit a direct BaseTableRef
	// so DuckDB gets unobstructed ART index scans, zone-map pruning, dynamic filters, and PerfectHashJoin.
	if (partitions.size() == 1 && !required_columns.empty() && !(is_vertex && table.has_dynamic_labels)) {
		bool all_native = true;
		for (const auto &col : required_columns) {
			if (!PartitionHasColumn(*partitions[0], col, is_vertex)) {
				all_native = false;
				break;
			}
		}
		if (all_native) {
			auto result = make_uniq<BaseTableRef>();
			result->SetQualifiedName(Identifier(partitions[0]->catalog_name), Identifier(partitions[0]->schema_name),
			                         Identifier(partitions[0]->table_name));
			result->alias = Identifier(alias);
			return std::move(result);
		}
	}
	return ManagedPartitionUnionTable(table, partitions, is_vertex, alias);
}

// Whether an ID lies in one of these ranges.
static unique_ptr<ParsedExpression> IdRangeFilter(const vector<GqlIdRange> &ranges, const string &alias,
                                                  const string &column) {
	vector<unique_ptr<ParsedExpression>> alternatives;
	for (const auto &range : ranges) {
		alternatives.push_back(make_uniq<BetweenExpression>(Column(alias, column), Constant(Value::UBIGINT(range.low)),
		                                                    Constant(Value::UBIGINT(range.high))));
	}
	if (alternatives.empty()) {
		return Constant(Value::BOOLEAN(false));
	}
	if (alternatives.size() == 1) {
		return std::move(alternatives[0]);
	}
	return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(alternatives));
}

// The edges of one type, limited to endpoints in the given ID ranges. A null range list leaves
// that end open, and an end that is not exact has the bounds of its labels for ranges, which admit
// other vertices too. When sized, the planner sees the relation at the size the graph's layout records
// for it: DuckDB otherwise takes any filtered scan of the shared edge table for a fifth of all edges.
static unique_ptr<TableRef> TypedEdgeScan(const GqlTableGraphBinding &graph, const GqlGraphLayout &layout,
                                          const string &alias, const string &type,
                                          const vector<GqlIdRange> *source_ranges, const string &source_labels,
                                          const vector<GqlIdRange> *target_ranges, const string &target_labels,
                                          bool sized, bool source_exact = true, bool target_exact = true,
                                          const vector<string> &required_columns = {}) {
	const auto estimate = layout.EdgeEstimate(type, source_ranges ? source_labels : string(),
	                                          target_ranges ? target_labels : string(), source_exact, target_exact);
	if (graph.edge.IsPartitionedManaged() && graph.vertex.IsPartitionedManaged()) {
		unordered_set<uint64_t> allowed_src;
		unordered_set<uint64_t> allowed_dst;
		if (source_ranges && !source_labels.empty()) {
			for (const auto *vp : graph.vertex.MatchingManagedPartitions(source_labels)) {
				allowed_src.insert(vp->element_table_id);
			}
		}
		if (target_ranges && !target_labels.empty()) {
			for (const auto *vp : graph.vertex.MatchingManagedPartitions(target_labels)) {
				allowed_dst.insert(vp->element_table_id);
			}
		}
		vector<const GqlManagedPartition *> matched;
		for (const auto *ep : graph.edge.MatchingManagedPartitions(type)) {
			if (source_ranges && !source_labels.empty() && !allowed_src.count(ep->source_table_id)) {
				continue;
			}
			if (target_ranges && !target_labels.empty() && !allowed_dst.count(ep->target_table_id)) {
				continue;
			}
			matched.push_back(ep);
		}
		if (matched.size() == 1) {
			bool all_native = true;
			for (const auto &col : required_columns) {
				if (!PartitionHasColumn(*matched[0], col, false)) {
					all_native = false;
					break;
				}
			}
			if (all_native) {
				const auto &ep = *matched[0];
				if (sized) {
					vector<unique_ptr<ParsedExpression>> arguments;
					arguments.push_back(Constant(Value(ep.catalog_name)));
					arguments.push_back(Constant(Value(ep.schema_name)));
					arguments.push_back(Constant(Value(ep.table_name)));
					arguments.push_back(Constant(Value::DOUBLE(estimate.edges)));
					arguments.push_back(
					    Constant(Value::LIST(LogicalType::VARCHAR, {Value(ep.source_column), Value(ep.target_column),
					                                                Value(ep.key_column)})));
					arguments.push_back(Constant(Value::LIST(LogicalType::DOUBLE, {Value::DOUBLE(estimate.sources),
					                                                               Value::DOUBLE(estimate.targets),
					                                                               Value::DOUBLE(estimate.edges)})));
					auto function = make_uniq<TableFunctionRef>();
					function->function = make_uniq<FunctionExpression>("gql_element_scan", std::move(arguments));
					function->alias = Identifier(alias);
					return std::move(function);
				}
				auto result = make_uniq<BaseTableRef>();
				result->SetQualifiedName(Identifier(ep.catalog_name), Identifier(ep.schema_name),
				                         Identifier(ep.table_name));
				result->alias = Identifier(alias);
				return std::move(result);
			}
		}
		return ManagedPartitionUnionTable(graph.edge, matched, false, alias);
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Constant(Value(graph.edge.catalog_name)));
	arguments.push_back(Constant(Value(graph.edge.schema_name)));
	arguments.push_back(Constant(Value(graph.edge.table_name)));
	// DuckDB scales a scan by its default selectivity when its filters reduce nothing it can
	// estimate. One distinct type keeps the type filter from being estimated a second time.
	arguments.push_back(Constant(Value::DOUBLE(estimate.edges / RelationStatisticsHelper::DEFAULT_SELECTIVITY)));
	arguments.push_back(
	    Constant(Value::LIST(LogicalType::VARCHAR, {Value(graph.edge_source_column), Value(graph.edge_target_column),
	                                                Value(graph.edge.key_column), Value(graph.edge.label_column)})));
	arguments.push_back(
	    Constant(Value::LIST(LogicalType::DOUBLE, {Value::DOUBLE(estimate.sources), Value::DOUBLE(estimate.targets),
	                                               Value::DOUBLE(estimate.edges), Value::DOUBLE(1)})));
	unique_ptr<TableRef> scan;
	if (sized) {
		auto function = make_uniq<TableFunctionRef>();
		function->function = make_uniq<FunctionExpression>("gql_element_scan", std::move(arguments));
		function->alias = Identifier(alias);
		scan = std::move(function);
	} else {
		scan = ElementTable(graph.edge, alias);
	}
	vector<unique_ptr<ParsedExpression>> filters;
	filters.push_back(Equal(Column(alias, graph.edge.label_column), Constant(Value(type))));
	if (source_ranges) {
		filters.push_back(IdRangeFilter(*source_ranges, alias, graph.edge_source_column));
	}
	if (target_ranges) {
		filters.push_back(IdRangeFilter(*target_ranges, alias, graph.edge_target_column));
	}
	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(scan);
	select->select_list.push_back(make_uniq<StarExpression>());
	select->where_clause = And(std::move(filters));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

static unique_ptr<ParsedExpression> ElementHasLabel(const string &table_alias, const GqlElementTableBinding &table,
                                                    const string &label);

// The vertices with every one of these labels, at the size the layout records for them. IDs
// test the labels when they can; the label column does otherwise.
static unique_ptr<TableRef> LabeledVertexScan(const GqlTableGraphBinding &graph, const GqlGraphLayout &layout,
                                              const string &alias, const string &labels, bool sized,
                                              const vector<string> &required_columns = {}) {
	const auto population = layout.LabelPopulation(labels);
	if (graph.vertex.IsPartitionedManaged()) {
		auto matched = graph.vertex.MatchingManagedPartitions(labels);
		if (matched.size() == 1 && !required_columns.empty()) {
			bool all_native = true;
			for (const auto &col : required_columns) {
				if (!PartitionHasColumn(*matched[0], col, true)) {
					all_native = false;
					break;
				}
			}
			if (all_native) {
				const auto &vp = *matched[0];
				if (sized) {
					vector<unique_ptr<ParsedExpression>> arguments;
					arguments.push_back(Constant(Value(vp.catalog_name)));
					arguments.push_back(Constant(Value(vp.schema_name)));
					arguments.push_back(Constant(Value(vp.table_name)));
					arguments.push_back(Constant(Value::DOUBLE(population)));
					arguments.push_back(Constant(Value::LIST(LogicalType::VARCHAR, {Value(vp.key_column)})));
					arguments.push_back(Constant(Value::LIST(LogicalType::DOUBLE, {Value::DOUBLE(population)})));
					auto function = make_uniq<TableFunctionRef>();
					function->function = make_uniq<FunctionExpression>("gql_element_scan", std::move(arguments));
					function->alias = Identifier(alias);
					return std::move(function);
				}
				auto result = make_uniq<BaseTableRef>();
				result->SetQualifiedName(Identifier(vp.catalog_name), Identifier(vp.schema_name),
				                         Identifier(vp.table_name));
				result->alias = Identifier(alias);
				return std::move(result);
			}
		}
		return ManagedPartitionUnionTable(graph.vertex, matched, true, alias);
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Constant(Value(graph.vertex.catalog_name)));
	arguments.push_back(Constant(Value(graph.vertex.schema_name)));
	arguments.push_back(Constant(Value(graph.vertex.table_name)));
	arguments.push_back(Constant(Value::DOUBLE(population / RelationStatisticsHelper::DEFAULT_SELECTIVITY)));
	arguments.push_back(Constant(Value::LIST(LogicalType::VARCHAR, {Value(graph.vertex.key_column)})));
	arguments.push_back(Constant(Value::LIST(LogicalType::DOUBLE, {Value::DOUBLE(population)})));
	unique_ptr<TableRef> scan;
	if (sized) {
		auto function = make_uniq<TableFunctionRef>();
		function->function = make_uniq<FunctionExpression>("gql_element_scan", std::move(arguments));
		function->alias = Identifier(alias);
		scan = std::move(function);
	} else {
		scan = ElementTable(graph.vertex, alias);
	}
	vector<unique_ptr<ParsedExpression>> filters;
	vector<GqlIdRange> ranges;
	if (layout.LabelRanges(labels, ranges)) {
		filters.push_back(IdRangeFilter(ranges, alias, graph.vertex.key_column));
	} else {
		// The bounds of the labels' IDs spare the label test on every row group outside them.
		if (layout.LabelBounds(labels, ranges)) {
			filters.push_back(IdRangeFilter(ranges, alias, graph.vertex.key_column));
		}
		for (const auto &label : StringUtil::Split(labels, ';')) {
			if (!label.empty()) {
				filters.push_back(ElementHasLabel(alias, graph.vertex, label));
			}
		}
	}
	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(scan);
	select->select_list.push_back(make_uniq<StarExpression>());
	select->where_clause = And(std::move(filters));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

static unique_ptr<ParsedExpression> Aliased(unique_ptr<ParsedExpression> expression, const string &alias) {
	expression->SetAlias(Identifier(alias));
	return expression;
}

static void AppendJoin(unique_ptr<TableRef> &root, unique_ptr<TableRef> right, JoinType type,
                       vector<unique_ptr<ParsedExpression>> conditions) {
	auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
	join->left = std::move(root);
	join->right = std::move(right);
	join->type = type;
	join->condition = And(std::move(conditions));
	root = std::move(join);
}

static Value LiteralValue(GqlLiteralType type, const string &text) {
	switch (type) {
	case GqlLiteralType::NULL_VALUE:
		return Value();
	case GqlLiteralType::BOOLEAN:
		return Value::BOOLEAN(text == "true");
	case GqlLiteralType::INTEGER:
		return GqlIntegerValue(text);
	case GqlLiteralType::DECIMAL:
		return Value(text).DefaultCastAs(LogicalType::DECIMAL(38, 18));
	case GqlLiteralType::DOUBLE:
		return Value::DOUBLE(std::stod(text));
	case GqlLiteralType::STRING:
		return Value(text);
	case GqlLiteralType::BYTE_STRING:
		return GqlByteStringValue(text);
	case GqlLiteralType::PARAMETER:
		throw InternalException("GQL parameter has no value during lowering");
	}
	throw InternalException("Unknown GQL literal program type");
}

static unique_ptr<ParsedExpression> ParameterReference(const string &name) {
	auto result = make_uniq<ParameterExpression>();
	result->IdentifierMutable() = Identifier(name);
	return std::move(result);
}

static unique_ptr<ParsedExpression> LiteralExpression(GqlLiteralType type, const string &text) {
	return type == GqlLiteralType::PARAMETER ? ParameterReference(text) : Constant(LiteralValue(type, text));
}

static string PropertyKey(uint64_t binding_index, const string &property) {
	return to_string(binding_index) + "\x1f" + property;
}

static const string GQL_LABEL_ACCESS = "\x1egql_label";

static void CollectProperties(const GqlExpressionProgram &program, RelationalPropertyMap &aliases) {
	for (idx_t node = 0; node < program.node_types.size(); node++) {
		const auto type = static_cast<GqlExpressionType>(program.node_types[node]);
		const bool is_label_fn = type == GqlExpressionType::FUNCTION &&
		                         (program.values[node] == "__gql_labels" || program.values[node] == "__gql_type");
		if (type != GqlExpressionType::PROPERTY_REFERENCE && type != GqlExpressionType::LABELED && !is_label_fn) {
			continue;
		}
		auto key = PropertyKey(program.binding_indices[node], (type == GqlExpressionType::LABELED || is_label_fn)
		                                                          ? GQL_LABEL_ACCESS
		                                                          : program.properties[node]);
		if (aliases.find(key) == aliases.end()) {
			auto alias = "gql_op_" + to_string(aliases.size());
			aliases.emplace(std::move(key), RelationalPropertyAccess {std::move(alias), "value", false, {}});
		}
	}
}

static ExpressionType ComparisonType(GqlBinaryOperator operation) {
	switch (operation) {
	case GqlBinaryOperator::EQUAL:
		return ExpressionType::COMPARE_EQUAL;
	case GqlBinaryOperator::NOT_EQUAL:
		return ExpressionType::COMPARE_NOTEQUAL;
	case GqlBinaryOperator::LESS_THAN:
		return ExpressionType::COMPARE_LESSTHAN;
	case GqlBinaryOperator::GREATER_THAN:
		return ExpressionType::COMPARE_GREATERTHAN;
	case GqlBinaryOperator::LESS_THAN_OR_EQUAL:
		return ExpressionType::COMPARE_LESSTHANOREQUALTO;
	case GqlBinaryOperator::GREATER_THAN_OR_EQUAL:
		return ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	case GqlBinaryOperator::MULTIPLY:
	case GqlBinaryOperator::DIVIDE:
	case GqlBinaryOperator::ADD:
	case GqlBinaryOperator::SUBTRACT:
	case GqlBinaryOperator::CONCATENATE:
	case GqlBinaryOperator::AND:
	case GqlBinaryOperator::OR:
	case GqlBinaryOperator::XOR:
		break;
	}
	throw InternalException("GQL operation is not a comparison");
}

static string ArithmeticName(GqlBinaryOperator operation) {
	switch (operation) {
	case GqlBinaryOperator::MULTIPLY:
		return "*";
	case GqlBinaryOperator::DIVIDE:
		return "/";
	case GqlBinaryOperator::ADD:
		return "+";
	case GqlBinaryOperator::SUBTRACT:
		return "-";
	default:
		break;
	}
	throw InternalException("GQL operation is not arithmetic");
}

static unique_ptr<ParsedExpression> Function(const string &name, vector<unique_ptr<ParsedExpression>> arguments) {
	return make_uniq<FunctionExpression>(Identifier(name), std::move(arguments));
}

static unique_ptr<ParsedExpression> ElementHasLabel(const string &table_alias, const string &label_column,
                                                    bool label_is_list, const string &label) {
	unique_ptr<ParsedExpression> predicate;
	if (label_is_list) {
		vector<unique_ptr<ParsedExpression>> contains_arguments;
		contains_arguments.push_back(Column(table_alias, label_column));
		contains_arguments.push_back(Constant(Value(label)));
		predicate = Function("list_contains", std::move(contains_arguments));
	} else {
		predicate = Equal(Column(table_alias, label_column), Constant(Value(label)));
	}
	vector<unique_ptr<ParsedExpression>> coalesce_arguments;
	coalesce_arguments.push_back(std::move(predicate));
	coalesce_arguments.push_back(Constant(Value(false)));
	return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE, std::move(coalesce_arguments));
}

static bool StaticHasLabel(const vector<string> &labels, const string &label) {
	for (const auto &candidate : labels) {
		if (StringUtil::CIEquals(candidate, label)) {
			return true;
		}
	}
	return false;
}

static unique_ptr<ParsedExpression> ElementHasLabel(const string &table_alias, const GqlElementTableBinding &table,
                                                    const string &label) {
	if (!table.static_labels.empty()) {
		return Constant(Value(StaticHasLabel(table.static_labels, label)));
	}
	if (table.label_column.empty()) {
		return Constant(Value(false));
	}
	return ElementHasLabel(table_alias, table.label_column, table.label_is_list, label);
}

static unique_ptr<ParsedExpression> ElementHasLabel(const RelationalPropertyAccess &access, const string &label) {
	if (!access.static_labels.empty()) {
		return Constant(Value(StaticHasLabel(access.static_labels, label)));
	}
	if (access.column_name.empty()) {
		return Constant(Value(false));
	}
	return ElementHasLabel(access.table_alias, access.column_name, access.is_list, label);
}

static void AppendStructField(vector<unique_ptr<ParsedExpression>> &fields, unique_ptr<ParsedExpression> expression,
                              const string &name) {
	expression->SetAlias(Identifier(name));
	fields.push_back(std::move(expression));
}

static unique_ptr<ParsedExpression> LowerExpression(const GqlExpressionProgram &program, idx_t &cursor,
                                                    const RelationalPropertyMap &property_aliases,
                                                    const vector<RelationalIdentityAccess> &identities,
                                                    GqlTypeId desired_type = GqlTypeId::UNKNOWN,
                                                    const GqlTableGraphBinding *graph = nullptr,
                                                    const vector<GqlPatternElementType> *binding_types = nullptr) {
	if (cursor >= program.node_types.size()) {
		throw InternalException("Truncated GQL expression program");
	}
	auto node = cursor++;
	auto expression_type = static_cast<GqlExpressionType>(program.node_types[node]);
	auto operation = program.operators[node];
	switch (expression_type) {
	case GqlExpressionType::LITERAL: {
		if (static_cast<GqlLiteralType>(operation) == GqlLiteralType::PARAMETER) {
			return ParameterReference(program.values[node]);
		}
		auto value = LiteralValue(static_cast<GqlLiteralType>(operation), program.values[node]);
		auto is_null = value.IsNull();
		auto result = Constant(std::move(value));
		if (is_null && desired_type == GqlTypeId::BYTE_STRING) {
			return make_uniq<CastExpression>(LogicalType(LogicalTypeId::BLOB), std::move(result));
		}
		return result;
	}
	case GqlExpressionType::LIST_CONSTRUCTOR:
	case GqlExpressionType::RECORD_CONSTRUCTOR:
		throw InternalException("GQL collection constructor reached relational expression lowering");
	case GqlExpressionType::VARIABLE_REFERENCE:
		if (program.binding_indices[node] >= identities.size()) {
			throw InternalException("GQL identity binding is missing");
		}
		return Column(identities[program.binding_indices[node]].table_alias,
		              identities[program.binding_indices[node]].column_name);
	case GqlExpressionType::PROPERTY_REFERENCE: {
		auto receiver = LowerExpression(program, cursor, property_aliases, identities);
		(void)receiver;
		auto key = PropertyKey(program.binding_indices[node], program.properties[node]);
		auto entry = property_aliases.find(key);
		if (entry == property_aliases.end()) {
			throw InternalException("GQL property join was not created");
		}
		if (entry->second.column_name.empty()) {
			return Constant(Value());
		}
		return Column(entry->second.table_alias, entry->second.column_name);
	}
	case GqlExpressionType::ELEMENT_ID:
		return LowerExpression(program, cursor, property_aliases, identities, GqlTypeId::UNKNOWN, graph, binding_types);
	case GqlExpressionType::FUNCTION: {
		auto name = program.values[node];
		if (name == "__gql_keys" || name == "__gql_properties") {
			auto elem_id = LowerExpression(program, cursor, property_aliases, identities, GqlTypeId::UNKNOWN, graph,
			                               binding_types);
			const auto binding_index = program.binding_indices[node];
			if (!graph || !binding_types || binding_index >= binding_types->size() ||
			    binding_index >= identities.size()) {
				throw InternalException("GQL keys()/properties() missing graph metadata");
			}
			const auto &table =
			    (*binding_types)[binding_index] == GqlPatternElementType::EDGE ? graph->edge : graph->vertex;
			const auto &alias = identities[binding_index].table_alias;
			vector<pair<string, string>> props(table.property_columns.begin(), table.property_columns.end());
			std::sort(props.begin(), props.end(),
			          [](const auto &l, const auto &r) { return StringUtil::CILessThan(l.first, r.first); });
			unique_ptr<ParsedExpression> val;
			if (name == "__gql_keys") {
				if (props.empty()) {
					val = Constant(Value::LIST(LogicalType::VARCHAR, {}));
				} else {
					vector<unique_ptr<ParsedExpression>> items;
					for (const auto &p : props) {
						auto c = make_uniq<CaseExpression>();
						CaseCheck chk;
						chk.when_expr = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL,
						                                              Column(alias, p.second));
						chk.then_expr = Constant(Value(p.first));
						c->CaseChecksMutable().push_back(std::move(chk));
						c->ElseMutable() = Constant(Value());
						items.push_back(std::move(c));
					}
					auto raw_list = Function("list_value", std::move(items));
					auto not_null = make_uniq<OperatorExpression>(
					    ExpressionType::OPERATOR_IS_NOT_NULL, make_uniq<ColumnRefExpression>(Identifier("__gql_k")));
					auto lambda = make_uniq<LambdaExpression>(vector<string> {"__gql_k"}, std::move(not_null));
					vector<unique_ptr<ParsedExpression>> fargs;
					fargs.push_back(std::move(raw_list));
					fargs.push_back(std::move(lambda));
					val = Function("list_filter", std::move(fargs));
				}
			} else {
				vector<unique_ptr<ParsedExpression>> fields;
				for (const auto &p : props) {
					auto col = Column(alias, p.second);
					col->SetAlias(Identifier(p.first));
					fields.push_back(std::move(col));
				}
				val = fields.empty() ? Constant(Value()) : Function("struct_pack", std::move(fields));
			}
			if (identities[binding_index].nullable) {
				auto c = make_uniq<CaseExpression>();
				CaseCheck chk;
				chk.when_expr = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, std::move(elem_id));
				chk.then_expr = Constant(Value());
				c->CaseChecksMutable().push_back(std::move(chk));
				c->ElseMutable() = std::move(val);
				return std::move(c);
			}
			return val;
		}
		if (name == "__gql_lambda_var") {
			if (program.child_counts[node] != 1 || cursor >= program.node_types.size()) {
				throw InternalException("Invalid GQL lambda variable reference");
			}
			auto var_name = program.values[cursor++];
			return make_uniq<ColumnRefExpression>(Identifier(var_name));
		}
		if (name == "__gql_list_filter" || name == "__gql_list_transform") {
			if (program.child_counts[node] != 3) {
				throw InternalException("Invalid GQL list lambda call");
			}
			auto list_expr = LowerExpression(program, cursor, property_aliases, identities, GqlTypeId::UNKNOWN, graph,
			                                 binding_types);
			if (cursor >= program.node_types.size()) {
				throw InternalException("Truncated GQL list lambda variable");
			}
			auto var_name = program.values[cursor++];
			auto body_expr = LowerExpression(program, cursor, property_aliases, identities, GqlTypeId::UNKNOWN, graph,
			                                 binding_types);
			auto lambda = make_uniq<LambdaExpression>(vector<string> {var_name}, std::move(body_expr));
			vector<unique_ptr<ParsedExpression>> args;
			args.push_back(std::move(list_expr));
			args.push_back(std::move(lambda));
			return Function(name == "__gql_list_filter" ? "list_filter" : "list_transform", std::move(args));
		}
		if (name == "__gql_labels" || name == "__gql_type") {
			auto elem_id = LowerExpression(program, cursor, property_aliases, identities);
			const auto binding_index = program.binding_indices[node];
			auto entry = property_aliases.find(PropertyKey(binding_index, GQL_LABEL_ACCESS));
			const bool is_labels = name == "__gql_labels";
			auto wrap_nullable = [&](unique_ptr<ParsedExpression> val) -> unique_ptr<ParsedExpression> {
				if (binding_index < identities.size() && identities[binding_index].nullable) {
					auto c = make_uniq<CaseExpression>();
					CaseCheck chk;
					chk.when_expr = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, std::move(elem_id));
					chk.then_expr = Constant(Value());
					c->CaseChecksMutable().push_back(std::move(chk));
					c->ElseMutable() = std::move(val);
					return std::move(c);
				}
				return val;
			};
			if (entry == property_aliases.end()) {
				return wrap_nullable(is_labels ? Constant(Value::LIST(LogicalType::VARCHAR, {})) : Constant(Value()));
			}
			if (!entry->second.static_labels.empty()) {
				if (is_labels) {
					vector<Value> vals;
					vals.reserve(entry->second.static_labels.size());
					for (const auto &lbl : entry->second.static_labels) {
						vals.emplace_back(lbl);
					}
					return wrap_nullable(Constant(Value::LIST(LogicalType::VARCHAR, std::move(vals))));
				}
				return wrap_nullable(Constant(Value(entry->second.static_labels[0])));
			}
			if (entry->second.column_name.empty()) {
				return wrap_nullable(is_labels ? Constant(Value::LIST(LogicalType::VARCHAR, {})) : Constant(Value()));
			}
			auto col = Column(entry->second.table_alias, entry->second.column_name);
			if (!is_labels || entry->second.is_list) {
				return col;
			}
			// Scalar semicolon-delimited label column -> split into list, empty string -> [].
			vector<unique_ptr<ParsedExpression>> split_args;
			split_args.push_back(col->Copy());
			split_args.push_back(Constant(Value(";")));
			auto c = make_uniq<CaseExpression>();
			CaseCheck null_chk;
			null_chk.when_expr = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, col->Copy());
			null_chk.then_expr = Constant(Value());
			c->CaseChecksMutable().push_back(std::move(null_chk));
			CaseCheck empty_chk;
			empty_chk.when_expr = Equal(std::move(col), Constant(Value("")));
			empty_chk.then_expr = Constant(Value::LIST(LogicalType::VARCHAR, {}));
			c->CaseChecksMutable().push_back(std::move(empty_chk));
			c->ElseMutable() = Function("string_split", std::move(split_args));
			return std::move(c);
		}
		if (name == "__gql_path_values") {
			if (program.child_counts[node] != 2 ||
			    static_cast<GqlExpressionType>(program.node_types[cursor]) != GqlExpressionType::FUNCTION ||
			    program.values[cursor] != "__gql_path") {
				throw InternalException("GQL path node values require a bound path");
			}
			auto path_cursor = cursor + 1;
			unique_ptr<ParsedExpression> values;
			for (idx_t child = 0; child < program.child_counts[cursor]; child++) {
				const auto binding = NumericCast<idx_t>(program.binding_indices[path_cursor++]);
				if (binding < identities.size() && !identities[binding].values_column.empty()) {
					values = Column(identities[binding].table_alias, identities[binding].values_column);
				}
			}
			if (!values) {
				throw NotImplementedException("GQL node values of a path other than ALL SHORTEST");
			}
			cursor = GqlExpressionEnd(program, node);
			return values;
		}
		if (name == "path_length") {
			if (program.child_counts[node] != 1 || cursor >= program.node_types.size() ||
			    static_cast<GqlExpressionType>(program.node_types[cursor]) != GqlExpressionType::FUNCTION ||
			    program.values[cursor] != "__gql_path") {
				throw InternalException("GQL PATH_LENGTH requires a bound fixed path");
			}
			auto path_root = cursor;
			auto path_cursor = path_root + 1;
			idx_t edge_count = 0;
			vector<unique_ptr<ParsedExpression>> missing_elements;
			unique_ptr<ParsedExpression> searched_length;
			for (idx_t child = 0; child < program.child_counts[path_root]; child++) {
				if (path_cursor >= program.node_types.size() || program.child_counts[path_cursor] != 0 ||
				    static_cast<GqlExpressionType>(program.node_types[path_cursor]) !=
				        GqlExpressionType::VARIABLE_REFERENCE) {
					throw InternalException("GQL fixed path contains an invalid element");
				}
				auto binding_index = NumericCast<idx_t>(program.binding_indices[path_cursor]);
				if (binding_index >= identities.size()) {
					throw InternalException("GQL fixed path binding is missing");
				}
				auto element_type = static_cast<GqlTypeId>(program.result_types[path_cursor]);
				if (element_type == GqlTypeId::EDGE && !identities[binding_index].length_column.empty()) {
					searched_length =
					    make_uniq<CastExpression>(LogicalType::BIGINT, Column(identities[binding_index].table_alias,
					                                                          identities[binding_index].length_column));
				} else if (element_type == GqlTypeId::EDGE) {
					edge_count++;
				} else if (element_type != GqlTypeId::NODE) {
					throw InternalException("GQL fixed path contains a non-element value");
				}
				missing_elements.push_back(make_uniq<OperatorExpression>(
				    ExpressionType::OPERATOR_IS_NULL,
				    Column(identities[binding_index].table_alias, identities[binding_index].column_name)));
				path_cursor++;
			}
			cursor = GqlExpressionEnd(program, path_root);
			if (missing_elements.empty()) {
				throw InternalException("GQL fixed path has no elements");
			}
			unique_ptr<ParsedExpression> missing;
			if (missing_elements.size() == 1) {
				missing = std::move(missing_elements[0]);
			} else {
				missing = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(missing_elements));
			}
			auto result = make_uniq<CaseExpression>();
			CaseCheck missing_path;
			missing_path.when_expr = std::move(missing);
			missing_path.then_expr = Constant(Value());
			result->CaseChecksMutable().push_back(std::move(missing_path));
			result->ElseMutable() = searched_length ? std::move(searched_length)
			                                        : Constant(Value::BIGINT(NumericCast<int64_t>(edge_count)));
			return std::move(result);
		}
		auto lowered_name = name == "count" && program.child_counts[node] == 0 ? "count_star" : name;
		vector<idx_t> argument_nodes;
		vector<unique_ptr<ParsedExpression>> arguments;
		for (idx_t child = 0; child < program.child_counts[node]; child++) {
			auto desired = GqlTypeId::UNKNOWN;
			if (name == "octet_length") {
				desired = GqlTypeId::BYTE_STRING;
			} else if (name == "lower" || name == "upper" || name == "trim" || name == "ltrim" || name == "rtrim" ||
			           name == "left" || name == "right" || name == "char_length" || name == "length" ||
			           name == "nfc_normalize" || name == "substr") {
				desired = child == 0 ? GqlTypeId::STRING : GqlTypeId::INTEGER;
			} else if (name == "starts_with" || name == "ends_with" || name == "contains" || name == "replace" ||
			           name == "string_split") {
				desired = GqlTypeId::STRING;
			}
			argument_nodes.push_back(cursor);
			arguments.push_back(
			    LowerExpression(program, cursor, property_aliases, identities, desired, graph, binding_types));
		}
		if (name == "coalesce") {
			return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE, std::move(arguments));
		}
		if (name == "__gql_list") {
			return Function("list_value", std::move(arguments));
		}
		if (name == "__gql_path_values") {
			throw InternalException("GQL path node values reached generic function lowering");
		}
		if (name == "__gql_element") {
			// A node or edge value holding only the listed fields, of which the first is its identity.
			vector<unique_ptr<ParsedExpression>> fields;
			for (idx_t index = 0; index + 1 < arguments.size(); index += 2) {
				// Each field is a name and an accessor, or the column that holds what the accessor read.
				AppendStructField(fields, std::move(arguments[index + 1]), program.values[argument_nodes[index]]);
			}
			const auto binding = program.binding_indices[argument_nodes[1]];
			if (binding >= identities.size()) {
				throw InternalException("GQL element binding is missing");
			}
			const bool from_column = static_cast<GqlExpressionType>(program.node_types[argument_nodes[1]]) ==
			                         GqlExpressionType::VARIABLE_REFERENCE;
			if (!identities[binding].nullable && !from_column) {
				return Function("struct_pack", std::move(fields));
			}
			auto result = make_uniq<CaseExpression>();
			CaseCheck missing;
			missing.when_expr =
			    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL,
			                                  Column(identities[binding].table_alias, identities[binding].column_name));
			missing.then_expr = Constant(Value());
			result->CaseChecksMutable().push_back(std::move(missing));
			result->ElseMutable() = Function("struct_pack", std::move(fields));
			return std::move(result);
		}
		if (name == "__gql_case") {
			auto result = make_uniq<CaseExpression>();
			idx_t index = 0;
			for (; index + 1 < arguments.size(); index += 2) {
				CaseCheck check;
				check.when_expr = std::move(arguments[index]);
				check.then_expr = std::move(arguments[index + 1]);
				result->CaseChecksMutable().push_back(std::move(check));
			}
			result->ElseMutable() = index < arguments.size() ? std::move(arguments[index]) : Constant(Value());
			return std::move(result);
		}
		if (StringUtil::StartsWith(name, "__gql_cast_")) {
			if (name == "__gql_cast_float") {
				return Function("gql_cast_float", std::move(arguments));
			}
			if (name == "__gql_cast_integer" && node + 1 < program.result_types.size()) {
				auto arg_type = static_cast<GqlTypeId>(program.result_types[node + 1]);
				if (arg_type == GqlTypeId::DOUBLE || arg_type == GqlTypeId::INTEGER) {
					vector<unique_ptr<ParsedExpression>> trunc_args;
					trunc_args.push_back(std::move(arguments[0]));
					arguments[0] = Function("trunc", std::move(trunc_args));
				}
			}
			auto type = name == "__gql_cast_integer"     ? LogicalType::BIGINT
			            : name == "__gql_cast_string"    ? LogicalType::VARCHAR
			            : name == "__gql_cast_date"      ? LogicalType::DATE
			            : name == "__gql_cast_timestamp" ? LogicalType::TIMESTAMP
			            : name == "__gql_cast_time"      ? LogicalType::TIME
			                                             : LogicalType::BOOLEAN;
			return make_uniq<CastExpression>(type, std::move(arguments[0]));
		}
		if (name == "collect_list") {
			auto non_null = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, arguments[0]->Copy());
			auto aggregate = make_uniq<FunctionExpression>("list", std::move(arguments));
			aggregate->DistinctMutable() = program.distinct[node];
			aggregate->FilterMutable() = std::move(non_null);
			vector<unique_ptr<ParsedExpression>> coalesce;
			coalesce.push_back(std::move(aggregate));
			coalesce.push_back(Function("list_value", {}));
			return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE, std::move(coalesce));
		}
		if ((lowered_name == "round" && arguments.size() == 2) ||
		    ((lowered_name == "lpad" || lowered_name == "rpad") && arguments.size() == 3)) {
			arguments[1] = make_uniq<CastExpression>(LogicalType::INTEGER, std::move(arguments[1]));
		}
		if (lowered_name == "make_date" && arguments.size() == 3) {
			for (idx_t idx = 0; idx < 3; idx++) {
				arguments[idx] = make_uniq<CastExpression>(LogicalType::INTEGER, std::move(arguments[idx]));
			}
		}
		auto result = make_uniq<FunctionExpression>(Identifier(lowered_name), std::move(arguments));
		result->DistinctMutable() = program.distinct[node];
		return std::move(result);
	}
	case GqlExpressionType::UNARY: {
		auto input =
		    LowerExpression(program, cursor, property_aliases, identities, GqlTypeId::UNKNOWN, graph, binding_types);
		auto unary = static_cast<GqlUnaryOperator>(operation);
		if (unary == GqlUnaryOperator::NOT) {
			return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, std::move(input));
		}
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(std::move(input));
		auto result = make_uniq<FunctionExpression>(unary == GqlUnaryOperator::PLUS ? "+" : "-", std::move(children));
		result->IsOperatorMutable() = true;
		return std::move(result);
	}
	case GqlExpressionType::IS_NULL: {
		if (cursor < program.node_types.size() &&
		    static_cast<GqlExpressionType>(program.node_types[cursor]) == GqlExpressionType::FUNCTION &&
		    program.values[cursor] == "__gql_path") {
			auto path_root = cursor;
			auto path_cursor = path_root + 1;
			vector<unique_ptr<ParsedExpression>> checks;
			for (idx_t child = 0; child < program.child_counts[path_root]; child++) {
				if (path_cursor < program.node_types.size() &&
				    static_cast<GqlExpressionType>(program.node_types[path_cursor]) ==
				        GqlExpressionType::VARIABLE_REFERENCE) {
					const auto binding = NumericCast<idx_t>(program.binding_indices[path_cursor]);
					if (binding < identities.size()) {
						const auto &col = !identities[binding].length_column.empty() ? identities[binding].length_column
						                                                             : identities[binding].column_name;
						checks.push_back(make_uniq<OperatorExpression>(operation ? ExpressionType::OPERATOR_IS_NOT_NULL
						                                                         : ExpressionType::OPERATOR_IS_NULL,
						                                               Column(identities[binding].table_alias, col)));
					}
				}
				path_cursor = GqlExpressionEnd(program, path_cursor);
			}
			cursor = GqlExpressionEnd(program, path_root);
			if (checks.empty()) {
				return Constant(Value::BOOLEAN(operation != 0));
			}
			if (checks.size() == 1) {
				return std::move(checks[0]);
			}
			return make_uniq<ConjunctionExpression>(
			    operation ? ExpressionType::CONJUNCTION_AND : ExpressionType::CONJUNCTION_OR, std::move(checks));
		}
		auto input = LowerExpression(program, cursor, property_aliases, identities, GqlTypeId::PROPERTY_VALUE);
		return make_uniq<OperatorExpression>(
		    operation ? ExpressionType::OPERATOR_IS_NOT_NULL : ExpressionType::OPERATOR_IS_NULL, std::move(input));
	}
	case GqlExpressionType::LABELED: {
		auto input = LowerExpression(program, cursor, property_aliases, identities);
		(void)input;
		auto entry = property_aliases.find(PropertyKey(program.binding_indices[node], GQL_LABEL_ACCESS));
		if (entry == property_aliases.end()) {
			return Constant(Value(program.operators[node] != 0));
		}
		vector<unique_ptr<ParsedExpression>> predicates;
		for (const auto &label : StringUtil::Split(program.properties[node], ';')) {
			predicates.push_back(ElementHasLabel(entry->second, label));
		}
		auto result = And(std::move(predicates));
		if (program.operators[node] != 0) {
			return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, std::move(result));
		}
		return result;
	}
	case GqlExpressionType::BINARY: {
		auto left_root = cursor;
		auto right_root = GqlExpressionEnd(program, left_root);
		auto left_type = static_cast<GqlTypeId>(program.result_types[left_root]);
		auto right_type = static_cast<GqlTypeId>(program.result_types[right_root]);
		auto left_desired = left_type == GqlTypeId::PROPERTY_VALUE ? right_type : GqlTypeId::UNKNOWN;
		auto right_desired = right_type == GqlTypeId::PROPERTY_VALUE ? left_type : GqlTypeId::UNKNOWN;
		auto left = LowerExpression(program, cursor, property_aliases, identities, left_desired, graph, binding_types);
		auto right =
		    LowerExpression(program, cursor, property_aliases, identities, right_desired, graph, binding_types);
		auto binary = static_cast<GqlBinaryOperator>(operation);
		if (binary == GqlBinaryOperator::AND || binary == GqlBinaryOperator::OR) {
			return make_uniq<ConjunctionExpression>(binary == GqlBinaryOperator::AND ? ExpressionType::CONJUNCTION_AND
			                                                                         : ExpressionType::CONJUNCTION_OR,
			                                        std::move(left), std::move(right));
		}
		if (binary == GqlBinaryOperator::XOR) {
			auto left_copy = left->Copy();
			auto right_copy = right->Copy();
			auto not_right = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, std::move(right));
			auto not_left = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, std::move(left_copy));
			auto left_branch = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(left),
			                                                    std::move(not_right));
			auto right_branch = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(not_left),
			                                                     std::move(right_copy));
			return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(left_branch),
			                                        std::move(right_branch));
		}
		if (binary == GqlBinaryOperator::MULTIPLY || binary == GqlBinaryOperator::DIVIDE ||
		    binary == GqlBinaryOperator::ADD || binary == GqlBinaryOperator::SUBTRACT) {
			vector<unique_ptr<ParsedExpression>> children;
			children.push_back(std::move(left));
			children.push_back(std::move(right));
			auto result = make_uniq<FunctionExpression>(Identifier(ArithmeticName(binary)), std::move(children));
			result->IsOperatorMutable() = true;
			return std::move(result);
		}
		if (binary == GqlBinaryOperator::CONCATENATE) {
			vector<unique_ptr<ParsedExpression>> children;
			children.push_back(std::move(left));
			children.push_back(std::move(right));
			auto result = make_uniq<FunctionExpression>("||", std::move(children));
			result->IsOperatorMutable() = true;
			return std::move(result);
		}
		return Compare(ComparisonType(binary), std::move(left), std::move(right));
	}
	}
	throw InternalException("Unknown GQL expression program node");
}

static unique_ptr<ParsedExpression> LowerExpression(const GqlExpressionProgram &program,
                                                    const RelationalPropertyMap &property_aliases,
                                                    const vector<RelationalIdentityAccess> &identities,
                                                    GqlTypeId desired_type = GqlTypeId::UNKNOWN,
                                                    const GqlTableGraphBinding *graph = nullptr,
                                                    const vector<GqlPatternElementType> *binding_types = nullptr) {
	idx_t cursor = 0;
	auto result = LowerExpression(program, cursor, property_aliases, identities, desired_type, graph, binding_types);
	if (cursor != program.node_types.size()) {
		throw InternalException("GQL expression program has trailing nodes");
	}
	return result;
}

unique_ptr<ParsedExpression> GqlLowerProjectedExpression(const GqlBoundExpression &expression,
                                                         const vector<string> &columns, const string &table_alias) {
	vector<RelationalIdentityAccess> identities;
	for (const auto &column : columns) {
		identities.push_back({table_alias, column});
	}
	return LowerExpression(GqlDeserializeExpression(GqlSerializeExpression(expression)), {}, identities);
}

static bool ContainsAggregate(const GqlExpressionProgram &program) {
	for (const auto aggregate : program.aggregate) {
		if (aggregate) {
			return true;
		}
	}
	return false;
}

static bool AllowsDuplicateElimination(const GqlExpressionProgram &program) {
	for (idx_t node = 0; node < program.node_types.size(); node++) {
		if (program.aggregate[node]) {
			const auto &name = program.values[node];
			if (name != "min" && name != "max" &&
			    !((name == "count" || name == "collect_list") && program.distinct[node])) {
				return false;
			}
			continue;
		}
		if (static_cast<GqlExpressionType>(program.node_types[node]) == GqlExpressionType::FUNCTION &&
		    !StringUtil::CIEquals(program.values[node], "coalesce") &&
		    !StringUtil::CIEquals(program.values[node], "element_id")) {
			// Fail closed for functions without a proven deterministic contract.
			return false;
		}
	}
	return true;
}

static unique_ptr<TableRef> CsrExpansionTable(const string &graph_name, const string &vertex_alias,
                                              const string &vertex_key, const string &direction,
                                              const string &edge_label, const string &edge_alias,
                                              const string &neighbor_label, idx_t estimated_rows) {
	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Constant(Value(graph_name)), "graph_name");
	AppendStructField(fields, Column(vertex_alias, vertex_key), "vertex_id");
	AppendStructField(fields, Constant(Value(direction)), "direction");
	AppendStructField(fields, Constant(Value(edge_label)), "edge_label");
	const bool estimated = estimated_rows != DConstants::INVALID_INDEX;
	if (!neighbor_label.empty() || estimated) {
		AppendStructField(fields,
		                  Constant(neighbor_label.empty() ? Value(LogicalType::VARCHAR) : Value(neighbor_label)),
		                  "neighbor_label");
	}
	if (estimated) {
		AppendStructField(fields, Constant(Value::UBIGINT(estimated_rows)), "estimated_rows");
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Function("struct_pack", std::move(fields)));
	auto result = make_uniq<TableFunctionRef>();
	result->function = make_uniq<FunctionExpression>("gql_csr_expand", std::move(arguments));
	result->alias = Identifier(edge_alias);
	return std::move(result);
}

static unique_ptr<TableRef> ElementFetchTable(const string &graph_name, const string &element_kind,
                                              unique_ptr<ParsedExpression> element_id, const string &alias,
                                              const vector<string> &columns = {}) {
	(void)graph_name;
	vector<unique_ptr<ParsedExpression>> arguments;
	if (!columns.empty()) {
		vector<unique_ptr<ParsedExpression>> schema;
		for (const auto &column : columns) {
			AppendStructField(schema, Constant(Value()), column);
		}
		vector<unique_ptr<ParsedExpression>> fields;
		AppendStructField(fields, std::move(element_id), "vertex_id");
		AppendStructField(fields, Function("struct_pack", std::move(schema)), "columns");
		arguments.push_back(Function("struct_pack", std::move(fields)));
	} else {
		arguments.push_back(std::move(element_id));
	}
	auto result = make_uniq<TableFunctionRef>();
	result->function = make_uniq<FunctionExpression>(!columns.empty()           ? "gql_vertex_fetch_projected"
	                                                 : element_kind == "vertex" ? "gql_vertex_fetch"
	                                                                            : "gql_edge_fetch",
	                                                 std::move(arguments));
	result->alias = Identifier(alias);
	return std::move(result);
}

static unique_ptr<TableRef> ReferencedFetchTable(const GqlElementTableBinding &table, const string &alias,
                                                 unique_ptr<ParsedExpression> id, const vector<string> &columns) {
	// A relational lateral join is decorrelated and executed by DuckDB in
	// batches. No SQL query, connection, or object-store request is issued per ID.
	auto base = alias + "_source";
	auto select = make_uniq<SelectNode>();
	auto fetched = table;
	fetched.relation_sql = table.referenced_fetch_sql;
	select->from_table = ElementTable(fetched, base);
	for (const auto &column : columns)
		select->select_list.push_back(Column(base, column));
	select->where_clause = Equal(Column(base, table.key_column), std::move(id));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

static unique_ptr<TableRef> CsrEdgePropertyExpansionTable(const GqlTableGraphBinding &graph, const string &graph_name,
                                                          const string &vertex_alias, const string &vertex_key,
                                                          const GqlBindingAccessPath &path, const string &edge_alias,
                                                          const string &neighbor_label,
                                                          const vector<idx_t> &keyed_sources) {
	auto csr_alias = edge_alias + "_csr";
	auto result = CsrExpansionTable(graph_name, vertex_alias, vertex_key, path.expansion_direction, path.edge_label,
	                                csr_alias, neighbor_label, path.cardinality.rows);
	if (path.fetch_edge_properties) {
		vector<unique_ptr<ParsedExpression>> conditions;
		conditions.push_back(Constant(Value(true)));
		AppendJoin(result, ElementFetchTable(graph_name, "edge", Column(csr_alias, "__gql_edge_id"), edge_alias),
		           JoinType::INNER, std::move(conditions));
		return result;
	}
	vector<unique_ptr<ParsedExpression>> conditions;
	if (graph.keyed_ids && keyed_sources.size() == 1) {
		conditions.push_back(
		    Equal(KeyedSourceKey(Column(csr_alias, "__gql_edge_id"), graph.edge.referenced_sources[keyed_sources[0]],
		                         graph.edge_key_limit),
		          Column(edge_alias, GQL_RAW_KEY)));
		AppendJoin(result, KeyedElementTable(graph.edge, keyed_sources, edge_alias), JoinType::INNER,
		           std::move(conditions));
		return result;
	}
	conditions.push_back(Equal(Column(csr_alias, "__gql_edge_id"), Column(edge_alias, graph.edge.key_column)));
	AppendJoin(result,
	           graph.edge.IsPartitionedManaged()
	               ? PartitionedElementTable(graph.edge, path.edge_label, false, edge_alias)
	               : ElementTable(graph.edge, edge_alias),
	           JoinType::INNER, std::move(conditions));
	return result;
}

static unique_ptr<TableRef> CsrPathExpansionTable(const string &graph_name, const string &vertex_alias,
                                                  const string &vertex_key, const GqlBindingAccessPath &path,
                                                  const string &edge_alias) {
	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Constant(Value(graph_name)), "graph_name");
	AppendStructField(fields, Column(vertex_alias, vertex_key), "vertex_id");
	AppendStructField(fields, Constant(Value(path.expansion_direction)), "direction");
	AppendStructField(fields, Constant(Value(path.edge_label)), "edge_label");
	AppendStructField(fields, Constant(Value::UBIGINT(path.minimum_repetitions)), "minimum_repetitions");
	AppendStructField(fields, Constant(Value::UBIGINT(path.maximum_repetitions)), "maximum_repetitions");
	AppendStructField(fields, Constant(Value(path.unbounded)), "unbounded");
	vector<unique_ptr<ParsedExpression>> search_fields;
	for (const auto &field : fields) {
		search_fields.push_back(field->Copy());
	}
	AppendStructField(search_fields, Constant(Value(LogicalType::UBIGINT)), "target_id");
	vector<unique_ptr<ParsedExpression>> search_arguments;
	search_arguments.push_back(Function("struct_pack", std::move(search_fields)));
	auto search = make_uniq<FunctionExpression>("gql_csr_shortest_expand", std::move(search_arguments));
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Function("struct_pack", std::move(fields)));
	auto result = make_uniq<TableFunctionRef>();
	result->function = make_uniq<FunctionExpression>("gql_csr_path_expand", std::move(arguments));
	result->alias = Identifier(edge_alias);
	if (path.distinct_endpoints) {
		result->alias = Identifier(edge_alias + "_trails");
		// Only endpoints are observed. From one hop on, what a trail can reach is what a walk can, since
		// a shortest walk repeats no edge, so a search replaces enumerating every trail. Trails can't.
		if (path.minimum_repetitions == 1) {
			result = make_uniq<TableFunctionRef>();
			result->function = std::move(search);
			result->alias = Identifier(edge_alias + "_trails");
		}
		auto select = make_uniq<SelectNode>();
		select->select_list.push_back(Aliased(Constant(Value::UBIGINT(0)), "__gql_edge_id"));
		for (const auto &column : {"__gql_source_id", "__gql_target_id", "__gql_type"}) {
			select->select_list.push_back(Aliased(Column(result->alias.GetIdentifierName(), column), column));
		}
		select->modifiers.push_back(make_uniq<DistinctModifier>());
		select->from_table = std::move(result);
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(select);
		return make_uniq<SubqueryRef>(std::move(statement), Identifier(edge_alias));
	}
	return std::move(result);
}

static unique_ptr<TableRef> CsrShortestExpansionTable(const string &graph_name, const string &vertex_alias,
                                                      const string &vertex_key, const GqlBindingAccessPath &path,
                                                      unique_ptr<ParsedExpression> target, const string &edge_alias) {
	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Constant(Value(graph_name)), "graph_name");
	AppendStructField(fields, Column(vertex_alias, vertex_key), "vertex_id");
	AppendStructField(fields, Constant(Value(path.expansion_direction)), "direction");
	AppendStructField(fields, Constant(Value(path.edge_label)), "edge_label");
	AppendStructField(fields, Constant(Value::UBIGINT(path.minimum_repetitions)), "minimum_repetitions");
	AppendStructField(fields, Constant(Value::UBIGINT(path.maximum_repetitions)), "maximum_repetitions");
	AppendStructField(fields, Constant(Value(path.unbounded)), "unbounded");
	AppendStructField(fields, std::move(target), "target_id");
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Function("struct_pack", std::move(fields)));
	auto result = make_uniq<TableFunctionRef>();
	result->function = make_uniq<FunctionExpression>("gql_csr_shortest_expand", std::move(arguments));
	result->alias = Identifier(edge_alias);
	return std::move(result);
}

static unique_ptr<TableRef> CsrAllShortestTable(const string &graph_name, unique_ptr<ParsedExpression> start,
                                                unique_ptr<ParsedExpression> end, bool from_left,
                                                const GqlBindingAccessPath &path, bool per_step,
                                                const string &values_column, const string &edge_alias) {
	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Constant(Value(graph_name)), "graph_name");
	AppendStructField(fields, std::move(start), "vertex_id");
	AppendStructField(fields, std::move(end), "target_id");
	AppendStructField(fields, Constant(Value(path.expansion_direction)), "direction");
	AppendStructField(fields, Constant(Value(path.edge_label)), "edge_label");
	AppendStructField(fields, Constant(Value::UBIGINT(path.maximum_repetitions)), "maximum_repetitions");
	AppendStructField(fields, Constant(Value(path.unbounded)), "unbounded");
	AppendStructField(fields, Constant(Value(per_step)), "per_step");
	AppendStructField(fields, Constant(Value(from_left)), "from_left");
	if (!values_column.empty()) {
		vector<unique_ptr<ParsedExpression>> schema;
		AppendStructField(schema, Constant(Value()), values_column);
		AppendStructField(fields, Function("struct_pack", std::move(schema)), "values");
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Function("struct_pack", std::move(fields)));
	auto result = make_uniq<TableFunctionRef>();
	result->function = make_uniq<FunctionExpression>("gql_csr_all_shortest", std::move(arguments));
	result->alias = Identifier(edge_alias);
	return std::move(result);
}

static unique_ptr<TableRef> RelationalPathExpansionTable(const GqlTableGraphBinding &graph, const string &vertex_alias,
                                                         const string &vertex_key, const GqlBindingAccessPath &path,
                                                         const string &edge_alias) {
	if (path.unbounded || path.minimum_repetitions == 0 || path.minimum_repetitions > path.maximum_repetitions) {
		throw InternalException("Invalid bounded relational path expansion");
	}
	const bool outgoing = path.expansion_direction == "out";
	const auto &start_column = outgoing ? graph.edge_source_column : graph.edge_target_column;
	const auto &end_column = outgoing ? graph.edge_target_column : graph.edge_source_column;

	vector<unique_ptr<QueryNode>> branches;
	for (idx_t depth = path.minimum_repetitions; depth <= path.maximum_repetitions; depth++) {
		auto select = make_uniq<SelectNode>();
		unique_ptr<TableRef> from;
		vector<unique_ptr<ParsedExpression>> filters;
		vector<string> aliases;
		for (idx_t hop = 0; hop < depth; hop++) {
			auto alias = "gql_path_edge_" + to_string(hop);
			auto edge_ref = graph.edge.IsPartitionedManaged()
			                    ? PartitionedElementTable(graph.edge, path.edge_label, false, alias,
			                                              {graph.edge.key_column, start_column, end_column})
			                    : ElementTable(graph.edge, alias);
			if (!from) {
				from = std::move(edge_ref);
				filters.push_back(Equal(Column(alias, start_column), Column(vertex_alias, vertex_key)));
			} else {
				vector<unique_ptr<ParsedExpression>> conditions;
				conditions.push_back(Equal(Column(aliases.back(), end_column), Column(alias, start_column)));
				AppendJoin(from, std::move(edge_ref), JoinType::INNER, std::move(conditions));
			}
			if (!graph.edge.IsPartitionedManaged()) {
				filters.push_back(ElementHasLabel(alias, graph.edge, path.edge_label));
			}
			for (const auto &prior_alias : aliases) {
				filters.push_back(
				    NotEqual(Column(alias, graph.edge.key_column), Column(prior_alias, graph.edge.key_column)));
			}
			aliases.push_back(std::move(alias));
		}
		select->from_table = std::move(from);
		select->where_clause = And(std::move(filters));
		const auto &last_alias = aliases.back();
		select->select_list.push_back(Aliased(Column(last_alias, graph.edge.key_column), "__gql_edge_id"));
		select->select_list.push_back(
		    Aliased(outgoing ? Column(vertex_alias, vertex_key) : Column(last_alias, end_column), "__gql_source_id"));
		select->select_list.push_back(
		    Aliased(outgoing ? Column(last_alias, end_column) : Column(vertex_alias, vertex_key), "__gql_target_id"));
		select->select_list.push_back(Aliased(Constant(Value(path.edge_label)), "__gql_type"));
		select->select_list.push_back(Aliased(Constant(Value::UBIGINT(depth)), "__gql_length"));
		branches.push_back(std::move(select));
	}

	unique_ptr<QueryNode> root;
	if (branches.size() == 1) {
		root = std::move(branches[0]);
	} else {
		auto union_node = make_uniq<SetOperationNode>();
		union_node->setop_type = SetOperationType::UNION;
		union_node->setop_all = true;
		for (auto &branch : branches) {
			union_node->children.push_back(std::move(branch));
		}
		root = std::move(union_node);
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(root);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(edge_alias));
}

// Lowers a multi-hop bounded relational path expansion using top-level MATERIALIZED hop CTEs
// anchored on a materialized seed CTE, avoiding LATERAL (UNION ALL) decorrelation blowups.
static unique_ptr<TableRef>
RelationalPathExpansionFromSeedCte(const GqlTableGraphBinding &graph, const string &seed_cte, const string &seed_col,
                                   const GqlBindingAccessPath &path, const string &edge_alias, idx_t cte_tag,
                                   vector<pair<string, unique_ptr<CommonTableExpressionInfo>>> &top_ctes) {
	if (path.unbounded || path.minimum_repetitions == 0 || path.minimum_repetitions > path.maximum_repetitions) {
		throw InternalException("Invalid bounded relational path expansion");
	}
	const bool outgoing = path.expansion_direction == "out";
	const auto &start_column = outgoing ? graph.edge_source_column : graph.edge_target_column;
	const auto &end_column = outgoing ? graph.edge_target_column : graph.edge_source_column;

	const string seed_ids_name = "__gql_rp_seed_" + to_string(cte_tag);
	{
		auto seed_select = make_uniq<SelectNode>();
		seed_select->from_table = NamedTable(seed_cte, "__gql_s");
		seed_select->select_list.push_back(Aliased(Column("__gql_s", seed_col), "__gql_seed"));
		seed_select->where_clause =
		    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, Column("__gql_s", seed_col));
		seed_select->modifiers.push_back(make_uniq<DistinctModifier>());
		auto cte = make_uniq<CommonTableExpressionInfo>();
		cte->query_node = std::move(seed_select);
		cte->materialized = CTEMaterialize::CTE_MATERIALIZE_ALWAYS;
		top_ctes.emplace_back(seed_ids_name, std::move(cte));
	}

	vector<string> hop_cte_names;
	hop_cte_names.reserve(path.maximum_repetitions);
	for (idx_t hop = 1; hop <= path.maximum_repetitions; hop++) {
		const string hop_name = "__gql_rp_h" + to_string(hop) + "_" + to_string(cte_tag);
		auto hop_select = make_uniq<SelectNode>();
		auto edge_ref = graph.edge.IsPartitionedManaged()
		                    ? PartitionedElementTable(graph.edge, path.edge_label, false, "__gql_e",
		                                              {graph.edge.key_column, start_column, end_column})
		                    : ElementTable(graph.edge, "__gql_e");
		unique_ptr<TableRef> from;
		vector<unique_ptr<ParsedExpression>> join_conditions;
		if (hop == 1) {
			from = NamedTable(seed_ids_name, "__gql_prev");
			join_conditions.push_back(Equal(Column("__gql_e", start_column), Column("__gql_prev", "__gql_seed")));
		} else {
			from = NamedTable(hop_cte_names.back(), "__gql_prev");
			join_conditions.push_back(Equal(Column("__gql_e", start_column), Column("__gql_prev", "__gql_end")));
			for (idx_t prior = 0; prior + 1 < hop; prior++) {
				join_conditions.push_back(NotEqual(Column("__gql_e", graph.edge.key_column),
				                                   Column("__gql_prev", "__gql_e" + to_string(prior))));
			}
		}
		AppendJoin(from, std::move(edge_ref), JoinType::INNER, std::move(join_conditions));
		hop_select->from_table = std::move(from);
		if (!graph.edge.IsPartitionedManaged()) {
			hop_select->where_clause = ElementHasLabel("__gql_e", graph.edge, path.edge_label);
		}
		hop_select->select_list.push_back(Aliased(Column("__gql_prev", "__gql_seed"), "__gql_seed"));
		for (idx_t prior = 0; prior + 1 < hop; prior++) {
			const string col = "__gql_e" + to_string(prior);
			hop_select->select_list.push_back(Aliased(Column("__gql_prev", col), col));
		}
		hop_select->select_list.push_back(
		    Aliased(Column("__gql_e", graph.edge.key_column), "__gql_e" + to_string(hop - 1)));
		hop_select->select_list.push_back(Aliased(Column("__gql_e", end_column), "__gql_end"));

		auto cte = make_uniq<CommonTableExpressionInfo>();
		cte->query_node = std::move(hop_select);
		cte->materialized = CTEMaterialize::CTE_MATERIALIZE_ALWAYS;
		top_ctes.emplace_back(hop_name, std::move(cte));
		hop_cte_names.push_back(hop_name);
	}

	vector<unique_ptr<QueryNode>> branches;
	for (idx_t depth = path.minimum_repetitions; depth <= path.maximum_repetitions; depth++) {
		const string &hop_name = hop_cte_names[depth - 1];
		auto select = make_uniq<SelectNode>();
		select->from_table = NamedTable(hop_name, "__gql_h");
		select->select_list.push_back(Aliased(Column("__gql_h", "__gql_e" + to_string(depth - 1)), "__gql_edge_id"));
		select->select_list.push_back(
		    Aliased(Column("__gql_h", outgoing ? "__gql_seed" : "__gql_end"), "__gql_source_id"));
		select->select_list.push_back(
		    Aliased(Column("__gql_h", outgoing ? "__gql_end" : "__gql_seed"), "__gql_target_id"));
		select->select_list.push_back(Aliased(Constant(Value(path.edge_label)), "__gql_type"));
		select->select_list.push_back(Aliased(Constant(Value::UBIGINT(depth)), "__gql_length"));
		branches.push_back(std::move(select));
	}

	unique_ptr<QueryNode> root;
	if (branches.size() == 1) {
		root = std::move(branches[0]);
	} else {
		auto union_node = make_uniq<SetOperationNode>();
		union_node->setop_type = SetOperationType::UNION;
		union_node->setop_all = true;
		for (auto &branch : branches) {
			union_node->children.push_back(std::move(branch));
		}
		root = std::move(union_node);
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(root);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(edge_alias));
}

static unique_ptr<TableRef> CsrVerticesTable(const string &graph_name, const string &label, const string &alias) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Constant(Value(graph_name)));
	arguments.push_back(Constant(Value(label)));
	auto result = make_uniq<TableFunctionRef>();
	result->function = make_uniq<FunctionExpression>("gql_csr_vertices", std::move(arguments));
	result->alias = Identifier(alias);
	return std::move(result);
}

static unique_ptr<TableRef> LabelPostingFetchTable(const string &graph_name, const string &alias,
                                                   const GqlBindingAccessPath &path) {
	if (path.label_postings.size() != 1) {
		throw InternalException("Invalid GQL label posting fetch access path");
	}
	if (path.fetch_columns.empty()) {
		return CsrVerticesTable(graph_name, path.label_postings[0], alias);
	}
	auto posting_alias = alias + "_label_ids";
	auto fetch_alias = alias + "_label_rows";
	auto source = CsrVerticesTable(graph_name, path.label_postings[0], posting_alias);
	vector<unique_ptr<ParsedExpression>> conditions;
	conditions.push_back(Constant(Value(true)));
	AppendJoin(
	    source,
	    ElementFetchTable(graph_name, "vertex", Column(posting_alias, "__gql_id"), fetch_alias, path.fetch_columns),
	    JoinType::INNER, std::move(conditions));
	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(source);
	for (const auto &column : path.fetch_columns) {
		select->select_list.push_back(Column(fetch_alias, column));
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

// A reused plan cannot embed a parameter's value, which rules out native index scans
// and filter pushdown. This source probes the property index when the plan executes.
static unique_ptr<TableRef> ParameterIndexLookupTable(const LogicalType &value_type, const string &alias,
                                                      const GqlBindingAccessPath &path, const vector<string> &columns,
                                                      const string &label_spec = string()) {
	auto typed_columns = [](const vector<string> &names) {
		vector<unique_ptr<ParsedExpression>> schema;
		for (const auto &name : names) {
			AppendStructField(schema, Constant(Value()), name);
		}
		return Function("struct_pack", std::move(schema));
	};
	// DuckDB cannot prepare a parameter inside table function arguments, so it is
	// read in a one-row subquery and reaches the function as a lateral column.
	const auto seed_alias = alias + "_parameter";
	const auto lookup_alias = alias + "_lookup";
	auto seed = make_uniq<SelectNode>();
	seed->from_table = make_uniq<EmptyTableRef>();
	seed->select_list.push_back(
	    Aliased(make_uniq<CastExpression>(value_type, ParameterReference(path.literal_value)), "value"));
	auto seed_statement = make_uniq<SelectStatement>();
	seed_statement->node = std::move(seed);
	unique_ptr<TableRef> source = make_uniq<SubqueryRef>(std::move(seed_statement), Identifier(seed_alias));

	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Column(seed_alias, "value"), "value");
	AppendStructField(fields, typed_columns({path.property_column}), "index");
	AppendStructField(fields, typed_columns(columns), "columns");
	if (!label_spec.empty()) {
		AppendStructField(fields, typed_columns({label_spec}), "labels");
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(Function("struct_pack", std::move(fields)));
	auto lookup = make_uniq<TableFunctionRef>();
	lookup->function = make_uniq<FunctionExpression>("gql_vertex_lookup", std::move(arguments));
	lookup->alias = Identifier(lookup_alias);
	vector<unique_ptr<ParsedExpression>> conditions;
	conditions.push_back(Constant(Value(true)));
	AppendJoin(source, std::move(lookup), JoinType::INNER, std::move(conditions));

	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(source);
	for (const auto &column : columns) {
		select->select_list.push_back(Aliased(Column(lookup_alias, column), column));
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

static unique_ptr<TableRef> PropertyIndexTable(const GqlElementTableBinding &table, const string &alias,
                                               const GqlBindingAccessPath &path, idx_t stage_index, idx_t binding_index,
                                               const string &label_spec = string(),
                                               const vector<string> &required_columns = {},
                                               bool materialize_fence = true) {
	auto base_alias = "gql_property_index_base_" + to_string(stage_index) + "_" + to_string(binding_index);
	auto candidates = make_uniq<SelectNode>();
	candidates->from_table = table.IsPartitionedManaged()
	                             ? PartitionedElementTable(table, label_spec, true, base_alias, required_columns)
	                             : ElementTable(table, base_alias);
	candidates->select_list.push_back(make_uniq<StarExpression>());
	candidates->where_clause =
	    Equal(Column(base_alias, path.property_column), LiteralExpression(path.literal_type, path.literal_value));
	auto candidate_statement = make_uniq<SelectStatement>();
	candidate_statement->node = std::move(candidates);
	if (!materialize_fence) {
		return make_uniq<SubqueryRef>(std::move(candidate_statement), Identifier(alias));
	}

	auto cte = make_uniq<CommonTableExpressionInfo>();
	cte->query_node = std::move(candidate_statement->node);
	cte->materialized = CTEMaterialize::CTE_MATERIALIZE_ALWAYS;
	auto cte_name = "gql_property_index_candidates_" + to_string(stage_index) + "_" + to_string(binding_index);

	auto materialized = make_uniq<SelectNode>();
	materialized->cte_map.map[Identifier(cte_name)] = std::move(cte);
	materialized->from_table = NamedTable(cte_name, cte_name);
	materialized->select_list.push_back(make_uniq<StarExpression>());
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(materialized);
	return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
}

static unique_ptr<ParsedExpression> GraphElementValueAt(const GqlExpressionProgram &program, idx_t node,
                                                        const GqlTableGraphBinding &graph,
                                                        const vector<GqlPatternElementType> &binding_types,
                                                        const vector<RelationalIdentityAccess> &identities) {
	if (node >= program.node_types.size() ||
	    static_cast<GqlExpressionType>(program.node_types[node]) != GqlExpressionType::VARIABLE_REFERENCE) {
		throw NotImplementedException("GQL graph values currently require a direct element variable");
	}
	auto binding_index = NumericCast<idx_t>(program.binding_indices[node]);
	if (binding_index >= identities.size() || binding_index >= binding_types.size()) {
		throw InternalException("GQL graph-value binding is missing");
	}
	auto type = static_cast<GqlTypeId>(program.result_types[node]);
	auto expected = type == GqlTypeId::NODE   ? GqlPatternElementType::VERTEX
	                : type == GqlTypeId::EDGE ? GqlPatternElementType::EDGE
	                                          : throw InternalException("Invalid GQL graph-value type");
	if (binding_types[binding_index] != expected) {
		throw InternalException("GQL graph-value binding type is inconsistent");
	}

	const auto &table = expected == GqlPatternElementType::VERTEX ? graph.vertex : graph.edge;
	const auto &alias = identities[binding_index].table_alias;
	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Column(alias, table.key_column),
	                  expected == GqlPatternElementType::VERTEX ? "vertex_id" : "edge_id");
	if (expected == GqlPatternElementType::VERTEX) {
		unique_ptr<ParsedExpression> labels;
		if (!table.static_labels.empty()) {
			string joined;
			for (idx_t index = 0; index < table.static_labels.size(); index++) {
				if (index > 0) {
					joined += ";";
				}
				joined += table.static_labels[index];
			}
			labels = Constant(Value(joined));
		} else {
			labels = table.label_column.empty() ? Constant(Value()) : Column(alias, table.label_column);
		}
		if (!table.label_column.empty() && table.label_is_list) {
			vector<unique_ptr<ParsedExpression>> arguments;
			arguments.push_back(std::move(labels));
			arguments.push_back(Constant(Value(";")));
			labels = Function("array_to_string", std::move(arguments));
		}
		AppendStructField(fields, std::move(labels), "__gql_labels");
	} else {
		auto edge_type = !table.static_labels.empty() ? Constant(Value(table.static_labels[0]))
		                 : table.label_column.empty() ? Constant(Value())
		                                              : Column(alias, table.label_column);
		AppendStructField(fields, std::move(edge_type), "__gql_type");
		AppendStructField(fields, Column(alias, graph.edge_source_column), "__gql_source");
		AppendStructField(fields, Column(alias, graph.edge_target_column), "__gql_target");
	}
	vector<pair<string, string>> properties(table.property_columns.begin(), table.property_columns.end());
	std::sort(properties.begin(), properties.end(),
	          [](const auto &left, const auto &right) { return StringUtil::CILessThan(left.first, right.first); });
	for (const auto &property : properties) {
		AppendStructField(fields, Column(alias, property.second), property.first);
	}

	auto packed = Function("struct_pack", std::move(fields));
	if (!identities[binding_index].nullable && StringUtil::CIEquals(table.ownership, "MANAGED")) {
		return packed;
	}
	auto result = make_uniq<CaseExpression>();
	CaseCheck missing;
	missing.when_expr =
	    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, Column(alias, table.key_column));
	missing.then_expr = Constant(Value());
	result->CaseChecksMutable().push_back(std::move(missing));
	result->ElseMutable() = std::move(packed);
	return std::move(result);
}

static unique_ptr<ParsedExpression> GraphElementValue(const GqlExpressionProgram &program,
                                                      const GqlTableGraphBinding &graph,
                                                      const vector<GqlPatternElementType> &binding_types,
                                                      const vector<RelationalIdentityAccess> &identities) {
	if (program.node_types.empty()) {
		throw InternalException("GQL graph-value expression is empty");
	}
	return GraphElementValueAt(program, 0, graph, binding_types, identities);
}

static unique_ptr<ParsedExpression> GraphPathValue(const GqlExpressionProgram &program,
                                                   const GqlTableGraphBinding &graph,
                                                   const vector<GqlPatternElementType> &binding_types,
                                                   const vector<RelationalIdentityAccess> &identities) {
	for (const auto binding : program.binding_indices) {
		if (binding < identities.size() && !identities[binding].length_column.empty()) {
			throw NotImplementedException("GQL quantified path value projection; use PATH_LENGTH");
		}
	}
	if (program.node_types.empty() ||
	    static_cast<GqlExpressionType>(program.node_types[0]) != GqlExpressionType::FUNCTION ||
	    program.values[0] != "__gql_path" || program.child_counts[0] + 1 != program.node_types.size()) {
		throw NotImplementedException("GQL path values currently require a named fixed path");
	}

	vector<unique_ptr<ParsedExpression>> nodes;
	vector<unique_ptr<ParsedExpression>> edges;
	vector<unique_ptr<ParsedExpression>> missing_elements;
	for (idx_t node = 1; node < program.node_types.size(); node++) {
		if (program.child_counts[node] != 0) {
			throw InternalException("GQL fixed path contains a nested expression");
		}
		auto binding_index = NumericCast<idx_t>(program.binding_indices[node]);
		if (binding_index >= binding_types.size() || binding_index >= identities.size()) {
			throw InternalException("GQL fixed path binding is missing");
		}
		const auto &table = binding_types[binding_index] == GqlPatternElementType::EDGE ? graph.edge : graph.vertex;
		missing_elements.push_back(make_uniq<OperatorExpression>(
		    ExpressionType::OPERATOR_IS_NULL, Column(identities[binding_index].table_alias, table.key_column)));
		auto value = GraphElementValueAt(program, node, graph, binding_types, identities);
		if (binding_types[binding_index] == GqlPatternElementType::EDGE) {
			edges.push_back(std::move(value));
		} else {
			nodes.push_back(std::move(value));
		}
	}
	if (nodes.empty()) {
		throw InternalException("GQL fixed path has no nodes");
	}

	vector<unique_ptr<ParsedExpression>> fields;
	AppendStructField(fields, Function("list_value", std::move(nodes)), "nodes");
	auto edge_list =
	    edges.empty() ? Constant(Value::LIST(LogicalType::SQLNULL, {})) : Function("list_value", std::move(edges));
	AppendStructField(fields, std::move(edge_list), "edges");
	auto packed = Function("struct_pack", std::move(fields));

	unique_ptr<ParsedExpression> missing;
	if (missing_elements.size() == 1) {
		missing = std::move(missing_elements[0]);
	} else {
		missing = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(missing_elements));
	}
	auto result = make_uniq<CaseExpression>();
	CaseCheck missing_path;
	missing_path.when_expr = std::move(missing);
	missing_path.then_expr = Constant(Value());
	result->CaseChecksMutable().push_back(std::move(missing_path));
	result->ElseMutable() = std::move(packed);
	return std::move(result);
}

static void AppendProjections(SelectNode &select, const vector<GqlExpressionProgram> &projections,
                              const vector<string> &projection_names, const RelationalPropertyMap &property_aliases,
                              const vector<RelationalIdentityAccess> &identities, const GqlTableGraphBinding &graph,
                              const vector<GqlPatternElementType> &binding_types) {
	bool has_aggregate = false;
	for (const auto &projection : projections) {
		has_aggregate = has_aggregate || ContainsAggregate(projection);
	}
	GroupingSet grouping_set;
	for (idx_t index = 0; index < projections.size(); index++) {
		auto mutation_value = StringUtil::StartsWith(projection_names[index], "gql_mutation_value_");
		auto desired_type = mutation_value ? GqlTypeId::PROPERTY_VALUE : GqlTypeId::UNKNOWN;
		auto projection_type = static_cast<GqlTypeId>(projections[index].result_types[0]);
		unique_ptr<ParsedExpression> expression;
		if (projection_type == GqlTypeId::NODE || projection_type == GqlTypeId::EDGE) {
			expression = GraphElementValue(projections[index], graph, binding_types, identities);
		} else if (projection_type == GqlTypeId::PATH) {
			expression = GraphPathValue(projections[index], graph, binding_types, identities);
		} else {
			expression =
			    LowerExpression(projections[index], property_aliases, identities, desired_type, &graph, &binding_types);
		}
		if (has_aggregate && !ContainsAggregate(projections[index])) {
			auto add_key = [&](unique_ptr<ParsedExpression> key) {
				grouping_set.insert(ProjectionIndex(select.groups.group_expressions.size()));
				select.groups.group_expressions.push_back(std::move(key));
			};
			if (projections[index].values[0] == "__gql_element") {
				// Grouping by the fields and packing each group is cheaper than hashing packed values.
				const auto &packed = expression->GetExpressionClass() == ExpressionClass::CASE
				                         ? expression->Cast<CaseExpression>().Else()
				                         : *expression;
				for (const auto &field : packed.Cast<FunctionExpression>().GetArguments()) {
					auto key = field.GetExpression().Copy();
					key->ClearAlias();
					add_key(std::move(key));
				}
			} else {
				add_key(expression->Copy());
			}
		}
		expression->SetAlias(Identifier(projection_names[index]));
		select.select_list.push_back(std::move(expression));
	}
	if (!grouping_set.empty()) {
		select.groups.grouping_sets.push_back(std::move(grouping_set));
	}
}

static void AppendOrderExpression(OrderModifier &order, const RelationalResultModifiers &modifiers, idx_t index,
                                  unique_ptr<ParsedExpression> expression) {
	auto null_order = OrderByNullType::ORDER_DEFAULT;
	if (modifiers.order_nulls[index] == 1) {
		null_order = OrderByNullType::NULLS_FIRST;
	} else if (modifiers.order_nulls[index] == 2) {
		null_order = OrderByNullType::NULLS_LAST;
	}
	order.orders.emplace_back(modifiers.order_descending[index] ? OrderType::DESCENDING : OrderType::ASCENDING,
	                          null_order, std::move(expression));
}

static void AppendResultModifiers(SelectNode &select, const vector<GqlExpressionProgram> &projections,
                                  const vector<string> &projection_names, const RelationalResultModifiers &modifiers,
                                  bool normalized_property_values = true) {
	if (modifiers.distinct) {
		select.modifiers.push_back(make_uniq<DistinctModifier>());
	}
	if (!modifiers.order_indices.empty()) {
		auto order = make_uniq<OrderModifier>();
		for (idx_t index = 0; index < modifiers.order_indices.size(); index++) {
			auto projection_index = modifiers.order_indices[index];
			unique_ptr<ParsedExpression> column =
			    make_uniq<ColumnRefExpression>(Identifier(projection_names[projection_index]));
			auto result_type = static_cast<GqlTypeId>(projections[projection_index].result_types[0]);
			if (normalized_property_values && result_type == GqlTypeId::PROPERTY_VALUE) {
				// DuckDB VARIANT is intentionally not directly orderable. ANY graphs do
				// not provide a static property type, so use its scalar rendering as a
				// stable native sort key instead of allowing Top-N to raise an internal
				// error.
				column = make_uniq<CastExpression>(LogicalType::VARCHAR, std::move(column));
			}
			AppendOrderExpression(*order, modifiers, index, std::move(column));
		}
		select.modifiers.push_back(std::move(order));
	}
	if (modifiers.has_limit || modifiers.has_offset) {
		auto limit = make_uniq<LimitModifier>();
		if (modifiers.has_limit) {
			limit->limit = Constant(Value::UBIGINT(modifiers.limit));
		}
		if (modifiers.has_offset) {
			limit->offset = Constant(Value::UBIGINT(modifiers.offset));
		}
		select.modifiers.push_back(std::move(limit));
	}
}

static unique_ptr<TableRef> FinalizeMatchSelect(unique_ptr<SelectNode> select,
                                                const vector<GqlExpressionProgram> &projections,
                                                const vector<string> &projection_names,
                                                const RelationalResultModifiers &modifiers,
                                                bool normalized_property_values = true) {
	if (!modifiers.optional) {
		AppendResultModifiers(*select, projections, projection_names, modifiers, normalized_property_values);
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(select);
		return make_uniq<SubqueryRef>(std::move(statement));
	}
	auto match_statement = make_uniq<SelectStatement>();
	match_statement->node = std::move(select);
	unique_ptr<TableRef> from;
	{
		auto seed = make_uniq<SelectNode>();
		seed->from_table = make_uniq<EmptyTableRef>();
		seed->select_list.push_back(Aliased(Constant(Value(true)), "present"));
		auto seed_statement = make_uniq<SelectStatement>();
		seed_statement->node = std::move(seed);
		from = make_uniq<SubqueryRef>(std::move(seed_statement), "gql_optional_seed");
	}
	vector<unique_ptr<ParsedExpression>> conditions;
	conditions.push_back(Constant(Value(true)));
	AppendJoin(from, make_uniq<SubqueryRef>(std::move(match_statement), "gql_optional_result"), JoinType::LEFT,
	           std::move(conditions));
	auto optional = make_uniq<SelectNode>();
	optional->from_table = std::move(from);
	for (const auto &name : projection_names) {
		optional->select_list.push_back(Aliased(Column("gql_optional_result", name), name));
	}
	AppendResultModifiers(*optional, projections, projection_names, modifiers, normalized_property_values);
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(optional);
	return make_uniq<SubqueryRef>(std::move(statement));
}

static bool TryFindPropertyColumn(const GqlElementTableBinding &table, const string &property, string &column) {
	for (const auto &entry : table.property_columns) {
		if (StringUtil::CIEquals(entry.first, property)) {
			column = entry.second;
			return true;
		}
	}
	column.clear();
	return false;
}

static void FindPropertyColumn(const GqlElementTableBinding &table, const string &property, string &column) {
	if (!TryFindPropertyColumn(table, property, column) && table.ownership == "REFERENCED") {
		throw BinderException("Property '%s' is not mapped for referenced graph table '%s.%s.%s'", property,
		                      table.catalog_name, table.schema_name, table.table_name);
	}
}

static bool ReferencesOnlyBinding(const GqlExpressionProgram &program, idx_t binding_index) {
	for (const auto index : program.binding_indices) {
		if (index != NumericLimits<uint64_t>::Maximum() && index != binding_index) {
			return false;
		}
	}
	return true;
}

static bool ReferencesBinding(const GqlExpressionProgram &program, idx_t binding_index) {
	for (const auto index : program.binding_indices) {
		if (index == binding_index) {
			return true;
		}
	}
	return false;
}

static unique_ptr<TableRef> TableBackedNativeRecursiveMatch(const GqlTableGraphBinding &graph,
                                                            const RecursiveMatchInput &match) {
	if (match.edge_labels.size() > 1) {
		throw NotImplementedException("Table-backed native paths currently support "
		                              "at most one scalar edge label");
	}
	auto check_edge_binding_refs = [&](const GqlExpressionProgram &program) {
		if (!program.result_types.empty() && static_cast<GqlTypeId>(program.result_types[0]) == GqlTypeId::PATH) {
			throw NotImplementedException("GQL quantified path value projection; use PATH_LENGTH");
		}
		for (idx_t n = 0; n < program.binding_indices.size(); n++) {
			if (program.binding_indices[n] == match.edge_binding) {
				bool inside_path_length = false;
				for (idx_t ancestor = 0; ancestor < n; ancestor++) {
					if (static_cast<GqlExpressionType>(program.node_types[ancestor]) == GqlExpressionType::FUNCTION &&
					    program.values[ancestor] == "path_length" && GqlExpressionEnd(program, ancestor) > n) {
						inside_path_length = true;
						break;
					}
				}
				if (!inside_path_length) {
					throw BinderException("Quantified GQL edge group variables are not supported");
				}
			}
		}
	};
	for (const auto &program : match.projections) {
		check_edge_binding_refs(program);
	}
	for (const auto &program : match.predicates) {
		check_edge_binding_refs(program);
	}

	vector<RelationalIdentityAccess> identities(match.binding_count);
	for (idx_t idx = 0; idx < match.binding_count; idx++) {
		identities[idx] = {"gql_path", "depth", "depth"};
	}
	identities[match.source_binding] = {"gql_object_" + to_string(match.source_binding), graph.vertex.key_column};
	identities[match.target_binding] = {"gql_object_" + to_string(match.target_binding), graph.vertex.key_column};

	RelationalPropertyMap property_aliases;
	for (const auto &program : match.projections) {
		CollectProperties(program, property_aliases);
	}
	for (const auto &program : match.predicates) {
		CollectProperties(program, property_aliases);
	}
	for (auto &entry : property_aliases) {
		auto separator = entry.first.find('\x1f');
		if (separator == string::npos) {
			throw InternalException("Invalid GQL recursive property binding key");
		}
		auto binding_index = NumericCast<idx_t>(std::stoull(entry.first.substr(0, separator)));
		if (binding_index != match.source_binding && binding_index != match.target_binding) {
			throw NotImplementedException("Quantified GQL edge group variables are not supported");
		}
		auto property = entry.first.substr(separator + 1);
		entry.second.table_alias = identities[binding_index].table_alias;
		if (property == GQL_LABEL_ACCESS) {
			entry.second.column_name = graph.vertex.label_column;
			entry.second.is_list = graph.vertex.label_is_list;
			entry.second.static_labels = graph.vertex.static_labels;
		} else {
			FindPropertyColumn(graph.vertex, property, entry.second.column_name);
		}
	}

	// Seed native recursion from the mapped vertex table. Source-only predicates
	// are repeated here as well as above the CTE so a selective source property
	// can prevent database-wide expansion.
	const string anchor_alias = "gql_anchor_vertex";
	const auto source_label_spec = StringUtil::Join(match.source_labels, ";");
	const auto edge_label_spec = StringUtil::Join(match.edge_labels, ";");
	const auto target_label_spec = StringUtil::Join(match.target_labels, ";");
	auto anchor = make_uniq<SelectNode>();
	anchor->from_table = graph.vertex.IsPartitionedManaged()
	                         ? PartitionedElementTable(graph.vertex, source_label_spec, true, anchor_alias)
	                         : ElementTable(graph.vertex, anchor_alias);
	vector<unique_ptr<ParsedExpression>> anchor_filters;
	if (!graph.vertex.IsPartitionedManaged()) {
		for (const auto &label : match.source_labels) {
			anchor_filters.push_back(ElementHasLabel(anchor_alias, graph.vertex, label));
		}
	}
	vector<RelationalIdentityAccess> anchor_identities(match.binding_count);
	anchor_identities[match.source_binding] = {anchor_alias, graph.vertex.key_column};
	RelationalPropertyMap anchor_properties;
	for (const auto &entry : property_aliases) {
		auto separator = entry.first.find('\x1f');
		auto binding_index = NumericCast<idx_t>(std::stoull(entry.first.substr(0, separator)));
		if (binding_index != match.source_binding) {
			continue;
		}
		auto access = entry.second;
		access.table_alias = anchor_alias;
		anchor_properties.emplace(entry.first, std::move(access));
	}
	for (const auto &predicate : match.predicates) {
		if (ReferencesOnlyBinding(predicate, match.source_binding)) {
			anchor_filters.push_back(
			    LowerExpression(predicate, anchor_properties, anchor_identities, GqlTypeId::BOOLEAN));
		}
	}
	anchor->where_clause = And(std::move(anchor_filters));
	anchor->select_list.push_back(Aliased(Column(anchor_alias, graph.vertex.key_column), "start_id"));
	anchor->select_list.push_back(Aliased(Column(anchor_alias, graph.vertex.key_column), "end_id"));
	const bool managed_edge_identity = StringUtil::CIEquals(graph.edge.ownership, "MANAGED");
	const auto trail_type = managed_edge_identity ? LogicalType::UBIGINT : LogicalType::VARCHAR;
	vector<Value> empty_edges;
	anchor->select_list.push_back(Aliased(Constant(Value::LIST(trail_type, std::move(empty_edges))), "edge_ids"));
	anchor->select_list.push_back(Aliased(Constant(Value::UBIGINT(0)), "depth"));

	// Managed graph edges have canonical UBIGINT identities. Preserve that
	// compact native type in recursive trail state, while retaining VARCHAR as
	// the generic fallback for attached non-managed element tables.
	unique_ptr<TableRef> step_from = NamedTable("gql_recursive_path", "gql_path_previous");
	const string edge_alias = "gql_path_edge";
	vector<unique_ptr<ParsedExpression>> edge_conditions;
	edge_conditions.push_back(
	    Equal(Column(edge_alias, match.reverse ? graph.edge_target_column : graph.edge_source_column),
	          Column("gql_path_previous", "end_id")));
	AppendJoin(
	    step_from,
	    graph.edge.IsPartitionedManaged()
	        ? PartitionedElementTable(graph.edge, edge_label_spec, false, edge_alias,
	                                  {graph.edge.key_column, graph.edge_source_column, graph.edge_target_column})
	        : ElementTable(graph.edge, edge_alias),
	    JoinType::INNER, std::move(edge_conditions));

	unique_ptr<ParsedExpression> edge_identity;
	if (managed_edge_identity) {
		edge_identity = Column(edge_alias, graph.edge.key_column);
	} else {
		edge_identity = make_uniq<CastExpression>(LogicalType::VARCHAR, Column(edge_alias, graph.edge.key_column));
	}
	vector<unique_ptr<ParsedExpression>> contains_arguments;
	contains_arguments.push_back(Column("gql_path_previous", "edge_ids"));
	contains_arguments.push_back(edge_identity->Copy());
	vector<unique_ptr<ParsedExpression>> step_filters;
	step_filters.push_back(make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT,
	                                                     Function("list_contains", std::move(contains_arguments))));
	if (!graph.edge.IsPartitionedManaged()) {
		for (const auto &label : match.edge_labels) {
			step_filters.push_back(ElementHasLabel(edge_alias, graph.edge, label));
		}
	}

	auto step = make_uniq<SelectNode>();
	step->from_table = std::move(step_from);
	step->where_clause = And(std::move(step_filters));
	step->select_list.push_back(Aliased(Column("gql_path_previous", "start_id"), "start_id"));
	step->select_list.push_back(
	    Aliased(Column(edge_alias, match.reverse ? graph.edge_source_column : graph.edge_target_column), "end_id"));
	vector<unique_ptr<ParsedExpression>> append_arguments;
	append_arguments.push_back(Column("gql_path_previous", "edge_ids"));
	append_arguments.push_back(std::move(edge_identity));
	step->select_list.push_back(Aliased(Function("list_append", std::move(append_arguments)), "edge_ids"));
	vector<unique_ptr<ParsedExpression>> depth_arguments;
	depth_arguments.push_back(Column("gql_path_previous", "depth"));
	depth_arguments.push_back(Constant(Value::UBIGINT(1)));
	auto next_depth = Function("+", std::move(depth_arguments));
	next_depth->Cast<FunctionExpression>().IsOperatorMutable() = true;
	step->select_list.push_back(Aliased(std::move(next_depth), "depth"));

	auto recursive = make_uniq<RecursiveCTENode>();
	recursive->ctename = "gql_recursive_path";
	recursive->union_all = true;
	recursive->aliases = {"start_id", "end_id", "edge_ids", "depth"};
	recursive->left = std::move(anchor);
	recursive->right = std::move(step);
	auto recursive_statement = make_uniq<SelectStatement>();
	recursive_statement->node = std::move(recursive);
	unique_ptr<TableRef> from = make_uniq<SubqueryRef>(std::move(recursive_statement), "gql_path");

	bool source_needed_above = match.source_binding == match.target_binding;
	for (const auto &projection : match.projections) {
		source_needed_above |= ReferencesBinding(projection, match.source_binding);
	}
	for (const auto &predicate : match.predicates) {
		source_needed_above |= ReferencesBinding(predicate, match.source_binding) &&
		                       !ReferencesOnlyBinding(predicate, match.source_binding);
	}
	if (source_needed_above) {
		vector<unique_ptr<ParsedExpression>> source_conditions;
		source_conditions.push_back(Equal(Column(identities[match.source_binding].table_alias, graph.vertex.key_column),
		                                  Column("gql_path", "start_id")));
		AppendJoin(from,
		           graph.vertex.IsPartitionedManaged()
		               ? PartitionedElementTable(graph.vertex, source_label_spec, true,
		                                         identities[match.source_binding].table_alias)
		               : ElementTable(graph.vertex, identities[match.source_binding].table_alias),
		           JoinType::INNER, std::move(source_conditions));
	}
	if (match.target_binding != match.source_binding) {
		vector<unique_ptr<ParsedExpression>> target_conditions;
		target_conditions.push_back(Equal(Column(identities[match.target_binding].table_alias, graph.vertex.key_column),
		                                  Column("gql_path", "end_id")));
		AppendJoin(from,
		           graph.vertex.IsPartitionedManaged()
		               ? PartitionedElementTable(graph.vertex, target_label_spec, true,
		                                         identities[match.target_binding].table_alias)
		               : ElementTable(graph.vertex, identities[match.target_binding].table_alias),
		           JoinType::INNER, std::move(target_conditions));
	}

	vector<unique_ptr<ParsedExpression>> filters;
	if (match.minimum_repetitions > 0) {
		filters.push_back(Compare(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Column("gql_path", "depth"),
		                          Constant(Value::UBIGINT(match.minimum_repetitions))));
	}
	auto append_labels = [&](const vector<string> &labels, idx_t binding_index) {
		if (graph.vertex.IsPartitionedManaged()) {
			return;
		}
		for (const auto &label : labels) {
			filters.push_back(ElementHasLabel(identities[binding_index].table_alias, graph.vertex, label));
		}
	};
	append_labels(match.target_labels, match.target_binding);
	if (match.source_binding == match.target_binding) {
		filters.push_back(Equal(Column("gql_path", "start_id"), Column("gql_path", "end_id")));
	}
	for (const auto &predicate : match.predicates) {
		if (!ReferencesOnlyBinding(predicate, match.source_binding)) {
			filters.push_back(LowerExpression(predicate, property_aliases, identities, GqlTypeId::BOOLEAN));
		}
	}

	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(from);
	select->where_clause = And(std::move(filters));
	vector<GqlPatternElementType> binding_types(match.binding_count, GqlPatternElementType::VERTEX);
	binding_types[match.edge_binding] = GqlPatternElementType::EDGE;
	AppendProjections(*select, match.projections, match.projection_names, property_aliases, identities, graph,
	                  binding_types);
	return FinalizeMatchSelect(std::move(select), match.projections, match.projection_names, match.modifiers, false);
}

//! A relation of vertex IDs, in its column "id", that a MATCH's vertex must be among.
struct RelationalVertexSet {
	idx_t binding;
	unique_ptr<TableRef> ids;
};

static unique_ptr<TableRef> TableBackedMatch(ClientContext &context, const string &graph_name,
                                             const GqlTableGraphBinding &graph, const RelationalMatchInput &match,
                                             vector<RelationalVertexSet> vertex_sets = {});

// An unbounded path as the one-pattern MATCH it is.
static RelationalMatchInput ComposedRecursiveMatch(const RecursiveMatchInput &match) {
	RelationalMatchInput result;
	auto vertex = [](idx_t binding, const vector<string> &labels) {
		RelationalPatternElement element;
		element.type = GqlPatternElementType::VERTEX;
		element.binding_index = binding;
		element.label = StringUtil::Join(labels, ";");
		return element;
	};
	RelationalPatternElement edge;
	edge.type = GqlPatternElementType::EDGE;
	edge.binding_index = match.edge_binding;
	edge.label = match.edge_labels[0];
	edge.reverse = match.reverse;
	edge.quantified = true;
	edge.unbounded = true;
	edge.minimum_repetitions = match.minimum_repetitions;
	edge.maximum_repetitions = MaxValue<idx_t>(match.minimum_repetitions, 1);
	RelationalPattern pattern;
	pattern.elements = {vertex(match.source_binding, match.source_labels), std::move(edge),
	                    vertex(match.target_binding, match.target_labels)};
	RelationalMatchStage stage;
	stage.patterns.push_back(std::move(pattern));
	result.match_stages.push_back(std::move(stage));
	RelationalLogicalNode node;
	node.type = GqlLogicalOperatorType::MATCH;
	node.payload = 0;
	result.nodes.push_back(node);
	for (idx_t predicate = 0; predicate < match.predicates.size(); predicate++) {
		node.type = GqlLogicalOperatorType::FILTER;
		node.child = result.nodes.size() - 1;
		node.payload = predicate;
		result.nodes.push_back(node);
	}
	result.root = result.nodes.size() - 1;
	result.binding_types.assign(match.binding_count, GqlPatternElementType::VERTEX);
	result.binding_types[match.edge_binding] = GqlPatternElementType::EDGE;
	result.projections = match.projections;
	result.projection_names = match.projection_names;
	result.predicates = match.predicates;
	result.modifiers = match.modifiers;
	return result;
}

static unique_ptr<TableRef> RecursiveMatchBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	auto graph_name = GqlGetSelectedGraph(context);
	if (graph_name.empty()) {
		throw InvalidInputException("No graph selected; use SESSION SET GRAPH before MATCH");
	}
	auto match = ReadRecursiveMatchInput(input);
	GqlTableGraphBinding table_graph;
	if (!GqlTryLoadTableGraph(context, graph_name, table_graph)) {
		throw InvalidInputException("Graph '%s' has no native tables; load it with COPY GRAPH before MATCH",
		                            graph_name);
	}
	// A prepared LIVE query must capture a fresh source version on execution.
	if (table_graph.cached_reference_ids && input.binder) {
		input.binder->SetAlwaysRequireRebind();
	}
	if (table_graph.keyed_ids && match.edge_labels.size() == 1) {
		// A search walks only the topology near its start, where recursion joins the edge table every step.
		GqlSetTopologySource(context, graph_name, table_graph);
		return TableBackedMatch(context, graph_name, table_graph, ComposedRecursiveMatch(match));
	}
	return TableBackedNativeRecursiveMatch(table_graph, match);
}

static bool TryGetManagedColumnType(ClientContext &context, const GqlElementTableBinding &table, const string &column,
                                    LogicalType &result, const string &label_spec = string()) {
	if (!StringUtil::CIEquals(table.ownership, "MANAGED")) {
		return false;
	}
	if (table.IsPartitionedManaged()) {
		auto partitions = table.MatchingManagedPartitions(label_spec);
		if (partitions.empty()) {
			return false;
		}
		bool found = false;
		for (const auto *part : partitions) {
			auto &catalog = Catalog::GetCatalog(context, Identifier(part->catalog_name));
			auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(part->schema_name),
			                              Identifier(part->table_name), OnEntryNotFound::RETURN_NULL);
			if (!entry || !entry->Cast<TableCatalogEntry>().IsDuckTable()) {
				return false;
			}
			auto &native = entry->Cast<TableCatalogEntry>();
			if (!native.ColumnExists(Identifier(column))) {
				continue;
			}
			auto type = native.GetColumn(Identifier(column)).Type();
			if (found && result != type) {
				return false;
			}
			result = type;
			found = true;
		}
		return found;
	}
	if (!table.relation_sql.empty()) {
		return false;
	}
	auto &catalog = Catalog::GetCatalog(context, Identifier(table.catalog_name));
	auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(table.schema_name),
	                              Identifier(table.table_name), OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		return false;
	}
	auto &native = entry->Cast<TableCatalogEntry>();
	if (!native.IsDuckTable() || !native.ColumnExists(Identifier(column))) {
		return false;
	}
	result = native.GetColumn(Identifier(column)).Type();
	return true;
}

// Keyed IDs only: the referenced tables each binding can come from, given its labels and what its edges
// connect where it is introduced. Usually that is one table, which a query can then read by its keys.
static vector<vector<idx_t>> ResolveKeyedSources(const GqlTableGraphBinding &graph, const RelationalMatchInput &match,
                                                 const GqlAccessPathPlan &plan) {
	vector<vector<idx_t>> result(match.binding_types.size());
	if (!graph.keyed_ids) {
		return result;
	}
	for (idx_t stage_index = 0; stage_index < match.match_stages.size(); stage_index++) {
		const auto &stage = match.match_stages[stage_index];
		const auto &introduced = plan.stages[stage_index].introduced;
		vector<string> labels(match.binding_types.size());
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				labels[element.binding_index] += ";" + element.label;
			}
		}
		for (idx_t binding = 0; binding < introduced.size(); binding++) {
			if (introduced[binding]) {
				const bool is_edge = match.binding_types[binding] == GqlPatternElementType::EDGE;
				result[binding] = GqlMatchingReferencedSources(is_edge ? graph.edge : graph.vertex, labels[binding]);
			}
		}
		auto contains = [](const vector<idx_t> &sources, idx_t source) {
			return std::find(sources.begin(), sources.end(), source) != sources.end();
		};
		bool changed = true;
		while (changed) {
			changed = false;
			for (const auto &pattern : stage.patterns) {
				for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
					const auto &edge = pattern.elements[index];
					const auto left = pattern.elements[index - 1].binding_index;
					const auto right = pattern.elements[index + 1].binding_index;
					const bool one_hop = !edge.quantified && !edge.shortest;
					// An empty path says nothing of the vertex at both its ends.
					if (!one_hop && edge.minimum_repetitions == 0) {
						continue;
					}
					auto end_source = [&](idx_t source, bool is_left) {
						const auto &table = graph.edge.referenced_sources[source];
						return KeyedVertexSource(graph, is_left != edge.reverse ? table.source_table_id
						                                                        : table.target_table_id);
					};
					// The edges of a longer path may come from several tables, each fitting one end.
					if (one_hop && introduced[edge.binding_index]) {
						auto &sources = result[edge.binding_index];
						const auto before = sources.size();
						sources.erase(std::remove_if(sources.begin(), sources.end(),
						                             [&](idx_t source) {
							                             return !contains(result[left], end_source(source, true)) ||
							                                    !contains(result[right], end_source(source, false));
						                             }),
						              sources.end());
						changed |= sources.size() != before;
					}
					for (const bool is_left : {true, false}) {
						const auto vertex = is_left ? left : right;
						if (!introduced[vertex]) {
							continue;
						}
						auto &sources = result[vertex];
						const auto before = sources.size();
						sources.erase(std::remove_if(sources.begin(), sources.end(),
						                             [&](idx_t source) {
							                             for (const auto candidate : result[edge.binding_index]) {
								                             if (end_source(candidate, is_left) == source) {
									                             return false;
								                             }
							                             }
							                             return true;
						                             }),
						              sources.end());
						changed |= sources.size() != before;
					}
				}
			}
		}
	}
	return result;
}

// Answers a scanned pattern without listing the matches that differ only in a leaf.
//
// A leaf is a vertex that one edge reaches and nothing else names. Each match of the rest of the
// pattern then stands for as many matches as its vertex has such edges. A query that only counts
// matches has the leaf's edges counted per vertex once, and the matches of the remaining pattern
// joined to those counts and summed. A query that ignores duplicates only needs the vertices
// that have such an edge at all. A vertex left with one edge is a leaf in turn, carrying what was
// gathered at it, which answers a tree-shaped pattern in time linear in its edges however many
// matches it has.
//
// The leaf's labels are tested by its ID, and no edge that could be the leaf's own shares its
// MATCH, where the two would have to differ. Returns null when the query needs each match or the
// pattern has no such leaf.
static unique_ptr<TableRef> ReduceLeaves(ClientContext &context, const string &graph_name,
                                         const GqlTableGraphBinding &graph, const RelationalMatchInput &match,
                                         const GqlGraphLayout &layout, bool duplicate_insensitive) {
	const auto unbound = NumericLimits<uint64_t>::Maximum();
	const auto binding_count = match.binding_types.size();
	const bool multiplicity_column =
	    match.projections.size() == 1 && match.projection_names[0] == GQL_MULTIPLICITY_COLUMN;
	if (match.modifiers.optional || match.projections.empty()) {
		return nullptr;
	}
	// Whether the query counts matches and reads nothing else of them.
	bool counts_matches = true;
	if (multiplicity_column) {
		counts_matches = !match.modifiers.distinct && !match.modifiers.has_limit && !match.modifiers.has_offset &&
		                 match.modifiers.order_indices.empty();
	} else {
		for (const auto &program : match.projections) {
			bool counts = false;
			for (idx_t node = 0; node < program.node_types.size(); node++) {
				if (program.binding_indices[node] != unbound) {
					counts_matches = false;
				}
				if (!program.aggregate[node]) {
					continue;
				}
				if (program.values[node] != "count" || program.child_counts[node] != 0 || program.distinct[node]) {
					counts_matches = false;
				}
				counts = true;
			}
			counts_matches = counts_matches && counts;
		}
	}
	// The multiplicity column is summed by whoever asked for it, so its rows are never deduplicated.
	if (!counts_matches && (!duplicate_insensitive || multiplicity_column)) {
		return nullptr;
	}
	for (const auto &node : match.nodes) {
		if (node.type == GqlLogicalOperatorType::LEFT_APPLY || node.type == GqlLogicalOperatorType::CALL) {
			return nullptr;
		}
	}
	vector<bool> referenced(binding_count, false);
	for (const auto &programs : {&match.predicates, &match.projections}) {
		for (const auto &program : *programs) {
			for (const auto binding : program.binding_indices) {
				if (binding < binding_count) {
					referenced[binding] = true;
				}
			}
		}
	}
	//! Edges at each vertex in the pattern as written.
	vector<idx_t> degree(binding_count, 0);
	vector<string> labels(binding_count);
	for (const auto &stage : match.match_stages) {
		for (const auto &pattern : stage.patterns) {
			for (idx_t index = 0; index < pattern.elements.size(); index++) {
				const auto &element = pattern.elements[index];
				if (element.type == GqlPatternElementType::VERTEX) {
					if (!element.label.empty()) {
						auto &all = labels[element.binding_index];
						all += (all.empty() ? "" : ";") + element.label;
					}
				} else if (index > 0 && index + 1 < pattern.elements.size()) {
					degree[pattern.elements[index - 1].binding_index]++;
					degree[pattern.elements[index + 1].binding_index]++;
				}
			}
		}
	}

	// Edges of one type are different edges when their sources or their targets have labels that
	// no vertex shares, which the bounds of the labels' IDs can show.
	auto share_no_vertex = [&](idx_t left, idx_t right) {
		vector<GqlIdRange> left_ranges, right_ranges;
		if (!layout.LabelBounds(labels[left], left_ranges) || !layout.LabelBounds(labels[right], right_ranges)) {
			return false;
		}
		for (const auto &a : left_ranges) {
			for (const auto &b : right_ranges) {
				if (a.low <= b.high && b.low <= a.high) {
					return false;
				}
			}
		}
		return true;
	};
	auto may_be_another_edge = [&](idx_t stage_index, const RelationalPatternElement &edge, idx_t source,
	                               idx_t target) {
		for (const auto &pattern : match.match_stages[stage_index].patterns) {
			for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
				const auto &other = pattern.elements[index];
				if (other.binding_index == edge.binding_index || !StringUtil::CIEquals(other.label, edge.label)) {
					continue;
				}
				const auto left = pattern.elements[index - 1].binding_index;
				const auto right = pattern.elements[index + 1].binding_index;
				if (!share_no_vertex(source, other.reverse ? right : left) &&
				    !share_no_vertex(target, other.reverse ? left : right)) {
					return true;
				}
			}
		}
		return false;
	};

	struct Leaf {
		RelationalPatternElement edge;
		idx_t vertex;
		idx_t attached_to;
		bool is_source;
		//! Leaves counted at this one's vertex before it became a leaf itself.
		vector<idx_t> children;
	};
	vector<Leaf> leaves;
	//! Leaves counted at each vertex still in the pattern.
	vector<vector<idx_t>> counted_at(binding_count);
	auto stages = match.match_stages;
	for (bool changed = true; changed;) {
		changed = false;
		vector<idx_t> occurrences(binding_count, 0);
		for (const auto &stage : stages) {
			for (const auto &pattern : stage.patterns) {
				for (const auto &element : pattern.elements) {
					occurrences[element.binding_index]++;
				}
			}
		}
		for (idx_t stage_index = 0; stage_index < stages.size(); stage_index++) {
			for (auto &pattern : stages[stage_index].patterns) {
				for (const bool front : {true, false}) {
					const auto size = pattern.elements.size();
					if (size < 3) {
						break;
					}
					const auto vertex = pattern.elements[front ? 0 : size - 1];
					const auto edge = pattern.elements[front ? 1 : size - 2];
					const auto attached_to = pattern.elements[front ? 2 : size - 3].binding_index;
					vector<GqlIdRange> ranges;
					if (occurrences[vertex.binding_index] != 1 || occurrences[edge.binding_index] != 1 ||
					    referenced[vertex.binding_index] || referenced[edge.binding_index] ||
					    !layout.LabelRanges(vertex.label, ranges)) {
						continue;
					}
					// Counting the only edge of a vertex per vertex saves no join.
					if (counts_matches && degree[attached_to] < 2) {
						continue;
					}
					const bool is_source = front != edge.reverse;
					if (may_be_another_edge(stage_index, edge, is_source ? vertex.binding_index : attached_to,
					                        is_source ? attached_to : vertex.binding_index)) {
						continue;
					}
					counted_at[attached_to].push_back(leaves.size());
					leaves.push_back({edge, vertex.binding_index, attached_to, is_source,
					                  std::move(counted_at[vertex.binding_index])});
					counted_at[vertex.binding_index].clear();
					occurrences[vertex.binding_index] = occurrences[edge.binding_index] = 0;
					if (front) {
						pattern.elements.erase(pattern.elements.begin(), pattern.elements.begin() + 2);
					} else {
						pattern.elements.resize(size - 2);
					}
					changed = true;
				}
			}
		}
	}
	if (leaves.empty()) {
		return nullptr;
	}
	// A pattern cut down to a vertex its MATCH names elsewhere only adds its labels there.
	for (auto &stage : stages) {
		for (idx_t index = 0; index < stage.patterns.size();) {
			RelationalPatternElement *other = nullptr;
			if (stage.patterns[index].elements.size() == 1) {
				for (idx_t pattern = 0; pattern < stage.patterns.size() && !other; pattern++) {
					for (auto &element : stage.patterns[pattern].elements) {
						if (pattern != index &&
						    element.binding_index == stage.patterns[index].elements[0].binding_index) {
							other = &element;
							break;
						}
					}
				}
			}
			if (!other) {
				index++;
				continue;
			}
			const auto &label = stage.patterns[index].elements[0].label;
			if (!label.empty()) {
				other->label += (other->label.empty() ? "" : ";") + label;
			}
			stage.patterns.erase(stage.patterns.begin() + NumericCast<int64_t>(index));
		}
	}

	// The remaining pattern, over the bindings it still names, returning each vertex leaves were counted at.
	RelationalMatchInput rest;
	rest.root = match.root;
	rest.nodes = match.nodes;
	rest.predicates = match.predicates;
	if (!counts_matches) {
		rest.projections = match.projections;
		rest.projection_names = match.projection_names;
		rest.modifiers = match.modifiers;
	}
	vector<idx_t> renamed(binding_count, DConstants::INVALID_INDEX);
	for (auto &stage : stages) {
		for (auto &pattern : stage.patterns) {
			for (auto &element : pattern.elements) {
				auto &name = renamed[element.binding_index];
				if (name == DConstants::INVALID_INDEX) {
					name = rest.binding_types.size();
					rest.binding_types.push_back(match.binding_types[element.binding_index]);
				}
				element.binding_index = name;
			}
		}
	}
	rest.match_stages = std::move(stages);
	for (const auto &programs : {&rest.predicates, &rest.projections}) {
		for (auto &program : *programs) {
			for (auto &binding : program.binding_indices) {
				if (binding == unbound) {
					continue;
				}
				if (binding >= binding_count || renamed[binding] == DConstants::INVALID_INDEX) {
					return nullptr;
				}
				binding = renamed[binding];
			}
		}
	}
	const string rows_alias = "gql_counted_rows";
	auto leaf_alias = [](idx_t leaf) {
		return "gql_counted_" + to_string(leaf);
	};

	// How many ways each vertex continues through a leaf's edge and the leaves counted beyond it.
	auto count_leaf = [&](auto &self, idx_t index) -> unique_ptr<TableRef> {
		const auto &leaf = leaves[index];
		const auto scan_alias = "gql_counted_edge_" + to_string(index);
		vector<GqlIdRange> leaf_ranges, attached_ranges;
		layout.LabelRanges(labels[leaf.vertex], leaf_ranges);
		const bool attached_tested = layout.LabelRanges(labels[leaf.attached_to], attached_ranges);
		const auto source_ranges = leaf.is_source ? &leaf_ranges : attached_tested ? &attached_ranges : nullptr;
		const auto target_ranges = leaf.is_source ? (attached_tested ? &attached_ranges : nullptr) : &leaf_ranges;
		auto select = make_uniq<SelectNode>();
		select->from_table = TypedEdgeScan(graph, layout, scan_alias, leaf.edge.label, source_ranges,
		                                   labels[leaf.is_source ? leaf.vertex : leaf.attached_to], target_ranges,
		                                   labels[leaf.is_source ? leaf.attached_to : leaf.vertex], true);
		const auto &leaf_column = leaf.is_source ? graph.edge_source_column : graph.edge_target_column;
		const auto &attached_column = leaf.is_source ? graph.edge_target_column : graph.edge_source_column;
		unique_ptr<ParsedExpression> continuations;
		for (const auto child : leaf.children) {
			vector<unique_ptr<ParsedExpression>> conditions;
			conditions.push_back(Equal(Column(leaf_alias(child), "id"), Column(scan_alias, leaf_column)));
			AppendJoin(select->from_table, self(self, child), JoinType::INNER, std::move(conditions));
			if (!counts_matches) {
				continue;
			}
			auto factor = Column(leaf_alias(child), "matches");
			if (continuations) {
				vector<unique_ptr<ParsedExpression>> factors;
				factors.push_back(std::move(continuations));
				factors.push_back(std::move(factor));
				continuations = Function("*", std::move(factors));
			} else {
				continuations = std::move(factor);
			}
		}
		select->select_list.push_back(Aliased(Column(scan_alias, attached_column), "id"));
		if (counts_matches) {
			unique_ptr<ParsedExpression> matches;
			if (continuations) {
				vector<unique_ptr<ParsedExpression>> arguments;
				arguments.push_back(std::move(continuations));
				matches = Function("sum", std::move(arguments));
			} else {
				matches = make_uniq<CastExpression>(LogicalType::HUGEINT, Function("count_star", {}));
			}
			select->select_list.push_back(Aliased(std::move(matches), "matches"));
		}
		select->groups.group_expressions.push_back(Column(scan_alias, attached_column));
		GroupingSet grouping_set;
		grouping_set.insert(ProjectionIndex(0));
		select->groups.grouping_sets.push_back(std::move(grouping_set));
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(select);
		return make_uniq<SubqueryRef>(std::move(statement), Identifier(leaf_alias(index)));
	};
	if (!counts_matches) {
		vector<RelationalVertexSet> vertex_sets;
		for (idx_t binding = 0; binding < binding_count; binding++) {
			for (const auto leaf : counted_at[binding]) {
				vertex_sets.push_back({renamed[binding], count_leaf(count_leaf, leaf)});
			}
		}
		return TableBackedMatch(context, graph_name, graph, rest, std::move(vertex_sets));
	}
	vector<idx_t> roots;
	for (idx_t binding = 0; binding < binding_count; binding++) {
		for (const auto leaf : counted_at[binding]) {
			GqlExpressionProgram identity;
			for (const auto type : {GqlExpressionType::ELEMENT_ID, GqlExpressionType::VARIABLE_REFERENCE}) {
				identity.node_types.push_back(static_cast<uint8_t>(type));
				identity.result_types.push_back(static_cast<uint8_t>(
				    type == GqlExpressionType::ELEMENT_ID ? GqlTypeId::ELEMENT_ID : GqlTypeId::NODE));
				identity.binding_indices.push_back(renamed[binding]);
				identity.operators.push_back(0);
				identity.values.emplace_back();
				identity.properties.emplace_back();
				identity.child_counts.push_back(0);
				identity.aggregate.push_back(false);
				identity.distinct.push_back(false);
			}
			rest.projections.push_back(std::move(identity));
			rest.projection_names.push_back(leaf_alias(leaf));
			roots.push_back(leaf);
		}
	}
	auto from = TableBackedMatch(context, graph_name, graph, rest);
	from->alias = Identifier(rows_alias);
	unique_ptr<ParsedExpression> multiplicity;
	for (const auto leaf : roots) {
		vector<unique_ptr<ParsedExpression>> conditions;
		conditions.push_back(Equal(Column(rows_alias, leaf_alias(leaf)), Column(leaf_alias(leaf), "id")));
		AppendJoin(from, count_leaf(count_leaf, leaf), JoinType::INNER, std::move(conditions));
		auto factor = Column(leaf_alias(leaf), "matches");
		if (multiplicity) {
			vector<unique_ptr<ParsedExpression>> factors;
			factors.push_back(std::move(multiplicity));
			factors.push_back(std::move(factor));
			multiplicity = Function("*", std::move(factors));
		} else {
			multiplicity = std::move(factor);
		}
	}
	auto select = make_uniq<SelectNode>();
	select->from_table = std::move(from);
	if (multiplicity_column) {
		select->select_list.push_back(Aliased(std::move(multiplicity), match.projection_names[0]));
		return FinalizeMatchSelect(std::move(select), match.projections, match.projection_names, match.modifiers);
	}
	// COUNT(*) is the sum of what each row stands for, and zero over no rows.
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(std::move(multiplicity));
	vector<unique_ptr<ParsedExpression>> total;
	total.push_back(Function("sum", std::move(arguments)));
	total.push_back(Constant(Value::HUGEINT(0)));
	select->select_list.push_back(Aliased(
	    make_uniq<CastExpression>(LogicalType::BIGINT,
	                              make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE, std::move(total))),
	    "matches"));
	const string count_alias = "gql_counted";
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	auto result = make_uniq<SelectNode>();
	result->from_table = make_uniq<SubqueryRef>(std::move(statement), Identifier(count_alias));
	for (idx_t index = 0; index < match.projections.size(); index++) {
		auto program = match.projections[index];
		for (idx_t node = 0; node < program.node_types.size(); node++) {
			if (program.aggregate[node]) {
				program.node_types[node] = static_cast<uint8_t>(GqlExpressionType::VARIABLE_REFERENCE);
				program.binding_indices[node] = 0;
				program.aggregate[node] = false;
			}
		}
		result->select_list.push_back(
		    Aliased(LowerExpression(program, {}, {{count_alias, "matches"}}), match.projection_names[index]));
	}
	return FinalizeMatchSelect(std::move(result), match.projections, match.projection_names, match.modifiers);
}

static unique_ptr<TableRef> TableBackedMatch(ClientContext &context, const string &graph_name,
                                             const GqlTableGraphBinding &graph, const RelationalMatchInput &match,
                                             vector<RelationalVertexSet> vertex_sets) {
	vector<RelationalIdentityAccess> identities(match.binding_types.size());
	vector<vector<string>> vertex_fetch_columns(match.binding_types.size());
	// Whether a vertex's row is read beyond its identity; otherwise the edge suffices.
	vector<bool> vertex_row_read(match.binding_types.size(), false);
	// Whether a binding's whole graph element struct (NODE or EDGE) is projected or referenced.
	vector<bool> binding_whole_value(match.binding_types.size(), false);
	for (idx_t index = 0; index < match.binding_types.size(); index++) {
		const auto &table = match.binding_types[index] == GqlPatternElementType::EDGE ? graph.edge : graph.vertex;
		auto alias = "gql_object_" + to_string(index);
		identities[index] = {alias, table.key_column};
		if (match.binding_types[index] == GqlPatternElementType::VERTEX) {
			vertex_fetch_columns[index].push_back(table.key_column);
			if (!table.label_column.empty()) {
				vertex_fetch_columns[index].push_back(table.label_column);
			}
		}
	}

	RelationalPropertyMap property_aliases;
	for (const auto &program : match.projections) {
		CollectProperties(program, property_aliases);
	}
	for (const auto &program : match.predicates) {
		CollectProperties(program, property_aliases);
	}
	for (auto &entry : property_aliases) {
		auto separator = entry.first.find('\x1f');
		if (separator == string::npos) {
			throw InternalException("Invalid GQL property binding key");
		}
		auto binding_index = NumericCast<idx_t>(std::stoull(entry.first.substr(0, separator)));
		if (binding_index >= match.binding_types.size()) {
			throw InternalException("Invalid GQL property binding index");
		}
		auto property = entry.first.substr(separator + 1);
		const auto &table =
		    match.binding_types[binding_index] == GqlPatternElementType::EDGE ? graph.edge : graph.vertex;
		entry.second.table_alias = identities[binding_index].table_alias;
		if (property == GQL_LABEL_ACCESS) {
			entry.second.column_name = table.label_column;
			entry.second.is_list = table.label_is_list;
			entry.second.static_labels = table.static_labels;
		} else {
			FindPropertyColumn(table, property, entry.second.column_name);
		}
		if (match.binding_types[binding_index] == GqlPatternElementType::VERTEX && !entry.second.column_name.empty()) {
			vertex_fetch_columns[binding_index].push_back(entry.second.column_name);
		}
		vertex_row_read[binding_index] = true;
	}
	for (const auto &programs : {&match.projections, &match.predicates}) {
		for (const auto &program : *programs) {
			for (idx_t node = 0; node < program.node_types.size(); node++) {
				// Property/identity/label receivers name an element, but do not
				// materialize its complete value. Their columns were collected above.
				if (node > 0) {
					auto previous = static_cast<GqlExpressionType>(program.node_types[node - 1]);
					if (previous == GqlExpressionType::PROPERTY_REFERENCE ||
					    previous == GqlExpressionType::ELEMENT_ID || previous == GqlExpressionType::LABELED ||
					    (previous == GqlExpressionType::FUNCTION &&
					     (program.values[node - 1] == "__gql_labels" || program.values[node - 1] == "__gql_type"))) {
						continue;
					}
				}
				auto binding = program.binding_indices[node];
				if (binding < match.binding_types.size() &&
				    (static_cast<GqlTypeId>(program.result_types[node]) == GqlTypeId::NODE ||
				     static_cast<GqlTypeId>(program.result_types[node]) == GqlTypeId::EDGE)) {
					binding_whole_value[binding] = true;
				}
				if (binding < match.binding_types.size() &&
				    match.binding_types[binding] == GqlPatternElementType::VERTEX &&
				    static_cast<GqlTypeId>(program.result_types[node]) == GqlTypeId::NODE) {
					vertex_row_read[binding] = true;
					for (const auto &property : graph.vertex.property_columns) {
						vertex_fetch_columns[binding].push_back(property.second);
					}
				}
			}
		}
	}
	for (auto &columns : vertex_fetch_columns) {
		std::sort(columns.begin(), columns.end());
		columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
	}

	GqlAccessPathInput access_input;
	access_input.root = match.root;
	access_input.binding_types = match.binding_types;
	access_input.projections = match.projections;
	access_input.predicates = match.predicates;
	access_input.vertex_fetch_columns = std::move(vertex_fetch_columns);
	access_input.vertex_row_read = vertex_row_read;
	access_input.external_seed_bindings.assign(match.binding_types.size(), false);
	access_input.external_seed_rows.assign(match.binding_types.size(), DConstants::INVALID_INDEX);
	for (const auto &entry : match.external_seeds) {
		if (entry.first < access_input.external_seed_bindings.size()) {
			access_input.external_seed_bindings[entry.first] = true;
			access_input.external_seed_rows[entry.first] = GqlEstimateColumnSource(context, entry.second.source);
		}
	}
	// Without DISTINCT, duplicates can only go unnoticed under aggregates that ignore them.
	access_input.duplicate_insensitive = match.modifiers.distinct;
	for (const auto &program : match.projections) {
		access_input.duplicate_insensitive |= ContainsAggregate(program);
	}
	for (const auto &program : match.projections) {
		access_input.duplicate_insensitive &= AllowsDuplicateElimination(program);
	}
	for (const auto &program : match.predicates) {
		access_input.duplicate_insensitive &= AllowsDuplicateElimination(program);
	}
	for (const auto &stage : match.match_stages) {
		GqlAccessMatchStage access_stage;
		for (const auto &pattern : stage.patterns) {
			GqlAccessPattern access_pattern;
			for (const auto &element : pattern.elements) {
				access_pattern.elements.push_back({element.type, element.binding_index, element.label, element.reverse,
				                                   element.quantified, element.unbounded, element.minimum_repetitions,
				                                   element.maximum_repetitions, element.shortest >= GQL_PATH_SEARCH_ALL,
				                                   element.shortest != 0});
			}
			access_stage.patterns.push_back(std::move(access_pattern));
		}
		access_input.match_stages.push_back(std::move(access_stage));
	}
	for (const auto &node : match.nodes) {
		access_input.nodes.push_back({node.type, node.child, node.right, node.payload});
	}
	// Which vertex property each ALL SHORTEST edge reports for [n IN NODES(p) | n.property].
	vector<string> path_value_columns(match.binding_types.size());
	for (const auto &program : match.projections) {
		for (idx_t node = 0; node < program.node_types.size(); node++) {
			if (static_cast<GqlExpressionType>(program.node_types[node]) != GqlExpressionType::FUNCTION ||
			    program.values[node] != "__gql_path_values") {
				continue;
			}
			const auto path_root = node + 1;
			const auto property = program.values[GqlExpressionEnd(program, path_root)];
			for (idx_t child = path_root + 1; child < GqlExpressionEnd(program, path_root); child++) {
				const auto binding = NumericCast<idx_t>(program.binding_indices[child]);
				if (binding >= match.binding_types.size() ||
				    match.binding_types[binding] != GqlPatternElementType::EDGE) {
					continue;
				}
				string column;
				FindPropertyColumn(graph.vertex, property, column);
				if (!path_value_columns[binding].empty() && path_value_columns[binding] != column) {
					throw NotImplementedException("Node values of more than one property for a GQL path");
				}
				path_value_columns[binding] = column;
			}
		}
	}
	auto access_plan = GqlOptimizeAccessPaths(context, graph_name, graph, access_input);
	GqlPublishColumnEstimates(context, match.match_id, access_input, access_plan);
	if (access_plan.scan_layout && vertex_sets.empty()) {
		if (auto reduced = ReduceLeaves(context, graph_name, graph, match, *access_plan.scan_layout,
		                                access_input.duplicate_insensitive)) {
			return reduced;
		}
	}
	const auto keyed_sources = ResolveKeyedSources(graph, match, access_plan);
	const bool cycle_pipeline = access_plan.cycle_pipeline;
	// Where each label's vertices are, when their IDs tell: an edge endpoint in those ranges is
	// an existing vertex with those labels, which a join with the vertex table would only repeat.
	// Reading it scans both tables once per graph state, which only a pattern that scans the
	// edge table anyway should pay for.
	auto scans_typed_edges = [&]() {
		for (idx_t stage_index = 0; stage_index < match.match_stages.size(); stage_index++) {
			for (const auto &pattern : match.match_stages[stage_index].patterns) {
				for (const auto &element : pattern.elements) {
					if (element.type == GqlPatternElementType::EDGE && !element.quantified && element.shortest == 0 &&
					    !element.label.empty() && stage_index < access_plan.stages.size() &&
					    access_plan.stages[stage_index].bindings[element.binding_index].type ==
					        GqlBindingAccessPathType::TABLE_SCAN) {
						return true;
					}
				}
			}
		}
		return false;
	};
	auto layout = access_plan.scan_layout ? access_plan.scan_layout
	              : scans_typed_edges()   ? GqlTryGetGraphLayout(context, graph)
	                                      : nullptr;
	// Vertices with no source of their own; an edge's endpoint column is their identity.
	vector<bool> id_only_vertex(match.binding_types.size(), false);
	// Labels already enforced by a partitioned scan of a binding across earlier stages.
	vector<string> partition_scanned_labels(match.binding_types.size());
	auto label_spec_contains = [](const string &spec, const string &target) {
		for (const auto &part : StringUtil::Split(spec, ';')) {
			if (!part.empty() && StringUtil::CIEquals(part, target)) {
				return true;
			}
		}
		return false;
	};
	auto typed_edge = [&](const RelationalPatternElement &edge) {
		return layout && !edge.quantified && edge.shortest == 0 && !edge.label.empty() &&
		       edge.label.find(';') == string::npos;
	};
	// An edge's scan limited to the endpoints whose labels IDs decide. Each flag asks for an end to be
	// tested even without labels, as proof that the vertex exists, and returns whether it was tested.
	// DuckDB cannot estimate a correlated graph function's output and takes it for its input's size.
	// Exact sizes beside such a guess skew its choices more than uniform guesses do, so a stage
	// with one keeps DuckDB's own estimates for its scans.
	auto stage_sized = [&](idx_t stage_index) {
		for (const auto &path : access_plan.stages[stage_index].bindings) {
			if (path.type != GqlBindingAccessPathType::TABLE_SCAN &&
			    path.type != GqlBindingAccessPathType::LABEL_POSTING_FETCH &&
			    path.type != GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP) {
				return false;
			}
		}
		return true;
	};
	auto typed_edge_scan = [&](const string &alias, const RelationalPatternElement &edge, const string &left_labels,
	                           const string &right_labels, bool &left_tested, bool &right_tested, bool sized,
	                           const vector<string> &required_columns = {}) {
		vector<GqlIdRange> left_ranges, right_ranges;
		left_tested = (left_tested || !left_labels.empty()) && layout->LabelRanges(left_labels, left_ranges);
		right_tested = (right_tested || !right_labels.empty()) && layout->LabelRanges(right_labels, right_ranges);
		const auto &source_labels = edge.reverse ? right_labels : left_labels;
		const auto &target_labels = edge.reverse ? left_labels : right_labels;
		// An end whose labels IDs do not decide is still limited to the bounds of those labels.
		const bool left_bounded = !left_tested && layout->LabelBounds(left_labels, left_ranges);
		const bool right_bounded = !right_tested && layout->LabelBounds(right_labels, right_ranges);
		const bool source_exact = edge.reverse ? right_tested : left_tested;
		const bool target_exact = edge.reverse ? left_tested : right_tested;
		const auto source_ranges = source_exact || (edge.reverse ? right_bounded : left_bounded)
		                               ? (edge.reverse ? &right_ranges : &left_ranges)
		                               : nullptr;
		const auto target_ranges = target_exact || (edge.reverse ? left_bounded : right_bounded)
		                               ? (edge.reverse ? &left_ranges : &right_ranges)
		                               : nullptr;
		return TypedEdgeScan(graph, *layout, alias, edge.label, source_ranges, source_labels, target_ranges,
		                     target_labels, sized, source_exact, target_exact, required_columns);
	};

	// Apply single-binding literal checks before dependent graph expansion.
	// Native predicate pushdown cannot always cross the delim/CTE boundaries
	// introduced for lateral CSR sources. Only collect filters owned by this
	// MATCH stage; post-OPTIONAL filters must stay above LEFT_APPLY.
	vector<vector<pair<idx_t, idx_t>>> local_predicates(match.match_stages.size());
	for (const auto &node : match.nodes) {
		if (node.type != GqlLogicalOperatorType::FILTER) {
			continue;
		}
		auto child = node.child;
		while (match.nodes[child].type == GqlLogicalOperatorType::FILTER) {
			child = match.nodes[child].child;
		}
		if (match.nodes[child].type != GqlLogicalOperatorType::MATCH) {
			continue;
		}
		auto stage_id = match.nodes[child].payload;
		const auto &program = match.predicates[node.payload];
		auto collect = [&](auto &self, idx_t root) -> void {
			if (static_cast<GqlExpressionType>(program.node_types[root]) != GqlExpressionType::BINARY) {
				return;
			}
			auto operation = static_cast<GqlBinaryOperator>(program.operators[root]);
			auto left = root + 1;
			auto right = GqlExpressionEnd(program, left);
			if (operation == GqlBinaryOperator::AND) {
				self(self, left);
				self(self, right);
				return;
			}
			const bool range =
			    operation == GqlBinaryOperator::LESS_THAN || operation == GqlBinaryOperator::LESS_THAN_OR_EQUAL ||
			    operation == GqlBinaryOperator::GREATER_THAN || operation == GqlBinaryOperator::GREATER_THAN_OR_EQUAL;
			if (!range && operation != GqlBinaryOperator::EQUAL && operation != GqlBinaryOperator::NOT_EQUAL) {
				return;
			}
			auto is_property = [&](idx_t index) {
				return static_cast<GqlExpressionType>(program.node_types[index]) ==
				       GqlExpressionType::PROPERTY_REFERENCE;
			};
			auto is_literal = [&](idx_t index) {
				return static_cast<GqlExpressionType>(program.node_types[index]) == GqlExpressionType::LITERAL;
			};
			if ((is_property(left) && is_literal(right)) || (is_literal(left) && is_property(right))) {
				local_predicates[stage_id].emplace_back(node.payload, root);
			}
		};
		collect(collect, 0);
	}

	// Top-level materialized CTEs hoisted during pipeline lowering (e.g., non-lateral relational path seeds/hops).
	vector<pair<string, unique_ptr<CommonTableExpressionInfo>>> top_ctes;
	unordered_map<idx_t, pair<string, string>> materialized_seed_ctes;
	idx_t next_cte_tag = 0;

	struct StageState {
		unique_ptr<TableRef> source;
		vector<bool> introduced;
		vector<unique_ptr<ParsedExpression>> conditions;
	};
	auto build_stage = [&](idx_t stage_index, const vector<bool> &available) {
		if (stage_index >= match.match_stages.size()) {
			throw InternalException("Invalid GQL MATCH stage index");
		}
		StageState result;
		const auto &stage = match.match_stages[stage_index];
		if (stage_index >= access_plan.stages.size()) {
			throw InternalException("Missing GQL optimizer access-path stage");
		}
		const auto &stage_plan = access_plan.stages[stage_index];
		result.introduced = stage_plan.introduced;
		vector<bool> joined(match.binding_types.size(), false);
		const bool correlated_stage = std::find(available.begin(), available.end(), true) != available.end();
		// Build complete edge paths, including the closing cycle, as local
		// relations. Vertex checks preserve membership without multiplying rows.
		if (cycle_pipeline && stage_index > 0) {
			const auto &elements = stage.patterns[0].elements;
			auto cycle = make_uniq<SelectNode>();
			vector<unique_ptr<ParsedExpression>> filters;
			auto cycle_alias = "gql_closed_" + to_string(stage_index);
			// Vertices whose existence and labels an edge scan's ID ranges already established.
			vector<bool> cycle_tested(elements.size(), false);
			for (idx_t index = 1; index < elements.size(); index += 2) {
				const auto &edge = elements[index];
				auto alias = "gql_cycle_edge_" + to_string(edge.binding_index);
				auto next = index + 2 < elements.size() ? index + 2 : 1;
				auto next_alias = "gql_cycle_edge_" + to_string(elements[next].binding_index);
				auto source_column = edge.reverse ? graph.edge_target_column : graph.edge_source_column;
				auto target_column = edge.reverse ? graph.edge_source_column : graph.edge_target_column;
				auto next_source = elements[next].reverse ? graph.edge_target_column : graph.edge_source_column;
				unique_ptr<TableRef> edge_source;
				if (typed_edge(edge)) {
					bool left_tested = true, right_tested = true;
					edge_source = typed_edge_scan(alias, edge, elements[index - 1].label, elements[index + 1].label,
					                              left_tested, right_tested, stage_sized(stage_index));
					// The check below reads each vertex from the edge after it, and the last from the edge before.
					cycle_tested[index - 1] = left_tested;
					if (index + 2 == elements.size()) {
						cycle_tested[index + 1] = right_tested;
					}
				} else if (graph.edge.IsPartitionedManaged()) {
					edge_source = PartitionedElementTable(graph.edge, edge.label, false, alias,
					                                      {graph.edge.key_column, source_column, target_column});
				} else {
					edge_source = ElementTable(graph.edge, alias);
				}
				if (!cycle->from_table) {
					cycle->from_table = std::move(edge_source);
				} else {
					vector<unique_ptr<ParsedExpression>> conditions;
					conditions.push_back(Constant(Value(true)));
					AppendJoin(cycle->from_table, std::move(edge_source), JoinType::INNER, std::move(conditions));
				}
				if (!graph.edge.IsPartitionedManaged()) {
					filters.push_back(Equal(Column(alias, graph.edge.label_column), Constant(Value(edge.label))));
				}
				if (index + 2 < elements.size() || elements.front().binding_index == elements.back().binding_index) {
					filters.push_back(Equal(Column(alias, target_column), Column(next_alias, next_source)));
				} else {
					auto last_column = "vertex_" + to_string(elements.back().binding_index);
					cycle->select_list.push_back(Aliased(Column(alias, target_column), last_column));
					const auto &last_vertex = identities[elements.back().binding_index];
					if (available[elements.back().binding_index]) {
						result.conditions.push_back(Equal(Column(cycle_alias, last_column),
						                                  Column(last_vertex.table_alias, last_vertex.column_name)));
					}
				}
				for (idx_t prior = 1; prior < index; prior += 2) {
					filters.push_back(NotEqual(
					    Column(alias, graph.edge.key_column),
					    Column("gql_cycle_edge_" + to_string(elements[prior].binding_index), graph.edge.key_column)));
				}
				auto id_column = "edge_" + to_string(edge.binding_index);
				auto vertex_column = "vertex_" + to_string(elements[index - 1].binding_index);
				cycle->select_list.push_back(Aliased(Column(alias, graph.edge.key_column), id_column));
				cycle->select_list.push_back(Aliased(Column(alias, source_column), vertex_column));
				identities[edge.binding_index] = {cycle_alias, id_column};
				const auto &vertex = identities[elements[index - 1].binding_index];
				if (available[elements[index - 1].binding_index]) {
					result.conditions.push_back(
					    Equal(Column(cycle_alias, vertex_column), Column(vertex.table_alias, vertex.column_name)));
				}
			}
			for (idx_t index = 0; index < elements.size(); index += 2) {
				const auto &vertex = elements[index];
				auto edge_index = index + 1 < elements.size() ? index + 1 : index - 1;
				const auto &edge = elements[edge_index];
				auto edge_alias = "gql_cycle_edge_" + to_string(edge.binding_index);
				bool target = index + 1 == elements.size();
				auto column = target != edge.reverse ? graph.edge_target_column : graph.edge_source_column;
				if (!cycle_tested[index] && (!available[vertex.binding_index] || !vertex.label.empty())) {
					auto check_alias = "gql_cycle_check_" + to_string(index);
					vector<unique_ptr<ParsedExpression>> conditions;
					conditions.push_back(
					    Equal(Column(edge_alias, column), Column(check_alias, graph.vertex.key_column)));
					if (!graph.vertex.IsPartitionedManaged() || graph.vertex.has_dynamic_labels) {
						for (const auto &label : StringUtil::Split(vertex.label, ';')) {
							if (!label.empty()) {
								conditions.push_back(ElementHasLabel(check_alias, graph.vertex, label));
							}
						}
					}
					AppendJoin(cycle->from_table,
					           graph.vertex.IsPartitionedManaged()
					               ? PartitionedElementTable(graph.vertex, vertex.label, true, check_alias,
					                                         {graph.vertex.key_column})
					               : ElementTable(graph.vertex, check_alias),
					           JoinType::SEMI, std::move(conditions));
				}
				if (!available[vertex.binding_index]) {
					identities[vertex.binding_index] = {cycle_alias, "vertex_" + to_string(vertex.binding_index)};
				}
			}
			cycle->where_clause = And(std::move(filters));
			auto boundary = make_uniq<LimitModifier>();
			boundary->offset = Constant(Value::BIGINT(0));
			cycle->modifiers.push_back(std::move(boundary));
			auto statement = make_uniq<SelectStatement>();
			statement->node = std::move(cycle);
			result.source = make_uniq<SubqueryRef>(std::move(statement), Identifier(cycle_alias));

			return result;
		}
		// Key-only managed vertices can be checked with semi joins before edge
		// fanout. Managed keys are unique; preserve every edge row and replace
		// only vertex identity reads with the corresponding endpoint column.
		bool key_only_path = !correlated_stage && match.match_stages.size() == 1 && stage.patterns.size() == 1 &&
		                     SelectTrailStrategy(stage.patterns[0], graph, false) == TrailStrategy::ADJACENT_OVERLAP;
		for (const auto &node : match.nodes) {
			key_only_path &=
			    node.type != GqlLogicalOperatorType::LEFT_APPLY && node.type != GqlLogicalOperatorType::CALL;
		}
		for (const auto &path : stage_plan.bindings) {
			key_only_path &= path.type == GqlBindingAccessPathType::TABLE_SCAN;
		}
		for (const auto &programs : {&match.projections, &match.predicates}) {
			for (const auto &program : *programs) {
				for (idx_t node = 0; node < program.node_types.size(); node++) {
					auto binding = program.binding_indices[node];
					if (binding < match.binding_types.size() &&
					    match.binding_types[binding] == GqlPatternElementType::VERTEX &&
					    static_cast<GqlExpressionType>(program.node_types[node]) ==
					        GqlExpressionType::VARIABLE_REFERENCE) {
						key_only_path &= node > 0 && static_cast<GqlExpressionType>(program.node_types[node - 1]) ==
						                                 GqlExpressionType::ELEMENT_ID;
					}
				}
			}
		}
		if (key_only_path) {
			const auto &pattern = stage.patterns[0];
			for (idx_t index = 1; index < pattern.elements.size(); index += 2) {
				const auto &edge = pattern.elements[index];
				const auto &left = pattern.elements[index - 1];
				const auto &right = pattern.elements[index + 1];
				auto alias = identities[edge.binding_index].table_alias;
				auto source_column = edge.reverse ? graph.edge_target_column : graph.edge_source_column;
				auto target_column = edge.reverse ? graph.edge_source_column : graph.edge_target_column;
				bool left_tested = typed_edge(edge), right_tested = typed_edge(edge);
				auto source = typed_edge(edge) ? typed_edge_scan(alias, edge, left.label, right.label, left_tested,
				                                                 right_tested, stage_sized(stage_index))
				              : graph.edge.IsPartitionedManaged()
				                  ? PartitionedElementTable(graph.edge, edge.label, false, alias,
				                                            {graph.edge.key_column, source_column, target_column})
				                  : ElementTable(graph.edge, alias);
				bool joined_checks = false;
				auto check_vertex = [&](const RelationalPatternElement &vertex, const string &column, bool tested) {
					identities[vertex.binding_index] = {alias, column};
					if (tested) {
						return;
					}
					joined_checks = true;
					auto vertex_alias = "gql_check_" + to_string(vertex.binding_index);
					vector<unique_ptr<ParsedExpression>> conditions;
					conditions.push_back(Equal(Column(alias, column), Column(vertex_alias, graph.vertex.key_column)));
					if (!graph.vertex.IsPartitionedManaged()) {
						for (const auto &label : StringUtil::Split(vertex.label, ';')) {
							if (!label.empty()) {
								conditions.push_back(ElementHasLabel(vertex_alias, graph.vertex, label));
							}
						}
					}
					AppendJoin(source,
					           graph.vertex.IsPartitionedManaged()
					               ? PartitionedElementTable(graph.vertex, vertex.label, true, vertex_alias,
					                                         {graph.vertex.key_column})
					               : ElementTable(graph.vertex, vertex_alias),
					           JoinType::SEMI, std::move(conditions));
				};
				if (index == 1) {
					check_vertex(left, source_column, left_tested);
				}
				check_vertex(right, target_column, right_tested);
				// A scan that tested both ends by ID range is already the whole relation.
				if (joined_checks || !typed_edge(edge)) {
					// OFFSET 0 preserves the bag while keeping these existence checks
					// local to the edge scan instead of above a high-fanout join.
					auto checked = make_uniq<SelectNode>();
					checked->from_table = std::move(source);
					checked->select_list.push_back(make_uniq<StarExpression>());
					if (!graph.edge.IsPartitionedManaged()) {
						checked->where_clause =
						    Equal(Column(alias, graph.edge.label_column), Constant(Value(edge.label)));
					}
					auto boundary = make_uniq<LimitModifier>();
					boundary->offset = Constant(Value::BIGINT(0));
					checked->modifiers.push_back(std::move(boundary));
					auto checked_statement = make_uniq<SelectStatement>();
					checked_statement->node = std::move(checked);
					source = make_uniq<SubqueryRef>(std::move(checked_statement), Identifier(alias));
				}
				if (!result.source) {
					result.source = std::move(source);
				} else {
					vector<unique_ptr<ParsedExpression>> conditions;
					conditions.push_back(
					    Equal(Column(alias, source_column), Column(identities[left.binding_index].table_alias,
					                                               identities[left.binding_index].column_name)));
					AppendJoin(result.source, std::move(source), JoinType::INNER, std::move(conditions));
				}
				for (idx_t prior = 1; prior < index; prior += 2) {
					if (StringUtil::CIEquals(edge.label, pattern.elements[prior].label)) {
						result.conditions.push_back(
						    NotEqual(Column(alias, graph.edge.key_column),
						             Column(identities[pattern.elements[prior].binding_index].table_alias,
						                    graph.edge.key_column)));
					}
				}
			}
			return result;
		}
		vector<unique_ptr<TableRef>> components(match.binding_types.size());
		vector<idx_t> component_ids(match.binding_types.size(), DConstants::INVALID_INDEX);
		struct EndpointJoin {
			idx_t edge;
			idx_t vertex;
			string column;
		};
		vector<EndpointJoin> endpoint_joins;
		// Vertex labels in a pattern are conjunctive, so any one is a requirement
		// on every row of this edge. The label predicate itself remains in place.
		auto csr_snapshot = GqlTryGetCsrSnapshot(context, graph_name);
		// A vertex whose row is never read and whose labels the expansion can test
		// needs no source: edge endpoints of a managed graph are existing vertices.
		vector<idx_t> endpoint_edge(match.binding_types.size(), DConstants::INVALID_INDEX);
		vector<string> endpoint_labels(match.binding_types.size());
		if (csr_snapshot && GqlCsrHasVertexLabels(*csr_snapshot) &&
		    StringUtil::CIEquals(graph.vertex.ownership, "MANAGED") &&
		    StringUtil::CIEquals(graph.edge.ownership, "MANAGED")) {
			auto scheduled_before = [&](idx_t first, idx_t second) {
				const auto &order = stage_plan.source_order;
				auto first_at = std::find(order.begin(), order.end(), first);
				return first_at != order.end() && std::find(first_at, order.end(), second) != order.end();
			};
			for (const auto &pattern : stage.patterns) {
				for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
					const auto &edge = pattern.elements[index];
					const auto &edge_path = stage_plan.bindings[edge.binding_index];
					if (edge_path.type != GqlBindingAccessPathType::CSR_EXPANSION &&
					    edge_path.type != GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION) {
						continue;
					}
					const bool from_left = (edge_path.expansion_direction == "out") != edge.reverse;
					const auto &neighbor = pattern.elements[from_left ? index + 1 : index - 1];
					const auto binding = neighbor.binding_index;
					const auto &path = stage_plan.bindings[binding];
					bool candidate = binding != edge_path.expansion_vertex_binding && stage_plan.introduced[binding] &&
					                 !vertex_row_read[binding] && path.label_postings.empty() &&
					                 match.external_seeds.find(binding) == match.external_seeds.end() &&
					                 endpoint_edge[binding] == DConstants::INVALID_INDEX &&
					                 (path.type == GqlBindingAccessPathType::TABLE_SCAN ||
					                  path.type == GqlBindingAccessPathType::BATCHED_ELEMENT_FETCH) &&
					                 scheduled_before(edge.binding_index, binding);
					// Every label on this vertex must be testable by this one edge.
					vector<string> labels;
					idx_t edge_occurrences = 0;
					for (idx_t other_stage = 0; candidate && other_stage < match.match_stages.size(); other_stage++) {
						for (const auto &other : match.match_stages[other_stage].patterns) {
							for (const auto &element : other.elements) {
								edge_occurrences += element.binding_index == edge.binding_index;
								if (element.binding_index != binding || element.label.empty()) {
									continue;
								}
								candidate = candidate && other_stage == stage_index;
								auto parts = StringUtil::Split(element.label, ';');
								labels.insert(labels.end(), parts.begin(), parts.end());
							}
						}
					}
					if (!candidate || edge_occurrences != 1) {
						continue;
					}
					endpoint_edge[binding] = edge.binding_index;
					endpoint_labels[binding] = StringUtil::Join(labels, ";");
					identities[binding] = {identities[edge.binding_index].table_alias, (from_left != edge.reverse)
					                                                                       ? graph.edge_target_column
					                                                                       : graph.edge_source_column};
				}
			}
		}
		// The same holds for an edge read by table scan once vertex IDs decide labels: the scan
		// keeps the endpoints in the label's ID ranges, and every ID in them is such a vertex.
		vector<string> stage_labels(match.binding_types.size());
		vector<string> partition_labels(match.binding_types.size());
		for (const auto &pattern : stage.patterns) {
			for (const auto &element : pattern.elements) {
				if (!element.label.empty()) {
					auto &labels = partition_labels[element.binding_index];
					labels += (labels.empty() ? "" : ";") + element.label;
				}
			}
		}
		//! Elements whose scan already tests this stage's labels.
		vector<bool> typed_scan(match.binding_types.size(), false);
		if (layout) {
			for (const auto &pattern : stage.patterns) {
				for (const auto &element : pattern.elements) {
					if (element.type == GqlPatternElementType::VERTEX && !element.label.empty()) {
						auto &labels = stage_labels[element.binding_index];
						labels += (labels.empty() ? "" : ";") + element.label;
					}
				}
			}
			vector<idx_t> occurrences(match.binding_types.size(), 0);
			for (const auto &other_stage : match.match_stages) {
				for (const auto &pattern : other_stage.patterns) {
					for (const auto &element : pattern.elements) {
						occurrences[element.binding_index]++;
					}
				}
			}
			// Every label test of a vertex without a row must be one its ID can answer.
			auto ids_decide = [&](idx_t binding) {
				vector<GqlIdRange> ranges;
				if (!layout->LabelRanges(stage_labels[binding], ranges)) {
					return false;
				}
				for (const auto &other_stage : match.match_stages) {
					for (const auto &pattern : other_stage.patterns) {
						for (const auto &element : pattern.elements) {
							if (element.binding_index == binding && !layout->LabelRanges(element.label, ranges)) {
								return false;
							}
						}
					}
				}
				return true;
			};
			for (const auto &pattern : stage.patterns) {
				for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
					const auto &edge = pattern.elements[index];
					if (!typed_edge(edge) || !stage_plan.introduced[edge.binding_index] ||
					    stage_plan.bindings[edge.binding_index].type != GqlBindingAccessPathType::TABLE_SCAN) {
						continue;
					}
					typed_scan[edge.binding_index] = true;
					if (occurrences[edge.binding_index] != 1) {
						continue;
					}
					// (v)-[e]->(v): an identity read from one end would count as joined and skip the
					// test that the other end is the same vertex, so a self-loop keeps its vertex row.
					if (pattern.elements[index - 1].binding_index == pattern.elements[index + 1].binding_index) {
						continue;
					}
					for (auto side : {index - 1, index + 1}) {
						const auto binding = pattern.elements[side].binding_index;
						const auto &path = stage_plan.bindings[binding];
						// A label posting only proves what the edge's ID range proves, at a cost the planner misjudges.
						if (!stage_plan.introduced[binding] || vertex_row_read[binding] ||
						    match.external_seeds.find(binding) != match.external_seeds.end() ||
						    endpoint_edge[binding] != DConstants::INVALID_INDEX ||
						    (path.type != GqlBindingAccessPathType::TABLE_SCAN &&
						     path.type != GqlBindingAccessPathType::LABEL_POSTING_FETCH) ||
						    std::any_of(stage_plan.bindings.begin(), stage_plan.bindings.end(),
						                [&](const GqlBindingAccessPath &other) {
							                return other.expansion_vertex_binding == binding ||
							                       other.fetch_id_binding == binding;
						                }) ||
						    !ids_decide(binding)) {
							continue;
						}
						endpoint_edge[binding] = edge.binding_index;
						id_only_vertex[binding] = true;
						identities[binding] = {identities[edge.binding_index].table_alias,
						                       ((side < index) != edge.reverse) ? graph.edge_source_column
						                                                        : graph.edge_target_column};
					}
				}
			}
		}
		// An edge bound by an earlier stage already names this vertex's ID, so a scan of
		// every vertex would only find rows that a fetch can read directly.
		vector<pair<idx_t, string>> bound_edge_endpoint(match.binding_types.size(),
		                                                {DConstants::INVALID_INDEX, string()});
		if (csr_snapshot && csr_snapshot->HasVertexRowIds() &&
		    StringUtil::CIEquals(graph.vertex.ownership, "MANAGED")) {
			for (const auto &pattern : stage.patterns) {
				for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
					const auto &edge = pattern.elements[index];
					if (!available[edge.binding_index]) {
						continue;
					}
					const auto &left = pattern.elements[index - 1];
					const auto &right = pattern.elements[index + 1];
					bound_edge_endpoint[left.binding_index] = {
					    edge.binding_index, edge.reverse ? graph.edge_target_column : graph.edge_source_column};
					bound_edge_endpoint[right.binding_index] = {
					    edge.binding_index, edge.reverse ? graph.edge_source_column : graph.edge_target_column};
				}
			}
		}
		auto required_neighbor_label = [&](idx_t edge_binding, const GqlBindingAccessPath &path) {
			for (idx_t binding = 0; binding < endpoint_edge.size(); binding++) {
				if (endpoint_edge[binding] == edge_binding) {
					return endpoint_labels[binding];
				}
			}
			for (const auto &pattern : stage.patterns) {
				for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
					const auto &edge = pattern.elements[index];
					if (edge.binding_index != edge_binding) {
						continue;
					}
					const bool from_left = (path.expansion_direction == "out") != edge.reverse;
					const auto &neighbor = pattern.elements[from_left ? index + 1 : index - 1];
					if (csr_snapshot) {
						for (const auto &label : StringUtil::Split(neighbor.label, ';')) {
							if (GqlNeighborLabelIsSelective(*csr_snapshot, path.edge_label, path.expansion_direction,
							                                label)) {
								return label;
							}
						}
					}
					return string();
				}
			}
			return string();
		};
		for (const auto &pattern : stage.patterns) {
			for (idx_t index = 1; index < pattern.elements.size(); index += 2) {
				const auto &edge = pattern.elements[index];
				// ALL SHORTEST is given both endpoints, and its edge columns describe one step.
				if (edge.shortest >= GQL_PATH_SEARCH_ALL) {
					continue;
				}
				endpoint_joins.push_back({edge.binding_index, pattern.elements[index - 1].binding_index,
				                          edge.reverse ? graph.edge_target_column : graph.edge_source_column});
				endpoint_joins.push_back({edge.binding_index, pattern.elements[index + 1].binding_index,
				                          edge.reverse ? graph.edge_source_column : graph.edge_target_column});
			}
		}
		auto merge_components = [&](idx_t left, idx_t right) {
			vector<unique_ptr<ParsedExpression>> conditions;
			for (const auto &endpoint : endpoint_joins) {
				if ((component_ids[endpoint.edge] == left && component_ids[endpoint.vertex] == right) ||
				    (component_ids[endpoint.edge] == right && component_ids[endpoint.vertex] == left)) {
					conditions.push_back(
					    EdgeEndsIn(graph, identities[endpoint.edge], endpoint.column, identities[endpoint.vertex]));
				}
			}
			if (conditions.empty()) {
				conditions.push_back(Constant(Value(true)));
			}
			AppendJoin(components[left], std::move(components[right]), JoinType::INNER, std::move(conditions));
			for (auto &component : component_ids) {
				if (component == right) {
					component = left;
				}
			}
		};
		auto path_search = [&](idx_t binding) -> uint8_t {
			for (const auto &pattern : stage.patterns) {
				for (const auto &element : pattern.elements) {
					if (element.binding_index == binding && element.shortest) {
						return element.shortest;
					}
				}
			}
			return 0;
		};
		auto merge_connected_endpoints = [&]() {
			for (const auto &endpoint : endpoint_joins) {
				if (joined[endpoint.edge] && joined[endpoint.vertex] &&
				    component_ids[endpoint.edge] != component_ids[endpoint.vertex]) {
					merge_components(component_ids[endpoint.vertex], component_ids[endpoint.edge]);
				}
			}
		};
		idx_t stage_root = DConstants::INVALID_INDEX;
		for (const auto binding_index : stage_plan.source_order) {
			if (endpoint_edge[binding_index] != DConstants::INVALID_INDEX) {
				// A vertex ordered before its edge joins it once the edge has a source.
				if (joined[endpoint_edge[binding_index]]) {
					component_ids[binding_index] = component_ids[endpoint_edge[binding_index]];
					joined[binding_index] = true;
					merge_connected_endpoints();
				}
				continue;
			}
			unique_ptr<TableRef> source;
			const auto &path = stage_plan.bindings[binding_index];
			const bool reached_source =
			    std::any_of(endpoint_joins.begin(), endpoint_joins.end(), [&](const EndpointJoin &join) {
				    return join.vertex == binding_index && joined[join.edge];
			    });
			const bool expansion_seed =
			    !reached_source && stage_plan.costed &&
			    ((stage.patterns.size() == 1 && stage.patterns[0].elements.size() == 3 &&
			      !stage.patterns[0].elements[1].quantified) ||
			     std::any_of(stage_plan.bindings.begin(), stage_plan.bindings.end(),
			                 [](const GqlBindingAccessPath &other) {
				                 return other.endpoint_edges != DConstants::INVALID_INDEX;
			                 })) &&
			    std::any_of(stage_plan.bindings.begin(), stage_plan.bindings.end(),
			                [&](const GqlBindingAccessPath &other) {
				                return other.expansion_vertex_binding == binding_index &&
				                       (other.type == GqlBindingAccessPathType::CSR_EXPANSION ||
				                        other.type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION);
			                });
			auto feeds_expansion = [&](idx_t binding) {
				return std::any_of(access_plan.stages.begin(), access_plan.stages.end(),
				                   [&](const GqlStageAccessPlan &other) {
					                   return std::any_of(other.bindings.begin(), other.bindings.end(),
					                                      [&](const GqlBindingAccessPath &user) {
						                                      return user.expansion_vertex_binding == binding;
					                                      });
				                   });
			};
			auto lower_checks = [&](const vector<pair<idx_t, idx_t>> &checks) {
				vector<unique_ptr<ParsedExpression>> filters;
				for (const auto &entry : checks) {
					const auto &program = match.predicates[entry.first];
					auto left = entry.second + 1, right = GqlExpressionEnd(program, left);
					auto property = static_cast<GqlExpressionType>(program.node_types[left]) ==
					                        GqlExpressionType::PROPERTY_REFERENCE
					                    ? left
					                    : right;
					if (program.binding_indices[property] == binding_index) {
						auto cursor = entry.second;
						filters.push_back(LowerExpression(program, cursor, property_aliases, identities));
					}
				}
				return filters;
			};
			auto fence_source = [&](vector<unique_ptr<ParsedExpression>> filters) {
				const auto &table =
				    match.binding_types[binding_index] == GqlPatternElementType::EDGE ? graph.edge : graph.vertex;
				for (const auto &pattern : stage.patterns) {
					for (const auto &element : pattern.elements) {
						if (element.binding_index != binding_index)
							continue;
						for (const auto &label : StringUtil::Split(element.label, ';')) {
							auto posting_selected = std::any_of(
							    path.label_postings.begin(), path.label_postings.end(),
							    [&](const string &posting) { return StringUtil::CIEquals(posting, label); });
							if (!label.empty() && !posting_selected && !typed_scan[binding_index])
								filters.push_back(ElementHasLabel(identities[binding_index].table_alias, table, label));
						}
					}
				}
				if (filters.empty())
					return;
				auto select = make_uniq<SelectNode>();
				select->from_table = std::move(source);
				select->select_list.push_back(make_uniq<StarExpression>());
				select->where_clause = And(std::move(filters));
				auto boundary = make_uniq<LimitModifier>();
				boundary->offset = Constant(Value::BIGINT(0));
				select->modifiers.push_back(std::move(boundary));
				auto statement = make_uniq<SelectStatement>();
				statement->node = std::move(select);
				source =
				    make_uniq<SubqueryRef>(std::move(statement), Identifier(identities[binding_index].table_alias));
			};
			auto binding_required_columns = [&](idx_t b_idx, bool is_edge) -> vector<string> {
				vector<string> cols;
				const auto &t = is_edge ? graph.edge : graph.vertex;
				cols.push_back(t.key_column);
				if (is_edge) {
					cols.push_back(graph.edge_source_column);
					cols.push_back(graph.edge_target_column);
				}
				const string prefix = to_string(b_idx) + "\x1f";
				for (const auto &entry : property_aliases) {
					if (StringUtil::StartsWith(entry.first, prefix)) {
						if (!entry.second.column_name.empty()) {
							cols.push_back(entry.second.column_name);
						}
					}
				}
				auto es_it = !is_edge ? match.external_seeds.find(b_idx) : match.external_seeds.end();
				if (es_it != match.external_seeds.end() && !es_it->second.property_name.empty()) {
					string prop_col;
					FindPropertyColumn(t, es_it->second.property_name, prop_col);
					if (!prop_col.empty()) {
						cols.push_back(prop_col);
					}
				}
				// If a later stage requires a label on this binding not covered by this stage's partition_labels,
				// we must expose the label column so the later stage can test it.
				if (t.IsPartitionedManaged() && !t.label_column.empty()) {
					for (idx_t s = 0; s < match.match_stages.size(); s++) {
						if (s == stage_index) {
							continue;
						}
						for (const auto &pat : match.match_stages[s].patterns) {
							for (const auto &el : pat.elements) {
								if (el.binding_index == b_idx && !el.label.empty()) {
									for (const auto &lbl : StringUtil::Split(el.label, ';')) {
										if (!lbl.empty() && !label_spec_contains(partition_labels[b_idx], lbl)) {
											cols.push_back(t.label_column);
										}
									}
								}
							}
						}
					}
				}
				// If the query projects the whole graph element (e.g. RETURN v), fall back to full schema.
				for (const auto &program : match.projections) {
					for (idx_t n = 0; n < program.node_types.size(); n++) {
						if (static_cast<GqlExpressionType>(program.node_types[n]) ==
						        GqlExpressionType::VARIABLE_REFERENCE &&
						    program.binding_indices[n] == b_idx) {
							if (n == 0 || static_cast<GqlExpressionType>(program.node_types[n - 1]) !=
							                  GqlExpressionType::ELEMENT_ID) {
								return {};
							}
						}
					}
				}
				return cols;
			};
			if (path.type == GqlBindingAccessPathType::LABEL_POSTING_FETCH) {
				source = LabelPostingFetchTable(graph_name, identities[binding_index].table_alias, path);
			} else if (path.type == GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP) {
				LogicalType lookup_type;
				if (path.literal_type == GqlLiteralType::PARAMETER && context.transaction.IsAutoCommit() &&
				    !access_input.vertex_fetch_columns[binding_index].empty() &&
				    TryGetManagedColumnType(context, graph.vertex, path.property_column, lookup_type,
				                            partition_labels[binding_index])) {
					source = ParameterIndexLookupTable(
					    lookup_type, identities[binding_index].table_alias, path,
					    access_input.vertex_fetch_columns[binding_index],
					    graph.vertex.IsPartitionedManaged() ? partition_labels[binding_index] : string());
					if (graph.vertex.IsPartitionedManaged() && !graph.vertex.has_dynamic_labels) {
						typed_scan[binding_index] = true;
						partition_scanned_labels[binding_index] = partition_labels[binding_index];
					}
				} else {
					bool feeds_expansion = false;
					for (const auto &other_stage : access_plan.stages) {
						for (const auto &other_path : other_stage.bindings) {
							if (other_path.expansion_vertex_binding == binding_index &&
							    (other_path.type == GqlBindingAccessPathType::CSR_EXPANSION ||
							     other_path.type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION ||
							     other_path.type == GqlBindingAccessPathType::CSR_PATH_EXPANSION ||
							     other_path.type == GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION)) {
								feeds_expansion = true;
								break;
							}
						}
						if (feeds_expansion) {
							break;
						}
					}
					// On unpartitioned graphs, keep the CTE fence so list_contains(__gql_label, ...)
					// does not merge into the scan and inhibit DuckDB's ART Index Scan. On partitioned
					// managed graphs without lateral expansion, skip the fence so DuckDB preserves HLL
					// distinct-count statistics across downstream relational joins while still using ART.
					const bool materialize_fence = feeds_expansion || !graph.vertex.IsPartitionedManaged();
					source = PropertyIndexTable(graph.vertex, identities[binding_index].table_alias, path, stage_index,
					                            binding_index, partition_labels[binding_index],
					                            binding_required_columns(binding_index, false), materialize_fence);
					if (graph.vertex.IsPartitionedManaged() && !graph.vertex.has_dynamic_labels) {
						typed_scan[binding_index] = true;
						partition_scanned_labels[binding_index] = partition_labels[binding_index];
					}
				}
			} else if (path.type == GqlBindingAccessPathType::CSR_EXPANSION) {
				source =
				    CsrExpansionTable(graph_name, identities[path.expansion_vertex_binding].table_alias,
				                      identities[path.expansion_vertex_binding].column_name, path.expansion_direction,
				                      path.edge_label, identities[binding_index].table_alias,
				                      required_neighbor_label(binding_index, path), path.cardinality.rows);
			} else if (path.type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION) {
				source = CsrEdgePropertyExpansionTable(
				    graph, graph_name, identities[path.expansion_vertex_binding].table_alias,
				    identities[path.expansion_vertex_binding].column_name, path, identities[binding_index].table_alias,
				    required_neighbor_label(binding_index, path), keyed_sources[binding_index]);
				if (keyed_sources[binding_index].size() == 1) {
					identities[binding_index].keyed_source = keyed_sources[binding_index][0];
				}
			} else if ((path.type == GqlBindingAccessPathType::CSR_PATH_EXPANSION ||
			            path.type == GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION) &&
			           path_search(binding_index) >= GQL_PATH_SEARCH_ALL) {
				const auto search = path_search(binding_index);
				if (path.minimum_repetitions > 1) {
					throw NotImplementedException("ALL SHORTEST with a minimum path length above one");
				}
				idx_t other = DConstants::INVALID_INDEX;
				bool from_left = true;
				for (const auto &pattern : stage.patterns) {
					for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
						if (pattern.elements[index].binding_index == binding_index) {
							from_left = pattern.elements[index - 1].binding_index == path.expansion_vertex_binding;
							other = pattern.elements[from_left ? index + 1 : index - 1].binding_index;
						}
					}
				}
				if (other == DConstants::INVALID_INDEX || !available[other] ||
				    !available[path.expansion_vertex_binding]) {
					throw NotImplementedException("ALL SHORTEST requires both endpoints bound by an earlier MATCH");
				}
				source = CsrAllShortestTable(graph_name,
				                             Column(identities[path.expansion_vertex_binding].table_alias,
				                                    identities[path.expansion_vertex_binding].column_name),
				                             Column(identities[other].table_alias, identities[other].column_name),
				                             from_left, path, search == GQL_PATH_SEARCH_ALL_STEPS,
				                             path_value_columns[binding_index], identities[binding_index].table_alias);
				identities[binding_index].length_column = "__gql_length";
				if (!path_value_columns[binding_index].empty()) {
					identities[binding_index].values_column = "__gql_node_values";
				}
			} else if ((path.type == GqlBindingAccessPathType::CSR_PATH_EXPANSION ||
			            path.type == GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION) &&
			           path_search(binding_index) == GQL_PATH_SEARCH_ANY) {
				// A far endpoint already bound names the only row that can survive the join with it.
				unique_ptr<ParsedExpression> target = Constant(Value(LogicalType::UBIGINT));
				for (const auto &pattern : stage.patterns) {
					for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
						if (pattern.elements[index].binding_index != binding_index) {
							continue;
						}
						const auto left = pattern.elements[index - 1].binding_index;
						const auto right = pattern.elements[index + 1].binding_index;
						const auto far = left == path.expansion_vertex_binding ? right : left;
						if (far != path.expansion_vertex_binding && (available[far] || joined[far])) {
							target = make_uniq<CastExpression>(
							    LogicalType::UBIGINT, Column(identities[far].table_alias, identities[far].column_name));
						}
					}
				}
				source = CsrShortestExpansionTable(graph_name, identities[path.expansion_vertex_binding].table_alias,
				                                   identities[path.expansion_vertex_binding].column_name, path,
				                                   std::move(target), identities[binding_index].table_alias);
				identities[binding_index].length_column = "__gql_length";
			} else if (path.type == GqlBindingAccessPathType::CSR_PATH_EXPANSION) {
				source = CsrPathExpansionTable(graph_name, identities[path.expansion_vertex_binding].table_alias,
				                               identities[path.expansion_vertex_binding].column_name, path,
				                               identities[binding_index].table_alias);
				if (!path.distinct_endpoints) {
					identities[binding_index].length_column = "__gql_length";
				}
			} else if (path.type == GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION) {
				auto seed_it = materialized_seed_ctes.find(path.expansion_vertex_binding);
				if (path.maximum_repetitions > 1 && seed_it != materialized_seed_ctes.end()) {
					source = RelationalPathExpansionFromSeedCte(graph, seed_it->second.first, seed_it->second.second,
					                                            path, identities[binding_index].table_alias,
					                                            next_cte_tag++, top_ctes);
				} else {
					source = RelationalPathExpansionTable(graph, identities[path.expansion_vertex_binding].table_alias,
					                                      identities[path.expansion_vertex_binding].column_name, path,
					                                      identities[binding_index].table_alias);
				}
				identities[binding_index].length_column = "__gql_length";
			} else if (path.type == GqlBindingAccessPathType::REFERENCED_ELEMENT_FETCH) {
				if (path.fetch_id_binding >= identities.size() || path.fetch_id_column.empty()) {
					throw InternalException("Invalid GQL referenced element fetch access path");
				}
				source = ReferencedFetchTable(
				    graph.vertex, identities[binding_index].table_alias,
				    Column(identities[path.fetch_id_binding].table_alias, path.fetch_id_column), path.fetch_columns);
			} else if (path.type == GqlBindingAccessPathType::BATCHED_ELEMENT_FETCH) {
				if (path.fetch_id_binding >= identities.size() || path.fetch_id_column.empty()) {
					throw InternalException("Invalid GQL batched element fetch access path");
				}
				source = ElementFetchTable(graph_name, "vertex",
				                           Column(identities[path.fetch_id_binding].table_alias, path.fetch_id_column),
				                           identities[binding_index].table_alias, path.fetch_columns);

			} else if (path.type == GqlBindingAccessPathType::TABLE_SCAN &&
			           match.binding_types[binding_index] == GqlPatternElementType::VERTEX &&
			           stage_plan.introduced[binding_index] &&
			           bound_edge_endpoint[binding_index].first != DConstants::INVALID_INDEX &&
			           !access_input.vertex_fetch_columns[binding_index].empty()) {
				const auto &endpoint = bound_edge_endpoint[binding_index];
				source = ElementFetchTable(
				    graph_name, "vertex", Column(identities[endpoint.first].table_alias, endpoint.second),
				    identities[binding_index].table_alias, access_input.vertex_fetch_columns[binding_index]);
			} else {
				const bool is_edge = match.binding_types[binding_index] == GqlPatternElementType::EDGE;
				const auto &table = is_edge ? graph.edge : graph.vertex;
				const bool had_typed_scan = typed_scan[binding_index];
				auto ext_seed_it = !is_edge && stage_plan.introduced[binding_index]
				                       ? match.external_seeds.find(binding_index)
				                       : match.external_seeds.end();
				string ext_seed_join_col = table.key_column;
				bool ext_seed_valid = false;
				if (ext_seed_it != match.external_seeds.end()) {
					if (ext_seed_it->second.property_name.empty()) {
						ext_seed_valid = true;
					} else {
						ext_seed_join_col.clear();
						FindPropertyColumn(table, ext_seed_it->second.property_name, ext_seed_join_col);
						ext_seed_valid = !ext_seed_join_col.empty();
					}
				}
				auto make_ext_seed_table = [&](const string &seed_alias, const string &out_col) {
					auto seed_val = [&]() -> unique_ptr<ParsedExpression> {
						if (ext_seed_it->second.property_name.empty()) {
							vector<unique_ptr<ParsedExpression>> args;
							args.push_back(Column("__gql_es", ext_seed_it->second.cte_column));
							args.push_back(Constant(Value("vertex_id")));
							return Function("struct_extract", std::move(args));
						}
						return Column("__gql_es", ext_seed_it->second.cte_column);
					};
					auto sel = make_uniq<SelectNode>();
					sel->from_table = NamedTable(ext_seed_it->second.cte_name, "__gql_es");
					sel->select_list.push_back(Aliased(seed_val(), out_col));
					sel->where_clause = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, seed_val());
					sel->modifiers.push_back(make_uniq<DistinctModifier>());
					auto stmt = make_uniq<SelectStatement>();
					stmt->node = std::move(sel);
					return make_uniq<SubqueryRef>(std::move(stmt), Identifier(seed_alias));
				};
				if (ext_seed_valid && ext_seed_it->second.property_name.empty() && !vertex_row_read[binding_index] &&
				    partition_labels[binding_index].empty() && stage_labels[binding_index].empty()) {
					source = make_ext_seed_table(identities[binding_index].table_alias, table.key_column);
					typed_scan[binding_index] = true;
				}
				const bool needs_full_partition_schema =
				    table.IsPartitionedManaged() && binding_required_columns(binding_index, is_edge).empty();
				if (!source && had_typed_scan && !needs_full_partition_schema) {
					for (const auto &pattern : stage.patterns) {
						for (idx_t index = 1; index + 1 < pattern.elements.size(); index += 2) {
							if (pattern.elements[index].binding_index != binding_index) {
								continue;
							}
							bool left_tested = id_only_vertex[pattern.elements[index - 1].binding_index];
							bool right_tested = id_only_vertex[pattern.elements[index + 1].binding_index];
							source = typed_edge_scan(identities[binding_index].table_alias, pattern.elements[index],
							                         stage_labels[pattern.elements[index - 1].binding_index],
							                         stage_labels[pattern.elements[index + 1].binding_index],
							                         left_tested, right_tested, stage_sized(stage_index),
							                         binding_required_columns(binding_index, true));
						}
					}
				}
				if (!source && layout && match.binding_types[binding_index] == GqlPatternElementType::VERTEX &&
				    stage_plan.introduced[binding_index] && !stage_labels[binding_index].empty() &&
				    path.label_postings.empty() && !needs_full_partition_schema && !graph.vertex.has_dynamic_labels) {
					source = LabeledVertexScan(graph, *layout, identities[binding_index].table_alias,
					                           stage_labels[binding_index], stage_sized(stage_index),
					                           binding_required_columns(binding_index, false));
					typed_scan[binding_index] = true;
					if (graph.vertex.IsPartitionedManaged()) {
						partition_scanned_labels[binding_index] = stage_labels[binding_index];
					}
				}
				if (!source && graph.keyed_ids && stage_plan.introduced[binding_index]) {
					const auto &sources = keyed_sources[binding_index];
					source = KeyedElementTable(table, sources, identities[binding_index].table_alias);
					typed_scan[binding_index] = true;
					if (sources.size() == 1) {
						identities[binding_index].keyed_source = sources[0];
					}
				}
				if (!source) {
					if (table.IsPartitionedManaged() && (!had_typed_scan || needs_full_partition_schema)) {
						source = PartitionedElementTable(table, partition_labels[binding_index], !is_edge,
						                                 identities[binding_index].table_alias,
						                                 binding_required_columns(binding_index, is_edge));
						if (is_edge || !graph.vertex.has_dynamic_labels) {
							typed_scan[binding_index] = true;
							partition_scanned_labels[binding_index] = partition_labels[binding_index];
						}
					} else {
						source = ElementTable(table, identities[binding_index].table_alias);
					}
				}
				if (ext_seed_valid &&
				    (!ext_seed_it->second.property_name.empty() || vertex_row_read[binding_index] ||
				     !partition_labels[binding_index].empty() || !stage_labels[binding_index].empty())) {
					auto seed_alias = "__gql_ext_seed_" + to_string(binding_index);
					auto seed_ref = make_ext_seed_table(seed_alias, "__gql_seed_val");
					vector<unique_ptr<ParsedExpression>> seed_conds;
					const auto &identity = identities[binding_index];
					if (identity.keyed_source.IsValid() && ext_seed_it->second.property_name.empty()) {
						seed_conds.push_back(
						    Equal(Column(identity.table_alias, GQL_RAW_KEY),
						          KeyedSourceKey(Column(seed_alias, "__gql_seed_val"),
						                         table.referenced_sources[identity.keyed_source.GetIndex()],
						                         graph.vertex_key_limit)));
					} else {
						seed_conds.push_back(Equal(Column(identity.table_alias, ext_seed_join_col),
						                           Column(seed_alias, "__gql_seed_val")));
					}
					AppendJoin(source, std::move(seed_ref), JoinType::INNER, std::move(seed_conds));
					auto sel = make_uniq<SelectNode>();
					sel->from_table = std::move(source);
					auto star = make_uniq<StarExpression>(Identifier(identities[binding_index].table_alias));
					sel->select_list.push_back(std::move(star));
					auto boundary = make_uniq<LimitModifier>();
					boundary->offset = Constant(Value::BIGINT(0));
					sel->modifiers.push_back(std::move(boundary));
					auto stmt = make_uniq<SelectStatement>();
					stmt->node = std::move(sel);
					source = make_uniq<SubqueryRef>(std::move(stmt), Identifier(identities[binding_index].table_alias));
				}
				auto filters = lower_checks(local_predicates[stage_index]);
				// The plan's ID range lets DuckDB skip other labels' row groups by their statistics.
				unique_ptr<ParsedExpression> id_range;
				if (path.id_range) {
					id_range = make_uniq<BetweenExpression>(
					    Column(identities[binding_index].table_alias, table.key_column),
					    Constant(Value::UBIGINT(path.id_low)), Constant(Value::UBIGINT(path.id_high)));
				}
				// A fence hides the scan from filters that joins find while running. The filters are applied
				// above as well, so only the seed of an expansion, which runs first anyway, needs one.
				if (graph.keyed_ids && !feeds_expansion(binding_index)) {
					filters.clear();
				}
				if (!filters.empty() || expansion_seed) {
					if (id_range)
						filters.push_back(std::move(id_range));
					fence_source(std::move(filters));
				} else if (id_range) {
					auto select = make_uniq<SelectNode>();
					select->from_table = std::move(source);
					select->select_list.push_back(make_uniq<StarExpression>());
					select->where_clause = std::move(id_range);
					auto statement = make_uniq<SelectStatement>();
					statement->node = std::move(select);
					source =
					    make_uniq<SubqueryRef>(std::move(statement), Identifier(identities[binding_index].table_alias));
				}
			}
			// A posting or indexed equality can still leave other conjunctive labels
			// or predicates to check. They must precede expansion as well.
			if (expansion_seed && (path.type == GqlBindingAccessPathType::LABEL_POSTING_FETCH ||
			                       path.type == GqlBindingAccessPathType::PROPERTY_INDEX_LOOKUP))
				fence_source(lower_checks(local_predicates[stage_index]));

			components[binding_index] = std::move(source);
			component_ids[binding_index] = binding_index;
			joined[binding_index] = true;
			for (idx_t vertex = 0; vertex < endpoint_edge.size(); vertex++) {
				if (endpoint_edge[vertex] == binding_index && !joined[vertex]) {
					component_ids[vertex] = binding_index;
					joined[vertex] = true;
				}
			}
			if (stage_root == DConstants::INVALID_INDEX) {
				stage_root = binding_index;
			}
			// Preserve the established lateral nesting for stages that capture
			// outer bindings (including OPTIONAL MATCH). Splitting those trees
			// requires representing their external dependencies explicitly.
			if (correlated_stage && binding_index != stage_root) {
				merge_components(component_ids[stage_root], binding_index);
			}
			// A lateral source must stay with its seed, but independent indexed
			// branches should not be multiplied together before they meet at a
			// graph endpoint. Build separate join trees until a connector exists.
			idx_t dependency = DConstants::INVALID_INDEX;
			if (path.type == GqlBindingAccessPathType::CSR_EXPANSION ||
			    path.type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION ||
			    path.type == GqlBindingAccessPathType::CSR_PATH_EXPANSION ||
			    path.type == GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION) {
				dependency = path.expansion_vertex_binding;
			} else if (path.type == GqlBindingAccessPathType::BATCHED_ELEMENT_FETCH ||
			           path.type == GqlBindingAccessPathType::REFERENCED_ELEMENT_FETCH) {
				dependency = path.fetch_id_binding;
			}
			if (dependency != DConstants::INVALID_INDEX && joined[dependency] &&
			    component_ids[dependency] != component_ids[binding_index]) {
				merge_components(component_ids[dependency], component_ids[binding_index]);
			}
			merge_connected_endpoints();
		}
		// Truly disconnected patterns retain their Cartesian-product semantics.
		for (auto &component : components) {
			if (!component) {
				continue;
			}
			if (!result.source) {
				result.source = std::move(component);
			} else {
				vector<unique_ptr<ParsedExpression>> conditions;
				conditions.push_back(Constant(Value(true)));
				AppendJoin(result.source, std::move(component), JoinType::INNER, std::move(conditions));
			}
		}
		idx_t posting_index = 0;
		for (idx_t binding_index = 0; binding_index < stage_plan.bindings.size(); binding_index++) {
			if (stage_plan.bindings[binding_index].type == GqlBindingAccessPathType::LABEL_POSTING_FETCH ||
			    id_only_vertex[binding_index]) {
				continue;
			}
			for (const auto &label : stage_plan.bindings[binding_index].label_postings) {
				auto alias = "gql_vertex_label_" + to_string(stage_index) + "_" + to_string(posting_index++);
				vector<unique_ptr<ParsedExpression>> posting_conditions;
				posting_conditions.push_back(
				    Equal(Column(identities[binding_index].table_alias, identities[binding_index].column_name),
				          Column(alias, "__gql_id")));
				AppendJoin(result.source, CsrVerticesTable(graph_name, label, alias), JoinType::INNER,
				           std::move(posting_conditions));
			}
		}
		for (const auto &pattern : stage.patterns) {
			auto trail_strategy = SelectTrailStrategy(pattern, graph, HasClosingPattern(pattern, stage));
			for (const auto &element : pattern.elements) {
				if (element.label.empty() || endpoint_edge[element.binding_index] != DConstants::INVALID_INDEX ||
				    typed_scan[element.binding_index]) {
					continue;
				}
				if (id_only_vertex[element.binding_index]) {
					// Bound by an earlier stage to an edge endpoint: its ID answers this stage's labels too.
					vector<GqlIdRange> ranges;
					if (!layout || !layout->LabelRanges(element.label, ranges)) {
						throw InternalException("GQL vertex without a source has a label its ID cannot test");
					}
					result.conditions.push_back(IdRangeFilter(ranges, identities[element.binding_index].table_alias,
					                                          identities[element.binding_index].column_name));
					continue;
				}
				const auto &table = element.type == GqlPatternElementType::EDGE ? graph.edge : graph.vertex;
				for (const auto &label : StringUtil::Split(element.label, ';')) {
					if (table.IsPartitionedManaged() &&
					    label_spec_contains(partition_scanned_labels[element.binding_index], label)) {
						continue;
					}
					const auto &postings = stage_plan.bindings[element.binding_index].label_postings;
					bool posting_selected = false;
					for (const auto &posting : postings) {
						if (StringUtil::CIEquals(posting, label)) {
							posting_selected = true;
							break;
						}
					}
					if (element.type == GqlPatternElementType::VERTEX && posting_selected) {
						continue;
					}
					if (trail_strategy == TrailStrategy::COMPLETE_PATH && element.type == GqlPatternElementType::EDGE &&
					    !table.label_is_list && table.static_labels.empty() && !table.label_column.empty()) {
						// In a MATCH condition NULL and false both reject the row.
						// Expose scalar equality to native scan statistics/pushdown.
						result.conditions.push_back(
						    Equal(Column(identities[element.binding_index].table_alias, table.label_column),
						          Constant(Value(label))));
					} else {
						result.conditions.push_back(
						    ElementHasLabel(identities[element.binding_index].table_alias, table, label));
					}
				}
			}
			for (idx_t element_index = 1; element_index < pattern.elements.size(); element_index += 2) {
				const auto &left = pattern.elements[element_index - 1];
				const auto &edge = pattern.elements[element_index];
				const auto &right = pattern.elements[element_index + 1];
				if (edge.shortest >= GQL_PATH_SEARCH_ALL) {
					continue;
				}
				if (!joined[edge.binding_index] || !joined[left.binding_index]) {
					result.conditions.push_back(
					    EdgeEndsIn(graph, identities[edge.binding_index],
					               edge.reverse ? graph.edge_target_column : graph.edge_source_column,
					               identities[left.binding_index]));
				}
				if (!joined[edge.binding_index] || !joined[right.binding_index]) {
					result.conditions.push_back(
					    EdgeEndsIn(graph, identities[edge.binding_index],
					               edge.reverse ? graph.edge_source_column : graph.edge_target_column,
					               identities[right.binding_index]));
				}
			}
			// TRAIL uniqueness belongs to one path pattern. Independent
			// comma-separated patterns and later MATCH stages may legally reuse an
			// edge; correlating them globally breaks subquery-like stages such as an
			// OPTIONAL MATCH anti-join.
			vector<idx_t> path_edges;
			for (idx_t element_index = 1; element_index < pattern.elements.size(); element_index += 2) {
				const auto &element = pattern.elements[element_index];
				auto edge_binding = element.binding_index;
				if (std::find(path_edges.begin(), path_edges.end(), edge_binding) == path_edges.end()) {
					path_edges.push_back(edge_binding);
				}
			}
			if (trail_strategy == TrailStrategy::LABELS_DISJOINT) {
				continue;
			}
			if (trail_strategy == TrailStrategy::COMPLETE_PATH) {
				vector<unique_ptr<ParsedExpression>> arguments;
				for (const auto binding : path_edges) {
					arguments.push_back(Column(identities[binding].table_alias, graph.edge.key_column));
				}
				result.conditions.push_back(Function("gql_trail_unique", std::move(arguments)));
				continue;
			}
			// Each edge has one type, so edges matched under different types already differ.
			auto edge_type = [&](idx_t binding) {
				for (const auto &element : pattern.elements) {
					if (element.binding_index == binding) {
						return element.label;
					}
				}
				return string();
			};
			const bool typed =
			    !graph.edge.label_is_list && graph.edge.static_labels.empty() && !graph.edge.label_column.empty();
			for (idx_t edge_index = 0; edge_index < path_edges.size(); edge_index++) {
				for (idx_t prior = 0; prior < edge_index; prior++) {
					const auto type = edge_type(path_edges[edge_index]), prior_type = edge_type(path_edges[prior]);
					if (typed && !type.empty() && !prior_type.empty() && type.find(';') == string::npos &&
					    prior_type.find(';') == string::npos && !StringUtil::CIEquals(type, prior_type)) {
						continue;
					}
					result.conditions.push_back(
					    NotEqual(Column(identities[path_edges[edge_index]].table_alias, graph.edge.key_column),
					             Column(identities[path_edges[prior]].table_alias, graph.edge.key_column)));
				}
			}
		}
		return result;
	};

	auto unit_relation = [&]() -> unique_ptr<TableRef> {
		auto seed = make_uniq<SelectNode>();
		seed->from_table = make_uniq<EmptyTableRef>();
		seed->select_list.push_back(Aliased(Constant(Value(true)), "present"));
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(seed);
		return make_uniq<SubqueryRef>(std::move(statement), "gql_unit");
	};

	struct PipelineState {
		unique_ptr<TableRef> from;
		vector<bool> available;
		vector<unique_ptr<ParsedExpression>> filters;
	};
	auto build_right_stage = [&](auto &self, idx_t node_index, const vector<bool> &available) -> StageState {
		const auto &node = match.nodes[node_index];
		if (node.type == GqlLogicalOperatorType::MATCH) {
			return build_stage(node.payload, available);
		}
		if (node.type != GqlLogicalOperatorType::FILTER) {
			throw BinderException("GQL APPLY right side is not one MATCH stage");
		}
		auto result = self(self, node.child, available);
		result.conditions.push_back(LowerExpression(match.predicates[node.payload], property_aliases, identities,
		                                            GqlTypeId::BOOLEAN, &graph, &match.binding_types));
		return result;
	};
	auto stage_index_of_right = [&](auto &self, idx_t node_index) -> idx_t {
		const auto &node = match.nodes[node_index];
		if (node.type == GqlLogicalOperatorType::MATCH) {
			return node.payload;
		}
		if (node.type == GqlLogicalOperatorType::FILTER) {
			return self(self, node.child);
		}
		return DConstants::INVALID_INDEX;
	};
	auto can_materialize_pipeline = [&](const PipelineState &p, idx_t right_stage_index) -> bool {
		if (!access_plan.independent_optional_branches.empty() || cycle_pipeline) {
			return false;
		}
		for (idx_t b = 0; b < p.available.size(); b++) {
			if (!p.available[b]) {
				continue;
			}
			if (binding_whole_value[b]) {
				return false;
			}
			// Guard against later stages adding a label check on an already-available binding
			// whose label column wasn't collected into property_aliases.
			for (idx_t s = 0; s < match.match_stages.size(); s++) {
				if (s < right_stage_index) {
					continue;
				}
				for (const auto &pat : match.match_stages[s].patterns) {
					for (const auto &el : pat.elements) {
						if (el.binding_index == b && !el.label.empty()) {
							return false;
						}
					}
				}
			}
		}
		return true;
	};
	auto materialize_pipeline = [&](PipelineState &p) -> string {
		const idx_t tag = next_cte_tag++;
		const string cte_name = "__gql_pipe_" + to_string(tag);
		auto cte_select = make_uniq<SelectNode>();
		cte_select->from_table = std::move(p.from);
		cte_select->where_clause = And(std::move(p.filters));
		p.filters.clear();

		idx_t col_idx = 0;
		for (idx_t b = 0; b < p.available.size(); b++) {
			if (!p.available[b]) {
				continue;
			}
			const string old_alias = identities[b].table_alias;
			unordered_map<string, string> projected_cols;
			auto project_col = [&](const string &src_col) -> string {
				auto it = projected_cols.find(src_col);
				if (it != projected_cols.end()) {
					return it->second;
				}
				string out_col = "__gql_c_" + to_string(b) + "_" + to_string(col_idx++);
				cte_select->select_list.push_back(Aliased(Column(old_alias, src_col), out_col));
				projected_cols.emplace(src_col, out_col);
				return out_col;
			};
			const string new_id_col = project_col(identities[b].column_name);
			string new_len_col =
			    identities[b].length_column.empty() ? string() : project_col(identities[b].length_column);
			string new_val_col =
			    identities[b].values_column.empty() ? string() : project_col(identities[b].values_column);
			identities[b] = {cte_name, new_id_col, new_len_col, new_val_col};
			materialized_seed_ctes[b] = {cte_name, new_id_col};

			const string key_prefix = to_string(b) + "\x1f";
			for (auto &entry : property_aliases) {
				if (StringUtil::StartsWith(entry.first, key_prefix) && !entry.second.column_name.empty()) {
					const string new_prop_col = project_col(entry.second.column_name);
					entry.second.table_alias = cte_name;
					entry.second.column_name = new_prop_col;
				}
			}
		}
		if (cte_select->select_list.empty()) {
			cte_select->select_list.push_back(Aliased(Constant(Value(true)), "__gql_present"));
		}
		auto cte = make_uniq<CommonTableExpressionInfo>();
		cte->query_node = std::move(cte_select);
		cte->materialized = CTEMaterialize::CTE_MATERIALIZE_DEFAULT;
		top_ctes.emplace_back(cte_name, std::move(cte));
		p.from = NamedTable(cte_name, cte_name);
		return cte_name;
	};
	auto build_pipeline = [&](auto &self, idx_t node_index) -> PipelineState {
		const auto &node = match.nodes[node_index];
		switch (node.type) {
		case GqlLogicalOperatorType::UNIT: {
			PipelineState result;
			result.from = unit_relation();
			result.available.resize(match.binding_types.size(), false);
			return result;
		}
		case GqlLogicalOperatorType::MATCH: {
			PipelineState result;
			result.available.resize(match.binding_types.size(), false);
			auto stage = build_stage(node.payload, result.available);
			if (!stage.source) {
				throw InternalException("Initial GQL MATCH introduces no bindings");
			}
			result.from = std::move(stage.source);
			result.available = std::move(stage.introduced);
			result.filters = std::move(stage.conditions);
			return result;
		}
		case GqlLogicalOperatorType::FILTER: {
			auto result = self(self, node.child);
			result.filters.push_back(LowerExpression(match.predicates[node.payload], property_aliases, identities,
			                                         GqlTypeId::BOOLEAN, &graph, &match.binding_types));
			return result;
		}
		case GqlLogicalOperatorType::INNER_APPLY:
		case GqlLogicalOperatorType::LEFT_APPLY: {
			auto result = self(self, node.child);
			const idx_t right_stage_idx = stage_index_of_right(stage_index_of_right, node.right);
			string left_cte_name;
			bool push_optional_anchors = false;
			if (right_stage_idx != DConstants::INVALID_INDEX && right_stage_idx < access_plan.stages.size()) {
				bool needs_rel_path_seed = false;
				idx_t right_introduced_edges = 0;
				bool right_has_csr = false;
				const auto &rstage = access_plan.stages[right_stage_idx];
				for (idx_t b = 0; b < rstage.bindings.size(); b++) {
					const auto &bpath = rstage.bindings[b];
					if (bpath.type == GqlBindingAccessPathType::CSR_EXPANSION ||
					    bpath.type == GqlBindingAccessPathType::CSR_EDGE_PROPERTY_EXPANSION ||
					    bpath.type == GqlBindingAccessPathType::CSR_PATH_EXPANSION) {
						right_has_csr = true;
					}
					if (rstage.introduced[b] && b < match.binding_types.size() &&
					    match.binding_types[b] == GqlPatternElementType::EDGE) {
						right_introduced_edges++;
					}
					if (bpath.type == GqlBindingAccessPathType::RELATIONAL_PATH_EXPANSION &&
					    bpath.maximum_repetitions > 1 && bpath.expansion_vertex_binding < result.available.size() &&
					    result.available[bpath.expansion_vertex_binding] &&
					    materialized_seed_ctes.find(bpath.expansion_vertex_binding) == materialized_seed_ctes.end()) {
						needs_rel_path_seed = true;
					}
				}
				bool has_selective_outer_anchor = false;
				for (idx_t s = 0; s < access_plan.stages.size() && !has_selective_outer_anchor; s++) {
					if (s == right_stage_idx) {
						continue;
					}
					for (idx_t b = 0; b < access_plan.stages[s].bindings.size(); b++) {
						if (b < result.available.size() && result.available[b] && access_plan.stages[s].introduced[b] &&
						    access_plan.stages[s].bindings[b].cardinality.rows != DConstants::INVALID_INDEX &&
						    access_plan.stages[s].bindings[b].cardinality.rows <= 4096) {
							has_selective_outer_anchor = true;
							break;
						}
					}
				}
				const bool needs_optional_semijoin =
				    node.type == GqlLogicalOperatorType::LEFT_APPLY && !right_has_csr &&
				    (right_introduced_edges >= 3 || (right_introduced_edges >= 2 && has_selective_outer_anchor));
				if ((needs_rel_path_seed || needs_optional_semijoin) &&
				    can_materialize_pipeline(result, right_stage_idx)) {
					left_cte_name = materialize_pipeline(result);
					push_optional_anchors = needs_optional_semijoin;
				}
			}
			auto stage = build_right_stage(build_right_stage, node.right, result.available);
			if (!stage.source) {
				if (node.type == GqlLogicalOperatorType::LEFT_APPLY) {
					// Every binding on the right is fixed by the left row. Whether the
					// optional condition succeeds or fails, the visible result is the
					// same single left row because there is nothing to null-extend.
					return result;
				}
				for (auto &condition : stage.conditions) {
					result.filters.push_back(std::move(condition));
				}
			} else {
				// Push DISTINCT anchor semijoins from the materialized left CTE into multi-edge
				// non-CSR OPTIONAL MATCH subtrees so DuckDB filters the right side to active
				// outer keys before joining multiple edge tables together.
				if (push_optional_anchors && !left_cte_name.empty()) {
					unordered_map<string, vector<pair<string, string>>> anchor_eqs;
					vector<string> anchor_order;
					for (const auto &cond : stage.conditions) {
						if (!cond || cond->GetExpressionType() != ExpressionType::COMPARE_EQUAL) {
							continue;
						}
						const auto &cmp = static_cast<const ComparisonExpression &>(*cond);
						if (cmp.Left().GetExpressionType() != ExpressionType::COLUMN_REF ||
						    cmp.Right().GetExpressionType() != ExpressionType::COLUMN_REF) {
							continue;
						}
						const auto &lcols = static_cast<const ColumnRefExpression &>(cmp.Left()).ColumnNames();
						const auto &rcols = static_cast<const ColumnRefExpression &>(cmp.Right()).ColumnNames();
						if (lcols.size() != 2 || rcols.size() != 2) {
							continue;
						}
						const auto &ltbl_name = lcols[0].GetIdentifierName();
						const auto &lcol_name = lcols[1].GetIdentifierName();
						const auto &rtbl_name = rcols[0].GetIdentifierName();
						const auto &rcol_name = rcols[1].GetIdentifierName();
						string lcol, rtbl, rcol;
						if (ltbl_name == left_cte_name && rtbl_name != left_cte_name) {
							lcol = lcol_name;
							rtbl = rtbl_name;
							rcol = rcol_name;
						} else if (rtbl_name == left_cte_name && ltbl_name != left_cte_name) {
							lcol = rcol_name;
							rtbl = ltbl_name;
							rcol = lcol_name;
						} else {
							continue;
						}
						if (anchor_eqs.find(lcol) == anchor_eqs.end()) {
							anchor_order.push_back(lcol);
						}
						anchor_eqs[lcol].emplace_back(std::move(rtbl), std::move(rcol));
					}
					for (const auto &lcol : anchor_order) {
						const string anchor_alias = "__gql_opt_anchor_" + to_string(next_cte_tag++);
						auto anchor_select = make_uniq<SelectNode>();
						anchor_select->from_table = NamedTable(left_cte_name, "__gql_la");
						anchor_select->select_list.push_back(Aliased(Column("__gql_la", lcol), "__gql_a"));
						anchor_select->where_clause = make_uniq<OperatorExpression>(
						    ExpressionType::OPERATOR_IS_NOT_NULL, Column("__gql_la", lcol));
						anchor_select->modifiers.push_back(make_uniq<DistinctModifier>());
						auto anchor_stmt = make_uniq<SelectStatement>();
						anchor_stmt->node = std::move(anchor_select);
						auto anchor_ref = make_uniq<SubqueryRef>(std::move(anchor_stmt), Identifier(anchor_alias));
						vector<unique_ptr<ParsedExpression>> semi_conds;
						for (const auto &rhs : anchor_eqs[lcol]) {
							semi_conds.push_back(Equal(Column(rhs.first, rhs.second), Column(anchor_alias, "__gql_a")));
						}
						AppendJoin(stage.source, std::move(anchor_ref), JoinType::INNER, std::move(semi_conds));
					}
				}
				if (stage.conditions.empty()) {
					stage.conditions.push_back(Constant(Value(true)));
				}
				AppendJoin(result.from, std::move(stage.source),
				           node.type == GqlLogicalOperatorType::LEFT_APPLY ? JoinType::LEFT : JoinType::INNER,
				           std::move(stage.conditions));
			}
			for (idx_t index = 0; index < result.available.size(); index++) {
				if (node.type == GqlLogicalOperatorType::LEFT_APPLY && !result.available[index] &&
				    stage.introduced[index] && index < identities.size()) {
					identities[index].nullable = true;
				}
				result.available[index] = result.available[index] || stage.introduced[index];
			}
			return result;
		}
		case GqlLogicalOperatorType::PROJECT:
		case GqlLogicalOperatorType::CALL:
			throw InternalException("Nested GQL projection in MATCH pipeline");
		}
		throw InternalException("Unknown GQL logical operator");
	};
	PipelineState pipeline;
	const auto &optional_branches = access_plan.independent_optional_branches;
	if (!optional_branches.empty()) {
		// See FindIndependentOptionalBranches in the optimizer for why this equals the nested joins.
		const auto base_node = match.nodes[optional_branches.back()].child;
		const string union_alias = "gql_optional_branches";
		vector<PipelineState> branch_pipelines;
		vector<idx_t> binding_branch(match.binding_types.size(), DConstants::INVALID_INDEX);
		vector<bool> base_binding;
		for (idx_t branch = optional_branches.size(); branch-- > 0;) {
			// Each branch keeps the shape of an ordinary LEFT_APPLY. One lateral union
			// would correlate on all outer columns and repeat sources that need few.
			auto branch_pipeline = build_pipeline(build_pipeline, base_node);
			base_binding = branch_pipeline.available;
			auto stage = build_right_stage(build_right_stage, match.nodes[optional_branches[branch]].right,
			                               branch_pipeline.available);
			if (stage.conditions.empty()) {
				stage.conditions.push_back(Constant(Value(true)));
			}
			AppendJoin(branch_pipeline.from, std::move(stage.source), JoinType::LEFT, std::move(stage.conditions));
			for (idx_t binding = 0; binding < stage.introduced.size(); binding++) {
				if (stage.introduced[binding]) {
					binding_branch[binding] = branch_pipelines.size();
				}
			}
			branch_pipelines.push_back(std::move(branch_pipeline));
		}
		struct BranchColumn {
			idx_t branch;
			string table_alias;
			string column_name;
			string name;
		};
		vector<BranchColumn> columns;
		for (idx_t binding = 0; binding < binding_branch.size(); binding++) {
			if (base_binding[binding] || binding_branch[binding] != DConstants::INVALID_INDEX) {
				string length_name, values_name;
				if (!identities[binding].length_column.empty()) {
					length_name = "gql_length_" + to_string(binding);
					columns.push_back({binding_branch[binding], identities[binding].table_alias,
					                   identities[binding].length_column, length_name});
				}
				if (!identities[binding].values_column.empty()) {
					values_name = "gql_values_" + to_string(binding);
					columns.push_back({binding_branch[binding], identities[binding].table_alias,
					                   identities[binding].values_column, values_name});
				}
				columns.push_back({binding_branch[binding], identities[binding].table_alias,
				                   identities[binding].column_name, "gql_binding_" + to_string(binding)});
				identities[binding] = {union_alias, columns.back().name, length_name, values_name};
			}
		}
		idx_t property_column = 0;
		for (const auto &program : match.projections) {
			for (idx_t node = 0; node < program.node_types.size(); node++) {
				const auto type = static_cast<GqlExpressionType>(program.node_types[node]);
				const bool is_label_fn =
				    type == GqlExpressionType::FUNCTION &&
				    (program.values[node] == "__gql_labels" || program.values[node] == "__gql_type");
				if (type != GqlExpressionType::PROPERTY_REFERENCE && type != GqlExpressionType::LABELED &&
				    !is_label_fn) {
					continue;
				}
				const auto binding = NumericCast<idx_t>(program.binding_indices[node]);
				auto &access = property_aliases[PropertyKey(binding, (type == GqlExpressionType::LABELED || is_label_fn)
				                                                         ? GQL_LABEL_ACCESS
				                                                         : program.properties[node])];
				if (access.table_alias == union_alias || access.column_name.empty()) {
					continue;
				}
				auto name = "gql_property_" + to_string(property_column++);
				columns.push_back({binding_branch[binding], access.table_alias, access.column_name, name});
				access.table_alias = union_alias;
				access.column_name = name;
			}
		}
		auto branches = make_uniq<SetOperationNode>();
		branches->setop_type = SetOperationType::UNION;
		branches->setop_all = true;
		for (idx_t branch = 0; branch < branch_pipelines.size(); branch++) {
			auto select = make_uniq<SelectNode>();
			select->from_table = std::move(branch_pipelines[branch].from);
			select->where_clause = And(std::move(branch_pipelines[branch].filters));
			for (const auto &column : columns) {
				const bool visible = column.branch == DConstants::INVALID_INDEX || column.branch == branch;
				select->select_list.push_back(
				    Aliased(visible ? Column(column.table_alias, column.column_name) : Constant(Value()), column.name));
			}
			branches->children.push_back(std::move(select));
		}
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(branches);
		pipeline.from = make_uniq<SubqueryRef>(std::move(statement), Identifier(union_alias));
		pipeline.available = std::move(base_binding);
	} else if (!cycle_pipeline) {
		pipeline = build_pipeline(build_pipeline, match.root);
	} else {
		pipeline.available.resize(match.binding_types.size(), false);
		vector<idx_t> order {match.match_stages.size() - 1};
		for (idx_t stage = 0; stage + 1 < match.match_stages.size(); stage++)
			order.push_back(stage);
		for (auto stage_index : order) {
			auto stage = build_stage(stage_index, pipeline.available);
			if (!pipeline.from) {
				pipeline.from = std::move(stage.source);
				pipeline.filters = std::move(stage.conditions);
			} else {
				if (stage.conditions.empty())
					stage.conditions.push_back(Constant(Value(true)));
				AppendJoin(pipeline.from, std::move(stage.source), JoinType::INNER, std::move(stage.conditions));
			}
			for (const auto &element : match.match_stages[stage_index].patterns[0].elements)
				pipeline.available[element.binding_index] = true;
			if (stage_index > 0 && stage_index + 1 < match.match_stages.size()) {
				auto checked = make_uniq<SelectNode>();
				checked->from_table = std::move(pipeline.from);
				checked->where_clause = And(std::move(pipeline.filters));
				auto alias = "gql_cycle_branch_" + to_string(stage_index);
				for (idx_t binding = 0; binding < pipeline.available.size(); binding++) {
					if (!pipeline.available[binding])
						continue;
					auto column = "binding_" + to_string(binding);
					checked->select_list.push_back(
					    Aliased(Column(identities[binding].table_alias, identities[binding].column_name), column));
					identities[binding] = {alias, column};
				}
				auto boundary = make_uniq<LimitModifier>();
				boundary->offset = Constant(Value::BIGINT(0));
				checked->modifiers.push_back(std::move(boundary));
				auto statement = make_uniq<SelectStatement>();
				statement->node = std::move(checked);
				pipeline.from = make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
			}
		}
	}

	for (auto &set : vertex_sets) {
		vector<unique_ptr<ParsedExpression>> conditions;
		conditions.push_back(Equal(Column(identities[set.binding].table_alias, identities[set.binding].column_name),
		                           Column(set.ids->alias.GetIdentifierName(), "id")));
		AppendJoin(pipeline.from, std::move(set.ids), JoinType::INNER, std::move(conditions));
	}
	auto select = make_uniq<SelectNode>();
	for (auto &entry : top_ctes) {
		select->cte_map.map[Identifier(entry.first)] = std::move(entry.second);
	}
	select->from_table = std::move(pipeline.from);
	DeferIdentityInequalities(pipeline.filters, *select->from_table, graph);
	select->where_clause = And(std::move(pipeline.filters));
	AppendProjections(*select, match.projections, match.projection_names, property_aliases, identities, graph,
	                  match.binding_types);
	return FinalizeMatchSelect(std::move(select), match.projections, match.projection_names, match.modifiers, false);
}

// DuckDB materializes each decorrelated lateral frontier as a CTE by default,
// which is expensive to rewrite and hides join filters from the scans below it.
// MATCH lowers to many lateral sources, so plan this statement with plain delim
// joins, unless the user chose a value. Other statements keep their setting.
struct GqlMatchPlannerSettings : ClientContextState {
	bool overridden = false;

	void Apply(ClientContext &context) {
		auto &settings = ClientConfig::GetConfig(context).user_settings;
		const auto setting = DelimJoinAsCteSetting::SettingIndex;
		if (settings.IsSet(setting) || DBConfig::GetConfig(context).user_settings.IsSet(setting)) {
			return;
		}
		settings.SetUserSetting(setting, Value::BOOLEAN(false));
		overridden = true;
	}

	void QueryEnd(ClientContext &context) override {
		if (overridden) {
			ClientConfig::GetConfig(context).user_settings.ClearSetting(DelimJoinAsCteSetting::SettingIndex);
			overridden = false;
		}
	}
};

static void ApplyMatchPlannerSettings(ClientContext &context) {
	context.registered_state->GetOrCreate<GqlMatchPlannerSettings>("gql_match_planner_settings")->Apply(context);
}

static unique_ptr<TableRef> RelationalMatchBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	auto graph_name = GqlGetSelectedGraph(context);
	if (graph_name.empty()) {
		throw InvalidInputException("No graph selected; use SESSION SET GRAPH before MATCH");
	}
	ApplyMatchPlannerSettings(context);
	GqlPlanReuseNoteMatch(context);
	auto match = ReadMatchInput(input);
	GqlTableGraphBinding table_graph;
	if (!GqlTryLoadTableGraph(context, graph_name, table_graph)) {
		throw InvalidInputException("Graph '%s' has no native tables; load it with COPY GRAPH before MATCH",
		                            graph_name);
	}
	// A prepared LIVE query must capture a fresh source version on execution.
	if (table_graph.cached_reference_ids && input.binder) {
		input.binder->SetAlwaysRequireRebind();
	}
	if (table_graph.keyed_ids) {
		GqlSetTopologySource(context, graph_name, table_graph);
	}
	// DuckDB binds a CTE when it is first read, which may be after this call. Planning this MATCH needs
	// the estimates of the one it reads its seeds from.
	for (const auto &seed : match.external_seeds) {
		auto cte = input.binder
		               ? input.binder->GetCTEBinding(BindingAlias(Identifier(), Identifier(seed.second.cte_name)))
		               : nullptr;
		if (cte && cte->CanBeReferenced()) {
			cte->Reference();
		}
	}
	return TableBackedMatch(context, graph_name, table_graph, match);
}

TableFunction GqlRelationalMatchFunction() {
	TableFunction function("gql_match_relational",
	                       {LogicalType::UTINYINT,
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::UTINYINT),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::BOOLEAN),
	                        LogicalType::LIST(LogicalType::BOOLEAN),
	                        LogicalType::LIST(LogicalType::BOOLEAN),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::UTINYINT),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::UBIGINT,
	                        LogicalType::LIST(GqlExpressionProgramType()),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(GqlExpressionProgramType()),
	                        LogicalType::BOOLEAN,
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::BOOLEAN),
	                        LogicalType::LIST(LogicalType::UTINYINT),
	                        LogicalType::BOOLEAN,
	                        LogicalType::UBIGINT,
	                        LogicalType::BOOLEAN,
	                        LogicalType::UBIGINT,
	                        LogicalType::LIST(LogicalType::UTINYINT),
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::LIST(LogicalType::UBIGINT)),
	                        LogicalType::UBIGINT},
	                       nullptr, nullptr);
	function.bind_replace = RelationalMatchBindReplace;
	return function;
}

TableFunction GqlRecursiveMatchFunction() {
	TableFunction function("gql_match_recursive",
	                       {LogicalType::UBIGINT,
	                        LogicalType::UBIGINT,
	                        LogicalType::UBIGINT,
	                        LogicalType::UBIGINT,
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::BOOLEAN,
	                        LogicalType::UBIGINT,
	                        LogicalType::LIST(GqlExpressionProgramType()),
	                        LogicalType::LIST(LogicalType::VARCHAR),
	                        LogicalType::LIST(GqlExpressionProgramType()),
	                        LogicalType::BOOLEAN,
	                        LogicalType::BOOLEAN,
	                        LogicalType::LIST(LogicalType::UBIGINT),
	                        LogicalType::LIST(LogicalType::BOOLEAN),
	                        LogicalType::LIST(LogicalType::UTINYINT),
	                        LogicalType::BOOLEAN,
	                        LogicalType::UBIGINT,
	                        LogicalType::BOOLEAN,
	                        LogicalType::UBIGINT},
	                       nullptr, nullptr);
	function.bind_replace = RecursiveMatchBindReplace;
	return function;
}

} // namespace duckdb
