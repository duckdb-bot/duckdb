#include "duckdb/parser/catalog_name_stripper.hpp"

#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"

namespace duckdb {

static void StripCatalogFromName(QualifiedName &name, const Identifier &catalog_name) {
	if (name.Catalog() == catalog_name) {
		name.StripCatalog();
	} else if (name.Catalog().empty() && name.Schema() == catalog_name) {
		name = QualifiedName(Identifier(), Identifier(), name.Name());
	}
}

static void StripUnboundType(LogicalType &type, const Identifier &catalog_name) {
	if (type.id() != LogicalTypeId::UNBOUND) {
		return;
	}
	auto type_expr = UnboundType::GetTypeExpression(type)->Copy();
	CatalogNameStripper::Strip(*type_expr, catalog_name);
	type = LogicalType::UNBOUND(std::move(type_expr));
}

namespace {

//! What is stripped, and what tells a method call on a lambda parameter with the name of the catalog
struct StripInput {
	StripInput(const Identifier &catalog_name_p,
	           optional_ptr<const CatalogNameStripper::function_lookup_t> finds_function_p)
	    : catalog_name(catalog_name_p), finds_function(finds_function_p) {
	}

	const Identifier &catalog_name;
	//! Without it every name that starts with the catalog is stripped
	optional_ptr<const CatalogNameStripper::function_lookup_t> finds_function;
};

} // namespace

static void StripExpression(ParsedExpression &expr, const StripInput &input, bool shadowed);
static void StripQueryNode(QueryNode &node, const StripInput &input, bool shadowed);

static void StripMacro(MacroFunction &macro, const StripInput &input) {
	for (auto &type : macro.types) {
		StripUnboundType(type, input.catalog_name);
	}
	StripUnboundType(macro.return_type, input.catalog_name);
	for (auto &default_param : macro.default_parameters) {
		StripExpression(*default_param.second, input, false);
	}
	if (macro.type == MacroType::SCALAR_MACRO) {
		StripExpression(*macro.Cast<ScalarMacroFunction>().expression, input, false);
	} else if (macro.type == MacroType::TABLE_MACRO) {
		StripQueryNode(*macro.Cast<TableMacroFunction>().query_node, input, false);
	}
}

void CatalogNameStripper::StripMacroFunction(MacroFunction &macro, const Identifier &catalog_name) {
	StripMacro(macro, StripInput(catalog_name, nullptr));
}

void CatalogNameStripper::Strip(QualifiedName &name, const Identifier &catalog_name) {
	StripCatalogFromName(name, catalog_name);
}

//! Whether the lambda has a parameter with the given name. An arrow can be the JSON operator, whose left side
//! is a column, so only a lambda that is written with the keyword counts
static bool HasParameter(const LambdaExpression &lambda, const Identifier &name) {
	if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
		return false;
	}
	string error_message;
	auto parameters = lambda.ExtractColumnRefExpressions(error_message);
	if (!error_message.empty()) {
		return false;
	}
	for (auto &parameter : parameters) {
		if (parameter.get().Cast<ColumnRefExpression>().GetName() == name) {
			return true;
		}
	}
	return false;
}

//! Strips the catalog from an expression. Inside a lambda with a parameter of that name (shadowed), a call with
//! that name as its only qualifier can be a method call on the parameter
static void StripExpression(ParsedExpression &expr, const StripInput &input, bool shadowed) {
	auto &catalog_name = input.catalog_name;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		// Strip the catalog prefix from qualified column references, keeping everything after it.
		// Require at least 3 names: a 2-part ref like "rpc.field" is either table.col or struct-column.field -
		// not catalog-qualified - so stripping would be wrong.
		// Only the catalog is dropped: the parser keeps arbitrarily deep refs in a single ColumnRef, so trailing
		// names may be struct fields (catalog.table.s.a.b -> table.s.a.b) and must be preserved.
		if (col_ref.ColumnNames().size() >= 3 && col_ref.ColumnNames()[0] == catalog_name) {
			auto &names = col_ref.ColumnNamesMutable();
			names.erase(names.begin());
		}
		return;
	}
	case ExpressionClass::SUBQUERY: {
		auto &subquery = expr.Cast<SubqueryExpression>();
		StripQueryNode(*subquery.SubqueryMutable()->node, input, shadowed);
		if (subquery.GetChild()) {
			StripExpression(*subquery.GetChildMutable(), input, shadowed);
		}
		return;
	}
	case ExpressionClass::FUNCTION: {
		auto &func = expr.Cast<FunctionExpression>();
		auto name = func.GetQualifiedName();
		if (shadowed && name.Catalog().empty() && name.Schema() == catalog_name &&
		    (*input.finds_function)(name.Name())) {
			// a method call on the lambda parameter, the receiver becomes the first argument
			func.GetArgumentsMutable().insert(func.GetArgumentsMutable().begin(),
			                                  make_uniq_base<ParsedExpression, ColumnRefExpression>(name.Schema()));
		}
		// keep the whole schema path, which a nested schema makes longer than one schema
		StripCatalogFromName(name, catalog_name);
		func.SetQualifiedName(std::move(name));
		break;
	}
	case ExpressionClass::WINDOW: {
		auto &window = expr.Cast<WindowExpression>();
		auto name = window.GetQualifiedName();
		StripCatalogFromName(name, catalog_name);
		window.SetQualifiedName(std::move(name));
		break;
	}
	case ExpressionClass::LAMBDA:
		shadowed = shadowed || (input.finds_function && HasParameter(expr.Cast<LambdaExpression>(), catalog_name));
		break;
	case ExpressionClass::CAST:
		// the cast target is not an expression child, so the children enumeration below only visits the cast value
		StripExpression(expr.Cast<CastExpression>().TargetTypeMutable(), input, shadowed);
		break;
	case ExpressionClass::TYPE: {
		auto &type_expr = expr.Cast<TypeExpression>();
		if (type_expr.GetCatalog() == catalog_name) {
			type_expr.SetCatalog("");
		} else if (type_expr.GetCatalog().empty() && type_expr.GetSchema() == catalog_name) {
			type_expr.SetSchema("");
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { StripExpression(child, input, shadowed); });
}

void CatalogNameStripper::Strip(ParsedExpression &expr, const Identifier &catalog_name) {
	StripExpression(expr, StripInput(catalog_name, nullptr), false);
}

void CatalogNameStripper::Strip(TableRef &ref, const Identifier &catalog_name) {
	ParsedExpressionIterator::EnumerateTableRefChildren(
	    ref, [&](unique_ptr<ParsedExpression> &expr) { Strip(*expr, catalog_name); },
	    [&](TableRef &child) {
		    if (child.type != TableReferenceType::BASE_TABLE) {
			    return;
		    }
		    auto &base = child.Cast<BaseTableRef>();
		    auto name = base.GetQualifiedName();
		    StripCatalogFromName(name, catalog_name);
		    base.SetQualifiedName(std::move(name));
	    });
}

static void StripQueryNode(QueryNode &node, const StripInput &input, bool shadowed) {
	auto &catalog_name = input.catalog_name;
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &expr) { StripExpression(*expr, input, shadowed); },
	    [&](TableRef &child) {
		    if (child.type != TableReferenceType::BASE_TABLE) {
			    return;
		    }
		    auto &base = child.Cast<BaseTableRef>();
		    auto name = base.GetQualifiedName();
		    StripCatalogFromName(name, catalog_name);
		    base.SetQualifiedName(std::move(name));
	    },
	    [&](QueryNode &child) {
		    if (child.type == QueryNodeType::INSERT_QUERY_NODE) {
			    // the name of the target table is what ToString() serializes - also for an INSERT nested in a CTE
			    StripCatalogFromName(child.Cast<InsertQueryNode>().qualified_name, catalog_name);
		    }
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    StripMacro(*function, input);
			    }
		    }
	    });
}

void CatalogNameStripper::Strip(QueryNode &node, const Identifier &catalog_name) {
	StripQueryNode(node, StripInput(catalog_name, nullptr), false);
}

void CatalogNameStripper::Strip(QueryNode &node, const Identifier &catalog_name,
                                const function_lookup_t &finds_function) {
	StripQueryNode(node, StripInput(catalog_name, &finds_function), false);
}

void CatalogNameStripper::Strip(CreateInfo &info, const Identifier &catalog_name) {
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		// the name is [catalog, parent schemas..., new schema, <empty name>] - the catalog is only ever
		// the leading component, so the two-part fallback must not be applied
		if (info.Cast<CreateSchemaInfo>().SchemaCatalog() == catalog_name) {
			info.StripCatalogQualification();
		}
		return;
	}
	auto name = info.GetQualifiedName();
	StripCatalogFromName(name, catalog_name);
	info.SetQualifiedName(std::move(name));
	// a definition body is shipped verbatim, so any catalog qualifier the user wrote in it still has to go
	switch (info.type) {
	case CatalogType::TABLE_ENTRY: {
		auto &table_info = info.Cast<CreateTableInfo>();
		if (table_info.query) {
			Strip(*table_info.query->node, catalog_name);
		}
		break;
	}
	case CatalogType::VIEW_ENTRY: {
		auto &view_info = info.Cast<CreateViewInfo>();
		if (view_info.query) {
			Strip(*view_info.query->node, catalog_name);
		}
		break;
	}
	case CatalogType::TYPE_ENTRY: {
		auto &type_info = info.Cast<CreateTypeInfo>();
		if (type_info.query && type_info.query->type == StatementType::SELECT_STATEMENT) {
			Strip(*type_info.query->Cast<SelectStatement>().node, catalog_name);
		}
		break;
	}
	case CatalogType::INDEX_ENTRY: {
		auto &index_info = info.Cast<CreateIndexInfo>();
		for (auto &expr : index_info.parsed_expressions) {
			Strip(*expr, catalog_name);
		}
		for (auto &expr : index_info.expressions) {
			Strip(*expr, catalog_name);
		}
		break;
	}
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY: {
		auto &macro_info = info.Cast<CreateMacroInfo>();
		for (auto &macro : macro_info.macros) {
			StripMacroFunction(*macro, catalog_name);
		}
		break;
	}
	default:
		break;
	}
}

void CatalogNameStripper::Strip(AlterInfo &info, const Identifier &catalog_name) {
	auto name = info.GetQualifiedName();
	StripCatalogFromName(name, catalog_name);
	info.SetQualifiedName(std::move(name));
}

void CatalogNameStripper::Strip(SQLStatement &statement, const Identifier &catalog_name) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		Strip(*statement.Cast<SelectStatement>().node, catalog_name);
		break;
	case StatementType::INSERT_STATEMENT:
		Strip(*statement.Cast<InsertStatement>().node, catalog_name);
		break;
	case StatementType::DELETE_STATEMENT:
		Strip(*statement.Cast<DeleteStatement>().node, catalog_name);
		break;
	case StatementType::UPDATE_STATEMENT:
		Strip(*statement.Cast<UpdateStatement>().node, catalog_name);
		break;
	case StatementType::MERGE_INTO_STATEMENT:
		Strip(*statement.Cast<MergeIntoStatement>().node, catalog_name);
		break;
	case StatementType::CREATE_STATEMENT:
		Strip(*statement.Cast<CreateStatement>().info, catalog_name);
		break;
	case StatementType::DROP_STATEMENT: {
		auto &info = *statement.Cast<DropStatement>().info;
		auto name = info.GetQualifiedName();
		StripCatalogFromName(name, catalog_name);
		info.SetQualifiedName(std::move(name));
		break;
	}
	case StatementType::ALTER_STATEMENT:
		Strip(*statement.Cast<AlterStatement>().info, catalog_name);
		break;
	default:
		break;
	}
}

} // namespace duckdb
