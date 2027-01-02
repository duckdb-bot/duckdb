#include "duckdb/planner/stored_expression_names.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/column_list.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {

//! Calls back for every function and every type that an expression names
struct StoredNameVisitor {
	std::function<void(FunctionExpression &function)> on_function;
	std::function<void(TypeExpression &type)> on_type;

	void Visit(ParsedExpression &expr) const {
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::FUNCTION:
			on_function(expr.Cast<FunctionExpression>());
			break;
		case ExpressionClass::TYPE:
			on_type(expr.Cast<TypeExpression>());
			break;
		case ExpressionClass::CAST:
			// the iterator leaves out the target type
			Visit(expr.Cast<CastExpression>().TargetTypeMutable());
			break;
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { Visit(child); });
	}

	void Visit(ColumnDefinition &column) const {
		Visit(column.GeneratedExpressionMutable());
		auto &type = column.TypeMutable();
		if (type.id() == LogicalTypeId::UNBOUND) {
			auto type_expression = UnboundType::GetTypeExpression(type)->Copy();
			Visit(*type_expression);
			type = LogicalType::UNBOUND(std::move(type_expression));
		}
	}
};

bool StoredExpressionNames::CanStoreEmptyCatalog(Catalog &catalog) {
	if (!catalog.IsDuckCatalog()) {
		return false;
	}
	auto &attached = catalog.GetAttached();
	return !attached.HasStorageManager() || attached.GetStorageManager().GetStorageVersion() >= StorageVersion::V2_0_0;
}

static QualifiedName GetOwnName(CatalogEntry &entry, const Identifier &name) {
	auto path = entry.ParentSchema().GetSchemaPath();
	path.insert(path.begin(), Identifier());
	return QualifiedName(std::move(path), name);
}

//! Looks for the entries of a table's own database that the names in its definition mean. A macro can leave an argument
//! out, so a name that means nothing or two things is no error here, and it loads no extension
class OwnEntryLookup {
public:
	OwnEntryLookup(ClientContext &context, SchemaCatalogEntry &schema)
	    : context(context), catalog(schema.ParentCatalog()), table_binder(Binder::CreateBinder(context)),
	      session_binder(Binder::CreateBinder(context)) {
		table_binder->SetSearchPath(catalog, schema.GetSchemaPath());
	}

	//! A call on a column is qualified as a function with the column as its first argument
	optional_ptr<CatalogEntry> FindFunction(const FunctionExpression &function,
	                                        unique_ptr<FunctionExpression> &qualified) {
		auto name = function.GetQualifiedName();
		if (!BindQualifiers(name)) {
			return nullptr;
		}
		auto lookup = [&](Binder &binder) {
			return ColumnQualifier(binder).QualifyFunction(function, qualified);
		};
		auto entry = Find(CatalogType::SCALAR_FUNCTION_ENTRY, name, lookup);
		if (!entry && !name.Schema().empty()) {
			// the qualifier can be a column
			entry = Find(CatalogType::SCALAR_FUNCTION_ENTRY, QualifiedName(name.Name()), lookup);
		}
		return entry;
	}

	optional_ptr<CatalogEntry> FindType(const QualifiedName &type_name) {
		auto name = type_name;
		if (!BindQualifiers(name)) {
			return nullptr;
		}
		return Find(CatalogType::TYPE_ENTRY, name, [&](Binder &binder) {
			return binder.EntryRetriever().GetEntry(EntryLookupInfo(CatalogType::TYPE_ENTRY, name),
			                                        OnEntryNotFound::RETURN_NULL);
		});
	}

private:
	//! Returns false for a name in another database, and for one that is both a database and a schema
	bool BindQualifiers(QualifiedName &name) {
		auto &path = name.Path();
		if (path.size() > 1) {
			auto database = DatabaseManager::Get(context).GetDatabase(context, path[0]);
			if (database && (&database->GetCatalog() != &catalog || (path.size() == 2 && IsSchema(path[0])))) {
				return false;
			}
		}
		name = Binder::BindTableName(table_binder->EntryRetriever(), name);
		return true;
	}

	bool IsSchema(const Identifier &name) {
		const EntryLookupInfo lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(name));
		return Catalog::GetSchema(table_binder->EntryRetriever(), lookup, OnEntryNotFound::RETURN_NULL) ||
		       Catalog::GetSchema(session_binder->EntryRetriever(), lookup, OnEntryNotFound::RETURN_NULL);
	}

	template <class LOOKUP>
	optional_ptr<CatalogEntry> Find(const CatalogType type, const QualifiedName &name, LOOKUP &&lookup) {
		// a name that the search path of the table does not find is looked up as in the session
		for (auto &binder : {std::ref(*table_binder), std::ref(*session_binder)}) {
			if (!HasEntry(binder, type, name)) {
				continue;
			}
			// another database can come first in the search path, and built-in types have an entry in every schema
			optional_ptr<CatalogEntry> entry = lookup(binder);
			return entry && !entry->internal && &entry->ParentCatalog() == &catalog ? entry : nullptr;
		}
		return nullptr;
	}

	//! Whether the database has an entry that the binder can find for the name
	bool HasEntry(Binder &binder, const CatalogType type, const QualifiedName &name) {
		auto has_entry = [&](const QualifiedName &entry_name) {
			EntryLookupInfo lookup(type, entry_name);
			return catalog.LookupEntry(binder.EntryRetriever(), lookup, OnEntryNotFound::RETURN_NULL).Found();
		};
		if (has_entry(name)) {
			return true;
		}
		auto default_schema = catalog.GetDefaultSchema();
		return name.Catalog().empty() && name.Schema().empty() && default_schema &&
		       has_entry(QualifiedName(Identifier(), *default_schema, name.Name()));
	}

private:
	ClientContext &context;
	Catalog &catalog;
	shared_ptr<Binder> table_binder;
	shared_ptr<Binder> session_binder;
};

void StoredExpressionNames::AddSchemas(ClientContext &context, SchemaCatalogEntry &schema, ColumnList &columns) {
	if (!CanStoreEmptyCatalog(schema.ParentCatalog())) {
		return;
	}
	OwnEntryLookup own_entries(context, schema);
	StoredNameVisitor visitor;
	visitor.on_function = [&](FunctionExpression &function) {
		if (function.IsOperator() || ExpressionBinder::IsUnnestFunction(function.FunctionName())) {
			// an operator stays as written, it is printed without a schema
			return;
		}
		unique_ptr<FunctionExpression> qualified;
		auto entry = own_entries.FindFunction(function, qualified);
		if (!entry) {
			return;
		}
		auto &arguments = function.GetArgumentsMutable();
		if (qualified && qualified->GetArguments().size() > arguments.size()) {
			// a method call has no place for the schema, so the column that it is called on becomes an argument
			auto &path = function.GetQualifiedName().Path();
			if (path.size() != 2 || !columns.ColumnExists(path[0])) {
				return;
			}
			arguments.emplace(arguments.begin(), make_uniq<ColumnRefExpression>(path[0]));
		}
		function.SetQualifiedName(GetOwnName(*entry, function.FunctionName()));
	};
	visitor.on_type = [&](TypeExpression &type) {
		auto entry = own_entries.FindType(type.GetQualifiedName());
		if (entry) {
			type.SetQualifiedName(GetOwnName(*entry, type.GetTypeName()));
		}
	};
	for (idx_t i = 0; i < columns.LogicalColumnCount(); i++) {
		auto &column = columns.GetColumnMutable(LogicalIndex(i));
		if (column.Generated()) {
			visitor.Visit(column);
		}
	}
}

static StoredNameVisitor GetCatalogVisitor(const Catalog &catalog) {
	auto add_catalog = [&catalog](const QualifiedName &name) {
		auto &path = name.Path();
		return path.size() > 2 && path[0].empty() ? name.WithCatalog(catalog.GetName()) : name;
	};
	StoredNameVisitor visitor;
	visitor.on_function = [add_catalog](FunctionExpression &function) {
		function.SetQualifiedName(add_catalog(function.GetQualifiedName()));
	};
	visitor.on_type = [add_catalog](TypeExpression &type) {
		type.SetQualifiedName(add_catalog(type.GetQualifiedName()));
	};
	return visitor;
}

void StoredExpressionNames::AddCatalog(const Catalog &catalog, ParsedExpression &expr) {
	GetCatalogVisitor(catalog).Visit(expr);
}

void StoredExpressionNames::AddCatalog(const Catalog &catalog, ColumnDefinition &column) {
	GetCatalogVisitor(catalog).Visit(column);
}

} // namespace duckdb
