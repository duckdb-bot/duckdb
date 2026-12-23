//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/projection_binder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression_binder.hpp"

#include <functional>

namespace duckdb {

class ColumnAliasBinder;

//! The Projection binder
class ProjectionBinder : public ExpressionBinder {
public:
	ProjectionBinder(Binder &binder, ClientContext &context, TableIndex proj_index,
	                 vector<unique_ptr<Expression>> &proj_expressions, string clause);

protected:
	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression = false) override;
	BindResult BindOperator(const ParsedExpression &op, ExpressionType operator_type,
	                        const vector<const_reference<ParsedExpression>> &children, idx_t depth) override;

	string UnsupportedAggregateMessage() override;

	//! Bind an expression with the given function, then move it or its leaves into the projection, see ProjectLeaves
	BindResult BindProjectedExpression(const std::function<BindResult()> &bind);
	//! Move a bound expression into the projection and return the reference to its column
	unique_ptr<Expression> ProjectExpression(unique_ptr<Expression> expr);
	//! Move the column references and subqueries of a bound expression into the projection, a TRY or HAS_ERROR over
	//! a subquery as a whole, the rest of the expression stays where it is
	void ProjectLeaves(unique_ptr<Expression> &expr);

private:
	TableIndex proj_index;
	vector<unique_ptr<Expression>> &proj_expressions;
	string clause;
	bool in_child_projection = false;
};

} // namespace duckdb
