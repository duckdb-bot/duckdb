#include "duckdb/catalog/stored_lambda_rewriter.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

static EntryLookupInfo ScalarFunctionLookup(const QualifiedName &name) {
	return EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, name);
}

StoredLambdaRewriter::StoredLambdaRewriter(ClientContext &context) : context(context), retriever(context) {
}

void StoredLambdaRewriter::Rewrite(CreateInfo &info) {
	if (info.type == CatalogType::VIEW_ENTRY) {
		Rewrite(*info.Cast<CreateViewInfo>().query->node);
	} else if (info.type == CatalogType::MACRO_ENTRY || info.type == CatalogType::TABLE_MACRO_ENTRY) {
		for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
			if (macro->type == MacroType::TABLE_MACRO) {
				Rewrite(*macro->Cast<TableMacroFunction>().query_node);
			} else {
				Rewrite(*macro->Cast<ScalarMacroFunction>().expression);
			}
		}
	}
}

void StoredLambdaRewriter::Rewrite(QueryNode &query) {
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
		if (table_calls.find(*expr) == table_calls.end()) {
			Rewrite(*expr);
			return;
		}
		// no table function takes a lambda
		ParsedExpressionIterator::EnumerateChildren(*expr, [&](ParsedExpression &child) { Rewrite(child); });
	});
}

void StoredLambdaRewriter::Rewrite(ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		Rewrite(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node);
	} else if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		RewriteArguments(expr.Cast<FunctionExpression>());
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { Rewrite(child); });
}

void StoredLambdaRewriter::RewriteArguments(FunctionExpression &call) {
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
		if (error_message.empty() && TakesLambda(call.GetQualifiedName(), i)) {
			lambda.GetLambdaSyntaxTypeMutable() = LambdaSyntaxType::LAMBDA_KEYWORD;
		}
	}
}

bool StoredLambdaRewriter::TakesLambda(const QualifiedName &name, idx_t argument_idx) {
	const QualifiedName function_name(name.Name());
	auto function = Catalog::GetSystemCatalog(context)
	                    .LookupEntry(retriever, ScalarFunctionLookup(function_name), OnEntryNotFound::RETURN_NULL)
	                    .entry;
	if (!function || function->type != CatalogType::SCALAR_FUNCTION_ENTRY ||
	    !function->Cast<ScalarFunctionCatalogEntry>().functions.functions.front()->HasBindLambdaCallback()) {
		return false;
	}
	if (HasMacro(function_name) || Lookup(function_name) != function) {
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
	return argument_idx == (function->name == "invoke" ? 0 : 1);
}

bool StoredLambdaRewriter::HasMacro(const QualifiedName &name) {
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		auto &catalog = database->GetCatalog();
		if (!catalog.IsDuckCatalog() || catalog.IsSystemCatalog()) {
			continue;
		}
		auto transaction = catalog.GetCatalogTransaction(context);
		for (auto &schema : catalog.GetSchemas(context)) {
			if (schema.get().LookupEntry(transaction, ScalarFunctionLookup(name))) {
				return true;
			}
		}
	}
	return false;
}

optional_ptr<CatalogEntry> StoredLambdaRewriter::Lookup(const QualifiedName &name) {
	return retriever.GetEntry(ScalarFunctionLookup(name), OnEntryNotFound::RETURN_NULL);
}

} // namespace duckdb
