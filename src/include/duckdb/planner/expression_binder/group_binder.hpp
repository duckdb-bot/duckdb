//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/group_binder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb {
class BoundSelectNode;
class GroupByNode;
class ConstantExpression;
class ColumnRefExpression;
struct SelectBindState;

//! The GROUP binder is responsible for binding expressions in the GROUP BY clause
class GroupBinder : public ExpressionBinder {
public:
	GroupBinder(Binder &binder, ClientContext &context, BoundSelectNode &node, SelectBindState &bind_state);

public:
	//! Swaps a GROUP BY term that refers to a select list entry with that entry. Returns the earlier group that
	//! already took over the same select list entry, if any
	static ProjectionIndex ReplaceSelectRef(SelectNode &node, SelectBindState &bind_state, ProjectionIndex index,
	                                        unique_ptr<ParsedExpression> &expr_ptr);
	//! Returns the earlier group that has the same expression as the group at the given index, if any
	static ProjectionIndex FindDuplicateGroup(SelectBindState &bind_state, ProjectionIndex index,
	                                          const ParsedExpression &expr);
	//! Removes the group at the given index and points everything that referred to it at the earlier group
	static void FoldDuplicateGroup(GroupByNode &groups, SelectBindState &bind_state, ProjectionIndex index,
	                               ProjectionIndex earlier);
	//! Sets the index of the group whose expression is bound next
	void SetBoundGroup(idx_t group_index);

protected:
	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) override;
	BindResult BindUnnest(const FunctionExpression &function, idx_t depth, bool root_expression) override;
	void ThrowIfUnnestInLambda(const ColumnBinding &column_binding) override;

	string UnsupportedAggregateMessage() override;

	bool TryResolveAliasReference(const ColumnRefExpression &colref, idx_t depth, bool root_expression,
	                              BindResult &result) override;

private:
	//! Whether the name is a SQL value function in a select item that became the group being bound and has this alias
	bool ReadsValueFunctionOfOwnAlias(const ColumnRefExpression &colref, idx_t alias_index);

private:
	BoundSelectNode &node;
	SelectBindState &bind_state;
	idx_t unnest_level = 0;
	//! The index of the group whose expression is being bound
	idx_t bound_group = 0;
};

} // namespace duckdb
