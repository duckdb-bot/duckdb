//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/cte_inlining.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/insertion_order_preserving_map.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/expression/list.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/list.hpp"

namespace duckdb {

class LogicalOperator;
class Optimizer;
struct BoundParameterData;

class CTEInlining {
public:
	explicit CTEInlining(Optimizer &optimizer);
	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> op);
	static bool IsAggregateOrWindow(const LogicalOperator &op);
	static bool EndsInAggregateOrDistinct(const LogicalOperator &op);

private:
	//! The depth leaves out the CTE nodes above the query that the operator is in, inlining a CTE removes its node
	void TryInlining(unique_ptr<LogicalOperator> &op, idx_t depth);
	//! Inlines the CTE of a LOGICAL_MATERIALIZED_CTE into the query that reads it
	void InlineCTE(unique_ptr<LogicalOperator> &op, idx_t depth, bool requires_copy);
	//! Throws if inlining made the plan deeper than twice the maximum depth
	void CheckDepth(idx_t depth) const;
	bool Inline(unique_ptr<LogicalOperator> &op, LogicalOperator &materialized_cte, bool requires_copy = true);

private:
	//! The optimizer
	Optimizer &optimizer;

	optional_ptr<bound_parameter_map_t> parameter_data;
	//! The maximum depth of a plan that the planner accepts
	idx_t max_expression_depth = 0;
	//! The depth of the plan before CTEs are inlined
	idx_t initial_depth = 0;
};

class PreventInlining : public LogicalOperatorVisitor {
public:
	PreventInlining() : prevent_inlining(false) {};

	void VisitOperator(LogicalOperator &op) override;
	bool prevent_inlining;

	void VisitExpression(unique_ptr<Expression> *expression) override;
};

} // namespace duckdb
