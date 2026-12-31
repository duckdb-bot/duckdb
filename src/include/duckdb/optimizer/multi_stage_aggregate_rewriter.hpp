//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/multi_stage_aggregate_rewriter.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/aggregate_function_decl.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

namespace duckdb {
class Optimizer;
class BaseStatistics;
class ClientContext;
class BoundAggregateExpression;
class LogicalAggregate;

//! Rewrites aggregates that require multiple aggregate stages. Compatible branches share their input through a CTE
//! and are joined on the original group keys.
class MultiStageAggregateRewriter : public LogicalOperatorVisitor {
public:
	MultiStageAggregateRewriter(
	    Optimizer &optimizer, AggregateRewritePolicy policy, bool rewrite_distinct = false,
	    optional_ptr<const column_binding_map_t<unique_ptr<BaseStatistics>>> statistics = nullptr,
	    bool rewrite_distinct_keys = false);

	//! Whether a DISTINCT aggregate compares its arguments by keys that only the rewrite puts in their place
	static bool RequiresDistinctKeys(ClientContext &context, const BoundAggregateExpression &aggregate);

	void VisitOperator(unique_ptr<LogicalOperator> &op) override;
	bool WasChanged() const;
	bool HasNewFilters() const;

private:
	bool TryRewrite(unique_ptr<LogicalOperator> &op);
	bool ShouldRewrite(const BoundAggregateExpression &aggregate, const LogicalAggregate &op) const;
	unique_ptr<Expression> VisitReplace(BoundColumnRefExpression &expr, unique_ptr<Expression> *expr_ptr) override;

private:
	Optimizer &optimizer;
	AggregateRewritePolicy policy;
	bool rewrite_distinct;
	optional_ptr<const column_binding_map_t<unique_ptr<BaseStatistics>>> statistics;
	//! Rewrite the DISTINCT aggregates of an operator in which one requires keys
	bool rewrite_distinct_keys;
	bool changed = false;
	bool has_new_filters = false;
	column_binding_map_t<ColumnBinding> replacement_map;
};

} // namespace duckdb
