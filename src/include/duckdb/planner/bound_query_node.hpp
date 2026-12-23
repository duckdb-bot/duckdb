//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/bound_query_node.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/parser/query_node.hpp"

namespace duckdb {

//! Bound equivalent of QueryNode
class BoundQueryNode {
public:
	virtual ~BoundQueryNode() = default;

	//! The result modifiers that should be applied to this query node
	vector<unique_ptr<BoundResultModifier>> modifiers;

	//! The names returned by this QueryNode.
	vector<Identifier> names;
	//! The types returned by this QueryNode.
	vector<LogicalType> types;

public:
	virtual TableIndex GetRootIndex() = 0;
	//! Whether the plan has a LIMIT BY, which adds a row number behind the columns of the result
	bool HasLimitBy() const {
		for (auto &modifier : modifiers) {
			if (modifier->type == ResultModifierType::LIMIT_BY_MODIFIER) {
				return true;
			}
		}
		return false;
	}
};

} // namespace duckdb
