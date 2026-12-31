#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"

namespace duckdb {

using Filter = FilterPushdown::Filter;

//! Whether a constant stands behind a volatile predicate, whose evaluation stripping the tree would drop
static bool HasConstantBehindVolatile(const vector<unique_ptr<Expression>> &expressions) {
	bool volatile_seen = false;
	for (auto &expr : expressions) {
		if (expr->IsVolatile()) {
			volatile_seen = true;
		} else if (volatile_seen && expr->IsFoldable()) {
			return true;
		}
	}
	return false;
}

//! Whether one more combination of the generated filters, in their order, shows that they are unsatisfiable. The
//! combiner infers from a filter what it holds at that moment, so this order can show a contradiction that the
//! first one did not, as it does for an operator below that combines the filters as they arrive.
static bool AreUnsatisfiableWhenCombinedAgain(Optimizer &optimizer, const vector<unique_ptr<Filter>> &filters) {
	FilterCombiner combiner(optimizer);
	for (auto &f : filters) {
		if (combiner.AddFilter(f->filter->Copy()) == FilterResult::UNSATISFIABLE) {
			return true;
		}
	}
	return false;
}

//! Adds a generated filter to a list, a BETWEEN as its two comparisons, from which the combiner carries a bound on
static void AddGeneratedFilter(vector<unique_ptr<Expression>> &filters, unique_ptr<Expression> filter) {
	if (filter->GetExpressionType() != ExpressionType::COMPARE_BETWEEN) {
		filters.push_back(std::move(filter));
		return;
	}
	auto &between = filter->Cast<BoundFunctionExpression>();
	auto &input = BoundBetweenExpression::Input(between);
	filters.push_back(BoundComparisonExpression::Create(BoundBetweenExpression::LowerComparisonType(between),
	                                                    input.Copy(),
	                                                    BoundBetweenExpression::LowerBound(between).Copy()));
	filters.push_back(BoundComparisonExpression::Create(BoundBetweenExpression::UpperComparisonType(between),
	                                                    input.Copy(),
	                                                    BoundBetweenExpression::UpperBound(between).Copy()));
}

//! Whether the first count predicates are shown to contradict each other on their own. One combination carries a
//! bound across few comparisons of two columns, so the generated filters are combined again until they repeat, at
//! most once more than there are predicates.
static bool AreContradictory(Optimizer &optimizer, const vector<unique_ptr<Expression>> &expressions, idx_t count) {
	vector<unique_ptr<Expression>> conjuncts;
	for (idx_t i = 0; i < count; i++) {
		conjuncts.push_back(expressions[i]->Copy());
	}
	// a chain of comparisons that the combiner can follow has no more links than there are predicates
	for (idx_t round = 0; round <= count; round++) {
		FilterCombiner combiner(optimizer);
		for (auto &conjunct : conjuncts) {
			if (combiner.AddConjuncts(conjunct->Copy()) == FilterResult::UNSATISFIABLE) {
				return true;
			}
		}
		vector<unique_ptr<Expression>> generated;
		combiner.GenerateFilters(
		    [&](unique_ptr<Expression> filter) { AddGeneratedFilter(generated, std::move(filter)); });
		if (Expression::ListEquals(generated, conjuncts)) {
			break;
		}
		conjuncts = std::move(generated);
	}
	return false;
}

unique_ptr<LogicalOperator> FilterPushdown::PushdownFilter(unique_ptr<LogicalOperator> op) {
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_FILTER);
	auto &filter = op->Cast<LogicalFilter>();
	if (filter.HasProjectionMap()) {
		if (!filter.expressions.empty()) {
			return FinishPushdown(std::move(op));
		}
		vector<unique_ptr<Expression>> remain_expressions;
		for (idx_t i = 0; i < filters.size(); i++) {
			if (!filters[i]->filter->CanThrow() && !filters[i]->filter->IsVolatile()) {
				continue;
			}
			remain_expressions.push_back(std::move(filters[i]->filter));
			filters.erase_at(i--);
		}
		// Preserve the output layout and the evaluation boundary of unsafe predicates.
		RewriteChild(*op, 0);
		return AddLogicalFilter(std::move(op), std::move(remain_expressions));
	}
	if (HasConstantBehindVolatile(filter.expressions)) {
		// the constant may empty the result only after the volatile predicate in front of it was evaluated
		return FinishPushdown(std::move(op));
	}
	// Rows may reach the first volatile predicate of this filter unless the predicates in front of it are shown to
	// contradict each other. It then runs before the predicates behind it, or the filters from above, empty the
	// result, so the filter stays. Copies of its predicates and of the filters from above put both back as received.
	idx_t first_volatile = filter.expressions.size();
	for (idx_t i = 0; i < filter.expressions.size(); i++) {
		if (filter.expressions[i]->IsVolatile()) {
			first_volatile = i;
			break;
		}
	}
	const bool has_volatile = first_volatile < filter.expressions.size();
	vector<unique_ptr<Expression>> received_expressions;
	vector<unique_ptr<Expression>> filters_from_above;
	if (has_volatile) {
		for (auto &expression : filter.expressions) {
			received_expressions.push_back(expression->Copy());
		}
		for (auto &f : filters) {
			filters_from_above.push_back(f->filter->Copy());
		}
	}
	auto may_reach_volatile = [&]() {
		return has_volatile && !AreContradictory(optimizer, received_expressions, first_volatile);
	};
	auto keep_filter = [&]() {
		filter.expressions = std::move(received_expressions);
		filters.clear();
		for (auto &expression : filters_from_above) {
			auto f = make_uniq<Filter>();
			f->filter = std::move(expression);
			f->ExtractBindings();
			filters.push_back(std::move(f));
		}
		return FinishPushdown(std::move(op));
	};
	// filter: gather the filters and remove the filter from the set of operations
	for (auto &expression : filter.expressions) {
		if (AddFilter(std::move(expression)) == FilterResult::UNSATISFIABLE) {
			if (may_reach_volatile()) {
				return keep_filter();
			}
			// filter statically evaluates to false, strip tree
			return make_uniq<LogicalEmptyResult>(std::move(op));
		}
	}
	GenerateFilters();
	if (has_volatile && AreUnsatisfiableWhenCombinedAgain(optimizer, filters) && may_reach_volatile()) {
		// the next combination of these filters would strip the tree with the volatile predicate in it
		return keep_filter();
	}
	return Rewrite(std::move(filter.children[0]));
}

} // namespace duckdb
