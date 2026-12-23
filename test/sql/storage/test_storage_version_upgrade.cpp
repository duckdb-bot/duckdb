#include "catch.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

constexpr const char *UPGRADE_TEST_INDEX_TYPE = "UPGRADE_TEST_EXTENSION_INDEX";

//! Models an index type provided by an extension, by registering ART under another name.
void RegisterUpgradeTestIndexType(DuckDB &db) {
	auto index_type = ART::GetARTIndexType();
	index_type.name = UPGRADE_TEST_INDEX_TYPE;
	DBConfig::GetConfig(*db.instance).GetIndexTypes().RegisterIndexType(index_type);
}

//! The config of a database that is opened with the given storage version, or with the one of its file.
unique_ptr<DBConfig> GetUpgradeTestConfig(const string &storage_version) {
	auto config = GetTestConfig();
	config->options.checkpoint_wal_size = idx_t(-1);
	config->SetOption(CheckpointOnShutdownSetting::SettingIndex, Value::BOOLEAN(false));
	if (storage_version.empty()) {
		config->options.main_database_options.erase("storage_version");
	} else {
		config->options.main_database_options["storage_version"] = Value(storage_version);
	}
	return config;
}

void RequireStorageVersionTag(Connection &con, const string &expected) {
	auto result =
	    con.Query("SELECT tags['storage_version'] FROM duckdb_databases() WHERE database_name = current_database()");
	REQUIRE(CHECK_COLUMN(result, 0, {Value(expected)}));
}

} // namespace

TEST_CASE("Opening a database with a later storage version writes that version to the file", "[storage][wal]") {
	auto database_path = TestCreatePath("storage_version_upgrade_at_open");
	DeleteDatabase(database_path);

	{
		auto config = GetUpgradeTestConfig("v2.0.0");
		DuckDB db(database_path, config.get());
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE log(i INTEGER PRIMARY KEY)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO log VALUES (1)"));
		REQUIRE_NO_FAIL(con.Query("CHECKPOINT"));
		// Only in the WAL, so that the replay buffers this row in the unbound index.
		REQUIRE_NO_FAIL(con.Query("INSERT INTO log VALUES (2)"));
	}

	{
		auto config = GetUpgradeTestConfig("v2.1.0");
		DuckDB db(database_path, config.get());
		Connection con(db);
		RequireStorageVersionTag(con, "v2.1.0+");
		// A feature of the later version, committed to the WAL only.
		REQUIRE_NO_FAIL(con.Query("CREATE MACRO m(x) RETURNS INTEGER AS x + 1"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO log VALUES (3)"));
	}

	{
		// The file names the later version, so this commit replays into a database of that version.
		auto config = GetUpgradeTestConfig("");
		DuckDB db(database_path, config.get());
		Connection con(db);
		RequireStorageVersionTag(con, "v2.1.0+");
		auto result = con.Query("SELECT count(*), typeof(m(1)) FROM log");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(3)}));
		REQUIRE(CHECK_COLUMN(result, 1, {Value("INTEGER")}));
		// The row that was only in the WAL of the earlier version is in the index.
		auto duplicate = con.Query("INSERT INTO log VALUES (2)");
		REQUIRE(duplicate->HasError());
		REQUIRE_THAT(duplicate->GetError(), Catch::Contains("violates primary key constraint"));
		REQUIRE_NO_FAIL(con.Query("CHECKPOINT"));
	}

	DeleteDatabase(database_path);
}

TEST_CASE("A storage version upgrade keeps buffered replays of an index type that is not loaded", "[storage][wal]") {
	auto database_path = TestCreatePath("storage_version_upgrade_unknown_index_type");
	DeleteDatabase(database_path);

	{
		auto config = GetUpgradeTestConfig("v2.0.0");
		DuckDB db(database_path, config.get());
		RegisterUpgradeTestIndexType(db);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE ext(k INTEGER)"));
		REQUIRE_NO_FAIL(
		    con.Query(StringUtil::Format("CREATE UNIQUE INDEX ext_idx ON ext USING %s (k)", UPGRADE_TEST_INDEX_TYPE)));
		REQUIRE_NO_FAIL(con.Query("CHECKPOINT"));
		// Only in the WAL, so that the replay buffers these rows in the unbound index.
		REQUIRE_NO_FAIL(con.Query("INSERT INTO ext SELECT i FROM range(100) r(i)"));
	}

	{
		// The index type is not loaded, so the upgrade cannot write the file and the WAL stays as it is.
		auto config = GetUpgradeTestConfig("v2.1.0");
		DuckDB db(database_path, config.get());
		Connection con(db);
		auto result = con.Query("SELECT wal_size = '0 bytes' FROM pragma_database_size()");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BOOLEAN(false)}));
	}

	{
		auto config = GetUpgradeTestConfig("v2.1.0");
		DuckDB db(database_path, config.get());
		RegisterUpgradeTestIndexType(db);
		Connection con(db);
		// The unique index kept the rows that were only in the WAL.
		auto duplicate = con.Query("INSERT INTO ext VALUES (50)");
		REQUIRE(duplicate->HasError());
		REQUIRE_THAT(duplicate->GetError(), Catch::Contains("violates unique constraint"));
		// Once the index type is loaded, a checkpoint writes the rows and the later version.
		REQUIRE_NO_FAIL(con.Query("CHECKPOINT"));
	}

	{
		auto config = GetUpgradeTestConfig("");
		DuckDB db(database_path, config.get());
		RegisterUpgradeTestIndexType(db);
		Connection con(db);
		RequireStorageVersionTag(con, "v2.1.0+");
		auto result = con.Query("SELECT count(*) FROM ext");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(100)}));
		auto duplicate = con.Query("INSERT INTO ext VALUES (50)");
		REQUIRE(duplicate->HasError());
		REQUIRE_THAT(duplicate->GetError(), Catch::Contains("violates unique constraint"));
	}

	DeleteDatabase(database_path);
}
