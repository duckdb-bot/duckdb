//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/select_binder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression_binder/base_select_binder.hpp"

namespace duckdb {

//! The SELECT binder is responsible for binding an expression within the SELECT clause of a SQL statement
class SelectBinder : public BaseSelectBinder {
public:
	SelectBinder(Binder &binder, ClientContext &context, BoundSelectNode &node);

	bool TryResolveAliasReference(const ColumnRefExpression &colref, idx_t depth, bool root_expression,
	                              BindResult &result) override;
	//! Binds the expression of a select item again, after the select list
	unique_ptr<Expression> BindSelectItem(idx_t item_index, const ParsedExpression &expr);

protected:
	void ThrowIfUnnestInLambda(const ColumnBinding &column_binding) override;
	BindResult BindUnnest(const FunctionExpression &function, idx_t depth, bool root_expression) override;
	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression = false) override;

	//! Whether the name is a SQL value function in a select item that has this name as its alias
	bool ReadsValueFunctionOfOwnAlias(const ColumnRefExpression &colref);

protected:
	idx_t unnest_level = 0;

private:
	//! The select item that is bound again, for a reference to its alias or after the select list
	optional_idx bound_again_item;
	//! Whether the expression that is bound comes from a subquery
	bool binds_for_subquery = false;
};

} // namespace duckdb
