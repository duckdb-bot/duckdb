#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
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
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/planner/table_binding.hpp"

namespace duckdb {

//! What the pass that replaces the parameters has to know about the queries of a macro body
struct MacroBodyScope {
	explicit MacroBodyScope(DummyBinding &parameters) : parameters(parameters) {
	}

	//! The parameters of the macro
	DummyBinding &parameters;
	//! The names and calls whose qualifier is never a parameter, but a table in the FROM clause of their query or the
	//! schema of a table function
	reference_set_t<const ParsedExpression> not_parameters;
	//! The names of a pattern and of a pivot are read by their own binders
	bool has_pattern_or_pivot = false;
};

static void CollectMacroBodyScope(QueryNode &node, MacroBodyScope &scope);

static void CollectMacroBodyScope(ParsedExpression &expr, MacroBodyScope &scope) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		CollectMacroBodyScope(*expr.Cast<SubqueryExpression>().Subquery()->node, scope);
	}
	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](ParsedExpression &child) { CollectMacroBodyScope(child, scope); });
}

//! Collects the names and calls that one of the tables qualifies, also in subqueries
static void CollectTableNames(ParsedExpression &expr, const identifier_set_t &tables, MacroBodyScope &scope) {
	auto collect = [&](const vector<Identifier> &names) {
		if (names.size() > 1 && tables.count(names[0])) {
			scope.not_parameters.insert(expr);
		}
	};
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		collect(expr.Cast<ColumnRefExpression>().ColumnNames());
	} else if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		collect(expr.Cast<FunctionExpression>().GetQualifiedName().Path());
	} else if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
		    *expr.Cast<SubqueryExpression>().Subquery()->node,
		    [&](unique_ptr<ParsedExpression> &child) { CollectTableNames(*child, tables, scope); });
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { CollectTableNames(child, tables, scope); });
}

//! The name of a table reference that is not a join, empty when only its binder knows it
static Identifier GetTableName(TableRef &ref) {
	if (!ref.alias.empty()) {
		return ref.alias;
	}
	if (ref.type == TableReferenceType::BASE_TABLE) {
		return ref.Cast<BaseTableRef>().Table();
	}
	if (ref.type == TableReferenceType::TABLE_FUNCTION) {
		auto &function = *ref.Cast<TableFunctionRef>().function;
		if (function.GetExpressionType() == ExpressionType::FUNCTION) {
			return function.Cast<FunctionExpression>().FunctionName();
		}
	}
	return Identifier();
}

//! Collects the names in a FROM clause that a table qualifies, and returns its tables that have the name of a parameter
static identifier_set_t CollectFromClause(TableRef &ref, MacroBodyScope &scope) {
	identifier_set_t tables;
	if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		tables = CollectFromClause(*join.left, scope);
		if (!tables.empty()) {
			// the right side can read the left side
			ParsedExpressionIterator::EnumerateTableRefChildren(
			    *join.right, [&](unique_ptr<ParsedExpression> &child) { CollectTableNames(*child, tables, scope); });
		}
		auto both_sides = CollectFromClause(*join.right, scope);
		both_sides.insert(tables.begin(), tables.end());
		if (join.condition && !both_sides.empty()) {
			CollectTableNames(*join.condition, both_sides, scope);
		}
		if (join.ranking_expression && !both_sides.empty()) {
			CollectTableNames(*join.ranking_expression, both_sides, scope);
		}
		if (join.type != JoinType::SEMI && join.type != JoinType::ANTI) {
			// the query cannot name the right side of a semi or anti join
			tables = std::move(both_sides);
		}
		if (join.alias.empty()) {
			return tables;
		}
		tables.clear();
	}
	auto name = GetTableName(ref);
	if (scope.parameters.HasMatchingBinding(name)) {
		tables.insert(name);
	}
	return tables;
}

static void CollectTableNames(SelectNode &node, MacroBodyScope &scope) {
	if (!node.from_table) {
		return;
	}
	auto tables = CollectFromClause(*node.from_table, scope);
	if (tables.empty()) {
		return;
	}
	auto collect = [&](unique_ptr<ParsedExpression> &expr) {
		if (expr) {
			CollectTableNames(*expr, tables, scope);
		}
	};
	for (auto &expr : node.select_list) {
		collect(expr);
	}
	for (auto &expr : node.groups.group_expressions) {
		collect(expr);
	}
	collect(node.where_clause);
	collect(node.having);
	collect(node.qualify);
	for (auto &modifier : node.modifiers) {
		// the tables are not visible in LIMIT and OFFSET
		if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
			for (auto &order : modifier->Cast<OrderModifier>().orders) {
				collect(order.expression);
			}
		} else if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
			for (auto &target : modifier->Cast<DistinctModifier>().distinct_on_targets) {
				collect(target);
			}
		} else if (modifier->type == ResultModifierType::LIMIT_BY_MODIFIER) {
			for (auto &target : modifier->Cast<LimitByModifier>().targets) {
				collect(target);
			}
		}
	}
}

static void CollectMacroBodyScope(QueryNode &node, MacroBodyScope &scope) {
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &child) { CollectMacroBodyScope(*child, scope); },
	    [&](TableRef &ref) {
		    if (ref.type == TableReferenceType::TABLE_FUNCTION) {
			    scope.not_parameters.insert(*ref.Cast<TableFunctionRef>().function);
		    } else if (ref.type == TableReferenceType::MATCH_RECOGNIZE || ref.type == TableReferenceType::PIVOT) {
			    scope.has_pattern_or_pivot = true;
		    }
	    },
	    [&](QueryNode &child) {
		    if (child.type == QueryNodeType::SELECT_NODE) {
			    CollectTableNames(child.Cast<SelectNode>(), scope);
		    }
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    if (function->type == MacroType::SCALAR_MACRO) {
					    CollectMacroBodyScope(*function->Cast<ScalarMacroFunction>().expression, scope);
				    } else {
					    CollectMacroBodyScope(*function->Cast<TableMacroFunction>().query_node, scope);
				    }
			    }
		    }
	    });
}

bool ExpressionBinder::IsParameterQualifier(const ParsedExpression &expr, const Identifier &name,
                                            const vector<identifier_set_t> &lambda_params) {
	// only in a query of the body, where a table can have the name of the parameter
	if (!macro_body_scope || macro_body_scope->has_pattern_or_pivot || !macro_expansion) {
		return false;
	}
	if (macro_body_scope->not_parameters.count(expr)) {
		return false;
	}
	if (LambdaExpression::IsLambdaParameter(lambda_params, name)) {
		return false;
	}
	return macro_binding->HasMatchingBinding(name);
}

void ExpressionBinder::ReplaceMacroParametersInLambda(FunctionExpression &function,
                                                      vector<identifier_set_t> &lambda_params) {
	for (auto &child : function.GetArgumentsMutable()) {
		if (child.GetExpression().GetExpressionClass() != ExpressionClass::LAMBDA) {
			ReplaceMacroParameters(child.GetExpressionMutable(), lambda_params);
			continue;
		}

		// Special-handling for LHS lambda parameters.
		// We do not replace them, and we add them to the lambda_params vector.
		auto &lambda_expr = child.GetExpressionMutable()->Cast<LambdaExpression>();
		string error_message;
		auto column_ref_expressions = lambda_expr.ExtractColumnRefExpressions(error_message);

		if (!error_message.empty()) {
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
		if (col_ref.GetMacroExpansion().IsValid()) {
			// the binder of the body says what the name is
			return;
		}
		if (LambdaExpression::IsLambdaParameter(lambda_params, col_ref.GetColumnName())) {
			return;
		}

		bool bind_macro_parameter = false;
		if (col_ref.IsQualified()) {
			// the table qualifier is the component directly before the column name
			auto &names = col_ref.ColumnNames();
			if (names[names.size() - 2].StartsWith(DummyBinding::DUMMY_NAME)) {
				bind_macro_parameter = true;
			} else if (IsParameterQualifier(*expr, names[0], lambda_params)) {
				// a field of the parameter, unless a table of the body has its name, which its binder knows
				col_ref.SetMacroExpansion(binder.RegisterMacroExpansion(macro_expansion));
				return;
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
		auto &function = expr->Cast<FunctionExpression>();
		auto &path = function.GetQualifiedName().Path();
		// the binder reads a receiver of one or two parts, so a longer one stays what it is
		if ((path.size() == 2 || path.size() == 3) && IsParameterQualifier(*expr, path[0], lambda_params) &&
		    !IsUnnestFunction(function.FunctionName())) {
			// a method call on the parameter, if the binder of the body finds no function with the qualified name
			function.SetMacroExpansion(binder.RegisterMacroExpansion(macro_expansion));
		}
		// Special-handling for lambdas, which are inside function expressions.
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

//! Ends the scope of a macro body when its outermost query is done
struct MacroBodyScopeGuard {
	MacroBodyScopeGuard(optional_ptr<MacroBodyScope> &slot_p, MacroBodyScope &scope) : slot(slot_p) {
		slot = scope;
	}
	~MacroBodyScopeGuard() {
		slot = nullptr;
	}
	optional_ptr<MacroBodyScope> &slot;
};

void ExpressionBinder::ReplaceMacroParameters(QueryNode &node, vector<identifier_set_t> &lambda_params) {
	// the names are marked in the outermost query of the body and in the queries below it
	MacroBodyScope scope(*macro_binding);
	unique_ptr<MacroBodyScopeGuard> guard;
	if (!macro_body_scope) {
		CollectMacroBodyScope(node, scope);
		guard = make_uniq<MacroBodyScopeGuard>(macro_body_scope, scope);
	}
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &child) { ReplaceMacroParameters(child, lambda_params); },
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
                                                       unique_ptr<ParsedExpression> &result,
                                                       shared_ptr<MacroExpansion> &expansion) {
	// validate the arguments and separate positional and default arguments
	expansion = make_shared_ptr<MacroExpansion>();
	auto &positional_arguments = expansion->arguments;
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

	expansion->binding =
	    MacroFunction::CreateDummyBinding(macro_def, macro_func.name, positional_arguments, named_arguments);
	// an argument is written where the macro is called, which can be the body of another macro
	auto qualifier = CreateColumnQualifier();
	for (auto &argument : expansion->arguments) {
		qualifier->ResolveMacroQualifiers(argument);
	}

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
		macro_binding = expansion->binding.get();
		macro_expansion = expansion;
		auto dummy_binder = Binder::CreateBinder(context);
		// a method call in the body may name a WITH clause macro
		dummy_binder->InheritScopedMacros(binder);
		dummy_binder->macro_binding = expansion->binding.get();
		ExpressionBinder::QualifyColumnNames(*dummy_binder, macro_body);
		vector<identifier_set_t> lambda_params;
		ReplaceMacroParameters(macro_body, lambda_params);
		macro_expansion.reset();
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

//! Makes the expansion of a scalar macro known to the binders below the one that binds the call
struct MacroExpansionScope {
	MacroExpansionScope(Binder &binder_p, shared_ptr<MacroExpansion> expansion)
	    : binder(binder_p), active(expansion->index.IsValid()) {
		if (active) {
			binder.macro_bodies.emplace_back(std::move(expansion), 0U);
		}
	}
	~MacroExpansionScope() {
		if (active) {
			binder.macro_bodies.pop_back();
		}
	}
	Binder &binder;
	//! Whether a name of the body carries the expansion
	bool active;
};

BindResult ExpressionBinder::BindMacro(const FunctionExpression &function, ScalarMacroCatalogEntry &macro_func,
                                       idx_t depth, optional_ptr<const WindowExpression> window) {
	auto stack_checker = StackCheck(function, 3);
	// expanding nested macros can take a long time, allow the query to be interrupted
	context.FastInterruptCheck();

	// unfold the macro expression
	unique_ptr<ParsedExpression> expr;
	shared_ptr<MacroExpansion> expansion;
	auto &member = UnfoldMacroExpression(function, macro_func, window, depth, expr, expansion);
	if (function.IsCatalogOwned()) {
		// the body of a macro called from catalog-owned SQL is catalog-owned too
		Binder::MarkCatalogOwned(*expr);
	}

	// bind the unfolded macro, the binders of the queries in its body see the expansion and this one does not
	MacroExpansionScope expansion_scope(binder, std::move(expansion));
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
