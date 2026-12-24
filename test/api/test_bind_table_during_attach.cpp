#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! A catalog that binds a table definition while it is attached, as a catalog of remote tables does
class AttachBindingCatalog : public DuckCatalog {
public:
	explicit AttachBindingCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::Initialize;

	void Initialize(optional_ptr<ClientContext> context, bool load_builtin) override {
		DuckCatalog::Initialize(load_builtin);
		Parser parser(*context);
		parser.ParseQuery("CREATE TABLE t (s VARCHAR CHECK (length(s) < 3))");
		auto &create = parser.statements[0]->Cast<CreateStatement>();
		auto &schema = GetSchema(CatalogTransaction::GetSystemTransaction(GetDatabase()), Identifier::DefaultSchema());
		Binder::CreateBinder(*context)->BindCreateTableInfo(std::move(create.info), schema);
	}
};

struct AttachBindingStorageExtension : StorageExtension {
	AttachBindingStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, AttachBindingCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("A table with a CHECK constraint binds while its catalog is being attached", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "attach_binding", make_shared_ptr<AttachBindingStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	// no database of that name exists yet when the constraint is bound, so its names come from the session
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS remote (TYPE attach_binding)"));

	// a database that is replaced under its name is another catalog, and the constraint does not find its macros
	REQUIRE_NO_FAIL(con.Query("DETACH remote"));
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS remote"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO remote.main.length(a, b) AS a"));
	REQUIRE_NO_FAIL(con.Query("ATTACH OR REPLACE ':memory:' AS remote (TYPE attach_binding)"));
}
