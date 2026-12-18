#include "allocation_failure_injection.hpp"

#include "duckdb.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/in_memory_block_manager.hpp"
#include "duckdb/storage/metadata/metadata_manager.hpp"
#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {
//! A block manager that fails to release freed blocks and leaves its caller one allocation short
class FailingReuseBlockManager : public InMemoryBlockManager {
public:
	using InMemoryBlockManager::InMemoryBlockManager;

	void ReuseFreedBlocks(transaction_t lowest_active_start) override {
		reuse_calls++;
		fail_new_at = 1;
		throw std::bad_alloc();
	}

	atomic<idx_t> reuse_calls {0};
};
} // namespace duckdb

static void CheckFreedBlockReuseFailure() {
	using namespace duckdb;
	// one thread, so that the statements below end their transactions on this thread
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	Connection con(db);
	// the warning is only built when it is logged
	Check(!con.Query("CALL enable_logging(level = 'warning')")->HasError(), "warnings are logged");
	shared_ptr<AttachedDatabase> attached;
	for (auto &database : DatabaseManager::Get(*db.instance).GetDatabases()) {
		if (!database->IsSystem() && !database->IsTemporary()) {
			attached = database;
		}
	}
	Check(attached.get() != nullptr, "the database is attached");
	auto &storage = attached->GetStorageManager().Cast<SingleFileStorageManager>();
	// the block manager of the database is kept alive and put back, so what refers to it stays valid
	auto original = std::move(storage.block_manager);
	auto failing = make_uniq<FailingReuseBlockManager>(BufferManager::GetBufferManager(*attached),
	                                                   DEFAULT_BLOCK_ALLOC_SIZE, DEFAULT_BLOCK_HEADER_STORAGE_SIZE);
	auto &failing_ref = *failing;
	storage.block_manager = std::move(failing);

	// the end of a transaction releases freed blocks, after a commit and after a rollback
	for (auto &statements : {"CREATE SCHEMA committed", "BEGIN; CREATE SCHEMA rolled_back; ROLLBACK"}) {
		const idx_t previous_calls = failing_ref.reuse_calls;
		const size_t previous_failures = failures;
		auto result = con.Query(statements);
		const idx_t calls = failing_ref.reuse_calls - previous_calls;
		Check(calls > 0, "the end of the transaction releases freed blocks");
		// the allocation after each failed release is one of the warning about it
		Check(failures - previous_failures == calls, "the warning must fail to allocate");
		Check(!result->HasError(), "the statement is not affected by the failed release");
		fail_new_at = 0;
	}

	storage.block_manager = std::move(original);
	// the database works with its own block manager again, and the commit and the rollback took place
	Check(con.Query("CREATE SCHEMA committed")->HasError(), "the committed schema exists");
	Check(!con.Query("CREATE SCHEMA rolled_back")->HasError(), "the schema that was rolled back does not exist");
}

int main(int argc, char **argv) {
	if (!FollowParentProcess(argc, argv)) {
		return 1;
	}
	CheckFreedBlockReuseFailure();
	std::puts("Freed block reuse allocation-failure checks passed");
}
