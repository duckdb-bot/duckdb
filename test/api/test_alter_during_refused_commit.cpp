#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <chrono>
#include <condition_variable>
#include <thread>

using namespace duckdb;

// A commit appends its rows to the tables before it commits its undo entries. When another transaction alters
// a table in between, the commit is refused and its rows are taken out again. These tests check what the old
// version of the table accepts from then until the altering transaction ends
namespace {

//! Parks the next write to the WAL while armed
class GatedWalWriteFileSystem : public LocalFileSystem {
public:
	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		if (StringUtil::Contains(handle.GetPath(), ".wal")) {
			unique_lock<mutex> guard(lock);
			if (armed) {
				armed = false;
				parked = true;
				cv.notify_all();
				// the wait ends by itself so that a statement that waits for the commit cannot block the test
				expired = !cv.wait_for(guard, std::chrono::seconds(60), [&]() { return released; });
			}
		}
		return LocalFileSystem::Write(handle, buffer, nr_bytes);
	}
	void Arm() {
		lock_guard<mutex> guard(lock);
		armed = true;
		parked = false;
		released = false;
		expired = false;
	}
	bool WaitUntilParked() {
		unique_lock<mutex> guard(lock);
		return cv.wait_for(guard, std::chrono::seconds(60), [&]() { return parked; });
	}
	//! Lets the parked write go on, and returns whether it was still parked
	bool Release() {
		bool held;
		{
			lock_guard<mutex> guard(lock);
			held = parked && !expired;
			released = true;
			armed = false;
		}
		cv.notify_all();
		return held;
	}

private:
	mutex lock;
	std::condition_variable cv;
	bool armed = false;
	bool parked = false;
	bool released = false;
	bool expired = false;
};

//! Holds the first call of a scalar function until the test lets it go
class HeldCall {
public:
	void Park() {
		unique_lock<mutex> guard(lock);
		if (parked) {
			return;
		}
		parked = true;
		cv.notify_all();
		expired = !cv.wait_for(guard, std::chrono::seconds(60), [&]() { return released; });
	}
	bool WaitUntilParked() {
		unique_lock<mutex> guard(lock);
		return cv.wait_for(guard, std::chrono::seconds(60), [&]() { return parked; });
	}
	//! Lets the call go on, and returns whether it was still held
	bool Release() {
		bool held;
		{
			lock_guard<mutex> guard(lock);
			held = parked && !expired;
			released = true;
		}
		cv.notify_all();
		return held;
	}

private:
	mutex lock;
	std::condition_variable cv;
	bool parked = false;
	bool released = false;
	bool expired = false;
};

string ErrorOf(QueryResult &result) {
	return result.HasError() ? result.GetError() : string();
}

string ErrorOf(Connection &con, const string &query) {
	return ErrorOf(*con.Query(query));
}

//! A database in which the commit of one connection was refused behind its append to t, because another
//! connection altered t in between. The altering transaction is still open
struct AlteredDuringCommit {
	AlteredDuringCommit(const string &name, const string &alter,
	                    const string &create_table = "CREATE TABLE t (k INTEGER, v INTEGER)") {
		auto path = TestCreatePath(name);
		DeleteDatabase(path);
		auto fs = make_uniq<GatedWalWriteFileSystem>();
		auto gate = fs.get();
		DBConfig config;
		config.file_system = make_uniq<VirtualFileSystem>(std::move(fs));
		db = make_uniq<DuckDB>(path, &config);
		committer = make_uniq<Connection>(*db);
		alterer = make_uniq<Connection>(*db);
		earlier = make_uniq<Connection>(*db);
		other = make_uniq<Connection>(*db);

		REQUIRE_NO_FAIL(other->Query(create_table));
		REQUIRE_NO_FAIL(other->Query("INSERT INTO t VALUES (1, 5)"));
		REQUIRE_NO_FAIL(other->Query("CREATE TABLE u (a INTEGER)"));
		REQUIRE_NO_FAIL(other->Query("INSERT INTO u VALUES (1)"));

		REQUIRE_NO_FAIL(earlier->Query("BEGIN"));
		REQUIRE_NO_FAIL(earlier->Query("INSERT INTO t VALUES (7, 7)"));
		// the rows of the commit fill more than the write buffer of the WAL, so the commit writes to the file
		// between its append and its undo entries
		REQUIRE_NO_FAIL(committer->Query("BEGIN"));
		REQUIRE_NO_FAIL(committer->Query("INSERT INTO t SELECT i, i FROM range(10, 5010) s(i)"));
		// a transaction that has written does not wait for the commit
		REQUIRE_NO_FAIL(alterer->Query("BEGIN"));
		REQUIRE_NO_FAIL(alterer->Query("UPDATE u SET a = a + 1"));

		gate->Arm();
		unique_ptr<QueryResult> commit_result;
		std::thread commit_thread([&]() { commit_result = committer->Query("COMMIT"); });
		auto parked = gate->WaitUntilParked();
		auto alter_result = alterer->Query(alter);
		auto held = gate->Release();
		commit_thread.join();

		// the alteration ran while the commit was held behind its append
		REQUIRE(parked);
		REQUIRE(held);
		REQUIRE_NO_FAIL(*alter_result);
		REQUIRE_THAT(ErrorOf(*commit_result), Catch::Contains("another transaction has altered this table"));
	}

	//! The rows of the table as every connection but the altering one sees them
	void CheckRows(const duckdb::vector<duckdb::Value> &keys, const duckdb::vector<duckdb::Value> &values) {
		auto result = other->Query("SELECT k, v FROM t ORDER BY k");
		REQUIRE(CHECK_COLUMN(result, 0, keys));
		REQUIRE(CHECK_COLUMN(result, 1, values));
	}

	unique_ptr<DuckDB> db;
	//! The connection whose commit was refused
	unique_ptr<Connection> committer;
	//! The connection with the open altering transaction
	unique_ptr<Connection> alterer;
	//! A connection with an open transaction that inserted into t before the table was altered
	unique_ptr<Connection> earlier;
	unique_ptr<Connection> other;
};

constexpr const char *ALTERED_BY_OTHER = "has been altered by a different transaction";
constexpr const char *ALTER_REVERTED = "the underlying table state was reverted by a concurrent transaction";

} // namespace

TEST_CASE("An insert conflicts with an alteration that a refused commit made stale", "[api][alter_commit]") {
	AlteredDuringCommit state("alter_during_refused_commit_index.db", "ALTER TABLE t ADD COLUMN c INTEGER DEFAULT 7");
	auto &committer = *state.committer;
	auto &alterer = *state.alterer;

	// the index is built on a column that the old version of the table does not have
	REQUIRE_NO_FAIL(alterer.Query("CREATE INDEX tc ON t(c)"));

	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (-1, -1)"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (-2, -2)"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_NO_FAIL(committer.Query("ROLLBACK"));
	// rows that were inserted before the alteration are not appended either
	REQUIRE_THAT(ErrorOf(*state.earlier, "COMMIT"), Catch::Contains(ALTERED_BY_OTHER));
	state.CheckRows({1}, {5});

	// the alteration was built on the rows of the refused commit
	REQUIRE_THAT(ErrorOf(alterer, "COMMIT"), Catch::Contains(ALTER_REVERTED));
	state.CheckRows({1}, {5});

	// the table takes rows and alterations again
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (-1, -1)"));
	REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
	REQUIRE_NO_FAIL(alterer.Query("ALTER TABLE t ADD COLUMN c INTEGER DEFAULT 7"));
	REQUIRE_NO_FAIL(alterer.Query("CREATE INDEX tc ON t(c)"));
	REQUIRE_NO_FAIL(alterer.Query("COMMIT"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (2, 6, 8)"));
	auto result = committer.Query("SELECT k, v, c FROM t ORDER BY k");
	REQUIRE(CHECK_COLUMN(result, 0, {-1, 1, 2}));
	REQUIRE(CHECK_COLUMN(result, 1, {-1, 5, 6}));
	REQUIRE(CHECK_COLUMN(result, 2, {7, 7, 8}));
	result = committer.Query("SELECT k FROM t WHERE c = 8");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
}

TEST_CASE("An insert conflicts with a stale change of a column type and its index", "[api][alter_commit]") {
	AlteredDuringCommit state("alter_during_refused_commit_type.db", "ALTER TABLE t ALTER COLUMN v TYPE BIGINT");
	auto &committer = *state.committer;
	auto &alterer = *state.alterer;

	// the index is built on a column that has another type in the old version of the table
	REQUIRE_NO_FAIL(alterer.Query("CREATE INDEX tv ON t(v)"));

	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (-1, -1)"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_THAT(ErrorOf(*state.earlier, "COMMIT"), Catch::Contains(ALTERED_BY_OTHER));
	state.CheckRows({1}, {5});
	REQUIRE_THAT(ErrorOf(alterer, "COMMIT"), Catch::Contains(ALTER_REVERTED));

	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (-1, -1)"));
	auto result = committer.Query("SELECT k, v, typeof(v) FROM t ORDER BY k");
	REQUIRE(CHECK_COLUMN(result, 0, {-1, 1}));
	REQUIRE(CHECK_COLUMN(result, 1, {-1, 5}));
	REQUIRE(CHECK_COLUMN(result, 2, {"INTEGER", "INTEGER"}));
}

TEST_CASE("A table takes writes again after a stale alteration is rolled back", "[api][alter_commit]") {
	AlteredDuringCommit state("alter_during_refused_commit_rollback.db",
	                          "ALTER TABLE t ADD COLUMN c INTEGER DEFAULT 7");
	auto &committer = *state.committer;
	auto &alterer = *state.alterer;

	// without an index, the writes to the old version conflict as well
	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (-1, -1)"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_THAT(ErrorOf(committer, "UPDATE t SET v = v + 1"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_THAT(ErrorOf(committer, "DELETE FROM t"), Catch::Contains("another transaction has altered this table"));
	REQUIRE_THAT(ErrorOf(committer, "CREATE INDEX tk ON t(k)"), Catch::Contains("has been altered"));
	state.CheckRows({1}, {5});

	REQUIRE_NO_FAIL(alterer.Query("ROLLBACK"));

	REQUIRE_NO_FAIL(state.earlier->Query("COMMIT"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (-1, -1)"));
	REQUIRE_NO_FAIL(committer.Query("UPDATE t SET v = v + 1"));
	REQUIRE_NO_FAIL(committer.Query("DELETE FROM t WHERE k = 1"));
	REQUIRE_NO_FAIL(committer.Query("CREATE INDEX tk ON t(k)"));
	state.CheckRows({-1, 7}, {0, 8});
	// an alteration that follows the rolled back one is not stale
	REQUIRE_NO_FAIL(alterer.Query("ALTER TABLE t ADD COLUMN c INTEGER DEFAULT 7"));
	auto result = committer.Query("SELECT k, v, c FROM t ORDER BY k");
	REQUIRE(CHECK_COLUMN(result, 0, {-1, 7}));
	REQUIRE(CHECK_COLUMN(result, 1, {0, 8}));
	REQUIRE(CHECK_COLUMN(result, 2, {7, 7}));

	// a refused commit leaves a table that nobody altered open
	REQUIRE_NO_FAIL(committer.Query("SET debug_force_commit_failure = true"));
	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (9, 9, 9)"), Catch::Contains("Forced commit failure"));
	REQUIRE_NO_FAIL(committer.Query("SET debug_force_commit_failure = false"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (9, 9, 9)"));
	result = committer.Query("SELECT k, v, c FROM t ORDER BY k");
	REQUIRE(CHECK_COLUMN(result, 0, {-1, 7, 9}));
	REQUIRE(CHECK_COLUMN(result, 1, {0, 8, 9}));
	REQUIRE(CHECK_COLUMN(result, 2, {7, 7, 9}));
}

TEST_CASE("A stale alteration stays stale when another alteration of the table is refused", "[api][alter_commit]") {
	AlteredDuringCommit state("alter_during_refused_commit_other_alter.db",
	                          "ALTER TABLE t ADD COLUMN c INTEGER DEFAULT 7");
	auto &committer = *state.committer;
	auto &alterer = *state.alterer;

	REQUIRE_THAT(ErrorOf(committer, "ALTER TABLE t ADD COLUMN d INTEGER"), Catch::Contains("write-write conflict"));
	REQUIRE_THAT(ErrorOf(committer, "ALTER TABLE t DROP COLUMN v"), Catch::Contains("write-write conflict"));
	REQUIRE_THAT(ErrorOf(committer, "ALTER TABLE t ALTER COLUMN v TYPE BIGINT"),
	             Catch::Contains("write-write conflict"));
	REQUIRE_THAT(ErrorOf(committer, "ALTER TABLE t ALTER COLUMN v SET NOT NULL"),
	             Catch::Contains("write-write conflict"));
	// neither does a type change that fails while it converts the rows
	REQUIRE_THAT(ErrorOf(committer, "ALTER TABLE t ALTER COLUMN v TYPE INTEGER USING CAST('x' AS INTEGER)"),
	             Catch::Contains("Could not convert"));
	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (-1, -1)"), Catch::Contains(ALTERED_BY_OTHER));

	REQUIRE_THAT(ErrorOf(alterer, "COMMIT"), Catch::Contains(ALTER_REVERTED));

	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (-1, -1)"));
	state.CheckRows({-1, 1}, {-1, 5});
	// a type change that fails on a table that nobody altered leaves it open
	REQUIRE_THAT(ErrorOf(committer, "ALTER TABLE t ALTER COLUMN v TYPE INTEGER USING CAST('x' AS INTEGER)"),
	             Catch::Contains("Could not convert"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (-2, -2)"));
	// and one that fails on a table that another transaction has altered leaves it closed
	REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
	REQUIRE_NO_FAIL(alterer.Query("ALTER TABLE t ADD COLUMN d INTEGER"));
	REQUIRE_THAT(ErrorOf(committer, "ALTER TABLE t ALTER COLUMN v TYPE INTEGER USING CAST('x' AS INTEGER)"),
	             Catch::Contains("Could not convert"));
	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (-3, -3)"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_NO_FAIL(alterer.Query("COMMIT"));
	auto result = committer.Query("SELECT k, v, d FROM t ORDER BY k");
	REQUIRE(CHECK_COLUMN(result, 0, {-2, -1, 1}));
	REQUIRE(CHECK_COLUMN(result, 1, {-2, -1, 5}));
	REQUIRE(CHECK_COLUMN(result, 2, {Value(), Value(), Value()}));
}

TEST_CASE("Writes to a table with a primary key conflict with a stale alteration", "[api][alter_commit]") {
	AlteredDuringCommit state("alter_during_refused_commit_key.db", "ALTER TABLE t ADD COLUMN c INTEGER DEFAULT 7",
	                          "CREATE TABLE t (k INTEGER PRIMARY KEY, v INTEGER)");
	auto &committer = *state.committer;
	auto &alterer = *state.alterer;

	REQUIRE_NO_FAIL(alterer.Query("CREATE INDEX tc ON t(c)"));

	// a delete maintains the key of the old version, so it conflicts at the statement as well
	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (-1, -1)"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_THAT(ErrorOf(committer, "UPDATE t SET k = k + 100"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_THAT(ErrorOf(committer, "DELETE FROM t"), Catch::Contains(ALTERED_BY_OTHER));
	REQUIRE_THAT(ErrorOf(*state.earlier, "COMMIT"), Catch::Contains(ALTERED_BY_OTHER));
	state.CheckRows({1}, {5});

	REQUIRE_THAT(ErrorOf(alterer, "COMMIT"), Catch::Contains(ALTER_REVERTED));

	// the keys of the refused commit left the primary key with its rows
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t VALUES (10, 10), (5009, 5009)"));
	REQUIRE_THAT(ErrorOf(committer, "INSERT INTO t VALUES (1, 1)"), Catch::Contains("Duplicate key"));
	REQUIRE_NO_FAIL(committer.Query("UPDATE t SET k = k + 100 WHERE k = 10"));
	REQUIRE_NO_FAIL(committer.Query("DELETE FROM t WHERE k = 5009"));
	state.CheckRows({1, 110}, {5, 10});
	auto result = committer.Query("SELECT v FROM t WHERE k = 110");
	REQUIRE(CHECK_COLUMN(result, 0, {10}));
}

TEST_CASE("A type change is refused when the alteration it started behind is rolled back", "[api][alter_commit]") {
	DuckDB db(nullptr);
	Connection alterer(db);
	Connection converter(db);
	Connection writer(db);

	// a conversion to BIGINT that holds its first call
	auto held_call = make_shared_ptr<HeldCall>();
	ScalarFunction function(Identifier("held_bigint"), {LogicalType::INTEGER}, LogicalType::BIGINT,
	                        [held_call](DataChunk &args, ExpressionState &, Vector &result) {
		                        held_call->Park();
		                        auto values = args.data[0].Values<int32_t>();
		                        auto writer = FlatVector::Writer<int64_t>(result, args.size());
		                        for (auto entry : values) {
			                        if (!entry.IsValid()) {
				                        writer.WriteNull();
				                        continue;
			                        }
			                        writer.WriteValue(entry.GetValue());
		                        }
	                        });
	CreateScalarFunctionInfo info(function);
	auto &context = *writer.context;
	context.RunFunctionInTransaction([&]() { Catalog::GetSystemCatalog(context).CreateFunction(context, info); });

	REQUIRE_NO_FAIL(writer.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(writer.Query("INSERT INTO t VALUES (1, 5)"));

	// the type change starts on a table that another open transaction has altered, so the mark is not its own
	REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
	REQUIRE_NO_FAIL(alterer.Query("ALTER TABLE t ADD COLUMN c INTEGER"));
	unique_ptr<QueryResult> convert_result;
	std::thread convert_thread(
	    [&]() { convert_result = converter.Query("ALTER TABLE t ALTER COLUMN v TYPE BIGINT USING held_bigint(v)"); });
	auto parked = held_call->WaitUntilParked();
	// the other alteration ends while the conversion runs, and the table is open for writes under the conversion
	auto rollback_result = alterer.Query("ROLLBACK");
	auto held = held_call->Release();
	convert_thread.join();

	REQUIRE(parked);
	REQUIRE(held);
	REQUIRE_NO_FAIL(*rollback_result);
	REQUIRE_THAT(ErrorOf(*convert_result), Catch::Contains(ALTER_REVERTED));
	auto result = writer.Query("SELECT k, v, typeof(v) FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {5}));
	REQUIRE(CHECK_COLUMN(result, 2, {"INTEGER"}));

	// the table takes writes, and the same type change goes through
	REQUIRE_NO_FAIL(writer.Query("UPDATE t SET v = 6"));
	REQUIRE_NO_FAIL(converter.Query("ALTER TABLE t ALTER COLUMN v TYPE BIGINT USING held_bigint(v)"));
	result = writer.Query("SELECT k, v, typeof(v) FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {6}));
	REQUIRE(CHECK_COLUMN(result, 2, {"BIGINT"}));
}
