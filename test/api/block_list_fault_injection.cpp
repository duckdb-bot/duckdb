#include "duckdb.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/block_manager.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/storage_manager.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <set>
#include <string>
#include <vector>
#include <sys/prctl.h>
#include <unistd.h>

// This executable replaces the global operator new, which the library then uses as well, so that an allocation of
// the block manager can be made to fail without a hook in the library.

//! Which of the next allocations of this thread fails, 1 for the next one and 0 for none
static thread_local size_t fail_new_at = 0;
//! The number of allocations of this thread that were made to fail
static thread_local size_t failures = 0;

void *operator new(std::size_t size) {
	if (fail_new_at > 0 && --fail_new_at == 0) {
		failures++;
		throw std::bad_alloc();
	}
	auto result = std::malloc(size == 0 ? 1 : size);
	if (!result) {
		throw std::bad_alloc();
	}
	return result;
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
	try {
		return operator new(size);
	} catch (const std::bad_alloc &) {
		return nullptr;
	}
}

void operator delete(void *pointer) noexcept {
	std::free(pointer);
}

void operator delete(void *pointer, std::size_t) noexcept {
	std::free(pointer);
}

void operator delete(void *pointer, const std::nothrow_t &) noexcept {
	std::free(pointer);
}

static char database_directory[] = "/tmp/duckdb_block_list_fault_injection_XXXXXX";
static std::string database_path;
static std::string wal_path;

static void RemoveDatabaseFiles() {
	unlink(database_path.c_str());
	unlink(wal_path.c_str());
}

static void RemoveDatabase() {
	RemoveDatabaseFiles();
	rmdir(database_directory);
}

static void Check(bool condition, const char *message) {
	if (!condition) {
		std::fprintf(stderr, "Block list fault injection: %s\n", message);
		RemoveDatabase();
		std::abort();
	}
}

//! A block manager that waits for its own lock would never return
static void OnAlarm(int) {
	RemoveDatabase();
	_exit(1);
}

//! Runs the function while the allocation of this thread with the given number fails
//! Returns whether the function got that far, in which case the failure has to reach the caller
template <class FUNC>
static bool FailsAt(size_t allocation, FUNC function) {
	const auto previous_failures = failures;
	bool failed = false;
	fail_new_at = allocation;
	try {
		function();
	} catch (const std::bad_alloc &) {
		failed = true;
	}
	fail_new_at = 0;
	Check(failed == (failures != previous_failures), "a failed allocation must reach the caller");
	return failed;
}

//! A block that cannot be handed out stays where it was, at the end of the file or in the free list
static void CheckHandOut(duckdb::BlockManager &block_manager) {
	Check(block_manager.FreeBlocks() == 0, "the first block that is handed out is a new one");
	for (duckdb::idx_t round = 0; round < 2; round++) {
		const auto free_blocks = block_manager.FreeBlocks();
		const auto total_blocks = block_manager.TotalBlocks();
		Check(FailsAt(1, [&] { block_manager.GetFreeBlockId(); }), "handing out a block must fail");
		Check(block_manager.FreeBlocks() == free_blocks, "a free block that could not be handed out is still free");
		Check(block_manager.TotalBlocks() == total_blocks, "a new block that could not be handed out does not exist");
		// the second round finds this block in the free list
		block_manager.MarkBlockAsModified(block_manager.GetFreeBlockId());
		Check(block_manager.FreeBlocks() == 1, "a new block is free once it is freed");
	}
}

//! A new block that cannot be freed, as the rollback of an optimistic write frees it, is still a new block
static void CheckNewBlock(duckdb::BlockManager &block_manager) {
	auto block_id = block_manager.GetFreeBlockId();
	const auto free_blocks = block_manager.FreeBlocks();
	Check(FailsAt(1, [&] { block_manager.MarkBlockAsModified(block_id); }), "freeing a new block must fail");
	block_manager.MarkBlockAsModified(block_id);
	Check(block_manager.FreeBlocks() == free_blocks + 1, "a new block is free once it is freed after the failure");
}

//! A freed block with a handle is free once its last handle is gone, which does not depend on an allocation
static void CheckLastHandle(duckdb::BlockManager &block_manager) {
	auto block_id = block_manager.GetFreeBlockId();
	auto handle = block_manager.RegisterBlock(block_id);
	block_manager.MarkBlockAsModified(block_id);
	const auto free_blocks = block_manager.FreeBlocks();
	fail_new_at = 1;
	handle.reset();
	fail_new_at = 0;
	Check(block_manager.FreeBlocks() == free_blocks + 1, "a freed block is free once its last handle is gone");
}

//! A new block with a handle that cannot be freed is still a new block
static void CheckNewBlockInUse(duckdb::BlockManager &block_manager) {
	auto block_id = block_manager.GetFreeBlockId();
	auto handle = block_manager.RegisterBlock(block_id);
	const auto free_blocks = block_manager.FreeBlocks();
	Check(FailsAt(1, [&] { block_manager.MarkBlockAsModified(block_id); }), "freeing a new block in use must fail");
	block_manager.MarkBlockAsModified(block_id);
	Check(block_manager.FreeBlocks() == free_blocks, "a freed block with a handle is not free yet");
	handle.reset();
	Check(block_manager.FreeBlocks() == free_blocks + 1, "a new block in use is free once it is freed and let go");
}

//! A block of a commit that no header includes yet and that cannot be freed is still a block of that commit
static void CheckCommittedBlock(duckdb::BlockManager &block_manager) {
	const duckdb::transaction_t commit_id = 1;
	auto block_id = block_manager.GetFreeBlockId();
	block_manager.MarkBlockAsCommitted(block_id, commit_id);
	Check(FailsAt(1, [&] { block_manager.MarkBlockAsModified(block_id); }), "freeing a committed block must fail");
	try {
		block_manager.MarkBlockAsCommitted(block_id, commit_id);
	} catch (const std::exception &) {
		Check(false, "a committed block that could not be freed is still a block of its commit");
	}
	// freed by the next header
	block_manager.MarkBlockAsModified(block_id);
}

//! Opens the database file with one thread, so that what the checks start runs on their thread
static duckdb::DuckDB OpenDatabase() {
	duckdb::DBConfig config;
	config.SetOptionByName("threads", duckdb::Value::BIGINT(1));
	return duckdb::DuckDB(database_path, &config);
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

//! Blocks that headers freed and that wait for a transaction can all be used again when the allocation with the
//! given number fails while they are handed over. Returns whether the handing over got that far.
static bool CheckReuse(size_t allocation, bool exhaustive) {
	using namespace duckdb;
	// one header that frees one block, or two headers of two blocks, the second of which frees metadata blocks too
	const idx_t header_count = exhaustive ? 2 : 1;
	const idx_t block_count = exhaustive ? 2 : 1;
	bool failed = false;
	{
		auto db = OpenDatabase();
		auto &block_manager = GetBlockManager(db);
		Connection reader(db);
		Connection writer(db);
		Check(!writer.Query("SET debug_verify_blocks = true")->HasError(), "block verification");
		Check(!writer.Query("CREATE TABLE numbers AS SELECT 42 AS number")->HasError(), "a table for the reader");
		// what the next headers free waits for this transaction
		Check(!reader.Query("BEGIN")->HasError(), "the reader begins");
		Check(!reader.Query("SELECT * FROM numbers")->HasError(), "the reader starts before the headers");
		std::vector<block_id_t> blocks;
		for (idx_t header = 0; header < header_count; header++) {
			for (idx_t i = 0; i < block_count; i++) {
				blocks.push_back(block_manager.GetFreeBlockIdForCheckpoint());
				block_manager.MarkBlockAsModified(blocks.back());
			}
			// a checkpoint needs a change
			Check(!writer.Query("INSERT INTO numbers VALUES (42)")->HasError(), "a change to checkpoint");
			Check(!writer.Query("CHECKPOINT")->HasError(), "a header that frees the blocks");
		}
		// every second block has a handle, so it is still in use when it is handed over
		std::vector<shared_ptr<BlockHandle>> handles;
		for (idx_t i = 1; i < blocks.size(); i += 2) {
			handles.push_back(block_manager.RegisterBlock(blocks[i]));
		}
		// handed over as if the reader had ended
		failed = FailsAt(allocation, [&] { block_manager.ReuseFreedBlocks(MAX_TRANSACTION_ID); });
		// what the failure left behind is handed over by the next call
		block_manager.ReuseFreedBlocks(MAX_TRANSACTION_ID);
		handles.clear();
		std::set<block_id_t> handed_out;
		for (auto count = block_manager.FreeBlocks(); count > 0; count--) {
			handed_out.insert(block_manager.GetFreeBlockId());
		}
		for (auto block_id : blocks) {
			Check(handed_out.count(block_id) == 1, "a block that waited for a transaction can be used again");
		}
		for (auto block_id : handed_out) {
			block_manager.MarkBlockAsModified(block_id);
		}
		Check(!reader.Query("ROLLBACK")->HasError(), "the reader ends");
		if (exhaustive) {
			Check(!writer.Query("INSERT INTO numbers VALUES (42)")->HasError(), "a change to checkpoint");
			Check(!writer.Query("CHECKPOINT")->HasError(), "every block is used or free after the handing over");
		}
	}
	RemoveDatabaseFiles();
	return failed;
}

//! Every allocation of the handing over fails once, each time in a new database file
static void CheckReuseSweep(bool exhaustive) {
	size_t allocation = 1;
	while (CheckReuse(allocation, exhaustive)) {
		allocation++;
	}
	Check(allocation > 1, "handing over the freed blocks must fail");
}

static void CheckBlockLists() {
	using namespace duckdb;
	{
		auto db = OpenDatabase();
		auto &block_manager = GetBlockManager(db);
		CheckHandOut(block_manager);
		CheckNewBlock(block_manager);
		CheckLastHandle(block_manager);
		CheckNewBlockInUse(block_manager);
		CheckCommittedBlock(block_manager);

		// a checkpoint that verifies its blocks finds every block of the file used or free
		Connection con(db);
		Check(!con.Query("SET debug_verify_blocks = true")->HasError(), "block verification");
		Check(!con.Query("CREATE TABLE numbers AS SELECT 42 AS number")->HasError(), "a change to checkpoint");
		Check(!con.Query("CHECKPOINT")->HasError(), "every block is used or free");
	}
	RemoveDatabaseFiles();
	CheckReuseSweep(false);
}

int main(int argc, char **argv) {
	// the optional arguments are the ID of the process that started this one, and "exhaustive" for the slow checks
	bool exhaustive = false;
	std::string parent;
	for (int i = 1; i < argc; i++) {
		if (std::string(argv[i]) == "exhaustive") {
			exhaustive = true;
		} else {
			parent = argv[i];
		}
	}
	if (!parent.empty()) {
		Check(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0, "parent-death signal registration");
		// The test process may have exited before signal registration.
		if (std::to_string(getppid()) != parent) {
			return 1;
		}
	}
	Check(mkdtemp(database_directory) != nullptr, "a directory for the database file");
	database_path = std::string(database_directory) + "/block_list.db";
	wal_path = database_path + ".wal";
	Check(signal(SIGALRM, OnAlarm) != SIG_ERR, "alarm handler registration");
	alarm(300);
	if (exhaustive) {
		CheckReuseSweep(true);
	} else {
		CheckBlockLists();
	}
	alarm(0);
	RemoveDatabase();
	std::puts("Block list allocation-failure checks passed");
}
