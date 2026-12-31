#include "duckdb/optimizer/filter_pullup.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/optimizer/filter_combiner.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_join.hpp"

namespace duckdb {

static bool HasVolatileCondition(const LogicalOperator &join) {
	if (join.type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
		return join.Cast<LogicalAnyJoin>().condition->IsVolatile();
	}
	for (auto &condition : join.Cast<LogicalComparisonJoin>().conditions) {
		if (condition.IsComparison() ? condition.GetLHS().IsVolatile() || condition.GetRHS().IsVolatile()
		                             : condition.GetJoinExpression().IsVolatile()) {
			return true;
		}
	}
	return false;
}

static bool IsInnerJoinWithProjectionMap(const LogicalOperator &op) {
	return op.HasProjectionMap() && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
	       op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
}

unique_ptr<LogicalOperator> FilterPullup::Rewrite(unique_ptr<LogicalOperator> op) {
	if (op->HasProjectionMap()) {
		if (IsInnerJoinWithProjectionMap(*op)) {
			return PullupInnerJoinWithProjectionMap(std::move(op));
		}
		return FinishPullup(std::move(op));
	}

	switch (op->type) {
	case LogicalOperatorType::LOGICAL_FILTER:
		return PullupFilter(std::move(op));
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return PullupProjection(std::move(op));
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		return PullupCrossProduct(std::move(op));
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		return PullupJoin(std::move(op));
	case LogicalOperatorType::LOGICAL_INTERSECT:
	case LogicalOperatorType::LOGICAL_EXCEPT:
		return PullupSetOperation(std::move(op));
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return PullupAggregate(std::move(op));
	case LogicalOperatorType::LOGICAL_UNION:
		return PullupUnion(std::move(op));
	case LogicalOperatorType::LOGICAL_WINDOW:
		return PullupWindow(std::move(op));
	case LogicalOperatorType::LOGICAL_ORDER_BY: {
		// we can just pull directly through these operations without any rewriting
		op->children[0] = Rewrite(std::move(op->children[0]));
		return op;
	}
	default:
		return FinishPullup(std::move(op));
	}
}

unique_ptr<LogicalOperator> FilterPullup::PullupJoin(unique_ptr<LogicalOperator> op) {
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
	         op->type == LogicalOperatorType::LOGICAL_ASOF_JOIN || op->type == LogicalOperatorType::LOGICAL_ANY_JOIN ||
	         op->type == LogicalOperatorType::LOGICAL_DELIM_JOIN);
	auto &join = op->Cast<LogicalJoin>();
	auto cannot_pullup = [](const Expression &expression) {
		return expression.IsVolatile() || expression.CanThrow();
	};
	if (op->type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
		if (cannot_pullup(*op->Cast<LogicalAnyJoin>().condition)) {
			return FinishPullup(std::move(op));
		}
	} else {
		for (auto &condition : op->Cast<LogicalComparisonJoin>().conditions) {
			if (condition.IsComparison() ? cannot_pullup(condition.GetLHS()) || cannot_pullup(condition.GetRHS())
			                             : cannot_pullup(condition.GetJoinExpression())) {
				return FinishPullup(std::move(op));
			}
		}
	}
	switch (join.join_type) {
	case JoinType::INNER:
		if (op->type == LogicalOperatorType::LOGICAL_ASOF_JOIN) {
			//	We can only move filters through the left side of AsOf joins.
			return PullupFromLeft(std::move(op));
		} else {
			return PullupInnerJoin(std::move(op));
		}
	case JoinType::SEMI:
		if (op->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return PullupSemiJoin(std::move(op));
		}
		return PullupFromLeft(std::move(op));
	case JoinType::LEFT:
	case JoinType::ANTI:
		return PullupFromLeft(std::move(op));
	default:
		// unsupported join type: call children pull up
		return FinishPullup(std::move(op));
	}
}

unique_ptr<LogicalOperator> FilterPullup::PullupSemiJoin(unique_ptr<LogicalOperator> op) {
	auto &join = op->Cast<LogicalComparisonJoin>();
	D_ASSERT(join.join_type == JoinType::SEMI);
	FilterPullup left_pullup(context, true);
	FilterPullup right_pullup(context, true);
	op->children[0] = left_pullup.Rewrite(std::move(op->children[0]));
	op->children[1] = right_pullup.Rewrite(std::move(op->children[1]));

	auto &left_filters = left_pullup.filters_expr_pullup;
	if (!right_pullup.filters_expr_pullup.empty()) {
		// a left row with a match passes what the filters on the right imply for the left side
		vector<reference<const Expression>> right_filters;
		for (auto &filter : right_pullup.filters_expr_pullup) {
			right_filters.push_back(*filter);
		}
		FilterCombiner::GenerateJoinFilters(
		    join.conditions, right_filters, JoinSide::LEFT,
		    [&](unique_ptr<Expression> left_filter) { left_filters.push_back(std::move(left_filter)); });
		op->children[1] = GeneratePullupFilter(std::move(op->children[1]), right_pullup.filters_expr_pullup);
	}
	vector<unique_ptr<Expression>> constraints;
	for (auto &filter : left_filters) {
		if (FilterCombiner::CanCopyFilter(*filter)) {
			constraints.push_back(filter->Copy());
		}
	}
	op->children[0] = GeneratePullupFilter(std::move(op->children[0]), left_filters);
	return ReturnConstraints(std::move(op), std::move(constraints));
}

//! The filters that every row of a join input passes, which are the filter at its top and the handed up constraints
static vector<reference<const Expression>> GetInputConstraints(const LogicalOperator &input,
                                                               const vector<unique_ptr<Expression>> &handed_up) {
	vector<reference<const Expression>> constraints;
	for (auto &filter : handed_up) {
		constraints.push_back(*filter);
	}
	if (input.type == LogicalOperatorType::LOGICAL_FILTER && !input.HasProjectionMap()) {
		for (auto &filter : input.expressions) {
			constraints.push_back(*filter);
		}
	}
	return constraints;
}

static void AddOutputConstraints(const vector<reference<const Expression>> &filters,
                                 const column_binding_set_t &output_bindings,
                                 vector<unique_ptr<Expression>> &constraints) {
	for (auto &filter : filters) {
		if (!FilterCombiner::CanCopyFilter(filter.get())) {
			continue;
		}
		bool reads_output_only = true;
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
		    filter.get(), [&](const BoundColumnRefExpression &colref) {
			    reads_output_only = reads_output_only && output_bindings.count(colref.Binding()) != 0;
		    });
		if (reads_output_only) {
			constraints.push_back(filter.get().Copy());
		}
	}
}

unique_ptr<LogicalOperator> FilterPullup::PullupInnerJoinWithProjectionMap(unique_ptr<LogicalOperator> op) {
	D_ASSERT(IsInnerJoinWithProjectionMap(*op));
	if (HasVolatileCondition(*op)) {
		return FinishPullup(std::move(op));
	}
	auto &join = op->Cast<LogicalComparisonJoin>();
	// Each input gets a pullup of its own, only a join of the same kind hands up copies of its constraints.
	FilterPullup left_pullup(context, IsInnerJoinWithProjectionMap(*op->children[0]));
	FilterPullup right_pullup(context, IsInnerJoinWithProjectionMap(*op->children[1]));
	op->children[0] = left_pullup.Rewrite(std::move(op->children[0]));
	op->children[1] = right_pullup.Rewrite(std::move(op->children[1]));
	auto left_constraints = GetInputConstraints(*op->children[0], left_pullup.filters_expr_pullup);
	auto right_constraints = GetInputConstraints(*op->children[1], right_pullup.filters_expr_pullup);

	// a row with a match passes what the constraints on the other input imply for its keys
	vector<unique_ptr<Expression>> implied_left_filters;
	vector<unique_ptr<Expression>> implied_right_filters;
	FilterCombiner::GenerateJoinFilters(
	    join.conditions, right_constraints, JoinSide::LEFT,
	    [&](unique_ptr<Expression> filter) { implied_left_filters.push_back(std::move(filter)); });
	FilterCombiner::GenerateJoinFilters(
	    join.conditions, left_constraints, JoinSide::RIGHT,
	    [&](unique_ptr<Expression> filter) { implied_right_filters.push_back(std::move(filter)); });

	vector<unique_ptr<Expression>> constraints;
	if (can_pullup) {
		for (auto &filter : implied_left_filters) {
			left_constraints.push_back(*filter);
		}
		for (auto &filter : implied_right_filters) {
			right_constraints.push_back(*filter);
		}
		// Only a constraint on columns that the projection maps keep can be repeated above the join.
		column_binding_set_t output_bindings;
		for (auto &binding : op->GetColumnBindings()) {
			output_bindings.insert(binding);
		}
		AddOutputConstraints(left_constraints, output_bindings, constraints);
		AddOutputConstraints(right_constraints, output_bindings, constraints);
	}
	op->children[0] = GeneratePullupFilter(std::move(op->children[0]), implied_left_filters);
	op->children[1] = GeneratePullupFilter(std::move(op->children[1]), implied_right_filters);
	return ReturnConstraints(std::move(op), std::move(constraints));
}

unique_ptr<LogicalOperator> FilterPullup::PullupInnerJoin(unique_ptr<LogicalOperator> op) {
	D_ASSERT(op->Cast<LogicalJoin>().join_type == JoinType::INNER);
	if (op->type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
		return op;
	}
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
	         op->type == LogicalOperatorType::LOGICAL_ANY_JOIN);

	// Get the filters from both sides of the join
	op = PullupBothSide(std::move(op));
	vector<unique_ptr<Expression>> expressions;
	if (op->type == LogicalOperatorType::LOGICAL_FILTER) {
		expressions = std::move(op->expressions);
		op = std::move(op->children[0]);
	} else if (!can_pullup) {
		return op; // No filters from below, and we can't pullup, stop.
	}

	// Also extract the filters of the joins
	switch (op->type) {
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &comp_join = op->Cast<LogicalComparisonJoin>();
		for (auto &cond : comp_join.conditions) {
			expressions.push_back(JoinCondition::CreateExpression(std::move(cond)));
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_ANY_JOIN: {
		auto &any_join = op->Cast<LogicalAnyJoin>();
		expressions.push_back(std::move(any_join.condition));
		break;
	}
	default:
		throw NotImplementedException("PullupInnerJoin for LogicalOperatorType::%s", EnumUtil::ToString(op->type));
	}

	// Convert to cross product
	op = make_uniq<LogicalCrossProduct>(std::move(op->children[0]), std::move(op->children[1]));
	if (can_pullup) {
		for (auto &expr : expressions) {
			filters_expr_pullup.push_back(std::move(expr));
		}
	} else {
		op = GeneratePullupFilter(std::move(op), expressions);
	}
	return op;
}

unique_ptr<LogicalOperator> FilterPullup::PullupCrossProduct(unique_ptr<LogicalOperator> op) {
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT);
	return PullupBothSide(std::move(op));
}

unique_ptr<LogicalOperator> FilterPullup::GeneratePullupFilter(unique_ptr<LogicalOperator> child,
                                                               vector<unique_ptr<Expression>> &expressions) {
	if (expressions.empty()) {
		return child;
	}
	FilterCombiner::DeduplicateFilters(expressions);
	unique_ptr<LogicalFilter> filter = make_uniq<LogicalFilter>();
	for (idx_t i = 0; i < expressions.size(); ++i) {
		filter->expressions.push_back(std::move(expressions[i]));
	}
	expressions.clear();
	filter->children.push_back(std::move(child));
	return std::move(filter);
}

unique_ptr<LogicalOperator> FilterPullup::FinishPullup(unique_ptr<LogicalOperator> op) {
	// unhandled type, first perform filter pushdown in its children
	for (idx_t i = 0; i < op->children.size(); i++) {
		FilterPullup pullup(context);
		op->children[i] = pullup.Rewrite(std::move(op->children[i]));
	}
	// now pull up any existing filters
	if (filters_expr_pullup.empty()) {
		// no filters to pull up
		return op;
	}
	return GeneratePullupFilter(std::move(op), filters_expr_pullup);
}

} // namespace duckdb
