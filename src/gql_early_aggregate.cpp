#include "gql_early_aggregate.hpp"

#include "gql_catalog.hpp"
#include "gql_layout.hpp"
#include "gql_stages.hpp"
#include "gql_storage.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"

#include <cmath>
#include <functional>

namespace duckdb {

namespace {

//! Vertices of a pattern, as bits.
using VertexSet = uint64_t;

static constexpr idx_t MAX_VERTICES = 32;
//! Parts of a pattern whose order is searched exhaustively.
static constexpr idx_t MAX_UNITS = 8;
//! What one row costs to group, relative to producing it.
static constexpr double GROUP_COST = 2;
//! Rows that a further stage costs whatever it reads.
static constexpr double STAGE_COST = 50000;
//! How many times fewer rows stages must promise. Estimates assume that the edges of a vertex are independent of each
//! other and spread evenly, and a pattern planned as a whole leaves the join order to the planner.
static constexpr double REQUIRED_GAIN = 3;
//! The same when the result ignores how often a row matches: a pattern planned as a whole then skips repeated rows by
//! itself, which its estimate does not show.
static constexpr double REQUIRED_DISTINCT_GAIN = 50;

struct PatternVertex {
	string name;
	vector<GqlIdentifier> labels;
	//! Estimated number of vertices, and the share that conditions on it alone leave.
	double count = 1;
	double selectivity = 1;
};

struct PatternEdge {
	GqlPatternElement element;
	idx_t left;
	idx_t right;
	double count = 0;
};

//! Consecutive edges of one path that stay in one pattern: a path takes no edge twice, which only edges of one type
//! could do.
struct PatternUnit {
	vector<idx_t> edges;
	VertexSet vertices = 0;
};

struct PatternCondition {
	shared_ptr<GqlExpression> expression;
	VertexSet vertices = 0;
	//! The EXISTS bodies whose counts it reads.
	vector<idx_t> bodies;
	double selectivity = 1;
};

struct ExistsBody {
	string name;
	shared_ptr<GqlInlineCall> call;
	VertexSet vertices = 0;
	bool read = false;
};

VertexSet Bit(idx_t vertex) {
	return VertexSet(1) << vertex;
}

string JoinLabels(const vector<GqlIdentifier> &labels) {
	string result;
	for (const auto &label : labels) {
		result += (result.empty() ? "" : ";") + label.value;
	}
	return result;
}

void ForEachExpression(const shared_ptr<GqlExpression> &expression,
                       const std::function<void(const GqlExpression &)> &visit) {
	if (!expression) {
		return;
	}
	visit(*expression);
	ForEachExpression(expression->left, visit);
	ForEachExpression(expression->right, visit);
	for (const auto &argument : expression->arguments) {
		ForEachExpression(argument, visit);
	}
}

shared_ptr<GqlExpression> Variable(const string &name) {
	auto result = make_shared_ptr<GqlExpression>();
	result->type = GqlExpressionType::VARIABLE_REFERENCE;
	result->variable.value = name;
	return result;
}

shared_ptr<GqlExpression> Function(const string &name, vector<shared_ptr<GqlExpression>> arguments,
                                   bool aggregate = false) {
	auto result = make_shared_ptr<GqlExpression>();
	result->type = GqlExpressionType::FUNCTION;
	result->function_name = name;
	result->arguments = std::move(arguments);
	result->aggregate = aggregate;
	return result;
}

//! How many vertices and edges a graph has by label, whatever holds them.
class GraphCounts {
public:
	bool Load(ClientContext &context) {
		const auto name = GqlGetSelectedGraph(context);
		if (name.empty()) {
			return false;
		}
		// Statements are parsed outside of a transaction. These are only estimates, so they need not see what the
		// caller's own transaction wrote.
		Connection connection(*context.db);
		bool loaded = false;
		// Reading a layout for the first time yields it only to transactions that start afterwards.
		for (idx_t attempt = 0; attempt < 2 && !layout; attempt++) {
			connection.context->RunFunctionInTransaction([&]() {
				loaded = GqlTryLoadTableGraph(*connection.context, name, graph);
				if (loaded) {
					layout = GqlTryGetGraphLayout(*connection.context, graph);
				}
			});
			if (!loaded) {
				return false;
			}
			if (!graph.vertex.referenced_sources.empty()) {
				break;
			}
		}
		if (layout) {
			return true;
		}
		for (const auto &source : graph.vertex.referenced_sources) {
			if (!source.row_count.IsValid()) {
				return false;
			}
		}
		for (const auto &source : graph.edge.referenced_sources) {
			if (!source.row_count.IsValid()) {
				return false;
			}
		}
		return !graph.vertex.referenced_sources.empty() && !graph.edge.referenced_sources.empty();
	}

	double Vertices(const vector<GqlIdentifier> &labels) const {
		if (layout) {
			return labels.empty() ? static_cast<double>(layout->vertex_count)
			                      : layout->LabelPopulation(JoinLabels(labels));
		}
		double result = 0;
		for (const auto &source : graph.vertex.referenced_sources) {
			if (HasLabels(source, labels)) {
				result += static_cast<double>(source.row_count.GetIndex());
			}
		}
		return result;
	}

	double Edges(const string &type, const vector<GqlIdentifier> &from, const vector<GqlIdentifier> &to) const {
		if (layout) {
			return layout->EdgeEstimate(type, JoinLabels(from), JoinLabels(to)).edges;
		}
		double result = 0;
		for (const auto &source : graph.edge.referenced_sources) {
			const bool has_type = std::any_of(source.labels.begin(), source.labels.end(),
			                                  [&](const string &label) { return StringUtil::CIEquals(label, type); });
			if (has_type && EndHasLabels(source.source_table_id, from) && EndHasLabels(source.target_table_id, to)) {
				result += static_cast<double>(source.row_count.GetIndex());
			}
		}
		return result;
	}

private:
	static bool HasLabels(const GqlReferencedSource &source, const vector<GqlIdentifier> &labels) {
		return std::all_of(labels.begin(), labels.end(), [&](const GqlIdentifier &label) {
			return std::any_of(source.labels.begin(), source.labels.end(),
			                   [&](const string &other) { return StringUtil::CIEquals(label.value, other); });
		});
	}

	bool EndHasLabels(uint64_t table_id, const vector<GqlIdentifier> &labels) const {
		for (const auto &source : graph.vertex.referenced_sources) {
			if (source.element_table_id == table_id) {
				return HasLabels(source, labels);
			}
		}
		return false;
	}

	GqlTableGraphBinding graph;
	shared_ptr<const GqlGraphLayout> layout;
};

class EarlyAggregation {
public:
	explicit EarlyAggregation(const GqlMatchStatement &query_p) : query(query_p) {
	}

	bool Read() {
		// EXISTS splits a query into stages that pass every variable on. Read them as the one query they were.
		vector<const GqlMatchStatement *> parts;
		for (auto part = &query;;) {
			parts.push_back(part);
			if (!Plain(*part) || (part != &query && !(part->return_all && part->return_hidden))) {
				return false;
			}
			if (!part->input_call) {
				if (part->previous) {
					return false;
				}
				break;
			}
			if (!part->previous || part->previous->type != GqlStatementType::MATCH || !AddBody(*part->input_call)) {
				return false;
			}
			part = &part->previous->Cast<GqlMatchStatement>();
		}
		if (query.return_all) {
			return false;
		}
		std::reverse(parts.begin(), parts.end());
		vector<shared_ptr<GqlExpression>> predicates;
		for (const auto *part : parts) {
			for (const auto &clause : part->clauses) {
				switch (clause.type) {
				case GqlQueryClauseType::MATCH:
					if (clause.optional) {
						return false;
					}
					for (idx_t index = 0; index < clause.pattern_count; index++) {
						if (!AddPath(part->patterns[clause.pattern_begin + index])) {
							return false;
						}
					}
					for (const auto predicate : clause.predicate_indices) {
						predicates.push_back(part->predicates[predicate]);
					}
					break;
				case GqlQueryClauseType::FILTER:
					predicates.push_back(part->predicates[clause.predicate_index]);
					break;
				case GqlQueryClauseType::RETURN:
					break;
				default:
					return false;
				}
			}
		}
		for (auto &body : bodies) {
			if (!ReadBody(body)) {
				return false;
			}
		}
		for (const auto &predicate : predicates) {
			if (!AddCondition(predicate)) {
				return false;
			}
		}
		if (!ReadResult() || units.size() <= 1 || units.size() > MAX_UNITS) {
			return false;
		}
		// Isolated vertices have no unit and would otherwise be dropped along with their predicates.
		const auto all_units = (idx_t(1) << units.size()) - 1;
		const auto all_vertices = (VertexSet(1) << vertices.size()) - 1;
		return Vertices(all_units) == all_vertices;
	}

	//! Estimates the pattern's sizes and picks its stages, or returns false to keep it whole.
	bool Plan(const GraphCounts &counts, bool always) {
		Estimate(counts);
		const auto all = (idx_t(1) << units.size()) - 1;
		struct Best {
			double cost = std::numeric_limits<double>::infinity();
			double rows = 1;
			idx_t previous = 0;
		};
		vector<Best> best(all + 1);
		best[0].cost = 0;
		double whole = 0;
		for (idx_t done = 0; done < all; done++) {
			if (std::isinf(best[done].cost)) {
				continue;
			}
			const auto rest = all & ~done;
			for (idx_t add = rest; add > 0; add = (add - 1) & rest) {
				if (!Connected(done, add)) {
					continue;
				}
				const auto next = done | add;
				const auto rows = Rows(best[done].rows, done, add);
				const auto cost = best[done].cost + STAGE_COST + rows * (next == all ? 1 : 1 + GROUP_COST);
				if (done == 0 && next == all) {
					whole = cost;
					if (always) {
						continue;
					}
				}
				if (cost < best[next].cost) {
					best[next].cost = cost;
					best[next].previous = done;
					best[next].rows = MinValue(rows, Combinations(Live(next)));
				}
			}
		}
		if (whole == 0 || std::isinf(best[all].cost) || best[all].previous == 0 ||
		    (!always && best[all].cost * (counts_rows ? REQUIRED_GAIN : REQUIRED_DISTINCT_GAIN) > whole)) {
			return false;
		}
		for (idx_t at = all; at > 0; at = best[at].previous) {
			stages.push_back(at & ~best[at].previous);
		}
		std::reverse(stages.begin(), stages.end());
		return true;
	}

	shared_ptr<GqlMatchStatement> Build() {
		shared_ptr<GqlMatchStatement> previous;
		string weight;
		idx_t done = 0;
		vector<bool> used(conditions.size(), false);
		for (idx_t stage = 0; stage < stages.size(); stage++) {
			const auto add = stages[stage];
			auto result = make_shared_ptr<GqlMatchStatement>(query.source);
			AddMatch(*result, done, add);
			done |= add;
			AddConditions(*result, Vertices(done), used);
			const auto total = weight.empty() ? Function("count", {}, true) : SumOf(weight);
			if (stage + 1 < stages.size()) {
				weight = "__gql_weight_" + to_string(stage);
				const auto live = Live(done);
				for (idx_t vertex = 0; vertex < vertices.size(); vertex++) {
					if (live & Bit(vertex)) {
						GqlProjection projection;
						projection.expression = Variable(vertices[vertex].name);
						projection.alias.value = vertices[vertex].name;
						projection.source = query.source;
						result->projections.push_back(std::move(projection));
					}
				}
				if (counts_rows) {
					GqlProjection projection;
					projection.expression = total;
					projection.alias.value = weight;
					projection.source = query.source;
					result->projections.push_back(std::move(projection));
				} else {
					weight.clear();
					result->distinct = true;
				}
			} else {
				result->projections = query.projections;
				result->order_by = query.order_by;
				for (auto &projection : result->projections) {
					projection.expression = Weighted(projection.expression, total);
				}
				for (auto &order : result->order_by) {
					order.expression = Weighted(order.expression, total);
				}
				result->group_by_variables = query.group_by_variables;
				result->distinct = query.distinct;
				result->has_offset = query.has_offset;
				result->has_limit = query.has_limit;
				result->offset = query.offset;
				result->limit = query.limit;
			}
			GqlQueryClause clause;
			clause.type = GqlQueryClauseType::RETURN;
			clause.source = query.source;
			result->clauses.push_back(std::move(clause));
			result->previous = previous;
			result->early_aggregated = true;
			auto split = GqlSplitInlineCalls(std::move(result));
			previous = shared_ptr_cast<GqlStatement, GqlMatchStatement>(std::move(split));
			for (auto part = previous.get(); part;) {
				part->early_aggregated = true;
				part = part->previous ? &part->previous->Cast<GqlMatchStatement>() : nullptr;
			}
		}
		D_ASSERT(std::all_of(used.begin(), used.end(), [](bool applied) { return applied; }));
		previous->parameter_names = query.parameter_names;
		return previous;
	}

private:
	static bool Plain(const GqlMatchStatement &part) {
		return part.let_bindings.empty() && part.for_items.empty() && part.procedure_calls.empty() &&
		       part.inline_calls.empty() && part.mutations.empty() && !part.insertion && !part.has_mutation &&
		       part.previous_yield.empty() && !part.has_at_schema && part.use_graph.IsEmpty() &&
		       !part.use_current_graph;
	}

	bool AddBody(const GqlInlineCall &call) {
		if (call.optional || call.has_scope || !call.body || call.body->type != GqlStatementType::MATCH) {
			return false;
		}
		const auto &body = call.body->Cast<GqlMatchStatement>();
		if (!Plain(body) || body.previous || body.input_call || body.return_all || body.projections.size() != 1 ||
		    !StringUtil::StartsWith(body.projections[0].alias.value, "__gql_exists_")) {
			return false;
		}
		ExistsBody result;
		result.name = body.projections[0].alias.value;
		result.call = make_shared_ptr<GqlInlineCall>(call);
		bodies.push_back(std::move(result));
		return true;
	}

	//! The vertices of the pattern that an EXISTS body reads.
	bool ReadBody(ExistsBody &result) {
		const auto &body = result.call->body->Cast<GqlMatchStatement>();
		auto read = [&](const string &name) {
			auto entry = vertex_names.find(name);
			if (entry != vertex_names.end()) {
				result.vertices |= Bit(entry->second);
			}
			return !edge_names.count(name);
		};
		bool known = true;
		for (const auto &path : body.patterns) {
			for (const auto &element : path.elements) {
				known &= read(element.variable.value);
			}
		}
		for (const auto &predicate : body.predicates) {
			ForEachExpression(predicate, [&](const GqlExpression &node) { known &= read(node.variable.value); });
		}
		return known;
	}

	idx_t AddVertex(const GqlPatternElement &element) {
		const auto &name = element.variable.value;
		auto entry = name.empty() ? vertex_names.end() : vertex_names.find(name);
		idx_t vertex;
		if (entry != vertex_names.end()) {
			vertex = entry->second;
		} else {
			vertex = vertices.size();
			vertices.emplace_back();
			vertices[vertex].name = name.empty() ? "__gql_vertex_" + to_string(vertex) : name;
			vertex_names[vertices[vertex].name] = vertex;
		}
		for (const auto &label : element.labels) {
			vertices[vertex].labels.push_back(label);
		}
		return vertex;
	}

	bool AddPath(const GqlPattern &path) {
		if (path.optional || !path.variable.IsEmpty() || path.elements.size() % 2 == 0) {
			return false;
		}
		const auto first = edges.size();
		idx_t left = 0;
		for (idx_t index = 0; index < path.elements.size(); index++) {
			const auto &element = path.elements[index];
			const bool is_vertex = index % 2 == 0;
			if (element.type != (is_vertex ? GqlPatternElementType::VERTEX : GqlPatternElementType::EDGE) ||
			    element.quantified || element.shortest != 0 || element.label_expression) {
				return false;
			}
			if (is_vertex) {
				const auto vertex = AddVertex(element);
				if (index > 0) {
					edges.back().left = left;
					edges.back().right = vertex;
				}
				left = vertex;
				continue;
			}
			if (element.labels.size() != 1) {
				return false;
			}
			// An edge that two patterns name is the same edge in both.
			if (!element.variable.IsEmpty() && !edge_names.insert(element.variable.value).second) {
				return false;
			}
			PatternEdge edge;
			edge.element = element;
			edges.push_back(std::move(edge));
		}
		if (vertices.size() > MAX_VERTICES) {
			return false;
		}
		for (auto edge = first; edge < edges.size();) {
			auto last = edge;
			for (auto at = edge; at <= last; at++) {
				for (auto other = at + 1; other < edges.size(); other++) {
					if (StringUtil::CIEquals(edges[at].element.labels[0].value, edges[other].element.labels[0].value)) {
						last = MaxValue(last, other);
					}
				}
			}
			PatternUnit unit;
			for (; edge <= last; edge++) {
				unit.edges.push_back(edge);
				unit.vertices |= Bit(edges[edge].left) | Bit(edges[edge].right);
			}
			units.push_back(std::move(unit));
		}
		return true;
	}

	//! The vertices an expression reads. False when it reads anything else, or differs each time it is evaluated.
	bool ReadVertices(const shared_ptr<GqlExpression> &expression, VertexSet &result, vector<idx_t> *counts = nullptr) {
		bool known = true;
		ForEachExpression(expression, [&](const GqlExpression &node) {
			if (node.function_name == "random" || node.function_name == "rand" || node.function_name == "uuid" ||
			    node.function_name == "gen_random_uuid") {
				known = false;
			}
			const auto &name = node.variable.value;
			if (name.empty()) {
				return;
			}
			auto vertex = vertex_names.find(name);
			if (vertex != vertex_names.end()) {
				result |= Bit(vertex->second);
				return;
			}
			for (idx_t body = 0; counts && body < bodies.size(); body++) {
				if (bodies[body].name == name) {
					// A second condition on the same count might belong to a later stage.
					known &= !bodies[body].read;
					bodies[body].read = true;
					result |= bodies[body].vertices;
					counts->push_back(body);
					return;
				}
			}
			known = false;
		});
		return known;
	}

	bool AddCondition(const shared_ptr<GqlExpression> &expression) {
		if (expression->type == GqlExpressionType::BINARY && expression->binary_operator == GqlBinaryOperator::AND) {
			return AddCondition(expression->left) && AddCondition(expression->right);
		}
		PatternCondition condition;
		condition.expression = expression;
		if (!ReadVertices(expression, condition.vertices, &condition.bodies)) {
			return false;
		}
		conditions.push_back(std::move(condition));
		return true;
	}

	bool ReadResult() {
		bool aggregates = false, supported = true;
		unordered_set<string> aliases;
		auto read = [&](const shared_ptr<GqlExpression> &expression) {
			ForEachExpression(expression, [&](const GqlExpression &node) {
				if (!node.aggregate) {
					return;
				}
				aggregates = true;
				const auto name = StringUtil::Lower(node.function_name);
				if (name == "min" || name == "max" || (name == "count" && node.distinct)) {
					return;
				}
				// A vertex of the pattern is never null.
				supported &= name == "count" && (node.arguments.empty() ||
				                                 (node.arguments.size() == 1 &&
				                                  node.arguments[0]->type == GqlExpressionType::VARIABLE_REFERENCE &&
				                                  vertex_names.count(node.arguments[0]->variable.value) > 0));
				counts_rows = true;
			});
		};
		for (const auto &projection : query.projections) {
			read(projection.expression);
			aliases.insert(projection.alias.value);
			// The argument of a count of rows needs no vertex.
			supported &= ReadVertices(Weighted(projection.expression, nullptr), result_vertices);
		}
		for (const auto &order : query.order_by) {
			read(order.expression);
			auto expression = Weighted(order.expression, nullptr);
			if (expression && expression->type == GqlExpressionType::VARIABLE_REFERENCE &&
			    aliases.count(expression->variable.value)) {
				continue;
			}
			supported &= ReadVertices(expression, result_vertices);
		}
		for (const auto &variable : query.group_by_variables) {
			auto vertex = vertex_names.find(variable.value);
			if (vertex != vertex_names.end()) {
				result_vertices |= Bit(vertex->second);
			} else if (!aliases.count(variable.value)) {
				return false;
			}
		}
		return supported && !query.projections.empty() && (aggregates || query.distinct);
	}

	void Estimate(const GraphCounts &counts) {
		for (auto &vertex : vertices) {
			vertex.count = MaxValue(1.0, counts.Vertices(vertex.labels));
		}
		for (auto &edge : edges) {
			const auto &type = edge.element.labels[0].value;
			const auto &left = vertices[edge.left].labels, &right = vertices[edge.right].labels;
			const auto direction = edge.element.edge_direction;
			edge.count = 0;
			if (direction != GqlEdgeDirection::LEFT) {
				edge.count += counts.Edges(type, left, right);
			}
			if (direction != GqlEdgeDirection::RIGHT) {
				edge.count += counts.Edges(type, right, left);
			}
		}
		for (auto &condition : conditions) {
			optional_idx only;
			idx_t read = 0;
			for (idx_t vertex = 0; vertex < vertices.size(); vertex++) {
				if (condition.vertices & Bit(vertex)) {
					only = vertex;
					read++;
				}
			}
			const auto &expression = *condition.expression;
			const bool equal =
			    expression.type == GqlExpressionType::BINARY && expression.binary_operator == GqlBinaryOperator::EQUAL;
			if (read == 1 && condition.bodies.empty()) {
				auto &vertex = vertices[only.GetIndex()];
				vertex.selectivity = equal ? 1 / vertex.count : MaxValue(1 / vertex.count, vertex.selectivity * 0.3);
			} else if (equal) {
				double largest = 1;
				for (idx_t vertex = 0; vertex < vertices.size(); vertex++) {
					if (condition.vertices & Bit(vertex)) {
						largest = MaxValue(largest, vertices[vertex].count);
					}
				}
				condition.selectivity = 1 / largest;
			}
		}
	}

	VertexSet Vertices(idx_t unit_set) const {
		VertexSet result = 0;
		for (idx_t unit = 0; unit < units.size(); unit++) {
			if (unit_set & (idx_t(1) << unit)) {
				result |= units[unit].vertices;
			}
		}
		return result;
	}

	//! The matched vertices that the rest of the query reads.
	VertexSet Live(idx_t done) const {
		const auto matched = Vertices(done);
		auto read = result_vertices | Vertices(((idx_t(1) << units.size()) - 1) & ~done);
		for (const auto &condition : conditions) {
			if (condition.vertices & ~matched) {
				read |= condition.vertices;
			}
		}
		return matched & read;
	}

	bool Connected(idx_t done, idx_t add) const {
		auto reached = Vertices(done);
		auto left = add;
		if (done == 0) {
			const auto first = add & ~(add - 1);
			reached = Vertices(first);
			left &= ~first;
		}
		for (bool progress = true; left && progress;) {
			progress = false;
			for (idx_t unit = 0; unit < units.size(); unit++) {
				const auto bit = idx_t(1) << unit;
				if ((left & bit) && (units[unit].vertices & reached)) {
					reached |= units[unit].vertices;
					left &= ~bit;
					progress = true;
				}
			}
		}
		return left == 0;
	}

	double Combinations(VertexSet set) const {
		double result = 1;
		for (idx_t vertex = 0; vertex < vertices.size(); vertex++) {
			if (set & Bit(vertex)) {
				result *= MaxValue(1.0, vertices[vertex].count * vertices[vertex].selectivity);
			}
		}
		return result;
	}

	double Rows(double input, idx_t done, idx_t add) const {
		const auto before = Vertices(done), after = Vertices(done | add);
		auto result = input;
		for (idx_t vertex = 0; vertex < vertices.size(); vertex++) {
			if (after & ~before & Bit(vertex)) {
				result *= vertices[vertex].count * vertices[vertex].selectivity;
			}
		}
		for (idx_t unit = 0; unit < units.size(); unit++) {
			if (add & (idx_t(1) << unit)) {
				for (const auto edge : units[unit].edges) {
					result *= edges[edge].count / vertices[edges[edge].left].count / vertices[edges[edge].right].count;
				}
			}
		}
		for (const auto &condition : conditions) {
			if (!(condition.vertices & ~after) && (condition.vertices & ~before)) {
				result *= condition.selectivity;
			}
		}
		return result;
	}

	void AddMatch(GqlMatchStatement &result, idx_t done, idx_t add) const {
		auto known = Vertices(done);
		GqlQueryClause clause;
		clause.type = GqlQueryClauseType::MATCH;
		clause.source = query.source;
		auto vertex_element = [&](idx_t vertex) {
			GqlPatternElement element;
			element.source = query.source;
			element.variable.value = vertices[vertex].name;
			if (!(known & Bit(vertex))) {
				element.labels = vertices[vertex].labels;
				known |= Bit(vertex);
			}
			return element;
		};
		for (idx_t unit = 0; unit < units.size(); unit++) {
			if (!(add & (idx_t(1) << unit))) {
				continue;
			}
			GqlPattern pattern;
			pattern.source = query.source;
			pattern.elements.push_back(vertex_element(edges[units[unit].edges[0]].left));
			for (const auto edge : units[unit].edges) {
				pattern.elements.push_back(edges[edge].element);
				pattern.elements.push_back(vertex_element(edges[edge].right));
			}
			result.patterns.push_back(std::move(pattern));
			clause.pattern_count++;
		}
		result.clauses.push_back(std::move(clause));
	}

	//! Adds the conditions that only read matched vertices and no earlier stage tested.
	void AddConditions(GqlMatchStatement &result, VertexSet matched, vector<bool> &used) const {
		vector<GqlQueryClause> calls, filters;
		for (idx_t index = 0; index < conditions.size(); index++) {
			const auto &condition = conditions[index];
			if (used[index] || (condition.vertices & ~matched)) {
				continue;
			}
			used[index] = true;
			result.predicates.push_back(condition.expression);
			if (condition.bodies.empty()) {
				result.clauses[0].predicate_indices.push_back(result.predicates.size() - 1);
				continue;
			}
			for (const auto body : condition.bodies) {
				GqlQueryClause call;
				call.type = GqlQueryClauseType::INLINE_CALL;
				call.source = query.source;
				call.inline_call_index = result.inline_calls.size();
				result.inline_calls.push_back(*bodies[body].call);
				calls.push_back(std::move(call));
			}
			GqlQueryClause filter;
			filter.type = GqlQueryClauseType::FILTER;
			filter.source = query.source;
			filter.predicate_index = result.predicates.size() - 1;
			filters.push_back(std::move(filter));
		}
		for (auto *clauses : {&calls, &filters}) {
			for (auto &clause : *clauses) {
				result.clauses.push_back(std::move(clause));
			}
		}
	}

	//! The matches that rows of an earlier stage stand for: zero over no rows, as COUNT gives.
	static shared_ptr<GqlExpression> SumOf(const string &weight) {
		auto zero = make_shared_ptr<GqlExpression>();
		zero->literal.type = GqlLiteralType::INTEGER;
		zero->literal.value = "0";
		auto sum = Function("sum", {Variable(weight)}, true);
		return Function("__gql_cast_integer", {Function("coalesce", {std::move(sum), std::move(zero)})});
	}

	//! The expression with each count of rows replaced by `total`, or by nothing.
	static shared_ptr<GqlExpression> Weighted(const shared_ptr<GqlExpression> &expression,
	                                          const shared_ptr<GqlExpression> &total) {
		if (!expression) {
			return nullptr;
		}
		if (expression->aggregate) {
			return StringUtil::CIEquals(expression->function_name, "count") && !expression->distinct ? total
			                                                                                         : expression;
		}
		auto result = make_shared_ptr<GqlExpression>(*expression);
		result->left = Weighted(expression->left, total);
		result->right = Weighted(expression->right, total);
		for (auto &argument : result->arguments) {
			argument = Weighted(argument, total);
		}
		return result;
	}

	const GqlMatchStatement &query;
	vector<PatternVertex> vertices;
	unordered_map<string, idx_t> vertex_names;
	unordered_set<string> edge_names;
	vector<PatternEdge> edges;
	vector<PatternUnit> units;
	vector<PatternCondition> conditions;
	vector<ExistsBody> bodies;
	VertexSet result_vertices = 0;
	//! Whether the result depends on how often each row matches.
	bool counts_rows = false;
	//! Sets of units, in the order they are matched.
	vector<idx_t> stages;
};

} // namespace

shared_ptr<GqlMatchStatement> GqlAggregateEarly(ClientContext &context, const GqlMatchStatement &query) {
	if (query.early_aggregated) {
		return nullptr;
	}
	Value setting;
	string mode = "auto";
	if (context.TryGetCurrentSetting(Identifier("gql_early_aggregation"), setting) && !setting.IsNull()) {
		mode = StringUtil::Lower(setting.ToString());
	}
	if (mode == "never") {
		return nullptr;
	}
	EarlyAggregation rewrite(query);
	if (!rewrite.Read()) {
		return nullptr;
	}
	GraphCounts counts;
	const bool always = mode == "always";
	try {
		if (!counts.Load(context) || !rewrite.Plan(counts, always)) {
			return nullptr;
		}
	} catch (const std::exception &) {
		// Without statistics the query runs as written.
		return nullptr;
	}
	return rewrite.Build();
}

} // namespace duckdb
