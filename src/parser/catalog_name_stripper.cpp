#include "duckdb/parser/catalog_name_stripper.hpp"

#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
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

namespace {

//! What a strip carries through the parse tree
struct StripState {
	const Identifier &catalog_name;
	//! Called for the name of every table reference before it is stripped, if set
	optional_ptr<const CatalogNameStripper::table_name_callback_t> table_name_callback;
};

} // namespace

static void StripCatalogFromName(QualifiedName &name, const Identifier &catalog_name) {
	if (name.Catalog() == catalog_name) {
		name.StripCatalog();
	} else if (name.Catalog().empty() && name.Schema() == catalog_name) {
		name = QualifiedName(Identifier(), Identifier(), name.Name());
	}
}

static void Strip(ParsedExpression &expr, const StripState &state);
static void Strip(QueryNode &node, const StripState &state);

static void StripTableReference(BaseTableRef &base, const StripState &state) {
	auto name = base.GetQualifiedName();
	if (state.table_name_callback) {
		(*state.table_name_callback)(name);
	}
	StripCatalogFromName(name, state.catalog_name);
	base.SetQualifiedName(std::move(name));
}

static void StripUnboundType(LogicalType &type, const StripState &state) {
	if (type.id() != LogicalTypeId::UNBOUND) {
		return;
	}
	auto type_expr = UnboundType::GetTypeExpression(type)->Copy();
	Strip(*type_expr, state);
	type = LogicalType::UNBOUND(std::move(type_expr));
}

static void StripMacroFunction(MacroFunction &macro, const StripState &state) {
	for (auto &type : macro.types) {
		StripUnboundType(type, state);
	}
	StripUnboundType(macro.return_type, state);
	for (auto &default_param : macro.default_parameters) {
		Strip(*default_param.second, state);
	}
	if (macro.type == MacroType::SCALAR_MACRO) {
		Strip(*macro.Cast<ScalarMacroFunction>().expression, state);
	} else if (macro.type == MacroType::TABLE_MACRO) {
		Strip(*macro.Cast<TableMacroFunction>().query_node, state);
	}
}

static void Strip(QualifiedName &name, const StripState &state) {
	StripCatalogFromName(name, state.catalog_name);
}

static void Strip(ParsedExpression &expr, const StripState &state) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		// Strip the catalog prefix from qualified column references, keeping everything after it.
		// Require at least 3 names: a 2-part ref like "rpc.field" is either table.col or struct-column.field -
		// not catalog-qualified - so stripping would be wrong.
		// Only the catalog is dropped: the parser keeps arbitrarily deep refs in a single ColumnRef, so trailing
		// names may be struct fields (catalog.table.s.a.b -> table.s.a.b) and must be preserved.
		if (col_ref.ColumnNames().size() >= 3 && col_ref.ColumnNames()[0] == state.catalog_name) {
			auto &names = col_ref.ColumnNamesMutable();
			names.erase(names.begin());
		}
		return;
	}
	case ExpressionClass::SUBQUERY: {
		auto &subquery = expr.Cast<SubqueryExpression>();
		Strip(*subquery.SubqueryMutable()->node, state);
		if (subquery.GetChild()) {
			Strip(*subquery.GetChildMutable(), state);
		}
		return;
	}
	case ExpressionClass::FUNCTION: {
		auto &func = expr.Cast<FunctionExpression>();
		auto name = func.GetQualifiedName();
		// keep the whole schema path, which a nested schema makes longer than one schema
		StripCatalogFromName(name, state.catalog_name);
		func.SetQualifiedName(std::move(name));
		break;
	}
	case ExpressionClass::WINDOW: {
		auto &window = expr.Cast<WindowExpression>();
		auto name = window.GetQualifiedName();
		StripCatalogFromName(name, state.catalog_name);
		window.SetQualifiedName(std::move(name));
		break;
	}
	case ExpressionClass::CAST:
		// the cast target is not an expression child, so the children enumeration below only visits the cast value
		Strip(expr.Cast<CastExpression>().TargetTypeMutable(), state);
		break;
	case ExpressionClass::TYPE: {
		auto &type_expr = expr.Cast<TypeExpression>();
		if (type_expr.GetCatalog() == state.catalog_name) {
			type_expr.SetCatalog("");
		} else if (type_expr.GetCatalog().empty() && type_expr.GetSchema() == state.catalog_name) {
			type_expr.SetSchema("");
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { Strip(child, state); });
}

static void Strip(TableRef &ref, const StripState &state) {
	ParsedExpressionIterator::EnumerateTableRefChildren(
	    ref, [&](unique_ptr<ParsedExpression> &expr) { Strip(*expr, state); },
	    [&](TableRef &child) {
		    if (child.type != TableReferenceType::BASE_TABLE) {
			    return;
		    }
		    StripTableReference(child.Cast<BaseTableRef>(), state);
	    });
}

static void Strip(QueryNode &node, const StripState &state) {
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &expr) { Strip(*expr, state); },
	    [&](TableRef &child) {
		    if (child.type != TableReferenceType::BASE_TABLE) {
			    return;
		    }
		    StripTableReference(child.Cast<BaseTableRef>(), state);
	    },
	    [&](QueryNode &child) {
		    if (child.type == QueryNodeType::INSERT_QUERY_NODE) {
			    // the name of the target table is what ToString() serializes - also for an INSERT nested in a CTE
			    StripCatalogFromName(child.Cast<InsertQueryNode>().qualified_name, state.catalog_name);
		    }
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    StripMacroFunction(*function, state);
			    }
		    }
	    });
}

static void Strip(CreateInfo &info, const StripState &state) {
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		// the name is [catalog, parent schemas..., new schema, <empty name>] - the catalog is only ever
		// the leading component, so the two-part fallback must not be applied
		if (info.Cast<CreateSchemaInfo>().SchemaCatalog() == state.catalog_name) {
			info.StripCatalogQualification();
		}
		return;
	}
	auto name = info.GetQualifiedName();
	StripCatalogFromName(name, state.catalog_name);
	info.SetQualifiedName(std::move(name));
	// a definition body is shipped verbatim, so any catalog qualifier the user wrote in it still has to go
	switch (info.type) {
	case CatalogType::TABLE_ENTRY: {
		auto &table_info = info.Cast<CreateTableInfo>();
		if (table_info.query) {
			Strip(*table_info.query->node, state);
		}
		break;
	}
	case CatalogType::VIEW_ENTRY: {
		auto &view_info = info.Cast<CreateViewInfo>();
		if (view_info.query) {
			Strip(*view_info.query->node, state);
		}
		break;
	}
	case CatalogType::TYPE_ENTRY: {
		auto &type_info = info.Cast<CreateTypeInfo>();
		if (type_info.query && type_info.query->type == StatementType::SELECT_STATEMENT) {
			Strip(*type_info.query->Cast<SelectStatement>().node, state);
		}
		break;
	}
	case CatalogType::INDEX_ENTRY: {
		auto &index_info = info.Cast<CreateIndexInfo>();
		for (auto &expr : index_info.parsed_expressions) {
			Strip(*expr, state);
		}
		for (auto &expr : index_info.expressions) {
			Strip(*expr, state);
		}
		break;
	}
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY: {
		auto &macro_info = info.Cast<CreateMacroInfo>();
		for (auto &macro : macro_info.macros) {
			StripMacroFunction(*macro, state);
		}
		break;
	}
	default:
		break;
	}
}

static void Strip(AlterInfo &info, const StripState &state) {
	auto name = info.GetQualifiedName();
	StripCatalogFromName(name, state.catalog_name);
	info.SetQualifiedName(std::move(name));
}

static void Strip(SQLStatement &statement, const StripState &state) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		Strip(*statement.Cast<SelectStatement>().node, state);
		break;
	case StatementType::INSERT_STATEMENT:
		Strip(*statement.Cast<InsertStatement>().node, state);
		break;
	case StatementType::DELETE_STATEMENT:
		Strip(*statement.Cast<DeleteStatement>().node, state);
		break;
	case StatementType::UPDATE_STATEMENT:
		Strip(*statement.Cast<UpdateStatement>().node, state);
		break;
	case StatementType::MERGE_INTO_STATEMENT:
		Strip(*statement.Cast<MergeIntoStatement>().node, state);
		break;
	case StatementType::CREATE_STATEMENT:
		Strip(*statement.Cast<CreateStatement>().info, state);
		break;
	case StatementType::DROP_STATEMENT: {
		auto &info = *statement.Cast<DropStatement>().info;
		auto name = info.GetQualifiedName();
		StripCatalogFromName(name, state.catalog_name);
		info.SetQualifiedName(std::move(name));
		break;
	}
	case StatementType::ALTER_STATEMENT:
		Strip(*statement.Cast<AlterStatement>().info, state);
		break;
	default:
		break;
	}
}

void CatalogNameStripper::StripMacroFunction(MacroFunction &macro, const Identifier &catalog_name) {
	duckdb::StripMacroFunction(macro, StripState {catalog_name, nullptr});
}

void CatalogNameStripper::Strip(QualifiedName &name, const Identifier &catalog_name) {
	duckdb::Strip(name, StripState {catalog_name, nullptr});
}

void CatalogNameStripper::Strip(ParsedExpression &expr, const Identifier &catalog_name) {
	duckdb::Strip(expr, StripState {catalog_name, nullptr});
}

void CatalogNameStripper::Strip(TableRef &ref, const Identifier &catalog_name) {
	duckdb::Strip(ref, StripState {catalog_name, nullptr});
}

void CatalogNameStripper::Strip(QueryNode &node, const Identifier &catalog_name) {
	duckdb::Strip(node, StripState {catalog_name, nullptr});
}

void CatalogNameStripper::Strip(QueryNode &node, const Identifier &catalog_name,
                                const table_name_callback_t &table_name_callback) {
	duckdb::Strip(node, StripState {catalog_name, &table_name_callback});
}

void CatalogNameStripper::Strip(CreateInfo &info, const Identifier &catalog_name) {
	duckdb::Strip(info, StripState {catalog_name, nullptr});
}

void CatalogNameStripper::Strip(AlterInfo &info, const Identifier &catalog_name) {
	duckdb::Strip(info, StripState {catalog_name, nullptr});
}

void CatalogNameStripper::Strip(SQLStatement &statement, const Identifier &catalog_name) {
	duckdb::Strip(statement, StripState {catalog_name, nullptr});
}

} // namespace duckdb
