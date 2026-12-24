#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/exception.hpp"

namespace duckdb {

struct GqlSourceRange {
	idx_t start_offset = 0;
	idx_t end_offset = 0;
	idx_t start_line = 0;
	idx_t start_column = 0;
	idx_t end_line = 0;
	idx_t end_column = 0;
};

struct GqlIdentifier {
	string value;
	bool delimited = false;
	GqlSourceRange source;

	bool IsEmpty() const {
		return value.empty();
	}
};

//! ANY SHORTEST gives one path per endpoint pair. ALL SHORTEST gives each shortest path,
//! as one row or, when FOR unwinds its group variable, as one row per edge.
static constexpr uint8_t GQL_PATH_SEARCH_ANY = 1;
static constexpr uint8_t GQL_PATH_SEARCH_ALL = 2;
static constexpr uint8_t GQL_PATH_SEARCH_ALL_STEPS = 3;

enum class GqlLiteralType : uint8_t { NULL_VALUE, BOOLEAN, INTEGER, DECIMAL, DOUBLE, STRING, BYTE_STRING, PARAMETER };

struct GqlLiteral {
	GqlLiteralType type = GqlLiteralType::STRING;
	string value;
	GqlSourceRange source;
};

struct GqlExpression;

struct GqlPropertyAssignment {
	GqlIdentifier name;
	GqlLiteral value;
	shared_ptr<GqlExpression> expression;
	GqlSourceRange source;
};

struct GqlInsertElement {
	GqlIdentifier variable;
	vector<GqlIdentifier> labels;
	vector<GqlPropertyAssignment> properties;
	GqlSourceRange source;
};

struct GqlInsertEdge : GqlInsertElement {
	idx_t source_vertex = 0;
	idx_t target_vertex = 0;
	//! Written ~[ ]~; stored from its left node to its right node.
	bool undirected = false;
};

enum class GqlPatternElementType : uint8_t { VERTEX, EDGE };
//! The edges an edge pattern matches. ANY (-[ ]-) matches every edge in either orientation; UNDIRECTED (~[ ]~)
//! matches only edges of undirected types; LEFT_OR_RIGHT (<-[ ]->) matches only directed edges.
enum class GqlEdgeDirection : uint8_t {
	RIGHT,
	LEFT,
	ANY,
	UNDIRECTED,
	LEFT_OR_UNDIRECTED,
	UNDIRECTED_OR_RIGHT,
	LEFT_OR_RIGHT
};

struct GqlPatternElement {
	GqlPatternElementType type = GqlPatternElementType::VERTEX;
	GqlEdgeDirection edge_direction = GqlEdgeDirection::RIGHT;
	bool quantified = false;
	bool unbounded = false;
	//! Path search on a quantified edge. Zero for none, otherwise a GQL_PATH_SEARCH value.
	uint8_t shortest = 0;
	idx_t minimum_repetitions = 1;
	idx_t maximum_repetitions = 1;
	GqlIdentifier variable;
	vector<GqlIdentifier> labels;
	//! A label expression that is not a conjunction of labels, such as A|B or !A, in place of labels. Its LABELED
	//! leaves name one label each and have no element yet; the binder applies them to this element.
	shared_ptr<GqlExpression> label_expression;
	GqlSourceRange source;
	GqlSourceRange quantifier_source;
};

struct GqlPattern {
	vector<GqlPatternElement> elements;
	GqlIdentifier variable;
	bool optional = false;
	idx_t optional_stage = 0;
	GqlSourceRange source;
};

enum class GqlExpressionType : uint8_t {
	LITERAL,
	VARIABLE_REFERENCE,
	PROPERTY_REFERENCE,
	ELEMENT_ID,
	FUNCTION,
	UNARY,
	BINARY,
	IS_NULL,
	LABELED,
	LIST_CONSTRUCTOR,
	RECORD_CONSTRUCTOR
};

enum class GqlUnaryOperator : uint8_t { PLUS, MINUS, NOT };

enum class GqlBinaryOperator : uint8_t {
	MULTIPLY,
	DIVIDE,
	ADD,
	SUBTRACT,
	CONCATENATE,
	EQUAL,
	NOT_EQUAL,
	LESS_THAN,
	GREATER_THAN,
	LESS_THAN_OR_EQUAL,
	GREATER_THAN_OR_EQUAL,
	AND,
	OR,
	XOR
};

struct GqlExpression {
	GqlExpressionType type = GqlExpressionType::LITERAL;
	GqlLiteral literal;
	GqlIdentifier variable;
	GqlIdentifier property;
	GqlUnaryOperator unary_operator = GqlUnaryOperator::PLUS;
	GqlBinaryOperator binary_operator = GqlBinaryOperator::EQUAL;
	string function_name;
	bool aggregate = false;
	bool distinct = false;
	bool negated = false;
	shared_ptr<GqlExpression> left;
	shared_ptr<GqlExpression> right;
	vector<shared_ptr<GqlExpression>> arguments;
	vector<GqlIdentifier> field_names;
	GqlSourceRange source;
};

struct GqlProjection {
	shared_ptr<GqlExpression> expression;
	GqlIdentifier alias;
	GqlSourceRange source;
};

struct GqlOrderBy {
	shared_ptr<GqlExpression> expression;
	bool descending = false;
	bool nulls_first = false;
	bool null_order_specified = false;
	GqlSourceRange source;
};

struct GqlYieldItem {
	GqlIdentifier field;
	GqlIdentifier alias;
	GqlSourceRange source;
};

// A procedure invocation embedded in a linear query. Unlike the standalone
// CALL statement, arguments are expressions so a procedure can declare that
// selected arguments are evaluated over the complete upstream row set.
struct GqlProcedureCall {
	GqlIdentifier procedure_namespace;
	GqlIdentifier procedure_name;
	vector<shared_ptr<GqlExpression>> arguments;
	vector<GqlYieldItem> yield_items;
	GqlSourceRange source;
};

// Linear queries are represented as an ordered clause stream. Clause payloads
// reference the statement-owned AST pools by index so copying a statement for
// a physical alternative does not duplicate or invalidate its query shape.
// This is the compatibility seam for migrating the remaining flat fields below
// into dedicated clause payload arenas.
enum class GqlQueryClauseType : uint8_t { MATCH, LET, FILTER, CALL, RETURN, FOR, INLINE_CALL };

struct GqlQueryClause {
	GqlQueryClauseType type = GqlQueryClauseType::MATCH;
	GqlSourceRange source;

	// MATCH payload: a contiguous range in GqlMatchStatement::patterns and any
	// graph-pattern WHERE predicates owned by this MATCH.
	idx_t pattern_begin = 0;
	idx_t pattern_count = 0;
	vector<idx_t> predicate_indices;
	bool optional = false;
	idx_t optional_stage = 0;

	// FILTER payload: one entry in GqlMatchStatement::predicates.
	idx_t predicate_index = DConstants::INVALID_INDEX;

	// LET payload: a contiguous range in GqlMatchStatement::let_bindings.
	idx_t let_begin = 0;
	idx_t let_count = 0;

	// CALL payload: one entry in GqlMatchStatement::procedure_calls.
	idx_t procedure_call_index = DConstants::INVALID_INDEX;

	// FOR payload: one entry in GqlMatchStatement::for_items.
	idx_t for_index = DConstants::INVALID_INDEX;

	// INLINE_CALL payload: one entry in GqlMatchStatement::inline_calls.
	idx_t inline_call_index = DConstants::INVALID_INDEX;
};

class GqlStatement;

//! [OPTIONAL] CALL [(variables)] { procedure }: the procedure runs for each incoming row.
struct GqlInlineCall {
	shared_ptr<GqlStatement> body;
	bool optional = false;
	//! Without a variable scope clause every incoming variable is visible in the body.
	bool has_scope = false;
	vector<GqlIdentifier> scope;
	GqlSourceRange source;
};

//! FOR variable IN list [WITH ORDINALITY | WITH OFFSET position]: one row per list element.
struct GqlForItem {
	GqlIdentifier variable;
	shared_ptr<GqlExpression> list;
	//! Empty without WITH ORDINALITY or WITH OFFSET.
	GqlIdentifier position;
	//! WITH OFFSET counts from 0; WITH ORDINALITY counts from 1.
	bool offset = false;
	GqlSourceRange source;
};

struct GqlLetBinding {
	GqlIdentifier variable;
	shared_ptr<GqlExpression> expression;
	GqlSourceRange source;
};

enum class GqlMutationType : uint8_t {
	SET_PROPERTY,
	SET_PROPERTIES,
	SET_LABEL,
	CLEAR_PROPERTIES,
	MERGE_PROPERTIES,
	REMOVE_PROPERTY,
	REMOVE_LABEL,
	DELETE_ELEMENT
};

struct GqlMutation {
	GqlMutationType type = GqlMutationType::SET_PROPERTY;
	GqlIdentifier variable;
	GqlIdentifier name;
	shared_ptr<GqlExpression> target;
	shared_ptr<GqlExpression> value;
	bool detach = false;
	GqlSourceRange source;
};

enum class GqlStatementType : uint8_t {
	CREATE_GRAPH,
	COPY_GRAPH,
	ANALYZE_GRAPH,
	DROP_GRAPH,
	SESSION_SET_GRAPH,
	SESSION_RESET_GRAPH,
	CREATE_SCHEMA,
	DROP_SCHEMA,
	CREATE_GRAPH_TYPE,
	DROP_GRAPH_TYPE,
	SESSION_SET_SCHEMA,
	SESSION_RESET_SCHEMA,
	SESSION_RESET_CHARACTERISTICS,
	SESSION_SET_VALUE,
	SESSION_RESET_PARAMETERS,
	SESSION_SET_TIME_ZONE,
	SESSION_RESET_TIME_ZONE,
	COMPOSITE_QUERY,
	INSERT,
	MERGE,
	CALL,
	MATCH,
	UNSUPPORTED
};

enum class GqlGraphSchemaKind : uint8_t { ANY, INLINE };

//! Where a graph's or graph type's element types come from.
enum class GqlGraphSchemaSource : uint8_t { DECLARED, GRAPH_TYPE, LIKE_GRAPH, COPY_OF_GRAPH_TYPE };

//! A schema reference kept as written: empty for the session's current schema,
//! "/" or "/a/b" when absolute, and "." or "../a" when relative to the current schema.
//! Resolution against the session happens when the statement is planned.
struct GqlCatalogReference {
	string schema;
	GqlIdentifier name;

	bool IsEmpty() const {
		return name.IsEmpty();
	}
};

struct GqlGraphPropertyDefinition {
	GqlIdentifier name;
	string gql_type;
	bool nullable = true;
	GqlSourceRange source;
};

struct GqlGraphElementDefinition {
	GqlPatternElementType kind = GqlPatternElementType::VERTEX;
	GqlIdentifier type_name;
	GqlIdentifier local_alias;
	vector<GqlIdentifier> labels;
	//! The labels before IMPLIES that identify this element type; empty when it has no key label set.
	vector<GqlIdentifier> key_labels;
	vector<GqlGraphPropertyDefinition> properties;
	GqlIdentifier source_alias;
	GqlIdentifier target_alias;
	//! An endpoint given by its node type's labels, as in (:Person)-[:KNOWS]->(:Person), instead of an alias.
	vector<GqlIdentifier> source_labels;
	vector<GqlIdentifier> target_labels;
	GqlEdgeDirection direction = GqlEdgeDirection::RIGHT;
	GqlSourceRange source;
};

struct GqlGraphSchemaDefinition {
	GqlGraphSchemaKind kind = GqlGraphSchemaKind::ANY;
	bool typed = false;
	vector<GqlGraphElementDefinition> elements;
	//! Non-declared sources name the graph type or graph whose element types are copied at creation.
	GqlGraphSchemaSource source = GqlGraphSchemaSource::DECLARED;
	GqlCatalogReference source_reference;
};

struct GqlGraphPropertyColumnMapping {
	GqlIdentifier source_column;
	GqlIdentifier property_name;
};

struct GqlGraphElementTableMapping {
	GqlPatternElementType kind = GqlPatternElementType::VERTEX;
	string qualified_table;
	GqlIdentifier schema_type;
	GqlIdentifier key_column;
	GqlIdentifier source_column;
	GqlIdentifier target_column;
	GqlIdentifier source_schema_type;
	GqlIdentifier target_schema_type;
	vector<GqlGraphPropertyColumnMapping> properties;
};

struct GqlReferencedGraphDefinition {
	bool present = false;
	vector<GqlGraphElementTableMapping> elements;
	string snapshot_policy = "LIVE";
	string access_mode = "READ_ONLY";
	bool validate = true;
};

class GqlStatement {
public:
	GqlStatement(GqlStatementType type_p, GqlSourceRange source_p) : type(type_p), source(std::move(source_p)) {
	}
	virtual ~GqlStatement() {
	}

	//! Names of dynamic parameters such as $personId, in order of first appearance.
	vector<string> parameter_names;
	//! AT <schema>: the schema that unqualified catalog names resolve against, instead of the session's.
	string at_schema;
	bool has_at_schema = false;
	//! USE <graph>: the graph this statement reads or writes, instead of the session's.
	GqlCatalogReference use_graph;
	//! USE CURRENT_GRAPH keeps the session's graph.
	bool use_current_graph = false;

	template <class TARGET>
	const TARGET &Cast() const {
		auto result = dynamic_cast<const TARGET *>(this);
		if (!result) {
			throw InternalException("Invalid GQL AST statement cast");
		}
		return *result;
	}

	template <class TARGET>
	TARGET &Cast() {
		auto result = dynamic_cast<TARGET *>(this);
		if (!result) {
			throw InternalException("Invalid GQL AST statement cast");
		}
		return *result;
	}

	GqlStatementType type;
	GqlSourceRange source;
};

class GqlCreateGraphStatement final : public GqlStatement {
public:
	GqlCreateGraphStatement(GqlSourceRange source_p, GqlIdentifier graph_name_p, bool if_not_exists_p,
	                        GqlGraphSchemaDefinition schema_p)
	    : GqlStatement(GqlStatementType::CREATE_GRAPH, std::move(source_p)), graph_name(std::move(graph_name_p)),
	      if_not_exists(if_not_exists_p), schema(std::move(schema_p)) {
	}

	GqlIdentifier graph_name;
	string graph_schema;
	bool if_not_exists;
	bool or_replace = false;
	GqlGraphSchemaDefinition schema;
	GqlReferencedGraphDefinition referenced;
	//! AS COPY OF <graph>: the graph whose nodes and edges the new graph starts with.
	GqlCatalogReference copy_source;
};

class GqlCreateSchemaStatement final : public GqlStatement {
public:
	GqlCreateSchemaStatement(GqlSourceRange source_p, string schema_p, bool if_not_exists_p)
	    : GqlStatement(GqlStatementType::CREATE_SCHEMA, std::move(source_p)), schema(std::move(schema_p)),
	      if_not_exists(if_not_exists_p) {
	}

	string schema;
	bool if_not_exists;
};

class GqlDropSchemaStatement final : public GqlStatement {
public:
	GqlDropSchemaStatement(GqlSourceRange source_p, string schema_p, bool if_exists_p)
	    : GqlStatement(GqlStatementType::DROP_SCHEMA, std::move(source_p)), schema(std::move(schema_p)),
	      if_exists(if_exists_p) {
	}

	string schema;
	bool if_exists;
};

class GqlCreateGraphTypeStatement final : public GqlStatement {
public:
	GqlCreateGraphTypeStatement(GqlSourceRange source_p, GqlCatalogReference graph_type_p, bool if_not_exists_p,
	                            bool or_replace_p, GqlGraphSchemaDefinition schema_p)
	    : GqlStatement(GqlStatementType::CREATE_GRAPH_TYPE, std::move(source_p)), graph_type(std::move(graph_type_p)),
	      if_not_exists(if_not_exists_p), or_replace(or_replace_p), schema(std::move(schema_p)) {
	}

	GqlCatalogReference graph_type;
	bool if_not_exists;
	bool or_replace;
	GqlGraphSchemaDefinition schema;
};

class GqlDropGraphTypeStatement final : public GqlStatement {
public:
	GqlDropGraphTypeStatement(GqlSourceRange source_p, GqlCatalogReference graph_type_p, bool if_exists_p)
	    : GqlStatement(GqlStatementType::DROP_GRAPH_TYPE, std::move(source_p)), graph_type(std::move(graph_type_p)),
	      if_exists(if_exists_p) {
	}

	GqlCatalogReference graph_type;
	bool if_exists;
};

//! SESSION SET VALUE [IF NOT EXISTS] $name [[::] type] = expression
class GqlSessionSetValueStatement final : public GqlStatement {
public:
	GqlSessionSetValueStatement(GqlSourceRange source_p, string name_p, shared_ptr<GqlExpression> expression_p)
	    : GqlStatement(GqlStatementType::SESSION_SET_VALUE, std::move(source_p)), name(std::move(name_p)),
	      expression(std::move(expression_p)) {
	}

	string name;
	shared_ptr<GqlExpression> expression;
	//! The declared value type as written, or empty.
	string value_type;
	bool if_not_exists = false;
};

//! SESSION RESET [ALL] PARAMETERS, or SESSION RESET [PARAMETER] $name when name is set.
class GqlSessionResetParametersStatement final : public GqlStatement {
public:
	GqlSessionResetParametersStatement(GqlSourceRange source_p, string name_p)
	    : GqlStatement(GqlStatementType::SESSION_RESET_PARAMETERS, std::move(source_p)), name(std::move(name_p)) {
	}

	string name;
};

class GqlSessionSetTimeZoneStatement final : public GqlStatement {
public:
	GqlSessionSetTimeZoneStatement(GqlSourceRange source_p, string time_zone_p)
	    : GqlStatement(GqlStatementType::SESSION_SET_TIME_ZONE, std::move(source_p)),
	      time_zone(std::move(time_zone_p)) {
	}

	string time_zone;
};

class GqlSessionSetSchemaStatement final : public GqlStatement {
public:
	GqlSessionSetSchemaStatement(GqlSourceRange source_p, string schema_p)
	    : GqlStatement(GqlStatementType::SESSION_SET_SCHEMA, std::move(source_p)), schema(std::move(schema_p)) {
	}

	string schema;
};

//! SESSION RESET SCHEMA, SESSION RESET TIME ZONE, or SESSION RESET [ALL] CHARACTERISTICS and
//! SESSION CLOSE when type is SESSION_RESET_CHARACTERISTICS.
class GqlSessionResetStatement final : public GqlStatement {
public:
	GqlSessionResetStatement(GqlStatementType type_p, GqlSourceRange source_p)
	    : GqlStatement(type_p, std::move(source_p)) {
	}
};

struct GqlAnalyzeGraphStatement : GqlStatement {
	GqlAnalyzeGraphStatement(GqlSourceRange source, GqlIdentifier name)
	    : GqlStatement(GqlStatementType::ANALYZE_GRAPH, std::move(source)), graph_name(std::move(name)) {
	}
	GqlIdentifier graph_name;
};

class GqlCopyGraphStatement final : public GqlStatement {
public:
	GqlCopyGraphStatement(GqlSourceRange source_p, GqlIdentifier graph_name_p, string vertex_path_p, string edge_path_p,
	                      bool validate_p)
	    : GqlStatement(GqlStatementType::COPY_GRAPH, std::move(source_p)), graph_name(std::move(graph_name_p)),
	      vertex_path(std::move(vertex_path_p)), edge_path(std::move(edge_path_p)), validate(validate_p) {
	}

	GqlIdentifier graph_name;
	string vertex_path;
	string edge_path;
	bool validate;
};

class GqlDropGraphStatement final : public GqlStatement {
public:
	GqlDropGraphStatement(GqlSourceRange source_p, GqlIdentifier graph_name_p, bool if_exists_p)
	    : GqlStatement(GqlStatementType::DROP_GRAPH, std::move(source_p)), graph_name(std::move(graph_name_p)),
	      if_exists(if_exists_p) {
	}

	GqlIdentifier graph_name;
	string graph_schema;
	bool if_exists;
};

class GqlSessionSetGraphStatement final : public GqlStatement {
public:
	GqlSessionSetGraphStatement(GqlSourceRange source_p, GqlIdentifier graph_name_p)
	    : GqlStatement(GqlStatementType::SESSION_SET_GRAPH, std::move(source_p)), graph_name(std::move(graph_name_p)) {
	}

	GqlIdentifier graph_name;
	string graph_schema;
};

class GqlSessionResetGraphStatement final : public GqlStatement {
public:
	explicit GqlSessionResetGraphStatement(GqlSourceRange source_p)
	    : GqlStatement(GqlStatementType::SESSION_RESET_GRAPH, std::move(source_p)) {
	}
};

struct GqlInsertResultProjection {
	GqlPatternElementType element_type = GqlPatternElementType::VERTEX;
	idx_t element_index = DConstants::INVALID_INDEX;
	string name;
};

class GqlInsertStatement final : public GqlStatement {
public:
	explicit GqlInsertStatement(GqlSourceRange source_p) : GqlStatement(GqlStatementType::INSERT, std::move(source_p)) {
	}

	vector<GqlInsertElement> vertices;
	vector<GqlInsertEdge> edges;
	vector<GqlInsertResultProjection> return_projections;
};

// MERGE is a project-owned Cypher compatibility extension. It is deliberately
// kept separate from the ISO GQL INSERT AST because ISO/IEC 39075:2024 does not
// define a MERGE statement.
class GqlMergeStatement final : public GqlStatement {
public:
	explicit GqlMergeStatement(GqlSourceRange source_p) : GqlStatement(GqlStatementType::MERGE, std::move(source_p)) {
	}

	GqlInsertElement vertex;
	vector<GqlPropertyAssignment> on_create_properties;
	vector<GqlPropertyAssignment> on_match_properties;
};

class GqlCallStatement final : public GqlStatement {
public:
	explicit GqlCallStatement(GqlSourceRange source_p) : GqlStatement(GqlStatementType::CALL, std::move(source_p)) {
	}

	GqlIdentifier procedure_namespace;
	GqlIdentifier procedure_name;
	vector<GqlLiteral> arguments;
	// Empty entries are positional. Non-empty entries preserve project-owned
	// DuckDB-style `name := value` configuration arguments for CALL pipelines;
	// ISO GQL's imported grammar only models positional procedure arguments.
	vector<GqlIdentifier> argument_names;
	vector<GqlYieldItem> yield_items;
	vector<GqlProjection> projections;
	vector<GqlOrderBy> order_by;
	bool distinct = false;
	bool has_offset = false;
	bool has_limit = false;
	idx_t offset = 0;
	idx_t limit = 0;
};

class GqlMatchStatement final : public GqlStatement {
public:
	explicit GqlMatchStatement(GqlSourceRange source_p) : GqlStatement(GqlStatementType::MATCH, std::move(source_p)) {
	}

	vector<GqlQueryClause> clauses;
	vector<GqlPattern> patterns;
	vector<shared_ptr<GqlExpression>> predicates;
	vector<GqlLetBinding> let_bindings;
	vector<GqlForItem> for_items;
	vector<GqlProcedureCall> procedure_calls;
	vector<GqlProjection> projections;
	vector<GqlOrderBy> order_by;
	vector<GqlIdentifier> group_by_variables;
	vector<GqlMutation> mutations;
	shared_ptr<GqlInsertStatement> insertion;
	vector<GqlInlineCall> inline_calls;
	//! NEXT: the query whose result rows this statement reads, and the YIELD naming its columns.
	shared_ptr<GqlStatement> previous;
	vector<GqlYieldItem> previous_yield;
	//! An inline call this statement reads after `previous`: each previous row joined with the
	//! call's rows for it. Transforming splits a pipeline at its inline calls into such stages.
	shared_ptr<GqlInlineCall> input_call;
	bool has_mutation = false;
	//! A stage that GqlAggregateEarly made, which it leaves alone.
	bool early_aggregated = false;
	bool return_all = false;
	//! RETURN * also returns hidden __gql_ variables, as the query before an inline call does.
	bool return_hidden = false;
	bool distinct = false;
	bool has_offset = false;
	bool has_limit = false;
	idx_t offset = 0;
	idx_t limit = 0;
};

enum class GqlQueryConjunction : uint8_t { UNION, EXCEPT, INTERSECT, OTHERWISE };

//! Linear queries combined left to right: conjunctions[i] joins the result so far with branches[i + 1].
class GqlCompositeQueryStatement final : public GqlStatement {
public:
	explicit GqlCompositeQueryStatement(GqlSourceRange source_p)
	    : GqlStatement(GqlStatementType::COMPOSITE_QUERY, std::move(source_p)) {
	}

	//! Each branch is a GqlMatchStatement without data modification.
	vector<shared_ptr<GqlStatement>> branches;
	vector<GqlQueryConjunction> conjunctions;
	//! Per conjunction: ALL keeps duplicates; set operations default to DISTINCT.
	vector<bool> all;
};

class GqlUnsupportedStatement final : public GqlStatement {
public:
	GqlUnsupportedStatement(GqlSourceRange source_p, string feature_p)
	    : GqlStatement(GqlStatementType::UNSUPPORTED, std::move(source_p)), feature(std::move(feature_p)) {
	}

	string feature;
};

} // namespace duckdb
