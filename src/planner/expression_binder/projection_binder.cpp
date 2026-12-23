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

unique_ptr<Expression> ProjectionBinder::ProjectExpression(unique_ptr<Expression> expr) {
	auto return_type = expr->GetReturnType();
	auto alias = expr->GetName();
	auto proj_col_idx = ColumnBinding::PushExpression(proj_expressions, std::move(expr));
	return make_uniq<BoundColumnRefExpression>(std::move(alias), std::move(return_type),
	                                           ColumnBinding(proj_index, proj_col_idx));
}

void ProjectionBinder::ProjectLeaves(unique_ptr<Expression> &expr) {
	auto type = expr->GetExpressionType();
	if ((type == ExpressionType::OPERATOR_TRY || type == ExpressionType::OPERATOR_HAS_ERROR) && expr->HasSubquery()) {
		// the operator moves with its argument, so the subquery stays under the TRY that masks its errors
		expr = ProjectExpression(std::move(expr));
		return;
	}
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
		if (expr->Cast<BoundColumnRefExpression>().Binding().table_index != proj_index) {
			expr = ProjectExpression(std::move(expr));
		}
		return;
	case ExpressionClass::BOUND_SUBQUERY:
		expr = ProjectExpression(std::move(expr));
		return;
	case ExpressionClass::BOUND_LAMBDA: {
		// the captured columns sit next to the body, which can hold further lambdas
		auto &lambda = expr->Cast<BoundLambdaExpression>();
		for (auto &capture : lambda.CapturesMutable()) {
			ProjectLeaves(capture);
		}
		ProjectLeaves(lambda.LambdaExprMutable());
		return;
	}
	default:
		ExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<Expression> &child) { ProjectLeaves(child); });
		return;
	}
}

BindResult ProjectionBinder::BindProjectedExpression(const std::function<BindResult()> &bind) {
	// bind the nested column references and subqueries in place
	const auto was_in_child_projection = in_child_projection;
	in_child_projection = true;
	auto result = bind();
	in_child_projection = was_in_child_projection;
	if (result.HasError()) {
		return result;
	}
	if (result.expression->GetExpressionClass() == ExpressionClass::BOUND_LAMBDA_REF) {
		return result;
	}
	// a TRY or HAS_ERROR over a subquery moves with its argument, other expressions stay in the action with their
	// column references and subqueries projected
	ProjectLeaves(result.expression);
	return result;
}

BindResult ProjectionBinder::BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::DEFAULT:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain DEFAULT clause");
	case ExpressionClass::WINDOW:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain window functions!");
	case ExpressionClass::COLUMN_REF:
		if (in_child_projection) {
			return ExpressionBinder::BindExpression(expr, depth);
		}
		return BindProjectedExpression([&]() { return ExpressionBinder::BindExpression(expr, depth); });
	case ExpressionClass::SUBQUERY:
		if (in_child_projection || lambda_bindings) {
			// the subquery stays under the TRY that is projected with it, or in the lambda body, which rejects it
			return ExpressionBinder::BindExpression(expr, depth);
		}
		return BindProjectedExpression([&]() { return ExpressionBinder::BindExpression(expr, depth); });
	default:
		return ExpressionBinder::BindExpression(expr, depth);
	}
}

BindResult ProjectionBinder::BindOperator(const ParsedExpression &op, ExpressionType operator_type,
                                          const vector<const_reference<ParsedExpression>> &children, idx_t depth) {
	if ((operator_type == ExpressionType::OPERATOR_TRY || operator_type == ExpressionType::OPERATOR_HAS_ERROR) &&
	    !in_child_projection && !lambda_bindings) {
		// the operator is bound with its argument, so a subquery in the argument can be projected under the TRY that
		// masks its errors. Inside a lambda body the argument can reference lambda parameters, which the projection
		// cannot see
		return BindProjectedExpression(
		    [&]() { return ExpressionBinder::BindOperator(op, operator_type, children, depth); });
	}
	return ExpressionBinder::BindOperator(op, operator_type, children, depth);
}

string ProjectionBinder::UnsupportedAggregateMessage() {
	return clause + " cannot contain aggregate functions";
}

} // namespace duckdb
