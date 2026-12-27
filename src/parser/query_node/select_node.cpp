#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/quantified_list_json.hpp"
#include "duckdb/parser/parsed_data/quantified_catalog.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "re2/re2.h"
#include "duckdb/parser/expression_util.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"

namespace duckdb {

SelectNode::SelectNode()
    : QueryNode(QueryNodeType::SELECT_NODE), aggregate_handling(AggregateHandling::STANDARD_HANDLING) {
}

template <class MATCH>
static bool ContainsInQueryExpression(const ParsedExpression &expr, const MATCH &matches) {
	if (matches(expr)) {
		return true;
	}
	for (auto &child : expr.Children()) {
		if (ContainsInQueryExpression(child, matches)) {
			return true;
		}
	}
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		bool found = false;
		auto &subquery = expr.Cast<SubqueryExpression>();
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    *subquery.Subquery()->node,
		    [&](unique_ptr<ParsedExpression> &child) { found = found || ContainsInQueryExpression(*child, matches); });
		return found;
	}
	return false;
}

static bool ContainsListQuantifier(const ParsedExpression &expr) {
	return ContainsInQueryExpression(expr, [](const ParsedExpression &child) {
		return child.GetExpressionType() == ExpressionType::LIST_QUANTIFIER;
	});
}

static void LowerQuantifiersForName(unique_ptr<ParsedExpression> &expr, bool mark_list_syntax = false) {
	for (auto &child : expr->ChildrenMutable()) {
		LowerQuantifiersForName(child, mark_list_syntax);
	}
	if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
		auto &subquery = expr->Cast<SubqueryExpression>();
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    *subquery.Subquery()->node,
		    [&](unique_ptr<ParsedExpression> &child) { LowerQuantifiersForName(child, mark_list_syntax); });
	} else if (expr->GetExpressionType() == ExpressionType::LIST_QUANTIFIER) {
		auto &cmp = expr->Cast<OperatorExpression>().GetQuantifiedComparisonMutable();
		auto lowered = SubqueryExpression::FromQuantifiedList(cmp, false);
		lowered->serialize_list_syntax = mark_list_syntax;
		lowered->SetAlias(expr->GetAlias());
		lowered->SetQueryLocation(expr->GetQueryLocation());
		expr = std::move(lowered);
	}
}

void SelectNode::LowerListQuantifiersForLegacyNames(unique_ptr<ParsedExpression> &expr) {
	LowerQuantifiersForName(expr);
}

void SelectNode::LowerListQuantifiersForLegacyNames(QueryNode &query) {
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    query, [](unique_ptr<ParsedExpression> &expr) { LowerQuantifiersForName(expr); });
}

template <class MATCH>
static bool ContainsInScope(const ParsedExpression &expr, const MATCH &matches) {
	if (matches(expr)) {
		return true;
	}
	for (auto &child : ParsedExpressionIterator::ChildrenInScope(expr)) {
		if (ContainsInScope(child, matches)) {
			return true;
		}
	}
	return false;
}

static bool ContainsInScope(const ParsedExpression &expr, bool (*matches)(const ParsedExpression &)) {
	return ContainsInScope<decltype(matches)>(expr, matches);
}

bool SelectNode::HasListQuantifier(QueryNode &query, bool require_column_expansion) {
	bool found = false;
	ParsedExpressionIterator::EnumerateQueryNodeChildren(query, [&](unique_ptr<ParsedExpression> &expr) {
		found = found || (ContainsListQuantifier(*expr) &&
		                  (!require_column_expansion || ContainsInScope(*expr, StarExpression::IsColumns)));
	});
	return found;
}

static bool SubqueryNeedsQuantifiedListDefinition(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY &&
	    SelectNode::NeedsQuantifiedListDefinition(*expr.Cast<SubqueryExpression>().Subquery()->node)) {
		return true;
	}
	for (auto &child : expr.Children()) {
		if (SubqueryNeedsQuantifiedListDefinition(child)) {
			return true;
		}
	}
	return false;
}

bool SelectNode::NeedsQuantifiedListDefinition(QueryNode &query) {
	if (HasListQuantifier(query, true)) {
		return true;
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateQueryNodeChildren(query, [&](unique_ptr<ParsedExpression> &expr) {
		found = found || SubqueryNeedsQuantifiedListDefinition(*expr);
	});
	return found;
}

static bool ContainsColumnReference(const ParsedExpression &expr) {
	return ContainsInQueryExpression(
	    expr, [](const ParsedExpression &child) { return child.GetExpressionClass() == ExpressionClass::COLUMN_REF; });
}

Identifier SelectNode::ProjectionAlias(const ParsedExpression &expr) {
	// The binder names each expanded column separately.
	if (expr.HasAlias() || StarExpression::IsStar(expr) || !ContainsListQuantifier(expr) ||
	    ContainsInScope(expr, StarExpression::IsColumns)) {
		return expr.GetAlias();
	}
	// Older versions derived the column name from the complete expression containing SELECT unnest(...).
	auto naming_expression = expr.Copy();
	LowerQuantifiersForName(naming_expression);
	return naming_expression->GetName();
}

// These expansions can derive their output name from the whole expression after binding.
static bool UsesExpandedExpressionName(const ParsedExpression &expr) {
	if (StarExpression::IsColumnsUnpacked(expr)) {
		return true;
	}
	if (StarExpression::IsColumns(expr)) {
		for (auto &replacement : expr.Cast<StarExpression>().ReplaceList()) {
			if (!StarExpression::GetResolvedColumnExpression(*replacement.second)) {
				return true;
			}
		}
	}
	return false;
}

static bool NeedsExpandedName(const ParsedExpression &expr) {
	return !expr.HasAlias() && ContainsInScope(expr, UsesExpandedExpressionName) && ContainsListQuantifier(expr);
}

static bool NeedsExpandedNames(const SelectNode &select) {
	for (auto &expr : select.select_list) {
		if (NeedsExpandedName(*expr)) {
			return true;
		}
	}
	return false;
}

// A set operation can bind ORDER BY against any leaf. Collect each affected tree once, bottom up.
static void CollectSetOperation(QueryNode &node, reference_set_t<QueryNode> &roots) {
	if (node.type != QueryNodeType::SET_OPERATION_NODE) {
		return;
	}
	for (auto &child : node.Cast<SetOperationNode>().children) {
		if (roots.erase(*child)) {
			roots.insert(node);
		}
	}
}

namespace {

enum class ExpandedNameEncoding : uint8_t { JSON, VIEW, SHARED_VIEW, VIEW_WITHOUT_SUBQUERY_KEYS };

struct ExpansionScope {
	optional_ptr<const QuantifiedListJson::Resolver> resolve;
	optional_ptr<const reference_set_t<const SelectNode>> shadowed;
};

struct ExpandedComparison {
	const_reference<SubqueryExpression> comparison;
	optional_ptr<const SelectNode> owner;
	optional<vector<Identifier>> selected;

	// The binder requires identical unpacked stars in one expression.
	const vector<Identifier> &Resolve(const ParsedExpression &unpack, const ExpansionScope &scope) {
		if (!selected) {
			selected.emplace();
			auto &children = unpack.Cast<OperatorExpression>().GetChildren();
			if (scope.resolve && owner && children.size() == 1 && StarExpression::IsColumns(*children[0])) {
				auto &star = children[0]->Cast<StarExpression>();
				*selected = (*scope.resolve)(*owner, star, !scope.shadowed->count(*owner));
			}
		}
		return *selected;
	}
};

// A concrete key supplies the candidate expansion. Compare the rest of the input with normal AST equality.
static bool GetColumnPattern(const ParsedExpression &unpack, unique_ptr<duckdb_re2::RE2> &pattern) {
	auto &children = unpack.Cast<OperatorExpression>().GetChildren();
	if (children.size() != 1 || !StarExpression::IsColumns(*children[0])) {
		return false;
	}
	auto &selector = children[0]->Cast<StarExpression>().Expression();
	if (!selector) {
		return true;
	}
	if (selector->GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto &literal = selector->Cast<ConstantExpression>().GetLiteral();
	if (literal.kind != LiteralKind::STRING) {
		return false;
	}
	pattern = make_uniq<duckdb_re2::RE2>(literal.text);
	return pattern->ok();
}

static const ParsedExpression &ArgumentExpression(const FunctionArgument &arg) {
	return arg.GetExpression();
}

static const ParsedExpression &ArgumentExpression(const unique_ptr<ParsedExpression> &arg) {
	return *arg;
}

template <class ARG>
static bool ExpandKeyArguments(vector<ARG> &args, const vector<ARG> &key, const ExpansionScope &scope,
                               ExpandedComparison &entry) {
	idx_t unpacks = 0;
	for (auto &arg : args) {
		if (StarExpression::IsColumnsUnpacked(ArgumentExpression(arg))) {
			unpacks++;
		}
	}
	if (!unpacks) {
		return true;
	}
	// Each occurrence of the same star expands to the same sequence of columns.
	if (key.size() < args.size() || (key.size() - args.size()) % unpacks != 0) {
		return false;
	}
	const auto width = 1 + (key.size() - args.size()) / unpacks;
	vector<ARG> expanded;
	expanded.reserve(key.size());
	optional_idx first;
	for (auto &arg : args) {
		auto &expr = ArgumentExpression(arg);
		if (!StarExpression::IsColumnsUnpacked(expr)) {
			expanded.push_back(std::move(arg));
			continue;
		}
		unique_ptr<duckdb_re2::RE2> pattern;
		const auto &selected = entry.Resolve(expr, scope);
		if (selected.empty() ? !GetColumnPattern(expr, pattern) : selected.size() != width) {
			return false;
		}
		if (!first.IsValid()) {
			first = expanded.size();
		}
		for (idx_t i = 0; i < width; i++) {
			const ParsedExpression &column = ArgumentExpression(key[expanded.size()]);
			if (column.GetExpressionClass() != ExpressionClass::COLUMN_REF ||
			    (!selected.empty() && column.Cast<ColumnRefExpression>().GetColumnName() != selected[i]) ||
			    (pattern && !duckdb_re2::RE2::PartialMatch(
			                    column.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName(), *pattern)) ||
			    !column.Equals(ArgumentExpression(key[first.GetIndex() + i]))) {
				return false;
			}
			expanded.emplace_back(column.Copy());
		}
	}
	args = std::move(expanded);
	return true;
}

static bool ExpandComparisonInput(ParsedExpression &input, const ParsedExpression &key, const ExpansionScope &scope,
                                  ExpandedComparison &entry) {
	if (input.GetExpressionClass() != key.GetExpressionClass() ||
	    input.GetExpressionType() != key.GetExpressionType()) {
		return false;
	}
	if (input.GetExpressionClass() == ExpressionClass::FUNCTION) {
		if (!ExpandKeyArguments(input.Cast<FunctionExpression>().GetArgumentsMutable(),
		                        key.Cast<FunctionExpression>().GetArguments(), scope, entry)) {
			return false;
		}
	} else if (input.GetExpressionClass() == ExpressionClass::OPERATOR &&
	           input.GetExpressionType() != ExpressionType::LIST_QUANTIFIER) {
		if (!ExpandKeyArguments(input.Cast<OperatorExpression>().GetChildrenMutable(),
		                        key.Cast<OperatorExpression>().GetChildren(), scope, entry)) {
			return false;
		}
	}
	auto children = ParsedExpressionIterator::ChildrenInScopeMutable(input);
	auto keys = ParsedExpressionIterator::ChildrenInScope(key);
	if (children.size() != keys.size()) {
		return false;
	}
	auto it = keys.begin();
	for (auto &child : children) {
		if (!ExpandComparisonInput(*child, *it, scope, entry)) {
			return false;
		}
		++it;
	}
	return true;
}

static bool MatchesExpandedInput(const ParsedExpression &input, const ParsedExpression &key,
                                 const ExpansionScope &scope, ExpandedComparison &entry) {
	auto expanded = input.Copy();
	return ExpandComparisonInput(*expanded, key, scope, entry) && expanded->Equals(key);
}

// COLUMNS expands the comparison's left side. The list belongs to a separate UNNEST scope.
struct ExpandedListNames {
	explicit ExpandedListNames(bool match_subqueries_p) : match_subqueries(match_subqueries_p) {
	}

	bool match_subqueries;
	identifier_set_t unqualified;
	vector<unique_ptr<ParsedExpression>> operands;
	parsed_expression_set_t lists;
	parsed_expression_set_t subqueries;
	vector<ExpandedComparison> expanded_comparisons;
	ExpansionScope scope;
	optional_ptr<const SelectNode> owner;
	reference_set_t<unique_ptr<ParsedExpression>> to_lower;

	void Collect(const ParsedExpression &expr, bool needs_name) {
		if (match_subqueries && needs_name && expr.GetExpressionClass() == ExpressionClass::SUBQUERY &&
		    ContainsListQuantifier(expr)) {
			subqueries.insert(expr);
			auto &subquery = expr.Cast<SubqueryExpression>();
			if (subquery.GetSubqueryType() == SubqueryType::ANY && subquery.GetChild() &&
			    ContainsInScope(*subquery.GetChild(), StarExpression::IsColumnsUnpacked)) {
				expanded_comparisons.push_back({subquery, owner, nullopt});
			}
		}
		if (expr.GetExpressionType() == ExpressionType::LIST_QUANTIFIER) {
			auto &list = expr.Cast<OperatorExpression>().GetQuantifiedComparison().Right();
			if (needs_name) {
				operands.push_back(list.Copy());
			}
			ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(
			    list, [&](const ColumnRefExpression &column) {
				    if (!column.IsQualified()) {
					    unqualified.insert(column.GetColumnName());
				    }
			    });
		}
		for (auto &child : ParsedExpressionIterator::ChildrenInScope(expr)) {
			Collect(child, needs_name);
		}
	}

	// A row-form ANY owns a SELECT body, but its comparison input expands in the enclosing SELECT.
	void CollectKey(const ParsedExpression &expr) {
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			auto &key = expr.Cast<SubqueryExpression>();
			for (auto &entry : expanded_comparisons) {
				auto &cmp = entry.comparison.get();
				if (key.GetSubqueryType() == SubqueryType::ANY && key.GetChild() &&
				    cmp.GetComparisonType() == key.GetComparisonType() && cmp.Subquery()->Equals(*key.Subquery()) &&
				    MatchesExpandedInput(*cmp.GetChild(), *key.GetChild(), scope, entry)) {
					subqueries.insert(expr);
					break;
				}
			}
		}
		for (auto &child : ParsedExpressionIterator::ChildrenInScope(expr)) {
			CollectKey(child);
		}
	}

	void Normalize(ParsedExpression &list) const {
		// A filter can qualify an otherwise unqualified list. Keep distinct explicit bindings separate.
		ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(list, [&](ColumnRefExpression &column) {
			if (column.IsQualified() && unqualified.count(column.GetColumnName())) {
				column.ColumnNamesMutable() = vector<Identifier> {column.GetColumnName()};
			}
		});
	}

	bool Matches(const ParsedExpression &expr) const {
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			return subqueries.count(expr) != 0;
		}
		if (expr.GetExpressionType() != ExpressionType::LIST_QUANTIFIER) {
			return false;
		}
		auto &list = expr.Cast<OperatorExpression>().GetQuantifiedComparison().Right();
		if (unqualified.empty()) {
			return lists.count(list);
		}
		auto key = list.Copy();
		Normalize(*key);
		return lists.count(*key);
	}

	void FindMatches(unique_ptr<ParsedExpression> &expr) {
		if (to_lower.count(expr)) {
			return;
		}
		if (Matches(*expr)) {
			to_lower.insert(expr);
			return;
		}
		for (auto &child : ParsedExpressionIterator::ChildrenInScopeMutable(*expr)) {
			FindMatches(child);
		}
	}
};

} // namespace

static void LowerNameScope(QueryNode &root, ExpandedNameEncoding encoding, bool shared, ExpansionScope scope) {
	ExpandedListNames names(encoding != ExpandedNameEncoding::VIEW_WITHOUT_SUBQUERY_KEYS);
	names.scope = scope;
	vector<reference<QueryNode>> nodes {root};
	for (idx_t i = 0; i < nodes.size(); i++) {
		auto &node = nodes[i].get();
		names.owner = nullptr;
		if (node.type == QueryNodeType::SET_OPERATION_NODE) {
			for (auto &child : node.Cast<SetOperationNode>().children) {
				nodes.emplace_back(*child);
			}
		} else if (node.type == QueryNodeType::SELECT_NODE) {
			names.owner = node.Cast<SelectNode>();
			for (auto &expr : node.Cast<SelectNode>().select_list) {
				if (NeedsExpandedName(*expr)) {
					if (!shared && i != 0) {
						// A set modifier can see descendant projections, never their local filters or names.
						names.Collect(*expr, true);
					} else {
						names.to_lower.insert(expr);
					}
				}
			}
		}
		if (shared || i == 0) {
			ParsedExpressionIterator::EnumerateExpressionsInScope(node, [&](unique_ptr<ParsedExpression> &expr) {
				names.Collect(*expr, names.to_lower.count(expr) != 0);
			});
		}
	}
	for (auto &list : names.operands) {
		names.Normalize(*list);
		names.lists.insert(*list);
	}
	if (!shared && !names.expanded_comparisons.empty()) {
		if (root.type == QueryNodeType::SELECT_NODE) {
			for (auto &key : root.Cast<SelectNode>().groups.group_expressions) {
				names.CollectKey(*key);
			}
		}
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(
		    root, [&](unique_ptr<ParsedExpression> &key) { names.CollectKey(*key); });
	}
	// Finish all structural lookups before mutating the borrowed expressions.
	for (auto &node : nodes) {
		ParsedExpressionIterator::EnumerateExpressionsInScope(
		    node, [&](unique_ptr<ParsedExpression> &expr) { names.FindMatches(expr); });
		if (!shared) {
			break;
		}
	}
	names.subqueries.clear();
	for (auto &expr : names.to_lower) {
		LowerQuantifiersForName(expr.get(), encoding == ExpandedNameEncoding::JSON);
	}
}

static void LowerExpandedNames(const reference_set_t<QueryNode> &roots, ExpandedNameEncoding encoding,
                               ExpansionScope scope = {}) {
	for (auto &root : roots) {
		if (encoding == ExpandedNameEncoding::SHARED_VIEW ||
		    encoding == ExpandedNameEncoding::VIEW_WITHOUT_SUBQUERY_KEYS) {
			LowerNameScope(root, encoding, true, scope);
			continue;
		}
		// Resolve parent modifiers before lowering each leaf in its own namespace.
		vector<reference<QueryNode>> work {root};
		while (!work.empty()) {
			auto &node = work.back().get();
			work.pop_back();
			if (node.type == QueryNodeType::SET_OPERATION_NODE) {
				for (auto &child : node.Cast<SetOperationNode>().children) {
					work.emplace_back(*child);
				}
				if (node.modifiers.empty()) {
					continue;
				}
			}
			LowerNameScope(node, encoding, false, scope);
		}
	}
}

static void LowerViewNameExpressions(QueryNode &query, bool output_names_used, ExpandedNameEncoding encoding) {
	reference_set_t<QueryNode> roots;
	ParsedExpressionIterator::EnumerateNamedSelects(
	    query,
	    [&](SelectNode &select, idx_t) {
		    if (NeedsExpandedNames(select)) {
			    roots.insert(select);
		    }
	    },
	    output_names_used);
	if (!roots.empty()) {
		ParsedExpressionIterator::EnumerateQueryNodes(query,
		                                              [&](QueryNode &node) { CollectSetOperation(node, roots); });
		LowerExpandedNames(roots, encoding);
	}
}

void SelectNode::LowerViewNames(QueryNode &query, bool output_names_used) {
	LowerViewNameExpressions(query, output_names_used, ExpandedNameEncoding::VIEW);
}

void LowerSharedViewNames(QueryNode &query, bool output_names_used) {
	LowerViewNameExpressions(query, output_names_used, ExpandedNameEncoding::SHARED_VIEW);
}

void LowerViewNamesWithoutSubqueryKeys(QueryNode &query, bool output_names_used) {
	LowerViewNameExpressions(query, output_names_used, ExpandedNameEncoding::VIEW_WITHOUT_SUBQUERY_KEYS);
}

void QuantifiedListJson::Prepare(QueryNode &query, const Resolver &resolve) {
	reference_set_t<const SelectNode> shadowed;
	vector<reference<QueryNode>> with_clauses;
	reference_set_t<QueryNode> roots;
	ParsedExpressionIterator::EnumerateQueryNodes(query, [&](QueryNode &node) {
		if (!node.cte_map.map.empty()) {
			with_clauses.emplace_back(node);
		}
		if (node.type == QueryNodeType::SELECT_NODE && NeedsExpandedNames(node.Cast<SelectNode>())) {
			roots.insert(node);
		}
		CollectSetOperation(node, roots);
	});
	if (roots.empty()) {
		return;
	}
	// A visible CTE can shadow a catalog relation only inside its own subtree.
	for (auto &ancestor : with_clauses) {
		auto &ctes = ancestor.get().cte_map.map;
		ParsedExpressionIterator::EnumerateQueryNodes(ancestor.get(), [&](QueryNode &node) {
			if (node.type != QueryNodeType::SELECT_NODE) {
				return;
			}
			auto &select = node.Cast<SelectNode>();
			auto &source = select.from_table;
			if (source && source->type == TableReferenceType::BASE_TABLE &&
			    ctes.find(source->Cast<BaseTableRef>().Table()) != ctes.end()) {
				shadowed.insert(select);
			}
		});
	}
	LowerExpandedNames(roots, ExpandedNameEncoding::JSON, {&resolve, &shadowed});
}

static bool ReferencesMacroParameter(const ParsedExpression &expr, const identifier_set_t &parameters,
                                     vector<identifier_set_t> &lambda_parameters) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &column = expr.Cast<ColumnRefExpression>();
		return !column.IsQualified() && parameters.count(column.GetColumnName()) &&
		       !LambdaExpression::IsLambdaParameter(lambda_parameters, column.GetColumnName());
	}
	if (expr.GetExpressionClass() == ExpressionClass::LAMBDA) {
		auto &lambda = expr.Cast<LambdaExpression>();
		identifier_set_t names;
		// An arrow can also be a JSON operator, so only the keyword syntax establishes a scope here.
		if (lambda.GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD && lambda.TryGetParameterNames(names)) {
			lambda_parameters.push_back(std::move(names));
			const bool found = ReferencesMacroParameter(lambda.Right(), parameters, lambda_parameters);
			lambda_parameters.pop_back();
			return found;
		}
	}
	for (auto &child : expr.Children()) {
		if (ReferencesMacroParameter(child, parameters, lambda_parameters)) {
			return true;
		}
	}
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		bool found = false;
		auto &subquery = expr.Cast<SubqueryExpression>();
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    *subquery.Subquery()->node, [&](unique_ptr<ParsedExpression> &child) {
			    found = found || ReferencesMacroParameter(*child, parameters, lambda_parameters);
		    });
		return found;
	}
	return false;
}

static bool MayExpandProjection(const ParsedExpression &expr, const identifier_set_t &parameters) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		// A root macro argument can expand into several columns after substitution.
		auto &column = expr.Cast<ColumnRefExpression>();
		return !column.IsQualified() && parameters.count(column.GetColumnName());
	}
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		const auto &name = expr.Cast<FunctionExpression>().FunctionName();
		if (name == "unnest" || name == "unlist") {
			return true;
		}
	}
	return ContainsInScope(
	    expr, [](const ParsedExpression &child) { return child.GetExpressionClass() == ExpressionClass::STAR; });
}

bool SelectNode::NeedsQuantifiedMacroNames(idx_t aliased_columns, const identifier_set_t &parameters) const {
	vector<identifier_set_t> lambda_parameters;
	const auto needs_expanded_name = [&](const ParsedExpression &expr) {
		if (UsesExpandedExpressionName(expr)) {
			return true;
		}
		if (StarExpression::IsColumns(expr)) {
			for (auto &replacement : expr.Cast<StarExpression>().ReplaceList()) {
				if (ReferencesMacroParameter(*replacement.second, parameters, lambda_parameters)) {
					return true;
				}
			}
		}
		return false;
	};
	for (idx_t i = 0; i < select_list.size(); i++) {
		auto &expr = *select_list[i];
		// Expansion can shift the positions covered by the enclosing alias list.
		if (i < aliased_columns && MayExpandProjection(expr, parameters)) {
			aliased_columns = 0;
		}
		if (i < aliased_columns || expr.HasAlias() || !ContainsListQuantifier(expr)) {
			continue;
		}
		if (ContainsInScope(expr, StarExpression::IsColumns)
		        ? ContainsInScope(expr, needs_expanded_name)
		        : ReferencesMacroParameter(expr, parameters, lambda_parameters)) {
			return true;
		}
	}
	return false;
}

optionally_owned_ptr<const vector<unique_ptr<ParsedExpression>>>
SelectNode::SelectListForSerialization(Serializer &serializer) const {
	if (serializer.GetOptions().storage_compatibility.CanPersistListQuantifier()) {
		return select_list;
	}
	unique_ptr<vector<unique_ptr<ParsedExpression>>> copy;
	for (idx_t i = 0; i < select_list.size(); i++) {
		auto &expr = *select_list[i];
		if (expr.HasAlias()) {
			continue;
		}
		auto alias = ProjectionAlias(expr);
		if (!alias.IsSet()) {
			continue;
		}
		if (!copy) {
			copy = make_uniq<vector<unique_ptr<ParsedExpression>>>();
			for (auto &item : select_list) {
				copy->push_back(item->Copy());
			}
		}
		(*copy)[i]->SetAlias(std::move(alias));
	}
	if (!copy) {
		return select_list;
	}
	unique_ptr<const vector<unique_ptr<ParsedExpression>>> result(std::move(copy));
	return result;
}

string SelectNode::ToString() const {
	if (from_table && from_table->type == TableReferenceType::SHOW_REF) {
		D_ASSERT(select_list.size() == 1);
		return from_table->ToString();
	}
	string result;
	result = cte_map.ToString();
	result += "SELECT ";

	// search for a distinct modifier
	for (idx_t modifier_idx = 0; modifier_idx < modifiers.size(); modifier_idx++) {
		if (modifiers[modifier_idx]->type == ResultModifierType::DISTINCT_MODIFIER) {
			auto &distinct_modifier = modifiers[modifier_idx]->Cast<DistinctModifier>();
			result += "DISTINCT ";
			if (!distinct_modifier.distinct_on_targets.empty()) {
				result += "ON (";
				for (idx_t k = 0; k < distinct_modifier.distinct_on_targets.size(); k++) {
					if (k > 0) {
						result += ", ";
					}
					result += distinct_modifier.distinct_on_targets[k]->ToString();
				}
				result += ") ";
			}
		}
	}
	for (idx_t i = 0; i < select_list.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		const auto &expression = *select_list[i];
		result += expression.ToString();
		// Leave names that depend on column binding or macro arguments for the receiving binder.
		auto alias = ProjectionAlias(expression);
		if (alias.IsSet() && (expression.HasAlias() || !ContainsColumnReference(expression))) {
			result += StringUtil::Format(" AS %s", SQLIdentifier(alias));
		}
	}
	if (from_table && from_table->type != TableReferenceType::EMPTY_FROM) {
		if (from_table->type == TableReferenceType::SUBQUERY) {
			result += " FROM " + from_table->Cast<SubqueryRef>().ToString(true);
		} else {
			result += " FROM " + from_table->ToString();
		}
	}
	if (where_clause) {
		result += " WHERE " + where_clause->ToString();
	}
	if (!groups.grouping_sets.empty()) {
		result += " GROUP BY ";
		// if we are dealing with multiple grouping sets, we have to add a few additional brackets
		bool grouping_sets = groups.grouping_sets.size() > 1;
		if (grouping_sets) {
			result += "GROUPING SETS (";
		}
		for (idx_t i = 0; i < groups.grouping_sets.size(); i++) {
			auto &grouping_set = groups.grouping_sets[i];
			if (i > 0) {
				result += ",";
			}
			if (grouping_set.empty()) {
				result += "()";
				continue;
			}
			if (grouping_sets) {
				result += "(";
			}
			bool first = true;
			for (auto &grp : grouping_set) {
				if (!first) {
					result += ", ";
				}
				result += groups.group_expressions[grp]->ToString();
				first = false;
			}
			if (grouping_sets) {
				result += ")";
			}
		}
		if (grouping_sets) {
			result += ")";
		}
	} else if (aggregate_handling == AggregateHandling::FORCE_AGGREGATES) {
		result += " GROUP BY ALL";
	}
	if (having) {
		result += " HAVING " + having->ToString();
	}
	if (qualify) {
		result += " QUALIFY " + qualify->ToString();
	}
	if (sample) {
		result += " USING SAMPLE ";
		result += sample->sample_size.ToString();
		if (sample->is_percentage) {
			result += "%";
		}
		result += " (" + EnumUtil::ToString(sample->method);
		if (sample->seed.IsValid()) {
			result += ", " + std::to_string(sample->seed.GetIndex());
		}
		result += ")";
	}

	return ResultModifiersToString(result);
}

bool SelectNode::Equals(const QueryNode *other_p) const {
	if (!QueryNode::Equals(other_p)) {
		return false;
	}
	if (this == other_p) {
		return true;
	}
	auto &other = other_p->Cast<SelectNode>();

	// SELECT
	if (!ExpressionUtil::ListEquals(select_list, other.select_list)) {
		return false;
	}
	// FROM
	if (!TableRef::Equals(from_table, other.from_table)) {
		return false;
	}
	// WHERE
	if (!ParsedExpression::Equals(where_clause, other.where_clause)) {
		return false;
	}
	// GROUP BY
	if (!ParsedExpression::ListEquals(groups.group_expressions, other.groups.group_expressions)) {
		return false;
	}
	if (groups.grouping_sets != other.groups.grouping_sets) {
		return false;
	}
	if (!SampleOptions::Equals(sample.get(), other.sample.get())) {
		return false;
	}
	// HAVING
	if (!ParsedExpression::Equals(having, other.having)) {
		return false;
	}
	// QUALIFY
	if (!ParsedExpression::Equals(qualify, other.qualify)) {
		return false;
	}
	return true;
}

unique_ptr<QueryNode> SelectNode::Copy() const {
	auto result = make_uniq<SelectNode>();
	for (auto &child : select_list) {
		result->select_list.push_back(child->Copy());
	}
	result->from_table = from_table ? from_table->Copy() : nullptr;
	result->where_clause = where_clause ? where_clause->Copy() : nullptr;
	// groups
	for (auto &group : groups.group_expressions) {
		result->groups.group_expressions.push_back(group->Copy());
	}
	result->groups.grouping_sets = groups.grouping_sets;
	result->aggregate_handling = aggregate_handling;
	result->having = having ? having->Copy() : nullptr;
	result->qualify = qualify ? qualify->Copy() : nullptr;
	result->sample = sample ? sample->Copy() : nullptr;
	this->CopyProperties(*result);
	return std::move(result);
}

} // namespace duckdb
