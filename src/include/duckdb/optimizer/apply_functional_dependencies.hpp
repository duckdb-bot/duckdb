//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/apply_functional_dependencies.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator_visitor.hpp"

#include "duckdb/optimizer/relation_properties.hpp"
#include "duckdb/planner/column_binding_map.hpp"

namespace duckdb {

struct BoundOrderByNode;

//! Simplifies the keys of orderings and of window partitions / orderings using the unique column combinations of
//! their input. The unique column combinations themselves are inferred by RelationProperties.
class ApplyFunctionalDependencies : public LogicalOperatorVisitor {
public:
	ApplyFunctionalDependencies() : properties(DistinctnessPropagation::UNARY_OPERATORS) {
	}

	//! The unique column combinations of the output of an operator
	static vector<column_binding_set_t> GetUniqueColumnCombinations(LogicalOperator &op) {
		RelationProperties properties(DistinctnessPropagation::UNARY_OPERATORS);
		return properties.GetUniqueSets(op);
	}

	//! Whether the expression is equal for all rows with equal keys. BaseSelectBinder::IsFunctionallyDependent also
	//! accepts a function that tells equal keys apart, as signbit does with 0.0 and -0.0
	static bool IsEqualForEqualKeys(const unique_ptr<Expression> &expr, const vector<reference<Expression>> &keys);

	void VisitOperator(LogicalOperator &op) override;
	void VisitExpression(unique_ptr<Expression> *expression) override;

private:
	void VisitLogicalOrder(LogicalOrder &order);

	void VisitWindowExpression(BoundWindowExpression &wexpr) const;

	void VisitPartitioning(vector<unique_ptr<Expression>> &partitions) const;
	void VisitOrderBys(vector<BoundOrderByNode> &orders) const;

	//! The order keys and window partitions that this visitor rewrites are not read by the inference of unique sets,
	//! and no operator is replaced, so the cached unique sets stay valid during the visit
	RelationProperties properties;
	//! The unique column combinations of the input of the operator that is being simplified
	vector<column_binding_set_t> result;
};

} // namespace duckdb
