#include "duckdb/execution/operator/schema/physical_alter.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/alter_database_info.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
SourceResultType PhysicalAlter::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                OperatorSourceInput &input) const {
	if (info->type == AlterType::ALTER_DATABASE) {
		auto &db_info = info->Cast<AlterDatabaseInfo>();
		auto &db_manager = DatabaseManager::Get(context.client);
		db_manager.Alter(context.client, db_info);
	} else {
		auto &catalog = Catalog::GetCatalog(context.client, info->GetQualifiedName().Catalog());
		if (entry_not_found) {
			// The statement is bound to change nothing, without the plan that an added constraint needs, and no
			// database is registered as modified. A lookup that finds an entry now is not the one of the binder,
			// and nothing is looked up a second time. The lookup reports a missing entry as the statement asks
			CatalogEntryRetriever retriever(context.client);
			EntryLookupInfo lookup_info(info->GetCatalogType(), info->GetQualifiedName());
			if (catalog.LookupEntry(retriever, lookup_info, info->if_not_found).Found()) {
				throw CatalogException("%s with name %s was not found when the statement was bound, but the "
				                       "database %s has one now. Qualify the name with its database and "
				                       "schema, or prepare the statement again",
				                       CatalogTypeToString(info->GetCatalogType()), info->GetQualifiedName().Name(),
				                       catalog.GetName());
			}
			return SourceResultType::FINISHED;
		}
		catalog.Alter(context.client, *info);
	}
	return SourceResultType::FINISHED;
}

} // namespace duckdb
