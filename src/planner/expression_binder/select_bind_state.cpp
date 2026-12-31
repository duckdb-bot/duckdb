#include "duckdb/planner/expression_binder/select_bind_state.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/planner/bind_context.hpp"
#include "duckdb/planner/query_node/bound_select_node.hpp"

namespace duckdb {

static bool ContainsCase(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::CASE) {
		return true;
	}
	for (auto &child : expr.Children()) {
		if (ContainsCase(child)) {
			return true;
		}
	}
	return false;
}

static void NormalizeCaseGroupKey(ParsedExpression &expr) {
	for (auto &child : expr.ChildrenMutable()) {
		NormalizeCaseGroupKey(*child);
	}
	if (expr.GetExpressionClass() == ExpressionClass::CASE) {
		expr.Cast<CaseExpression>().ConvertToSearched();
	}
}

unique_ptr<ParsedExpression> SelectBindState::SearchedCaseGroupKey(const ParsedExpression &expr) {
	if (!ContainsCase(expr)) {
		return nullptr;
	}
	auto key = expr.Copy();
	NormalizeCaseGroupKey(*key);
	return key;
}

void SelectBindState::RegisterCaseGroup(const ParsedExpression &parsed, const Expression &bound,
                                        ProjectionIndex index) {
	if (bound.HasSubquery() || bound.IsVolatile()) {
		return;
	}
	auto key = SearchedCaseGroupKey(parsed);
	if (key && searched_case_groups.emplace(*key, index).second) {
		unbound_groups.push_back(std::move(key));
	}
}

unique_ptr<ParsedExpression> SelectBindState::BindAlias(idx_t index) {
	if (volatile_expressions.find(index) != volatile_expressions.end()) {
		throw BinderException("Alias %s referenced - but the expression has side "
		                      "effects. This is not yet supported.",
		                      original_expressions[index]->GetAlias());
	}
	referenced_aliases.insert(index);
	return original_expressions[index]->Copy();
}

void SelectBindState::SetExpressionIsVolatile(idx_t index) {
	// check if this expression has been referenced before
	if (referenced_aliases.find(index) != referenced_aliases.end()) {
		throw BinderException("Alias %s referenced - but the expression has side "
		                      "effects. This is not yet supported.",
		                      original_expressions[index]->GetAlias());
	}
	volatile_expressions.insert(index);
}

void SelectBindState::SetExpressionHasSubquery(idx_t index) {
	subquery_expressions.insert(index);
}

bool SelectBindState::AliasHasSubquery(idx_t index) const {
	return subquery_expressions.find(index) != subquery_expressions.end();
}

void SelectBindState::AddExpandedColumn(idx_t expand_count) {
	if (expanded_column_indices.empty()) {
		expanded_column_indices.emplace_back(0);
	}
	expanded_column_indices.push_back(ProjectionIndex(expanded_column_indices.back() + expand_count));
}

void SelectBindState::AddRegularColumn() {
	AddExpandedColumn(1);
}

ProjectionIndex SelectBindState::GetFinalIndex(idx_t index) const {
	if (index >= expanded_column_indices.size()) {
		return ProjectionIndex(index);
	}
	return expanded_column_indices[index];
}

bool SelectBindState::RegisterMemberGroup(BindContext &bind_context, const ParsedExpression &group,
                                          ProjectionIndex index) {
	auto key = bind_context.NormalizeMember(group);
	if (!key || !member_groups.emplace(*key, index).second) {
		return false;
	}
	unbound_groups.push_back(std::move(key));
	return true;
}

static void EraseMembers(BindContext &bind_context, const ParsedExpression &expr,
                         parsed_expression_map_t<ProjectionIndex> &member_groups) {
	auto key = bind_context.NormalizeMember(expr);
	if (key) {
		member_groups.erase(*key);
	}
	for (auto &child : expr.Children()) {
		EraseMembers(bind_context, child, member_groups);
	}
}

void SelectBindState::RegisterMemberGroups(BindContext &bind_context, const GroupByNode &parsed,
                                           const BoundGroupByNode &bound) {
	vector<idx_t> other_groups;
	for (idx_t i = 0; i < parsed.group_expressions.size(); i++) {
		if (!RegisterMemberGroup(bind_context, *parsed.group_expressions[i], ProjectionIndex(i)) &&
		    (parsed.grouping_sets.size() > 1 || bound.group_expressions[i]->IsVolatile())) {
			other_groups.push_back(i);
		}
	}
	// the value of these groups can differ from one that is computed from the groups of the members they read
	for (auto &i : other_groups) {
		EraseMembers(bind_context, *parsed.group_expressions[i], member_groups);
	}
}

void SelectBindState::RegisterMemberProjection(BindContext &bind_context, const ParsedExpression &expr, idx_t index) {
	auto key = bind_context.NormalizeMember(expr);
	if (!key) {
		return;
	}
	auto entry = member_projections[bind_context].emplace(*key, index);
	if (entry.second) {
		member_projection_keys.push_back(std::move(key));
	} else if (entry.first->second != index) {
		// the same member is in more than one column
		entry.first->second = DConstants::INVALID_INDEX;
	}
}

} // namespace duckdb
