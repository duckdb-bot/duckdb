#include "allocation_failure_injection.hpp"

#include "duckdb.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/block_manager.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/storage_manager.hpp"

// The other owner of the block lets go when the allocation fails, as a second thread with a handle could.
static duckdb::shared_ptr<duckdb::BlockHandle> other_owner;

static char database_directory[] = "/tmp/duckdb_free_block_fault_injection_XXXXXX";
static std::string database_path;
static std::string wal_path;

static void RemoveDatabase() {
	unlink(database_path.c_str());
	unlink(wal_path.c_str());
	rmdir(database_directory);
}

//! A block manager that waits for its own lock would never return
static void OnAlarm(int) {
	RemoveDatabase();
	_exit(1);
}

static void CheckFreeBlockWithLastHandle() {
	using namespace duckdb;
	// one thread and no threads for asynchronous IO, the check needs neither
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(database_path, &config);
	optional_ptr<BlockManager> block_manager;
	for (auto &attached : DatabaseManager::Get(*db.instance).GetDatabases()) {
		if (!attached->IsSystem() && !attached->IsTemporary()) {
			block_manager = &attached->GetStorageManager().GetBlockManager();
		}
	}
	Check(block_manager.get() != nullptr, "the database has a block manager");

	// a new block that is registered, so freeing it finds a handle and records the block as still in use
	auto block_id = block_manager->GetFreeBlockId();
	other_owner = block_manager->RegisterBlock(block_id);
	on_failed_allocation = [] {
		other_owner.reset();
	};
	const size_t previous_failures = failures;
	bool failed = false;
	fail_new_at = 1;
	try {
		block_manager->MarkBlockAsModified(block_id);
	} catch (const std::bad_alloc &) {
		failed = true;
	}
	fail_new_at = 0;
	on_failed_allocation = nullptr;
	Check(failures == previous_failures + 1 && failed, "the allocation for the block in use must fail");
	Check(other_owner.get() == nullptr, "the other owner let go of the block");

	// the lock of the block manager is free again
	auto next_block_id = block_manager->GetFreeBlockId();
	auto handle = block_manager->RegisterBlock(next_block_id);
	Check(handle.get() != nullptr, "blocks can be allocated and registered after the failure");
	handle.reset();
	block_manager->MarkBlockAsModified(next_block_id);
}

int main(int argc, char **argv) {
	if (!FollowParentProcess(argc, argv)) {
		return 1;
	}
	Check(mkdtemp(database_directory) != nullptr, "a directory for the database file");
	database_path = std::string(database_directory) + "/free_block.db";
	wal_path = database_path + ".wal";
	Check(signal(SIGALRM, OnAlarm) != SIG_ERR, "alarm handler registration");
	alarm(60);
	CheckFreeBlockWithLastHandle();
	alarm(0);
	RemoveDatabase();
	std::puts("Free block allocation-failure checks passed");
}
