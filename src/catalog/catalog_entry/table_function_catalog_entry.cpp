#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/exception/binder_exception.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/parser/parsed_data/alter_table_function_info.hpp"
#include "duckdb/catalog/catalog.hpp"

namespace duckdb {

constexpr const char *TableFunctionCatalogEntry::Name;

TableFunctionCatalogEntry::TableFunctionCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema,
                                                     CreateTableFunctionInfo &info)
    : FunctionEntry(CatalogType::TABLE_FUNCTION_ENTRY, catalog, schema, info), functions(std::move(info.functions)) {
	D_ASSERT(this->functions.Size() > 0);
	functions.name = name;
	functions.ApplyToFunctions([&](TableFunction &function) { FinalizeFunction(function); });
}

void TableFunctionCatalogEntry::FinalizeFunction(TableFunction &function) const {
	function.SetQualifiedName(schema.GetQualifiedName(name));
}

unique_ptr<CatalogEntry> TableFunctionCatalogEntry::AlterEntry(CatalogTransaction transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_TABLE_FUNCTION) {
		throw InternalException("Attempting to alter TableFunctionCatalogEntry with unsupported alter type");
	}
	auto &function_info = info.Cast<AlterTableFunctionInfo>();
	if (function_info.alter_table_function_type != AlterTableFunctionType::ADD_FUNCTION_OVERLOADS) {
		throw InternalException(
		    "Attempting to alter TableFunctionCatalogEntry with unsupported alter table function type");
	}
	auto &add_overloads = function_info.Cast<AddTableFunctionOverloadInfo>();

	TableFunctionSet new_overloads = add_overloads.new_overloads;
	new_overloads.ApplyToFunctions([&](TableFunction &function) { FinalizeFunction(function); });
	TableFunctionSet new_set = functions;
	if (!new_set.MergeFunctionSet(new_overloads)) {
		throw BinderException("Failed to add new function overloads to function %s: function already exists", name);
	}
	auto new_descriptions = descriptions;
	new_descriptions.insert(new_descriptions.end(), add_overloads.new_descriptions.begin(),
	                        add_overloads.new_descriptions.end());
	if (!transaction.transaction) {
		// outside of a transaction there is no older version to keep, so the overloads are added to this entry and a
		// reference to it, like the one a binder holds while it binds the parameters of a call, stays valid
		lock_guard<mutex> write_lock(catalog.Cast<DuckCatalog>().GetWriteLock());
		functions = std::move(new_set);
		descriptions = std::move(new_descriptions);
		return nullptr;
	}
	CreateTableFunctionInfo new_info(std::move(new_set));
	new_info.internal = internal;
	new_info.descriptions = std::move(new_descriptions);
	return make_uniq<TableFunctionCatalogEntry>(catalog, schema, new_info);
}

} // namespace duckdb
