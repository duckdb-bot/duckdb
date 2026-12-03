#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/enums/on_entry_not_found.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/lambdaref_expression.hpp"
#include "duckdb/planner/column_qualifier.hpp"

namespace duckdb {

//! The name a call such as name.function() is made on, if the function is qualified
static optional_ptr<const Identifier> CallQualifier(const FunctionExpression &function) {
	auto &path = function.GetQualifiedName().Path();
	if (path.size() < 2) {
		return nullptr;
	}
	return path[0];
}

//! Collects the names of the column references and the qualifiers of the calls in the expression
static void CollectNames(ParsedExpression &expr, identifier_set_t &names) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		for (auto &name : expr.Cast<ColumnRefExpression>().ColumnNames()) {
			names.insert(name);
		}
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto qualifier = CallQualifier(expr.Cast<FunctionExpression>());
		if (qualifier) {
			names.insert(*qualifier);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { CollectNames(child, names); });
}

//! Whether the function binds lambdas, so that an arrow in its arguments is a lambda and cannot be the JSON operator
static bool BindsLambdas(optional_ptr<CatalogEntry> entry) {
	if (!entry || entry->type != CatalogType::SCALAR_FUNCTION_ENTRY) {
		return false;
	}
	return entry->Cast<ScalarFunctionCatalogEntry>().functions.functions.front()->HasBindLambdaCallback();
}

//! Whether a column reference in the expression starts with the name, or a call in it is qualified with the name.
//! A lambda in the expression that declares the name has it for itself
static bool StartsWithName(ParsedExpression &expr, const Identifier &name) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
		return expr.Cast<ColumnRefExpression>().ColumnNames()[0] == name;
	case ExpressionClass::FUNCTION: {
		auto qualifier = CallQualifier(expr.Cast<FunctionExpression>());
		if (qualifier && *qualifier == name) {
			return true;
		}
		break;
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda_expr = expr.Cast<LambdaExpression>();
		if (lambda_expr.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
			// an arrow can be the JSON operator, whose left side is a reference
			break;
		}
		identifier_set_t parameters;
		CollectNames(*lambda_expr.LeftMutable(), parameters);
		return parameters.find(name) == parameters.end() && StartsWithName(*lambda_expr.RightMutable(), name);
	}
	default:
		break;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { result = result || StartsWithName(child, name); });
	return result;
}

//! Whether the expression holds a reference to a lambda parameter
static bool HasLambdaReference(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::LAMBDA_REF) {
		return true;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || HasLambdaReference(child); });
	return result;
}

bool ExpressionBinder::ReadsLambdaParameter(ColumnRefExpression &col_ref) {
	// qualify the reference with only the parameter in scope, as the binder does in the lambda
	auto &name = col_ref.ColumnNames()[0];
	vector<DummyBinding> parameter;
	parameter.emplace_back(vector<LogicalType> {LogicalType::UNKNOWN}, vector<Identifier> {name},
	                       name.GetIdentifierName());
	ColumnQualifier qualifier(binder, &parameter);
	ErrorData error;
	auto qualified = qualifier.QualifyColumnName(col_ref, error);
	return qualified && HasLambdaReference(*qualified);
}

void ExpressionBinder::RenameLambdaParameter(ParsedExpression &expr, const Identifier &name, const Identifier &new_name,
                                             bool in_subquery) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		if (col_ref.ColumnNames()[0] != name) {
			return;
		}
		// in the query of the macro call, x.a is a column of a table x before it is a field of the parameter
		if (col_ref.IsQualified() && !in_subquery && !ReadsLambdaParameter(col_ref)) {
			return;
		}
		col_ref.ColumnNamesMutable()[0] = new_name;
		return;
	}
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto qualifier = CallQualifier(function);
		if (!qualifier || *qualifier != name) {
			break;
		}
		// the call is made on the parameter, as in x.lower(), if the function is found without the qualifier
		EntryLookupInfo function_lookup(CatalogType::SCALAR_FUNCTION_ENTRY, QualifiedName(function.FunctionName()));
		if (!GetCatalogEntry(function_lookup, OnEntryNotFound::RETURN_NULL)) {
			break;
		}
		if (function.GetQualifiedName().Path().size() > 2 && !in_subquery) {
			// a longer qualifier is a reference of its own, as in x.a.lower()
			ColumnRefExpression called_on(function.GetQualifiedName().Schema(), function.GetQualifiedName().Catalog());
			if (!ReadsLambdaParameter(called_on)) {
				break;
			}
		}
		auto path = function.GetQualifiedName().Path();
		path[0] = new_name;
		function.SetQualifiedName(QualifiedName::FromPath(std::move(path)));
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { RenameLambdaParameter(child, name, new_name, in_subquery); });
}

Identifier ExpressionBinder::RenameCapturingLambdaParameter(LambdaExpression &lambda_expr, const Identifier &name,
                                                            bool in_subquery) {
	D_ASSERT(macro_binding && macro_binding->arguments);
	auto &parameter_names = macro_binding->GetColumnNames();
	auto &arguments = *macro_binding->arguments;
	identifier_set_t own_names;
	CollectNames(*lambda_expr.LeftMutable(), own_names);
	identifier_set_t used_names;
	CollectNames(*lambda_expr.RightMutable(), used_names);
	bool captures = false;
	for (idx_t i = 0; i < arguments.size() && !captures; i++) {
		if (used_names.find(parameter_names[i]) == used_names.end() ||
		    own_names.find(parameter_names[i]) != own_names.end()) {
			// the lambda does not use the parameter of this argument, or hides it with a parameter of its own
			continue;
		}
		captures = StartsWithName(*arguments[i], name);
	}
	if (!captures) {
		return name;
	}
	// a name that neither the lambda nor an argument uses
	used_names.insert(own_names.begin(), own_names.end());
	for (auto &argument : arguments) {
		CollectNames(*argument, used_names);
	}
	Identifier new_name("__lambda_" + name.GetIdentifierName());
	for (idx_t suffix = 1; used_names.find(new_name) != used_names.end(); suffix++) {
		new_name = Identifier("__lambda_" + name.GetIdentifierName() + "_" + to_string(suffix));
	}
	RenameLambdaParameter(*lambda_expr.LeftMutable(), name, new_name, in_subquery);
	RenameLambdaParameter(*lambda_expr.RightMutable(), name, new_name, in_subquery);
	return new_name;
}

void ExpressionBinder::ReplaceMacroParametersInLambda(FunctionExpression &function,
                                                      vector<identifier_set_t> &lambda_params, bool binds_lambdas,
                                                      bool in_subquery) {
	for (auto &child : function.GetArgumentsMutable()) {
		if (child.GetExpression().GetExpressionClass() != ExpressionClass::LAMBDA) {
			ReplaceMacroParameters(child.GetExpressionMutable(), lambda_params, in_subquery);
			continue;
		}

		// Special-handling for LHS lambda parameters.
		// We do not replace them, and we add them to the lambda_params vector.
		auto &lambda_expr = child.GetExpressionMutable()->Cast<LambdaExpression>();
		string error_message;
		auto column_ref_expressions = lambda_expr.ExtractColumnRefExpressions(error_message);

		if (!error_message.empty()) {
			// Possibly a JSON function, replace both LHS and RHS.
			ReplaceMacroParameters(lambda_expr.LeftMutable(), lambda_params, in_subquery);
			ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params, in_subquery);
			continue;
		}

		// an arrow can be the JSON operator, unless the function binds lambdas
		const bool is_lambda = binds_lambdas || lambda_expr.GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD;

		// Push the lambda parameter names of this level.
		lambda_params.emplace_back();
		for (const auto &column_ref_expr : column_ref_expressions) {
			auto parameter_name = column_ref_expr.get().Cast<ColumnRefExpression>().GetName();
			if (is_lambda) {
				// a name in a macro argument refers to what it refers to at the macro call, not to this parameter
				parameter_name = RenameCapturingLambdaParameter(lambda_expr, parameter_name, in_subquery);
			}
			lambda_params.back().emplace(parameter_name);
		}

		// Only replace in the RHS of the expression.
		ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params, in_subquery);

		lambda_params.pop_back();
	}
}

void ExpressionBinder::ReplaceMacroParameters(unique_ptr<ParsedExpression> &expr,
                                              vector<identifier_set_t> &lambda_params, bool in_subquery) {
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		// If the expression is a column reference, we replace it with its argument.
		auto &col_ref = expr->Cast<ColumnRefExpression>();
		if (LambdaExpression::IsLambdaParameter(lambda_params, col_ref.GetColumnName())) {
			return;
		}

		bool bind_macro_parameter = false;
		if (col_ref.IsQualified()) {
			// the table qualifier is the component directly before the column name
			auto &names = col_ref.ColumnNames();
			if (names[names.size() - 2].StartsWith(DummyBinding::DUMMY_NAME)) {
				bind_macro_parameter = true;
			}
		} else {
			bind_macro_parameter = macro_binding->HasMatchingBinding(col_ref.GetColumnName());
		}

		if (bind_macro_parameter) {
			D_ASSERT(macro_binding->HasMatchingBinding(col_ref.GetColumnName()));
			expr = macro_binding->ParamToArg(col_ref);
		}
		return;
	}
	case ExpressionClass::FUNCTION: {
		// Special-handling for lambdas, which are inside function expressions.
		auto &function = expr->Cast<FunctionExpression>();
		if (function.IsLambdaFunction()) {
			EntryLookupInfo function_lookup(CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedName());
			auto entry = GetCatalogEntry(function_lookup, OnEntryNotFound::RETURN_NULL);
			if (!entry || entry->type != CatalogType::AGGREGATE_FUNCTION_ENTRY) {
				return ReplaceMacroParametersInLambda(function, lambda_params, BindsLambdas(entry), in_subquery);
			}
		}
		break;
	}
	case ExpressionClass::SUBQUERY: {
		auto &sq = (expr->Cast<SubqueryExpression>()).Subquery();
		ParsedExpressionIterator::EnumerateQueryNodeChildren(*sq->node, [&](unique_ptr<ParsedExpression> &child) {
			ReplaceMacroParameters(child, lambda_params, true);
		});
		break;
	}
	default:
		break;
	}

	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { ReplaceMacroParameters(child, lambda_params, in_subquery); });
}

// Find aggregate expression children
void ExpressionBinder::FindAggregateExprs(ParsedExpression &expr, vector<reference<FunctionExpression>> &exprs) {
	if (expr.GetExpressionType() == ExpressionType::FUNCTION) {
		auto &fn_expr = expr.Cast<FunctionExpression>();

		// Look up the function in the catalog, check to see if it is actually an aggregate function
		EntryLookupInfo fn_entry(CatalogType::AGGREGATE_FUNCTION_ENTRY, fn_expr.GetQualifiedName());
		auto entry = GetCatalogEntry(fn_entry, OnEntryNotFound::RETURN_NULL);

		if (entry && entry->type == CatalogType::AGGREGATE_FUNCTION_ENTRY) {
			exprs.push_back(fn_expr);
			return;
		}
	}

	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](ParsedExpression &child) { FindAggregateExprs(child, exprs); });
}

static bool ApplyWindowToMacroAggregate(unique_ptr<ParsedExpression> &expr, FunctionExpression &agg_fn_expr,
                                        unique_ptr<ParsedExpression> &window) {
	if (expr.get() != &agg_fn_expr) {
		for (auto &child : expr->ChildrenMutable()) {
			if (ApplyWindowToMacroAggregate(child, agg_fn_expr, window)) {
				return true;
			}
		}
		return false;
	}

	// Transfer the macro function attributes
	auto &window_expr = window->Cast<WindowExpression>();
	window_expr.SetQualifiedName(agg_fn_expr.GetQualifiedName());
	window_expr.GetArgumentsMutable().clear();
	for (auto &arg : agg_fn_expr.GetArgumentsMutable()) {
		window_expr.GetArgumentsMutable().push_back(std::move(arg));
	}
	if (!window_expr.Distinct()) {
		window_expr.DistinctMutable() = agg_fn_expr.Distinct();
	}
	if (window_expr.Filter() && agg_fn_expr.Filter()) {
		// Two FILTER clauses: combine
		window_expr.FilterMutable() =
		    make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(window_expr.FilterMutable()),
		                                     std::move(agg_fn_expr.FilterMutable()));
	} else if (agg_fn_expr.Filter()) {
		//	One FILTER from the MACRO
		window_expr.FilterMutable() = std::move(agg_fn_expr.FilterMutable());
	}
	// Transfer argument ORDER BYs
	if (agg_fn_expr.OrderBy()) {
		window_expr.ArgOrdersMutable() = std::move(agg_fn_expr.OrderByMutable()->orders);
	}

	// Replace the aggregate expression with the new window expression
	expr = std::move(window);
	return true;
}

MacroFunction &ExpressionBinder::UnfoldMacroExpression(FunctionExpression &function,
                                                       ScalarMacroCatalogEntry &macro_func,
                                                       unique_ptr<ParsedExpression> &expr, idx_t depth) {
	// validate the arguments and separate positional and default arguments
	vector<unique_ptr<ParsedExpression>> positional_arguments;
	InsertionOrderPreservingMap<unique_ptr<ParsedExpression>, Identifier, identifier_map_t<idx_t>> named_arguments;
	binder.lambda_bindings = lambda_bindings;
	auto bind_result = MacroFunction::BindMacroFunction(binder, macro_func.macros, macro_func.name, function,
	                                                    positional_arguments, named_arguments, depth, this);
	if (!bind_result.error.empty()) {
		throw BinderException(*expr, bind_result.error);
	}
	auto &macro_def = macro_func.macros[bind_result.function_idx.GetIndex()]->Cast<ScalarMacroFunction>();

	auto new_macro_binding =
	    MacroFunction::CreateDummyBinding(macro_def, macro_func.name, positional_arguments, named_arguments);
	macro_binding = new_macro_binding.get();

	auto macro_body = macro_def.expression->Copy();
	// Select the aggregate from the original body. Qualification can move its owning slot.
	vector<reference<FunctionExpression>> aggregate_exprs;
	if (expr->GetExpressionClass() == ExpressionClass::WINDOW) {
		FindAggregateExprs(*macro_body, aggregate_exprs);
		if (aggregate_exprs.size() != 1) {
			throw BinderException("Window function macro bodies must contain exactly one aggregate function");
		}
	}

	// Substitute before attaching the window so its clauses retain the caller's scope.
	auto dummy_binder = Binder::CreateBinder(context);
	dummy_binder->macro_binding = new_macro_binding.get();
	ExpressionBinder::QualifyColumnNames(*dummy_binder, macro_body);
	vector<identifier_set_t> lambda_params;
	ReplaceMacroParameters(macro_body, lambda_params);
	if (!aggregate_exprs.empty() && !ApplyWindowToMacroAggregate(macro_body, aggregate_exprs[0], expr)) {
		throw InternalException("Window macro aggregate missing after parameter substitution");
	}
	expr = std::move(macro_body);
	return macro_def;
}

BindResult ExpressionBinder::BindMacro(FunctionExpression &function, ScalarMacroCatalogEntry &macro_func, idx_t depth,
                                       unique_ptr<ParsedExpression> &expr) {
	auto stack_checker = StackCheck(*expr, 3);
	// expanding nested macros can take a long time, allow the query to be interrupted
	context.FastInterruptCheck();

	// unfold the macro expression
	auto &member = UnfoldMacroExpression(function, macro_func, expr, depth);

	// bind the unfolded macro
	auto result = BindExpression(expr, depth);
	if (result.HasError()) {
		return result;
	}
	// enforce a declared RETURNS type by casting the member's result to it
	if (member.return_type.id() != LogicalTypeId::UNKNOWN) {
		result.expression =
		    BoundCastExpression::AddCastToType(context, std::move(result.expression), member.return_type);
	}
	return result;
}

} // namespace duckdb
