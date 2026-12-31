#include "catch.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

//! Mimics the view of an extension's catalog that was written by another engine
class OtherEngineView : public ViewCatalogEntry {
public:
	OtherEngineView(Catalog &catalog, SchemaCatalogEntry &schema, CreateViewInfo &info)
	    : ViewCatalogEntry(catalog, schema, info) {
	}

	string ToSQL() const override {
		return "the text of the other engine";
	}
};

class OtherEngineCatalog : public DuckCatalog {
public:
	explicit OtherEngineCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

	bool IsDuckCatalog() override {
		return is_duck_catalog;
	}

	//! Only the listing of the views sees another catalog
	bool is_duck_catalog = true;
};

struct OtherEngineStorageExtension : StorageExtension {
	OtherEngineStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, OtherEngineCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("duckdb_views prints a view without a parsed query as its catalog does", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "other_engine", make_shared_ptr<OtherEngineStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'other' (TYPE other_engine)"));

	con.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*con.context, "other").Cast<OtherEngineCatalog>();
	auto &schema = catalog.GetSchema(*con.context, Identifier::DefaultSchema()).Cast<DuckSchemaEntry>();
	MetaTransaction::Get(*con.context)
	    .ModifyDatabase(*con.context, catalog.GetAttached(), DatabaseModificationType::CREATE_CATALOG_ENTRY);
	CreateViewInfo info(schema, "v");
	schema.AddEntry(catalog.GetCatalogTransaction(*con.context), make_uniq<OtherEngineView>(catalog, schema, info),
	                OnCreateConflict::ERROR_ON_CONFLICT);
	con.Commit();

	catalog.is_duck_catalog = false;
	auto result = con.Query("SELECT view_name, sql FROM duckdb_views() WHERE database_name = 'other'");
	catalog.is_duck_catalog = true;
	REQUIRE(CHECK_COLUMN(result, 0, {"v"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"the text of the other engine"}));
}
