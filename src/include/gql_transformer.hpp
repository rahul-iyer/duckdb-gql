#pragma once

#include "gql_ast.hpp"

#include "GQLBaseVisitor.h"

// ANTLR exposes this implementation detail as a macro. DuckDB has a typed
// DConstants::INVALID_INDEX member, so do not leak the ANTLR macro across the
// frontend boundary.
#ifdef INVALID_INDEX
#undef INVALID_INDEX
#endif

namespace duckdb {

class GqlTransformer final : private GQLBaseVisitor {
public:
	explicit GqlTransformer(const string &query_p) : query(query_p) {
	}
	shared_ptr<GqlStatement> Transform(GQLParser::GqlProgramContext &root);
	const vector<string> &ParameterNames() const {
		return parameter_names;
	}

private:
	vector<string> parameter_names;
	//! The bodies of EXISTS predicates transformed but not yet added to their query as inline calls.
	vector<shared_ptr<GqlStatement>> pending_exists;
	idx_t exists_count = 0;
	//! Whether an EXISTS predicate appeared where it cannot become an inline call.
	bool misplaced_exists = false;
	std::any visitCreateGraphStatement(GQLParser::CreateGraphStatementContext *context) override;
	std::any visitDropGraphStatement(GQLParser::DropGraphStatementContext *context) override;
	std::any visitSessionSetGraphClause(GQLParser::SessionSetGraphClauseContext *context) override;
	std::any visitSessionResetCommand(GQLParser::SessionResetCommandContext *context) override;
	std::any visitInsertStatement(GQLParser::InsertStatementContext *context) override;
	std::any visitCreateGraphTypeStatement(GQLParser::CreateGraphTypeStatementContext *context) override;
	std::any visitDropGraphTypeStatement(GQLParser::DropGraphTypeStatementContext *context) override;
	std::any visitCreateSchemaStatement(GQLParser::CreateSchemaStatementContext *context) override;
	std::any visitDropSchemaStatement(GQLParser::DropSchemaStatementContext *context) override;
	std::any visitSessionSetSchemaClause(GQLParser::SessionSetSchemaClauseContext *context) override;
	std::any visitSessionSetTimeZoneClause(GQLParser::SessionSetTimeZoneClauseContext *context) override;
	std::any visitSessionSetValueParameterClause(GQLParser::SessionSetValueParameterClauseContext *context) override;
	std::any visitSessionCloseCommand(GQLParser::SessionCloseCommandContext *context) override;

	shared_ptr<GqlStatement> TransformStatement(GQLParser::GqlProgramContext &root);
	static bool TransformSchemaText(const string &text, string &result);
	static bool TransformObjectParent(GQLParser::CatalogObjectParentReferenceContext *parent, string &schema);
	static bool TransformGraphName(antlr4::ParserRuleContext &name, GqlIdentifier &result);
	bool TransformGraphExpression(GQLParser::GraphExpressionContext *expression, GqlCatalogReference &result,
	                              bool &current);
	static bool TransformGraphTypeReference(GQLParser::GraphTypeReferenceContext *reference,
	                                        GqlCatalogReference &result);

	shared_ptr<GqlInsertStatement> TransformInsert(GQLParser::InsertStatementContext &context, bool allow_expressions);
	bool TransformInsertElement(GQLParser::InsertElementPatternFillerContext *filler, GqlInsertElement &element,
	                            bool allow_expressions);
	bool TransformInlineGraphSchema(GQLParser::NestedGraphTypeSpecificationContext &context,
	                                GqlGraphSchemaDefinition &result);
	bool TransformNodeType(GQLParser::NodeTypeSpecificationContext &context, GqlGraphElementDefinition &result);
	bool TransformEdgeType(GQLParser::EdgeTypeSpecificationContext &context, GqlGraphElementDefinition &result);
	bool TransformEndpointType(antlr4::ParserRuleContext *alias, GQLParser::NodeTypeFillerContext *filler,
	                           GqlIdentifier &result_alias, vector<GqlIdentifier> &result_labels);
	bool TransformNodeTypeFiller(GQLParser::NodeTypeFillerContext *filler, GqlGraphElementDefinition &result);
	bool TransformEdgeTypeFiller(GQLParser::EdgeTypeFillerContext *filler, GqlGraphElementDefinition &result);
	bool TransformGraphTypeLabels(GQLParser::LabelSetPhraseContext *phrase, vector<GqlIdentifier> &result);
	bool TransformGraphTypeProperties(GQLParser::PropertyTypesSpecificationContext *specification,
	                                  vector<GqlGraphPropertyDefinition> &result);
	bool TransformMatch(antlr4::ParserRuleContext &root);
	bool TransformComposite(GQLParser::CompositeQueryExpressionContext &expression);
	shared_ptr<GqlStatement> TransformQueryOperand(antlr4::ParserRuleContext &operand);
	bool TransformNext(GQLParser::StatementBlockContext &block);
	bool TransformCall(GQLParser::GqlProgramContext &root);
	bool TransformMutation(GQLParser::PrimitiveDataModifyingStatementContext &context, GqlMatchStatement &match);
	bool TransformMatchElement(GQLParser::ElementPatternFillerContext *filler, GqlPatternElementType type,
	                           GqlPatternElement &result);
	bool TransformLabelExpression(GQLParser::LabelExpressionContext &context, vector<GqlIdentifier> &labels);
	//! Any label expression as a boolean expression over one-label LABELED tests of element.
	bool TransformLabelPredicate(GQLParser::LabelExpressionContext &context, const shared_ptr<GqlExpression> &element,
	                             shared_ptr<GqlExpression> &result);
	bool TransformProjection(GQLParser::ReturnItemContext *item, GqlProjection &result);
	bool TransformSearchCondition(GQLParser::SearchConditionContext &context, shared_ptr<GqlExpression> &result);
	bool TransformExpression(GQLParser::ValueExpressionContext &context, shared_ptr<GqlExpression> &result);
	bool TransformExpressionPrimary(GQLParser::ValueExpressionPrimaryContext &context,
	                                shared_ptr<GqlExpression> &result);
	bool TransformListConstructor(GQLParser::ListValueConstructorByEnumerationContext &context,
	                              shared_ptr<GqlExpression> &result);
	bool TransformRecordConstructor(GQLParser::RecordConstructorContext &context, shared_ptr<GqlExpression> &result);
	bool TransformChainedLabels(antlr4::ParserRuleContext &first_label, vector<GqlIdentifier> &labels) const;
	bool TransformValueFunction(GQLParser::ValueFunctionContext &context, shared_ptr<GqlExpression> &result);
	bool TransformNumericExpression(GQLParser::NumericValueExpressionContext &context,
	                                shared_ptr<GqlExpression> &result);
	bool TransformNumericFunction(GQLParser::NumericValueFunctionContext &context, shared_ptr<GqlExpression> &result);
	bool TransformAggregate(GQLParser::AggregateFunctionContext &context, shared_ptr<GqlExpression> &result);
	bool TransformUnsignedLiteral(GQLParser::UnsignedLiteralContext &context, GqlLiteral &result);
	bool TransformLiteral(GQLParser::ValueExpressionContext &context, GqlLiteral &result);

	void Unsupported(antlr4::ParserRuleContext &context, const string &feature);
	//! Transforms EXISTS { ... } into a test of a hidden count that an inline call adds to the query.
	bool TransformExists(GQLParser::ExistsPredicateContext &context, shared_ptr<GqlExpression> &result);
	static bool IsRegularIdentifier(const string &value);
	static string UnquoteString(const string &text);
	static GqlIdentifier TransformIdentifier(antlr4::ParserRuleContext &context);
	GqlIdentifier TransformCallArgumentName(GQLParser::ProcedureArgumentContext &context) const;
	static GqlSourceRange SourceRange(antlr4::ParserRuleContext &context);
	GqlSourceRange SourceRange(idx_t start, idx_t end) const;

	const string &query;
	shared_ptr<GqlStatement> statement;
};

} // namespace duckdb
