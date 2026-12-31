#include "catch.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <ctime>
#include <thread>

using namespace duckdb;

// a build without threads keeps the wait that does not sleep
#ifndef DUCKDB_NO_THREADS

namespace {

//! Creates a table and leaves a transaction open that a FORCE CHECKPOINT has to wait for
void OpenWriteTransaction(Connection &writer) {
	REQUIRE_NO_FAIL(writer.Query("CREATE TABLE t AS SELECT 1 AS i"));
	REQUIRE_NO_FAIL(writer.Query("BEGIN"));
	REQUIRE_NO_FAIL(writer.Query("UPDATE t SET i = 2"));
}

} // namespace

// clock() counts wall time on Windows, so the CPU time of the wait is measured elsewhere
#ifndef _WIN32
TEST_CASE("FORCE CHECKPOINT waits for an open transaction without using the CPU", "[api]") {
	DuckDB db(nullptr);
	Connection writer(db);
	Connection checkpointer(db);
	OpenWriteTransaction(writer);

	duckdb::unique_ptr<QueryResult> result;
	std::atomic<bool> finished(false);
	std::thread checkpoint([&]() {
		result = checkpointer.Query("FORCE CHECKPOINT");
		finished = true;
	});
	// let the checkpoint reach its wait, then measure the CPU time of the process while it waits
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	auto cpu_start = std::clock();
	auto wall_start = std::chrono::steady_clock::now();
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	auto cpu_seconds = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
	auto wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_start).count();
	bool waited = !finished;

	auto commit = writer.Query("COMMIT");
	if (commit->HasError()) {
		// the transaction is still open, so end the wait before the thread is joined
		while (!finished) {
			checkpointer.Interrupt();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	checkpoint.join();
	REQUIRE_NO_FAIL(*commit);
	REQUIRE(waited);
	REQUIRE_NO_FAIL(*result);
	// a wait that spins uses the whole time, a wait that sleeps a small part of it
	REQUIRE(cpu_seconds < wall_seconds / 4);

	auto rows = writer.Query("SELECT i FROM t");
	REQUIRE(CHECK_COLUMN(rows, 0, {2}));
}
#endif

TEST_CASE("FORCE CHECKPOINT that waits for an open transaction can be interrupted and timed out", "[api]") {
	DuckDB db(nullptr);
	Connection writer(db);
	Connection checkpointer(db);
	OpenWriteTransaction(writer);

	SECTION("interrupt") {
		duckdb::unique_ptr<QueryResult> result;
		std::atomic<bool> finished(false);
		std::thread checkpoint([&]() {
			result = checkpointer.Query("FORCE CHECKPOINT");
			finished = true;
		});
		// let the statement reach its wait before it is interrupted, and repeat the interrupt until it has ended
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		while (!finished) {
			checkpointer.Interrupt();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		checkpoint.join();
		REQUIRE(result->HasError());
		REQUIRE_THAT(result->GetError(), Catch::Contains("Interrupted"));
	}
	SECTION("max_execution_time") {
		REQUIRE_NO_FAIL(checkpointer.Query("SET max_execution_time = 20"));
		duckdb::unique_ptr<QueryResult> result;
		double elapsed_ms = 0;
		// a new thread has made no checks yet, so a check that reads the clock at every 256th call would be late
		std::thread checkpoint([&]() {
			auto start = std::chrono::steady_clock::now();
			result = checkpointer.Query("FORCE CHECKPOINT");
			elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		});
		checkpoint.join();
		REQUIRE(result->HasError());
		REQUIRE_THAT(result->GetError(), Catch::Contains("Query exceeded maximum execution time"));
		// the attempts are a millisecond apart, and the limit is read at each of them
		REQUIRE(elapsed_ms < 150);
		REQUIRE_NO_FAIL(checkpointer.Query("RESET max_execution_time"));
	}

	// the transaction that was waited for is intact, and a checkpoint after it succeeds
	REQUIRE_NO_FAIL(writer.Query("COMMIT"));
	REQUIRE_NO_FAIL(checkpointer.Query("FORCE CHECKPOINT"));
	auto rows = writer.Query("SELECT i FROM t");
	REQUIRE(CHECK_COLUMN(rows, 0, {2}));
}

#endif
