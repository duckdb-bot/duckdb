#include "duckdb/catalog/database_name_updater.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/default/default_types.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {

static bool IsBuiltInType(CatalogType type, const Identifier &name) {
	return type == CatalogType::TYPE_ENTRY && DefaultTypeGenerator::GetDefaultType(name) != LogicalTypeId::INVALID;
}

static bool HasExpressions(const TableCatalogEntry &table) {
	for (auto &column : table.GetColumns().Logical()) {
		if (column.Generated() || column.HasDefaultValue()) {
			return true;
		}
	}
	for (auto &constraint : table.GetConstraints()) {
		if (constraint->type == ConstraintType::CHECK) {
			return true;
		}
	}
	return false;
}

DatabaseNameUpdater::DatabaseNameUpdater(Catalog &catalog, CatalogTransaction transaction)
    : catalog(catalog), transaction(transaction) {
}

bool DatabaseNameUpdater::IsRenamed(const Catalog &catalog, const Identifier &stored_database) {
	return !stored_database.empty() && stored_database != catalog.GetName();
}

DatabaseNameUpdater::NameContext DatabaseNameUpdater::GetContext(TableCatalogEntry &table,
                                                                 const Identifier &stored_database) {
	const bool has_methods = table.name == stored_database || table.ColumnExists(stored_database);
	return {stored_database, table.schema, has_methods};
}

void DatabaseNameUpdater::Update(DuckTableEntry &table, const Identifier &stored_database) {
	if (!IsRenamed(catalog, stored_database) || !HasExpressions(table)) {
		return;
	}
	auto context = GetContext(table, stored_database);
	auto info = table.GetInfo();
	auto &table_info = info->Cast<CreateTableInfo>();
	for (idx_t i = 0; i < table_info.columns.LogicalColumnCount(); i++) {
		UpdateColumn(table_info.columns.GetColumnMutable(LogicalIndex(i)), context);
	}
	for (auto &constraint : table_info.constraints) {
		if (constraint->type == ConstraintType::CHECK) {
			UpdateExpression(*constraint->Cast<CheckConstraint>().expression, context);
		}
	}
	// the entry gets the updated names, and the info the ones of the file
	table.SwapDefinition(table_info);
	info->SetQualifiedName(info->GetQualifiedName().WithCatalog(stored_database));
	table.stored_info = std::move(info);
}

void DatabaseNameUpdater::Update(IndexCatalogEntry &index, CreateIndexInfo &info, const Identifier &stored_database) {
	if (!IsRenamed(catalog, stored_database)) {
		return;
	}
	auto stored_info = index.GetInfo();
	stored_info->SetQualifiedName(stored_info->GetQualifiedName().WithCatalog(stored_database));
	index.stored_info = std::move(stored_info);
	auto table = index.schema.GetEntry(transaction, CatalogType::TABLE_ENTRY, index.GetTableName());
	auto context = GetContext(table->Cast<TableCatalogEntry>(), stored_database);
	index.parsed_expressions.clear();
	for (auto &expr : info.parsed_expressions) {
		UpdateExpression(*expr, context);
		index.parsed_expressions.push_back(expr->Copy());
	}
}

void DatabaseNameUpdater::Update(AlterInfo &info) {
	auto stored_database = info.GetQualifiedName().Catalog();
	if (info.type != AlterType::ALTER_TABLE || !IsRenamed(catalog, stored_database)) {
		return;
	}
	auto &schema = catalog.GetEntrySchema(transaction, info.GetQualifiedName());
	auto entry = schema.GetEntry(transaction, CatalogType::TABLE_ENTRY, info.GetQualifiedName().Name());
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto context = GetContext(entry->Cast<TableCatalogEntry>(), stored_database);
	switch (info.Cast<AlterTableInfo>().alter_table_type) {
	case AlterTableType::ADD_COLUMN:
		UpdateColumn(info.Cast<AddColumnInfo>().new_column, context);
		break;
	case AlterTableType::ADD_FIELD:
		UpdateColumn(info.Cast<AddFieldInfo>().new_field, context);
		break;
	case AlterTableType::SET_DEFAULT: {
		auto &expression = info.Cast<SetDefaultInfo>().expression;
		if (expression) {
			UpdateExpression(*expression, context);
		}
		break;
	}
	case AlterTableType::ALTER_COLUMN_TYPE: {
		auto &expression = info.Cast<ChangeColumnTypeInfo>().expression;
		if (expression) {
			UpdateExpression(*expression, context);
		}
		break;
	}
	default:
		break;
	}
}

void DatabaseNameUpdater::UpdateColumn(ColumnDefinition &column, const NameContext &context) {
	if (column.Generated()) {
		if (column.HasGeneratedExpression()) {
			UpdateExpression(column.GeneratedExpressionMutable(), context);
		}
	} else if (column.HasDefaultValue()) {
		UpdateExpression(column.DefaultValueMutable(), context);
	}
}

void DatabaseNameUpdater::UpdateExpression(ParsedExpression &expr, const NameContext &context) {
	auto child_context = context;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		UpdateSequence(function, context);
		UpdateName(CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedNameMutable(), context);
		break;
	}
	case ExpressionClass::CAST:
		// the target type is no child of the cast
		UpdateExpression(expr.Cast<CastExpression>().TargetTypeMutable(), context);
		break;
	case ExpressionClass::TYPE:
		UpdateName(CatalogType::TYPE_ENTRY, expr.Cast<TypeExpression>().GetQualifiedNameMutable(), context);
		break;
	case ExpressionClass::LAMBDA: {
		string error_message;
		for (auto &parameter : expr.Cast<LambdaExpression>().ExtractColumnRefExpressions(error_message)) {
			if (parameter.get().Cast<ColumnRefExpression>().GetColumnName() == context.stored_database) {
				child_context.has_methods = true;
			}
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { UpdateExpression(child, child_context); });
}

void DatabaseNameUpdater::UpdateSequence(FunctionExpression &function, const NameContext &context) {
	auto &name = function.GetQualifiedName();
	auto &arguments = function.GetArgumentsMutable();
	if (name.Path().size() > 1 || (name.Name() != "nextval" && name.Name() != "currval" && name.Name() != "setval") ||
	    arguments.empty() || arguments[0].GetExpression().GetExpressionClass() != ExpressionClass::CONSTANT) {
		return;
	}
	auto &literal = arguments[0].GetExpression().Cast<ConstantExpression>().GetLiteral();
	QualifiedName sequence;
	string error;
	if (literal.kind == LiteralKind::STRING && QualifiedName::TryParse(literal.text, sequence, error) &&
	    UpdateName(CatalogType::SEQUENCE_ENTRY, sequence, context) && !GetSequenceMacros().count(name.Name())) {
		arguments[0].GetExpressionMutable() = ConstantExpression::String(sequence.ToString());
	}
}

const identifier_set_t &DatabaseNameUpdater::GetSequenceMacros() {
	if (!sequence_macros) {
		sequence_macros = identifier_set_t();
		catalog.Cast<DuckCatalog>().ScanSchemas(VisibilityBound::IncludingUncommitted(), [&](DuckSchemaEntry &schema) {
			for (auto function_name : {"nextval", "currval", "setval"}) {
				if (schema.GetEntry(transaction, CatalogType::SCALAR_FUNCTION_ENTRY, function_name)) {
					sequence_macros->insert(function_name);
				}
			}
		});
	}
	return *sequence_macros;
}

bool DatabaseNameUpdater::UpdateName(CatalogType type, QualifiedName &name, const NameContext &context) const {
	auto path = name.Path();
	if (path.size() < 2 || path[0] != context.stored_database) {
		return false;
	}
	vector<Identifier> schema_path(path.begin() + 1, path.end() - 1);
	if (schema_path.empty()) {
		// a short name can also be a method call, or lead to a schema with the old name
		if ((type == CatalogType::SCALAR_FUNCTION_ENTRY && context.has_methods) ||
		    HasEntry(type, {context.stored_database}, path.back())) {
			return false;
		}
		schema_path = context.schema.GetSchemaPath();
		if (!HasEntry(type, schema_path, path.back())) {
			schema_path = {DEFAULT_SCHEMA};
		}
	}
	if (!HasEntry(type, schema_path, path.back())) {
		return false;
	}
	// the full path cannot be mistaken for a schema or a column with the present name
	schema_path.insert(schema_path.begin(), catalog.GetName());
	schema_path.push_back(path.back());
	name = QualifiedName::FromPath(std::move(schema_path));
	return true;
}

bool DatabaseNameUpdater::HasEntry(CatalogType type, const vector<Identifier> &schema_path,
                                   const Identifier &name) const {
	auto schema = catalog.GetSchema(transaction, schema_path, OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		return false;
	}
	// a transaction without a client does not find the built-in types
	return schema->GetEntry(transaction, type, name) || (schema->name == DEFAULT_SCHEMA && IsBuiltInType(type, name));
}

} // namespace duckdb
