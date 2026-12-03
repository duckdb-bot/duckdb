#include "duckdb/planner/expression_binder.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

idx_t ExpressionBinder::ScopeCount() const {
	return binder.GetEnclosingScopes().size() + 1;
}

ExpressionBinder &ExpressionBinder::ScopeAt(idx_t depth) {
	D_ASSERT(depth < ScopeCount());
	if (depth == 0) {
		return *this;
	}
	// the enclosing scopes are stored outermost first, so the index is counted from the back
	auto &enclosing = binder.GetEnclosingScopes();
	return enclosing[enclosing.size() - depth];
}

static QueryLocation ExtractLocation(const unordered_map<string, string> &info) {
	auto pos_entry = info.find("position");
	if (pos_entry == info.end()) {
		return QueryLocation();
	}
	uint64_t start;
	if (!TryCast::Operation<string_t, uint64_t>(string_t(pos_entry->second), start)) {
		return QueryLocation();
	}
	uint64_t length = 0;
	auto location_entry = info.find("location");
	if (location_entry != info.end()) {
		// value is formatted as "[start,length]"
		auto comma = location_entry->second.find(',');
		if (comma != string::npos) {
			auto len_str = location_entry->second.substr(comma + 1);
			if (!len_str.empty() && len_str.back() == ']') {
				len_str.pop_back();
			}
			TryCast::Operation<string_t, uint64_t>(string_t(len_str), length);
		}
	}
	return QueryLocation(start, length);
}

static bool CombineMissingColumns(ErrorData &current, ErrorData new_error) {
	auto &current_info = current.ExtraInfo();
	auto &new_info = new_error.ExtraInfo();
	auto current_entry = current_info.find("error_subtype");
	auto new_entry = new_info.find("error_subtype");
	if (current_entry == current_info.end() || new_entry == new_info.end()) {
		// no subtype info in either expression
		return false;
	}
	if (current_entry->second != "COLUMN_NOT_FOUND" || new_entry->second != "COLUMN_NOT_FOUND") {
		// either info is not a `COLUMN_NOT_FOUND`
		return false;
	}
	current_entry = current_info.find("name");
	new_entry = new_info.find("name");
	if (current_entry == current_info.end() || new_entry == new_info.end()) {
		// no candidate info in either column
		return false;
	}
	if (current_entry->second != new_entry->second) {
		// error does not concern the same name/column
		return false;
	}
	auto column_name = current_entry->second;
	current_entry = current_info.find("candidates");
	new_entry = new_info.find("candidates");
	if (current_entry == current_info.end()) {
		// no current candidates - use new candidates
		current = std::move(new_error);
		return true;
	}
	if (new_entry == new_info.end()) {
		// no new candidates - use current candidates
		return true;
	}
	// both errors have candidates - combine the candidates
	auto current_candidates = StringUtil::Split(current_entry->second, ",");
	auto new_candidates = StringUtil::Split(new_entry->second, ",");
	current_candidates.insert(current_candidates.end(), new_candidates.begin(), new_candidates.end());

	// run the similarity ranking on both sets of candidates
	unordered_set<string> candidates;
	vector<pair<string, double>> scores;
	for (auto &candidate : current_candidates) {
		// split by "." since the candidates might be in the form "table.column"
		auto column_splits = StringUtil::Split(candidate, ".");
		if (column_splits.empty()) {
			continue;
		}
		auto &candidate_column = column_splits.back();
		auto entry = candidates.find(candidate);
		if (entry != candidates.end()) {
			// already found
			continue;
		}
		auto score = StringUtil::SimilarityRating(candidate_column, column_name);
		candidates.insert(candidate);
		scores.emplace_back(std::move(candidate), score);
	}
	// get a new top-n
	auto top_candidates = StringUtil::TopNStrings(scores);
	// get query location (prefer the current error's location, fall back to the new error's)
	auto location = ExtractLocation(current_info);
	if (!location.IsValid()) {
		location = ExtractLocation(new_info);
	}
	QueryErrorContext context(location);
	// generate a new (combined) error
	current = BinderException::ColumnNotFound(Identifier(column_name), StringsToIdentifiers(top_candidates), context);
	return true;
}

void ExpressionBinder::CombineErrors(ErrorData &current, ErrorData new_error) {
	// try to combine missing column exceptions in order to pick the most relevant one
	if (CombineMissingColumns(current, new_error)) {
		// keep the old info
		return;
	}

	// override the error with the new one
	// FIXME: the outermost scope searched always wins here, which can bury a more specific error from
	// the scope the reference was actually written in - e.g. HAVING's "must appear in the GROUP BY
	// clause" is replaced by an enclosing scope's "table not found". Preserving the innermost error
	// unless the outer one is strictly more specific would read better, but it changes many existing
	// error messages, so it is left as is here.
	current = std::move(new_error);
}

ColumnResolution ExpressionBinder::ResolveColumn(ColumnRefExpression &colref, idx_t start) {
	ColumnResolution result;
	for (idx_t depth = start; depth < ScopeCount(); depth++) {
		auto &scope = ScopeAt(depth);
		if (scope.ClaimsAlias(colref)) {
			// the scope has a select-list alias of this name: it owns the reference even though
			// qualification cannot produce a replacement for it
			result.found = true;
			result.depth = depth;
			return result;
		}
		auto qualifier = scope.CreateColumnQualifier();
		ErrorData error;
		auto qualified = qualifier->QualifyColumnName(colref, error);
		if (qualified) {
			result.found = true;
			result.depth = depth;
			result.qualified = std::move(qualified);
			return result;
		}
		if (scope.MatchesGroup(colref)) {
			// the name is one of this scope's groups by alias, which qualification cannot see
			result.found = true;
			result.depth = depth;
			return result;
		}
		if (depth == start) {
			result.error = std::move(error);
		} else {
			CombineErrors(result.error, std::move(error));
		}
	}
	return result;
}

//! Collect the column references that decide which scope owns an expression. Subqueries are skipped:
//! they bind in a chain of their own, so a column inside one says nothing about this expression.
//! Lambda parameters are skipped for the same reason: they are bound by the lambda rather than by any
//! scope, so a parameter that happens to share a name with an outer column must not pull the
//! expression out to that scope. The parameter names are read exactly as `ColumnQualifier` reads them,
//! so the resolver sees the same names a real bind would.
static void CollectResolvableColumns(ParsedExpression &expr, vector<identifier_set_t> &lambda_params,
                                     vector<reference<ColumnRefExpression>> &result) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		return;
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		// a lambda parameter is always a bare name, so a qualified reference is a column even when its
		// last component happens to match one - `t.x` inside `lambda x: ...` names the table's column
		if (!col_ref.IsQualified() && LambdaExpression::IsLambdaParameter(lambda_params, col_ref.GetColumnName())) {
			return;
		}
		result.push_back(col_ref);
		return;
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda = expr.Cast<LambdaExpression>();
		string error_message;
		auto parameters = lambda.ExtractColumnRefExpressions(error_message);
		if (!error_message.empty()) {
			// the LHS is not a parameter list, so this is the JSON arrow operator: both sides are
			// ordinary expressions and nothing is bound by the lambda
			CollectResolvableColumns(*lambda.LeftMutable(), lambda_params, result);
			CollectResolvableColumns(*lambda.RightMutable(), lambda_params, result);
			return;
		}
		lambda_params.emplace_back();
		for (auto &parameter : parameters) {
			lambda_params.back().emplace(parameter.get().Cast<ColumnRefExpression>().GetName());
		}
		// only the body can reference anything outside the lambda
		CollectResolvableColumns(*lambda.RightMutable(), lambda_params, result);
		lambda_params.pop_back();
		return;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { CollectResolvableColumns(child, lambda_params, result); });
}

optional_idx ExpressionBinder::ResolveAggregateOwner(FunctionExpression &aggregate, idx_t start) {
	vector<reference<ColumnRefExpression>> columns;
	vector<identifier_set_t> lambda_params;
	for (auto &child : aggregate.GetArgumentsMutable()) {
		CollectResolvableColumns(*child.GetExpressionMutable(), lambda_params, columns);
	}
	if (aggregate.Filter()) {
		CollectResolvableColumns(*aggregate.FilterMutable(), lambda_params, columns);
	}
	if (aggregate.OrderBy()) {
		for (auto &order : aggregate.OrderByMutable()->orders) {
			CollectResolvableColumns(*order.expression, lambda_params, columns);
		}
	}
	return ResolveOwner(columns, start);
}

static bool HasLambdaReference(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::LAMBDA_REF) {
		return true;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || HasLambdaReference(child); });
	return result;
}

//! The names in a group as it is bound, outside of every lambda of the query
struct BoundGroupNames {
	//! The parameters of the lambdas inside the group
	identifier_set_t lambda_params;
	//! The columns that the group reads
	identifier_set_t columns;
};

static void CollectBoundGroupNames(const Expression &expr, BoundGroupNames &names) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
		names.columns.insert(expr.GetAlias());
		return;
	case ExpressionClass::BOUND_LAMBDA: {
		// the iteration over the children leaves the body and the captured columns of a lambda out
		auto &lambda = expr.Cast<BoundLambdaExpression>();
		names.lambda_params.insert(lambda.ParameterNames().begin(), lambda.ParameterNames().end());
		if (lambda.LambdaExpr()) {
			CollectBoundGroupNames(*lambda.LambdaExpr(), names);
		}
		for (auto &capture : lambda.Captures()) {
			CollectBoundGroupNames(*capture, names);
		}
		return;
	}
	default:
		break;
	}
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { CollectBoundGroupNames(child, names); });
}

//! What an argument that is written as a lambda is. An arrow can also be the JSON operator
enum class LambdaArgument {
	//! A lambda, which declares its parameters for its body
	LAMBDA,
	//! The JSON operator, which reads both of its sides
	JSON_ARROW,
	//! An argument that the group does not have, as a macro can leave one out
	UNUSED
};

//! Tells what an argument is from the group that the expression matched, which had the same argument bound
static LambdaArgument ReadLambdaArgument(const LambdaExpression &lambda,
                                         const vector<reference<const ParsedExpression>> &parameters,
                                         optional_ptr<const BoundGroupNames> group_names) {
	if (lambda.GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD || !group_names) {
		return LambdaArgument::LAMBDA;
	}
	bool is_lambda = true;
	bool is_read = false;
	for (auto &parameter : parameters) {
		auto name = parameter.get().Cast<ColumnRefExpression>().GetName();
		is_lambda = is_lambda && group_names->lambda_params.find(name) != group_names->lambda_params.end();
		is_read = is_read || group_names->columns.find(name) != group_names->columns.end();
	}
	if (is_lambda) {
		return LambdaArgument::LAMBDA;
	}
	return is_read ? LambdaArgument::JSON_ARROW : LambdaArgument::UNUSED;
}

bool ExpressionBinder::ReadsLambdaParameter(ParsedExpression &expr, vector<identifier_set_t> &declared_params,
                                            optional_ptr<const BoundGroupNames> group_names) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		return false;
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		auto &name = col_ref.ColumnNames()[0];
		if (LambdaExpression::IsLambdaParameter(declared_params, name)) {
			return false;
		}
		bool is_parameter = false;
		for (auto &binding : *lambda_bindings) {
			is_parameter = is_parameter || binding.HasMatchingBinding(name);
		}
		if (!is_parameter || !col_ref.IsQualified()) {
			// a bare name is the parameter before it is anything else
			return is_parameter;
		}
		// x.a is a column of a table x when there is one, which the qualification decides
		ErrorData error;
		ColumnQualifier qualifier(binder, lambda_bindings);
		auto qualified = qualifier.QualifyColumnName(col_ref, error);
		return qualified && HasLambdaReference(*qualified);
	}
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		if (!function.IsLambdaFunction()) {
			break;
		}
		for (auto &argument : function.GetArgumentsMutable()) {
			auto &child = *argument.GetExpressionMutable();
			string error_message;
			vector<reference<const ParsedExpression>> parameters;
			if (child.GetExpressionClass() == ExpressionClass::LAMBDA) {
				parameters = child.Cast<LambdaExpression>().ExtractColumnRefExpressions(error_message);
			}
			auto argument_reading = LambdaArgument::JSON_ARROW;
			if (!parameters.empty() && error_message.empty()) {
				argument_reading = ReadLambdaArgument(child.Cast<LambdaExpression>(), parameters, group_names);
			}
			if (argument_reading == LambdaArgument::UNUSED) {
				continue;
			}
			if (argument_reading == LambdaArgument::JSON_ARROW) {
				if (ReadsLambdaParameter(child, declared_params, group_names)) {
					return true;
				}
				continue;
			}
			declared_params.emplace_back();
			for (auto &parameter : parameters) {
				declared_params.back().emplace(parameter.get().Cast<ColumnRefExpression>().GetName());
			}
			auto &body = *child.Cast<LambdaExpression>().RightMutable();
			auto reads_parameter = ReadsLambdaParameter(body, declared_params, group_names);
			declared_params.pop_back();
			if (reads_parameter) {
				return true;
			}
		}
		return false;
	}
	default:
		break;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) {
		result = result || ReadsLambdaParameter(child, declared_params, group_names);
	});
	return result;
}

bool ExpressionBinder::ReadsLambdaParameter(ParsedExpression &expr, optional_ptr<const Expression> bound_group) {
	if (!lambda_bindings) {
		return false;
	}
	vector<identifier_set_t> declared_params;
	if (!bound_group) {
		return ReadsLambdaParameter(expr, declared_params, nullptr);
	}
	BoundGroupNames group_names;
	CollectBoundGroupNames(*bound_group, group_names);
	return ReadsLambdaParameter(expr, declared_params, group_names);
}

optional_idx ExpressionBinder::ResolveExpressionOwner(ParsedExpression &expr, idx_t start) {
	vector<reference<ColumnRefExpression>> columns;
	vector<identifier_set_t> lambda_params;
	CollectResolvableColumns(expr, lambda_params, columns);
	return ResolveOwner(columns, start);
}

optional_idx ExpressionBinder::ResolveOwner(vector<reference<ColumnRefExpression>> &columns, idx_t start) {
	auto owner = start;
	bool found = false;
	for (auto &colref : columns) {
		auto resolution = ResolveColumn(colref.get(), start);
		if (!resolution.found) {
			// an alias or a column that does not resolve at all - it says nothing about ownership,
			// and the scope we settle on reports the error
			continue;
		}
		if (!found || resolution.depth < owner) {
			owner = resolution.depth;
			found = true;
		}
	}
	return found ? optional_idx(owner) : optional_idx();
}

optional_idx ExpressionBinder::ResolveOuterGroup(vector<reference<ParsedExpression>> &expressions, idx_t start) {
	for (auto &expr : expressions) {
		// the enclosing queries do not see the lambda parameters, and none of their groups reads one
		if (ReadsLambdaParameter(expr.get())) {
			return optional_idx();
		}
	}
	for (idx_t depth = start; depth < ScopeCount(); depth++) {
		bool all_match = true;
		for (auto &expr : expressions) {
			if (!ScopeAt(depth).MatchesGroup(expr.get())) {
				all_match = false;
				break;
			}
		}
		if (all_match) {
			return depth;
		}
	}
	return optional_idx();
}

//! Expression classes that can never equal a group expression, or that are already matched against
//! the groups elsewhere: a column reference is matched by name and alias in `ResolveColumn`
static bool CanMatchGroup(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::CONSTANT:
	case ExpressionClass::PARAMETER:
	case ExpressionClass::POSITIONAL_REFERENCE:
	case ExpressionClass::LAMBDA_REF:
	case ExpressionClass::LAMBDA:
	case ExpressionClass::STAR:
	case ExpressionClass::DEFAULT:
	case ExpressionClass::SUBQUERY:
	case ExpressionClass::TYPE:
	case ExpressionClass::WINDOW:
		return false;
	default:
		return true;
	}
}

optional_idx ExpressionBinder::ResolveOuterGroupOwner(ParsedExpression &expr) {
	if (!CanMatchGroup(expr)) {
		return optional_idx();
	}
	// resolving the owner walks the expression, so only do so when some enclosing scope can match at all -
	// plain column groups are already matched in `ResolveColumn`
	bool any_compound_groups = false;
	for (idx_t scope = 1; scope < ScopeCount() && !any_compound_groups; scope++) {
		any_compound_groups = ScopeAt(scope).HasCompoundGroups();
	}
	if (!any_compound_groups) {
		return optional_idx();
	}
	// the expression only refers to a group of the scope that owns all of its columns, so that e.g. a
	// column of an inner scope that shadows the grouped one keeps the expression in the inner scope
	auto owner = ResolveExpressionOwner(expr, 0);
	if (!owner.IsValid() || owner.GetIndex() == 0) {
		return optional_idx();
	}
	// the columns of a nested subquery can resolve in other scopes than the expression's own columns
	if (!ScopeAt(owner.GetIndex()).MatchesGroupWithoutSubquery(expr)) {
		return optional_idx();
	}
	return owner;
}

BindResult ExpressionBinder::BindGroupInEnclosingScope(unique_ptr<ParsedExpression> &expr_ptr, idx_t owner,
                                                       idx_t depth) {
	// the groups are keyed by the qualified form, so bind a qualified copy and leave the original intact
	auto qualified = expr_ptr->Copy();
	QualifyColumnNames(ScopeAt(owner).binder, qualified);
	return DispatchToScope(owner, qualified, depth);
}

} // namespace duckdb
