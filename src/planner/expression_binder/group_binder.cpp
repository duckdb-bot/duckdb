#include "duckdb/planner/expression_binder/group_binder.hpp"

#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression_binder/select_bind_state.hpp"
#include "duckdb/planner/query_node/bound_select_node.hpp"
#include "duckdb/common/to_string.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

GroupBinder::GroupBinder(Binder &binder, ClientContext &context, BoundSelectNode &node, SelectBindState &bind_state)
    : ExpressionBinder(binder, context), node(node), bind_state(bind_state) {
}

BindResult GroupBinder::BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::DEFAULT:
		return BindUnsupportedExpression(expr, depth, "GROUP BY clause cannot contain DEFAULT clause");
	case ExpressionClass::WINDOW:
		return BindUnsupportedExpression(expr, depth, "GROUP BY clause cannot contain window functions!");
	default:
		return ExpressionBinder::BindExpression(expr, depth, root_expression);
	}
}

string GroupBinder::UnsupportedAggregateMessage() {
	return "GROUP BY clause cannot contain aggregates!";
}

void GroupBinder::ThrowIfUnnestInLambda(const ColumnBinding &column_binding) {
	for (auto &node_pair : node.unnests.GroupBy()) {
		auto &unnest_node = node_pair.second;
		if (unnest_node.index == column_binding.table_index &&
		    column_binding.column_index < unnest_node.expressions.size()) {
			throw BinderException("UNNEST in lambda expressions is not supported");
		}
	}
}

ProjectionIndex GroupBinder::ReplaceSelectRef(SelectNode &node, SelectBindState &bind_state,
                                              ProjectionIndex group_index, unique_ptr<ParsedExpression> &expr_ptr) {
	auto &expr = *expr_ptr;
	idx_t select_list_idx;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		// root is a column - check if it refers to an alias in the select list
		auto &colref = expr.Cast<ColumnRefExpression>();
		if (!IsPotentialAlias(colref)) {
			return ProjectionIndex();
		}
		auto &alias_name = colref.GetColumnName();
		auto entry = bind_state.alias_map.find(alias_name);
		if (entry == bind_state.alias_map.end()) {
			// no matching alias found
			return ProjectionIndex();
		}
		select_list_idx = entry->second;
		bind_state.group_alias_map[alias_name] = group_index;
		break;
	}
	case ExpressionClass::CONSTANT: {
		// root is a constant
		auto &constant = expr.Cast<ConstantExpression>();
		int64_t index;
		if (!constant.GetLiteral().TryGetInt64(index)) {
			// non-integral expression, we just leave the constant here.
			return ProjectionIndex();
		}
		// INTEGER constant: we use the integer as an index into the select list (e.g. GROUP BY 1)
		select_list_idx = (idx_t)index - 1;
		break;
	}
	case ExpressionClass::PARAMETER:
		throw ParameterNotAllowedException("Parameter not supported in GROUP BY clause");
	default:
		return ProjectionIndex();
	}
	// this group entry directly refers to a select list expression
	// we need to switch them around - the select list expression needs to become a group
	// it will then instead refer to the group entry

	// check if we already have a reference to this group
	auto &used_aliases = bind_state.used_group_aliases;
	auto used_entry = used_aliases.find(select_list_idx);
	if (used_entry != used_aliases.end()) {
		// the select list entry has already been bound to before!
		// this happens if we group on the same entry twice, e.g. GROUP BY k, 1 or GROUP BY 1, k
		// the second grouping has no effect, and the caller folds it into the group that took over the entry
		return used_entry->second;
	}
	if (select_list_idx >= node.select_list.size()) {
		throw BinderException("GROUP BY term out of range - should be between 1 and %d", (int)node.select_list.size());
	}
	// move the expression that this refers to into the group expression
	expr_ptr = std::move(node.select_list[select_list_idx]);
	// now replace the original expression in the select list with a reference to this group
	// the reference is resolved by the position of the select list entry (BaseSelectBinder::BindGroupReference),
	// never by the name of this placeholder, which could collide with an alias or a column of the query
	node.select_list[select_list_idx] = make_uniq<ColumnRefExpression>(Identifier(to_string(select_list_idx)));
	// remember which group took over the select list entry
	used_aliases[select_list_idx] = group_index;
	return ProjectionIndex();
}

static bool HoldsSelectListEntry(SelectBindState &bind_state, ProjectionIndex group_index) {
	for (auto &entry : bind_state.used_group_aliases) {
		if (entry.second == group_index) {
			return true;
		}
	}
	return false;
}

ProjectionIndex GroupBinder::FindDuplicateGroup(SelectBindState &bind_state, ProjectionIndex group_index,
                                                const ParsedExpression &expr) {
	auto entry = bind_state.group_map.find(expr);
	if (entry == bind_state.group_map.end()) {
		return ProjectionIndex();
	}
	auto earlier = entry->second;
	if (HoldsSelectListEntry(bind_state, group_index) && HoldsSelectListEntry(bind_state, earlier)) {
		// two select list entries are two columns of the result, also when they have the same expression
		return ProjectionIndex();
	}
	return earlier;
}

//! The name that a field read takes, if it is a string constant
static bool TryGetFieldName(const ParsedExpression &key, string &name) {
	if (key.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto value = key.Cast<ConstantExpression>().GetLiteral().ToValue();
	if (value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) {
		return false;
	}
	name = StringValue::Get(value);
	return true;
}

//! The type of a qualified expression that is a column of a binding or a field of one, and INVALID otherwise
static LogicalType FieldBaseType(Binder &binder, const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		LogicalType column_type;
		if (!binder.bind_context.TryGetColumnType(expr.Cast<ColumnRefExpression>(), column_type)) {
			return LogicalType::INVALID;
		}
		return column_type;
	}
	if (expr.GetExpressionType() != ExpressionType::STRUCT_EXTRACT) {
		return LogicalType::INVALID;
	}
	auto &children = expr.Cast<OperatorExpression>().GetChildren();
	string name;
	if (children.size() != 2 || !TryGetFieldName(*children[1], name)) {
		return LogicalType::INVALID;
	}
	auto type = FieldBaseType(binder, *children[0]);
	switch (type.id()) {
	case LogicalTypeId::STRUCT:
		for (auto &member : StructType::GetChildTypes(type)) {
			if (member.first == name) {
				return member.second;
			}
		}
		return LogicalType::INVALID;
	case LogicalTypeId::UNION:
		for (idx_t i = 0; i < UnionType::GetMemberCount(type); i++) {
			if (UnionType::GetMemberName(type, i) == name) {
				return UnionType::GetMemberType(type, i);
			}
		}
		return LogicalType::INVALID;
	case LogicalTypeId::MAP:
		return MapType::ValueType(type);
	case LogicalTypeId::VARIANT:
		return type;
	default:
		return type.IsJSONType() ? type : LogicalType::INVALID;
	}
}

//! Whether the case of a name that is read from a value of this type is data
static bool HasKeysWithCase(const LogicalType &type) {
	if (type.id() == LogicalTypeId::VARIANT || type.IsJSONType()) {
		return true;
	}
	if (type.id() != LogicalTypeId::MAP) {
		return false;
	}
	// a name is converted to a key of another type or of an alias such as JSON, and compared under a collation
	auto &key_type = MapType::KeyType(type);
	return key_type == LogicalType::VARCHAR && StringType::GetCollation(key_type).empty();
}

//! Whether a name that is read from a value of this type is a member name, which compares without case
static bool HasMembers(const LogicalType &type) {
	return type.id() == LogicalTypeId::STRUCT || type.id() == LogicalTypeId::UNION;
}

//! How two qualified group terms that are equal as written differ
struct FieldReadDifference {
	//! A name that differs in case is read from a value whose keys have case
	bool other_keys = false;
	//! Another difference, which is not known to leave the term as it is
	bool unknown = false;
};

static void CompareFieldReads(Binder &binder, const ParsedExpression &earlier, const ParsedExpression &expr,
                              FieldReadDifference &difference) {
	if (earlier.ToString() == expr.ToString()) {
		// spelled alike, which says more than equality, as names compare without case
		return;
	}
	if (earlier.GetExpressionClass() != expr.GetExpressionClass() ||
	    earlier.GetExpressionType() != expr.GetExpressionType() ||
	    earlier.GetExpressionClass() == ExpressionClass::LAMBDA) {
		// a name in a lambda can be a parameter, which the types of the columns say nothing about
		difference.unknown = true;
		return;
	}
	if (earlier.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		// two spellings of one column of a binding read the same value
		LogicalType type;
		if (!earlier.Equals(expr) || !binder.bind_context.TryGetColumnType(earlier.Cast<ColumnRefExpression>(), type) ||
		    !binder.bind_context.TryGetColumnType(expr.Cast<ColumnRefExpression>(), type)) {
			difference.unknown = true;
		}
		return;
	}
	if (earlier.GetExpressionType() == ExpressionType::STRUCT_EXTRACT) {
		auto &earlier_children = earlier.Cast<OperatorExpression>().GetChildren();
		auto &children = expr.Cast<OperatorExpression>().GetChildren();
		string earlier_name;
		string name;
		if (earlier_children.size() != 2 || children.size() != 2 ||
		    !TryGetFieldName(*earlier_children[1], earlier_name) || !TryGetFieldName(*children[1], name) ||
		    !StringUtil::CIEquals(earlier_name, name)) {
			difference.unknown = true;
			return;
		}
		CompareFieldReads(binder, *earlier_children[0], *children[0], difference);
		if (earlier_name == name) {
			return;
		}
		auto earlier_type = FieldBaseType(binder, *earlier_children[0]);
		auto type = FieldBaseType(binder, *children[0]);
		if (HasKeysWithCase(earlier_type) && HasKeysWithCase(type)) {
			difference.other_keys = true;
		} else if (!HasMembers(earlier_type) || !HasMembers(type)) {
			difference.unknown = true;
		}
		return;
	}
	vector<reference<const ParsedExpression>> earlier_children;
	vector<reference<const ParsedExpression>> children;
	ParsedExpressionIterator::EnumerateChildren(
	    earlier, [&](const ParsedExpression &child) { earlier_children.push_back(child); });
	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](const ParsedExpression &child) { children.push_back(child); });
	if (earlier_children.size() != children.size()) {
		difference.unknown = true;
		return;
	}
	// what the node itself spells in another way is not known, such as an argument name or the query of a subquery
	auto with_earlier_children = expr.Copy();
	idx_t child_idx = 0;
	ParsedExpressionIterator::EnumerateChildren(*with_earlier_children, [&](unique_ptr<ParsedExpression> &child) {
		child = earlier_children[child_idx++].get().Copy();
	});
	if (with_earlier_children->ToString() != earlier.ToString()) {
		difference.unknown = true;
		return;
	}
	for (idx_t i = 0; i < children.size(); i++) {
		CompareFieldReads(binder, earlier_children[i].get(), children[i].get(), difference);
	}
}

bool GroupBinder::ReadsOtherKeys(Binder &binder, const ParsedExpression &earlier, const ParsedExpression &expr) {
	FieldReadDifference difference;
	CompareFieldReads(binder, earlier, expr, difference);
	// the later term is only kept when all that it spells in another way is known
	return difference.other_keys && !difference.unknown;
}

void GroupBinder::FoldDuplicateGroup(GroupByNode &groups, SelectBindState &bind_state, ProjectionIndex group_index,
                                     ProjectionIndex earlier) {
	groups.group_expressions.erase_at(group_index.GetIndex());
	for (auto &grouping_set : groups.grouping_sets) {
		GroupingSet new_set;
		for (auto &entry : grouping_set) {
			if (entry < group_index) {
				new_set.insert(entry);
			} else if (entry == group_index) {
				new_set.insert(earlier);
			} else {
				new_set.insert(ProjectionIndex(entry.GetIndex() - 1));
			}
		}
		grouping_set = std::move(new_set);
	}
	// an alias or a select list entry that refers to the removed group refers to the earlier group
	for (auto &entry : bind_state.group_alias_map) {
		if (entry.second == group_index) {
			entry.second = earlier;
		}
	}
	for (auto &entry : bind_state.used_group_aliases) {
		if (entry.second == group_index) {
			entry.second = earlier;
		}
	}
}

bool GroupBinder::TryResolveAliasReference(const ColumnRefExpression &colref, idx_t depth, bool root_expression,
                                           BindResult &result) {
	// try to resolve alias references in GROUP
	// failed to bind the column and the node is the root expression with depth = 0
	// check if refers to an alias in the select clause

	auto &alias_name = colref.GetColumnName();
	auto entry = bind_state.alias_map.find(alias_name);
	if (entry == bind_state.alias_map.end()) {
		// no matching alias found
		return false;
	}
	result = BindResult(BinderException(
	    colref, "Alias with name %s exists, but aliases cannot be used as part of an expression in the GROUP BY",
	    alias_name));
	return true;
}

} // namespace duckdb
