#include "duckdb/optimizer/filter_pushdown.hpp"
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

//! Whether a predicate of the filter or of the filters above it is volatile or can throw
static bool HasEffect(const vector<unique_ptr<Expression>> &expressions, const vector<unique_ptr<Filter>> &filters) {
	for (auto &expr : expressions) {
		if (expr->IsVolatile() || expr->CanThrow()) {
			return true;
		}
	}
	for (auto &filter : filters) {
		if (filter->filter->IsVolatile() || filter->filter->CanThrow()) {
			return true;
		}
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
	// filter: gather the filters and remove the filter from the set of operations
	vector<unique_ptr<Filter>> filters_from_above;
	if (HasEffect(filter.expressions, filters)) {
		// this filter is evaluated before the filters from above, so its expressions are added in front of theirs
		filters_from_above = std::move(filters);
		filters.clear();
	}
	for (auto &expression : filter.expressions) {
		if (AddFilter(std::move(expression)) == FilterResult::UNSATISFIABLE) {
			// filter statically evaluates to false, strip tree
			return make_uniq<LogicalEmptyResult>(std::move(op));
		}
	}
	for (auto &filter_from_above : filters_from_above) {
		if (combiner.AddFilter(std::move(filter_from_above->filter)) == FilterResult::UNSATISFIABLE) {
			return make_uniq<LogicalEmptyResult>(std::move(op));
		}
	}
	GenerateFilters();
	return Rewrite(std::move(filter.children[0]));
}

} // namespace duckdb
