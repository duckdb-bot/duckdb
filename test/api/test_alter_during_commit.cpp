#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <thread>

using namespace duckdb;

#ifndef DUCKDB_NO_THREADS

// A commit appends its rows to the tables, writes the WAL and then commits its undo entries. These tests run an
// ALTER TABLE of another connection while a commit stands between its append and its undo entries
namespace {

constexpr idx_t ROW_COUNT = 5000;

//! Parks the first write to the WAL while armed, which can fail once it is released
class GatedWalWriteFileSystem : public LocalFileSystem {
public:
	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		if (StringUtil::Contains(handle.GetPath(), ".wal")) {
			unique_lock<mutex> guard(lock);
			if (armed) {
				armed = false;
				parked = true;
				cv.notify_all();
				cv.wait_for(guard, std::chrono::seconds(60), [&]() { return released; });
				if (fail_write) {
					throw IOException("Injected WAL write failure");
				}
			}
		}
		return LocalFileSystem::Write(handle, buffer, nr_bytes);
	}
	void Arm(bool fail) {
		lock_guard<mutex> guard(lock);
		armed = true;
		parked = false;
		released = false;
		fail_write = fail;
	}
	bool WaitUntilParked() {
		unique_lock<mutex> guard(lock);
		return cv.wait_for(guard, std::chrono::seconds(60), [&]() { return parked; });
	}
	void Release() {
		{
			lock_guard<mutex> guard(lock);
			released = true;
			armed = false;
		}
		cv.notify_all();
	}

private:
	mutex lock;
	std::condition_variable cv;
	bool armed = false;
	bool parked = false;
	bool released = false;
	bool fail_write = false;
};

//! Parks the calls of a function until it is released
class RewriteGate {
public:
	void Enter() {
		unique_lock<mutex> guard(lock);
		entered = true;
		cv.notify_all();
		cv.wait_for(guard, std::chrono::seconds(60), [&]() { return released; });
	}
	bool WaitUntilEntered() {
		unique_lock<mutex> guard(lock);
		return cv.wait_for(guard, std::chrono::seconds(60), [&]() { return entered; });
	}
	void Release() {
		{
			lock_guard<mutex> guard(lock);
			released = true;
		}
		cv.notify_all();
	}

private:
	mutex lock;
	std::condition_variable cv;
	bool entered = false;
	bool released = false;
};

struct AlterCase {
	//! The alteration that runs inside the commit
	string alter;
	//! A row that the altering transaction inserts behind its alteration
	string insert;
	//! A query over the altered table with one row of sums
	string sums;
	//! That row once every transaction has committed
	string expected;
	//! That row when the parked commit fails
	string expected_without_commit;
};

//! The text of the first row of a query
string FirstRow(Connection &con, const string &query) {
	auto result = con.Query(query);
	REQUIRE_NO_FAIL(*result);
	string text;
	for (idx_t col = 0; col < result->ColumnCount(); col++) {
		text += (col > 0 ? "|" : "") + result->Collection().GetValue(col, 0).ToString();
	}
	return text;
}

void AlterInsideCommit(const AlterCase &alter_case, bool commit_fails) {
	INFO(alter_case.alter << (commit_fails ? " during a commit that fails" : " during a commit that succeeds"));
	auto &expected = commit_fails ? alter_case.expected_without_commit : alter_case.expected;
	auto path = TestCreatePath("alter_during_commit.db");
	DeleteDatabase(path);
	auto fs = make_uniq<GatedWalWriteFileSystem>();
	auto gate = fs.get();
	auto config = GetTestConfig();
	config->file_system = make_uniq<VirtualFileSystem>(std::move(fs));
	{
		DuckDB db(path, config.get());
		Connection committer(db), alterer(db), watcher(db);
		REQUIRE_NO_FAIL(watcher.Query("SET checkpoint_threshold='1TB'"));
		REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
		REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t VALUES (1, 5)"));
		REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE u (a INTEGER)"));
		REQUIRE_NO_FAIL(watcher.Query("INSERT INTO u VALUES (1)"));
		// more rows than the write buffer of the WAL holds, so the commit writes before it ends
		REQUIRE_NO_FAIL(committer.Query("BEGIN"));
		REQUIRE_NO_FAIL(
		    committer.Query("INSERT INTO t SELECT i, i FROM range(10, " + to_string(10 + ROW_COUNT) + ") s(i)"));
		// a transaction that has written, so the commit does not checkpoint in place of its WAL write
		REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
		REQUIRE_NO_FAIL(alterer.Query("UPDATE u SET a = a + 1"));

		// a commit whose WAL write fails takes back the rows that it appended
		gate->Arm(commit_fails);
		duckdb::unique_ptr<QueryResult> commit_result;
		std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
		auto parked = gate->WaitUntilParked();

		// the alteration either ends while the commit is parked or waits for it
		duckdb::unique_ptr<QueryResult> alter_result;
		atomic<bool> alter_done {false};
		std::thread alter_thread([&]() {
			alter_result = alterer.Query(alter_case.alter);
			alter_done = true;
		});
		for (idx_t i = 0; i < 100 && !alter_done; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		gate->Release();
		commit_thread.join();
		alter_thread.join();

		REQUIRE(parked);
		if (commit_fails) {
			REQUIRE(commit_result->HasError());
			REQUIRE(StringUtil::Contains(commit_result->GetError(), "Injected WAL write failure"));
		} else {
			REQUIRE_NO_FAIL(*commit_result);
		}
		REQUIRE_NO_FAIL(*alter_result);

		// the altering transaction started before the commit and reads none of its rows
		REQUIRE(FirstRow(alterer, "SELECT count(*) FROM t") == "1");
		REQUIRE(FirstRow(watcher, "SELECT count(*) FROM t") == to_string(commit_fails ? 1 : ROW_COUNT + 1));
		REQUIRE_NO_FAIL(alterer.Query(alter_case.insert));
		REQUIRE(FirstRow(alterer, "SELECT count(*) FROM t") == "2");

		// another alteration loses against the one that is not committed yet
		auto second_alter = committer.Query("ALTER TABLE t ADD COLUMN d INTEGER");
		REQUIRE(second_alter->HasError());
		REQUIRE(StringUtil::Contains(second_alter->GetError(), "write-write conflict"));

		REQUIRE_NO_FAIL(alterer.Query("COMMIT"));
		REQUIRE(FirstRow(watcher, alter_case.sums) == expected);
		REQUIRE_NO_FAIL(watcher.Query("CHECKPOINT"));
		REQUIRE(FirstRow(watcher, alter_case.sums) == expected);
	}
	{
		// the file holds the same rows
		auto reopen_config = GetTestConfig();
		DuckDB db(path, reopen_config.get());
		Connection con(db);
		REQUIRE(FirstRow(con, alter_case.sums) == expected);
	}
	DeleteDatabase(path);
}

} // namespace

TEST_CASE("An ALTER TABLE that replaces the table waits for a commit that appends to it", "[api][transactions]") {
	// the rows of the commit are (i, i) for ROW_COUNT values from 10 on, next to (1, 5) and the row of the alteration
	const idx_t count = ROW_COUNT + 2;
	const idx_t committed_sum = ROW_COUNT * 10 + ROW_COUNT * (ROW_COUNT - 1) / 2;
	const auto count_text = to_string(count);
	const auto key_sum = to_string(committed_sum + 1 + 3);

	duckdb::vector<AlterCase> cases;
	// a new column takes its default in every row of the commit
	cases.push_back({"ALTER TABLE t ADD COLUMN c INTEGER DEFAULT 7", "INSERT INTO t VALUES (3, 30, 300)",
	                 "SELECT count(*), sum(k), sum(v), sum(c) FROM t",
	                 count_text + "|" + key_sum + "|" + to_string(committed_sum + 5 + 30) + "|" +
	                     to_string((ROW_COUNT + 1) * 7 + 300),
	                 "2|4|35|307"});
	cases.push_back({"ALTER TABLE t DROP COLUMN v", "INSERT INTO t VALUES (3)", "SELECT count(*), sum(k) FROM t",
	                 count_text + "|" + key_sum, "2|4"});
	// the rewrite of a column converts the rows of the commit as well
	cases.push_back({"ALTER TABLE t ALTER COLUMN v TYPE BIGINT USING v + 1000000", "INSERT INTO t VALUES (3, 30)",
	                 "SELECT count(*), sum(k), sum(v) FROM t",
	                 count_text + "|" + key_sum + "|" + to_string(committed_sum + 5 + (ROW_COUNT + 1) * 1000000 + 30),
	                 "2|4|1000035"});
	cases.push_back({"ALTER TABLE t ALTER COLUMN v SET NOT NULL", "INSERT INTO t VALUES (3, 30)",
	                 "SELECT count(*), sum(k), sum(v) FROM t",
	                 count_text + "|" + key_sum + "|" + to_string(committed_sum + 5 + 30), "2|4|35"});
	for (auto &alter_case : cases) {
		AlterInsideCommit(alter_case, false);
		AlterInsideCommit(alter_case, true);
	}
}

TEST_CASE("An ALTER TABLE that waits for another alteration of its table lets other tables commit",
          "[api][transactions]") {
	auto path = TestCreatePath("alter_waits_for_alter.db");
	DeleteDatabase(path);
	auto config = GetTestConfig();
	{
		DuckDB db(path, config.get());
		Connection setup(db), first(db), second(db), other(db);
		REQUIRE_NO_FAIL(setup.Query("CREATE TABLE t (k BIGINT, v BIGINT)"));
		REQUIRE_NO_FAIL(setup.Query("INSERT INTO t VALUES (1, 5)"));
		REQUIRE_NO_FAIL(setup.Query("CREATE TABLE u (a BIGINT)"));

		// the rewrite of the first alteration calls this function while it holds the append lock of t
		RewriteGate gate;
		ScalarFunction park_rewrite("park_rewrite", {LogicalType::BIGINT}, LogicalType::BIGINT,
		                            [&](DataChunk &args, ExpressionState &, Vector &result) {
			                            gate.Enter();
			                            result.Reference(args.data[0]);
		                            });
		CreateScalarFunctionInfo function_info(std::move(park_rewrite));
		setup.context->RegisterFunction(function_info);

		// the second alteration belongs to a transaction that has read t, so only one of the two can succeed
		REQUIRE_NO_FAIL(second.Query("BEGIN"));
		REQUIRE_NO_FAIL(second.Query("SELECT count(*) FROM t"));

		duckdb::unique_ptr<QueryResult> first_result, second_result, other_result;
		atomic<bool> second_started {false};
		atomic<bool> second_done {false};
		atomic<bool> other_done {false};
		std::thread first_thread(
		    [&]() { first_result = first.Query("ALTER TABLE t ALTER v TYPE BIGINT USING park_rewrite(v)"); });
		auto entered = gate.WaitUntilEntered();
		std::thread second_thread([&]() {
			second_started = true;
			second_result = second.Query("ALTER TABLE t ADD COLUMN c BIGINT DEFAULT 7");
			second_done = true;
		});
		// time for the second alteration to reach the append lock of t
		while (!second_started) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
		bool second_waited = !second_done;
		// a commit of another table while one alteration rewrites t and a second one waits for it
		std::thread other_thread([&]() {
			other_result = other.Query("INSERT INTO u VALUES (42)");
			other_done = true;
		});
		for (idx_t i = 0; i < 2000 && !other_done; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		bool other_finished = other_done;
		gate.Release();
		first_thread.join();
		second_thread.join();
		other_thread.join();

		REQUIRE(entered);
		REQUIRE(second_waited);
		REQUIRE(other_finished);
		REQUIRE_NO_FAIL(*other_result);
		// the alteration that reaches the catalog last conflicts with the other one
		auto &winner = first_result->HasError() ? *second_result : *first_result;
		auto &loser = first_result->HasError() ? *first_result : *second_result;
		REQUIRE_NO_FAIL(winner);
		REQUIRE(loser.HasError());
		REQUIRE(StringUtil::Contains(loser.GetError(), "conflict"));
		REQUIRE_NO_FAIL(second.Query("ROLLBACK"));
		REQUIRE(FirstRow(setup, "SELECT count(*), sum(k), sum(v) FROM t") == "1|1|5");
		REQUIRE(FirstRow(setup, "SELECT count(*), sum(a) FROM u") == "1|42");
	}
	DeleteDatabase(path);
}

#endif
