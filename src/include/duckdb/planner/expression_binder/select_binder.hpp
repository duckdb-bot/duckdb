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
	bool IsUndefinedAlias(const ColumnRefExpression &colref) override;
	//! The index of the select item that is bound
	idx_t BoundItem() const;

protected:
	idx_t unnest_level = 0;

private:
	//! The select item that is bound again, for a reference to its alias or after the select list
	optional_idx bound_again_item;
};

} // namespace duckdb
