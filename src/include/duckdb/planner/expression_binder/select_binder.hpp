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

	//! Whether the unbound expression has a window, also in a macro or behind one of the given aliases
	bool HasWindow(const ParsedExpression &expr, const identifier_set_t &window_aliases);

	bool TryResolveAliasReference(const ColumnRefExpression &colref, idx_t depth, bool root_expression,
	                              BindResult &result) override;

protected:
	void ThrowIfUnnestInLambda(const ColumnBinding &column_binding) override;
	BindResult BindUnnest(const FunctionExpression &function, idx_t depth, bool root_expression) override;

protected:
	bool CallHasWindow(const FunctionExpression &function, const identifier_set_t &window_aliases);
	bool LambdaHasWindow(const LambdaExpression &lambda, const identifier_set_t &window_aliases);
	//! The macro call as the body with the arguments, nullptr if the types of the arguments choose the overload
	unique_ptr<ParsedExpression> TryExpandMacro(const FunctionExpression &call, ScalarMacroCatalogEntry &macro_func);

	idx_t unnest_level = 0;
};

} // namespace duckdb
