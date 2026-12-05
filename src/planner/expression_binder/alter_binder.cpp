#include "duckdb/planner/expression_binder/alter_binder.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/table_binding.hpp"

namespace duckdb {

AlterBinder::AlterBinder(Binder &binder, ClientContext &context, TableCatalogEntry &table,
                         vector<LogicalIndex> &bound_columns, LogicalType target_type)
    : ExpressionBinder(binder, context), table(table), bound_columns(bound_columns),
      table_index(binder.GenerateTableIndex()) {
	this->target_type = std::move(target_type);
}

BindResult AlterBinder::BindLambdaReference(LambdaRefExpression &expr, idx_t depth) {
	D_ASSERT(lambda_bindings && expr.LambdaIndex() < lambda_bindings->size());
	auto &lambda_ref = expr.Cast<LambdaRefExpression>();
	return (*lambda_bindings)[expr.LambdaIndex()].Bind(lambda_ref, depth);
}

BindResult AlterBinder::BindExpression(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth, bool root_expression) {
	auto &expr = *expr_ptr;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::WINDOW:
		return BindResult(BinderException::Unsupported(expr, "window functions are not allowed in alter statement"));
	case ExpressionClass::SUBQUERY:
		return BindResult(BinderException::Unsupported(expr, "cannot use subquery in alter statement"));
	case ExpressionClass::COLUMN_REF:
		return BindColumnReference(expr.Cast<ColumnRefExpression>(), depth);
	default: {
		auto result = ExpressionBinder::BindExpression(expr_ptr, depth);
		if (!result.HasError() && !lambda_bindings) {
			ReadCapturedColumns(*result.expression);
		}
		return result;
	}
	}
}

void AlterBinder::ReadCapturedColumns(Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return;
	}
	// The columns that the outermost lambda captured are read from the table again
	for (auto &child : expr.Cast<BoundFunctionExpression>().GetChildrenMutable()) {
		if (child->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			continue;
		}
		auto &column = child->Cast<BoundColumnRefExpression>();
		if (column.Binding().table_index != table_index) {
			continue;
		}
		child = make_uniq<BoundReferenceExpression>(column.GetAlias(), column.GetReturnType(),
		                                            column.Binding().column_index.GetIndex());
	}
}

string AlterBinder::UnsupportedAggregateMessage() {
	return "aggregate functions are not allowed in alter statement";
}

BindResult AlterBinder::BindColumnReference(ColumnRefExpression &col_ref, idx_t depth) {
	const bool is_table_column = table_qualified;
	table_qualified = false;
	if (col_ref.IsQualified()) {
		// the first name (after the table name) is bound on its own, the remaining names are struct fields:
		// a field of a lambda parameter is not a captured column
		// A name after the name of the table is a column of the table, also when a lambda parameter has that name
		table_qualified = col_ref.ColumnNames()[0] == table.name;
		return BindQualifiedColumnName(col_ref, table.name);
	}

	if (!is_table_column) {
		// Try binding as a lambda parameter.
		auto lambda_ref = LambdaRefExpression::FindMatchingBinding(lambda_bindings, col_ref.GetColumnName());
		if (lambda_ref) {
			return BindLambdaReference(lambda_ref->Cast<LambdaRefExpression>(), depth);
		}
	}

	auto col_name = col_ref.ColumnNames()[0];
	auto idx = table.GetColumnIndex(col_name, true);
	if (!idx.IsValid()) {
		throw BinderException("Table does not contain column %s referenced in alter statement!",
		                      col_ref.ColumnNames()[0]);
	}
	if (table.GetColumn(idx).Generated()) {
		throw BinderException("Using generated columns in alter statement not supported");
	}
	bound_columns.push_back(idx);
	const auto index = bound_columns.size() - 1;
	if (lambda_bindings) {
		// A lambda captures a column reference and reads it from its own input
		return BindResult(make_uniq<BoundColumnRefExpression>(col_name, table.GetColumn(idx).Type(),
		                                                      ColumnBinding(table_index, ProjectionIndex(index))));
	}
	return BindResult(make_uniq<BoundReferenceExpression>(table.GetColumn(idx).Type(), index));
}

} // namespace duckdb
