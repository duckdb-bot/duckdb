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
	//! Whether two qualified group terms that are equal as written are shown to read other keys. They are when names
	//! that differ in case are keys of a VARIANT, a JSON or a MAP value with plain VARCHAR keys, and when all else
	//! that they spell in another way is a column of a binding or a member of a STRUCT or UNION type
	static bool ReadsOtherKeys(Binder &binder, const ParsedExpression &earlier, const ParsedExpression &expr);
	//! Removes the group at the given index and points everything that referred to it at the earlier group
	static void FoldDuplicateGroup(GroupByNode &groups, SelectBindState &bind_state, ProjectionIndex index,
	                               ProjectionIndex earlier);

protected:
	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) override;
	BindResult BindUnnest(const FunctionExpression &function, idx_t depth, bool root_expression) override;
	void ThrowIfUnnestInLambda(const ColumnBinding &column_binding) override;

	string UnsupportedAggregateMessage() override;

	bool TryResolveAliasReference(const ColumnRefExpression &colref, idx_t depth, bool root_expression,
	                              BindResult &result) override;

private:
	BoundSelectNode &node;
	SelectBindState &bind_state;
	idx_t unnest_level = 0;
};

} // namespace duckdb
