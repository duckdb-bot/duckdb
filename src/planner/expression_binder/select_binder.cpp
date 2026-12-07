#include "duckdb/planner/expression_binder/select_binder.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/planner/query_node/bound_select_node.hpp"

namespace duckdb {

namespace {

//! Sets a value of the binder for the duration of the scope
template <class T>
struct BinderValueScope {
	BinderValueScope(T &value_p, T scoped_value) : value(value_p), previous(value_p) {
		value = scoped_value;
	}
	~BinderValueScope() {
		value = previous;
	}
	T &value;
	const T previous;
};

} // namespace

SelectBinder::SelectBinder(Binder &binder, ClientContext &context, BoundSelectNode &node)
    : BaseSelectBinder(binder, context, node) {
}

bool SelectBinder::TryResolveAliasReference(ColumnRefExpression &colref, idx_t depth, bool root_expression,
                                            BindResult &result, unique_ptr<ParsedExpression> &expr_ptr) {
	// must be a qualified alias.<name>
	if (!ExpressionBinder::IsPotentialAlias(colref)) {
		return false;
	}

	const auto &alias_name = colref.ColumnNames().back();
	auto entry = node.bind_state.alias_map.find(alias_name);
	if (entry == node.bind_state.alias_map.end()) {
		return false;
	}

	auto alias_index = entry->second;
	if (ReadsValueFunctionOfOwnAlias(colref)) {
		// a select item cannot read its own alias, so the name is the SQL value function
		return false;
	}
	// Simple way to prevent circular aliasing (`SELECT alias.y as x, alias.x as y;`)
	if (alias_index >= node.bound_column_count) {
		throw BinderException("Column %s referenced that exists in the SELECT clause - but this column "
		                      "cannot be referenced before it is defined",
		                      colref.ColumnNames().back());
	}

	if (node.bind_state.AliasHasSubquery(alias_index)) {
		throw BinderException(colref,
		                      "Alias %s referenced in a SELECT clause - but the expression has a subquery. This is "
		                      "not yet supported.",
		                      alias_name);
	}
	BinderValueScope<optional_idx> item_scope(bound_again_item, alias_index);
	auto copied_unbound = node.bind_state.BindAlias(alias_index);
	result = BindExpression(copied_unbound, depth, false);
	return true;
}

unique_ptr<Expression> SelectBinder::BindSelectItem(idx_t item_index, unique_ptr<ParsedExpression> &expr) {
	BinderValueScope<optional_idx> item_scope(bound_again_item, item_index);
	return Bind(expr);
}

BindResult SelectBinder::BindExpression(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth, bool root_expression) {
	// what a subquery sends here stays an expression of the subquery where it is bound at depth 0
	BinderValueScope<bool> subquery_scope(binds_for_subquery, binds_for_subquery || depth > 0);
	return BaseSelectBinder::BindExpression(expr_ptr, depth, root_expression);
}

bool SelectBinder::ReadsValueFunctionOfOwnAlias(ColumnRefExpression &colref) {
	auto entry = node.bind_state.alias_map.find(colref.GetColumnName());
	if (colref.IsQualified() || entry == node.bind_state.alias_map.end()) {
		return false;
	}
	auto alias_index = entry->second;
	if (bound_again_item.IsValid()) {
		// a select item that is bound again reads its names as it did in the select list
		return alias_index == bound_again_item.GetIndex();
	}
	if (alias_index != node.bound_column_count) {
		return false;
	}
	// the name refers to an earlier select item that has the same alias
	auto &select_items = node.bind_state.original_expressions;
	for (idx_t i = 0; i < alias_index; i++) {
		if (select_items[i]->GetAlias() == colref.GetColumnName()) {
			return false;
		}
	}
	// the alias decides which query an aggregate of a subquery belongs to
	if (binds_for_subquery || (inside_aggregate && ScopeCount() > 1)) {
		return false;
	}
	// and whether an expression of a subquery is a group of an enclosing query
	for (idx_t scope = 1; scope < ScopeCount(); scope++) {
		if (ScopeAt(scope).HasCompoundGroups()) {
			return false;
		}
	}
	return GetSQLValueFunction(colref.GetColumnName()) != nullptr;
}

} // namespace duckdb
