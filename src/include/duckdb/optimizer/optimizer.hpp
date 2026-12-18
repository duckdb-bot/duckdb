//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/common/enums/optimizer_type.hpp"

#include <functional>

namespace duckdb {
class Binder;
class FilterStatisticsOptimizer;
struct MetricsTimer;

//! The columns of a null-safe comparison and an equality of an inner join that a filter was derived from
struct ImpliedJoinFilterDerivation {
	//! The column that both conditions compare
	ColumnBinding shared;
	//! The other column of the null-safe comparison
	ColumnBinding other;
	//! The other column of the equality
	ColumnBinding partner;
};

class Optimizer {
public:
	Optimizer(Binder &binder, ClientContext &context);

	//! Optimize a plan by running specialized optimizers
	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> plan);
	//! Lower aggregates whose ordinary grouped execution requires an explicit relational plan.
	unique_ptr<LogicalOperator> LowerMandatoryAggregateRewrites(unique_ptr<LogicalOperator> plan);
	//! Return a reference to the client context of this optimizer
	ClientContext &GetContext();
	//! Whether the specific optimizer is disabled
	bool OptimizerDisabled(OptimizerType type);
	static bool OptimizerDisabled(ClientContext &context, OptimizerType type);

public:
	ClientContext &context;
	Binder &binder;
	ExpressionRewriter rewriter;
	//! The derivations of filters from the conditions of inner joins, kept so that a later pushdown run repeats none
	vector<ImpliedJoinFilterDerivation> implied_join_filter_derivations;

private:
	friend class FilterStatisticsOptimizer;

	void RunBuiltInOptimizers();
	void RunOptimizer(OptimizerType type, const std::function<void()> &callback);
	MetricsTimer StartProfiler(OptimizerType type);
	void Verify(LogicalOperator &op);

public:
	// helper functions
	unique_ptr<Expression> BindScalarFunction(const Identifier &name, unique_ptr<Expression> c1,
	                                          Identifier alias = Identifier());
	unique_ptr<Expression> BindScalarFunction(const Identifier &name, unique_ptr<Expression> c1,
	                                          unique_ptr<Expression> c2, Identifier alias = Identifier());
	unique_ptr<Expression> BindScalarFunction(const Identifier &name, unique_ptr<Expression> c1,
	                                          unique_ptr<Expression> c2, unique_ptr<Expression> c3);

private:
	unique_ptr<LogicalOperator> plan;
	//! enable_optimizer and debug_verify_column_bindings as set when this optimizer was created
	const bool enable_optimizer;
	const bool verify_column_bindings;

private:
	unique_ptr<Expression> BindScalarFunction(const Identifier &name, vector<unique_ptr<Expression>> children,
	                                          Identifier alias = Identifier());
};

} // namespace duckdb
