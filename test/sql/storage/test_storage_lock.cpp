#include "catch.hpp"
#include "duckdb.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/storage_lock.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

using namespace duckdb;

TEST_CASE("StorageLock key ownership and TryUpgradeCheckpointLock validation", "[storage]") {
	StorageLock lock;

	// Empty key cannot be upgraded
	StorageLockKey empty_key;
	REQUIRE(!empty_key);
#ifndef DUCKDB_CRASH_ON_ASSERT
	REQUIRE_THROWS_MATCHES(lock.TryUpgradeCheckpointLock(empty_key), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("requires a held shared lock")));
#endif

	// Exclusive key cannot be upgraded
	auto excl = lock.GetExclusiveLock();
	REQUIRE(excl);
	REQUIRE(excl.GetType() == StorageLockType::EXCLUSIVE);
#ifndef DUCKDB_CRASH_ON_ASSERT
	REQUIRE_THROWS_MATCHES(lock.TryUpgradeCheckpointLock(excl), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("requires a held shared lock")));
#endif

	// TryGetExclusiveLock fails while held and succeeds after move/reset
	REQUIRE(!lock.TryGetExclusiveLock());
	StorageLockKey moved_excl(std::move(excl));
	REQUIRE(!excl);
	REQUIRE(moved_excl);
	moved_excl.Reset();
	REQUIRE(!moved_excl);

	auto try_excl = lock.TryGetExclusiveLock();
	REQUIRE(try_excl);
	try_excl.Reset();

	// Upgrade fails when another reader is present, succeeds when sole reader
	auto r1 = lock.GetSharedLock();
	auto r2 = lock.GetSharedLock();
	REQUIRE(!lock.TryUpgradeCheckpointLock(r1));
	r2.Reset();

	auto upgraded = lock.TryUpgradeCheckpointLock(r1);
	REQUIRE(upgraded);
	REQUIRE(upgraded.GetType() == StorageLockType::EXCLUSIVE);

	// Move-assigning an empty key releases the previously held lock
	upgraded = StorageLockKey();
	REQUIRE(!upgraded);
	r1.Reset();

	REQUIRE(lock.TryGetExclusiveLock());
}

TEST_CASE("StorageLock checkpoint-upgrade keys wake waiters in either release order", "[storage]") {
	for (bool release_exclusive_first : {true, false}) {
		StorageLock lock;
		auto shared = lock.GetSharedLock();
		auto exclusive = lock.TryUpgradeCheckpointLock(shared);
		REQUIRE(exclusive);

		std::promise<void> reader_started;
		std::atomic<bool> writer_acquired {false};
		std::atomic<bool> reader_acquired {false};

		auto acquire_exclusive = [&]() {
			auto key = lock.GetExclusiveLock();
			writer_acquired.store(static_cast<bool>(key));
			key.Reset();
		};

		std::thread reader([&]() {
			reader_started.set_value();
			auto key = lock.GetSharedLock();
			reader_acquired.store(static_cast<bool>(key));
			key.Reset();
		});

		reader_started.get_future().wait();

		std::thread writer;
		if (release_exclusive_first) {
			exclusive.Reset();
			// Start writer after releasing exclusive so only a shared release can wake it
			writer = std::thread(acquire_exclusive);
			while (lock.try_lock_shared()) {
				lock.unlock_shared();
				std::this_thread::yield();
			}
			shared.Reset();
		} else {
			std::promise<void> writer_started;
			writer = std::thread([&]() {
				writer_started.set_value();
				acquire_exclusive();
			});
			writer_started.get_future().wait();
			shared.Reset();
			exclusive.Reset();
		}

		writer.join();
		reader.join();
		REQUIRE(writer_acquired.load());
		REQUIRE(reader_acquired.load());
	}
}

TEST_CASE("StorageLock concurrent shared and exclusive access", "[storage]") {
	StorageLock lock;
	uint64_t protected_a = 0;
	uint64_t protected_b = 0;
	std::atomic<uint64_t> active_readers {0};
	std::atomic<uint64_t> active_writers {0};
	std::atomic<bool> failed {false};

	constexpr idx_t READER_THREADS = 4;
	constexpr idx_t WRITER_THREADS = 2;
	constexpr idx_t READER_ITERS = 2000;
	constexpr idx_t WRITER_ITERS = 300;

	std::vector<std::thread> threads;
	threads.reserve(READER_THREADS + WRITER_THREADS);

	for (idx_t t = 0; t < READER_THREADS; t++) {
		threads.emplace_back([&, t]() {
			for (idx_t i = 0; i < READER_ITERS; i++) {
				if ((i + t) % 5 == 0) {
					if (!lock.try_lock_shared()) {
						continue;
					}
					active_readers.fetch_add(1, std::memory_order_relaxed);
					if (active_writers.load(std::memory_order_relaxed) != 0 || protected_a != protected_b) {
						failed.store(true, std::memory_order_relaxed);
					}
					active_readers.fetch_sub(1, std::memory_order_relaxed);
					lock.unlock_shared();
					continue;
				}
				auto shared = lock.GetSharedLock();
				active_readers.fetch_add(1, std::memory_order_relaxed);
				if (active_writers.load(std::memory_order_relaxed) != 0 || protected_a != protected_b) {
					failed.store(true, std::memory_order_relaxed);
				}
				if ((i + t) % 31 == 0) {
					active_readers.fetch_sub(1, std::memory_order_relaxed);
					auto upgraded = lock.TryUpgradeCheckpointLock(shared);
					if (upgraded) {
						active_writers.fetch_add(1, std::memory_order_relaxed);
						if (active_readers.load(std::memory_order_relaxed) != 0 ||
						    active_writers.load(std::memory_order_relaxed) != 1 || protected_a != protected_b) {
							failed.store(true, std::memory_order_relaxed);
						}
						protected_a++;
						protected_b++;
						active_writers.fetch_sub(1, std::memory_order_relaxed);
						if (((i + t) / 31) % 2 == 0) {
							shared.Reset();
						}
						upgraded.Reset();
					}
				} else {
					active_readers.fetch_sub(1, std::memory_order_relaxed);
				}
			}
		});
	}

	for (idx_t t = 0; t < WRITER_THREADS; t++) {
		threads.emplace_back([&, t]() {
			for (idx_t i = 0; i < WRITER_ITERS; i++) {
				StorageLockKey excl = ((i + t) % 4 == 0) ? lock.TryGetExclusiveLock() : lock.GetExclusiveLock();
				if (!excl) {
					continue;
				}
				active_writers.fetch_add(1, std::memory_order_relaxed);
				if (active_readers.load(std::memory_order_relaxed) != 0 ||
				    active_writers.load(std::memory_order_relaxed) != 1 || protected_a != protected_b) {
					failed.store(true, std::memory_order_relaxed);
				}
				protected_a++;
				protected_b++;
				active_writers.fetch_sub(1, std::memory_order_relaxed);
			}
		});
	}

	for (auto &thread : threads) {
		thread.join();
	}

	REQUIRE(!failed.load());
	REQUIRE(protected_a == protected_b);
	REQUIRE(protected_a >= WRITER_THREADS * (WRITER_ITERS - WRITER_ITERS / 4));
}

TEST_CASE("StorageLock waiting writer drains multiple readers", "[storage]") {
	StorageLock lock;
	auto r1 = lock.GetSharedLock();
	auto r2 = lock.GetSharedLock();

	std::atomic<bool> writer_acquired {false};
	std::thread writer([&]() {
		auto excl = lock.GetExclusiveLock();
		writer_acquired.store(static_cast<bool>(excl), std::memory_order_release);
	});

	while (lock.try_lock_shared()) {
		lock.unlock_shared();
		std::this_thread::yield();
	}

	// Releasing the first reader takes the fast path while WRITER_BIT is set; writer must stay blocked
	r1.Reset();
	REQUIRE(!lock.try_lock_shared());
	REQUIRE(!writer_acquired.load(std::memory_order_acquire));

	// Releasing the last reader takes the slow path and wakes the waiting writer
	r2.Reset();
	writer.join();
	REQUIRE(writer_acquired.load(std::memory_order_acquire));
}

TEST_CASE("Statements that wait for a running checkpoint can be interrupted and timed out", "[storage]") {
	DuckDB db(nullptr);
	Connection interrupted(db);
	Connection limited(db);
	Connection patient(db);
	REQUIRE_NO_FAIL(limited.Query("SET max_execution_time = 50"));
	REQUIRE_NO_FAIL(patient.Query("CREATE TABLE t AS SELECT 1 AS i"));
	REQUIRE_NO_FAIL(patient.Query("CREATE TABLE k(i INTEGER PRIMARY KEY)"));
	REQUIRE_NO_FAIL(patient.Query("INSERT INTO k VALUES (5), (6)"));

	// hold the locks that a checkpoint holds while it runs
	auto attached = DatabaseManager::Get(*patient.context).GetDatabase(Identifier("memory"));
	auto &manager = DuckTransactionManager::Get(*attached);
	auto checkpoint_lock = manager.TryGetCheckpointLock();
	auto vacuum_lock = manager.TryGetVacuumLock();
	REQUIRE(checkpoint_lock);
	REQUIRE(vacuum_lock);

	// nothing ends this statement, so it waits for the locks
	std::atomic<bool> inserted(false);
	std::thread insert([&]() {
		patient.Query("INSERT INTO t VALUES (4)");
		inserted = true;
	});

	const vector<string> queries = {
	    "UPDATE t SET i = 2",          "INSERT INTO t VALUES (3)", "ANALYZE t",
	    "SELECT i FROM k WHERE i = 5", "PRAGMA database_size",     "FROM pragma_metadata_info()"};
	vector<string> errors;
	for (bool interrupt : {true, false}) {
		auto &con = interrupt ? interrupted : limited;
		for (auto &query : queries) {
			std::atomic<bool> finished(false);
			std::thread watcher([&]() {
				for (idx_t i = 0; i < 10000 && !finished; i++) {
					// the query needs time to reach the locks, and it forgets an interrupt that comes before it starts
					if (interrupt && i >= 50) {
						con.Interrupt();
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				if (!finished) {
					// nothing ended the query, so let it have the locks
					checkpoint_lock.Reset();
					vacuum_lock.Reset();
				}
			});
			auto result = con.Query(query);
			finished = true;
			watcher.join();
			errors.push_back(result->HasError() ? result->GetError() : "no error");
		}
	}
	const bool locks_held = checkpoint_lock && vacuum_lock && !inserted;
	checkpoint_lock.Reset();
	vacuum_lock.Reset();
	insert.join();
	REQUIRE(locks_held);
	for (idx_t i = 0; i < errors.size(); i++) {
		INFO(queries[i % queries.size()]);
		REQUIRE_THAT(errors[i],
		             Catch::Contains(i < queries.size() ? "Interrupted!" : "Query exceeded maximum execution time"));
	}

	// all of them run now
	for (auto &query : queries) {
		REQUIRE_NO_FAIL(patient.Query(query));
	}
	auto result = patient.Query("SELECT i FROM t ORDER BY i");
	REQUIRE(CHECK_COLUMN(result, 0, {2, 2, 3}));
}
