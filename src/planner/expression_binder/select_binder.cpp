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

bool SelectBinder::TryResolveAliasReference(const ColumnRefExpression &colref, idx_t depth, bool root_expression,
                                            BindResult &result) {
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
	if (IsUndefinedAlias(colref) && ReadsPastUndefinedAlias(colref)) {
		// a select item reads only the aliases in front of it, others do not hide a name of an enclosing query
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
	result = BindExpression(*copied_unbound, depth, false);
	return true;
}

unique_ptr<Expression> SelectBinder::BindSelectItem(idx_t item_index, const ParsedExpression &expr) {
	BinderValueScope<optional_idx> item_scope(bound_again_item, item_index);
	return Bind(expr);
}

idx_t SelectBinder::BoundItem() const {
	// a select item that is bound again reads its names as it did in the select list
	return bound_again_item.IsValid() ? bound_again_item.GetIndex() : node.bound_column_count;
}

bool SelectBinder::IsUndefinedAlias(const ColumnRefExpression &colref) {
	return !colref.IsQualified() && node.bind_state.IsUndefinedAlias(colref.GetColumnName(), BoundItem());
}

} // namespace duckdb
