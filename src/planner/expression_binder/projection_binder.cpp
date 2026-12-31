#include "duckdb/planner/expression_binder/projection_binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

ProjectionBinder::ProjectionBinder(Binder &binder, ClientContext &context, TableIndex proj_index_p,
                                   vector<unique_ptr<Expression>> &proj_expressions_p, string clause_p)
    : ExpressionBinder(binder, context), proj_index(proj_index_p), proj_expressions(proj_expressions_p),
      clause(std::move(clause_p)) {
}

unique_ptr<Expression> ProjectionBinder::ProjectExpression(unique_ptr<Expression> expr) {
	auto return_type = expr->GetReturnType();
	auto alias = expr->GetName();
	auto proj_col_idx = ColumnBinding::PushExpression(proj_expressions, std::move(expr));
	return make_uniq<BoundColumnRefExpression>(std::move(alias), std::move(return_type),
	                                           ColumnBinding(proj_index, proj_col_idx));
}

BindResult ProjectionBinder::BindColumnRef(const ParsedExpression &expr, idx_t depth, bool root_expression) {
	if (in_child_projection) {
		return ExpressionBinder::BindExpression(expr, depth);
	}
	in_child_projection = true;
	auto result = ExpressionBinder::BindExpression(expr, depth);
	in_child_projection = false;
	if (result.HasError()) {
		return result;
	}
	bool reads_lambda_parameter = false;
	ExpressionIterator::VisitExpressionClass(*result.expression, ExpressionClass::BOUND_LAMBDA_REF,
	                                         [&](const Expression &) { reads_lambda_parameter = true; });
	if (reads_lambda_parameter) {
		// a lambda parameter and its fields stay in the lambda, only the columns next to them move
		ExpressionIterator::VisitExpressionClassMutable(
		    result.expression, ExpressionClass::BOUND_COLUMN_REF,
		    [&](unique_ptr<Expression> &column) { column = ProjectExpression(std::move(column)); });
		return result;
	}
	// we have successfully bound a column - push it into the projection and emit a reference
	return BindResult(ProjectExpression(std::move(result.expression)));
}

BindResult ProjectionBinder::BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::DEFAULT:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain DEFAULT clause");
	case ExpressionClass::WINDOW:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain window functions!");
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::SUBQUERY:
		return BindColumnRef(expr, depth, root_expression);
	default:
		return ExpressionBinder::BindExpression(expr, depth);
	}
}

string ProjectionBinder::UnsupportedAggregateMessage() {
	return clause + " cannot contain aggregate functions";
}

} // namespace duckdb
