#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <atomic>

using namespace duckdb;

namespace {

//! Switches optimistic writes on from another connection, once, when the test has armed it
struct SwitchOnWrites : public ScalarFunctionInfo {
	explicit SwitchOnWrites(Connection &setter_p) : setter(setter_p) {
	}

	Connection &setter;
	std::atomic<bool> armed {false};
	duckdb::unique_ptr<QueryResult> switched;
};

void SwitchOnExec(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &function = state.expr.Cast<BoundFunctionExpression>().Function();
	auto &info = function.GetExtraFunctionInfo().Cast<SwitchOnWrites>();
	if (info.armed.exchange(false)) {
		info.switched = info.setter.Query("SET enable_optimistic_write = true");
	}
	result.Reference(args.data[0]);
}

} // namespace

TEST_CASE("A commit writes no row groups when optimistic writes are switched on while it runs", "[storage]") {
	auto path = TestCreatePath("optimistic_write_switched_on_in_commit.db");
	DeleteDatabase(path);
	auto config = GetTestConfig();
	{
		DuckDB db(path, config.get());
		Connection con(db);
		Connection setter(db);
		// the commit writes the WAL and does not checkpoint
		REQUIRE_NO_FAIL(con.Query("SET wal_autocheckpoint = '1TB'"));
		REQUIRE_NO_FAIL(con.Query("SET enable_optimistic_write = false"));

		auto switch_on = make_shared_ptr<SwitchOnWrites>(setter);
		ScalarFunction function("switch_on_writes", {LogicalType::INTEGER}, LogicalType::INTEGER, SwitchOnExec);
		function.SetExtraFunctionInfo(switch_on);
		CreateScalarFunctionInfo info(function);
		con.context->RunFunctionInTransaction(
		    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });

		// the index append of the table that the commit flushes first switches the setting on for the second
		for (auto &table : {string("t1"), string("t2")}) {
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + table + " (i INTEGER)"));
			REQUIRE_NO_FAIL(con.Query("CREATE INDEX " + table + "_idx ON " + table + " (switch_on_writes(i))"));
		}
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		// more than a row group, so that the commit moves the rows over as they are
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t1 SELECT range::INTEGER FROM range(150000)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t2 SELECT range::INTEGER FROM range(150000)"));
		switch_on->armed = true;
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
		REQUIRE(!switch_on->armed);
		REQUIRE(switch_on->switched);
		REQUIRE_NO_FAIL(*switch_on->switched);

		auto result = con.Query("SELECT current_setting('enable_optimistic_write')");
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		for (auto &table : {string("t1"), string("t2")}) {
			// the rows went into the WAL, the commit wrote no row group of either table
			result = con.Query("SELECT count(*) FROM pragma_storage_info('" + table + "') WHERE persistent");
			REQUIRE(CHECK_COLUMN(result, 0, {0}));
			result = con.Query("SELECT count(*), sum(i) FROM " + table);
			REQUIRE(CHECK_COLUMN(result, 0, {150000}));
			REQUIRE(CHECK_COLUMN(result, 1, {Value::HUGEINT(11249925000)}));
		}
	}
	DeleteDatabase(path);
}
