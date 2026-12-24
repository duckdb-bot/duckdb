//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/alter_binder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/column_definition.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb {
class TableCatalogEntry;

//! The AlterBinder binds expressions in ALTER statements.
class AlterBinder : public ExpressionBinder {
public:
	AlterBinder(Binder &binder, ClientContext &context, TableCatalogEntry &table, vector<LogicalIndex> &bound_columns,
	            LogicalType target_type);

protected:
	BindResult BindLambdaReference(const LambdaRefExpression &expr, idx_t depth);
	BindResult BindColumnReference(const ColumnRefExpression &expr, idx_t depth);
	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression = false) override;
	BindResult BindLambdaFunction(const FunctionExpression &expr, ScalarFunctionCatalogEntry &function,
	                              idx_t depth) override;

	string UnsupportedAggregateMessage() override;

private:
	TableCatalogEntry &table;
	vector<LogicalIndex> &bound_columns;
	//! The table index of the columns of the table that are bound inside a lambda body
	TableIndex table_index;
	//! Whether the next column reference follows the name of the table
	bool table_qualified = false;
};

} // namespace duckdb
