//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/select_bind_state.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/planner/bound_query_node.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/group_by_node.hpp"

namespace duckdb {
class BindContext;
class BoundGroupByNode;

//! Bind state during a SelectNode
struct SelectBindState {
	// Mapping of (alias -> index) and a mapping of (Expression -> index) for the SELECT list
	identifier_map_t<idx_t> alias_map;
	parsed_expression_map_t<idx_t> projection_map;
	//! Projections that are a member of a column, spelled as in the types of the query that they belong to.
	//! Exact keys take precedence.
	reference_map_t<BindContext, parsed_expression_map_t<idx_t>> member_projections;
	//! The original unparsed expressions. This is exported after binding, because the binding might change the
	//! expressions (e.g. when a * clause is present)
	vector<unique_ptr<ParsedExpression>> original_expressions;
	vector<unique_ptr<ParsedExpression>> unbound_groups;
	parsed_expression_map_t<ProjectionIndex> group_map;
	//! Searched forms of repeatable groups containing CASE. Exact group keys take precedence.
	parsed_expression_map_t<ProjectionIndex> searched_case_groups;
	//! Groups that are a member of a column, spelled as in the type. Exact group keys take precedence.
	parsed_expression_map_t<ProjectionIndex> member_groups;
	identifier_map_t<ProjectionIndex> group_alias_map;
	//! Whether any group is an expression other than a plain column reference
	bool has_compound_groups = false;
	unordered_map<ProjectionIndex, ProjectionIndex> collated_groups;
	//! The select list entries that a GROUP BY term has taken over (select list index -> group index)
	unordered_map<idx_t, ProjectionIndex> used_group_aliases;

public:
	void RegisterCaseGroup(const ParsedExpression &parsed, const Expression &bound, ProjectionIndex index);
	static unique_ptr<ParsedExpression> SearchedCaseGroupKey(const ParsedExpression &expr);
	void RegisterMemberGroups(BindContext &bind_context, const GroupByNode &parsed, const BoundGroupByNode &bound);
	//! Adds a group to member_groups. Returns false if it is not a member of a column or is there already.
	bool RegisterMemberGroup(BindContext &bind_context, const ParsedExpression &group, ProjectionIndex index);
	//! Adds an expression to member_projections if it is a member of a column
	void RegisterMemberProjection(BindContext &bind_context, const ParsedExpression &expr, idx_t index);

	unique_ptr<ParsedExpression> BindAlias(idx_t index);

	void SetExpressionIsVolatile(idx_t index);
	void SetExpressionHasSubquery(idx_t index);

	bool AliasHasSubquery(idx_t index) const;

	void AddExpandedColumn(idx_t expand_count);
	void AddRegularColumn();
	ProjectionIndex GetFinalIndex(idx_t index) const;

private:
	//! The keys of member_projections
	vector<unique_ptr<ParsedExpression>> member_projection_keys;
	//! The set of referenced aliases
	unordered_set<idx_t> referenced_aliases;
	//! The set of expressions that is volatile
	unordered_set<idx_t> volatile_expressions;
	//! The set of expressions that contains a subquery
	unordered_set<idx_t> subquery_expressions;
	//! Column indices after expansion of Expanded expressions (e.g. UNNEST(STRUCT) clauses)
	vector<ProjectionIndex> expanded_column_indices;
};

} // namespace duckdb
