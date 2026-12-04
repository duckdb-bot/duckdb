#include "duckdb/planner/expression_binder/projection_binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

ProjectionBinder::ProjectionBinder(Binder &binder, ClientContext &context, TableIndex proj_index_p,
                                   vector<unique_ptr<Expression>> &proj_expressions_p, string clause_p)
    : ExpressionBinder(binder, context), proj_index(proj_index_p), proj_expressions(proj_expressions_p),
      clause(std::move(clause_p)) {
}

//! Whether the expression reads a parameter of a lambda around it
static bool ReadsLambdaParameter(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA_REF) {
		return true;
	}
	bool found = false;
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA) {
		// a bound lambda keeps what it reads from outside in its captures
		for (auto &capture : expr.Cast<BoundLambdaExpression>().Captures()) {
			found = found || ReadsLambdaParameter(*capture);
		}
		return found;
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](const Expression &child) { found = found || ReadsLambdaParameter(child); });
	return found;
}

unique_ptr<Expression> ProjectionBinder::ProjectExpression(unique_ptr<Expression> expr) {
	auto return_type = expr->GetReturnType();
	auto alias = expr->GetName();
	auto proj_col_idx = ColumnBinding::PushExpression(proj_expressions, std::move(expr));
	return make_uniq<BoundColumnRefExpression>(std::move(alias), return_type, ColumnBinding(proj_index, proj_col_idx));
}

void ProjectionBinder::ProjectColumns(unique_ptr<Expression> &expr) {
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
		expr = ProjectExpression(std::move(expr));
		return;
	case ExpressionClass::BOUND_LAMBDA:
		for (auto &capture : expr->Cast<BoundLambdaExpression>().CapturesMutable()) {
			ProjectColumns(capture);
		}
		return;
	default:
		ExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<Expression> &child) { ProjectColumns(child); });
		return;
	}
}

BindResult ProjectionBinder::BindColumnRef(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth, bool root_expression) {
	if (in_child_projection) {
		return ExpressionBinder::BindExpression(expr_ptr, depth);
	}
	in_child_projection = true;
	auto result = ExpressionBinder::BindExpression(expr_ptr, depth);
	in_child_projection = false;
	if (result.HasError()) {
		return result;
	}
	if (ReadsLambdaParameter(*result.expression)) {
		// a lambda parameter and its fields stay in the lambda, only the columns next to them move
		ProjectColumns(result.expression);
		return result;
	}
	// we have successfully bound a column - push it into the projection and emit a reference
	return BindResult(ProjectExpression(std::move(result.expression)));
}

BindResult ProjectionBinder::BindExpression(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth, bool root_expression) {
	auto &expr = *expr_ptr;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::DEFAULT:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain DEFAULT clause");
	case ExpressionClass::WINDOW:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain window functions!");
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::SUBQUERY:
		return BindColumnRef(expr_ptr, depth, root_expression);
	default:
		return ExpressionBinder::BindExpression(expr_ptr, depth);
	}
}

string ProjectionBinder::UnsupportedAggregateMessage() {
	return clause + " cannot contain aggregate functions";
}

} // namespace duckdb
