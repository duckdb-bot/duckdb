#include "duckdb.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/block_manager.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/metadata/metadata_manager.hpp"
#include "duckdb/storage/storage_manager.hpp"

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <malloc.h>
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
//! Called at each allocation of this thread until it returns true
static thread_local std::function<bool()> *allocation_callback = nullptr;
//! An address in memory of this thread, and what is called once when that memory is released
static thread_local const void *watched_address = nullptr;
static thread_local std::function<void()> *release_callback = nullptr;

void *operator new(std::size_t size) {
	if (fail_new_at > 0 && --fail_new_at == 0) {
		failures++;
		throw std::bad_alloc();
	}
	if (allocation_callback) {
		// an allocation of the callback itself does not call it again
		auto callback = allocation_callback;
		allocation_callback = nullptr;
		if (!(*callback)()) {
			allocation_callback = callback;
		}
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

static void ReleaseMemory(void *pointer) noexcept {
	if (watched_address && pointer) {
		const auto start = reinterpret_cast<uintptr_t>(pointer);
		const auto watched = reinterpret_cast<uintptr_t>(watched_address);
		if (watched >= start && watched - start < malloc_usable_size(pointer)) {
			watched_address = nullptr;
			(*release_callback)();
		}
	}
	std::free(pointer);
}

void operator delete(void *pointer) noexcept {
	ReleaseMemory(pointer);
}

void operator delete(void *pointer, std::size_t) noexcept {
	ReleaseMemory(pointer);
}

void operator delete(void *pointer, const std::nothrow_t &) noexcept {
	ReleaseMemory(pointer);
}

static std::string database_path;
static std::string wal_path;

static void RemoveDatabaseFiles() {
	unlink(database_path.c_str());
	unlink(wal_path.c_str());
}

static void Check(bool condition, const char *message) {
	if (!condition) {
		std::fprintf(stderr, "Block list fault injection: %s\n", message);
		RemoveDatabaseFiles();
		std::abort();
	}
}

//! A block manager that waits for its own lock would never return
static void OnAlarm(int) {
	RemoveDatabaseFiles();
	_exit(1);
}

//! Runs the function while the allocation of this thread with the given number fails, 0 for none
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

//! Runs the function once for each of its allocations, which fails that time, and then once without a failure
//! Runs the check after each failure and returns how many allocations failed
template <class FUNC, class CHECK>
static size_t FailsAtEachAllocation(FUNC function, CHECK check_after_failure) {
	size_t allocation = 1;
	while (FailsAt(allocation, function)) {
		check_after_failure();
		allocation++;
	}
	return allocation - 1;
}

//! Hands out every free block, after which the next block that becomes free is the next one that is handed out
static std::set<duckdb::block_id_t> TakeFreeBlocks(duckdb::BlockManager &block_manager) {
	std::set<duckdb::block_id_t> blocks;
	for (auto count = block_manager.FreeBlocks(); count > 0; count--) {
		blocks.insert(block_manager.GetFreeBlockId());
	}
	return blocks;
}

//! The number of metadata blocks that can be written again
static duckdb::idx_t FreeMetadataBlocks(duckdb::BlockManager &block_manager) {
	duckdb::idx_t free_blocks = 0;
	for (auto &block : block_manager.GetMetadataManager().GetMetadataInfo()) {
		free_blocks += block.free_list.size();
	}
	return free_blocks;
}

//! A block that cannot be handed out stays where it was, at the end of the file or in the free list
//! Returns how many allocations of handing it out failed
static size_t CheckHandOut(duckdb::BlockManager &block_manager) {
	const auto free_blocks = block_manager.FreeBlocks();
	const auto total_blocks = block_manager.TotalBlocks();
	duckdb::block_id_t block_id = INVALID_BLOCK;
	const auto failed_allocations = FailsAtEachAllocation(
	    [&] { block_id = block_manager.GetFreeBlockId(); },
	    [&] {
		    Check(block_manager.FreeBlocks() == free_blocks, "a free block that could not be handed out is still free");
		    Check(block_manager.TotalBlocks() == total_blocks,
		          "a new block that could not be handed out does not exist");
	    });
	// a new block adds to the free blocks, a block of the free list returns to them
	block_manager.MarkBlockAsModified(block_id);
	Check(block_manager.FreeBlocks() == (free_blocks == 0 ? 1 : free_blocks), "a block is free once it is freed");
	return failed_allocations;
}

//! A new block that cannot be freed, as the rollback of an optimistic write frees it, is still a new block
static void CheckNewBlock(duckdb::BlockManager &block_manager) {
	auto block_id = block_manager.GetFreeBlockId();
	const auto free_blocks = block_manager.FreeBlocks();
	const auto failed_allocations = FailsAtEachAllocation(
	    [&] { block_manager.MarkBlockAsModified(block_id); },
	    [&] { Check(block_manager.FreeBlocks() == free_blocks, "a new block that could not be freed is not free"); });
	Check(failed_allocations > 0, "freeing a new block must fail");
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
	const auto failed_allocations = FailsAtEachAllocation(
	    [&] { block_manager.MarkBlockAsModified(block_id); },
	    [&] {
		    Check(block_manager.FreeBlocks() == free_blocks, "a new block in use that could not be freed is not free");
	    });
	Check(failed_allocations > 0, "freeing a new block in use must fail");
	Check(block_manager.FreeBlocks() == free_blocks, "a freed block with a handle is not free yet");
	handle.reset();
	Check(block_manager.FreeBlocks() == free_blocks + 1, "a new block in use is free once it is freed and let go");
}

//! A block of a commit that no header includes yet and that cannot be freed is still a block of that commit
//! Returns how many allocations of freeing it failed
static size_t CheckCommittedBlock(duckdb::BlockManager &block_manager) {
	const duckdb::transaction_t commit_id = 1;
	auto block_id = block_manager.GetFreeBlockId();
	block_manager.MarkBlockAsCommitted(block_id, commit_id);
	// freed by the next header once this succeeds
	return FailsAtEachAllocation(
	    [&] { block_manager.MarkBlockAsModified(block_id); },
	    [&] {
		    try {
			    block_manager.MarkBlockAsCommitted(block_id, commit_id);
		    } catch (const std::exception &) {
			    Check(false, "a committed block that could not be freed is still a block of its commit");
		    }
	    });
}

//! Registers the block and lets go of its handle inside the function, which frees the block or hands it over, once
//! the block manager holds the handle as well. When the block manager lets go in turn, the block has to be free
//! and nothing else, so it is handed out, freed and handed out again there, and is still a new block afterwards.
template <class FUNC>
static void CheckLastHandleInside(duckdb::BlockManager &block_manager, duckdb::block_id_t block_id, FUNC function) {
	// with no other free block, the block is the next one that is handed out once it is free
	const auto other_blocks = TakeFreeBlocks(block_manager);
	auto handle = block_manager.RegisterBlock(block_id);
	// makes the block manager the last owner of the handle
	std::function<bool()> let_go = [&] {
		if (handle.use_count() < 2) {
			return false;
		}
		handle.reset();
		return true;
	};
	bool handle_gone = false;
	bool usable = false;
	duckdb::block_id_t handed_out = INVALID_BLOCK;
	// runs inside the function, when the last owner lets go
	std::function<void()> use_block = [&] {
		handle_gone = true;
		try {
			const auto first = block_manager.GetFreeBlockId();
			block_manager.MarkBlockAsModified(first);
			handed_out = block_manager.GetFreeBlockId();
			usable = first == block_id && handed_out == block_id;
		} catch (const std::exception &) {
			usable = false;
		}
	};
	watched_address = handle.get();
	release_callback = &use_block;
	allocation_callback = &let_go;
	function();
	allocation_callback = nullptr;
	watched_address = nullptr;
	release_callback = nullptr;
	Check(handle_gone, "the last handle of the block must go while the block is freed or handed over");
	Check(usable, "a freed block is free and nothing else when its last handle is gone");
	const auto free_blocks = block_manager.FreeBlocks();
	block_manager.MarkBlockAsModified(handed_out);
	Check(block_manager.FreeBlocks() == free_blocks + 1, "a block that was handed out again is still a new block");
	for (auto other_block : other_blocks) {
		block_manager.MarkBlockAsModified(other_block);
	}
}

//! The last handle of a new block in use can go while the block is freed
static void CheckNewBlockWithLastHandle(duckdb::BlockManager &block_manager) {
	auto block_id = block_manager.GetFreeBlockId();
	CheckLastHandleInside(block_manager, block_id, [&] { block_manager.MarkBlockAsModified(block_id); });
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

//! A new database file in which blocks wait, because headers freed them after a transaction had started
struct WaitingBlocks {
	WaitingBlocks(duckdb::idx_t header_count, duckdb::idx_t block_count)
	    : db(OpenDatabase()), block_manager(GetBlockManager(db)), reader(db), writer(db) {
		Check(!writer.Query("SET debug_verify_blocks = true")->HasError(), "block verification");
		Check(!writer.Query("CREATE TABLE numbers AS SELECT 42 AS number")->HasError(), "a table for the reader");
		// what the next headers free waits for this transaction
		Check(!reader.Query("BEGIN")->HasError(), "the reader begins");
		Check(!reader.Query("SELECT * FROM numbers")->HasError(), "the reader starts before the headers");
		for (duckdb::idx_t header = 0; header < header_count; header++) {
			for (duckdb::idx_t block_idx = 0; block_idx < block_count; block_idx++) {
				blocks.push_back(block_manager.GetFreeBlockIdForCheckpoint());
				block_manager.MarkBlockAsModified(blocks.back());
			}
			// a checkpoint needs a change
			Check(!writer.Query("INSERT INTO numbers VALUES (42)")->HasError(), "a change to checkpoint");
			Check(!writer.Query("CHECKPOINT")->HasError(), "a header that frees the blocks");
		}
	}

	duckdb::DuckDB db;
	duckdb::BlockManager &block_manager;
	duckdb::Connection reader;
	duckdb::Connection writer;
	//! The blocks that wait
	std::vector<duckdb::block_id_t> blocks;

	//! Ends the transaction, after which a checkpoint finds every block of the file used or free
	void End() {
		Check(!reader.Query("ROLLBACK")->HasError(), "the reader ends");
		Check(!writer.Query("INSERT INTO numbers VALUES (42)")->HasError(), "a change to checkpoint");
		Check(!writer.Query("CHECKPOINT")->HasError(), "every block is used or free after the handing over");
	}
};

//! Blocks that headers freed and that wait for a transaction can all be used again when the allocation with the
//! given number fails while they are handed over, 0 for none. Returns whether the handing over got that far.
static bool CheckReuse(size_t allocation, bool two_headers) {
	using namespace duckdb;
	bool failed = false;
	{
		// one header that frees one block, or two headers of two blocks, the second of which frees metadata blocks too
		const idx_t count = two_headers ? 2 : 1;
		WaitingBlocks waiting(count, count);
		auto &block_manager = waiting.block_manager;
		// every second block has a handle, so it is still in use when it is handed over
		std::vector<shared_ptr<BlockHandle>> handles;
		for (idx_t i = 1; i < waiting.blocks.size(); i += 2) {
			handles.push_back(block_manager.RegisterBlock(waiting.blocks[i]));
		}
		const auto free_metadata_blocks = FreeMetadataBlocks(block_manager);
		// handed over as if the reader had ended
		failed = FailsAt(allocation, [&] { block_manager.ReuseFreedBlocks(MAX_TRANSACTION_ID); });
		// a failure inside the metadata manager costs it free blocks, a state that these checks leave alone
		const bool metadata_manager_failed = FreeMetadataBlocks(block_manager) < free_metadata_blocks;
		// what the failure left behind is handed over by the next call
		block_manager.ReuseFreedBlocks(MAX_TRANSACTION_ID);
		if (two_headers && !metadata_manager_failed) {
			// the metadata manager has taken back the metadata blocks of the second header
			Check(FreeMetadataBlocks(block_manager) > free_metadata_blocks,
			      "metadata blocks that waited for a transaction can be written again");
		}
		handles.clear();
		const auto handed_out = TakeFreeBlocks(block_manager);
		for (auto block_id : waiting.blocks) {
			Check(handed_out.count(block_id) == 1, "a block that waited for a transaction can be used again");
		}
		for (auto block_id : handed_out) {
			block_manager.MarkBlockAsModified(block_id);
		}
		waiting.End();
	}
	RemoveDatabaseFiles();
	return failed;
}

//! Every allocation of the handing over fails once, each time in a new database file
static void CheckReuseSweep(bool two_headers) {
	size_t allocation = 1;
	while (CheckReuse(allocation, two_headers)) {
		allocation++;
	}
	Check(allocation > 1, "handing over the freed blocks must fail");
}

//! The last handle of a block that waited for a transaction can go while the block is handed over
static void CheckReuseWithLastHandle() {
	{
		WaitingBlocks waiting(1, 1);
		auto &block_manager = waiting.block_manager;
		CheckLastHandleInside(block_manager, waiting.blocks[0],
		                      [&] { block_manager.ReuseFreedBlocks(duckdb::MAX_TRANSACTION_ID); });
		waiting.End();
	}
	RemoveDatabaseFiles();
}

//! Lets a checkpoint that verifies its blocks find every block of the file used or free
static void CheckEveryBlock(duckdb::DuckDB &db, const char *change) {
	duckdb::Connection con(db);
	Check(!con.Query("SET debug_verify_blocks = true")->HasError(), "block verification");
	Check(!con.Query(change)->HasError(), "a change to checkpoint");
	Check(!con.Query("CHECKPOINT")->HasError(), "every block is used or free");
}

static void CheckBlockLists() {
	{
		auto db = OpenDatabase();
		auto &block_manager = GetBlockManager(db);
		Check(block_manager.FreeBlocks() == 0, "the first block that is handed out is a new one");
		// no block was new before, so the table of new blocks allocates its buckets as well as an entry
		Check(CheckHandOut(block_manager) > 1,
		      "handing out the first new block must fail for its entry and its buckets");
		// the same block, now from the free list
		Check(CheckHandOut(block_manager) > 0, "handing out a free block must fail");
		CheckNewBlock(block_manager);
		CheckLastHandle(block_manager);
		CheckNewBlockInUse(block_manager);
		// no block waited for a header before, so their table allocates its buckets as well as an entry
		Check(CheckCommittedBlock(block_manager) > 1,
		      "freeing the first committed block must fail for its entry and its buckets");
		CheckNewBlockWithLastHandle(block_manager);
		CheckEveryBlock(db, "CREATE TABLE numbers AS SELECT 42 AS number");
	}
	{
		auto db = OpenDatabase();
		auto &block_manager = GetBlockManager(db);
		Check(block_manager.FreeBlocks() > 0, "the block that the header freed is free when the file is opened again");
		// no block of the reopened file is new yet, so a block of the free list allocates the buckets as well
		Check(CheckHandOut(block_manager) > 1,
		      "handing out the first free block must fail for its entry and its buckets");
		CheckEveryBlock(db, "INSERT INTO numbers VALUES (42)");
	}
	RemoveDatabaseFiles();
	CheckReuseSweep(false);
	// without a failure the metadata blocks of a header are handed over as well
	CheckReuse(0, true);
	CheckReuseWithLastHandle();
}

int main(int argc, char **argv) {
	// the arguments are the path of the database file, which must not exist, and optionally the ID of the process
	// that started this one and "exhaustive" for the slow checks
	if (argc < 2) {
		std::fprintf(stderr, "usage: %s <database file> [<parent process>] [exhaustive]\n", argv[0]);
		return 2;
	}
	database_path = argv[1];
	wal_path = database_path + ".wal";
	if (access(database_path.c_str(), F_OK) == 0 || access(wal_path.c_str(), F_OK) == 0) {
		std::fprintf(stderr, "Block list fault injection: %s exists\n", database_path.c_str());
		return 2;
	}
	bool exhaustive = false;
	std::string parent;
	for (int i = 2; i < argc; i++) {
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
	Check(signal(SIGALRM, OnAlarm) != SIG_ERR, "alarm handler registration");
	alarm(60);
	if (exhaustive) {
		CheckReuseSweep(true);
	} else {
		CheckBlockLists();
	}
	alarm(0);
	std::puts("Block list allocation-failure checks passed");
}
