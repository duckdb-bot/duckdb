#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/storage/data_table.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace duckdb;

namespace {

//! Holds the first call of a function until the test lets it go
struct HeldCall : public ScalarFunctionInfo {
	std::mutex lock;
	std::condition_variable changed;
	bool entered = false;
	bool released = false;
};

void HeldExec(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &function = state.expr.Cast<BoundFunctionExpression>().Function();
	auto &held = function.GetExtraFunctionInfo().Cast<HeldCall>();
	{
		std::unique_lock<std::mutex> guard(held.lock);
		held.entered = true;
		held.changed.notify_all();
		if (!held.changed.wait_for(guard, std::chrono::seconds(60), [&] { return held.released; })) {
			throw InvalidInputException("the held call was not let go in time");
		}
	}
	result.Reference(args.data[0]);
}

//! A table whose conversion to TINYINT fails, in a thread that waits in the first call of the conversion
class HeldConversion {
public:
	HeldConversion() : db(nullptr), con(db), converting(db), held(make_shared_ptr<HeldCall>()) {
		ScalarFunction function("held_bigint", {LogicalType::BIGINT}, LogicalType::BIGINT, HeldExec);
		function.SetExtraFunctionInfo(held);
		CreateScalarFunctionInfo info(function);
		con.context->RunFunctionInTransaction(
		    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1, 5), (3, 500)"));
	}
	~HeldConversion() {
		Finish();
	}

public:
	//! Starts the conversion and waits until it holds the table in its first call
	bool Start() {
		conversion = std::thread([&]() {
			converted =
			    converting.Query("ALTER TABLE t ALTER COLUMN v TYPE TINYINT USING CAST(held_bigint(v) AS TINYINT)");
		});
		std::unique_lock<std::mutex> guard(held->lock);
		return held->changed.wait_for(guard, std::chrono::seconds(60), [&] { return held->entered; });
	}
	//! Lets the conversion go on, which fails on the value 500
	void Finish() {
		{
			std::lock_guard<std::mutex> guard(held->lock);
			held->released = true;
		}
		held->changed.notify_all();
		if (conversion.joinable()) {
			conversion.join();
		}
	}

public:
	DuckDB db;
	Connection con;
	Connection converting;
	shared_ptr<HeldCall> held;
	std::thread conversion;
	duckdb::unique_ptr<QueryResult> converted;
};

void RequireOpenForWrites(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (2, 6)"));
	REQUIRE_NO_FAIL(con.Query("UPDATE t SET v = v + 1 WHERE k = 1"));
	auto result = con.Query("SELECT k, v FROM t ORDER BY k");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2, 3}));
	REQUIRE(CHECK_COLUMN(result, 1, {6, 6, 500}));
	REQUIRE(result->RowCount() == 3);
}

//! A table and three transactions that build tables from it as ALTER TABLE DROP COLUMN does, without the catalog
class ClaimedTable {
public:
	ClaimedTable() : db(nullptr), con(db), other(db), third(db) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1, 5)"));
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(other.Query("BEGIN"));
		REQUIRE_NO_FAIL(third.Query("BEGIN"));
	}

public:
	DataTable &Storage() {
		QualifiedName name(INVALID_CATALOG, DEFAULT_SCHEMA, Identifier("t"));
		return Catalog::GetEntry<TableCatalogEntry>(*con.context, name).GetStorage();
	}
	shared_ptr<DataTable> Build() {
		return make_shared_ptr<DataTable>(*con.context, Storage(), 1U);
	}
	//! A transaction builds one table from a table, so the next ones come from the other transactions
	shared_ptr<DataTable> BuildSecond() {
		return make_shared_ptr<DataTable>(*other.context, Storage(), 1U);
	}
	shared_ptr<DataTable> BuildThird() {
		return make_shared_ptr<DataTable>(*third.context, Storage(), 1U);
	}
	//! Leaves the mark of a reverted append, here of an append without rows
	void RevertAppend() {
		Storage().RevertAppend(Storage().GetTotalRows(), 0);
	}
	string State() {
		return Storage().TableModification();
	}

public:
	DuckDB db;
	Connection con;
	Connection other;
	Connection third;
};

} // namespace

TEST_CASE("The version of a table follows the tables that ALTERs build from it", "[api]") {
	ClaimedTable table;
	REQUIRE(table.State() == "no changes");
	auto first = table.Build();
	REQUIRE(table.State() == "altered");

	SECTION("Both tables are given up") {
		auto second = table.BuildSecond();
		first.reset();
		REQUIRE(table.State() == "altered");
		second.reset();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("One table reaches the catalog and the other is given up") {
		auto second = table.BuildSecond();
		first->ReplaceParent();
		second.reset();
		REQUIRE(table.State() == "altered");
		// the ALTER that is in the catalog is rolled back
		table.Storage().SetAsMainTable();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("The ALTER in the catalog is rolled back while another table is built") {
		auto second = table.BuildSecond();
		first->ReplaceParent();
		table.Storage().SetAsMainTable();
		REQUIRE(table.State() == "altered");
		second.reset();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("A DROP commits between two tables") {
		table.Storage().SetAsDropped();
		REQUIRE(table.State() == "dropped");
		auto second = table.BuildSecond();
		REQUIRE(table.State() == "altered");
		// the table that was built behind the DROP hid it, the one in front of it does not
		second.reset();
		REQUIRE(table.State() == "dropped");
		first.reset();
		REQUIRE(table.State() == "dropped");
	}
	SECTION("A DROP is rolled back between two tables") {
		table.Storage().SetAsDropped();
		table.Storage().SetAsMainTable();
		REQUIRE(table.State() == "altered");
		auto second = table.BuildSecond();
		second.reset();
		REQUIRE(table.State() == "altered");
		first.reset();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("An append is reverted between two tables") {
		table.RevertAppend();
		REQUIRE(table.State() == "no changes");
		auto second = table.BuildSecond();
		REQUIRE(table.State() == "altered");
		// the mark of the revert is back as soon as the table that hid it is given up
		second.reset();
		REQUIRE(table.State() == "no changes");
		first.reset();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("An append is reverted under a table that reaches the catalog") {
		table.RevertAppend();
		first->ReplaceParent();
		// the mark stays, so the commit of the ALTER is refused
		REQUIRE(table.State() == "no changes");
	}
	SECTION("A table that is built behind a reverted append reaches the catalog") {
		table.RevertAppend();
		auto second = table.BuildSecond();
		first.reset();
		second->ReplaceParent();
		// its rows are those behind the revert, so its commit is not refused
		REQUIRE(table.State() == "altered");
		table.Storage().SetAsMainTable();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("The ALTER of a table that was built behind a reverted append is rolled back") {
		table.RevertAppend();
		auto second = table.BuildSecond();
		second->ReplaceParent();
		REQUIRE(table.State() == "altered");
		// the mark counts again for the first table, which was built in front of the revert
		table.Storage().SetAsMainTable();
		REQUIRE(table.State() == "no changes");
		first->ReplaceParent();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("A DROP commits behind a reverted append that a table hid") {
		table.RevertAppend();
		auto second = table.BuildSecond();
		table.Storage().SetAsDropped();
		REQUIRE(table.State() == "dropped");
		auto third = table.BuildThird();
		REQUIRE(table.State() == "altered");
		// the revert is older than the DROP, so the table that hid it does not bring it back
		second.reset();
		REQUIRE(table.State() == "altered");
		third.reset();
		REQUIRE(table.State() == "dropped");
		first.reset();
		REQUIRE(table.State() == "dropped");
	}
	SECTION("A DROP is rolled back behind a reverted append that a table hid") {
		table.RevertAppend();
		auto second = table.BuildSecond();
		table.Storage().SetAsDropped();
		table.Storage().SetAsMainTable();
		REQUIRE(table.State() == "altered");
		// the revert counts again, so the first table is refused at its commit as it is without the DROP
		second.reset();
		REQUIRE(table.State() == "no changes");
		first->ReplaceParent();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("The table that hid a reverted append is given up before the DROP is rolled back") {
		table.RevertAppend();
		auto second = table.BuildSecond();
		table.Storage().SetAsDropped();
		second.reset();
		REQUIRE(table.State() == "dropped");
		table.Storage().SetAsMainTable();
		REQUIRE(table.State() == "no changes");
		first->ReplaceParent();
		REQUIRE(table.State() == "no changes");
	}
	SECTION("A table hides a reverted append of a dropped table and the DROP is rolled back and repeated") {
		table.Storage().SetAsDropped();
		table.RevertAppend();
		auto second = table.BuildSecond();
		table.Storage().SetAsMainTable();
		table.Storage().SetAsDropped();
		auto third = table.BuildThird();
		// the revert is older than the second DROP
		second.reset();
		REQUIRE(table.State() == "altered");
		third.reset();
		first.reset();
		REQUIRE(table.State() == "dropped");
	}
}

TEST_CASE("A table takes rows again when the last ALTER that was built from it fails", "[api]") {
	HeldConversion fixture;
	Connection altering(fixture.db);
	REQUIRE_NO_FAIL(altering.Query("BEGIN"));
	REQUIRE_NO_FAIL(altering.Query("ALTER TABLE t ADD COLUMN c INTEGER"));

	// The conversion builds a table from the one that the open ALTER has replaced
	auto entered = fixture.Start();
	// The first ALTER is rolled back while the conversion still holds the table, which stays closed for it
	auto rolled_back = altering.Query("ROLLBACK");
	auto begun = altering.Query("BEGIN");
	auto refused = altering.Query("INSERT INTO t VALUES (2, 6)");
	auto ended = altering.Query("ROLLBACK");
	fixture.Finish();
	REQUIRE(entered);
	REQUIRE_NO_FAIL(*rolled_back);
	REQUIRE_NO_FAIL(*begun);
	REQUIRE(refused->HasError());
	REQUIRE(StringUtil::Contains(refused->GetError(), "has been altered"));
	REQUIRE_NO_FAIL(*ended);
	REQUIRE(fixture.converted->HasError());
	REQUIRE(StringUtil::Contains(fixture.converted->GetError(), "out of range"));

	// No ALTER is left, so every connection can change the rows
	RequireOpenForWrites(fixture.con);
}

TEST_CASE("A table takes rows again when a DROP is rolled back under an ALTER that fails", "[api]") {
	HeldConversion fixture;
	Connection dropping(fixture.db);
	auto entered = fixture.Start();
	// The commit of the DROP fails while the conversion holds the table
	auto forced = dropping.Query("SET debug_force_commit_failure = true");
	auto dropped = dropping.Query("DROP TABLE t");
	auto unforced = dropping.Query("SET debug_force_commit_failure = false");
	fixture.Finish();
	REQUIRE(entered);
	REQUIRE_NO_FAIL(*forced);
	REQUIRE(dropped->HasError());
	REQUIRE(StringUtil::Contains(dropped->GetError(), "Forced commit failure"));
	REQUIRE_NO_FAIL(*unforced);
	REQUIRE(fixture.converted->HasError());
	REQUIRE(StringUtil::Contains(fixture.converted->GetError(), "out of range"));

	// Neither statement changed the table
	RequireOpenForWrites(fixture.con);
}
