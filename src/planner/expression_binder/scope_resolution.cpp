#include "duckdb/planner/expression_binder.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_qualifier.hpp"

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

ColumnResolution ExpressionBinder::ResolveColumn(const ColumnRefExpression &colref, idx_t start) {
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

//! The arrows of an expression that count as lambdas. An arrow can be a lambda only as the argument of a
//! call that can take a lambda there, everywhere else it is the JSON operator. Below a macro, a call that
//! is not found and an option of UNNEST, which may never be bound, an arrow is read by its left side alone
struct ArrowLambdas {
	ArrowLambdas(ExpressionBinder &binder_p, bool defer_macros_p) : binder(binder_p), defer_macros(defer_macros_p) {
	}

	//! Records the calls that have an arrow below them, the only calls that are looked up
	bool FindCallsOverArrows(const ParsedExpression &expr) {
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			return false;
		}
		bool over_arrow = false;
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](const ParsedExpression &child) { over_arrow = FindCallsOverArrows(child) || over_arrow; });
		if (expr.GetExpressionClass() == ExpressionClass::LAMBDA) {
			return over_arrow ||
			       expr.Cast<LambdaExpression>().GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD;
		}
		if (over_arrow && expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
			calls_over_arrows.insert(expr);
		}
		return over_arrow;
	}

	ExpressionBinder &binder;
	//! Whether the arguments of a macro and of a call that is not found count as never bound
	const bool defer_macros;
	reference_set_t<const ParsedExpression> calls_over_arrows;
	reference_set_t<const ParsedExpression> lambdas;
	//! Whether the walk is below a call that may never bind the argument it is in
	bool deferred = false;
};

//! Collect the column references that decide which scope owns an expression. Subqueries are skipped:
//! they bind in a chain of their own, so a column inside one says nothing about this expression.
//! Lambda parameters are skipped for the same reason: they are bound by the lambda rather than by any
//! scope, so a parameter that happens to share a name with an outer column must not pull the
//! expression out to that scope. The left side of a JSON arrow is no parameter. It is a column like
//! any other, and the aggregate over it belongs to the scope of that column.
static void CollectResolvableColumns(const ParsedExpression &expr, vector<identifier_set_t> &lambda_params,
                                     ArrowLambdas &arrows, vector<const_reference<ColumnRefExpression>> &result) {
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
	case ExpressionClass::FUNCTION: {
		// a lambda written with the keyword is one wherever it stands, only an arrow depends on the calls around it
		if (arrows.deferred || arrows.calls_over_arrows.find(expr) == arrows.calls_over_arrows.end()) {
			break;
		}
		auto &function = expr.Cast<FunctionExpression>();
		auto &arguments = function.GetArguments();
		if (ExpressionBinder::IsUnnestFunction(function.FunctionName())) {
			// UNNEST binds its first argument, the options after it are read as before
			for (idx_t argument_idx = 0; argument_idx < arguments.size(); argument_idx++) {
				arrows.deferred = argument_idx > 0;
				CollectResolvableColumns(arguments[argument_idx].GetExpression(), lambda_params, arrows, result);
			}
			arrows.deferred = false;
			return;
		}
		if (arrows.defer_macros && arrows.binder.CallsMacroOrUnknown(function, lambda_params)) {
			// the arguments are read as before until the macro is expanded
			arrows.deferred = true;
			ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
				CollectResolvableColumns(child, lambda_params, arrows, result);
			});
			arrows.deferred = false;
			return;
		}
		for (idx_t argument_idx = 0; argument_idx < arguments.size(); argument_idx++) {
			auto &argument = arguments[argument_idx].GetExpression();
			if (argument.GetExpressionClass() == ExpressionClass::LAMBDA &&
			    arrows.binder.ArrowCanBeLambda(function, argument_idx, false, lambda_params)) {
				arrows.lambdas.insert(argument);
			}
		}
		break;
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda = expr.Cast<LambdaExpression>();
		string error_message;
		auto parameters = lambda.ExtractColumnRefExpressions(error_message);
		const bool is_lambda = arrows.deferred || lambda.GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD ||
		                       arrows.lambdas.find(expr) != arrows.lambdas.end();
		if (!error_message.empty() || !is_lambda) {
			// the JSON arrow operator: both sides are ordinary expressions and nothing is bound by a lambda
			if (!LambdaExpression::IsLambdaParameterField(lambda_params, lambda.Left())) {
				CollectResolvableColumns(lambda.Left(), lambda_params, arrows, result);
			}
			CollectResolvableColumns(lambda.Right(), lambda_params, arrows, result);
			return;
		}
		lambda_params.emplace_back();
		for (auto &parameter : parameters) {
			lambda_params.back().emplace(parameter.get().Cast<ColumnRefExpression>().GetName());
		}
		// only the body can reference anything outside the lambda
		CollectResolvableColumns(lambda.Right(), lambda_params, arrows, result);
		lambda_params.pop_back();
		return;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CollectResolvableColumns(child, lambda_params, arrows, result); });
}

bool ExpressionBinder::CallsMacroOrUnknown(const FunctionExpression &function,
                                           const vector<identifier_set_t> &lambda_params) {
	bool has_receiver = false;
	auto entry = ColumnQualifier::LookupFunction(binder, function, lambda_params, lambda_bindings, has_receiver);
	return !entry || entry->type == CatalogType::MACRO_ENTRY;
}

optional_idx ExpressionBinder::ResolveAggregateOwner(const FunctionExpression &aggregate, idx_t start) {
	vector<const_reference<ColumnRefExpression>> columns;
	vector<identifier_set_t> lambda_params;
	ArrowLambdas arrows(*this, true);
	auto collect = [&](const ParsedExpression &expr) {
		arrows.FindCallsOverArrows(expr);
		CollectResolvableColumns(expr, lambda_params, arrows, columns);
	};
	for (auto &child : aggregate.GetArguments()) {
		collect(child.GetExpression());
	}
	if (aggregate.Filter()) {
		collect(*aggregate.Filter());
	}
	if (aggregate.OrderBy()) {
		for (auto &order : aggregate.OrderBy()->orders) {
			collect(*order.expression);
		}
	}
	return ResolveOwner(columns, start);
}

optional_idx ExpressionBinder::ResolveExpressionOwner(const ParsedExpression &expr, idx_t start) {
	vector<const_reference<ColumnRefExpression>> columns;
	vector<identifier_set_t> lambda_params;
	ArrowLambdas arrows(*this, true);
	arrows.FindCallsOverArrows(expr);
	CollectResolvableColumns(expr, lambda_params, arrows, columns);
	return ResolveOwner(columns, start);
}

optional_idx ExpressionBinder::ResolveOwner(vector<const_reference<ColumnRefExpression>> &columns, idx_t start) {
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

optional_idx ExpressionBinder::ResolveOuterGroup(const vector<const_reference<ParsedExpression>> &expressions,
                                                 idx_t start) {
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
//! A lambda is not one of them, since a JSON arrow is parsed as a lambda and a call binds its lambda itself
static bool CanMatchGroup(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::CONSTANT:
	case ExpressionClass::PARAMETER:
	case ExpressionClass::POSITIONAL_REFERENCE:
	case ExpressionClass::LAMBDA_REF:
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

//! Whether an overload of the function reads the names of its arguments, which are their text
static bool ReadsArgumentNames(const ScalarFunctionCatalogEntry &entry) {
	for (auto &overload : entry.functions.functions) {
		auto &properties = overload->GetProperties();
		if (properties.RequiresExpressionNames() || properties.GetCaptureArgumentAliases()) {
			return true;
		}
	}
	return false;
}

//! Whether a type names members, as STRUCT(a INTEGER) does, at any depth
static bool HasNamedMembers(const TypeExpression &type) {
	// a work list instead of recursion, the expression tree is user data
	vector<const_reference<ParsedExpression>> work;
	work.emplace_back(type);
	bool named = false;
	while (!work.empty() && !named) {
		auto &current = work.back().get();
		work.pop_back();
		ParsedExpressionIterator::EnumerateChildren(current, [&](const ParsedExpression &child) {
			named = named || child.HasAlias();
			work.emplace_back(child);
		});
	}
	return named;
}

bool ExpressionBinder::ArrowReadsAlikeInEveryScope(const ParsedExpression &arrow,
                                                   const vector<const_reference<ColumnRefExpression>> &columns) {
	if (binder.HasReachableScopedMacros()) {
		// a macro of a WITH clause can have the name of a function, also of one that an operator calls
		return false;
	}
	for (auto &column : columns) {
		if (!ResolveColumn(column.get(), 0).found) {
			// a name that is no column can call a function without parentheses, which can be a macro
			return false;
		}
	}
	const vector<identifier_set_t> no_lambda_params;
	// a work list instead of recursion, the expression tree is user data
	vector<const_reference<ParsedExpression>> work;
	work.emplace_back(arrow);
	while (!work.empty()) {
		auto &expr = work.back().get();
		work.pop_back();
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::COLUMN_REF:
		case ExpressionClass::CONSTANT:
		case ExpressionClass::PARAMETER:
			continue;
		case ExpressionClass::LAMBDA:
			if (expr.Cast<LambdaExpression>().GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD) {
				// a lambda with the keyword equals the arrow of its two sides, and it is no JSON operator
				return false;
			}
			break;
		case ExpressionClass::FUNCTION: {
			auto &function = expr.Cast<FunctionExpression>();
			bool has_receiver = false;
			auto entry =
			    ColumnQualifier::LookupFunction(binder, function, no_lambda_params, lambda_bindings, has_receiver);
			if (!entry || entry->type == CatalogType::MACRO_ENTRY) {
				// the query that writes the call can have a macro of its own with that name
				return false;
			}
			if (entry->type == CatalogType::SCALAR_FUNCTION_ENTRY &&
			    ReadsArgumentNames(entry->Cast<ScalarFunctionCatalogEntry>())) {
				// the name of an argument is its text, and the equality takes an operator for a call of its function
				return false;
			}
			auto &arguments = function.GetArguments();
			for (idx_t argument_idx = 0; argument_idx < arguments.size(); argument_idx++) {
				if (arguments[argument_idx].HasName()) {
					// a call read from older storage takes named arguments by position, a written one does not
					return false;
				}
				auto &argument = arguments[argument_idx].GetExpression();
				if (argument.GetExpressionClass() == ExpressionClass::LAMBDA &&
				    ArrowCanBeLambda(function, argument_idx, false, no_lambda_params)) {
					// the lambda of a call is valid by how it is written, which the equality does not compare
					return false;
				}
			}
			break;
		}
		case ExpressionClass::CAST:
			if (HasNamedMembers(expr.Cast<CastExpression>().TargetType())) {
				// the names of the members of a type are aliases, which the equality does not compare
				return false;
			}
			break;
		case ExpressionClass::OPERATOR:
		case ExpressionClass::COMPARISON:
		case ExpressionClass::CONJUNCTION:
		case ExpressionClass::BETWEEN:
		case ExpressionClass::CASE:
			break;
		default:
			return false;
		}
		ParsedExpressionIterator::EnumerateChildren(expr,
		                                            [&](const ParsedExpression &child) { work.emplace_back(child); });
	}
	return true;
}

optional_idx ExpressionBinder::ResolveOuterGroupOwner(const ParsedExpression &expr) {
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
	// a group binds the arguments of its macros, so the arrows below them have to be read as well
	vector<const_reference<ColumnRefExpression>> columns;
	vector<identifier_set_t> lambda_params;
	ArrowLambdas arrows(*this, false);
	arrows.FindCallsOverArrows(expr);
	CollectResolvableColumns(expr, lambda_params, arrows, columns);
	if (ResolveOwner(columns, 0) != owner) {
		return optional_idx();
	}
	if (expr.GetExpressionClass() == ExpressionClass::LAMBDA && !ArrowReadsAlikeInEveryScope(expr, columns)) {
		return optional_idx();
	}
	return owner;
}

BindResult ExpressionBinder::BindGroupInEnclosingScope(const ParsedExpression &expr, idx_t owner, idx_t depth) {
	// the groups are keyed by the qualified form, so bind a qualified copy
	auto qualified = expr.Copy();
	QualifyColumnNames(ScopeAt(owner).binder, qualified);
	return DispatchToScope(owner, *qualified, depth);
}

} // namespace duckdb
