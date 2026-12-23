#include "duckdb/main/settings/storage.hpp"
#include "duckdb/main/settings/execution.hpp"

#include "catch.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/block_allocator.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/storage_info.hpp"
#include "duckdb/common/enums/memory_tag.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"

#include <cstring>
#include <new>
#include <thread>

using namespace duckdb;

TEST_CASE("Test storing a big string that exceeds buffer manager size", "[storage][.]") {
	duckdb::unique_ptr<QueryResult> result;
	auto storage_database = TestCreatePath("storage_test");
	auto config = GetTestConfig();
	config->SetOptionByName("default_block_size", Value::UBIGINT(DEFAULT_BLOCK_ALLOC_SIZE));
	Settings::Set<ThreadsSetting>(*config, SetScope::GLOBAL, Value::BIGINT(1));
	// ZSTD can store this in a smaller way, force uncompressed so the 5mb max test correctly fails
	config->SetOptionByName("force_compression", "uncompressed");

	uint64_t string_length = 64;
	uint64_t desired_size = 10000000; // desired size is 10MB
	uint64_t iteration = 2;
	// make sure the database does not exist
	DeleteDatabase(storage_database);
	{
		// create a database and insert the big string
		DuckDB db(storage_database, config.get());
		Connection con(db);
		string big_string = string(string_length, 'a');
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE test (a VARCHAR, j BIGINT);"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO test VALUES ('" + big_string + "', 1)"));
		while (string_length < desired_size) {
			REQUIRE_NO_FAIL(con.Query("INSERT INTO test SELECT repeat(a, 10), " + to_string(iteration) + " FROM test"));
			REQUIRE_NO_FAIL(con.Query("DELETE FROM test WHERE j=" + to_string(iteration - 1)));
			iteration++;
			string_length *= 10;
		}

		// check the length
		result = con.Query("SELECT LENGTH(a) FROM test");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(string_length)}));
		result = con.Query("SELECT j FROM test");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(iteration - 1)}));
	}
	{
		DuckDB db(storage_database, config.get());
		Connection con(db);
		result = con.Query("SELECT LENGTH(a) FROM test");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(string_length)}));
		result = con.Query("SELECT j FROM test");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(iteration - 1)}));
	}
	// now reload the database, but this time with a max memory of 5MB
	{
		config->options.maximum_memory = 5000000;
		DuckDB db(storage_database, config.get());
		Connection con(db);
		// we can still select the integer
		result = con.Query("SELECT j FROM test");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(iteration - 1)}));
		// however the string is too big to fit in our buffer manager
		REQUIRE_FAIL(con.Query("SELECT LENGTH(a) FROM test"));
	}
	{
		// reloading with a bigger limit again makes it work
		config->options.maximum_memory = (idx_t)-1;
		DuckDB db(storage_database, config.get());
		Connection con(db);
		result = con.Query("SELECT LENGTH(a) FROM test");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(string_length)}));
		result = con.Query("SELECT j FROM test");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(iteration - 1)}));
	}
	DeleteDatabase(storage_database);
}

TEST_CASE("Modifying the buffer manager limit at runtime for an in-memory database", "[storage][.]") {
	duckdb::unique_ptr<QueryResult> result;

	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("PRAGMA threads=1"));
	REQUIRE_NO_FAIL(con.Query("PRAGMA force_compression='uncompressed'"));
	REQUIRE_NO_FAIL(con.Query("PRAGMA temp_directory=''"));

	// initialize an in-memory database of size 10MB
	uint64_t table_size = (1000 * 1000) / sizeof(int);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE test (a INTEGER);"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO test VALUES (1), (2), (3), (NULL)"));

	idx_t not_null_size = 3;
	idx_t size = 4;
	idx_t sum = 6;
	for (; size < table_size; size *= 2) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO test SELECT * FROM test"));
		not_null_size *= 2;
		sum *= 2;
	}

	result = con.Query("SELECT COUNT(*), COUNT(a), SUM(a) FROM test");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(size)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::BIGINT(not_null_size)}));
	REQUIRE(CHECK_COLUMN(result, 2, {Value::BIGINT(sum)}));

	// we can set the memory limit to 1GB
	REQUIRE_NO_FAIL(con.Query("PRAGMA memory_limit='1GB'"));
	// but we cannot set it below 10MB
	REQUIRE_FAIL(con.Query("PRAGMA memory_limit='1MB'"));

	// if we make room by dropping the table, we can set it to 1MB though
	REQUIRE_NO_FAIL(con.Query("DROP TABLE test"));
	REQUIRE_NO_FAIL(con.Query("PRAGMA memory_limit='1MB'"));

	// also test that large strings are properly deleted
	// reset the memory limit
	REQUIRE_NO_FAIL(con.Query("PRAGMA memory_limit=-1"));

	// create a table with a large string (10MB)
	uint64_t string_length = 64;
	uint64_t desired_size = 10000000; // desired size is 10MB
	uint64_t iteration = 2;

	string big_string = string(string_length, 'a');
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE test (a VARCHAR, j BIGINT);"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO test VALUES ('" + big_string + "', 1)"));
	while (string_length < desired_size) {
		REQUIRE_NO_FAIL(
		    con.Query("INSERT INTO test SELECT a||a||a||a||a||a||a||a||a||a, " + to_string(iteration) + " FROM test"));
		REQUIRE_NO_FAIL(con.Query("DELETE FROM test WHERE j=" + to_string(iteration - 1)));
		iteration++;
		string_length *= 10;
	}

	// now we cannot set the memory limit to 1MB again
	REQUIRE_FAIL(con.Query("PRAGMA memory_limit='1MB'"));
	// but dropping the table allows us to set the memory limit to 1MB again
	REQUIRE_NO_FAIL(con.Query("DROP TABLE test"));
	REQUIRE_NO_FAIL(con.Query("PRAGMA memory_limit='1MB'"));
}

TEST_CASE("Test buffer manager variable size allocations", "[storage][.]") {
	auto storage_database = TestCreatePath("storage_test");
	auto config = GetTestConfig();
	config->SetOptionByName("default_block_size", Value::UBIGINT(DEFAULT_BLOCK_ALLOC_SIZE));

	// make sure the database does not exist
	DeleteDatabase(storage_database);
	DuckDB db(storage_database, config.get());
	Connection con(db);

	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
	CHECK(buffer_manager.GetUsedMemory() == 0);

	idx_t requested_size = 424242;
	auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, requested_size, false);
	auto block = pin.GetBlockHandle();
	CHECK(buffer_manager.GetUsedMemory() >= requested_size + block->GetBlockHeaderSize());

	pin.Destroy();
	block.reset();
	CHECK(buffer_manager.GetUsedMemory() == 0);
}

TEST_CASE("Test buffer manager buffer re-use", "[storage][.]") {
	auto storage_database = TestCreatePath("storage_test");
	auto config = GetTestConfig();
	config->SetOptionByName("default_block_size", Value::UBIGINT(DEFAULT_BLOCK_ALLOC_SIZE));

	// make sure the database does not exist
	DeleteDatabase(storage_database);
	DuckDB db(storage_database, config.get());
	Connection con(db);

	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
	CHECK(buffer_manager.GetUsedMemory() == 0);

	// Set memory limit to hold exactly 10 blocks
	idx_t pin_count = 10;
	auto block_alloc_size = Settings::Get<DefaultBlockSizeSetting>(*config);
	auto block_size = block_alloc_size - Storage::DEFAULT_BLOCK_HEADER_SIZE;
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("PRAGMA memory_limit='%lldB'", block_alloc_size * pin_count)));

	// Create 40 blocks, but don't hold the pin
	// They will be added to the eviction queue and the buffers will be re-used
	idx_t block_count = 40;
	duckdb::vector<duckdb::shared_ptr<BlockHandle>> blocks;
	blocks.reserve(block_count);
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, block_size, false);
		blocks.push_back(pin.GetBlockHandle());
		// used memory should increment by exactly one block at a time, up to 10
		CHECK(buffer_manager.GetUsedMemory() == MinValue<idx_t>(pin_count, i + 1) * block_alloc_size);
	}

	// now pin them one by one - cycling through should trigger more buffer re-use
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Pin(blocks[i]);
		CHECK(buffer_manager.GetUsedMemory() == pin_count * block_alloc_size);
	}

	// Clear all blocks and verify we go back down to 0 used memory
	blocks.clear();
	CHECK(buffer_manager.GetUsedMemory() == 0);

	// now we do exactly the same, but with variable-sized blocks
	// Fill a size class after sector alignment so the exact block-count checks do not include optional padding.
	const idx_t initial_variable_block_size = 2 * block_alloc_size - Storage::DEFAULT_BLOCK_HEADER_SIZE - 64;
	idx_t variable_block_size = initial_variable_block_size;
	auto alloc_size = BufferManager::GetAllocSize(variable_block_size + Storage::DEFAULT_BLOCK_HEADER_SIZE);
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("PRAGMA memory_limit='%lldB'", alloc_size * pin_count)));
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, variable_block_size, false);
		blocks.push_back(pin.GetBlockHandle());
		CHECK(buffer_manager.GetUsedMemory() == MinValue<idx_t>(pin_count, i + 1) * alloc_size);
	}
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Pin(blocks[i]);
		CHECK(buffer_manager.GetUsedMemory() == pin_count * alloc_size);
	}
	blocks.clear();
	CHECK(buffer_manager.GetUsedMemory() == 0);

	// again, the same but incrementing variable_block_size by 1 for every block (has same alloc_size)
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, variable_block_size, false);
		blocks.push_back(pin.GetBlockHandle());
		CHECK(buffer_manager.GetUsedMemory() == MinValue<idx_t>(pin_count, i + 1) * alloc_size);
		// increment variable_block_size
		variable_block_size++;
		CHECK(BufferManager::GetAllocSize(variable_block_size + pin.GetBlockHandle()->GetBlockHeaderSize()) ==
		      alloc_size);
	}
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Pin(blocks[i]);
		CHECK(buffer_manager.GetUsedMemory() == pin_count * alloc_size);
	}
	blocks.clear();
	CHECK(buffer_manager.GetUsedMemory() == 0);

	// reset block size and do the same but decrement by 1 for every block (still same alloc_size)
	variable_block_size = initial_variable_block_size;
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, variable_block_size, false);
		blocks.push_back(pin.GetBlockHandle());
		CHECK(buffer_manager.GetUsedMemory() == MinValue<idx_t>(pin_count, i + 1) * alloc_size);
		// increment variable_block_size
		variable_block_size--;
		CHECK(BufferManager::GetAllocSize(variable_block_size + pin.GetBlockHandle()->GetBlockHeaderSize()) ==
		      alloc_size);
	}
	for (idx_t i = 0; i < block_count; i++) {
		auto pin = buffer_manager.Pin(blocks[i]);
		CHECK(buffer_manager.GetUsedMemory() == pin_count * alloc_size);
	}
	blocks.clear();
	CHECK(buffer_manager.GetUsedMemory() == 0);
}

TEST_CASE("Test evicted_data not double-decremented for variable-sized blocks", "[storage][.]") {
	auto storage_database = TestCreatePath("storage_test");
	auto config = GetTestConfig();
	config->SetOptionByName("default_block_size", Value::UBIGINT(DEFAULT_BLOCK_ALLOC_SIZE));
	Settings::Set<ThreadsSetting>(*config, SetScope::GLOBAL, Value::BIGINT(1));
	DeleteDatabase(storage_database);
	DuckDB db(storage_database, config.get());
	Connection con(db);
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);

	idx_t variable_block_size = 424242;
	auto alloc_size = BufferManager::GetAllocSize(variable_block_size + Storage::DEFAULT_BLOCK_HEADER_SIZE);
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("PRAGMA memory_limit='%lldB'", alloc_size)));
	REQUIRE_NO_FAIL(con.Query("PRAGMA temp_directory='" + TestCreatePath("eviction_tracking_temp") + "'"));

	shared_ptr<BlockHandle> block_a = nullptr;
	shared_ptr<BlockHandle> block_b = nullptr;
	{
		auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, variable_block_size, false);
		block_a = pin.GetBlockHandle();
	}
	{
		auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, variable_block_size, false);
		block_b = pin.GetBlockHandle();
	}

	// Read block_a back from disk.
	{ auto pin = buffer_manager.Pin(block_a); }

	// Destroy both handles, so remaining temp files are cleaned up.
	block_a.reset();
	block_b.reset();

	// For now there should be no blocks on disk, and evicted_data must be 0.
	for (auto &entry : buffer_manager.GetMemoryUsageInfo()) {
		if (entry.tag == MemoryTag::EXTENSION) {
			CHECK(entry.evicted_data == 0);
		}
	}
}

TEST_CASE("Test buffer allocator", "[storage][.]") {
	auto storage_database = TestCreatePath("storage_test");
	auto config = GetTestConfig();
	config->SetOptionByName("default_block_size", Value::UBIGINT(DEFAULT_BLOCK_ALLOC_SIZE));

	// make sure the database does not exist
	DeleteDatabase(storage_database);
	DuckDB db(storage_database, config.get());
	Connection con(db);

	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
	CHECK(buffer_manager.GetUsedMemory() == 0);

	const idx_t limit = 1000000000;
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("PRAGMA memory_limit='%lldB'", limit)));

	auto &allocator = buffer_manager.GetBufferAllocator();
	auto &block_allocator = BlockAllocator::Get(*db.instance);
	const auto expected_size = [&block_allocator](const_data_ptr_t pointer, idx_t size) {
		// Mapped slots charge their full capacity, while fallback allocations retain requested-byte accounting.
		return block_allocator.GetAllocationShard(pointer, size).IsValid() ? NextPowerOfTwo(size) : size;
	};
	auto block_size = Settings::Get<DefaultBlockSizeSetting>(*config) - Storage::DEFAULT_BLOCK_HEADER_SIZE;
	idx_t requested_size = block_size;
	auto pointer = allocator.AllocateData(requested_size);
	idx_t current_size = requested_size;
	CHECK(buffer_manager.GetUsedMemory() == expected_size(pointer, requested_size));

	// increase
	for (; requested_size < limit; requested_size *= 2) {
		pointer = allocator.ReallocateData(pointer, current_size, requested_size);
		current_size = requested_size;
		CHECK(buffer_manager.GetUsedMemory() == expected_size(pointer, requested_size));
	}

	// decrease
	for (; requested_size >= block_size; requested_size /= 2) {
		pointer = allocator.ReallocateData(pointer, current_size, requested_size);
		current_size = requested_size;
		CHECK(buffer_manager.GetUsedMemory() == expected_size(pointer, requested_size));
	}

	allocator.FreeData(pointer, current_size);
	CHECK(buffer_manager.GetUsedMemory() == 0);
}

TEST_CASE("A memory limit exemption lets its own thread go over the memory limit", "[storage]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
	// large enough to reach the memory accounting of the pool at once, whatever the block size is
	const idx_t alloc_size = 1024 * 1024;

	// one pinned buffer fits within the limit, a second one does not
	auto first = buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false);
	auto limit = buffer_manager.GetUsedMemory() + alloc_size / 2;
	buffer_manager.SetMemoryLimit(limit);
	REQUIRE_THROWS_MATCHES(buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("could not allocate block")));
	REQUIRE(!MemoryLimitExemption::IsActive());
	{
		MemoryLimitExemption exemption;
		REQUIRE(MemoryLimitExemption::IsActive());
		auto second = buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false);
		REQUIRE(second.IsValid());
		REQUIRE(buffer_manager.GetUsedMemory() > limit);
		{
			// exemptions nest
			MemoryLimitExemption nested;
		}
		REQUIRE(MemoryLimitExemption::IsActive());
#ifndef DUCKDB_NO_THREADS
		// another thread is refused meanwhile
		bool other_thread_exempt = true;
		bool other_thread_refused = false;
		std::thread other([&]() {
			other_thread_exempt = MemoryLimitExemption::IsActive();
			try {
				buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false);
			} catch (std::exception &ex) {
				other_thread_refused = ErrorData(ex).Type() == ExceptionType::OUT_OF_MEMORY;
			}
		});
		other.join();
		REQUIRE(!other_thread_exempt);
		REQUIRE(other_thread_refused);
#endif
	}
	REQUIRE(!MemoryLimitExemption::IsActive());
	// the second buffer is gone and the limit holds again
	REQUIRE(buffer_manager.GetUsedMemory() <= limit);
	REQUIRE_THROWS_MATCHES(buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("could not allocate block")));
}

TEST_CASE("A memory limit exemption evicts before it goes over the memory limit", "[storage]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
	// large enough to reach the memory accounting of the pool at once, whatever the block size is
	const idx_t alloc_size = 1024 * 1024;

	// a pinned buffer and an unpinned one that eviction can destroy fit within the limit, a third one does not
	auto pinned = buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false);
	auto unpinned = buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, true);
	auto evictable = unpinned.GetBlockHandle();
	unpinned.Destroy();
	auto limit = buffer_manager.GetUsedMemory() + alloc_size / 2;
	buffer_manager.SetMemoryLimit(limit);
	REQUIRE(evictable->GetMemory().GetState() == BlockState::BLOCK_LOADED);

	MemoryLimitExemption exemption;
	// the exempt request evicts the unpinned buffer and stays within the limit
	auto third = buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false);
	REQUIRE(third.IsValid());
	REQUIRE(evictable->GetMemory().GetState() == BlockState::BLOCK_UNLOADED);
	REQUIRE(buffer_manager.GetUsedMemory() <= limit);
	// nothing is left to evict, so the next request goes over the limit
	auto fourth = buffer_manager.Allocate(MemoryTag::EXTENSION, alloc_size, false);
	REQUIRE(fourth.IsValid());
	REQUIRE(buffer_manager.GetUsedMemory() > limit);
}

namespace {

//! A fatal error whose message has lost its type, as when the message could not be written in full
class UntypedFatalException : public FatalException {
public:
	UntypedFatalException() : FatalException("Could not write file") {
	}

	const char *what() const noexcept override {
		return "{\"exception_message\":\"Could not write file\"}";
	}
};

//! Fails the write of a buffer to a temporary file with an error of the given type, while a type is set. The small
//! writes before it succeed (the size of a larger buffer, the encryption metadata)
class FailingSpillFileSystem : public LocalFileSystem {
public:
	string GetName() const override {
		return "FailingSpillFileSystem";
	}

	void Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		if (fail_with != ExceptionType::INVALID && nr_bytes >= MINIMUM_BUFFER_WRITE &&
		    IsTemporaryFile(handle.GetPath())) {
			failed_writes++;
			if (fail_with == ExceptionType::OUT_OF_MEMORY) {
				// what a failed allocation of the process throws, not the error of a full temporary directory
				throw std::bad_alloc();
			}
			if (fail_with == ExceptionType::IO) {
				throw IOException("Could not write file \"%s\": No space left on device", handle.GetPath());
			}
			if (fail_with == ExceptionType::FATAL && untyped_fatal) {
				throw UntypedFatalException();
			}
			// not an InternalException, whose constructor ends the process in builds that crash on assertions
			throw Exception(fail_with, StringUtil::Format("Could not write file \"%s\"", handle.GetPath()));
		}
		LocalFileSystem::Write(handle, buffer, nr_bytes, location);
	}

public:
	ExceptionType fail_with = ExceptionType::INVALID;
	//! Whether a fatal error is thrown as one that only its class tells from other errors
	bool untyped_fatal = false;
	idx_t failed_writes = 0;

private:
	static constexpr int64_t MINIMUM_BUFFER_WRITE = 4096;

	static bool IsTemporaryFile(const string &path) {
		return StringUtil::EndsWith(path, ".tmp") || StringUtil::EndsWith(path, ".block");
	}
};

//! Fills the buffer with bytes that do not compress, so that the buffer itself is what goes to the file
vector<data_t> FillBuffer(data_ptr_t data, idx_t size) {
	vector<data_t> expected(size);
	uint64_t state = 88172645463325252ULL;
	for (idx_t i = 0; i < size; i++) {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		expected[i] = static_cast<data_t>(state & 0xFF);
	}
	memcpy(data, expected.data(), size);
	return expected;
}

idx_t Mismatches(const_data_ptr_t data, const vector<data_t> &expected) {
	idx_t mismatches = 0;
	for (idx_t i = 0; i < expected.size(); i++) {
		mismatches += data[i] != expected[i];
	}
	return mismatches;
}

//! An error that the write of an eviction throws
struct EvictionError {
	ExceptionType type;
	//! Whether it is a fatal error whose message does not name its type
	bool untyped_fatal;
};

} // namespace

TEST_CASE("A memory limit exemption goes over the memory limit when its eviction cannot write a buffer", "[storage]") {
	for (bool encrypted : {false, true}) {
		// a buffer of the block size goes into a shared temporary file, a larger one into a file of its own
		for (idx_t size_multiplier : {1, 2}) {
			CAPTURE(encrypted, size_multiplier);
			auto config = GetTestConfig();
			auto file_system = make_uniq<FailingSpillFileSystem>();
			auto &fault = *file_system;
			config->file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
			DuckDB db(nullptr, config.get());
			Connection con(db);
			auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
			buffer_manager.SetTemporaryDirectory(TestCreatePath("exemption_failed_eviction"));
			if (encrypted) {
				REQUIRE_NO_FAIL(con.Query("SET force_mbedtls_unsafe=true"));
			}
			REQUIRE_NO_FAIL(con.Query(encrypted ? "SET temp_file_encryption=true" : "SET temp_file_encryption=false"));
			const auto size = buffer_manager.GetBlockSize() * size_multiplier;

			// one unpinned buffer that has to be written to make room for a second one
			auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, size, false);
			auto block = pin.GetBlockHandle();
			const auto expected = FillBuffer(pin.GetDataMutable(), size);
			pin.Destroy();
			const auto limit = buffer_manager.GetUsedMemory() + size / 2;
			buffer_manager.SetMemoryLimit(limit);

			fault.fail_with = ExceptionType::IO;
			// a thread without the exemption gets the error of the write
			REQUIRE_THROWS_MATCHES(buffer_manager.Allocate(MemoryTag::EXTENSION, size, false), std::exception,
			                       ExceptionMatches(ExceptionType::IO, Catch::Contains("No space left on device")));
			REQUIRE(fault.failed_writes == 1);
			{
				MemoryLimitExemption exemption;
				auto second = buffer_manager.Allocate(MemoryTag::EXTENSION, size, false);
				REQUIRE(second.IsValid());
				REQUIRE(fault.failed_writes == 2);
				REQUIRE(buffer_manager.GetUsedMemory() > limit);
			}
			fault.fail_with = ExceptionType::INVALID;
			REQUIRE(buffer_manager.GetUsedMemory() <= limit);

			// the buffer that could not be written is still there as it was
			REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_LOADED);
			REQUIRE(buffer_manager.GetUsedSwap() == 0);
			{
				auto loaded = buffer_manager.Pin(block);
				REQUIRE(Mismatches(loaded.Ptr(), expected) == 0);
			}
			// and it is evicted once the write works again
			{
				auto third = buffer_manager.Allocate(MemoryTag::EXTENSION, size, false);
				REQUIRE(third.IsValid());
				REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_UNLOADED);
				REQUIRE(buffer_manager.GetUsedMemory() <= limit);
			}
			auto reloaded = buffer_manager.Pin(block);
			REQUIRE(Mismatches(reloaded.Ptr(), expected) == 0);
		}
	}
}

TEST_CASE("A memory limit exemption does not go on after a fatal or internal error of its eviction", "[storage]") {
	// nor after a failed allocation, which the write throws for the type OUT_OF_MEMORY, nor after a fatal error
	// whose message does not name its type
	duckdb::vector<EvictionError> errors {
	    {ExceptionType::FATAL, false}, {ExceptionType::INTERNAL, false}, {ExceptionType::OUT_OF_MEMORY, false}};
#if !defined(__APPLE__)
	// macOS does not recognize an exception by its class across shared objects
	errors.push_back({ExceptionType::FATAL, true});
#endif
	for (auto &error : errors) {
		const auto type = error.type;
		const auto untyped_fatal = error.untyped_fatal;
		CAPTURE(Exception::ExceptionTypeToString(type), untyped_fatal);
		auto config = GetTestConfig();
		auto file_system = make_uniq<FailingSpillFileSystem>();
		auto &fault = *file_system;
		config->file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
		DuckDB db(nullptr, config.get());
		Connection con(db);
		auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
		buffer_manager.SetTemporaryDirectory(TestCreatePath("exemption_fatal_eviction"));
		const auto size = buffer_manager.GetBlockSize();

		// one unpinned buffer that has to be written to make room for a second one
		auto pin = buffer_manager.Allocate(MemoryTag::EXTENSION, size, false);
		auto block = pin.GetBlockHandle();
		FillBuffer(pin.GetDataMutable(), size);
		pin.Destroy();
		const auto limit = buffer_manager.GetUsedMemory() + size / 2;
		buffer_manager.SetMemoryLimit(limit);

		fault.fail_with = type;
		fault.untyped_fatal = untyped_fatal;
		MemoryLimitExemption exemption;
		if (type == ExceptionType::OUT_OF_MEMORY) {
			REQUIRE_THROWS_AS(buffer_manager.Allocate(MemoryTag::EXTENSION, size, false), std::bad_alloc);
		} else if (untyped_fatal) {
			// the message has no type, so only the class of the error can have stopped the request
			REQUIRE_THROWS_MATCHES(buffer_manager.Allocate(MemoryTag::EXTENSION, size, false), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID, Catch::Contains("Could not write file")));
		} else {
			REQUIRE_THROWS_MATCHES(buffer_manager.Allocate(MemoryTag::EXTENSION, size, false), std::exception,
			                       ExceptionMatches(type, Catch::Contains("Could not write file")));
		}
		REQUIRE(fault.failed_writes == 1);
		REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_LOADED);
		REQUIRE(buffer_manager.GetUsedMemory() <= limit);
		fault.fail_with = ExceptionType::INVALID;
	}
}
