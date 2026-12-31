#include "duckdb/planner/expression_binder/select_binder.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/planner/query_node/bound_select_node.hpp"

namespace duckdb {

SelectBinder::SelectBinder(Binder &binder, ClientContext &context, BoundSelectNode &node)
    : BaseSelectBinder(binder, context, node) {
}

bool SelectBinder::HasWindow(const ParsedExpression &expr, const identifier_set_t &window_aliases) {
	auto stack_checker = StackCheck(expr);
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::WINDOW:
		return true;
	case ExpressionClass::COLUMN_REF: {
		// a column comes before an alias, and an alias before a SQL value function
		auto &colref = expr.Cast<ColumnRefExpression>();
		ErrorData error;
		if (!IsPotentialAlias(colref) || QualifyColumnName(colref, error)) {
			return false;
		}
		auto &name = colref.ColumnNames().back();
		if (node.bind_state.alias_map.count(name) > 0) {
			return window_aliases.count(name) > 0;
		}
		auto value_function = GetSQLValueFunction(name);
		return value_function && HasWindow(*value_function, window_aliases);
	}
	case ExpressionClass::FUNCTION:
		return CallHasWindow(expr.Cast<FunctionExpression>(), window_aliases);
	default:
		break;
	}
	for (auto &child : expr.Children()) {
		if (HasWindow(child, window_aliases)) {
			return true;
		}
	}
	return false;
}

bool SelectBinder::CallHasWindow(const FunctionExpression &function, const identifier_set_t &window_aliases) {
	if (IsUnnestFunction(function.FunctionName()) || function.IsCatalogOwned()) {
		// UNNEST is bound first to refuse it, and the call of a generated column has no window
		return false;
	}
	unique_ptr<FunctionExpression> qualified;
	auto entry = ColumnQualifier(binder, lambda_bindings).QualifyFunction(function, qualified);
	auto &call = qualified ? *qualified : function;
	if (entry && entry->type == CatalogType::MACRO_ENTRY) {
		auto stack_checker = StackCheck(call, 3);
		context.FastInterruptCheck();
		auto expanded = TryExpandMacro(call, entry->Cast<ScalarMacroCatalogEntry>());
		return expanded && HasWindow(*expanded, window_aliases);
	}
	// an arrow is the JSON operator in the call of any other function
	const bool takes_lambda =
	    entry && entry->type == CatalogType::SCALAR_FUNCTION_ENTRY &&
	    entry->Cast<ScalarFunctionCatalogEntry>().functions.functions.front()->HasBindLambdaCallback();
	for (auto &argument : call.GetArguments()) {
		auto &child = argument.GetExpression();
		const bool is_lambda = takes_lambda && child.GetExpressionClass() == ExpressionClass::LAMBDA;
		if (is_lambda ? LambdaHasWindow(child.Cast<LambdaExpression>(), window_aliases)
		              : HasWindow(child, window_aliases)) {
			return true;
		}
	}
	return false;
}

bool SelectBinder::LambdaHasWindow(const LambdaExpression &lambda, const identifier_set_t &window_aliases) {
	string error;
	vector<Identifier> names;
	for (auto &parameter : lambda.ExtractColumnRefExpressions(error)) {
		names.push_back(parameter.get().Cast<ColumnRefExpression>().GetColumnName());
	}
	// the parameters hide other names in the body
	vector<DummyBinding> local_bindings;
	if (!lambda_bindings) {
		lambda_bindings = &local_bindings;
	}
	vector<LogicalType> types(names.size(), LogicalType::UNKNOWN);
	lambda_bindings->emplace_back(std::move(types), std::move(names), string());
	const bool has_window = HasWindow(lambda.Right(), window_aliases);
	lambda_bindings->pop_back();
	if (lambda_bindings->empty()) {
		lambda_bindings = nullptr;
	}
	return has_window;
}

unique_ptr<ParsedExpression> SelectBinder::TryExpandMacro(const FunctionExpression &call,
                                                          ScalarMacroCatalogEntry &macro_func) {
	// only the binding knows the types of the arguments, so every overload takes any type here
	vector<unique_ptr<MacroFunction>> overloads;
	for (auto &overload : macro_func.macros) {
		auto untyped = make_uniq<ScalarMacroFunction>();
		overload->CopyProperties(*untyped);
		untyped->types.clear();
		overloads.push_back(std::move(untyped));
	}
	vector<unique_ptr<ParsedExpression>> positional_arguments;
	InsertionOrderPreservingMap<unique_ptr<ParsedExpression>, Identifier, identifier_map_t<idx_t>> named_arguments;
	auto bind_result = MacroFunction::BindMacroFunction(binder, overloads, macro_func.name, call, positional_arguments,
	                                                    named_arguments, 0, this);
	if (!bind_result.error.empty()) {
		return nullptr;
	}
	auto &macro_def = macro_func.macros[bind_result.function_idx.GetIndex()]->Cast<ScalarMacroFunction>();
	return SubstituteMacroArguments(macro_func, macro_def, positional_arguments, named_arguments);
}

bool SelectBinder::TryResolveAliasReference(const ColumnRefExpression &colref, idx_t depth, bool root_expression,
                                            BindResult &result) {
	// must be a qualified alias.<name>
	if (!ExpressionBinder::IsPotentialAlias(colref)) {
		return false;
	}

	const auto &alias_name = colref.ColumnNames().back();
	auto entry = node.bind_state.alias_map.find(alias_name);
	if (entry == node.bind_state.alias_map.end()) {
		return false;
	}

	auto alias_index = entry->second;
	// Simple way to prevent circular aliasing (`SELECT alias.y as x, alias.x as y;`)
	if (alias_index >= node.bound_column_count) {
		throw BinderException("Column %s referenced that exists in the SELECT clause - but this column "
		                      "cannot be referenced before it is defined",
		                      colref.ColumnNames().back());
	}

	if (node.bind_state.AliasHasSubquery(alias_index)) {
		throw BinderException(colref,
		                      "Alias %s referenced in a SELECT clause - but the expression has a subquery. This is "
		                      "not yet supported.",
		                      alias_name);
	}
	auto copied_unbound = node.bind_state.BindAlias(alias_index);
	result = BindExpression(*copied_unbound, depth, false);
	return true;
}

} // namespace duckdb
