#include "duckdb/catalog/stored_lambda_rewriter.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

static EntryLookupInfo ScalarFunctionLookup(const QualifiedName &name) {
	return EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, name);
}

typedef std::function<void(ParsedExpression &expr, CatalogType function_type)> expression_callback_t;

static void VisitExpressions(QueryNode &query, const expression_callback_t &callback);

//! Calls back for an expression and everything in it, with the kind of function that it calls when it is a call
static void VisitExpressions(ParsedExpression &expr, const expression_callback_t &callback,
                             CatalogType function_type = CatalogType::SCALAR_FUNCTION_ENTRY) {
	callback(expr, function_type);
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		VisitExpressions(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, callback);
	}
	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](ParsedExpression &child) { VisitExpressions(child, callback); });
}

static void VisitExpressions(QueryNode &query, const expression_callback_t &callback) {
	reference_set_t<ParsedExpression> table_calls;
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    query, [](unique_ptr<ParsedExpression> &) {},
	    [&](TableRef &ref) {
		    if (ref.type == TableReferenceType::TABLE_FUNCTION) {
			    table_calls.insert(*ref.Cast<TableFunctionRef>().function);
		    }
	    },
	    [](QueryNode &) {});
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(query, [&](unique_ptr<ParsedExpression> &expr) {
		const bool table_call = table_calls.find(*expr) != table_calls.end();
		VisitExpressions(*expr, callback,
		                 table_call ? CatalogType::TABLE_FUNCTION_ENTRY : CatalogType::SCALAR_FUNCTION_ENTRY);
	});
}

template <class CALLBACK>
static void VisitBody(const MacroFunction &macro, CALLBACK &&callback) {
	if (macro.type == MacroType::TABLE_MACRO) {
		callback(*macro.Cast<TableMacroFunction>().query_node);
	} else {
		callback(*macro.Cast<ScalarMacroFunction>().expression);
	}
}

static bool IsMacro(const CatalogEntry &entry) {
	return entry.type == CatalogType::MACRO_ENTRY || entry.type == CatalogType::TABLE_MACRO_ENTRY;
}

//! The name of the function that an expression calls, if it is a call
static optional_ptr<const QualifiedName> GetCalledName(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::FUNCTION:
		return expr.Cast<FunctionExpression>().GetQualifiedName();
	case ExpressionClass::WINDOW:
		return expr.Cast<WindowExpression>().GetQualifiedName();
	default:
		return nullptr;
	}
}

struct StoredLambdaRewriter::LambdaParameters {
	vector<pair<reference<const MacroFunction>, reference<const Identifier>>> parameters;
	reference_set_t<const Identifier> known_parameters;

	void Add(const MacroFunction &macro, const Identifier &parameter) {
		if (known_parameters.insert(parameter).second) {
			parameters.emplace_back(macro, parameter);
		}
	}
};

StoredLambdaRewriter::StoredLambdaRewriter(ClientContext &context) : context(context), retriever(context) {
}

void StoredLambdaRewriter::Rewrite(CreateInfo &info) {
	if (info.type == CatalogType::VIEW_ENTRY) {
		Rewrite(*info.Cast<CreateViewInfo>().query->node);
	} else if (info.type == CatalogType::MACRO_ENTRY || info.type == CatalogType::TABLE_MACRO_ENTRY) {
		for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
			VisitBody(*macro, [&](auto &body) { RewriteLambdas(body); });
		}
	}
}

void StoredLambdaRewriter::Rewrite(QueryNode &query) {
	RewriteLambdas(query);
}

void StoredLambdaRewriter::Rewrite(ParsedExpression &expr) {
	RewriteLambdas(expr);
}

template <class T>
void StoredLambdaRewriter::RewriteLambdas(T &body) {
	vector<reference<LambdaExpression>> macro_lambdas;
	VisitExpressions(body,
	                 [&](ParsedExpression &expr, CatalogType type) { RewriteArguments(expr, type, macro_lambdas); });
	if (macro_lambdas.empty() || ReachesLocalMacros(body)) {
		return;
	}
	for (auto &lambda : macro_lambdas) {
		lambda.get().GetLambdaSyntaxTypeMutable() = LambdaSyntaxType::LAMBDA_KEYWORD;
	}
}

void StoredLambdaRewriter::RewriteArguments(ParsedExpression &expr, CatalogType function_type,
                                            vector<reference<LambdaExpression>> &macro_lambdas) {
	if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return;
	}
	auto &call = expr.Cast<FunctionExpression>();
	for (idx_t i = 0; i < call.GetArguments().size(); i++) {
		auto &argument = *call.GetArgumentsMutable()[i].GetExpressionMutable();
		if (argument.GetExpressionClass() != ExpressionClass::LAMBDA) {
			continue;
		}
		auto &lambda = argument.Cast<LambdaExpression>();
		if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::SINGLE_ARROW_STORAGE) {
			continue;
		}
		string error_message;
		lambda.ExtractColumnRefExpressions(error_message);
		LambdaParameters reached;
		if (!error_message.empty() || !TakesLambda(call, i, function_type, reached) || !AllPassOnLambda(reached)) {
			continue;
		}
		if (reached.parameters.empty()) {
			lambda.GetLambdaSyntaxTypeMutable() = LambdaSyntaxType::LAMBDA_KEYWORD;
		} else {
			macro_lambdas.push_back(lambda);
		}
	}
}

bool StoredLambdaRewriter::AllPassOnLambda(LambdaParameters &reached) {
	// macros that pass the lambda on add parameters
	for (idx_t i = 0; i < reached.parameters.size(); i++) {
		const auto parameter = reached.parameters[i];
		if (!PassesOnLambda(parameter.first, parameter.second, reached)) {
			return false;
		}
	}
	return true;
}

bool StoredLambdaRewriter::TakesLambda(const FunctionExpression &call, idx_t argument_idx, CatalogType function_type,
                                       LambdaParameters &parameters) {
	const EntryLookupInfo lookup(function_type, QualifiedName(call.FunctionName()));
	auto function =
	    Catalog::GetSystemCatalog(context).LookupEntry(retriever, lookup, OnEntryNotFound::RETURN_NULL).entry;
	auto macros = GetMacros(lookup);
	if (macros.empty()) {
		return function && FunctionTakesLambda(*function, call.GetQualifiedName(), argument_idx);
	}
	return !function && MacrosTakeLambda(macros, call, argument_idx, parameters);
}

bool StoredLambdaRewriter::FunctionTakesLambda(CatalogEntry &function, const QualifiedName &name, idx_t argument_idx) {
	if (function.type != CatalogType::SCALAR_FUNCTION_ENTRY ||
	    !function.Cast<ScalarFunctionCatalogEntry>().functions.functions.front()->HasBindLambdaCallback()) {
		return false;
	}
	if (Lookup(QualifiedName(name.Name())) != function) {
		return false;
	}
	if (!name.Schema().empty()) {
		auto entry = Lookup(name);
		if (!entry && name.Catalog().empty()) {
			// a lone qualifier that is no schema can be a database
			entry = Lookup(QualifiedName(name.Schema(), Identifier(), name.Name()));
		}
		if (!entry) {
			// a method call has its first argument as the qualifier
			argument_idx++;
		} else if (entry != function) {
			return false;
		}
	}
	// the list functions take the list before the lambda
	return argument_idx == (function.name == "invoke" ? 0 : 1);
}

//! The parameter that gets an argument of the call, none when the macro cannot take the call
static optional_ptr<const Identifier> GetParameter(const MacroFunction &macro, const FunctionExpression &call,
                                                   idx_t argument_idx, bool is_method_call) {
	auto &arguments = call.GetArguments();
	optional_ptr<const Identifier> result;
	idx_t used_arguments = 0;
	// a method call has its first argument as the qualifier
	for (idx_t i = is_method_call ? 1 : 0; i < macro.parameters.size(); i++) {
		auto &name = macro.parameters[i]->Cast<ColumnRefExpression>().GetColumnName();
		idx_t idx = is_method_call ? i - 1 : i;
		if (idx >= arguments.size() || arguments[idx].HasName()) {
			// named arguments follow the others
			idx = 0;
			while (idx < arguments.size() && !(arguments[idx].HasName() && arguments[idx].GetName() == name)) {
				idx++;
			}
		}
		if (idx < arguments.size()) {
			used_arguments++;
		} else if (macro.default_parameters.find(name) == macro.default_parameters.end()) {
			return nullptr;
		}
		if (idx == argument_idx) {
			result = name;
		}
	}
	return used_arguments == arguments.size() ? result : nullptr;
}

//! Whether the qualifier of a call can be the schema or the database of a macro
static bool CanQualify(const QualifiedName &name, const CatalogEntry &macro) {
	return name.Schema().empty() || name.Schema() == macro.ParentSchema().name ||
	       name.Schema() == macro.ParentCatalog().GetName();
}

//! Whether the qualifier of a call can be the first argument of a macro
static bool CanBeMethodCall(const QualifiedName &name, const CatalogEntry &macro) {
	if (name.Schema().empty() || macro.type != CatalogType::MACRO_ENTRY) {
		return false;
	}
	// a lambda parameter can hide the schema or the database with its name, but not a longer path
	return name.Catalog().empty() || name != macro.ParentSchema().GetQualifiedName(macro.name);
}

bool StoredLambdaRewriter::MacrosTakeLambda(const vector<reference<CatalogEntry>> &macros,
                                            const FunctionExpression &call, idx_t argument_idx,
                                            LambdaParameters &parameters) {
	auto &name = call.GetQualifiedName();
	bool takes_lambda = false;
	const auto add_parameter = [&](const MacroFunction &macro, bool is_method_call) {
		auto parameter = GetParameter(macro, call, argument_idx, is_method_call);
		if (parameter) {
			parameters.Add(macro, *parameter);
			takes_lambda = true;
		}
	};
	for (auto &entry : macros) {
		if (!IsMacro(entry)) {
			return false;
		}
		for (auto &macro : entry.get().Cast<MacroCatalogEntry>().macros) {
			if (CanQualify(name, entry)) {
				add_parameter(*macro, false);
			}
			if (CanBeMethodCall(name, entry)) {
				add_parameter(*macro, true);
			}
		}
	}
	return takes_lambda;
}

static bool IsParameter(const ParsedExpression &expr, const Identifier &parameter) {
	if (expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto &column = expr.Cast<ColumnRefExpression>();
	return !column.IsQualified() && column.GetColumnName() == parameter;
}

template <class T>
bool StoredLambdaRewriter::ReachesLocalMacros(T &body) {
	bool has_local_macros = false;
	vector<reference<const MacroFunction>> macros;
	reference_set_t<const MacroFunction> known_macros;
	const auto search_body = [&](auto &searched) {
		ParsedExpressionIterator::EnumerateQueryNodes(
		    searched, [&](QueryNode &node) { has_local_macros = has_local_macros || !node.cte_map.macros.empty(); });
		VisitExpressions(searched, [&](ParsedExpression &expr, CatalogType function_type) {
			auto name = GetCalledName(expr);
			if (!name) {
				return;
			}
			for (auto &entry : GetMacros(EntryLookupInfo(function_type, QualifiedName(name->Name())))) {
				if (!IsMacro(entry)) {
					continue;
				}
				for (auto &macro : entry.get().Cast<MacroCatalogEntry>().macros) {
					if (known_macros.insert(*macro).second) {
						macros.push_back(*macro);
					}
				}
			}
		});
	};
	search_body(body);
	for (idx_t i = 0; i < macros.size() && !has_local_macros; i++) {
		VisitBody(macros[i], search_body);
	}
	return has_local_macros;
}

bool StoredLambdaRewriter::PassesOnLambda(const MacroFunction &macro, const Identifier &parameter,
                                          LambdaParameters &parameters) {
	idx_t uses = 0;
	idx_t lambda_uses = 0;
	const expression_callback_t count_uses = [&](ParsedExpression &expr, CatalogType function_type) {
		// the first of several names can be the parameter as well, with a field of its value
		if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF &&
		    expr.Cast<ColumnRefExpression>().ColumnNames()[0] == parameter) {
			uses++;
		}
		// a method call has its first argument in front of the name
		auto name = GetCalledName(expr);
		if (name && name->Path().size() > 1 && name->Path()[0] == parameter) {
			uses++;
		}
		if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
			return;
		}
		auto &call = expr.Cast<FunctionExpression>();
		for (idx_t i = 0; i < call.GetArguments().size(); i++) {
			if (IsParameter(call.GetArguments()[i].GetExpression(), parameter) &&
			    TakesLambda(call, i, function_type, parameters)) {
				lambda_uses++;
			}
		}
	};
	VisitBody(macro, [&](auto &body) { VisitExpressions(body, count_uses); });
	// an arrow that is also used as a value has to stay one
	return uses > 0 && uses == lambda_uses;
}

vector<reference<CatalogEntry>> StoredLambdaRewriter::GetMacros(const EntryLookupInfo &lookup) {
	vector<reference<CatalogEntry>> result;
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		auto &catalog = database->GetCatalog();
		if (!catalog.IsDuckCatalog() || catalog.IsSystemCatalog()) {
			continue;
		}
		auto transaction = catalog.GetCatalogTransaction(context);
		for (auto &schema : catalog.GetSchemas(context)) {
			auto entry = schema.get().LookupEntry(transaction, lookup);
			if (entry) {
				result.push_back(*entry);
			}
		}
	}
	return result;
}

optional_ptr<CatalogEntry> StoredLambdaRewriter::Lookup(const QualifiedName &name) {
	return retriever.GetEntry(ScalarFunctionLookup(name), OnEntryNotFound::RETURN_NULL);
}

} // namespace duckdb
