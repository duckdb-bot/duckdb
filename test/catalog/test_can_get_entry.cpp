#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension_helper.hpp"

using namespace duckdb;

namespace {

bool CanGetFunction(Connection &con, const QualifiedName &name) {
	bool result = false;
	con.context->RunFunctionInTransaction([&]() {
		CatalogEntryRetriever retriever(*con.context);
		result = Catalog::CanGetEntry(retriever, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, name));
	});
	return result;
}

} // namespace

TEST_CASE("A lookup that loads no extension tells whether GetEntry finds the entry", "[catalog]") {
	DuckDB db(nullptr);
	Connection con(db);
	// html_escape is a function of the inet extension, which registers it in the default schema of the system catalog
	const bool can_load_inet =
	    !db.ExtensionIsLoaded("inet") && ExtensionHelper::CanAutoloadExtension(*db.instance, "inet");
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO s.twice(x) AS x || x"));
	REQUIRE_NO_FAIL(con.Query("SET autoinstall_known_extensions = false"));

	SECTION("an entry that the catalog holds") {
		REQUIRE(CanGetFunction(con, QualifiedName("lower")));
		REQUIRE(CanGetFunction(con, QualifiedName(Identifier(), "main", "lower")));
		REQUIRE(CanGetFunction(con, QualifiedName(Identifier(), "s", "twice")));
		REQUIRE(!CanGetFunction(con, QualifiedName(Identifier(), "s", "lower")));
		REQUIRE(!CanGetFunction(con, QualifiedName("no_such_function")));
	}
	SECTION("an entry of an extension that is not loaded") {
		if (!can_load_inet) {
			return;
		}
		REQUIRE_NO_FAIL(con.Query("SET autoload_known_extensions = false"));
		REQUIRE(!CanGetFunction(con, QualifiedName("html_escape")));
		REQUIRE_NO_FAIL(con.Query("SET autoload_known_extensions = true"));
		REQUIRE(CanGetFunction(con, QualifiedName("html_escape")));
		REQUIRE(CanGetFunction(con, QualifiedName(Identifier(), "main", "html_escape")));
		REQUIRE(CanGetFunction(con, QualifiedName("system", "main", "html_escape")));
		REQUIRE(CanGetFunction(con, QualifiedName("system", Identifier(), "html_escape")));
		REQUIRE(!CanGetFunction(con, QualifiedName(Identifier(), "s", "html_escape")));
		REQUIRE(!CanGetFunction(con, QualifiedName("memory", "main", "html_escape")));
		REQUIRE(!db.ExtensionIsLoaded("inet"));
	}
	SECTION("a search path with a database that is no longer attached") {
		REQUIRE_NO_FAIL(con.Query("SET autoload_known_extensions = true"));
		REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS gone"));
		REQUIRE_NO_FAIL(con.Query("SET search_path = 'memory.main,gone.main'"));
		REQUIRE_NO_FAIL(con.Query("DETACH gone"));
		// GetEntry finds nothing through such a path, also behind the load of an extension
		REQUIRE(!CanGetFunction(con, QualifiedName("lower")));
		if (can_load_inet) {
			REQUIRE(!CanGetFunction(con, QualifiedName("html_escape")));
			REQUIRE(!db.ExtensionIsLoaded("inet"));
		}
	}
}
