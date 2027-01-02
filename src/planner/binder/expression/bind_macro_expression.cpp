#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/enums/on_entry_not_found.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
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
#include "duckdb/common/reference_map.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/main/settings.hpp"

namespace duckdb {

//! What was followed while looking for the place an arrow ends up in
struct MacroLambdaSearch {
	struct Visit {
		//! Whether the parameter was followed or is being followed
		bool followed = false;
		//! Whether following the parameter found no lambda, and the WITH clause macros that were known then
		bool found_no_lambda = false;
		vector<reference<const CommonTableExpressionMacro>> known_macros;
	};

	//! Whether the WITH clause macros that are known now are the ones of the visit that found no lambda
	static bool KnowsSameMacros(const Visit &visit, const vector<reference<const CommonTableExpressionMacro>> &macros) {
		if (visit.known_macros.size() != macros.size()) {
			return false;
		}
		for (idx_t i = 0; i < macros.size(); i++) {
			if (!RefersToSameObject(visit.known_macros[i].get(), macros[i].get())) {
				return false;
			}
		}
		return true;
	}

	reference_map_t<const MacroFunction, identifier_map_t<Visit>> visits;
	//! Whether an arrow of a visited body counts as a lambda
	reference_map_t<const ParsedExpression, bool> lambdas;
};

namespace {

//! The calls in FROM and the WITH clause macros of a query of a macro body, kept while the query is visited
struct MacroBodyQuery {
	MacroBodyQuery(vector<reference<const CommonTableExpressionMacro>> &macros_p, QueryNode &node)
	    : macros(macros_p), macro_count(macros_p.size()) {
		vector<reference<const CommonTableExpressionMacro>> node_macros;
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [](unique_ptr<ParsedExpression> &) {},
		    [&](TableRef &ref) {
			    if (ref.type != TableReferenceType::TABLE_FUNCTION) {
				    return;
			    }
			    auto &function = *ref.Cast<TableFunctionRef>().function;
			    if (function.GetExpressionClass() == ExpressionClass::FUNCTION) {
				    table_calls.insert(function);
			    }
		    },
		    [&](QueryNode &child) {
			    for (auto &macro : child.cte_map.macros) {
				    node_macros.push_back(macro);
			    }
		    });
		// nothing is added when the query cannot be visited
		macros.insert(macros.end(), node_macros.begin(), node_macros.end());
	}
	~MacroBodyQuery() {
		macros.erase(macros.begin() + NumericCast<int64_t>(macro_count), macros.end());
	}

	bool IsTableCall(const ParsedExpression &expr) const {
		return table_calls.find(expr) != table_calls.end();
	}

	//! The calls that name a table function or a table macro
	reference_set_t<const ParsedExpression> table_calls;
	vector<reference<const CommonTableExpressionMacro>> &macros;
	idx_t macro_count;
};

//! Lookups that only decide how an arrow is read are no use of the entries, so they add no dependency
struct EntryCallbackGuard {
	explicit EntryCallbackGuard(CatalogEntryRetriever &retriever_p)
	    : retriever(retriever_p), callback(retriever.GetCallback()) {
		retriever.SetCallback(nullptr);
	}
	~EntryCallbackGuard() {
		retriever.SetCallback(std::move(callback));
	}

	CatalogEntryRetriever &retriever;
	catalog_entry_callback_t callback;
};

} // namespace

bool ExpressionBinder::PassesParameterAsLambda(const ParsedExpression &expr, const Identifier &parameter,
                                               bool table_call, vector<identifier_set_t> &lambda_params,
                                               MacroLambdaSearch &search) {
	if (stack_depth + 1 >= Settings::Get<MaxExpressionDepthSetting>(context)) {
		// too deep to follow, so what the expression does with the parameter is not known
		return true;
	}
	StackChecker<ExpressionBinder> stack_checker(*this, 1);
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto &path = function.GetQualifiedName().Path();
		if (!table_call && path.size() == 2 && path[0] == parameter &&
		    ArrowCanBeLambda(function, optional_idx(), false, lambda_params, search)) {
			// a method call on the parameter
			return true;
		}
		auto &arguments = function.GetArguments();
		for (idx_t i = 0; i < arguments.size(); i++) {
			auto &argument = arguments[i].GetExpression();
			if (argument.GetExpressionClass() == ExpressionClass::LAMBDA) {
				search.lambdas[argument] = ArrowCanBeLambda(function, i, table_call, lambda_params, search);
			}
			if (argument.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
				continue;
			}
			auto &col_ref = argument.Cast<ColumnRefExpression>();
			if (!col_ref.IsQualified() && col_ref.GetColumnName() == parameter &&
			    ArrowCanBeLambda(function, i, table_call, lambda_params, search)) {
				return true;
			}
		}
		break;
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda = expr.Cast<LambdaExpression>();
		string error_message;
		auto parameters = lambda.ExtractColumnRefExpressions(error_message);
		const bool is_arrow = lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD;
		if (!error_message.empty() || (is_arrow && !search.lambdas[expr])) {
			// the JSON arrow operator, nothing is bound by a lambda
			break;
		}
		lambda_params.emplace_back();
		for (auto &lambda_param : parameters) {
			lambda_params.back().insert(lambda_param.get().Cast<ColumnRefExpression>().GetName());
		}
		const bool result = PassesParameterAsLambda(lambda.Right(), parameter, false, lambda_params, search);
		lambda_params.pop_back();
		return result;
	}
	case ExpressionClass::SUBQUERY:
		if (PassesParameterAsLambda(*expr.Cast<SubqueryExpression>().Subquery()->node, parameter, lambda_params,
		                            search)) {
			return true;
		}
		break;
	default:
		break;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		result = result || PassesParameterAsLambda(child, parameter, false, lambda_params, search);
	});
	return result;
}

bool ExpressionBinder::PassesParameterAsLambda(QueryNode &node, const Identifier &parameter,
                                               vector<identifier_set_t> &lambda_params, MacroLambdaSearch &search) {
	MacroBodyQuery body_query(macro_body_macros, node);
	bool result = false;
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node,
	    [&](unique_ptr<ParsedExpression> &child) {
		    result = result ||
		             PassesParameterAsLambda(*child, parameter, body_query.IsTableCall(*child), lambda_params, search);
	    },
	    [](TableRef &) {},
	    [&](QueryNode &child) {
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    bool hidden = function->default_parameters.find(parameter) != function->default_parameters.end();
				    for (auto &param : function->parameters) {
					    hidden = hidden || param->Cast<ColumnRefExpression>().GetColumnName() == parameter;
				    }
				    if (hidden) {
					    // a parameter of the WITH clause macro has the name
					    continue;
				    }
				    if (function->type == MacroType::SCALAR_MACRO) {
					    auto &body = *function->Cast<ScalarMacroFunction>().expression;
					    result = result || PassesParameterAsLambda(body, parameter, false, lambda_params, search);
				    } else {
					    auto &body = *function->Cast<TableMacroFunction>().query_node;
					    result = result || PassesParameterAsLambda(body, parameter, lambda_params, search);
				    }
			    }
		    }
	    });
	return result;
}

bool ExpressionBinder::MacroTakesLambda(const vector<unique_ptr<MacroFunction>> &macros,
                                        const FunctionExpression &function, optional_idx argument_idx,
                                        bool has_receiver, MacroLambdaSearch &search, bool &takes_call) {
	auto &arguments = function.GetArguments();
	// the receiver of a method call is the first positional argument
	idx_t positional_count = has_receiver ? 1 : 0;
	idx_t positional_idx = has_receiver && argument_idx.IsValid() ? 1 : 0;
	identifier_set_t named_arguments;
	for (idx_t i = 0; i < arguments.size(); i++) {
		if (arguments[i].HasName()) {
			named_arguments.insert(arguments[i].GetName());
			continue;
		}
		positional_count++;
		positional_idx += argument_idx.IsValid() && i < argument_idx.GetIndex() ? 1 : 0;
	}
	for (auto &macro : macros) {
		if (!macro->AcceptsArguments(positional_count, named_arguments)) {
			// a body that cannot take the call says nothing about its arguments
			continue;
		}
		takes_call = true;
		Identifier parameter;
		if (argument_idx.IsValid() && arguments[argument_idx.GetIndex()].HasName()) {
			parameter = arguments[argument_idx.GetIndex()].GetName();
		} else {
			parameter = macro->parameters[positional_idx]->Cast<ColumnRefExpression>().GetColumnName();
		}
		auto &visit = search.visits[*macro][parameter];
		if (visit.found_no_lambda && MacroLambdaSearch::KnowsSameMacros(visit, macro_body_macros)) {
			continue;
		}
		if (visit.followed) {
			// it passes a lambda on, or it is not known in a recursion and with other WITH clause macros
			return true;
		}
		visit.followed = true;
		bool passes;
		vector<identifier_set_t> lambda_params;
		if (macro->type == MacroType::SCALAR_MACRO) {
			auto &body = *macro->Cast<ScalarMacroFunction>().expression;
			passes = PassesParameterAsLambda(body, parameter, false, lambda_params, search);
		} else {
			auto &body = *macro->Cast<TableMacroFunction>().query_node;
			passes = PassesParameterAsLambda(body, parameter, lambda_params, search);
		}
		if (passes) {
			return true;
		}
		// a parameter is followed once, so that the search stays small
		visit.found_no_lambda = true;
		visit.known_macros = macro_body_macros;
	}
	return false;
}

bool ExpressionBinder::ArrowCanBeLambda(const FunctionExpression &function, optional_idx argument_idx, bool table_call,
                                        const vector<identifier_set_t> &lambda_params, MacroLambdaSearch &search) {
	if (!table_call && IsUnnestFunction(function.FunctionName())) {
		// UNNEST is found by no lookup
		return false;
	}
	auto &name = function.GetQualifiedName();
	bool has_receiver = false;
	optional_ptr<CatalogEntry> entry;
	if (table_call) {
		auto bound_name = Binder::BindTableName(binder.EntryRetriever(), name);
		EntryLookupInfo function_lookup(CatalogType::TABLE_FUNCTION_ENTRY, bound_name);
		entry = GetCatalogEntry(function_lookup, OnEntryNotFound::RETURN_NULL);
	} else {
		entry = ColumnQualifier::LookupFunction(binder, function, lambda_params, lambda_bindings, has_receiver);
		// a call that is not found can still be the method call of a WITH clause macro
		has_receiver = has_receiver || (!entry && name.Path().size() > 1);
	}
	if (!argument_idx.IsValid() && !has_receiver) {
		// the name in front of the call is a schema
		return false;
	}
	// whether a macro was found that can take the call
	bool takes_call = false;
	if (name.Path().size() == 1 || has_receiver) {
		// the WITH clause macros of the bodies that are visited are found by no lookup, they are not bound yet
		for (idx_t i = 0; i < macro_body_macros.size(); i++) {
			auto &macro = macro_body_macros[i].get();
			if (macro.name == name.Name() && macro.IsTableMacro() == table_call &&
			    MacroTakesLambda(macro.functions, function, argument_idx, has_receiver, search, takes_call)) {
				return true;
			}
		}
	}
	if (!entry) {
		// an arrow of a call that names nothing that is known stays a lambda
		return !takes_call;
	}
	switch (entry->type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY: {
		auto &scalar_function = entry->Cast<ScalarFunctionCatalogEntry>();
		// the receiver comes in front of the arguments that are written
		const idx_t receiver_count = has_receiver ? 1 : 0;
		const idx_t position = argument_idx.IsValid() ? argument_idx.GetIndex() + receiver_count : 0;
		return scalar_function.functions.functions.front()->HasBindLambdaCallback() &&
		       position == LambdaArgumentIndex(scalar_function);
	}
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		// the arrow is a lambda if a body of the macro passes its parameter on as one
		if (MacroTakesLambda(entry->Cast<MacroCatalogEntry>().macros, function, argument_idx, has_receiver, search,
		                     takes_call)) {
			return true;
		}
		return !takes_call;
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
	case CatalogType::TABLE_FUNCTION_ENTRY:
		return false;
	default:
		return true;
	}
}

bool ExpressionBinder::ArrowCanBeLambda(const FunctionExpression &function, idx_t argument_idx, bool table_call,
                                        const vector<identifier_set_t> &lambda_params) {
	EntryCallbackGuard guard(binder.EntryRetriever());
	MacroLambdaSearch search;
	return ArrowCanBeLambda(function, optional_idx(argument_idx), table_call, lambda_params, search);
}

void ExpressionBinder::ReplaceMacroParametersInLambda(FunctionExpression &function,
                                                      vector<identifier_set_t> &lambda_params, bool table_call) {
	auto &arguments = function.GetArgumentsMutable();
	for (idx_t argument_idx = 0; argument_idx < arguments.size(); argument_idx++) {
		auto &child = arguments[argument_idx];
		if (child.GetExpression().GetExpressionClass() != ExpressionClass::LAMBDA) {
			ReplaceMacroParameters(child.GetExpressionMutable(), lambda_params);
			continue;
		}

		// Special-handling for LHS lambda parameters.
		// We do not replace them, and we add them to the lambda_params vector.
		auto &lambda_expr = child.GetExpressionMutable()->Cast<LambdaExpression>();
		string error_message;
		auto column_ref_expressions = lambda_expr.ExtractColumnRefExpressions(error_message);

		// an arrow is the JSON operator where the call takes no lambda
		const bool is_arrow = lambda_expr.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD;
		if (!error_message.empty() ||
		    (is_arrow && !ArrowCanBeLambda(function, argument_idx, table_call, lambda_params))) {
			// Possibly a JSON function, replace both LHS and RHS.
			ReplaceMacroParameters(lambda_expr.LeftMutable(), lambda_params);
			ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params);
			continue;
		}

		// Push the lambda parameter names of this level.
		lambda_params.emplace_back();
		for (const auto &column_ref_expr : column_ref_expressions) {
			const auto &column_ref = column_ref_expr.get().Cast<ColumnRefExpression>();
			lambda_params.back().emplace(column_ref.GetName());
		}

		// Only replace in the RHS of the expression.
		ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params);

		lambda_params.pop_back();
	}
}

void ExpressionBinder::ReplaceMacroParameters(unique_ptr<ParsedExpression> &expr,
                                              vector<identifier_set_t> &lambda_params) {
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
				return ReplaceMacroParametersInLambda(function, lambda_params);
			}
		}
		break;
	}
	case ExpressionClass::SUBQUERY: {
		auto &sq = (expr->Cast<SubqueryExpression>()).Subquery();
		ReplaceMacroParameters(*sq->node, lambda_params);
		break;
	}
	default:
		break;
	}

	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { ReplaceMacroParameters(child, lambda_params); });
}

void ExpressionBinder::ReplaceMacroParameters(QueryNode &node, vector<identifier_set_t> &lambda_params) {
	MacroBodyQuery body_query(macro_body_macros, node);
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node,
	    [&](unique_ptr<ParsedExpression> &child) {
		    if (body_query.IsTableCall(*child) && child->Cast<FunctionExpression>().IsLambdaFunction()) {
			    // a call in FROM is not looked up as a scalar function
			    ReplaceMacroParametersInLambda(child->Cast<FunctionExpression>(), lambda_params, true);
			    return;
		    }
		    ReplaceMacroParameters(child, lambda_params);
	    },
	    [](TableRef &) {},
	    [&](QueryNode &child) {
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    // the parameters of the macro shadow the parameters being replaced, like lambda parameters
				    lambda_params.emplace_back();
				    for (auto &param : function->parameters) {
					    lambda_params.back().insert(param->Cast<ColumnRefExpression>().GetColumnName());
				    }
				    for (auto &default_param : function->default_parameters) {
					    lambda_params.back().insert(default_param.first);
				    }
				    if (function->type == MacroType::SCALAR_MACRO) {
					    ReplaceMacroParameters(function->Cast<ScalarMacroFunction>().expression, lambda_params);
				    } else {
					    ReplaceMacroParameters(*function->Cast<TableMacroFunction>().query_node, lambda_params);
				    }
				    lambda_params.pop_back();
			    }
		    }
	    });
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
	window_expr.GetArgumentsMutable() = std::move(agg_fn_expr.GetArgumentsMutable());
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
	// An explicit ORDER BY in the macro body takes precedence over the caller's.
	if (agg_fn_expr.OrderBy() && !agg_fn_expr.OrderBy()->orders.empty()) {
		window_expr.ArgOrdersMutable() = std::move(agg_fn_expr.OrderByMutable()->orders);
	}

	// Replace the aggregate expression with the new window expression
	expr = std::move(window);
	return true;
}

MacroFunction &ExpressionBinder::UnfoldMacroExpression(const FunctionExpression &function,
                                                       ScalarMacroCatalogEntry &macro_func,
                                                       optional_ptr<const WindowExpression> window, idx_t depth,
                                                       unique_ptr<ParsedExpression> &result) {
	// validate the arguments and separate positional and default arguments
	vector<unique_ptr<ParsedExpression>> positional_arguments;
	InsertionOrderPreservingMap<unique_ptr<ParsedExpression>, Identifier, identifier_map_t<idx_t>> named_arguments;
	binder.lambda_bindings = lambda_bindings;
	auto bind_result = MacroFunction::BindMacroFunction(binder, macro_func.macros, macro_func.name, function,
	                                                    positional_arguments, named_arguments, depth, this);
	if (!bind_result.error.empty()) {
		if (window) {
			throw BinderException(*window, bind_result.error);
		}
		throw BinderException(function, bind_result.error);
	}
	auto &macro_def = macro_func.macros[bind_result.function_idx.GetIndex()]->Cast<ScalarMacroFunction>();

	auto new_macro_binding =
	    MacroFunction::CreateDummyBinding(macro_def, macro_func.name, positional_arguments, named_arguments);

	auto macro_body = macro_def.expression->Copy();
	// Select the aggregate from the original body. Qualification can move its owning slot.
	vector<reference<FunctionExpression>> aggregate_exprs;
	if (window) {
		FindAggregateExprs(*macro_body, aggregate_exprs);
		if (aggregate_exprs.size() != 1) {
			throw BinderException("Window function macro bodies must contain exactly one aggregate function");
		}
	}

	// Substitute before attaching the window so its clauses retain the caller's scope.
	{
		macro_binding = new_macro_binding.get();
		auto dummy_binder = Binder::CreateBinder(context);
		// a method call in the body may name a WITH clause macro
		dummy_binder->InheritScopedMacros(binder);
		dummy_binder->macro_binding = new_macro_binding.get();
		ExpressionBinder::QualifyColumnNames(*dummy_binder, macro_body);
		vector<identifier_set_t> lambda_params;
		ReplaceMacroParameters(macro_body, lambda_params);
	}
	if (!aggregate_exprs.empty()) {
		auto window_copy = window->Copy();
		if (!ApplyWindowToMacroAggregate(macro_body, aggregate_exprs[0], window_copy)) {
			throw InternalException("Window macro aggregate missing after parameter substitution");
		}
	}
	result = std::move(macro_body);
	return macro_def;
}

BindResult ExpressionBinder::BindMacro(const FunctionExpression &function, ScalarMacroCatalogEntry &macro_func,
                                       idx_t depth, optional_ptr<const WindowExpression> window) {
	auto stack_checker = StackCheck(function, 3);
	// expanding nested macros can take a long time, allow the query to be interrupted
	context.FastInterruptCheck();

	// unfold the macro expression
	unique_ptr<ParsedExpression> expr;
	auto &member = UnfoldMacroExpression(function, macro_func, window, depth, expr);
	if (function.IsCatalogOwned()) {
		// the body of a macro called from catalog-owned SQL is catalog-owned too
		Binder::MarkCatalogOwned(*expr);
	}

	// bind the unfolded macro
	auto result = BindExpression(*expr, depth);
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
