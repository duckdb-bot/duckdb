#include "allocation_failure_injection.hpp"

#include "duckdb.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/block_manager.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/storage_manager.hpp"

static void CheckBlockRegistration() {
	using namespace duckdb;
	constexpr block_id_t BLOCK_ID = 42;
	size_t failure_points = 0;
	size_t failed_registrations = 0;
	for (size_t failure = 0; failure <= failure_points; failure++) {
		// a new database, so that the first registration also allocates the buckets of the block map
		DuckDB db(nullptr);
		optional_ptr<BlockManager> block_manager;
		for (auto &attached : DatabaseManager::Get(*db.instance).GetDatabases()) {
			if (!attached->IsSystem() && !attached->IsTemporary()) {
				block_manager = &attached->GetStorageManager().GetBlockManager();
			}
		}
		Check(block_manager.get() != nullptr, "the database has a block manager");
		new_calls = 0;
		fail_new_at = failure;
		const size_t previous_failures = failures;
		shared_ptr<BlockHandle> handle;
		try {
			handle = block_manager->RegisterBlock(BLOCK_ID);
		} catch (const std::bad_alloc &) {
			Check(failures != previous_failures, "only the injected failure makes a registration fail");
		}
		fail_new_at = 0;
		if (failure == 0) {
			Check(handle.get() != nullptr, "a registration without a failure returns the handle");
			failure_points = new_calls;
		} else {
			Check(failures != previous_failures, "every allocation of the registration is a failure point");
			Check(handle.get() == nullptr, "a failed registration returns no handle");
			failed_registrations++;
			// the lock of the block map is free again, so the block can be registered
			handle = block_manager->RegisterBlock(BLOCK_ID);
			Check(handle.get() != nullptr, "a registration after a failed one returns the handle");
		}
		Check(block_manager->RegisterBlock(BLOCK_ID) == handle, "a registered block is found while its handle lives");
	}
	// the handle and its memory, the node of the block map and its buckets
	Check(failed_registrations >= 3, "registration fault injection must reach the block map");
}

int main(int argc, char **argv) {
	if (!FollowParentProcess(argc, argv)) {
		return 1;
	}
	// a registration that waits for its own lock ends the process
	alarm(60);
	CheckBlockRegistration();
	std::puts("Block registration allocation-failure checks passed");
}
