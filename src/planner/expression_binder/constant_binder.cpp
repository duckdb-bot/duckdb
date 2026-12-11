#include "duckdb/planner/expression_binder/constant_binder.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {

//! Collects the names in an expression that are no parameter of a lambda written in that expression
static void CollectFreeNames(const ParsedExpression &expr, vector<identifier_set_t> &lambda_params,
                             identifier_set_t &names) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &colref = expr.Cast<ColumnRefExpression>();
		if (!colref.IsQualified() && !LambdaExpression::IsLambdaParameter(lambda_params, colref.GetColumnName())) {
			names.insert(colref.GetColumnName());
		}
		return;
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda = expr.Cast<LambdaExpression>();
		if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
			// an arrow can be the JSON operator, whose left side is an ordinary expression
			break;
		}
		string error_message;
		auto parameters = lambda.ExtractColumnRefExpressions(error_message);
		if (!error_message.empty()) {
			break;
		}
		lambda_params.emplace_back();
		for (auto &parameter : parameters) {
			lambda_params.back().insert(parameter.get().Cast<ColumnRefExpression>().GetColumnName());
		}
		CollectFreeNames(lambda.Right(), lambda_params, names);
		lambda_params.pop_back();
		return;
	}
	case ExpressionClass::FUNCTION: {
		// the lone qualifier of a call can be the receiver of a dot call
		auto &name = expr.Cast<FunctionExpression>().GetQualifiedName();
		if (name.Catalog().empty() && !name.Schema().empty() &&
		    !LambdaExpression::IsLambdaParameter(lambda_params, name.Schema())) {
			names.insert(name.Schema());
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CollectFreeNames(child, lambda_params, names); });
}

ConstantBinder::ConstantBinder(Binder &binder, ClientContext &context, string clause)
    : ExpressionBinder(binder, context), clause(std::move(clause)) {
}

BindResult ConstantBinder::BindExpression(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth, bool root_expression) {
	auto &expr = *expr_ptr;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &colref = expr.Cast<ColumnRefExpression>();
		if (!colref.IsQualified()) {
			auto value_function = GetSQLValueFunction(colref.GetColumnName());
			if (value_function) {
				expr_ptr = std::move(value_function);
				return BindExpression(expr_ptr, depth, root_expression);
			}
			// a parameter of an enclosing lambda is no column, unless the name comes from the argument of a macro
			if (macro_argument_names.find(colref.GetColumnName()) == macro_argument_names.end()) {
				auto lambda_ref = LambdaRefExpression::FindMatchingBinding(lambda_bindings, colref.GetColumnName());
				if (lambda_ref) {
					return BindExpression(lambda_ref, depth, root_expression);
				}
			}
		}
		throw BinderException::Unsupported(expr, clause + " cannot contain column names");
	}
	case ExpressionClass::POSITIONAL_REFERENCE:
		throw BinderException::Unsupported(expr, clause + " cannot contain positional references");
	case ExpressionClass::SUBQUERY:
		throw BinderException(clause + " cannot contain subqueries");
	case ExpressionClass::DEFAULT:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain DEFAULT clause");
	case ExpressionClass::WINDOW:
		return BindUnsupportedExpression(expr, depth, clause + " cannot contain window functions!");
	default:
		return ExpressionBinder::BindExpression(expr_ptr, depth);
	}
}

BindResult ConstantBinder::BindMacro(FunctionExpression &function, ScalarMacroCatalogEntry &macro, idx_t depth,
                                     unique_ptr<ParsedExpression> &expr) {
	// the names of the enclosing macro calls come back when this call has been bound
	struct EnclosingNames {
		explicit EnclosingNames(identifier_set_t &names_p) : names(names_p), enclosing(names_p) {
		}
		~EnclosingNames() {
			names = std::move(enclosing);
		}
		identifier_set_t &names;
		identifier_set_t enclosing;
	};
	EnclosingNames enclosing_names(macro_argument_names);
	// a name written in an argument is read where the call is written, not inside the macro
	for (auto &argument : function.GetArguments()) {
		identifier_set_t names;
		vector<identifier_set_t> lambda_params;
		CollectFreeNames(argument.GetExpression(), lambda_params, names);
		for (auto &name : names) {
			if (!LambdaRefExpression::FindMatchingBinding(lambda_bindings, name)) {
				macro_argument_names.insert(name);
			}
		}
	}
	return ExpressionBinder::BindMacro(function, macro, depth, expr);
}

string ConstantBinder::UnsupportedAggregateMessage() {
	return clause + " cannot contain aggregates!";
}

} // namespace duckdb
