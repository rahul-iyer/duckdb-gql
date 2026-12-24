#include "gql_binder.hpp"

#include "gql_algorithms.hpp"
#include "gql_catalog.hpp"
#include "gql_optimizer.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

static constexpr idx_t GQL_MAX_FINITE_PATH_ALTERNATIVES = 64;

static bool IsNumeric(GqlTypeId type) {
	return type == GqlTypeId::INTEGER || type == GqlTypeId::ELEMENT_ID || type == GqlTypeId::DECIMAL ||
	       type == GqlTypeId::DOUBLE || type == GqlTypeId::PROPERTY_VALUE;
}

static bool IsBoolean(GqlTypeId type) {
	return type == GqlTypeId::BOOLEAN || type == GqlTypeId::PROPERTY_VALUE;
}

static bool IsScalar(GqlTypeId type) {
	return type != GqlTypeId::UNKNOWN && type != GqlTypeId::NODE && type != GqlTypeId::EDGE && type != GqlTypeId::PATH;
}

static bool ContainsAggregate(const GqlBoundExpression &expression) {
	if (expression.aggregate) {
		return true;
	}
	if (expression.left && ContainsAggregate(*expression.left)) {
		return true;
	}
	if (expression.right && ContainsAggregate(*expression.right)) {
		return true;
	}
	for (const auto &argument : expression.arguments) {
		if (ContainsAggregate(*argument)) {
			return true;
		}
	}
	return false;
}

static bool ExpressionsEqual(const GqlBoundExpression &left, const GqlBoundExpression &right) {
	if (left.expression_type != right.expression_type || left.binding_index != right.binding_index ||
	    left.literal.type != right.literal.type || left.literal.value != right.literal.value ||
	    left.property != right.property || left.unary_operator != right.unary_operator ||
	    left.binary_operator != right.binary_operator || left.function_name != right.function_name ||
	    left.aggregate != right.aggregate || left.distinct != right.distinct || left.negated != right.negated ||
	    static_cast<bool>(left.left) != static_cast<bool>(right.left) ||
	    static_cast<bool>(left.right) != static_cast<bool>(right.right) ||
	    left.arguments.size() != right.arguments.size()) {
		return false;
	}
	if (left.left && !ExpressionsEqual(*left.left, *right.left)) {
		return false;
	}
	if (left.right && !ExpressionsEqual(*left.right, *right.right)) {
		return false;
	}
	for (idx_t index = 0; index < left.arguments.size(); index++) {
		if (!ExpressionsEqual(*left.arguments[index], *right.arguments[index])) {
			return false;
		}
	}
	return true;
}

//! Reads a field of a node or edge value that came from FOR or from the statement before NEXT.
static shared_ptr<GqlBoundExpression> ExternalElementField(shared_ptr<GqlBoundExpression> element, const string &field,
                                                           GqlType type) {
	auto name = make_shared_ptr<GqlBoundExpression>();
	name->expression_type = GqlExpressionType::LITERAL;
	name->literal = {GqlLiteralType::STRING, field};
	name->result_type = {GqlTypeId::STRING, false};
	auto result = make_shared_ptr<GqlBoundExpression>();
	result->expression_type = GqlExpressionType::FUNCTION;
	result->function_name = "struct_extract";
	result->result_type = type;
	result->source = element->source;
	result->arguments.push_back(std::move(element));
	result->arguments.push_back(std::move(name));
	return result;
}

static shared_ptr<GqlBoundExpression> ExternalElementId(shared_ptr<GqlBoundExpression> element) {
	auto field = element->result_type.id == GqlTypeId::NODE ? "vertex_id" : "edge_id";
	return ExternalElementField(std::move(element), field, {GqlTypeId::ELEMENT_ID, true});
}

//! FOR references use slots from here on, so they never equal a graph binding index.
static constexpr idx_t GQL_FOR_SLOT_BASE = idx_t(1) << 40;
//! Columns of the result a NEXT statement reads use FOR slots from here on.
static constexpr idx_t GQL_NEXT_INPUT_SLOT = idx_t(1) << 20;

static bool ContainsForReference(const GqlBoundExpression &expression) {
	if (expression.expression_type == GqlExpressionType::VARIABLE_REFERENCE &&
	    expression.binding_source == GqlBinding::Source::FOR) {
		return true;
	}
	for (const auto &child : {expression.left, expression.right}) {
		if (child && ContainsForReference(*child)) {
			return true;
		}
	}
	for (const auto &argument : expression.arguments) {
		if (ContainsForReference(*argument)) {
			return true;
		}
	}
	return false;
}

//! Moves each largest subexpression that reads neither a FOR variable nor an aggregate into
//! the per-match inputs, and renumbers FOR references to follow the inputs.
static bool IsOptionalGraphLeaf(const GqlBoundExpression &expression) {
	switch (expression.expression_type) {
	case GqlExpressionType::VARIABLE_REFERENCE:
	case GqlExpressionType::PROPERTY_REFERENCE:
	case GqlExpressionType::ELEMENT_ID:
	case GqlExpressionType::LABELED:
		return true;
	case GqlExpressionType::FUNCTION:
		return expression.function_name == "__gql_labels" || expression.function_name == "__gql_type" ||
		       expression.function_name == "__gql_keys" || expression.function_name == "__gql_properties" ||
		       expression.function_name == "path_length" || expression.function_name == "__gql_path_values";
	default:
		return false;
	}
}

static shared_ptr<GqlBoundExpression> ExtractForInputs(const shared_ptr<GqlBoundExpression> &expression,
                                                       vector<GqlBoundProjection> &inputs,
                                                       vector<Value> &input_programs,
                                                       bool optional_leaves_only = false) {
	if (expression->expression_type == GqlExpressionType::LITERAL ||
	    (expression->expression_type == GqlExpressionType::VARIABLE_REFERENCE &&
	     expression->binding_source == GqlBinding::Source::FOR)) {
		return expression;
	}
	if (!ContainsForReference(*expression) && !ContainsAggregate(*expression) &&
	    (!optional_leaves_only || IsOptionalGraphLeaf(*expression))) {
		auto program = GqlSerializeExpression(*expression);
		idx_t index = 0;
		while (index < input_programs.size() && !Value::NotDistinctFrom(program, input_programs[index])) {
			index++;
		}
		if (index == inputs.size()) {
			inputs.push_back({expression, "__gql_for_input_" + to_string(index), expression->source});
			input_programs.push_back(std::move(program));
		}
		auto reference = make_shared_ptr<GqlBoundExpression>();
		reference->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
		reference->result_type = expression->result_type;
		reference->binding_index = index;
		reference->source = expression->source;
		return reference;
	}
	auto result = make_shared_ptr<GqlBoundExpression>(*expression);
	if (expression->left) {
		result->left = ExtractForInputs(expression->left, inputs, input_programs, optional_leaves_only);
	}
	if (expression->right) {
		result->right = ExtractForInputs(expression->right, inputs, input_programs, optional_leaves_only);
	}
	result->arguments.clear();
	for (const auto &argument : expression->arguments) {
		result->arguments.push_back(ExtractForInputs(argument, inputs, input_programs, optional_leaves_only));
	}
	return result;
}

static void RenumberForReferences(GqlBoundExpression &expression, idx_t first_input_column, idx_t first_for_column) {
	if (expression.expression_type == GqlExpressionType::VARIABLE_REFERENCE &&
	    expression.binding_source == GqlBinding::Source::FOR) {
		auto slot = expression.binding_index - GQL_FOR_SLOT_BASE;
		expression.binding_index =
		    slot >= GQL_NEXT_INPUT_SLOT ? first_input_column + slot - GQL_NEXT_INPUT_SLOT : first_for_column + slot;
		expression.binding_source = GqlBinding::Source::GRAPH;
	}
	for (auto &child : {expression.left, expression.right}) {
		if (child) {
			RenumberForReferences(*child, first_input_column, first_for_column);
		}
	}
	for (auto &argument : expression.arguments) {
		RenumberForReferences(*argument, first_input_column, first_for_column);
	}
}

//! Copies an expression tree so renumbering one use leaves shared subtrees intact.
static shared_ptr<GqlBoundExpression> CopyExpression(const shared_ptr<GqlBoundExpression> &expression) {
	auto result = make_shared_ptr<GqlBoundExpression>(*expression);
	if (expression->left) {
		result->left = CopyExpression(expression->left);
	}
	if (expression->right) {
		result->right = CopyExpression(expression->right);
	}
	for (auto &argument : result->arguments) {
		argument = CopyExpression(argument);
	}
	return result;
}

static GqlType LiteralType(const GqlLiteral &literal) {
	switch (literal.type) {
	case GqlLiteralType::NULL_VALUE:
		return {GqlTypeId::NULL_VALUE, true};
	case GqlLiteralType::BOOLEAN:
		return {GqlTypeId::BOOLEAN, false};
	case GqlLiteralType::INTEGER:
		return {GqlTypeId::INTEGER, false};
	case GqlLiteralType::DECIMAL:
		return {GqlTypeId::DECIMAL, false};
	case GqlLiteralType::DOUBLE:
		return {GqlTypeId::DOUBLE, false};
	case GqlLiteralType::STRING:
		return {GqlTypeId::STRING, false};
	case GqlLiteralType::BYTE_STRING:
		return {GqlTypeId::BYTE_STRING, false};
	case GqlLiteralType::PARAMETER:
		// The value and its type are known only when the statement executes.
		return {GqlTypeId::PROPERTY_VALUE, true};
	}
	throw InternalException("Unknown GQL literal type");
}

static GqlType NumericResult(const GqlType &left, const GqlType &right) {
	GqlType result;
	if (left.id == GqlTypeId::PROPERTY_VALUE || right.id == GqlTypeId::PROPERTY_VALUE) {
		result.id = GqlTypeId::PROPERTY_VALUE;
	} else if (left.id == GqlTypeId::DOUBLE || right.id == GqlTypeId::DOUBLE) {
		result.id = GqlTypeId::DOUBLE;
	} else if (left.id == GqlTypeId::DECIMAL || right.id == GqlTypeId::DECIMAL) {
		result.id = GqlTypeId::DECIMAL;
	} else {
		result.id = GqlTypeId::INTEGER;
	}
	result.nullable = left.nullable || right.nullable;
	return result;
}

// Planners treat a quantified edge as a factor only when it is alone in its pattern. Edges of
// different types cannot be the same edge, so splitting at the shared vertices keeps the
// pattern's answers. The rest would need trail checks across the factors, and stay whole.
static void SplitQuantifiedPattern(GqlBoundPattern pattern, bool can_split, vector<GqlBoundPattern> &result) {
	bool has_quantified = false;
	unordered_set<string> labels;
	idx_t edges = 0;
	for (idx_t index = 1; index < pattern.elements.size(); index += 2) {
		const auto &edge = pattern.elements[index];
		has_quantified = has_quantified || edge.quantified;
		can_split = can_split && edge.labels.size() == 1 && !edge.shortest;
		if (edge.labels.size() == 1) {
			labels.insert(StringUtil::Lower(edge.labels[0]));
		}
		edges++;
	}
	if (!has_quantified || edges < 2 || !can_split || labels.size() != edges) {
		result.push_back(std::move(pattern));
		return;
	}
	for (idx_t index = 1; index < pattern.elements.size(); index += 2) {
		GqlBoundPattern part;
		part.optional = pattern.optional;
		part.optional_stage = pattern.optional_stage;
		part.source = pattern.source;
		part.elements = {pattern.elements[index - 1], pattern.elements[index], pattern.elements[index + 1]};
		result.push_back(std::move(part));
	}
}

void GqlBinder::ResetScopes() {
	scopes.clear();
	scopes.emplace_back();
	current_scope = 0;
}

void GqlBinder::PushScope() {
	if (current_scope == DConstants::INVALID_INDEX || current_scope >= scopes.size()) {
		throw InternalException("GQL binder has no active scope");
	}
	BindingScope scope;
	scope.parent = current_scope;
	scopes.push_back(std::move(scope));
	current_scope = scopes.size() - 1;
}

idx_t GqlBinder::FindBindingIndex(const string &name) const {
	auto scope_index = current_scope;
	while (scope_index != DConstants::INVALID_INDEX) {
		if (scope_index >= scopes.size()) {
			throw InternalException("GQL binder scope parent is invalid");
		}
		auto entry = scopes[scope_index].bindings.find(name);
		if (entry != scopes[scope_index].bindings.end()) {
			return entry->second;
		}
		scope_index = scopes[scope_index].parent;
	}
	return DConstants::INVALID_INDEX;
}

idx_t GqlBinder::DefineBinding(GqlBinding binding) {
	if (current_scope == DConstants::INVALID_INDEX || current_scope >= scopes.size()) {
		throw InternalException("GQL binder has no active scope");
	}
	auto binding_index = bindings.size();
	auto incoming = for_variables.find(binding.name);
	if (incoming != for_variables.end()) {
		// A pattern may match an incoming node or edge again: the graph element must be that one.
		const bool element = binding.binding_source == GqlBinding::Source::GRAPH &&
		                     (binding.type.id == GqlTypeId::NODE || binding.type.id == GqlTypeId::EDGE) &&
		                     incoming->second.type.id == binding.type.id;
		if (!element) {
			throw BinderException("GQL variable '%s' is already defined by FOR or by the statement before NEXT",
			                      binding.name);
		}
		auto external = make_shared_ptr<GqlBoundExpression>();
		external->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
		external->binding_source = GqlBinding::Source::FOR;
		external->binding_index = GQL_FOR_SLOT_BASE + incoming->second.slot;
		external->result_type = incoming->second.type;
		auto graph_element = make_shared_ptr<GqlBoundExpression>();
		graph_element->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
		graph_element->binding_index = binding.index;
		graph_element->result_type = binding.type;
		auto graph_id = make_shared_ptr<GqlBoundExpression>();
		graph_id->expression_type = GqlExpressionType::ELEMENT_ID;
		graph_id->binding_index = binding.index;
		graph_id->result_type = {GqlTypeId::ELEMENT_ID, false};
		graph_id->left = std::move(graph_element);
		auto join = make_shared_ptr<GqlBoundExpression>();
		join->expression_type = GqlExpressionType::BINARY;
		join->binary_operator = GqlBinaryOperator::EQUAL;
		join->result_type = {GqlTypeId::BOOLEAN, true};
		join->left = std::move(graph_id);
		join->right = ExternalElementId(std::move(external));
		external_joins.push_back(std::move(join));
		if (binding.type.id == GqlTypeId::NODE && incoming->second.slot >= GQL_NEXT_INPUT_SLOT) {
			external_node_seeds.push_back({binding.index, incoming->second.slot - GQL_NEXT_INPUT_SLOT, "", "", ""});
		}
	}
	if (!scopes[current_scope].bindings.emplace(binding.name, binding_index).second) {
		throw BinderException("GQL binding variable '%s' is already defined", binding.name);
	}
	bindings.push_back(std::move(binding));
	return binding_index;
}

idx_t GqlBinder::ResolveIndex(const GqlIdentifier &identifier) const {
	auto binding_index = FindBindingIndex(identifier.value);
	if (binding_index == DConstants::INVALID_INDEX) {
		throw BinderException("GQL binding variable '%s' is not defined (line %llu, column "
		                      "%llu)",
		                      identifier.value, static_cast<unsigned long long>(identifier.source.start_line),
		                      static_cast<unsigned long long>(identifier.source.start_column));
	}
	return binding_index;
}

GqlBinding &GqlBinder::Resolve(const GqlIdentifier &identifier) {
	return bindings[ResolveIndex(identifier)];
}

const GqlExpression &GqlBinder::ResolveValueExpression(const GqlExpression &expression) const {
	if (expression.type == GqlExpressionType::VARIABLE_REFERENCE) {
		auto entry = let_bindings.find(expression.variable.value);
		if (entry != let_bindings.end()) {
			return ResolveValueExpression(*entry->second);
		}
		return expression;
	}
	if (expression.type != GqlExpressionType::PROPERTY_REFERENCE || !expression.left) {
		return expression;
	}
	auto &receiver = ResolveValueExpression(*expression.left);
	if (receiver.type != GqlExpressionType::RECORD_CONSTRUCTOR ||
	    receiver.field_names.size() != receiver.arguments.size()) {
		return expression;
	}
	for (idx_t field_index = 0; field_index < receiver.field_names.size(); field_index++) {
		if (receiver.field_names[field_index].value == expression.property.value) {
			return ResolveValueExpression(*receiver.arguments[field_index]);
		}
	}
	throw BinderException("GQL LET record field '%s' does not exist", expression.property.value);
}

void GqlBinder::ValidateLetExpression(const GqlExpression &expression) {
	auto &resolved = ResolveValueExpression(expression);
	if (resolved.type == GqlExpressionType::LIST_CONSTRUCTOR ||
	    resolved.type == GqlExpressionType::RECORD_CONSTRUCTOR) {
		for (const auto &child : resolved.arguments) {
			ValidateLetExpression(*child);
		}
		return;
	}
	BindExpression(resolved);
}

shared_ptr<GqlBoundExpression> GqlBinder::BindExpression(const GqlExpression &expression) {
	auto &resolved = ResolveValueExpression(expression);
	if (&resolved != &expression) {
		return BindExpression(resolved);
	}
	auto result = make_shared_ptr<GqlBoundExpression>();
	result->expression_type = expression.type;
	result->literal = expression.literal;
	result->property = expression.property.value;
	result->unary_operator = expression.unary_operator;
	result->binary_operator = expression.binary_operator;
	result->function_name = expression.function_name;
	result->aggregate = expression.aggregate;
	result->distinct = expression.distinct;
	result->negated = expression.negated;
	result->source = expression.source;

	switch (expression.type) {
	case GqlExpressionType::LITERAL:
		result->result_type = LiteralType(expression.literal);
		return result;
	case GqlExpressionType::LIST_CONSTRUCTOR:
		// DELETE targets inspect the unbound constructor, so this is a value.
		result->expression_type = GqlExpressionType::FUNCTION;
		result->function_name = "__gql_list";
		for (const auto &argument : expression.arguments) {
			auto bound = BindExpression(*argument);
			if (!IsScalar(bound->result_type.id) && bound->result_type.id != GqlTypeId::LIST) {
				throw BinderException("GQL list values require scalar elements");
			}
			result->arguments.push_back(std::move(bound));
		}
		result->result_type = {GqlTypeId::LIST, false};
		return result;
	case GqlExpressionType::RECORD_CONSTRUCTOR:
		throw BinderException("GQL record constructors are currently supported only as DELETE targets");
	case GqlExpressionType::VARIABLE_REFERENCE: {
		for (idx_t idx = lambda_variables.size(); idx-- > 0;) {
			if (lambda_variables[idx] == expression.variable.value) {
				auto ref = make_shared_ptr<GqlBoundExpression>();
				ref->expression_type = GqlExpressionType::FUNCTION;
				ref->function_name = "__gql_lambda_var";
				ref->source = expression.source;
				auto var_lit = make_shared_ptr<GqlBoundExpression>();
				var_lit->expression_type = GqlExpressionType::LITERAL;
				var_lit->literal = {GqlLiteralType::STRING, expression.variable.value};
				var_lit->result_type = {GqlTypeId::STRING, false};
				var_lit->source = expression.source;
				ref->arguments.push_back(std::move(var_lit));
				ref->result_type = {GqlTypeId::PROPERTY_VALUE, true};
				return ref;
			}
		}
		// A pattern that rebinds an incoming element shadows it with the joined graph element.
		auto for_variable = for_variables.find(expression.variable.value);
		if (for_variable != for_variables.end() &&
		    FindBindingIndex(expression.variable.value) == DConstants::INVALID_INDEX) {
			result->binding_source = GqlBinding::Source::FOR;
			result->binding_index = GQL_FOR_SLOT_BASE + for_variable->second.slot;
			result->result_type = for_variable->second.type;
			if (!for_variable->second.offset) {
				return result;
			}
			// WITH OFFSET counts from zero.
			auto one = make_shared_ptr<GqlBoundExpression>();
			one->expression_type = GqlExpressionType::LITERAL;
			one->literal = {GqlLiteralType::INTEGER, "1"};
			one->result_type = {GqlTypeId::INTEGER, false};
			auto offset = make_shared_ptr<GqlBoundExpression>();
			offset->expression_type = GqlExpressionType::BINARY;
			offset->binary_operator = GqlBinaryOperator::SUBTRACT;
			offset->result_type = {GqlTypeId::INTEGER, false};
			offset->source = expression.source;
			offset->left = std::move(result);
			offset->right = std::move(one);
			return offset;
		}
		auto binding_index = ResolveIndex(expression.variable);
		auto &binding = bindings[binding_index];
		if (binding.type.id == GqlTypeId::PATH) {
			auto path = path_bindings.find(binding_index);
			if (path == path_bindings.end()) {
				throw InternalException("GQL path binding is missing its elements");
			}
			result->expression_type = GqlExpressionType::FUNCTION;
			result->function_name = "__gql_path";
			for (const auto &element : path->second) {
				auto argument = make_shared_ptr<GqlBoundExpression>();
				argument->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
				argument->binding_index = element.binding_index;
				argument->result_type = {element.type == GqlPatternElementType::VERTEX ? GqlTypeId::NODE
				                                                                       : GqlTypeId::EDGE,
				                         binding.type.nullable};
				argument->source = element.source;
				result->arguments.push_back(std::move(argument));
			}
			result->result_type = binding.type;
			return result;
		}
		result->binding_index = binding.index;
		result->binding_source = binding.binding_source;
		result->result_type = binding.type;
		return result;
	}
	case GqlExpressionType::PROPERTY_REFERENCE:
		if (!expression.left) {
			throw InternalException("GQL property expression has no receiver");
		}
		result->left = BindExpression(*expression.left);
		if (result->left->result_type.id != GqlTypeId::NODE && result->left->result_type.id != GqlTypeId::EDGE) {
			throw BinderException("GQL property receiver must be a node or edge");
		}
		if (result->left->binding_source == GqlBinding::Source::FOR) {
			return ExternalElementField(result->left, expression.property.value, {GqlTypeId::PROPERTY_VALUE, true});
		}
		result->binding_index = result->left->binding_index;
		result->result_type = {GqlTypeId::PROPERTY_VALUE, true};
		return result;
	case GqlExpressionType::ELEMENT_ID:
		if (!expression.left) {
			throw InternalException("GQL element_id expression has no argument");
		}
		result->left = BindExpression(*expression.left);
		if (result->left->result_type.id != GqlTypeId::NODE && result->left->result_type.id != GqlTypeId::EDGE) {
			throw BinderException("GQL element_id argument must be a node or edge");
		}
		if (result->left->binding_source == GqlBinding::Source::FOR) {
			return ExternalElementId(result->left);
		}
		result->binding_index = result->left->binding_index;
		result->result_type = {GqlTypeId::ELEMENT_ID, result->left->result_type.nullable};
		return result;
	case GqlExpressionType::FUNCTION: {
		if (auto predicate = BindElementPredicate(expression)) {
			return predicate;
		}
		auto raw_name = StringUtil::Lower(expression.function_name);
		if (raw_name == "__gql_list_filter" || raw_name == "__gql_list_transform") {
			if (expression.arguments.size() != 3 || expression.arguments[1]->type != GqlExpressionType::LITERAL ||
			    expression.arguments[1]->literal.type != GqlLiteralType::STRING) {
				throw InternalException("Invalid GQL list lambda expression");
			}
			auto bound_list = BindExpression(*expression.arguments[0]);
			const auto list_type = bound_list->result_type.id;
			if (list_type != GqlTypeId::LIST && list_type != GqlTypeId::PROPERTY_VALUE &&
			    list_type != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL list comprehension or quantifier requires a list");
			}
			auto bound_var = BindExpression(*expression.arguments[1]);
			const auto &var_name = expression.arguments[1]->literal.value;
			struct LambdaScope {
				vector<string> &vars;
				~LambdaScope() {
					vars.pop_back();
				}
			};
			lambda_variables.push_back(var_name);
			LambdaScope guard {lambda_variables};
			auto bound_body = BindExpression(*expression.arguments[2]);
			result->function_name = raw_name;
			result->arguments.push_back(std::move(bound_list));
			result->arguments.push_back(std::move(bound_var));
			result->arguments.push_back(std::move(bound_body));
			result->result_type = {GqlTypeId::LIST, result->arguments[0]->result_type.nullable};
			return result;
		}
		for (const auto &argument : expression.arguments) {
			auto bound = BindExpression(*argument);
			if (expression.aggregate && ContainsAggregate(*bound)) {
				throw BinderException("Nested GQL aggregate functions are not supported");
			}
			result->arguments.push_back(std::move(bound));
		}
		auto name = StringUtil::Lower(expression.function_name);
		if (StringUtil::StartsWith(name, "__gql_cast_")) {
			if (result->arguments.size() != 1 || !IsScalar(result->arguments[0]->result_type.id) ||
			    result->arguments[0]->result_type.id == GqlTypeId::LIST) {
				throw BinderException("GQL CAST requires one scalar argument");
			}
			result->result_type = {
			    name == "__gql_cast_integer"  ? GqlTypeId::INTEGER
			    : name == "__gql_cast_float"  ? GqlTypeId::DOUBLE
			    : name == "__gql_cast_string" ? GqlTypeId::STRING
			    : (name == "__gql_cast_date" || name == "__gql_cast_timestamp" || name == "__gql_cast_time")
			        ? GqlTypeId::PROPERTY_VALUE
			        : GqlTypeId::BOOLEAN,
			    result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "__gql_elements") {
			throw NotImplementedException("GQL ELEMENTS as a value; use [n IN NODES(p) | n.property]");
		}
		if (name == "__gql_path_values") {
			if (result->arguments.size() != 2 || result->arguments[0]->result_type.id != GqlTypeId::PATH) {
				throw BinderException("GQL path node values require a named path");
			}
			result->result_type = {GqlTypeId::LIST, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "__gql_case") {
			GqlType type {GqlTypeId::NULL_VALUE, true};
			for (idx_t index = 0; index < result->arguments.size(); index++) {
				const auto &argument_type = result->arguments[index]->result_type;
				const bool condition = index % 2 == 0 && index + 1 < result->arguments.size();
				if (condition) {
					if (argument_type.id != GqlTypeId::BOOLEAN && argument_type.id != GqlTypeId::PROPERTY_VALUE &&
					    argument_type.id != GqlTypeId::NULL_VALUE) {
						throw BinderException("GQL CASE WHEN requires a boolean condition");
					}
				} else if (argument_type.id == GqlTypeId::NULL_VALUE || argument_type.id == type.id) {
					continue;
				} else if (type.id == GqlTypeId::NULL_VALUE) {
					type = argument_type;
				} else if (IsNumeric(type.id) && IsNumeric(argument_type.id)) {
					type = NumericResult(type, argument_type);
				} else if (type.id == GqlTypeId::PROPERTY_VALUE || argument_type.id == GqlTypeId::PROPERTY_VALUE) {
					type.id = GqlTypeId::PROPERTY_VALUE;
				} else {
					throw BinderException("GQL CASE results have incompatible types");
				}
			}
			type.nullable = true;
			result->result_type = type;
			return result;
		}
		if (name == "collect_list") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL COLLECT_LIST requires one argument");
			}
			result->result_type = {GqlTypeId::LIST, false};
			return result;
		}
		if (name == "count") {
			// An element is null exactly when its ID is, and two elements are equal exactly when their
			// IDs are. Counting the ID reads no other column of the element.
			for (auto &argument : result->arguments) {
				const auto type = argument->result_type;
				if (argument->expression_type != GqlExpressionType::VARIABLE_REFERENCE ||
				    (type.id != GqlTypeId::NODE && type.id != GqlTypeId::EDGE)) {
					continue;
				}
				if (argument->binding_source == GqlBinding::Source::FOR) {
					argument = ExternalElementId(argument);
				} else if (argument->binding_source == GqlBinding::Source::GRAPH) {
					auto id = make_shared_ptr<GqlBoundExpression>();
					id->expression_type = GqlExpressionType::ELEMENT_ID;
					id->binding_index = argument->binding_index;
					id->result_type = {GqlTypeId::ELEMENT_ID, type.nullable};
					id->left = argument;
					argument = std::move(id);
				}
			}
			result->result_type = {GqlTypeId::INTEGER, false};
			return result;
		}
		if (name == "pi" || name == "random") {
			if (!result->arguments.empty()) {
				throw BinderException("GQL function '%s' takes no arguments", expression.function_name);
			}
			result->result_type = {GqlTypeId::DOUBLE, false};
			return result;
		}
		if (name == "current_date" || name == "current_timestamp" || name == "now") {
			if (!result->arguments.empty()) {
				throw BinderException("GQL function '%s' takes no arguments", expression.function_name);
			}
			result->result_type = {GqlTypeId::PROPERTY_VALUE, false};
			return result;
		}
		if (result->arguments.empty()) {
			throw BinderException("GQL function '%s' requires an argument", expression.function_name);
		}
		if (name == "coalesce") {
			result->result_type = {GqlTypeId::NULL_VALUE, true};
			for (const auto &argument : result->arguments) {
				if (argument->result_type.id == GqlTypeId::NULL_VALUE) {
					continue;
				}
				if (result->result_type.id == GqlTypeId::NULL_VALUE ||
				    (result->result_type.id == GqlTypeId::PROPERTY_VALUE &&
				     argument->result_type.id != GqlTypeId::PROPERTY_VALUE)) {
					result->result_type.id = argument->result_type.id;
				} else if (argument->result_type.id == GqlTypeId::PROPERTY_VALUE ||
				           result->result_type.id == argument->result_type.id) {
					// PROPERTY_VALUE is refined by any concrete peer type.
				} else if (IsNumeric(result->result_type.id) && IsNumeric(argument->result_type.id)) {
					result->result_type.id = NumericResult(result->result_type, argument->result_type).id;
				} else {
					throw BinderException("GQL COALESCE arguments must have compatible types");
				}
				result->result_type.nullable = result->result_type.nullable && argument->result_type.nullable;
			}
			return result;
		}
		if (name == "lower" || name == "upper" || name == "trim" || name == "ltrim" || name == "rtrim" ||
		    name == "left" || name == "right" || name == "nfc_normalize") {
			if (result->arguments[0]->result_type.id != GqlTypeId::STRING &&
			    result->arguments[0]->result_type.id != GqlTypeId::PROPERTY_VALUE &&
			    result->arguments[0]->result_type.id != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL function '%s' requires a string argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::STRING, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "starts_with" || name == "ends_with" || name == "contains") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function '%s' requires two string arguments", expression.function_name);
			}
			for (const auto &argument : result->arguments) {
				if (argument->result_type.id != GqlTypeId::STRING &&
				    argument->result_type.id != GqlTypeId::PROPERTY_VALUE &&
				    argument->result_type.id != GqlTypeId::NULL_VALUE) {
					throw BinderException("GQL function '%s' requires string arguments", expression.function_name);
				}
			}
			result->result_type = {GqlTypeId::BOOLEAN, result->arguments[0]->result_type.nullable ||
			                                               result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "substr") {
			if (result->arguments.size() < 2 || result->arguments.size() > 3) {
				throw BinderException("GQL function 'substr' requires two or three arguments");
			}
			if (result->arguments[0]->result_type.id != GqlTypeId::STRING &&
			    result->arguments[0]->result_type.id != GqlTypeId::PROPERTY_VALUE &&
			    result->arguments[0]->result_type.id != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL function 'substr' requires a string first argument");
			}
			for (idx_t index = 1; index < result->arguments.size(); index++) {
				if (!IsNumeric(result->arguments[index]->result_type.id) &&
				    result->arguments[index]->result_type.id != GqlTypeId::NULL_VALUE) {
					throw BinderException("GQL function 'substr' requires numeric position and length arguments");
				}
			}
			bool nullable = false;
			for (const auto &argument : result->arguments) {
				nullable = nullable || argument->result_type.nullable;
			}
			result->result_type = {GqlTypeId::STRING, nullable};
			return result;
		}
		if (name == "replace") {
			if (result->arguments.size() != 3) {
				throw BinderException("GQL function 'replace' requires three string arguments");
			}
			bool nullable = false;
			for (const auto &argument : result->arguments) {
				if (argument->result_type.id != GqlTypeId::STRING &&
				    argument->result_type.id != GqlTypeId::PROPERTY_VALUE &&
				    argument->result_type.id != GqlTypeId::NULL_VALUE) {
					throw BinderException("GQL function 'replace' requires string arguments");
				}
				nullable = nullable || argument->result_type.nullable;
			}
			result->result_type = {GqlTypeId::STRING, nullable};
			return result;
		}
		if (name == "string_split") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'string_split' requires two string arguments");
			}
			for (const auto &argument : result->arguments) {
				if (argument->result_type.id != GqlTypeId::STRING &&
				    argument->result_type.id != GqlTypeId::PROPERTY_VALUE &&
				    argument->result_type.id != GqlTypeId::NULL_VALUE) {
					throw BinderException("GQL function 'string_split' requires string arguments");
				}
			}
			result->result_type = {GqlTypeId::LIST, result->arguments[0]->result_type.nullable ||
			                                            result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "reverse") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL function 'reverse' requires one argument");
			}
			const auto arg_type = result->arguments[0]->result_type.id;
			if (arg_type == GqlTypeId::LIST) {
				result->function_name = "list_reverse";
				result->result_type = {GqlTypeId::LIST, result->arguments[0]->result_type.nullable};
				return result;
			}
			if (arg_type != GqlTypeId::STRING && arg_type != GqlTypeId::PROPERTY_VALUE &&
			    arg_type != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL function 'reverse' requires a string or list argument");
			}
			result->result_type = {GqlTypeId::STRING, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "list_contains") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'list_contains' requires two arguments");
			}
			const auto list_type = result->arguments[0]->result_type.id;
			if (list_type != GqlTypeId::LIST && list_type != GqlTypeId::PROPERTY_VALUE &&
			    list_type != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL IN requires a list right-hand operand");
			}
			if (!IsScalar(result->arguments[1]->result_type.id)) {
				throw BinderException("GQL IN requires a scalar left-hand operand");
			}
			result->result_type = {GqlTypeId::BOOLEAN, result->arguments[0]->result_type.nullable ||
			                                               result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "labels") {
			if (result->arguments.size() != 1 || result->arguments[0]->result_type.id != GqlTypeId::NODE) {
				throw BinderException("GQL function 'labels' requires one node argument");
			}
			auto &arg = result->arguments[0];
			if (arg->binding_source == GqlBinding::Source::FOR) {
				auto label_str = ExternalElementField(arg, "__gql_labels", {GqlTypeId::STRING, true});
				auto empty_str = make_shared_ptr<GqlBoundExpression>();
				empty_str->expression_type = GqlExpressionType::LITERAL;
				empty_str->literal = {GqlLiteralType::STRING, ""};
				empty_str->result_type = {GqlTypeId::STRING, false};
				auto is_empty = make_shared_ptr<GqlBoundExpression>();
				is_empty->expression_type = GqlExpressionType::BINARY;
				is_empty->binary_operator = GqlBinaryOperator::EQUAL;
				is_empty->left = label_str;
				is_empty->right = empty_str;
				is_empty->result_type = {GqlTypeId::BOOLEAN, true};
				auto empty_list = make_shared_ptr<GqlBoundExpression>();
				empty_list->expression_type = GqlExpressionType::FUNCTION;
				empty_list->function_name = "list_value";
				empty_list->result_type = {GqlTypeId::LIST, false};
				auto sep = make_shared_ptr<GqlBoundExpression>();
				sep->expression_type = GqlExpressionType::LITERAL;
				sep->literal = {GqlLiteralType::STRING, ";"};
				sep->result_type = {GqlTypeId::STRING, false};
				auto split = make_shared_ptr<GqlBoundExpression>();
				split->expression_type = GqlExpressionType::FUNCTION;
				split->function_name = "string_split";
				split->arguments = {label_str, sep};
				split->result_type = {GqlTypeId::LIST, true};
				auto is_null = make_shared_ptr<GqlBoundExpression>();
				is_null->expression_type = GqlExpressionType::IS_NULL;
				is_null->left = label_str;
				is_null->result_type = {GqlTypeId::BOOLEAN, false};
				auto null_val = make_shared_ptr<GqlBoundExpression>();
				null_val->expression_type = GqlExpressionType::LITERAL;
				null_val->literal = {GqlLiteralType::NULL_VALUE, ""};
				null_val->result_type = {GqlTypeId::NULL_VALUE, true};
				auto case_expr = make_shared_ptr<GqlBoundExpression>();
				case_expr->expression_type = GqlExpressionType::FUNCTION;
				case_expr->function_name = "__gql_case";
				case_expr->arguments = {is_null, null_val, is_empty, empty_list, split};
				case_expr->result_type = {GqlTypeId::LIST, true};
				return case_expr;
			}
			result->function_name = "__gql_labels";
			result->binding_index = arg->binding_index;
			result->result_type = {GqlTypeId::LIST, arg->result_type.nullable};
			return result;
		}
		if (name == "type") {
			if (result->arguments.size() != 1 || result->arguments[0]->result_type.id != GqlTypeId::EDGE) {
				throw BinderException("GQL function 'type' requires one edge argument");
			}
			auto &arg = result->arguments[0];
			if (arg->binding_source == GqlBinding::Source::FOR) {
				return ExternalElementField(arg, "__gql_type", {GqlTypeId::STRING, true});
			}
			result->function_name = "__gql_type";
			result->binding_index = arg->binding_index;
			result->result_type = {GqlTypeId::STRING, arg->result_type.nullable};
			return result;
		}
		if (name == "startnode" || name == "start_node" || name == "endnode" || name == "end_node") {
			if (result->arguments.size() != 1 || result->arguments[0]->result_type.id != GqlTypeId::EDGE) {
				throw BinderException("GQL function '%s' requires one edge argument", expression.function_name);
			}
			auto &arg = result->arguments[0];
			if (arg->binding_source != GqlBinding::Source::GRAPH) {
				throw NotImplementedException("GQL function '%s' on an edge from WITH/NEXT", expression.function_name);
			}
			auto it = edge_endpoints.find(arg->binding_index);
			if (it == edge_endpoints.end()) {
				throw BinderException("GQL function '%s' could not resolve edge endpoints", expression.function_name);
			}
			auto node_ref = make_shared_ptr<GqlBoundExpression>();
			node_ref->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
			node_ref->binding_source = GqlBinding::Source::GRAPH;
			node_ref->binding_index =
			    (name == "startnode" || name == "start_node") ? it->second.first : it->second.second;
			node_ref->result_type = {GqlTypeId::NODE, arg->result_type.nullable};
			node_ref->source = expression.source;
			return node_ref;
		}
		if (name == "keys" || name == "properties") {
			if (result->arguments.size() != 1 || (result->arguments[0]->result_type.id != GqlTypeId::NODE &&
			                                      result->arguments[0]->result_type.id != GqlTypeId::EDGE)) {
				throw BinderException("GQL function '%s' requires one node or edge argument", expression.function_name);
			}
			auto &arg = result->arguments[0];
			if (arg->binding_source != GqlBinding::Source::GRAPH) {
				throw NotImplementedException("GQL function '%s' on an element from WITH/NEXT",
				                              expression.function_name);
			}
			result->function_name = name == "keys" ? "__gql_keys" : "__gql_properties";
			result->binding_index = arg->binding_index;
			result->result_type = name == "keys" ? GqlType {GqlTypeId::LIST, arg->result_type.nullable}
			                                     : GqlType {GqlTypeId::PROPERTY_VALUE, arg->result_type.nullable};
			return result;
		}
		if (name == "list_slice") {
			if (result->arguments.size() != 3) {
				throw BinderException("GQL function 'list_slice' requires three arguments");
			}
			const auto list_type = result->arguments[0]->result_type.id;
			if (list_type != GqlTypeId::LIST && list_type != GqlTypeId::PROPERTY_VALUE &&
			    list_type != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL list slice requires a list");
			}
			for (idx_t idx = 1; idx <= 2; idx++) {
				if (result->arguments[idx]->result_type.id != GqlTypeId::NULL_VALUE &&
				    !IsNumeric(result->arguments[idx]->result_type.id)) {
					throw BinderException("GQL list slice bounds must be numeric");
				}
			}
			result->result_type = {GqlTypeId::LIST, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "list_bool_and" || name == "list_bool_or") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL function '%s' requires one list argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::BOOLEAN, true};
			return result;
		}
		if (name == "list_extract") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'list_extract' requires two arguments");
			}
			const auto list_type = result->arguments[0]->result_type.id;
			if (list_type != GqlTypeId::LIST && list_type != GqlTypeId::PROPERTY_VALUE &&
			    list_type != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL list subscript requires a list");
			}
			if (!IsNumeric(result->arguments[1]->result_type.id)) {
				throw BinderException("GQL list subscript requires a numeric index");
			}
			result->result_type = {GqlTypeId::PROPERTY_VALUE, true};
			return result;
		}
		if (name == "list_concat") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'list_concat' requires two list arguments");
			}
			for (const auto &argument : result->arguments) {
				if (argument->result_type.id != GqlTypeId::LIST &&
				    argument->result_type.id != GqlTypeId::PROPERTY_VALUE &&
				    argument->result_type.id != GqlTypeId::NULL_VALUE) {
					throw BinderException("GQL function 'list_concat' requires list arguments");
				}
			}
			result->result_type = {GqlTypeId::LIST, result->arguments[0]->result_type.nullable ||
			                                            result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "len" || name == "size") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL function '%s' requires one argument", expression.function_name);
			}
			const auto arg_type = result->arguments[0]->result_type.id;
			if (arg_type != GqlTypeId::STRING && arg_type != GqlTypeId::LIST && arg_type != GqlTypeId::PROPERTY_VALUE &&
			    arg_type != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL function '%s' requires a string or list argument", expression.function_name);
			}
			result->function_name = "len";
			result->result_type = {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "generate_series") {
			if (result->arguments.size() < 2 || result->arguments.size() > 3) {
				throw BinderException("GQL function 'range' requires two or three numeric arguments");
			}
			for (const auto &argument : result->arguments) {
				if (!IsNumeric(argument->result_type.id)) {
					throw BinderException("GQL function 'range' requires numeric arguments");
				}
			}
			result->result_type = {GqlTypeId::LIST, false};
			return result;
		}
		if (name == "typeof") {
			result->result_type = {GqlTypeId::STRING, false};
			return result;
		}
		if (name == "char_length" || name == "length") {
			if (name == "length" && result->arguments.size() == 1 &&
			    result->arguments[0]->result_type.id == GqlTypeId::PATH) {
				result->function_name = "path_length";
				result->result_type = {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable};
				return result;
			}
			if (result->arguments[0]->result_type.id != GqlTypeId::STRING &&
			    result->arguments[0]->result_type.id != GqlTypeId::PROPERTY_VALUE) {
				throw BinderException("GQL function '%s' requires a string argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "octet_length") {
			if (result->arguments.size() != 1 || (result->arguments[0]->result_type.id != GqlTypeId::BYTE_STRING &&
			                                      result->arguments[0]->result_type.id != GqlTypeId::PROPERTY_VALUE &&
			                                      result->arguments[0]->result_type.id != GqlTypeId::NULL_VALUE)) {
				throw BinderException("GQL function '%s' requires a byte-string argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "path_length") {
			if (result->arguments.size() != 1 || result->arguments[0]->result_type.id != GqlTypeId::PATH) {
				throw BinderException("GQL function '%s' requires a path argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "exp" || name == "ln" || name == "log10" || name == "log2" || name == "cbrt" || name == "sin" ||
		    name == "cos" || name == "tan" || name == "asin" || name == "acos" || name == "atan" || name == "cot" ||
		    name == "radians" || name == "degrees") {
			if (result->arguments.size() != 1 || !IsNumeric(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL function '%s' requires one numeric argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::DOUBLE, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "isnan" || name == "isinf") {
			if (result->arguments.size() != 1 || !IsNumeric(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL function '%s' requires one numeric argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::BOOLEAN, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "pow" || name == "atan2") {
			if (result->arguments.size() != 2 || !IsNumeric(result->arguments[0]->result_type.id) ||
			    !IsNumeric(result->arguments[1]->result_type.id)) {
				throw BinderException("GQL function '%s' requires two numeric arguments", expression.function_name);
			}
			result->result_type = {GqlTypeId::DOUBLE, result->arguments[0]->result_type.nullable ||
			                                              result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "regexp_matches") {
			if (result->arguments.size() < 2 || result->arguments.size() > 3) {
				throw BinderException("GQL function 'regexp_matches' requires two or three arguments");
			}
			result->result_type = {GqlTypeId::BOOLEAN, result->arguments[0]->result_type.nullable ||
			                                               result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "regexp_replace") {
			if (result->arguments.size() < 3 || result->arguments.size() > 4) {
				throw BinderException("GQL function 'regexp_replace' requires three or four arguments");
			}
			result->result_type = {GqlTypeId::STRING, result->arguments[0]->result_type.nullable ||
			                                              result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "lpad" || name == "rpad") {
			if (result->arguments.size() != 3 || !IsNumeric(result->arguments[1]->result_type.id)) {
				throw BinderException("GQL function '%s' requires (string, length, pad)", expression.function_name);
			}
			result->result_type = {GqlTypeId::STRING, result->arguments[0]->result_type.nullable ||
			                                              result->arguments[2]->result_type.nullable};
			return result;
		}
		if (name == "strpos" || name == "instr") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function '%s' requires two string arguments", expression.function_name);
			}
			result->function_name = "strpos";
			result->result_type = {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable ||
			                                               result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "concat") {
			result->result_type = {GqlTypeId::STRING, false};
			return result;
		}
		if (name == "repeat") {
			if (result->arguments.size() != 2 || !IsNumeric(result->arguments[1]->result_type.id)) {
				throw BinderException("GQL function 'repeat' requires (string, count)");
			}
			result->result_type = {GqlTypeId::STRING, result->arguments[0]->result_type.nullable ||
			                                              result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "nullif") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'nullif' requires two arguments");
			}
			result->result_type = result->arguments[0]->result_type;
			result->result_type.nullable = true;
			return result;
		}
		if (name == "ifnull") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'ifnull' requires two arguments");
			}
			result->function_name = "coalesce";
			result->result_type = result->arguments[0]->result_type.id == GqlTypeId::NULL_VALUE
			                          ? result->arguments[1]->result_type
			                          : result->arguments[0]->result_type;
			result->result_type.nullable =
			    result->arguments[0]->result_type.nullable && result->arguments[1]->result_type.nullable;
			return result;
		}
		if (name == "list_sort" || name == "list_distinct" || name == "flatten") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL function '%s' requires one list argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::LIST, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "list_sum" || name == "list_avg" || name == "list_min" || name == "list_max") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL function '%s' requires one list argument", expression.function_name);
			}
			result->result_type = {GqlTypeId::PROPERTY_VALUE, true};
			return result;
		}
		if (name == "date_part") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'date_part' requires (part, temporal)");
			}
			result->result_type = {GqlTypeId::INTEGER, result->arguments[1]->result_type.nullable};
			return result;
		}
		if (name == "date_diff") {
			if (result->arguments.size() != 3) {
				throw BinderException("GQL function 'date_diff' requires (part, start, end)");
			}
			result->result_type = {GqlTypeId::INTEGER, result->arguments[1]->result_type.nullable ||
			                                               result->arguments[2]->result_type.nullable};
			return result;
		}
		if (name == "strftime") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL function 'strftime' requires (temporal, format)");
			}
			result->result_type = {GqlTypeId::STRING, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "epoch") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL function 'epoch' requires one temporal argument");
			}
			result->result_type = {GqlTypeId::DOUBLE, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "epoch_ms") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL function 'epoch_ms' requires one temporal argument");
			}
			result->result_type = {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "make_date") {
			if (result->arguments.size() != 3) {
				throw BinderException("GQL function 'make_date' requires (year, month, day)");
			}
			result->result_type = {GqlTypeId::PROPERTY_VALUE, true};
			return result;
		}
		if (name == "to_timestamp") {
			if (result->arguments.size() != 1 || !IsNumeric(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL function 'to_timestamp' requires one numeric argument");
			}
			result->result_type = {GqlTypeId::PROPERTY_VALUE, result->arguments[0]->result_type.nullable};
			return result;
		}
		if (name == "stddev_samp" || name == "stddev_pop" || name == "stddev" || name == "stdev" || name == "stdevp") {
			if (result->arguments.size() != 1 || !IsNumeric(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL aggregate '%s' requires one numeric argument", expression.function_name);
			}
			result->function_name = (name == "stddev_pop" || name == "stdevp") ? "stddev_pop" : "stddev_samp";
			result->aggregate = true;
			result->result_type = {GqlTypeId::DOUBLE, true};
			return result;
		}
		if (name == "quantile_cont" || name == "quantile_disc" || name == "percentile_cont" ||
		    name == "percentile_disc") {
			if (result->arguments.size() != 2 || !IsNumeric(result->arguments[0]->result_type.id) ||
			    !IsNumeric(result->arguments[1]->result_type.id)) {
				throw BinderException("GQL aggregate '%s' requires (numeric, percentile)", expression.function_name);
			}
			result->function_name =
			    (name == "quantile_disc" || name == "percentile_disc") ? "quantile_disc" : "quantile_cont";
			result->aggregate = true;
			result->result_type = (result->function_name == "quantile_cont")
			                          ? GqlType {GqlTypeId::DOUBLE, true}
			                          : GqlType {result->arguments[0]->result_type.id, true};
			return result;
		}
		if (name == "string_agg") {
			if (result->arguments.size() != 2) {
				throw BinderException("GQL aggregate 'string_agg' requires (string, separator)");
			}
			result->aggregate = true;
			result->result_type = {GqlTypeId::STRING, true};
			return result;
		}
		if (name == "bool_and" || name == "bool_or") {
			if (result->arguments.size() != 1) {
				throw BinderException("GQL aggregate '%s' requires one boolean argument", expression.function_name);
			}
			result->aggregate = true;
			result->result_type = {GqlTypeId::BOOLEAN, true};
			return result;
		}
		if (name == "any_value") {
			if (result->arguments.size() != 1 || !IsScalar(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL aggregate 'any_value' requires one scalar argument");
			}
			result->aggregate = true;
			result->result_type = result->arguments[0]->result_type;
			result->result_type.nullable = true;
			return result;
		}
		if (name == "abs" || name == "ceil" || name == "floor" || name == "sqrt" || name == "mod" || name == "round" ||
		    name == "sign") {
			if (!IsNumeric(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL function '%s' requires numeric arguments", expression.function_name);
			}
			if (name == "mod" && (result->arguments.size() != 2 || !IsNumeric(result->arguments[1]->result_type.id))) {
				throw BinderException("GQL function MOD requires two numeric arguments");
			}
			if (name == "round" && result->arguments.size() == 2 && !IsNumeric(result->arguments[1]->result_type.id)) {
				throw BinderException("GQL function ROUND requires numeric arguments");
			}
			result->result_type = name == "sign"
			                          ? GqlType {GqlTypeId::INTEGER, result->arguments[0]->result_type.nullable}
			                          : result->arguments[0]->result_type;
			return result;
		}
		if (name == "sum" || name == "avg") {
			if (!IsNumeric(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL aggregate '%s' requires a numeric argument", expression.function_name);
			}
			result->result_type = result->arguments[0]->result_type;
			result->result_type.nullable = true;
			return result;
		}
		if (name == "min" || name == "max") {
			if (!IsScalar(result->arguments[0]->result_type.id)) {
				throw BinderException("GQL aggregate '%s' requires a scalar argument", expression.function_name);
			}
			result->result_type = result->arguments[0]->result_type;
			result->result_type.nullable = true;
			return result;
		}
		throw NotImplementedException("GQL function '%s'", expression.function_name);
	}
	case GqlExpressionType::UNARY:
		if (!expression.left) {
			throw InternalException("GQL unary expression has no operand");
		}
		result->left = BindExpression(*expression.left);
		if (expression.unary_operator == GqlUnaryOperator::NOT) {
			if (!IsBoolean(result->left->result_type.id)) {
				throw BinderException("GQL NOT operand must be BOOLEAN");
			}
			result->result_type = {GqlTypeId::BOOLEAN, result->left->result_type.nullable};
		} else {
			if (!IsNumeric(result->left->result_type.id)) {
				throw BinderException("GQL signed operand must be numeric");
			}
			result->result_type = result->left->result_type;
		}
		return result;
	case GqlExpressionType::BINARY:
		if (!expression.left || !expression.right) {
			throw InternalException("GQL binary expression has a missing operand");
		}
		result->left = BindExpression(*expression.left);
		result->right = BindExpression(*expression.right);
		switch (expression.binary_operator) {
		case GqlBinaryOperator::MULTIPLY:
		case GqlBinaryOperator::DIVIDE:
		case GqlBinaryOperator::ADD:
		case GqlBinaryOperator::SUBTRACT:
			if (expression.binary_operator == GqlBinaryOperator::ADD &&
			    ((result->left->result_type.id == GqlTypeId::STRING &&
			      (result->right->result_type.id == GqlTypeId::STRING ||
			       result->right->result_type.id == GqlTypeId::PROPERTY_VALUE ||
			       result->right->result_type.id == GqlTypeId::NULL_VALUE)) ||
			     (result->right->result_type.id == GqlTypeId::STRING &&
			      (result->left->result_type.id == GqlTypeId::PROPERTY_VALUE ||
			       result->left->result_type.id == GqlTypeId::NULL_VALUE)))) {
				result->binary_operator = GqlBinaryOperator::CONCATENATE;
				result->result_type = {GqlTypeId::STRING,
				                       result->left->result_type.nullable || result->right->result_type.nullable};
				break;
			}
			if (!IsNumeric(result->left->result_type.id) || !IsNumeric(result->right->result_type.id)) {
				throw BinderException("GQL arithmetic operands must be numeric");
			}
			result->result_type = NumericResult(result->left->result_type, result->right->result_type);
			break;
		case GqlBinaryOperator::CONCATENATE:
			if ((result->left->result_type.id != GqlTypeId::STRING &&
			     result->left->result_type.id != GqlTypeId::PROPERTY_VALUE) ||
			    (result->right->result_type.id != GqlTypeId::STRING &&
			     result->right->result_type.id != GqlTypeId::PROPERTY_VALUE)) {
				throw BinderException("GQL concatenation operands must be strings");
			}
			result->result_type = {GqlTypeId::STRING,
			                       result->left->result_type.nullable || result->right->result_type.nullable};
			break;
		case GqlBinaryOperator::AND:
		case GqlBinaryOperator::OR:
		case GqlBinaryOperator::XOR:
			if (!IsBoolean(result->left->result_type.id) || !IsBoolean(result->right->result_type.id)) {
				throw BinderException("GQL Boolean operands must be BOOLEAN");
			}
			result->result_type = {GqlTypeId::BOOLEAN,
			                       result->left->result_type.nullable || result->right->result_type.nullable};
			break;
		case GqlBinaryOperator::EQUAL:
		case GqlBinaryOperator::NOT_EQUAL:
			if ((result->left->result_type.id == GqlTypeId::NODE && result->right->result_type.id == GqlTypeId::NODE) ||
			    (result->left->result_type.id == GqlTypeId::EDGE && result->right->result_type.id == GqlTypeId::EDGE)) {
				auto wrap_id = [](shared_ptr<GqlBoundExpression> operand) {
					if (operand->binding_source == GqlBinding::Source::FOR) {
						return ExternalElementId(std::move(operand));
					}
					auto id = make_shared_ptr<GqlBoundExpression>();
					id->expression_type = GqlExpressionType::ELEMENT_ID;
					id->binding_index = operand->binding_index;
					id->binding_source = operand->binding_source;
					id->result_type = {GqlTypeId::ELEMENT_ID, operand->result_type.nullable};
					id->source = operand->source;
					id->left = std::move(operand);
					return id;
				};
				result->left = wrap_id(std::move(result->left));
				result->right = wrap_id(std::move(result->right));
				result->result_type = {GqlTypeId::BOOLEAN,
				                       result->left->result_type.nullable || result->right->result_type.nullable};
				break;
			}
			if (!IsScalar(result->left->result_type.id) || !IsScalar(result->right->result_type.id)) {
				throw BinderException("GQL comparison operands must be scalar values");
			}
			result->result_type = {GqlTypeId::BOOLEAN,
			                       result->left->result_type.nullable || result->right->result_type.nullable};
			break;
		case GqlBinaryOperator::LESS_THAN:
		case GqlBinaryOperator::GREATER_THAN:
		case GqlBinaryOperator::LESS_THAN_OR_EQUAL:
		case GqlBinaryOperator::GREATER_THAN_OR_EQUAL:
			if (!IsScalar(result->left->result_type.id) || !IsScalar(result->right->result_type.id)) {
				throw BinderException("GQL comparison operands must be scalar values");
			}
			result->result_type = {GqlTypeId::BOOLEAN,
			                       result->left->result_type.nullable || result->right->result_type.nullable};
			break;
		}
		return result;
	case GqlExpressionType::IS_NULL:
		if (!expression.left) {
			throw InternalException("GQL null predicate has no operand");
		}
		result->left = BindExpression(*expression.left);
		result->result_type = {GqlTypeId::BOOLEAN, false};
		return result;
	case GqlExpressionType::LABELED:
		if (!expression.left) {
			throw InternalException("GQL labeled predicate has no element");
		}
		result->left = BindExpression(*expression.left);
		if (result->left->result_type.id != GqlTypeId::NODE && result->left->result_type.id != GqlTypeId::EDGE) {
			throw BinderException("GQL labeled predicate requires a node or edge");
		}
		result->binding_index = result->left->binding_index;
		result->result_type = {GqlTypeId::BOOLEAN, false};
		return result;
	}
	throw InternalException("Unknown GQL expression type");
}

static shared_ptr<GqlExpression> ElementPredicateNode(GqlExpressionType type, const GqlSourceRange &source) {
	auto result = make_shared_ptr<GqlExpression>();
	result->type = type;
	result->source = source;
	return result;
}

static shared_ptr<GqlExpression> ElementPredicateBinary(GqlBinaryOperator operation, shared_ptr<GqlExpression> left,
                                                        shared_ptr<GqlExpression> right) {
	auto result = ElementPredicateNode(GqlExpressionType::BINARY, left->source);
	result->binary_operator = operation;
	result->left = std::move(left);
	result->right = std::move(right);
	return result;
}

//! The DuckDB type names a scalar of a GQL type has, and for small integer types the range of its values.
struct GqlScalarTypeTest {
	vector<string> type_names;
	//! A prefix or suffix of the DuckDB type name instead, as DECIMAL(p,s) or INTEGER[].
	string prefix;
	string suffix;
	bool has_range = false;
	int64_t minimum = 0;
	int64_t maximum = 0;
};

static bool ScalarTypeTest(const string &type, GqlScalarTypeTest &test) {
	static const vector<string> INTEGERS {"TINYINT",  "SMALLINT",  "INTEGER",  "BIGINT",  "HUGEINT",
	                                      "UTINYINT", "USMALLINT", "UINTEGER", "UBIGINT", "UHUGEINT"};
	static const unordered_map<string, pair<int64_t, int64_t>> RANGES {
	    {"TINYINT", {-128, 127}},
	    {"SMALLINT", {-32768, 32767}},
	    {"INTEGER", {-2147483648LL, 2147483647}},
	    {"UTINYINT", {0, 255}},
	    {"USMALLINT", {0, 65535}},
	    {"UINTEGER", {0, 4294967295LL}},
	    {"UBIGINT", {0, NumericLimits<int64_t>::Maximum()}},
	    {"UHUGEINT", {0, NumericLimits<int64_t>::Maximum()}}};
	if (type == "LIST" || type == "ARRAY") {
		test.suffix = "[]";
		return true;
	}
	if (type == "RECORD") {
		test.prefix = "STRUCT";
		return true;
	}
	if (type == "DURATION") {
		test.type_names = {"INTERVAL"};
		return true;
	}
	string duck_type;
	try {
		duck_type = GqlTypedPropertyDuckType(type);
	} catch (std::exception &) {
		return false;
	}
	if (StringUtil::StartsWith(duck_type, "DECIMAL")) {
		test.prefix = "DECIMAL";
	} else if (duck_type == "FLOAT" || duck_type == "DOUBLE") {
		// Approximate numeric types match any approximate numeric value.
		test.type_names = {"FLOAT", "DOUBLE"};
	} else if (std::find(INTEGERS.begin(), INTEGERS.end(), duck_type) != INTEGERS.end()) {
		// An exact numeric value is of an integer type when the type holds it.
		test.type_names = INTEGERS;
		auto range = RANGES.find(duck_type);
		if (range != RANGES.end()) {
			test.has_range = true;
			test.minimum = range->second.first;
			test.maximum = range->second.second;
		}
	} else {
		test.type_names = {duck_type};
	}
	return true;
}

shared_ptr<GqlBoundExpression> GqlBinder::BindElementPredicate(const GqlExpression &expression) {
	auto name = StringUtil::Lower(expression.function_name);
	if (name == "__gql_is_typed") {
		return BindTypePredicate(expression);
	}
	if (name != "__gql_is_directed" && name != "__gql_is_source" && name != "__gql_is_destination" &&
	    name != "__gql_all_different" && name != "__gql_same") {
		return nullptr;
	}
	// Each argument is an element variable; its bound reference says whether it is a node or an edge.
	vector<shared_ptr<GqlBoundExpression>> elements;
	for (const auto &argument : expression.arguments) {
		auto element = BindExpression(*argument);
		if (element->result_type.id != GqlTypeId::NODE && element->result_type.id != GqlTypeId::EDGE) {
			throw BinderException("GQL element predicate requires node or edge variables");
		}
		elements.push_back(std::move(element));
	}
	auto element_id = [&](idx_t argument) {
		auto result = ElementPredicateNode(GqlExpressionType::ELEMENT_ID, expression.arguments[argument]->source);
		result->left = expression.arguments[argument];
		return result;
	};
	// A predicate on a null element is unknown, whatever its comparisons give.
	auto unknown_if_null = [&](shared_ptr<GqlExpression> predicate) {
		shared_ptr<GqlExpression> any_null;
		for (idx_t argument = 0; argument < elements.size(); argument++) {
			auto is_null = ElementPredicateNode(GqlExpressionType::IS_NULL, expression.source);
			is_null->left = element_id(argument);
			any_null = any_null ? ElementPredicateBinary(GqlBinaryOperator::OR, std::move(any_null), std::move(is_null))
			                    : std::move(is_null);
		}
		auto unknown = ElementPredicateNode(GqlExpressionType::LITERAL, expression.source);
		unknown->literal = {GqlLiteralType::NULL_VALUE, ""};
		auto result = ElementPredicateNode(GqlExpressionType::FUNCTION, expression.source);
		result->function_name = "__gql_case";
		result->arguments = {std::move(any_null), std::move(unknown), std::move(predicate)};
		return result;
	};
	// An edge is directed unless its type is undirected; NULL for a NULL edge.
	auto directed = [&](idx_t argument) {
		if (elements[argument]->result_type.id != GqlTypeId::EDGE) {
			throw BinderException("GQL IS DIRECTED requires an edge variable");
		}
		vector<string> undirected;
		for (const auto &entry : edge_types.undirected) {
			if (entry.second) {
				undirected.push_back(entry.first);
			}
		}
		if (elements[argument]->binding_source == GqlBinding::Source::FOR && !undirected.empty()) {
			throw NotImplementedException("GQL IS DIRECTED on an edge from FOR or from the statement before NEXT");
		}
		if (undirected.empty()) {
			undirected.push_back("__gql_no_edge_type");
		}
		shared_ptr<GqlExpression> result;
		for (const auto &label : undirected) {
			auto is_labeled = ElementPredicateNode(GqlExpressionType::LABELED, expression.source);
			is_labeled->negated = true;
			is_labeled->property.value = label;
			is_labeled->left = expression.arguments[argument];
			result = result ? ElementPredicateBinary(GqlBinaryOperator::AND, std::move(result), std::move(is_labeled))
			                : std::move(is_labeled);
		}
		return result;
	};
	if (name == "__gql_is_directed") {
		return BindExpression(*unknown_if_null(directed(0)));
	}
	if (name == "__gql_is_source" || name == "__gql_is_destination") {
		if (elements[0]->result_type.id != GqlTypeId::NODE || elements[1]->result_type.id != GqlTypeId::EDGE) {
			throw BinderException("GQL IS SOURCE OF and IS DESTINATION OF compare a node with an edge");
		}
		auto endpoints = elements[1]->binding_source == GqlBinding::Source::GRAPH
		                     ? edge_endpoints.find(elements[1]->binding_index)
		                     : edge_endpoints.end();
		if (endpoints == edge_endpoints.end()) {
			throw NotImplementedException("GQL IS SOURCE OF or IS DESTINATION OF on an edge a pattern does not bind");
		}
		auto endpoint = name == "__gql_is_source" ? endpoints->second.first : endpoints->second.second;
		// The endpoint may be an anonymous node, so its identity is bound directly.
		auto node = make_shared_ptr<GqlBoundExpression>();
		node->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
		node->binding_index = endpoint;
		node->result_type = {GqlTypeId::NODE, elements[1]->result_type.nullable};
		auto endpoint_id = make_shared_ptr<GqlBoundExpression>();
		endpoint_id->expression_type = GqlExpressionType::ELEMENT_ID;
		endpoint_id->binding_index = endpoint;
		endpoint_id->left = std::move(node);
		endpoint_id->result_type = {GqlTypeId::ELEMENT_ID, elements[1]->result_type.nullable};
		auto same = make_shared_ptr<GqlBoundExpression>();
		same->expression_type = GqlExpressionType::BINARY;
		same->binary_operator = GqlBinaryOperator::EQUAL;
		same->left = BindExpression(*element_id(0));
		same->right = std::move(endpoint_id);
		same->result_type = {GqlTypeId::BOOLEAN, true};
		same->source = expression.source;
		// An undirected edge has no source or destination.
		auto result = make_shared_ptr<GqlBoundExpression>();
		result->expression_type = GqlExpressionType::BINARY;
		result->binary_operator = GqlBinaryOperator::AND;
		result->left = std::move(same);
		result->right = BindExpression(*directed(1));
		result->result_type = {GqlTypeId::BOOLEAN, true};
		result->source = expression.source;
		auto unknown = make_shared_ptr<GqlBoundExpression>();
		unknown->expression_type = GqlExpressionType::LITERAL;
		unknown->literal = {GqlLiteralType::NULL_VALUE, ""};
		unknown->result_type = {GqlTypeId::NULL_VALUE, true};
		auto guarded = make_shared_ptr<GqlBoundExpression>();
		guarded->expression_type = GqlExpressionType::FUNCTION;
		guarded->function_name = "__gql_case";
		guarded->arguments = {BindExpression(*unknown_if_null(nullptr)->arguments[0]), std::move(unknown),
		                      std::move(result)};
		guarded->result_type = {GqlTypeId::BOOLEAN, true};
		guarded->source = expression.source;
		return guarded;
	}
	// ALL_DIFFERENT holds when no two elements are the same; SAME when all are. Nodes and edges always differ.
	const bool all_different = name == "__gql_all_different";
	shared_ptr<GqlExpression> result;
	for (idx_t left = 0; left < elements.size(); left++) {
		for (idx_t right = left + 1; right < elements.size(); right++) {
			if (!all_different && right > left + 1) {
				break;
			}
			shared_ptr<GqlExpression> comparison;
			if (elements[left]->result_type.id != elements[right]->result_type.id) {
				comparison = ElementPredicateNode(GqlExpressionType::LITERAL, expression.source);
				comparison->literal = {GqlLiteralType::BOOLEAN, all_different ? "true" : "false"};
			} else {
				comparison =
				    ElementPredicateBinary(all_different ? GqlBinaryOperator::NOT_EQUAL : GqlBinaryOperator::EQUAL,
				                           element_id(left), element_id(right));
			}
			result = result ? ElementPredicateBinary(GqlBinaryOperator::AND, std::move(result), std::move(comparison))
			                : std::move(comparison);
		}
	}
	return BindExpression(*unknown_if_null(std::move(result)));
}

shared_ptr<GqlBoundExpression> GqlBinder::BindTypePredicate(const GqlExpression &expression) {
	const auto &operand = expression.arguments[0];
	const auto type = expression.arguments[1]->literal.value;
	const bool not_null = expression.arguments[2]->literal.value == "true";
	auto value = BindExpression(*operand);
	const auto kind = value->result_type.id;
	const bool element = kind == GqlTypeId::NODE || kind == GqlTypeId::EDGE || kind == GqlTypeId::PATH;
	auto literal = [&](bool truth) {
		auto result = ElementPredicateNode(GqlExpressionType::LITERAL, expression.source);
		result->literal = {GqlLiteralType::BOOLEAN, truth ? "true" : "false"};
		return result;
	};
	auto text = [&](const string &value_text) {
		auto result = ElementPredicateNode(GqlExpressionType::LITERAL, expression.source);
		result->literal = {GqlLiteralType::STRING, value_text};
		return result;
	};
	auto call = [&](const string &function, vector<shared_ptr<GqlExpression>> arguments) {
		auto result = ElementPredicateNode(GqlExpressionType::FUNCTION, expression.source);
		result->function_name = function;
		result->arguments = std::move(arguments);
		return result;
	};
	auto integer = [&](int64_t number) {
		auto result = ElementPredicateNode(GqlExpressionType::LITERAL, expression.source);
		result->literal = {GqlLiteralType::INTEGER, std::to_string(number)};
		if (number < 0) {
			result->literal.value = std::to_string(-number);
			auto negative = ElementPredicateNode(GqlExpressionType::UNARY, expression.source);
			negative->unary_operator = GqlUnaryOperator::MINUS;
			negative->left = std::move(result);
			return negative;
		}
		return result;
	};
	shared_ptr<GqlExpression> matches;
	if (type == "ANY" || type == "ANYVALUE") {
		matches = literal(true);
	} else if (type == "NODE" || type == "ANYNODE" || type == "VERTEX" || type == "ANYVERTEX") {
		matches = literal(kind == GqlTypeId::NODE);
	} else if (type == "EDGE" || type == "ANYEDGE" || type == "RELATIONSHIP" || type == "ANYRELATIONSHIP") {
		matches = literal(kind == GqlTypeId::EDGE);
	} else if (type == "PATH") {
		matches = literal(kind == GqlTypeId::PATH);
	} else {
		GqlScalarTypeTest test;
		if (!ScalarTypeTest(type, test)) {
			throw NotImplementedException("GQL IS TYPED with value type %s", type);
		}
		if (element) {
			matches = literal(false);
		} else if (type == "PROPERTYVALUE" || type == "ANYPROPERTYVALUE") {
			matches = literal(true);
		} else {
			auto type_name = call("typeof", {operand});
			if (!test.prefix.empty()) {
				matches = ElementPredicateBinary(
				    GqlBinaryOperator::EQUAL,
				    call("left", {type_name, integer(static_cast<int64_t>(test.prefix.size()))}), text(test.prefix));
			} else if (!test.suffix.empty()) {
				matches = ElementPredicateBinary(
				    GqlBinaryOperator::EQUAL,
				    call("right", {type_name, integer(static_cast<int64_t>(test.suffix.size()))}), text(test.suffix));
			} else {
				for (const auto &name : test.type_names) {
					auto equal = ElementPredicateBinary(GqlBinaryOperator::EQUAL, type_name, text(name));
					matches = matches
					              ? ElementPredicateBinary(GqlBinaryOperator::OR, std::move(matches), std::move(equal))
					              : std::move(equal);
				}
			}
			// The range is read only for integer values, so other values are never compared with numbers.
			if (test.has_range &&
			    (kind == GqlTypeId::INTEGER || kind == GqlTypeId::PROPERTY_VALUE || kind == GqlTypeId::UNKNOWN)) {
				auto in_range = ElementPredicateBinary(
				    GqlBinaryOperator::AND,
				    ElementPredicateBinary(GqlBinaryOperator::GREATER_THAN_OR_EQUAL, operand, integer(test.minimum)),
				    ElementPredicateBinary(GqlBinaryOperator::LESS_THAN_OR_EQUAL, operand, integer(test.maximum)));
				matches = call("__gql_case", {std::move(matches), std::move(in_range), literal(false)});
			}
		}
	}
	// The null value belongs to every type unless it is NOT NULL.
	shared_ptr<GqlExpression> is_null;
	if (kind == GqlTypeId::PATH) {
		is_null = literal(false);
	} else {
		is_null = ElementPredicateNode(GqlExpressionType::IS_NULL, expression.source);
		if (element) {
			is_null->left = ElementPredicateNode(GqlExpressionType::ELEMENT_ID, expression.source);
			is_null->left->left = operand;
		} else {
			is_null->left = operand;
		}
	}
	return BindExpression(*call("__gql_case", {std::move(is_null), literal(!not_null), std::move(matches)}));
}

string GqlBinder::ProjectionName(const GqlProjection &projection, const GqlBoundExpression &expression) const {
	if (!projection.alias.IsEmpty()) {
		return projection.alias.value;
	}
	// A variable names its own column.
	if (projection.expression && projection.expression->type == GqlExpressionType::VARIABLE_REFERENCE) {
		return projection.expression->variable.value;
	}
	if (projection.expression && projection.expression->type == GqlExpressionType::PROPERTY_REFERENCE &&
	    projection.expression->left && projection.expression->left->type == GqlExpressionType::VARIABLE_REFERENCE) {
		return projection.expression->left->variable.value + "." + projection.expression->property.value;
	}
	const GqlBinding *binding = nullptr;
	for (const auto &candidate : bindings) {
		if (candidate.index == expression.binding_index) {
			binding = &candidate;
			break;
		}
	}
	if (expression.expression_type == GqlExpressionType::PROPERTY_REFERENCE && binding) {
		return binding->name + "." + expression.property;
	}
	if (expression.expression_type == GqlExpressionType::ELEMENT_ID && binding) {
		return "element_id(" + binding->name + ")";
	}
	return "expression";
}

void GqlBinder::SetInputColumns(vector<pair<string, GqlType>> columns) {
	input_columns = std::move(columns);
}

vector<pair<string, GqlType>> GqlBinder::ResultColumns(const GqlLogicalPlan &plan) {
	vector<pair<string, GqlType>> result;
	if (plan.for_lowering) {
		for (idx_t index = 0; index < plan.for_lowering->visible_projection_count; index++) {
			const auto &projection = plan.for_lowering->projections[index];
			result.emplace_back(projection.name, projection.expression->result_type);
		}
		return result;
	}
	if (!plan.root || plan.root->type != GqlLogicalOperatorType::PROJECT) {
		throw InternalException("GQL query must end in projection");
	}
	auto &project = plan.root->Cast<GqlLogicalProject>();
	auto visible = project.visible_projection_count == DConstants::INVALID_INDEX ? project.projections.size()
	                                                                             : project.visible_projection_count;
	for (idx_t index = 0; index < visible; index++) {
		result.emplace_back(project.projections[index].name, project.projections[index].expression->result_type);
	}
	return result;
}

void GqlBinder::SetEdgeTypes(GqlEdgeTypes types) {
	edge_types = std::move(types);
}

//! A label no edge has, for an edge pattern that can match no edge.
static constexpr const char *GQL_NO_EDGE_TYPE = "__gql_no_edge_type";

//! The labels of a label expression that is a disjunction of labels, such as A|B; empty for any other expression.
static bool LabelDisjunction(const GqlExpression &expression, vector<string> &labels) {
	if (expression.type == GqlExpressionType::LABELED) {
		labels.push_back(expression.property.value);
		return true;
	}
	return expression.type == GqlExpressionType::BINARY && expression.binary_operator == GqlBinaryOperator::OR &&
	       LabelDisjunction(*expression.left, labels) && LabelDisjunction(*expression.right, labels);
}

//! A copy of a pattern element's label expression that tests the element bound to variable.
static shared_ptr<GqlExpression> ApplyLabelExpression(const GqlExpression &expression, const GqlIdentifier &variable) {
	auto result = make_shared_ptr<GqlExpression>(expression);
	if (expression.type == GqlExpressionType::LABELED) {
		result->left = make_shared_ptr<GqlExpression>();
		result->left->type = GqlExpressionType::VARIABLE_REFERENCE;
		result->left->variable = variable;
		result->left->source = expression.source;
		return result;
	}
	if (expression.left) {
		result->left = ApplyLabelExpression(*expression.left, variable);
	}
	if (expression.right) {
		result->right = ApplyLabelExpression(*expression.right, variable);
	}
	return result;
}

//! Moves the label expressions of a statement's pattern elements into its MATCH predicates. An anonymous element
//! gets a hidden variable for its predicate.
static void ApplyLabelExpressions(GqlMatchStatement &statement) {
	for (idx_t pattern_index = 0; pattern_index < statement.patterns.size(); pattern_index++) {
		auto &elements = statement.patterns[pattern_index].elements;
		for (idx_t element_index = 0; element_index < elements.size(); element_index++) {
			auto &element = elements[element_index];
			if (!element.label_expression) {
				continue;
			}
			if (element.quantified) {
				throw NotImplementedException(
				    "GQL label expression other than a disjunction of labels on a quantified edge");
			}
			if (element.variable.IsEmpty()) {
				element.variable.value = "__gql_label_" + to_string(pattern_index) + "_" + to_string(element_index);
				element.variable.source = element.source;
			}
			GqlQueryClause *owner = nullptr;
			for (auto &clause : statement.clauses) {
				if (clause.type == GqlQueryClauseType::MATCH && pattern_index >= clause.pattern_begin &&
				    pattern_index < clause.pattern_begin + clause.pattern_count) {
					owner = &clause;
				}
			}
			if (!owner) {
				throw InternalException("GQL pattern is not owned by a MATCH clause");
			}
			owner->predicate_indices.push_back(statement.predicates.size());
			statement.predicates.push_back(ApplyLabelExpression(*element.label_expression, element.variable));
			element.label_expression.reset();
		}
	}
}

static bool PartitionHasLabel(const GqlPartitionVertexSchema &vp, const string &label) {
	for (const auto &sl : vp.static_labels) {
		if (StringUtil::CIEquals(sl, label)) {
			return true;
		}
	}
	return false;
}

static bool EvalPartitionLabelExpr(const GqlPartitionVertexSchema &vp, const GqlExpression &expr, bool &exact) {
	switch (expr.type) {
	case GqlExpressionType::LABELED: {
		bool hit = PartitionHasLabel(vp, expr.property.value);
		return expr.negated ? !hit : hit;
	}
	case GqlExpressionType::UNARY:
		if (expr.unary_operator == GqlUnaryOperator::NOT && expr.left) {
			return !EvalPartitionLabelExpr(vp, *expr.left, exact);
		}
		exact = false;
		return true;
	case GqlExpressionType::BINARY:
		if (expr.binary_operator == GqlBinaryOperator::AND && expr.left && expr.right) {
			bool l = EvalPartitionLabelExpr(vp, *expr.left, exact);
			bool r = EvalPartitionLabelExpr(vp, *expr.right, exact);
			return l && r;
		}
		if (expr.binary_operator == GqlBinaryOperator::OR && expr.left && expr.right) {
			bool l = EvalPartitionLabelExpr(vp, *expr.left, exact);
			bool r = EvalPartitionLabelExpr(vp, *expr.right, exact);
			return l || r;
		}
		exact = false;
		return true;
	case GqlExpressionType::LITERAL:
		if (expr.literal.type == GqlLiteralType::BOOLEAN) {
			return StringUtil::CIEquals(expr.literal.value, "true");
		}
		exact = false;
		return true;
	default:
		exact = false;
		return true;
	}
}

//! Uses partitioned managed graph endpoint metadata (source_table_id -> target_table_id)
//! to prune impossible edge-type alternative branches and narrow multi-label vertex patterns
//! (e.g., `(m:Post|Comment)<-[:postHasCreator]-` -> `(m:Post)<-[:postHasCreator]-`).
//! Returns false when the branch's non-optional patterns have provably empty partition domains.
static bool PruneAndNarrowPartitionedBranch(GqlMatchStatement &branch, const GqlEdgeTypes &edge_types,
                                            const vector<pair<string, GqlType>> &input_columns) {
	const auto pcount = edge_types.vertex_partitions.size();
	if (pcount == 0) {
		return true;
	}
	unordered_set<string> incoming_vars;
	for (const auto &col : input_columns) {
		incoming_vars.insert(col.first);
	}
	unordered_map<uint64_t, idx_t> tid_to_pidx;
	tid_to_pidx.reserve(pcount);
	for (idx_t p = 0; p < pcount; p++) {
		tid_to_pidx[edge_types.vertex_partitions[p].table_id] = p;
	}

	// Assign a slot per non-optional vertex variable (shared by variable name) or anonymous vertex occurrence.
	unordered_map<string, idx_t> named_slots;
	vector<vector<bool>> domains;
	vector<pair<idx_t, idx_t>> occurrences; // (pattern_idx, elem_idx) -> slot via occ_slot
	vector<idx_t> occ_slots;
	vector<vector<idx_t>> pat_elem_slot(branch.patterns.size());

	for (idx_t pi = 0; pi < branch.patterns.size(); pi++) {
		const auto &pat = branch.patterns[pi];
		pat_elem_slot[pi].assign(pat.elements.size(), DConstants::INVALID_INDEX);
		if (pat.optional) {
			continue;
		}
		for (idx_t ei = 0; ei < pat.elements.size(); ei++) {
			const auto &el = pat.elements[ei];
			if (el.type != GqlPatternElementType::VERTEX) {
				continue;
			}
			idx_t slot = DConstants::INVALID_INDEX;
			if (!el.variable.IsEmpty()) {
				auto it = named_slots.find(el.variable.value);
				if (it != named_slots.end()) {
					slot = it->second;
				} else {
					slot = domains.size();
					named_slots.emplace(el.variable.value, slot);
					domains.emplace_back(pcount, true);
				}
			} else {
				slot = domains.size();
				domains.emplace_back(pcount, true);
			}
			pat_elem_slot[pi][ei] = slot;
			occurrences.emplace_back(pi, ei);
			occ_slots.push_back(slot);

			auto &dom = domains[slot];
			for (idx_t p = 0; p < pcount; p++) {
				if (!dom[p]) {
					continue;
				}
				const auto &vp = edge_types.vertex_partitions[p];
				for (const auto &lbl : el.labels) {
					if (!PartitionHasLabel(vp, lbl.value)) {
						dom[p] = false;
						break;
					}
				}
				if (dom[p] && el.label_expression) {
					bool exact = true;
					if (!EvalPartitionLabelExpr(vp, *el.label_expression, exact) && exact) {
						dom[p] = false;
					}
				}
			}
		}
	}
	if (domains.empty()) {
		return true;
	}

	// Collect concrete non-optional directed edges for fixed-point endpoint propagation.
	struct EdgeConstraint {
		idx_t src_slot;
		idx_t dst_slot;
		const vector<GqlPartitionEdgeEndpoints> *endpoints;
	};
	vector<EdgeConstraint> constraints;
	for (idx_t pi = 0; pi < branch.patterns.size(); pi++) {
		const auto &pat = branch.patterns[pi];
		if (pat.optional) {
			continue;
		}
		for (idx_t ei = 1; ei + 1 < pat.elements.size(); ei += 2) {
			const auto &edge = pat.elements[ei];
			if (edge.type != GqlPatternElementType::EDGE) {
				continue;
			}
			if (edge.quantified && edge.minimum_repetitions == 0) {
				continue;
			}
			if (edge.labels.size() != 1 || edge.label_expression) {
				continue;
			}
			if (edge.edge_direction != GqlEdgeDirection::RIGHT && edge.edge_direction != GqlEdgeDirection::LEFT) {
				continue;
			}
			const auto left_slot = pat_elem_slot[pi][ei - 1];
			const auto right_slot = pat_elem_slot[pi][ei + 1];
			if (left_slot == DConstants::INVALID_INDEX || right_slot == DConstants::INVALID_INDEX) {
				continue;
			}
			auto ep_it = edge_types.edge_partition_endpoints.find(edge.labels[0].value);
			if (ep_it == edge_types.edge_partition_endpoints.end() || ep_it->second.empty()) {
				// No edge partition exists with this concrete label in the graph.
				return false;
			}
			const bool rev = edge.edge_direction == GqlEdgeDirection::LEFT;
			constraints.push_back({rev ? right_slot : left_slot, rev ? left_slot : right_slot, &ep_it->second});
		}
	}

	// Fixed-point domain narrowing.
	bool changed = true;
	while (changed) {
		changed = false;
		for (const auto &c : constraints) {
			vector<bool> next_src(pcount, false);
			vector<bool> next_dst(pcount, false);
			for (const auto &ep : *c.endpoints) {
				auto sit = tid_to_pidx.find(ep.source_table_id);
				auto dit = tid_to_pidx.find(ep.target_table_id);
				if (sit == tid_to_pidx.end() || dit == tid_to_pidx.end()) {
					continue;
				}
				if (domains[c.src_slot][sit->second] && domains[c.dst_slot][dit->second]) {
					next_src[sit->second] = true;
					next_dst[dit->second] = true;
				}
			}
			for (idx_t p = 0; p < pcount; p++) {
				if (domains[c.src_slot][p] && !next_src[p]) {
					domains[c.src_slot][p] = false;
					changed = true;
				}
				if (domains[c.dst_slot][p] && !next_dst[p]) {
					domains[c.dst_slot][p] = false;
					changed = true;
				}
			}
		}
	}

	// Check for any empty non-optional domain.
	for (const auto &dom : domains) {
		bool any = false;
		for (bool b : dom) {
			if (b) {
				any = true;
				break;
			}
		}
		if (!any) {
			return false;
		}
	}

	// Narrow any vertex occurrence whose surviving domain is a single labeled partition.
	// Only set labels on the first non-optional occurrence of a named variable (never on
	// subsequent re-references to an already-bound variable in the same statement).
	(void)incoming_vars;
	unordered_set<string> narrowed_vars;
	for (idx_t i = 0; i < occurrences.size(); i++) {
		auto &el = branch.patterns[occurrences[i].first].elements[occurrences[i].second];
		if (!el.variable.IsEmpty()) {
			if (!narrowed_vars.insert(el.variable.value).second) {
				continue;
			}
		}
		const auto &dom = domains[occ_slots[i]];
		idx_t only_p = DConstants::INVALID_INDEX;
		idx_t count = 0;
		for (idx_t p = 0; p < pcount; p++) {
			if (dom[p]) {
				only_p = p;
				count++;
			}
		}
		if (count != 1) {
			continue;
		}
		const auto &vp = edge_types.vertex_partitions[only_p];
		if (vp.static_labels.empty()) {
			continue;
		}
		if (el.label_expression || el.labels.empty()) {
			// Replacing el.label_expression with vp.static_labels is only exact when no other
			// vertex partition is a superset of vp.static_labels (e.g. Person vs Person&Robot).
			bool unique_to_partition = true;
			for (idx_t other_p = 0; other_p < pcount; other_p++) {
				if (other_p == only_p) {
					continue;
				}
				const auto &other = edge_types.vertex_partitions[other_p];
				bool is_superset = true;
				for (const auto &sl : vp.static_labels) {
					bool has = false;
					for (const auto &ol : other.static_labels) {
						if (StringUtil::CIEquals(ol, sl)) {
							has = true;
							break;
						}
					}
					if (!has) {
						is_superset = false;
						break;
					}
				}
				if (is_superset) {
					unique_to_partition = false;
					break;
				}
			}
			el.labels.clear();
			for (const auto &sl : vp.static_labels) {
				GqlIdentifier id;
				id.value = sl;
				id.source = el.source;
				el.labels.push_back(std::move(id));
			}
			if (unique_to_partition) {
				el.label_expression.reset();
			}
		}
	}
	return true;
}

vector<GqlLogicalPlan> GqlBinder::BindAlternatives(const GqlMatchStatement &statement) {
	// Each edge pattern becomes one or more fixed-direction edge patterns, one per alternative. A pattern
	// that admits only directed or only undirected edges keeps the labels of those edge types.
	struct Variant {
		GqlEdgeDirection direction;
		bool replace_labels = false;
		string label;
	};
	enum class EdgeKind { ALL, DIRECTED, UNDIRECTED };
	bool has_undirected = false;
	for (const auto &entry : edge_types.undirected) {
		has_undirected = has_undirected || entry.second;
	}
	auto restrict = [&](const GqlPatternElement &element, GqlEdgeDirection direction, EdgeKind kind,
	                    vector<Variant> &variants) {
		// An edge has one type, so A|B matches the edges of type A and those of type B.
		vector<string> choices;
		if (element.type == GqlPatternElementType::EDGE && element.label_expression &&
		    LabelDisjunction(*element.label_expression, choices)) {
			for (const auto &label : choices) {
				auto entry = edge_types.undirected.find(label);
				const bool undirected = entry != edge_types.undirected.end() && entry->second;
				if (kind == EdgeKind::ALL || (kind == EdgeKind::DIRECTED && !undirected) ||
				    (kind == EdgeKind::UNDIRECTED && undirected)) {
					variants.push_back({direction, true, label});
				}
			}
			return;
		}
		if (kind == EdgeKind::ALL || (kind == EdgeKind::DIRECTED && !has_undirected)) {
			variants.push_back({direction});
			return;
		}
		if (!element.labels.empty()) {
			// An edge has one type, so a label decides whether the pattern can match it.
			bool undirected = false;
			for (const auto &label : element.labels) {
				auto entry = edge_types.undirected.find(label.value);
				undirected = undirected || (entry != edge_types.undirected.end() && entry->second);
			}
			if (undirected == (kind == EdgeKind::UNDIRECTED)) {
				variants.push_back({direction});
			}
			return;
		}
		for (const auto &entry : edge_types.undirected) {
			if (entry.second == (kind == EdgeKind::UNDIRECTED)) {
				variants.push_back({direction, true, entry.first});
			}
		}
	};
	auto edge_variants_of = [&](const GqlPatternElement &element) {
		vector<Variant> variants;
		const auto right = GqlEdgeDirection::RIGHT;
		const auto left = GqlEdgeDirection::LEFT;
		switch (element.edge_direction) {
		case GqlEdgeDirection::RIGHT:
			restrict(element, right, EdgeKind::DIRECTED, variants);
			break;
		case GqlEdgeDirection::LEFT:
			restrict(element, left, EdgeKind::DIRECTED, variants);
			break;
		case GqlEdgeDirection::ANY:
			restrict(element, right, EdgeKind::ALL, variants);
			restrict(element, left, EdgeKind::ALL, variants);
			break;
		// An undirected edge is stored from one endpoint to the other and matches in both orientations.
		case GqlEdgeDirection::UNDIRECTED:
			restrict(element, right, EdgeKind::UNDIRECTED, variants);
			restrict(element, left, EdgeKind::UNDIRECTED, variants);
			break;
		case GqlEdgeDirection::LEFT_OR_UNDIRECTED:
			restrict(element, left, EdgeKind::ALL, variants);
			restrict(element, right, EdgeKind::UNDIRECTED, variants);
			break;
		case GqlEdgeDirection::UNDIRECTED_OR_RIGHT:
			restrict(element, right, EdgeKind::ALL, variants);
			restrict(element, left, EdgeKind::UNDIRECTED, variants);
			break;
		case GqlEdgeDirection::LEFT_OR_RIGHT:
			restrict(element, right, EdgeKind::DIRECTED, variants);
			restrict(element, left, EdgeKind::DIRECTED, variants);
			break;
		}
		if (variants.empty()) {
			variants.push_back({GqlEdgeDirection::RIGHT, true, GQL_NO_EDGE_TYPE});
		}
		return variants;
	};

	// A quantified edge runs in one direction over one edge type. When each repetition may choose another,
	// the repetitions become fixed edges, one statement per path length.
	vector<GqlMatchStatement> statements {statement};
	vector<GqlMatchStatement> unrolled;
	while (!statements.empty()) {
		auto candidate = std::move(statements.back());
		statements.pop_back();
		bool found = false;
		for (idx_t pattern_index = 0; pattern_index < candidate.patterns.size() && !found; pattern_index++) {
			auto &elements = candidate.patterns[pattern_index].elements;
			for (idx_t element_index = 0; element_index < elements.size(); element_index++) {
				const auto element = elements[element_index];
				if (element.type != GqlPatternElementType::EDGE || !element.quantified ||
				    edge_variants_of(element).size() < 2) {
					continue;
				}
				if (element.unbounded || element.shortest || !element.variable.IsEmpty() ||
				    element.minimum_repetitions == 0) {
					throw NotImplementedException(
					    "GQL quantified edge pattern whose repetitions may run in different directions or over "
					    "different edge types, unless it is bounded, repeats at least once, and is not a path search");
				}
				for (idx_t length = element.minimum_repetitions; length <= element.maximum_repetitions; length++) {
					if (statements.size() + unrolled.size() >= GQL_MAX_FINITE_PATH_ALTERNATIVES) {
						throw BinderException("GQL any-direction patterns produce more than 64 native alternatives");
					}
					GqlMatchStatement branch(candidate);
					auto &branch_elements = branch.patterns[pattern_index].elements;
					vector<GqlPatternElement> hops;
					for (idx_t hop = 0; hop < length; hop++) {
						if (hop > 0) {
							GqlPatternElement vertex;
							vertex.type = GqlPatternElementType::VERTEX;
							vertex.source = element.source;
							hops.push_back(std::move(vertex));
						}
						auto edge = element;
						edge.quantified = false;
						edge.minimum_repetitions = 1;
						edge.maximum_repetitions = 1;
						hops.push_back(std::move(edge));
					}
					branch_elements.erase(branch_elements.begin() + element_index);
					branch_elements.insert(branch_elements.begin() + element_index, hops.begin(), hops.end());
					statements.push_back(std::move(branch));
				}
				found = true;
				break;
			}
		}
		if (!found) {
			unrolled.push_back(std::move(candidate));
		}
	}

	vector<GqlLogicalPlan> result;
	for (auto &unrolled_statement : unrolled) {
		vector<pair<idx_t, idx_t>> edge_locations;
		vector<vector<Variant>> edge_variants;
		idx_t alternative_count = 1;
		for (idx_t pattern_index = 0; pattern_index < unrolled_statement.patterns.size(); pattern_index++) {
			const auto &pattern = unrolled_statement.patterns[pattern_index];
			for (idx_t element_index = 0; element_index < pattern.elements.size(); element_index++) {
				const auto &element = pattern.elements[element_index];
				if (element.type != GqlPatternElementType::EDGE) {
					continue;
				}
				auto variants = edge_variants_of(element);
				if (variants.size() == 1 && !variants[0].replace_labels &&
				    variants[0].direction == element.edge_direction) {
					continue;
				}
				if ((result.size() + alternative_count * variants.size()) > GQL_MAX_FINITE_PATH_ALTERNATIVES) {
					throw BinderException("GQL any-direction patterns produce more than 64 native alternatives");
				}
				alternative_count *= variants.size();
				edge_locations.emplace_back(pattern_index, element_index);
				edge_variants.push_back(std::move(variants));
			}
		}
		unique_ptr<GqlMatchStatement> fallback_branch;
		const auto result_before = result.size();
		for (idx_t alternative = 0; alternative < alternative_count; alternative++) {
			GqlMatchStatement branch(unrolled_statement);
			auto selection = alternative;
			for (idx_t index = 0; index < edge_locations.size(); index++) {
				auto &element = branch.patterns[edge_locations[index].first].elements[edge_locations[index].second];
				const auto &variant = edge_variants[index][selection % edge_variants[index].size()];
				selection /= edge_variants[index].size();
				element.edge_direction = variant.direction;
				if (variant.replace_labels) {
					GqlIdentifier label;
					label.value = variant.label;
					label.source = element.source;
					element.labels = {std::move(label)};
					vector<string> choices;
					if (element.label_expression && LabelDisjunction(*element.label_expression, choices)) {
						element.label_expression.reset();
					}
				}
			}
			if (!PruneAndNarrowPartitionedBranch(branch, edge_types, input_columns)) {
				if (!fallback_branch) {
					fallback_branch = make_uniq<GqlMatchStatement>(std::move(branch));
				}
				continue;
			}
			ApplyLabelExpressions(branch);
			result.push_back(Bind(branch));
		}
		if (result.size() == result_before && fallback_branch) {
			ApplyLabelExpressions(*fallback_branch);
			result.push_back(Bind(*fallback_branch));
		}
	}
	return result;
}

GqlLogicalPlan GqlBinder::Bind(const GqlMatchStatement &statement) {
	bindings.clear();
	edge_endpoints.clear();
	path_bindings.clear();
	let_bindings.clear();
	for_variables.clear();
	lambda_variables.clear();
	external_joins.clear();
	external_node_seeds.clear();
	vector<shared_ptr<GqlBoundExpression>> for_lists;
	vector<shared_ptr<GqlBoundExpression>> for_filters;
	vector<shared_ptr<GqlBoundExpression>> optional_join_filters;
	bool single_optional_after_next = !input_columns.empty();
	idx_t match_clause_count = 0;
	for (const auto &clause : statement.clauses) {
		if (clause.type == GqlQueryClauseType::FOR && match_clause_count == 0) {
			single_optional_after_next = false;
		}
		if (clause.type == GqlQueryClauseType::MATCH) {
			match_clause_count++;
			if (!clause.optional) {
				single_optional_after_next = false;
			}
		}
	}
	if (match_clause_count != 1) {
		single_optional_after_next = false;
	}
	if (statement.previous && input_columns.empty()) {
		throw InternalException("GQL NEXT statement has no input columns");
	}
	// The previous result's columns, or those its YIELD names, are values here.
	for (idx_t column = 0; column < input_columns.size(); column++) {
		auto &name = input_columns[column].first;
		if (statement.previous_yield.empty()) {
			for_variables[name] = {GQL_NEXT_INPUT_SLOT + column, input_columns[column].second, false};
		}
	}
	for (const auto &yield : statement.previous_yield) {
		idx_t column = 0;
		while (column < input_columns.size() && input_columns[column].first != yield.field.value) {
			column++;
		}
		if (column == input_columns.size()) {
			throw BinderException("GQL NEXT YIELD names '%s', which the previous statement does not return",
			                      yield.field.value);
		}
		auto name = yield.alias.IsEmpty() ? yield.field.value : yield.alias.value;
		if (!for_variables
		         .emplace(name, ForVariable {GQL_NEXT_INPUT_SLOT + column, input_columns[column].second, false})
		         .second) {
			throw BinderException("Duplicate GQL NEXT YIELD name '%s'", name);
		}
	}
	auto defer_input_predicate = [&](const shared_ptr<GqlBoundExpression> &predicate, bool optional) {
		if (!ContainsForReference(*predicate)) {
			return false;
		}
		// Recognize `v.prop = next_col` (or `next_col = v.prop`) on a mandatory vertex binding
		// so the inner MATCH can semijoin/seed directly from the materialized NEXT/WITH CTE.
		if (!optional && predicate->expression_type == GqlExpressionType::BINARY &&
		    predicate->binary_operator == GqlBinaryOperator::EQUAL && predicate->left && predicate->right) {
			auto is_node = [&](idx_t binding_index) {
				for (const auto &binding : bindings) {
					if (binding.index == binding_index) {
						return binding.type.id == GqlTypeId::NODE;
					}
				}
				return false;
			};
			auto try_prop_seed = [&](const GqlBoundExpression &lhs, const GqlBoundExpression &rhs) {
				if (lhs.expression_type == GqlExpressionType::PROPERTY_REFERENCE &&
				    lhs.binding_source == GqlBinding::Source::GRAPH && is_node(lhs.binding_index) &&
				    rhs.expression_type == GqlExpressionType::VARIABLE_REFERENCE &&
				    rhs.binding_source == GqlBinding::Source::FOR &&
				    rhs.binding_index >= GQL_FOR_SLOT_BASE + GQL_NEXT_INPUT_SLOT) {
					external_node_seeds.push_back({lhs.binding_index,
					                               rhs.binding_index - (GQL_FOR_SLOT_BASE + GQL_NEXT_INPUT_SLOT), "",
					                               "", lhs.property});
					return true;
				}
				return false;
			};
			if (!try_prop_seed(*predicate->left, *predicate->right)) {
				try_prop_seed(*predicate->right, *predicate->left);
			}
		}
		if (optional) {
			if (single_optional_after_next) {
				optional_join_filters.push_back(predicate);
				return true;
			}
			throw NotImplementedException("GQL OPTIONAL MATCH predicates that read FOR or NEXT values");
		}
		for_filters.push_back(predicate);
		return true;
	};
	ResetScopes();
	idx_t next_binding_index = 0;
	auto bind_pattern = [&](const GqlPattern &pattern) {
		GqlBoundPattern bound_pattern;
		// Optionality belongs to LEFT_APPLY in the logical plan. The compatibility
		// lowerer derives the legacy per-pattern flags from that operator boundary.
		bound_pattern.optional = false;
		bound_pattern.optional_stage = 0;
		bound_pattern.source = pattern.source;
		auto bind_element = [&](const GqlPatternElement &element, bool force_anonymous) {
			GqlBoundPatternElement bound_element;
			bound_element.type = element.type;
			bound_element.edge_direction = element.edge_direction;
			bound_element.quantified = element.quantified;
			bound_element.shortest = element.shortest;
			bound_element.unbounded = element.unbounded;
			bound_element.minimum_repetitions = element.minimum_repetitions;
			bound_element.maximum_repetitions = element.maximum_repetitions;
			bound_element.source = element.source;
			for (const auto &label : element.labels) {
				bound_element.labels.push_back(label.value);
			}

			if (force_anonymous || element.variable.IsEmpty()) {
				bound_element.binding_index = next_binding_index++;
			} else {
				auto existing = FindBindingIndex(element.variable.value);
				if (existing != DConstants::INVALID_INDEX) {
					auto &binding = bindings[existing];
					auto expected_type =
					    element.type == GqlPatternElementType::VERTEX ? GqlTypeId::NODE : GqlTypeId::EDGE;
					if (binding.type.id != expected_type) {
						throw BinderException("GQL binding variable '%s' is used as "
						                      "incompatible element types",
						                      element.variable.value);
					}
					bound_element.binding_index = binding.index;
				} else {
					bound_element.binding_index = next_binding_index++;
					GqlBinding binding;
					binding.name = element.variable.value;
					binding.index = bound_element.binding_index;
					binding.type = {element.type == GqlPatternElementType::VERTEX ? GqlTypeId::NODE : GqlTypeId::EDGE,
					                pattern.optional};
					binding.source = element.variable.source;
					DefineBinding(std::move(binding));
				}
			}
			bound_pattern.elements.push_back(std::move(bound_element));
		};

		for (const auto &element : pattern.elements) {
			if (!element.quantified) {
				bind_element(element, false);
				continue;
			}
			if (element.unbounded) {
				if (element.type != GqlPatternElementType::EDGE || (!element.variable.IsEmpty() && !element.shortest)) {
					throw InternalException("Invalid unbounded quantified GQL path element");
				}
				bind_element(element, element.variable.IsEmpty());
				continue;
			}
			if (element.type != GqlPatternElementType::EDGE || element.minimum_repetitions == 0 ||
			    (!element.unbounded && element.minimum_repetitions > element.maximum_repetitions) ||
			    (!element.variable.IsEmpty() && !element.shortest)) {
				throw InternalException("Invalid fixed quantified GQL path element");
			}
			if (element.minimum_repetitions == element.maximum_repetitions && !element.shortest) {
				auto fixed_element = element;
				fixed_element.quantified = false;
				fixed_element.unbounded = false;
				fixed_element.minimum_repetitions = 1;
				fixed_element.maximum_repetitions = 1;
				for (idx_t repetition = 0; repetition < element.minimum_repetitions; repetition++) {
					bind_element(fixed_element, true);
					if (repetition + 1 < element.minimum_repetitions) {
						GqlPatternElement intermediate;
						intermediate.type = GqlPatternElementType::VERTEX;
						intermediate.source = element.quantifier_source;
						bind_element(intermediate, true);
					}
				}
				continue;
			}
			// Quantified edges are one logical factor. The relational access-path
			// optimizer can lower them to a composable CSR path expansion without
			// cloning the rest of the query once per hop count.
			bind_element(element, element.variable.IsEmpty());
		}
		for (idx_t index = 1; index + 1 < bound_pattern.elements.size(); index++) {
			const auto &edge = bound_pattern.elements[index];
			if (edge.type != GqlPatternElementType::EDGE || edge.quantified) {
				continue;
			}
			auto left = bound_pattern.elements[index - 1].binding_index;
			auto right = bound_pattern.elements[index + 1].binding_index;
			edge_endpoints.emplace(edge.binding_index, edge.edge_direction == GqlEdgeDirection::LEFT
			                                               ? make_pair(right, left)
			                                               : make_pair(left, right));
		}
		if (!pattern.variable.IsEmpty()) {
			if (FindBindingIndex(pattern.variable.value) != DConstants::INVALID_INDEX) {
				throw BinderException("GQL binding variable '%s' is already defined", pattern.variable.value);
			}
			GqlBinding binding;
			binding.name = pattern.variable.value;
			binding.index = DConstants::INVALID_INDEX;
			binding.type = {GqlTypeId::PATH, pattern.optional};
			binding.source = pattern.variable.source;
			auto symbol_index = DefineBinding(std::move(binding));
			path_bindings.emplace(symbol_index, bound_pattern.elements);
		}
		return bound_pattern;
	};

	auto bind_predicate = [&](idx_t predicate_index) {
		if (predicate_index >= statement.predicates.size()) {
			throw InternalException("GQL clause predicate index is outside the AST predicate pool");
		}
		const auto &predicate = statement.predicates[predicate_index];
		if (!predicate) {
			throw InternalException("GQL MATCH contains an empty predicate");
		}
		auto bound_predicate = BindExpression(*predicate);
		if (ContainsAggregate(*bound_predicate)) {
			throw BinderException("GQL aggregate functions are not allowed in WHERE or FILTER");
		}
		if (!IsBoolean(bound_predicate->result_type.id)) {
			throw BinderException("GQL WHERE/FILTER expression must be BOOLEAN");
		}
		return bound_predicate;
	};

	// A data-modifying statement after NEXT may have no query clauses of its own.
	if (statement.clauses.empty() && !statement.has_mutation) {
		throw InternalException("GQL binder requires an ordered clause AST");
	}
	vector<bool> bound_patterns(statement.patterns.size(), false);
	vector<bool> bound_predicate_indices(statement.predicates.size(), false);
	shared_ptr<GqlLogicalOperator> current;
	shared_ptr<GqlLogicalLeftApply> active_optional_apply;
	bool saw_match_clause = false;
	bool saw_call_clause = false;
	bool saw_return_clause = false;
	idx_t previous_offset = 0;
	bool first_clause = true;
	for (const auto &clause : statement.clauses) {
		if (!first_clause && clause.source.start_offset < previous_offset) {
			throw InternalException("GQL query clauses are not in source order");
		}
		first_clause = false;
		previous_offset = clause.source.start_offset;
		switch (clause.type) {
		case GqlQueryClauseType::MATCH: {
			if (saw_return_clause || saw_call_clause || clause.pattern_count == 0 ||
			    clause.pattern_begin > statement.patterns.size() ||
			    clause.pattern_count > statement.patterns.size() - clause.pattern_begin) {
				throw InternalException("Invalid GQL MATCH clause payload");
			}
			if ((clause.optional_stage == 0 && clause.optional && current) ||
			    (clause.optional_stage > 0 && (!clause.optional || !current))) {
				throw InternalException("Invalid GQL OPTIONAL MATCH stage placement");
			}
			if (saw_match_clause) {
				PushScope();
			}
			saw_match_clause = true;
			auto joins_begin = external_joins.size();
			auto match_stage = make_shared_ptr<GqlLogicalMatch>();
			for (idx_t pattern_index = clause.pattern_begin;
			     pattern_index < clause.pattern_begin + clause.pattern_count; pattern_index++) {
				if (bound_patterns[pattern_index]) {
					throw InternalException("GQL pattern belongs to more than one MATCH clause");
				}
				const auto &pattern = statement.patterns[pattern_index];
				if (pattern.optional != clause.optional || pattern.optional_stage != clause.optional_stage) {
					throw InternalException("GQL MATCH clause optionality disagrees with its pattern");
				}
				SplitQuantifiedPattern(bind_pattern(pattern), pattern.variable.IsEmpty(), match_stage->patterns);
				bound_patterns[pattern_index] = true;
			}
			shared_ptr<GqlLogicalOperator> stage = std::move(match_stage);
			for (auto predicate_index : clause.predicate_indices) {
				if (predicate_index >= bound_predicate_indices.size() || bound_predicate_indices[predicate_index]) {
					throw InternalException("Invalid GQL MATCH predicate ownership");
				}
				auto predicate = bind_predicate(predicate_index);
				bound_predicate_indices[predicate_index] = true;
				// A predicate reading the previous result applies to the joined rows.
				if (defer_input_predicate(predicate, clause.optional)) {
					continue;
				}
				auto filter = make_shared_ptr<GqlLogicalFilter>(std::move(predicate));
				filter->child = std::move(stage);
				stage = std::move(filter);
			}
			for (idx_t join = joins_begin; join < external_joins.size(); join++) {
				defer_input_predicate(external_joins[join], clause.optional);
			}
			if (clause.optional && single_optional_after_next) {
				// Keep incoming WITH/NEXT variables bound to the non-null left side of the LEFT JOIN.
				for (const auto &entry : for_variables) {
					scopes[current_scope].bindings.erase(entry.first);
				}
				current = std::move(stage);
				active_optional_apply.reset();
			} else if (clause.optional) {
				auto apply = make_shared_ptr<GqlLogicalLeftApply>(clause.optional_stage);
				apply->child = current ? std::move(current) : make_shared_ptr<GqlLogicalUnit>();
				apply->right = std::move(stage);
				current = apply;
				active_optional_apply = std::move(apply);
			} else if (!current) {
				current = std::move(stage);
				active_optional_apply.reset();
			} else {
				auto apply = make_shared_ptr<GqlLogicalInnerApply>();
				apply->child = std::move(current);
				apply->right = std::move(stage);
				current = std::move(apply);
				active_optional_apply.reset();
			}
			break;
		}
		case GqlQueryClauseType::FOR: {
			if (saw_return_clause || saw_call_clause || clause.for_index >= statement.for_items.size()) {
				throw InternalException("Invalid GQL FOR clause payload");
			}
			const auto &item = statement.for_items[clause.for_index];
			if (!item.list) {
				throw InternalException("GQL FOR item has no list");
			}
			auto list = BindExpression(*item.list);
			if (ContainsAggregate(*list)) {
				throw BinderException("GQL aggregate functions are not allowed in a FOR list");
			}
			if (list->result_type.id != GqlTypeId::LIST && list->result_type.id != GqlTypeId::PROPERTY_VALUE &&
			    list->result_type.id != GqlTypeId::NULL_VALUE) {
				throw BinderException("GQL FOR requires a list, but '%s' is not one", item.variable.value);
			}
			// A list constructor of one element type gives its elements that type.
			GqlType element_type {GqlTypeId::PROPERTY_VALUE, true};
			if (list->expression_type == GqlExpressionType::FUNCTION && list->function_name == "__gql_list" &&
			    !list->arguments.empty()) {
				element_type = {list->arguments[0]->result_type.id, true};
				for (const auto &argument : list->arguments) {
					if (argument->result_type.id != element_type.id) {
						element_type = {GqlTypeId::PROPERTY_VALUE, true};
						break;
					}
				}
			}
			auto define = [&](const GqlIdentifier &name, ForVariable variable) {
				if (FindBindingIndex(name.value) != DConstants::INVALID_INDEX ||
				    let_bindings.find(name.value) != let_bindings.end() ||
				    !for_variables.emplace(name.value, variable).second) {
					throw BinderException("GQL FOR variable '%s' is already defined", name.value);
				}
			};
			auto slot = for_lists.size() * 2;
			define(item.variable, {slot, element_type, false});
			if (!item.position.IsEmpty()) {
				define(item.position, {slot + 1, {GqlTypeId::INTEGER, false}, item.offset});
			}
			for_lists.push_back(std::move(list));
			active_optional_apply.reset();
			break;
		}
		case GqlQueryClauseType::FILTER: {
			if (saw_return_clause || saw_call_clause || clause.predicate_index >= bound_predicate_indices.size() ||
			    bound_predicate_indices[clause.predicate_index]) {
				throw InternalException("Invalid GQL FILTER clause payload");
			}
			auto predicate = bind_predicate(clause.predicate_index);
			if (!for_lists.empty() || !saw_match_clause) {
				// A filter after FOR, or in a query without MATCH, applies to the lowered rows.
				for_filters.push_back(std::move(predicate));
				bound_predicate_indices[clause.predicate_index] = true;
				break;
			}
			if (defer_input_predicate(predicate, clause.optional_stage > 0)) {
				bound_predicate_indices[clause.predicate_index] = true;
				break;
			}
			auto filter = make_shared_ptr<GqlLogicalFilter>(std::move(predicate));
			if (active_optional_apply && active_optional_apply->optional_stage == clause.optional_stage) {
				filter->child = std::move(active_optional_apply->right);
				active_optional_apply->right = std::move(filter);
			} else if (clause.optional_stage > 0) {
				throw InternalException("GQL FILTER has no active OPTIONAL MATCH stage");
			} else {
				filter->child = std::move(current);
				current = std::move(filter);
			}
			bound_predicate_indices[clause.predicate_index] = true;
			break;
		}
		case GqlQueryClauseType::LET: {
			if (saw_return_clause || saw_call_clause || clause.let_count == 0 ||
			    clause.let_begin > statement.let_bindings.size() ||
			    clause.let_count > statement.let_bindings.size() - clause.let_begin) {
				throw InternalException("Invalid GQL LET clause payload");
			}
			for (idx_t let_index = clause.let_begin; let_index < clause.let_begin + clause.let_count; let_index++) {
				auto &binding = statement.let_bindings[let_index];
				if (!binding.expression) {
					throw InternalException("GQL LET binding has no expression");
				}
				if (FindBindingIndex(binding.variable.value) != DConstants::INVALID_INDEX ||
				    let_bindings.find(binding.variable.value) != let_bindings.end()) {
					throw BinderException("GQL LET variable '%s' is already defined", binding.variable.value);
				}
				ValidateLetExpression(*binding.expression);
				let_bindings.emplace(binding.variable.value, binding.expression.get());
			}
			// LET expressions are currently inlined, but their clause boundary is
			// still semantically material: later FILTER clauses operate after the
			// LEFT_APPLY rather than becoming optional-match predicates.
			active_optional_apply.reset();
			break;
		}
		case GqlQueryClauseType::CALL: {
			if (!saw_match_clause || saw_return_clause || saw_call_clause ||
			    clause.procedure_call_index >= statement.procedure_calls.size()) {
				throw InternalException("Invalid GQL CALL clause placement");
			}
			const auto &call = statement.procedure_calls[clause.procedure_call_index];
			auto definition = GqlFindProcedure(call.procedure_namespace.value, call.procedure_name.value);
			if (!definition) {
				throw BinderException("Unknown GQL procedure '%s.%s'", call.procedure_namespace.value,
				                      call.procedure_name.value);
			}
			idx_t required_arguments = 0;
			for (const auto &argument : definition->arguments) {
				required_arguments += !argument.optional;
			}
			if (call.arguments.size() < required_arguments || call.arguments.size() > definition->arguments.size()) {
				throw BinderException("GQL procedure '%s.%s' expects between %llu and %llu arguments, "
				                      "got %llu",
				                      definition->procedure_namespace, definition->name,
				                      static_cast<unsigned long long>(required_arguments),
				                      static_cast<unsigned long long>(definition->arguments.size()),
				                      static_cast<unsigned long long>(call.arguments.size()));
			}

			auto input_project = make_shared_ptr<GqlLogicalProject>();
			auto logical_call = make_shared_ptr<GqlLogicalCall>();
			logical_call->procedure_namespace = definition->procedure_namespace;
			logical_call->procedure_name = definition->name;
			logical_call->input_mode = definition->input_mode;
			for (idx_t argument_index = 0; argument_index < call.arguments.size(); argument_index++) {
				const auto &argument = definition->arguments[argument_index];
				const auto &expression = call.arguments[argument_index];
				if (!expression) {
					throw InternalException("GQL procedure argument is empty");
				}
				if (argument.mode == GqlProcedureArgumentMode::CONFIGURATION) {
					if (expression->type != GqlExpressionType::LITERAL) {
						throw BinderException("GQL procedure configuration argument '%s' must be constant",
						                      argument.name);
					}
					auto type = LiteralType(expression->literal);
					if (type.id != argument.type.id) {
						throw BinderException("GQL procedure configuration argument '%s' has an invalid type",
						                      argument.name);
					}
					logical_call->configuration_arguments.push_back(expression->literal);
					continue;
				}
				auto bound = BindExpression(*expression);
				if (ContainsAggregate(*bound)) {
					throw BinderException("GQL procedure input argument '%s' cannot contain an aggregate",
					                      argument.name);
				}
				if (bound->result_type.id != argument.type.id &&
				    !(argument.type.id == GqlTypeId::ELEMENT_ID && bound->result_type.id == GqlTypeId::INTEGER)) {
					throw BinderException("GQL procedure input argument '%s' has an invalid type", argument.name);
				}
				input_project->projections.push_back(
				    {std::move(bound), "gql_call_input_" + to_string(argument_index), expression->source});
			}
			if (definition->input_mode == GqlProcedureInputMode::ROW) {
				throw NotImplementedException("Row-correlated GQL procedure execution is not implemented");
			}
			if (definition->input_mode == GqlProcedureInputMode::NONE) {
				if (!input_project->projections.empty()) {
					throw InternalException("No-input GQL procedure has row input arguments");
				}
				auto marker = make_shared_ptr<GqlBoundExpression>();
				marker->expression_type = GqlExpressionType::LITERAL;
				marker->literal.type = GqlLiteralType::INTEGER;
				marker->literal.value = "1";
				marker->result_type = {GqlTypeId::INTEGER, false};
				input_project->projections.push_back({std::move(marker), "gql_call_input_marker", call.source});
			} else if (input_project->projections.empty()) {
				throw InternalException("Batch GQL procedure has no input arguments");
			}
			input_project->child = std::move(current);
			logical_call->child = std::move(input_project);
			for (const auto &output : definition->outputs) {
				logical_call->output_names.push_back(output.name);
				logical_call->output_types.push_back(output.type);
			}
			current = std::move(logical_call);

			// A blocking batch procedure replaces its input relation. Only YIELD
			// names are visible after the CALL; arbitrary upstream rows cannot be
			// meaningfully correlated with one result row from a whole-frontier run.
			scopes.emplace_back();
			current_scope = scopes.size() - 1;
			let_bindings.clear();
			case_insensitive_set_t yielded_names;
			for (const auto &yield : call.yield_items) {
				idx_t output_index = DConstants::INVALID_INDEX;
				for (idx_t index = 0; index < definition->outputs.size(); index++) {
					if (StringUtil::CIEquals(definition->outputs[index].name, yield.field.value)) {
						output_index = index;
						break;
					}
				}
				if (output_index == DConstants::INVALID_INDEX) {
					throw BinderException("GQL procedure '%s.%s' has no output '%s'", definition->procedure_namespace,
					                      definition->name, yield.field.value);
				}
				auto visible_name = yield.alias.IsEmpty() ? yield.field.value : yield.alias.value;
				if (!yielded_names.insert(visible_name).second) {
					throw BinderException("Duplicate GQL YIELD name '%s'", visible_name);
				}
				GqlBinding binding;
				binding.name = visible_name;
				binding.index = output_index;
				binding.type = definition->outputs[output_index].type;
				binding.source = yield.source;
				binding.binding_source = GqlBinding::Source::PROCEDURE;
				DefineBinding(std::move(binding));
			}
			saw_call_clause = true;
			active_optional_apply.reset();
			break;
		}
		case GqlQueryClauseType::RETURN:
			if (saw_return_clause) {
				throw InternalException("Invalid GQL RETURN clause placement");
			}
			saw_return_clause = true;
			break;
		}
	}
	for (auto is_bound : bound_patterns) {
		if (!is_bound) {
			throw InternalException("GQL pattern is not owned by an ordered MATCH clause");
		}
	}
	for (auto is_bound : bound_predicate_indices) {
		if (!is_bound) {
			throw InternalException("GQL predicate is not owned by an ordered query clause");
		}
	}
	if (!statement.has_mutation && !saw_return_clause) {
		throw InternalException("GQL query has no RETURN clause");
	}
	// A query without MATCH reads no graph; it starts from one empty row.
	const bool matchless = !current;
	if (matchless && !statement.procedure_calls.empty()) {
		throw InternalException("GQL query has no MATCH pipeline");
	}
	if (!statement.procedure_calls.empty() && !saw_call_clause) {
		throw InternalException("GQL procedure is not owned by an ordered CALL clause");
	}

	auto project = make_shared_ptr<GqlLogicalProject>();
	vector<GqlBoundMutation> bound_mutations;
	shared_ptr<GqlBoundInsert> bound_insertion;
	if (statement.has_mutation) {
		if (statement.insertion) {
			bound_insertion = make_shared_ptr<GqlBoundInsert>();
			unordered_map<string, pair<bool, idx_t>> inserted_variables;
			auto bind_properties = [&](const GqlInsertElement &element, const string &column_prefix,
			                           vector<GqlBoundInsertProperty> &properties) {
				case_insensitive_set_t names;
				for (idx_t property_index = 0; property_index < element.properties.size(); property_index++) {
					const auto &property = element.properties[property_index];
					if (!names.insert(property.name.value).second) {
						throw BinderException("Duplicate GQL INSERT property '%s'", property.name.value);
					}
					if (!property.expression) {
						throw InternalException("MATCH INSERT property has no expression");
					}
					auto value = BindExpression(*property.expression);
					if (ContainsAggregate(*value)) {
						throw BinderException("GQL aggregate functions are not allowed in INSERT");
					}
					if (!IsScalar(value->result_type.id)) {
						throw BinderException("GQL INSERT property requires a scalar value");
					}
					auto value_column = column_prefix + std::to_string(property_index);
					project->projections.push_back({std::move(value), value_column, property.source});
					properties.push_back({property.name.value, std::move(value_column), property.source});
				}
			};

			for (idx_t vertex_index = 0; vertex_index < statement.insertion->vertices.size(); vertex_index++) {
				const auto &vertex = statement.insertion->vertices[vertex_index];
				GqlBoundInsertVertex bound_vertex;
				bound_vertex.source = vertex.source;
				for (const auto &label : vertex.labels) {
					bound_vertex.labels.push_back(label.value);
				}
				auto existing =
				    vertex.variable.IsEmpty() ? DConstants::INVALID_INDEX : FindBindingIndex(vertex.variable.value);
				if (existing == DConstants::INVALID_INDEX && !vertex.variable.IsEmpty() &&
				    for_variables.count(vertex.variable.value)) {
					// A node from FOR or from the statement before NEXT is an existing endpoint.
					GqlExpression reference;
					reference.type = GqlExpressionType::VARIABLE_REFERENCE;
					reference.variable = vertex.variable;
					reference.source = vertex.source;
					auto bound = BindExpression(reference);
					if (bound->result_type.id != GqlTypeId::NODE) {
						throw BinderException("GQL INSERT cannot reuse bound non-node variable '%s' as a node",
						                      vertex.variable.value);
					}
					if (statement.insertion->edges.empty() || !vertex.labels.empty() || !vertex.properties.empty()) {
						throw BinderException("GQL INSERT node variable '%s' is already bound", vertex.variable.value);
					}
					bound_vertex.existing = true;
					bound_vertex.existing_id_column = "gql_insert_existing_vertex_" + std::to_string(vertex_index);
					project->projections.push_back(
					    {ExternalElementId(std::move(bound)), bound_vertex.existing_id_column, vertex.source});
				} else if (existing != DConstants::INVALID_INDEX) {
					auto &binding = bindings[existing];
					if (binding.type.id != GqlTypeId::NODE) {
						throw BinderException("GQL INSERT cannot reuse bound non-node "
						                      "variable '%s' as a node",
						                      vertex.variable.value);
					}
					if (statement.insertion->edges.empty() || !vertex.labels.empty() || !vertex.properties.empty()) {
						throw BinderException("GQL INSERT node variable '%s' is already bound", vertex.variable.value);
					}
					bound_vertex.existing = true;
					bound_vertex.binding_index = binding.index;
					bound_vertex.existing_id_column = "gql_insert_existing_vertex_" + std::to_string(vertex_index);
					auto id = make_shared_ptr<GqlBoundExpression>();
					id->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
					id->binding_index = binding.index;
					id->result_type = {GqlTypeId::ELEMENT_ID, false};
					project->projections.push_back({std::move(id), bound_vertex.existing_id_column, vertex.source});
				} else {
					bool first_declaration = true;
					if (!vertex.variable.IsEmpty()) {
						auto inserted = inserted_variables.find(vertex.variable.value);
						if (inserted != inserted_variables.end()) {
							if (!inserted->second.first) {
								throw BinderException("GQL INSERT variable '%s' is already defined as an edge",
								                      vertex.variable.value);
							}
							if (!vertex.labels.empty() || !vertex.properties.empty()) {
								throw BinderException("GQL INSERT node variable '%s' is already defined",
								                      vertex.variable.value);
							}
							bound_vertex.allocation_index = inserted->second.second;
							first_declaration = false;
						} else {
							bound_vertex.allocation_index = bound_insertion->new_vertex_count++;
							inserted_variables.emplace(vertex.variable.value,
							                           make_pair(true, bound_vertex.allocation_index));
						}
					} else {
						bound_vertex.allocation_index = bound_insertion->new_vertex_count++;
					}
					bound_vertex.create = first_declaration;
					if (bound_vertex.create) {
						bind_properties(vertex, "gql_insert_vertex_property_" + std::to_string(vertex_index) + "_",
						                bound_vertex.properties);
					}
				}
				bound_insertion->vertices.push_back(std::move(bound_vertex));
			}

			for (idx_t edge_index = 0; edge_index < statement.insertion->edges.size(); edge_index++) {
				const auto &edge = statement.insertion->edges[edge_index];
				if (edge.source_vertex >= bound_insertion->vertices.size() ||
				    edge.target_vertex >= bound_insertion->vertices.size()) {
					throw InternalException("GQL INSERT edge endpoint is outside the vertex path");
				}
				if (!edge.variable.IsEmpty()) {
					if (FindBindingIndex(edge.variable.value) != DConstants::INVALID_INDEX ||
					    inserted_variables.find(edge.variable.value) != inserted_variables.end()) {
						throw BinderException("GQL INSERT edge variable '%s' is already bound", edge.variable.value);
					}
					inserted_variables.emplace(edge.variable.value, make_pair(false, edge_index));
				}
				GqlBoundInsertEdge bound_edge;
				bound_edge.allocation_index = edge_index;
				bound_edge.source_vertex = edge.source_vertex;
				bound_edge.target_vertex = edge.target_vertex;
				bound_edge.undirected = edge.undirected;
				bound_edge.source = edge.source;
				for (const auto &label : edge.labels) {
					bound_edge.labels.push_back(label.value);
				}
				bind_properties(edge, "gql_insert_edge_property_" + std::to_string(edge_index) + "_",
				                bound_edge.properties);
				bound_insertion->edges.push_back(std::move(bound_edge));
			}
			auto row_marker = make_shared_ptr<GqlBoundExpression>();
			row_marker->expression_type = GqlExpressionType::LITERAL;
			row_marker->literal.type = GqlLiteralType::INTEGER;
			row_marker->literal.value = "1";
			row_marker->result_type = {GqlTypeId::INTEGER, false};
			project->projections.push_back({std::move(row_marker), "gql_insert_row_marker", statement.source});
		} else {
			bool saw_null_delete_target = false;
			auto append_mutation = [&](const GqlMutation &mutation, idx_t binding_index, GqlType binding_type,
			                           shared_ptr<GqlBoundExpression> target_expression = nullptr) {
				auto mutation_index = bound_mutations.size();
				GqlBoundMutation bound_mutation;
				bound_mutation.type = mutation.type;
				bound_mutation.binding_index = binding_index;
				bound_mutation.binding_type = binding_type;
				bound_mutation.name = mutation.name.value;
				bound_mutation.detach = mutation.detach;
				bound_mutation.source = mutation.source;

				if (!target_expression) {
					target_expression = make_shared_ptr<GqlBoundExpression>();
					target_expression->expression_type = GqlExpressionType::VARIABLE_REFERENCE;
					target_expression->binding_index = binding_index;
					target_expression->result_type = {GqlTypeId::ELEMENT_ID, false};
				}
				project->projections.push_back(
				    {std::move(target_expression), "gql_target_id_" + std::to_string(mutation_index), mutation.source});
				if (mutation.type == GqlMutationType::SET_PROPERTY) {
					if (!mutation.value) {
						throw InternalException("GQL SET property has no value expression");
					}
					bound_mutation.value = BindExpression(*mutation.value);
					if (ContainsAggregate(*bound_mutation.value)) {
						throw BinderException("GQL aggregate functions are not allowed in SET");
					}
					auto value_type = bound_mutation.value->result_type.id;
					if (value_type == GqlTypeId::UNKNOWN || value_type == GqlTypeId::NODE ||
					    value_type == GqlTypeId::EDGE || value_type == GqlTypeId::PATH) {
						throw NotImplementedException("GQL SET property requires a scalar value");
					}
					project->projections.push_back({bound_mutation.value,
					                                "gql_mutation_value_" + std::to_string(mutation_index),
					                                mutation.source});
				}
				bound_mutations.push_back(std::move(bound_mutation));
			};
			// A node or edge from FOR or from the statement before NEXT is changed through its element ID.
			auto incoming_target = [&](const GqlIdentifier &variable, GqlType &type,
			                           shared_ptr<GqlBoundExpression> &target) {
				if (!for_variables.count(variable.value) ||
				    FindBindingIndex(variable.value) != DConstants::INVALID_INDEX) {
					return false;
				}
				GqlExpression reference;
				reference.type = GqlExpressionType::VARIABLE_REFERENCE;
				reference.variable = variable;
				reference.source = variable.source;
				auto bound = BindExpression(reference);
				if (bound->result_type.id != GqlTypeId::NODE && bound->result_type.id != GqlTypeId::EDGE) {
					throw BinderException("GQL mutation target must be a node or edge");
				}
				type = bound->result_type;
				target = ExternalElementId(std::move(bound));
				return true;
			};
			auto append_delete_binding = [&](const GqlMutation &mutation, const GqlIdentifier &variable) {
				GqlType incoming_type;
				shared_ptr<GqlBoundExpression> incoming;
				if (incoming_target(variable, incoming_type, incoming)) {
					append_mutation(mutation, DConstants::INVALID_INDEX, incoming_type, std::move(incoming));
					return;
				}
				auto symbol_index = ResolveIndex(variable);
				auto &target = bindings[symbol_index];
				if (target.type.id == GqlTypeId::PATH) {
					auto path = path_bindings.find(symbol_index);
					if (path == path_bindings.end()) {
						throw InternalException("GQL path mutation target has no bound elements");
					}
					for (const auto &element : path->second) {
						append_mutation(
						    mutation, element.binding_index,
						    {element.type == GqlPatternElementType::VERTEX ? GqlTypeId::NODE : GqlTypeId::EDGE,
						     target.type.nullable});
					}
					return;
				}
				if (target.type.id != GqlTypeId::NODE && target.type.id != GqlTypeId::EDGE) {
					throw BinderException("GQL DELETE target must resolve to a node, edge, or path");
				}
				append_mutation(mutation, target.index, target.type);
			};
			auto resolve_delete_selection = [&](auto &self, const GqlExpression &expression) -> const GqlExpression & {
				if (expression.type != GqlExpressionType::PROPERTY_REFERENCE) {
					return expression;
				}
				if (!expression.left) {
					throw InternalException("GQL DELETE field selection has no receiver");
				}
				auto &receiver = self(self, *expression.left);
				if (receiver.type != GqlExpressionType::RECORD_CONSTRUCTOR ||
				    receiver.field_names.size() != receiver.arguments.size()) {
					throw BinderException("GQL DELETE field selection requires a record value");
				}
				for (idx_t field_index = 0; field_index < receiver.field_names.size(); field_index++) {
					if (receiver.field_names[field_index].value == expression.property.value) {
						return self(self, *receiver.arguments[field_index]);
					}
				}
				throw BinderException("GQL DELETE record field '%s' does not exist", expression.property.value);
			};
			auto append_delete_target = [&](auto &self, const GqlMutation &mutation,
			                                const GqlExpression &expression) -> void {
				auto &target = resolve_delete_selection(resolve_delete_selection, expression);
				switch (target.type) {
				case GqlExpressionType::VARIABLE_REFERENCE:
					append_delete_binding(mutation, target.variable);
					return;
				case GqlExpressionType::LIST_CONSTRUCTOR:
				case GqlExpressionType::RECORD_CONSTRUCTOR:
					for (const auto &child : target.arguments) {
						self(self, mutation, *child);
					}
					return;
				case GqlExpressionType::LITERAL:
					if (target.literal.type == GqlLiteralType::NULL_VALUE) {
						saw_null_delete_target = true;
						return;
					}
					break;
				default:
					break;
				}
				auto bound_target = BindExpression(target);
				throw BinderException("GQL DELETE target has invalid type %d",
				                      static_cast<int>(bound_target->result_type.id));
			};
			for (const auto &mutation : statement.mutations) {
				if (mutation.type == GqlMutationType::DELETE_ELEMENT) {
					if (!mutation.target) {
						throw InternalException("GQL DELETE mutation has no target expression");
					}
					append_delete_target(append_delete_target, mutation, *mutation.target);
					continue;
				}
				idx_t target_index = DConstants::INVALID_INDEX;
				GqlType target_type;
				shared_ptr<GqlBoundExpression> incoming;
				if (!incoming_target(mutation.variable, target_type, incoming)) {
					auto &target = bindings[ResolveIndex(mutation.variable)];
					if (target.type.id == GqlTypeId::PATH) {
						throw BinderException("GQL path mutation targets are only valid in DELETE");
					}
					if (target.type.id != GqlTypeId::NODE && target.type.id != GqlTypeId::EDGE) {
						throw BinderException("GQL mutation target must be a node or edge");
					}
					target_index = target.index;
					target_type = target.type;
				}
				auto append = [&](const GqlMutation &item) {
					append_mutation(item, target_index, target_type, incoming ? CopyExpression(incoming) : nullptr);
				};
				if (mutation.type == GqlMutationType::SET_PROPERTIES ||
				    (mutation.type == GqlMutationType::MERGE_PROPERTIES && mutation.value)) {
					if (!mutation.value) {
						throw InternalException("GQL property-map mutation has no value expression");
					}
					auto &map = ResolveValueExpression(*mutation.value);
					if (map.type != GqlExpressionType::RECORD_CONSTRUCTOR ||
					    map.field_names.size() != map.arguments.size()) {
						throw BinderException("GQL property-map mutation requires a record value");
					}
					if (mutation.type == GqlMutationType::SET_PROPERTIES) {
						GqlMutation clear;
						clear.type = GqlMutationType::CLEAR_PROPERTIES;
						clear.variable = mutation.variable;
						clear.source = mutation.source;
						append(clear);
					}
					for (idx_t field_index = 0; field_index < map.field_names.size(); field_index++) {
						GqlMutation assignment;
						assignment.type = GqlMutationType::SET_PROPERTY;
						assignment.variable = mutation.variable;
						assignment.name = map.field_names[field_index];
						assignment.value = map.arguments[field_index];
						assignment.source = map.arguments[field_index]->source;
						append(assignment);
					}
					if (mutation.type == GqlMutationType::MERGE_PROPERTIES && map.field_names.empty()) {
						GqlMutation no_op = mutation;
						no_op.value.reset();
						append(no_op);
					}
					continue;
				}
				append(mutation);
			}
			if (bound_mutations.empty() && saw_null_delete_target) {
				GqlBoundMutation null_mutation;
				null_mutation.type = GqlMutationType::DELETE_ELEMENT;
				null_mutation.binding_type = {GqlTypeId::NODE, true};
				null_mutation.detach = statement.mutations[0].detach;
				null_mutation.source = statement.mutations[0].source;
				auto null_target = make_shared_ptr<GqlBoundExpression>();
				null_target->expression_type = GqlExpressionType::LITERAL;
				null_target->literal.type = GqlLiteralType::NULL_VALUE;
				null_target->result_type = {GqlTypeId::ELEMENT_ID, true};
				project->projections.push_back({std::move(null_target), "gql_target_id_0", null_mutation.source});
				bound_mutations.push_back(std::move(null_mutation));
			} else if (bound_mutations.empty()) {
				throw BinderException("GQL DELETE collection target contains no elements");
			}
		}
		if (!statement.insertion) {
			project->distinct = true;
		}
	} else {
		if (statement.return_all) {
			unordered_set<string> visible_names;
			// Hidden variables pass on to the query after an inline call but are not the user's to see.
			auto visible = [&](const string &name) {
				return statement.return_hidden || !StringUtil::StartsWith(name, "__gql_");
			};
			for (const auto &entry : let_bindings) {
				if (visible(entry.first)) {
					visible_names.insert(entry.first);
				}
			}
			for (const auto &entry : for_variables) {
				if (visible(entry.first)) {
					visible_names.insert(entry.first);
				}
			}
			auto scope_index = current_scope;
			while (scope_index != DConstants::INVALID_INDEX) {
				if (scope_index >= scopes.size()) {
					throw InternalException("GQL binder scope parent is invalid");
				}
				for (const auto &entry : scopes[scope_index].bindings) {
					if (visible(entry.first)) {
						visible_names.insert(entry.first);
					}
				}
				scope_index = scopes[scope_index].parent;
			}
			vector<string> sorted_names(visible_names.begin(), visible_names.end());
			std::sort(sorted_names.begin(), sorted_names.end());
			for (const auto &name : sorted_names) {
				GqlIdentifier identifier;
				identifier.value = name;
				auto binding_index = FindBindingIndex(name);
				if (binding_index != DConstants::INVALID_INDEX) {
					identifier.source = bindings[binding_index].source;
				}
				GqlExpression expression;
				expression.type = GqlExpressionType::VARIABLE_REFERENCE;
				expression.variable = identifier;
				expression.source = identifier.source;
				project->projections.push_back({BindExpression(expression), name, identifier.source});
			}
			if (project->projections.empty() && statement.projections.empty()) {
				throw BinderException("GQL RETURN * requires at least one visible variable");
			}
		}
		for (const auto &projection : statement.projections) {
			if (!projection.expression) {
				throw InternalException("GQL MATCH contains an empty projection");
			}
			auto expression = BindExpression(*projection.expression);
			GqlBoundProjection bound_projection;
			bound_projection.name = ProjectionName(projection, *expression);
			bound_projection.expression = std::move(expression);
			bound_projection.source = projection.source;
			project->projections.push_back(std::move(bound_projection));
		}
	}
	project->visible_projection_count = project->projections.size();
	for (const auto &group : statement.group_by_variables) {
		(void)Resolve(group);
	}
	for (const auto &order : statement.order_by) {
		GqlBoundOrderBy bound_order;
		bound_order.expression = BindExpression(*order.expression);
		for (idx_t index = 0; index < project->projections.size(); index++) {
			if (ExpressionsEqual(*bound_order.expression, *project->projections[index].expression)) {
				bound_order.projection_index = index;
				break;
			}
		}
		if (bound_order.projection_index == DConstants::INVALID_INDEX) {
			if (statement.distinct || saw_call_clause) {
				throw BinderException("GQL ORDER BY expressions must appear in RETURN when DISTINCT or CALL is used");
			}
			bound_order.projection_index = project->projections.size();
			GqlBoundProjection hidden_order;
			hidden_order.expression = bound_order.expression;
			hidden_order.name = "gql_hidden_order_" + to_string(project->order_by.size());
			hidden_order.source = order.source;
			project->projections.push_back(std::move(hidden_order));
		}
		bound_order.descending = order.descending;
		bound_order.nulls_first = order.nulls_first;
		bound_order.null_order_specified = order.null_order_specified;
		bound_order.source = order.source;
		project->order_by.push_back(std::move(bound_order));
	}
	if (!statement.has_mutation) {
		project->distinct = statement.distinct;
		project->has_offset = statement.has_offset;
		project->has_limit = statement.has_limit;
		project->offset = statement.offset;
		project->limit = statement.limit;
	}
	if (project->projections.empty()) {
		throw BinderException("GQL MATCH requires at least one projection");
	}
	shared_ptr<GqlForLowering> for_lowering;
	if (!for_lists.empty() || !input_columns.empty() || matchless) {
		// The plan computes the per-match inputs; the FOR lowering unnests and projects.
		for_lowering = make_shared_ptr<GqlForLowering>();
		vector<GqlBoundProjection> inputs;
		vector<Value> input_programs;
		// Without MATCH there are no per-match inputs: every expression is computed after unnesting.
		auto extract = [&](const shared_ptr<GqlBoundExpression> &expression) {
			auto copy = CopyExpression(expression);
			return matchless ? copy : ExtractForInputs(copy, inputs, input_programs, single_optional_after_next);
		};
		for (auto &list : for_lists) {
			for_lowering->items.push_back({extract(list), "", ""});
		}
		for (auto &filter : for_filters) {
			for_lowering->filters.push_back(extract(filter));
		}
		for_lowering->optional_next_match = single_optional_after_next;
		for (auto &filter : optional_join_filters) {
			for_lowering->optional_join_filters.push_back(extract(filter));
		}
		for (auto &projection : project->projections) {
			for_lowering->projections.push_back({extract(projection.expression), projection.name, projection.source});
		}
		for_lowering->matchless = matchless;
		if (inputs.empty() && !matchless) {
			// Each match still yields its own rows.
			auto marker = make_shared_ptr<GqlBoundExpression>();
			marker->expression_type = GqlExpressionType::LITERAL;
			marker->literal = {GqlLiteralType::INTEGER, "1"};
			marker->result_type = {GqlTypeId::INTEGER, false};
			inputs.push_back({std::move(marker), "__gql_for_row", statement.source});
		}
		for (const auto &input : inputs) {
			for_lowering->input_names.push_back(input.name);
		}
		auto first_input_column = for_lowering->input_names.size();
		for (idx_t column = 0; column < input_columns.size(); column++) {
			for_lowering->next_input_names.push_back("__gql_next_" + to_string(column));
			for_lowering->input_names.push_back(for_lowering->next_input_names.back());
		}
		auto first_for_column = for_lowering->input_names.size();
		for (idx_t index = 0; index < for_lowering->items.size(); index++) {
			auto &item = for_lowering->items[index];
			item.value_name = "__gql_for_value_" + to_string(index);
			item.ordinal_name = "__gql_for_ordinal_" + to_string(index);
			for_lowering->input_names.push_back(item.value_name);
			for_lowering->input_names.push_back(item.ordinal_name);
			RenumberForReferences(*item.list, first_input_column, first_for_column);
		}
		for (auto &filter : for_lowering->filters) {
			RenumberForReferences(*filter, first_input_column, first_for_column);
		}
		for (auto &filter : for_lowering->optional_join_filters) {
			RenumberForReferences(*filter, first_input_column, first_for_column);
		}
		for (auto &projection : for_lowering->projections) {
			RenumberForReferences(*projection.expression, first_input_column, first_for_column);
		}
		for_lowering->visible_projection_count = project->visible_projection_count;
		for_lowering->order_by = std::move(project->order_by);
		for_lowering->distinct = project->distinct;
		for_lowering->has_offset = project->has_offset;
		for_lowering->has_limit = project->has_limit;
		for_lowering->offset = project->offset;
		for_lowering->limit = project->limit;
		if (matchless) {
			auto marker = make_shared_ptr<GqlBoundExpression>();
			marker->expression_type = GqlExpressionType::LITERAL;
			marker->literal = {GqlLiteralType::INTEGER, "1"};
			marker->result_type = {GqlTypeId::INTEGER, false};
			inputs.push_back({std::move(marker), "__gql_for_row", statement.source});
			current = make_shared_ptr<GqlLogicalUnit>();
		}
		project->projections = std::move(inputs);
		project->visible_projection_count = project->projections.size();
		project->order_by.clear();
		project->distinct = false;
		project->has_offset = false;
		project->has_limit = false;
		project->offset = 0;
		project->limit = 0;
	}
	project->child = std::move(current);

	GqlLogicalPlan result;
	result.for_lowering = std::move(for_lowering);
	result.bindings = bindings;
	result.external_seeds = external_node_seeds;
	result.root = std::move(project);
	result.binding_count = next_binding_index;
	result.mutations = std::move(bound_mutations);
	result.insertion = std::move(bound_insertion);
	if (!matchless) {
		GqlOptimize(result);
	}
	return result;
}

} // namespace duckdb
