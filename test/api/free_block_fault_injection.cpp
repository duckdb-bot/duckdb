#include "allocation_failure_injection.hpp"

#include "duckdb.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/block_manager.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/storage_manager.hpp"

#include <cerrno>
#include <functional>
#include <sys/stat.h>

// The other owner of the block lets go when the allocation fails, as a second thread with a handle could.
static duckdb::shared_ptr<duckdb::BlockHandle> other_owner;

// The directory of the tests, relative to the working directory that the test passes on
static constexpr const char *TEST_DIRECTORY = "duckdb_unittest_tempdir";
static std::string database_directory = std::string(TEST_DIRECTORY) + "/free_block_fault_injection_XXXXXX";
static std::string database_path;
static std::string wal_path;

static void RemoveDatabaseFile() {
	unlink(database_path.c_str());
	unlink(wal_path.c_str());
}

static void RemoveDatabase() {
	RemoveDatabaseFile();
	rmdir(database_directory.c_str());
}

//! A block manager that waits for its own lock would never return
static void OnAlarm(int) {
	RemoveDatabase();
	_exit(1);
}

//! Opens a new database file with one thread and no threads for asynchronous IO, the checks need neither
static duckdb::unique_ptr<duckdb::DuckDB> OpenNewDatabase() {
	using namespace duckdb;
	RemoveDatabaseFile();
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	return make_uniq<DuckDB>(database_path, &config);
}

static duckdb::BlockManager &GetBlockManager(duckdb::DuckDB &db) {
	using namespace duckdb;
	optional_ptr<BlockManager> block_manager;
	for (auto &attached : DatabaseManager::Get(*db.instance).GetDatabases()) {
		if (!attached->IsSystem() && !attached->IsTemporary()) {
			block_manager = &attached->GetStorageManager().GetBlockManager();
		}
	}
	Check(block_manager.get() != nullptr, "the database has a block manager");
	return *block_manager;
}

static void Execute(duckdb::Connection &con, const std::string &query) {
	auto result = con.Query(query);
	if (result->HasError()) {
		Check(false, result->GetError().c_str());
	}
}

//! Frees the block of the other owner with the given call, failing its allocations one after the other until one
//! fails while the block manager has a handle of the block too, which the other owner then leaves as the last one
static void FreeBlockWithFailingAllocation(const std::function<void()> &free_block) {
	Check(other_owner.get() != nullptr, "the other owner has a handle of the block");
	duckdb::weak_ptr<duckdb::BlockHandle> handle(other_owner);
	on_failed_allocation = [] {
		if (other_owner.use_count() > 1) {
			other_owner.reset();
		}
	};
	for (size_t failing_allocation = 1; other_owner; failing_allocation++) {
		const size_t previous_failures = failures;
		bool failed = false;
		fail_new_at = failing_allocation;
		try {
			free_block();
		} catch (const std::bad_alloc &) {
			failed = true;
		}
		fail_new_at = 0;
		Check(failures == previous_failures + 1 && failed, "the allocation for the block in use must fail");
	}
	on_failed_allocation = nullptr;
	Check(handle.expired(), "the block manager dropped the last handle of the block");
}

//! Allocates, registers and frees another block, which takes the lock of the block manager
static void CheckLockIsFree(duckdb::BlockManager &block_manager) {
	auto block_id = block_manager.GetFreeBlockId();
	auto handle = block_manager.RegisterBlock(block_id);
	Check(handle.get() != nullptr, "blocks can be allocated and registered after the failure");
	handle.reset();
	block_manager.MarkBlockAsModified(block_id);
}

static void CheckFreeBlockWithLastHandle() {
	auto db = OpenNewDatabase();
	auto &block_manager = GetBlockManager(*db);

	// a new block that is registered, so freeing it finds a handle and records the block as still in use
	auto block_id = block_manager.GetFreeBlockId();
	other_owner = block_manager.RegisterBlock(block_id);
	FreeBlockWithFailingAllocation([&] { block_manager.MarkBlockAsModified(block_id); });
	CheckLockIsFree(block_manager);
}

static void CheckReusedBlockWithLastHandle() {
	using namespace duckdb;
	auto db = OpenNewDatabase();
	auto &block_manager = GetBlockManager(*db);
	Connection con(*db);
	Connection reader(*db);
	Execute(con, "CREATE TABLE readable (i INTEGER)");

	// a registered block of the file that is no longer needed, which the next checkpoint frees
	auto block_id = block_manager.GetFreeBlockIdForCheckpoint();
	other_owner = block_manager.RegisterBlock(block_id);
	block_manager.MarkBlockAsModified(block_id);
	// a transaction that started before that checkpoint keeps the block from being reused right away
	Execute(reader, "BEGIN");
	Execute(reader, "SELECT count(*) FROM readable");
	Execute(con, "CHECKPOINT");

	// reusing the block as if that transaction had ended finds the handle and records the block as still in use
	FreeBlockWithFailingAllocation([&] { block_manager.ReuseFreedBlocks(MAX_TRANSACTION_ID); });
	CheckLockIsFree(block_manager);
}

int main(int argc, char **argv) {
	if (!FollowParentProcess(argc, argv)) {
		return 1;
	}
	Check(mkdir(TEST_DIRECTORY, 0755) == 0 || errno == EEXIST, "the directory of the tests");
	Check(mkdtemp(&database_directory[0]) != nullptr, "a directory for the database file");
	database_path = database_directory + "/free_block.db";
	wal_path = database_path + ".wal";
	Check(signal(SIGALRM, OnAlarm) != SIG_ERR, "alarm handler registration");
	alarm(60);
	CheckFreeBlockWithLastHandle();
	CheckReusedBlockWithLastHandle();
	alarm(0);
	RemoveDatabase();
	std::puts("Free block allocation-failure checks passed");
}
