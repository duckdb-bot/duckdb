#include "catch.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "test_helpers.hpp"

#include <chrono>
#include <thread>

using namespace duckdb;

TEST_CASE("FORCE CHECKPOINT stops waiting when the database is invalidated", "[interquery]") {
	for (const bool whole_instance : {true, false}) {
		INFO("whole instance " << whole_instance);
		DuckDB db(nullptr);
		Connection con(db);
		Connection checkpointer(db);
		REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS other"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE other.t AS SELECT 1 AS i"));
		// the checkpoint waits for this transaction, which stays open
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("UPDATE other.t SET i = 2"));
		// a checkpoint that waits forever fails with the error of this limit
		REQUIRE_NO_FAIL(checkpointer.Query("SET max_execution_time = 10000"));

		// submitted before the invalidation, so it is not refused as a new statement
		auto checkpoint = checkpointer.Submit("FORCE CHECKPOINT other");
		REQUIRE(!checkpoint->HasError());
		// a worker thread starts to wait in the meantime
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		if (whole_instance) {
			ValidChecker::Invalidate(*db.instance, string("test invalidation"));
		} else {
			DatabaseManager::Get(*db.instance).GetDatabase("other")->Invalidate("of a test", "test invalidation");
		}
		checkpoint->Complete();
		REQUIRE(checkpoint->HasError());
		REQUIRE_THAT(checkpoint->GetError(), Catch::Contains("test invalidation"));
	}
}
