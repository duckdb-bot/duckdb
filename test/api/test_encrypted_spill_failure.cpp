#include "catch.hpp"
#include "duckdb/common/encryption_state.hpp"
#include "duckdb/common/enums/memory_tag.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"

#include <cstring>
#include <new>
#include <stdexcept>

using namespace duckdb;

namespace {

//! What the file system and the cipher below fail at
struct SpillFaults {
	//! The write of a buffer to a temporary file
	bool write = false;
	//! Whether that write fails with an error that cannot be examined
	bool opaque_error = false;
	//! Whether that write fails with a fatal error, an internal error or a failed allocation
	bool fatal_error = false;
	bool internal_error = false;
	bool allocation_error = false;
	//! Whether that write fails with a message that looks like the start of one of our errors and cannot be read as one
	bool unreadable_error = false;
	//! Truncating and removing a temporary file, which the cleanup after a failed write does
	bool cleanup = false;
	//! The cipher, before it starts on its input
	bool initialize = false;
	//! The cipher, after it has encrypted its input
	bool encrypt = false;
	//! The cipher, when it decrypts after a write has failed, which the restoration of that buffer does first
	bool decrypt = false;
	//! Whether the cipher fails with an error that cannot be examined
	bool opaque_cipher_error = false;
	//! The smallest buffer that the write and the encryption fail for. A buffer that the manager compressed is smaller
	//! than a block, and it is encrypted as a copy
	idx_t smallest_buffer = 4096;
	//! What the cipher says when it fails
	const char *cipher_message = "Encryption or Decryption failed at Process";
	//! The instance to look at when that message is read for the first time, and what was seen then
	optional_ptr<DatabaseInstance> instance;
	mutable bool message_read = false;
	mutable bool invalid_at_first_read = false;
	idx_t failed_writes = 0;
	idx_t failed_cleanups = 0;
};

//! The error of the failing cipher. Reading its message notes once whether the instance is invalid by then
class CipherError : public std::exception {
public:
	explicit CipherError(const SpillFaults &faults_p) : faults(faults_p) {
	}

	const char *what() const noexcept override {
		auto instance = faults.instance;
		if (instance && !faults.message_read) {
			faults.message_read = true;
			faults.invalid_at_first_read = ValidChecker::IsInvalidated(*instance);
		}
		return faults.cipher_message;
	}

private:
	const SpillFaults &faults;
};

//! An error that offers nothing to examine, it is no standard exception
struct OpaqueError {};

//! Fails operations on temporary files. Of the writes only that of a buffer fails, the small writes before it succeed
//! (the size of a larger buffer, the encryption metadata), so a write fails after the buffer was encrypted
class SpillFaultFileSystem : public LocalFileSystem {
public:
	explicit SpillFaultFileSystem(SpillFaults &faults_p) : faults(faults_p) {
	}

	string GetName() const override {
		return "SpillFaultFileSystem";
	}

	void Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		const bool buffer_write = NumericCast<idx_t>(nr_bytes) >= faults.smallest_buffer;
		if (faults.write && buffer_write && IsTemporaryFile(handle.GetPath())) {
			faults.failed_writes++;
			if (faults.opaque_error) {
				throw OpaqueError();
			}
			if (faults.fatal_error) {
				throw FatalException("Could not write file \"%s\"", handle.GetPath());
			}
			if (faults.internal_error) {
				// an InternalException ends the process in builds that crash on assertions
				throw Exception(ExceptionType::INTERNAL, "Could not write file \"" + handle.GetPath() + "\"");
			}
			if (faults.allocation_error) {
				throw std::bad_alloc();
			}
			if (faults.unreadable_error) {
				throw std::runtime_error("{write failure}");
			}
			throw IOException("Could not write file \"%s\": No space left on device", handle.GetPath());
		}
		LocalFileSystem::Write(handle, buffer, nr_bytes, location);
	}

	void Truncate(FileHandle &handle, int64_t new_size) override {
		if (faults.cleanup && IsTemporaryFile(handle.GetPath())) {
			faults.failed_cleanups++;
			throw IOException("Could not truncate file \"%s\": Input/output error", handle.GetPath());
		}
		LocalFileSystem::Truncate(handle, new_size);
	}

	void RemoveFile(Context &context, const string &filename) override {
		if (faults.cleanup && IsTemporaryFile(filename)) {
			faults.failed_cleanups++;
			throw IOException("Could not remove file \"%s\": Input/output error", filename);
		}
		LocalFileSystem::RemoveFile(context, filename);
	}

private:
	static bool IsTemporaryFile(const string &path) {
		return StringUtil::EndsWith(path, ".tmp") || StringUtil::EndsWith(path, ".block");
	}

private:
	SpillFaults &faults;
};

//! A cipher that can be made to fail
class FailingEncryptionState : public EncryptionState {
public:
	FailingEncryptionState(shared_ptr<EncryptionState> inner_p, const SpillFaults &faults_p)
	    : EncryptionState(make_uniq<EncryptionStateMetadata>(
	          inner_p->metadata->GetCipher(), inner_p->metadata->GetKeyLen(), inner_p->metadata->GetVersion())),
	      inner(std::move(inner_p)), faults(faults_p) {
	}

	void InitializeEncryption(EncryptionNonce &nonce, const_data_ptr_t key, const_data_ptr_t aad,
	                          idx_t aad_len) override {
		if (faults.initialize) {
			throw std::runtime_error("Failed to set AES key for encryption");
		}
		decrypting = false;
		inner->InitializeEncryption(nonce, key, aad, aad_len);
	}
	void InitializeDecryption(EncryptionNonce &nonce, const_data_ptr_t key, const_data_ptr_t aad,
	                          idx_t aad_len) override {
		decrypting = true;
		inner->InitializeDecryption(nonce, key, aad, aad_len);
	}
	size_t Process(const_data_ptr_t in, idx_t in_len, data_ptr_t out, idx_t out_len) override {
		if (decrypting && faults.decrypt && faults.failed_writes > 0) {
			if (faults.opaque_cipher_error) {
				throw OpaqueError();
			}
			throw CipherError(faults);
		}
		auto result = inner->Process(in, in_len, out, out_len);
		if (!decrypting && faults.encrypt && in_len >= faults.smallest_buffer) {
			if (faults.opaque_cipher_error) {
				throw OpaqueError();
			}
			throw CipherError(faults);
		}
		return result;
	}
	size_t Finalize(data_ptr_t out, idx_t out_len, data_ptr_t tag, idx_t tag_len) override {
		return inner->Finalize(out, out_len, tag, tag_len);
	}
	void GenerateRandomData(data_ptr_t data, idx_t len) override {
		inner->GenerateRandomData(data, len);
	}

private:
	shared_ptr<EncryptionState> inner;
	const SpillFaults &faults;
	bool decrypting = false;
};

class FailingEncryptionUtil : public EncryptionUtil {
public:
	FailingEncryptionUtil(shared_ptr<EncryptionUtil> inner_p, const SpillFaults &faults_p)
	    : inner(std::move(inner_p)), faults(faults_p) {
	}

	shared_ptr<EncryptionState> CreateEncryptionState(unique_ptr<EncryptionStateMetadata> metadata) const override {
		return make_shared_ptr<FailingEncryptionState>(inner->CreateEncryptionState(std::move(metadata)), faults);
	}

private:
	shared_ptr<EncryptionUtil> inner;
	const SpillFaults &faults;
};

//! A database whose temporary files go through the failing file system
unique_ptr<DBConfig> FaultConfig(SpillFaults &faults) {
	auto config = GetTestConfig();
	config->file_system = make_uniq<VirtualFileSystem>(make_uniq<SpillFaultFileSystem>(faults));
	return config;
}

//! Encrypts the temporary files of the database with the cipher that ships with the tests, behind the failing one
void EncryptTemporaryFiles(DuckDB &db, Connection &con, const SpillFaults &faults) {
	REQUIRE_NO_FAIL(con.Query("SET force_mbedtls_unsafe=true"));
	auto cipher = make_shared_ptr<FailingEncryptionUtil>(db.instance->GetEncryptionUtil(), faults);
	REQUIRE_NO_FAIL(con.Query("SET force_mbedtls_unsafe=false"));
	db.instance->config.encryption_util = std::move(cipher);
	REQUIRE_NO_FAIL(con.Query("SET temp_file_encryption=true"));
}

//! Fills the buffer. Bytes that do not compress make the buffer itself what goes to the file
vector<data_t> FillBuffer(data_ptr_t data, idx_t size, bool compressible = false) {
	vector<data_t> expected(size, 42);
	uint64_t state = 88172645463325252ULL;
	for (idx_t i = 0; i < size && !compressible; i++) {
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

} // namespace

TEST_CASE("A failed write of a temporary buffer leaves the buffer as it was", "[storage][buffer_pool]") {
	for (bool encrypted : {false, true}) {
		// a buffer of the block size goes into a shared temporary file, as it is or compressed (the manager decides,
		// bytes that compress only make that possible), and a larger one into a file of its own
		for (idx_t shape = 0; shape < 3; shape++) {
			// the cleanup after the failed write can fail as well
			for (bool failing_cleanup : {false, true}) {
				const idx_t size_multiplier = shape == 2 ? 2 : 1;
				const bool compressible = shape == 1;
				CAPTURE(encrypted, size_multiplier, compressible, failing_cleanup);
				SpillFaults faults;
				auto config = FaultConfig(faults);
				DuckDB db(nullptr, config.get());
				Connection con(db);
				auto &bm = BufferManager::GetBufferManager(*db.instance);
				bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_failure"));
				if (encrypted) {
					EncryptTemporaryFiles(db, con, faults);
				} else {
					REQUIRE_NO_FAIL(con.Query("SET temp_file_encryption=false"));
				}
				const auto size = bm.GetBlockSize() * size_multiplier;

				auto pin = bm.Allocate(MemoryTag::EXTENSION, size, false);
				auto block = pin.GetBlockHandle();
				const auto expected = FillBuffer(pin.GetDataMutable(), size, compressible);
				pin.Destroy();

				faults.write = true;
				faults.cleanup = failing_cleanup;
				{
					auto lock = block->GetMemory().GetLock();
					// the error of the write stays the error when the cleanup fails as well
					REQUIRE_THROWS_MATCHES(
					    block->GetMemory().Unload(lock), std::exception,
					    ExceptionMatches(ExceptionType::IO, Catch::Contains("No space left on device")));
				}
				faults.write = false;
				faults.cleanup = false;
				REQUIRE(faults.failed_writes == 1);
				REQUIRE((faults.failed_cleanups > 0) == failing_cleanup);
				REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_LOADED);
				if (!failing_cleanup) {
					REQUIRE(bm.GetUsedSwap() == 0);
				}
				{
					auto loaded = bm.Pin(block);
					REQUIRE(Mismatches(loaded.Ptr(), expected) == 0);
				}

				// the same buffer can go to the temporary directory afterwards and come back
				{
					auto lock = block->GetMemory().GetLock();
					block->GetMemory().Unload(lock);
				}
				REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_UNLOADED);
				REQUIRE(bm.GetUsedSwap() > 0);
				auto reloaded = bm.Pin(block);
				REQUIRE(Mismatches(reloaded.Ptr(), expected) == 0);
			}
		}
	}
}

TEST_CASE("A failed write of a temporary buffer is undone whatever its error is", "[storage][buffer_pool]") {
	for (bool encrypted : {false, true}) {
		// an error that is no standard exception, a fatal error, an internal error and a failed allocation
		for (idx_t kind = 0; kind < 4; kind++) {
			for (idx_t size_multiplier : {1, 2}) {
				// the cleanup after the failed write can fail as well, and its error never takes the place of the first
				for (bool failing_cleanup : {false, true}) {
					CAPTURE(encrypted, kind, size_multiplier, failing_cleanup);
					SpillFaults faults;
					auto config = FaultConfig(faults);
					DuckDB db(nullptr, config.get());
					Connection con(db);
					auto &bm = BufferManager::GetBufferManager(*db.instance);
					bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_opaque"));
					if (encrypted) {
						EncryptTemporaryFiles(db, con, faults);
					} else {
						REQUIRE_NO_FAIL(con.Query("SET temp_file_encryption=false"));
					}
					const auto size = bm.GetBlockSize() * size_multiplier;

					auto pin = bm.Allocate(MemoryTag::EXTENSION, size, false);
					auto block = pin.GetBlockHandle();
					const auto expected = FillBuffer(pin.GetDataMutable(), size);
					pin.Destroy();

					// the buffer is restored and the failed write cleaned up without a look at the error
					faults.write = true;
					faults.opaque_error = kind == 0;
					faults.fatal_error = kind == 1;
					faults.internal_error = kind == 2;
					faults.allocation_error = kind == 3;
					faults.cleanup = failing_cleanup;
					{
						auto lock = block->GetMemory().GetLock();
						switch (kind) {
						case 0:
							REQUIRE_THROWS_AS(block->GetMemory().Unload(lock), OpaqueError);
							break;
						case 1:
							REQUIRE_THROWS_MATCHES(
							    block->GetMemory().Unload(lock), std::exception,
							    ExceptionMatches(ExceptionType::FATAL, Catch::Contains("Could not write file")));
							break;
						case 2:
							REQUIRE_THROWS_MATCHES(
							    block->GetMemory().Unload(lock), std::exception,
							    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Could not write file")));
							break;
						default:
							REQUIRE_THROWS_AS(block->GetMemory().Unload(lock), std::bad_alloc);
							break;
						}
					}
					faults = SpillFaults();
					REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_LOADED);
					if (!failing_cleanup) {
						REQUIRE(bm.GetUsedSwap() == 0);
					}
					{
						auto loaded = bm.Pin(block);
						REQUIRE(Mismatches(loaded.Ptr(), expected) == 0);
					}

					// the same buffer can go to the temporary directory afterwards and come back
					{
						auto lock = block->GetMemory().GetLock();
						block->GetMemory().Unload(lock);
					}
					REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_UNLOADED);
					auto reloaded = bm.Pin(block);
					REQUIRE(Mismatches(reloaded.Ptr(), expected) == 0);
				}
			}
		}
	}
}

TEST_CASE("A failed write of a temporary buffer is undone when its error cannot be read", "[storage][buffer_pool]") {
	for (bool encrypted : {false, true}) {
		for (idx_t size_multiplier : {1, 2}) {
			CAPTURE(encrypted, size_multiplier);
			SpillFaults faults;
			auto config = FaultConfig(faults);
			DuckDB db(nullptr, config.get());
			Connection con(db);
			auto &bm = BufferManager::GetBufferManager(*db.instance);
			bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_unreadable"));
			if (encrypted) {
				EncryptTemporaryFiles(db, con, faults);
			} else {
				REQUIRE_NO_FAIL(con.Query("SET temp_file_encryption=false"));
			}
			const auto size = bm.GetBlockSize() * size_multiplier;

			auto pin = bm.Allocate(MemoryTag::EXTENSION, size, false);
			auto block = pin.GetBlockHandle();
			const auto expected = FillBuffer(pin.GetDataMutable(), size);
			pin.Destroy();

			// reading the error of the write would fail, and it is still the error that leaves
			faults.write = true;
			faults.unreadable_error = true;
			{
				auto lock = block->GetMemory().GetLock();
				REQUIRE_THROWS_WITH(block->GetMemory().Unload(lock), "{write failure}");
			}
			faults = SpillFaults();
			REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_LOADED);
			REQUIRE(bm.GetUsedSwap() == 0);
			{
				auto loaded = bm.Pin(block);
				REQUIRE(Mismatches(loaded.Ptr(), expected) == 0);
			}

			// the same buffer can go to the temporary directory afterwards and come back
			{
				auto lock = block->GetMemory().GetLock();
				block->GetMemory().Unload(lock);
			}
			REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_UNLOADED);
			auto reloaded = bm.Pin(block);
			REQUIRE(Mismatches(reloaded.Ptr(), expected) == 0);
		}
	}
}

TEST_CASE("An encrypted temporary buffer that cannot be restored invalidates the database", "[storage][buffer_pool]") {
	// the cipher fails while it encrypts the buffer in place, or the write fails and the cipher fails to decrypt
	for (bool failing_restore : {false, true}) {
		for (idx_t size_multiplier : {1, 2}) {
			// no error of the cleanup after it may take the place of the fatal error
			for (bool failing_cleanup : {false, true}) {
				CAPTURE(failing_restore, size_multiplier, failing_cleanup);
				SpillFaults faults;
				auto config = FaultConfig(faults);
				DuckDB db(nullptr, config.get());
				Connection con(db);
				auto &bm = BufferManager::GetBufferManager(*db.instance);
				bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_fatal"));
				EncryptTemporaryFiles(db, con, faults);
				const auto size = bm.GetBlockSize() * size_multiplier;

				auto pin = bm.Allocate(MemoryTag::EXTENSION, size, false);
				auto block = pin.GetBlockHandle();
				const auto expected = FillBuffer(pin.GetDataMutable(), size);
				pin.Destroy();

				// without a failure the buffer goes out and comes back
				{
					auto lock = block->GetMemory().GetLock();
					block->GetMemory().Unload(lock);
				}
				REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_UNLOADED);
				{
					auto reloaded = bm.Pin(block);
					REQUIRE(Mismatches(reloaded.Ptr(), expected) == 0);
				}

				// the statement evicts the buffer
				faults.encrypt = !failing_restore;
				faults.write = failing_restore;
				faults.decrypt = failing_restore;
				faults.cleanup = failing_cleanup;
				auto result = con.Query("SET memory_limit='0B'");
				faults = SpillFaults();
				REQUIRE(result->HasError());
				REQUIRE(result->GetErrorType() == ExceptionType::FATAL);
				const char *message =
				    failing_restore ? "Failed to restore a temporary buffer" : "Temporary buffer encryption failure";
				REQUIRE_THAT(result->GetError(), Catch::Contains(message));
				// nothing goes on with the buffer
				result = con.Query("SELECT 42");
				REQUIRE(result->HasError());
				REQUIRE_THAT(result->GetError(), Catch::Contains("database has been invalidated"));
			}
		}
	}
}

TEST_CASE("A cipher that fails before it encrypts a temporary buffer leaves the database in use",
          "[storage][buffer_pool]") {
	for (idx_t size_multiplier : {1, 2}) {
		CAPTURE(size_multiplier);
		SpillFaults faults;
		auto config = FaultConfig(faults);
		DuckDB db(nullptr, config.get());
		Connection con(db);
		auto &bm = BufferManager::GetBufferManager(*db.instance);
		bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_ordinary"));
		EncryptTemporaryFiles(db, con, faults);
		const auto size = bm.GetBlockSize() * size_multiplier;

		auto pin = bm.Allocate(MemoryTag::EXTENSION, size, false);
		auto block = pin.GetBlockHandle();
		const auto expected = FillBuffer(pin.GetDataMutable(), size);
		pin.Destroy();

		// the cipher fails before it has changed a byte of the buffer
		faults.initialize = true;
		const char *message = "Failed to set AES key for encryption";
		{
			auto lock = block->GetMemory().GetLock();
			REQUIRE_THROWS_MATCHES(block->GetMemory().Unload(lock), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID, Catch::Contains(message)));
		}
		// a statement that evicts the buffer gets the same error, and it is the error of that statement alone
		auto result = con.Query("SET memory_limit='0B'");
		faults = SpillFaults();
		REQUIRE(result->HasError());
		REQUIRE(result->GetErrorType() != ExceptionType::FATAL);
		REQUIRE_THAT(result->GetError(), Catch::Contains(message));
		REQUIRE_NO_FAIL(con.Query("SELECT 42"));
		REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_LOADED);
		REQUIRE(bm.GetUsedSwap() == 0);
		{
			auto loaded = bm.Pin(block);
			REQUIRE(Mismatches(loaded.Ptr(), expected) == 0);
		}

		// the same buffer can go to the temporary directory afterwards and come back
		{
			auto lock = block->GetMemory().GetLock();
			block->GetMemory().Unload(lock);
		}
		REQUIRE(block->GetMemory().GetState() == BlockState::BLOCK_UNLOADED);
		auto reloaded = bm.Pin(block);
		REQUIRE(Mismatches(reloaded.Ptr(), expected) == 0);
	}
}

TEST_CASE("A failed write of an encrypted temporary buffer leaves committed rows as they were",
          "[storage][buffer_pool]") {
	SpillFaults faults;
	auto config = FaultConfig(faults);
	const auto path = TestCreatePath("encrypted_spill_rows.db");
	DeleteDatabase(path);
	// the rows of the table that it was not filled with, and the rows it was filled with that it no longer has
	const string changed_rows =
	    "SELECT (SELECT count(*) FROM (SELECT h FROM spilled.t EXCEPT ALL SELECT hash(range) FROM range(300000))) + "
	    "(SELECT count(*) FROM (SELECT hash(range) FROM range(300000) EXCEPT ALL SELECT h FROM spilled.t))";
	{
		DuckDB db(nullptr, config.get());
		Connection con(db);
		auto &bm = BufferManager::GetBufferManager(*db.instance);
		bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_rows"));
		EncryptTemporaryFiles(db, con, faults);
		// committed rows stay in memory until a checkpoint, and hashes do not compress
		REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='10GB'"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS spilled"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE spilled.t (h UBIGINT)"));
		for (idx_t i = 0; i < 3; i++) {
			const auto first = std::to_string(i * 100000);
			const auto last = std::to_string((i + 1) * 100000);
			REQUIRE_NO_FAIL(
			    con.Query("INSERT INTO spilled.t SELECT hash(range) FROM range(" + first + ", " + last + ")"));
		}

		// every statement fails at the write of one buffer and puts it behind the others, so each buffer has its turn
		faults.write = true;
		for (idx_t failed_evictions = 1; failed_evictions <= 32; failed_evictions++) {
			auto failed = con.Query("SET memory_limit='0B'");
			REQUIRE(failed->HasError());
			REQUIRE(failed->GetErrorType() == ExceptionType::IO);
			REQUIRE_THAT(failed->GetError(), Catch::Contains("No space left on device"));
			REQUIRE(faults.failed_writes == failed_evictions);
		}
		faults.write = false;

		auto result = con.Query(changed_rows);
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(0)}));
		// a checkpoint writes the rows out of their buffers
		REQUIRE_NO_FAIL(con.Query("CHECKPOINT spilled"));
	}
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS spilled (READ_ONLY)"));
	auto result = con.Query(changed_rows);
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(0)}));
}

TEST_CASE("A statement of an attached database that leaves a temporary buffer encrypted invalidates the instance",
          "[storage][buffer_pool]") {
	// two million rows in each of the six scenarios take minutes with small vectors
	if (STANDARD_VECTOR_SIZE < 128) {
		return;
	}
	idx_t scenario = 0;
	// a commit and a rollback scope a fatal error to their database, and a checkpoint reports it as its own failure
	for (const string statement : {"COMMIT", "ROLLBACK", "CHECKPOINT a"}) {
		// the cipher fails while it encrypts the buffer in place, or the write fails and the cipher fails to decrypt
		for (bool failing_restore : {false, true}) {
			CAPTURE(statement, failing_restore);
			SpillFaults faults;
			auto config = FaultConfig(faults);
			// one thread, so that the scan of b below decides what the statement of a evicts
			config->SetOptionByName("threads", Value::INTEGER(1));
			const auto name = "encrypted_spill_scope_" + std::to_string(scenario++);
			const auto path_a = TestCreatePath(name + "_a.db");
			const auto path_b = TestCreatePath(name + "_b.db");
			DeleteDatabase(path_a);
			DeleteDatabase(path_b);
			// the rows of b that are the ones it was filled with
			const string intact_rows = "SELECT count(*) FROM b.t WHERE h = hash(rowid)";
			{
				DuckDB db(nullptr, config.get());
				Connection con(db);
				Connection other(db);
				auto &bm = BufferManager::GetBufferManager(*db.instance);
				bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_scope"));
				EncryptTemporaryFiles(db, con, faults);
				// committed rows stay in memory until a checkpoint, and hashes do not compress
				REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='10GB'"));
				REQUIRE_NO_FAIL(con.Query("ATTACH '" + path_a + "' AS a"));
				REQUIRE_NO_FAIL(con.Query("ATTACH '" + path_b + "' AS b"));
				REQUIRE_NO_FAIL(con.Query("CREATE TABLE b.t (h UBIGINT)"));
				for (idx_t i = 0; i < 20; i++) {
					const auto first = std::to_string(i * 100000);
					const auto last = std::to_string((i + 1) * 100000);
					REQUIRE_NO_FAIL(
					    con.Query("INSERT INTO b.t SELECT hash(range) FROM range(" + first + ", " + last + ")"));
				}
				// changes of a that its commit, its rollback or its checkpoint need memory for
				REQUIRE_NO_FAIL(con.Query("CREATE TABLE a.s AS SELECT range AS i FROM range(100000)"));
				REQUIRE_NO_FAIL(con.Query("CHECKPOINT a"));
				if (statement != "CHECKPOINT a") {
					REQUIRE_NO_FAIL(con.Query("BEGIN"));
				}
				REQUIRE_NO_FAIL(con.Query("UPDATE a.s SET i = i + 1"));
				// with little memory, a scan of b leaves its rows as what the statement of a evicts
				REQUIRE_NO_FAIL(other.Query("SET memory_limit='8MB'"));
				auto result = other.Query(intact_rows);
				REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(2000000)}));

				faults.encrypt = !failing_restore;
				faults.write = failing_restore;
				faults.decrypt = failing_restore;
				// only a buffer that goes out as it is, with the size of a block, is encrypted in place
				faults.smallest_buffer = bm.GetBlockAllocSize();
				result = con.Query(statement);
				faults = SpillFaults();
				REQUIRE(result->HasError());
				const char *message =
				    failing_restore ? "Failed to restore a temporary buffer" : "Temporary buffer encryption failure";
				REQUIRE_THAT(result->GetError(), Catch::Contains(message));
				// nothing goes on with the buffer, on either connection
				result = con.Query("SELECT 42");
				REQUIRE(result->HasError());
				REQUIRE_THAT(result->GetError(), Catch::Contains("database has been invalidated"));
				result = other.Query("SELECT 42");
				REQUIRE(result->HasError());
				REQUIRE_THAT(result->GetError(), Catch::Contains("database has been invalidated"));
			}
			// the instance ended without a checkpoint of b, so its WAL is still there, and its file has every row as it
			// was committed
			REQUIRE(TestLocalFileSystem().FileExists(path_b + ".wal"));
			auto reader_config = GetTestConfig();
			DuckDB db(nullptr, reader_config.get());
			Connection con(db);
			REQUIRE_NO_FAIL(con.Query("ATTACH '" + path_b + "' AS b (READ_ONLY)"));
			auto result = con.Query(intact_rows);
			REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(2000000)}));
		}
	}
}

TEST_CASE("A temporary buffer that cannot be restored leaves no valid database behind", "[storage][buffer_pool]") {
	// the cipher fails while it encrypts the buffer in place, or the write fails and the cipher fails to decrypt.
	// The second message of the cipher looks like the start of one of our errors and cannot be read as one
	for (bool failing_restore : {false, true}) {
		for (idx_t size_multiplier : {1, 2}) {
			for (auto cipher_message : {"Encryption or Decryption failed at Process", "{cipher failure}"}) {
				CAPTURE(failing_restore, size_multiplier, cipher_message);
				SpillFaults faults;
				auto config = FaultConfig(faults);
				DuckDB db(nullptr, config.get());
				Connection con(db);
				auto &bm = BufferManager::GetBufferManager(*db.instance);
				bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_lost"));
				EncryptTemporaryFiles(db, con, faults);
				const auto size = bm.GetBlockSize() * size_multiplier;

				auto pin = bm.Allocate(MemoryTag::EXTENSION, size, false);
				auto block = pin.GetBlockHandle();
				FillBuffer(pin.GetDataMutable(), size);
				pin.Destroy();

				// no statement is there to see the fatal error. The buffer could be that of any attached database
				faults.encrypt = !failing_restore;
				faults.write = failing_restore;
				faults.decrypt = failing_restore;
				faults.cipher_message = cipher_message;
				faults.instance = *db.instance;
				const char *message =
				    failing_restore ? "Failed to restore a temporary buffer" : "Temporary buffer encryption failure";
				{
					auto lock = block->GetMemory().GetLock();
					REQUIRE_THROWS_MATCHES(block->GetMemory().Unload(lock), std::exception,
					                       ExceptionMatches(ExceptionType::FATAL, Catch::Contains(message)));
				}
				// the instance was invalid before the message of the cipher was read, which is the first thing that
				// can fail when the fatal error is built
				REQUIRE(faults.message_read);
				REQUIRE(faults.invalid_at_first_read);
				faults = SpillFaults();
				REQUIRE(ValidChecker::IsInvalidated(*db.instance));
				auto result = con.Query("SELECT 42");
				REQUIRE(result->HasError());
				REQUIRE_THAT(result->GetError(), Catch::Contains("database has been invalidated"));
				REQUIRE_THAT(result->GetError(), Catch::Contains(message));
				REQUIRE_THAT(result->GetError(), Catch::Contains(cipher_message));
			}
		}
	}
}

TEST_CASE("A cipher error that offers nothing to examine leaves no valid database behind", "[storage][buffer_pool]") {
	// the cipher fails while it encrypts the buffer in place, or the write fails and the cipher fails to decrypt
	for (bool failing_restore : {false, true}) {
		for (idx_t size_multiplier : {1, 2}) {
			CAPTURE(failing_restore, size_multiplier);
			SpillFaults faults;
			auto config = FaultConfig(faults);
			DuckDB db(nullptr, config.get());
			Connection con(db);
			auto &bm = BufferManager::GetBufferManager(*db.instance);
			bm.SetTemporaryDirectory(TestCreatePath("encrypted_spill_opaque_cipher"));
			EncryptTemporaryFiles(db, con, faults);
			const auto size = bm.GetBlockSize() * size_multiplier;

			auto pin = bm.Allocate(MemoryTag::EXTENSION, size, false);
			auto block = pin.GetBlockHandle();
			FillBuffer(pin.GetDataMutable(), size);
			pin.Destroy();

			// the error of the cipher is no standard exception, and the buffer is lost all the same
			faults.encrypt = !failing_restore;
			faults.write = failing_restore;
			faults.decrypt = failing_restore;
			faults.opaque_cipher_error = true;
			const char *message =
			    failing_restore ? "Failed to restore a temporary buffer" : "Temporary buffer encryption failure";
			{
				auto lock = block->GetMemory().GetLock();
				REQUIRE_THROWS_MATCHES(block->GetMemory().Unload(lock), std::exception,
				                       ExceptionMatches(ExceptionType::FATAL, Catch::Contains(message)));
			}
			faults = SpillFaults();
			REQUIRE(ValidChecker::IsInvalidated(*db.instance));
			auto result = con.Query("SELECT 42");
			REQUIRE(result->HasError());
			REQUIRE_THAT(result->GetError(), Catch::Contains("database has been invalidated"));
			REQUIRE_THAT(result->GetError(), Catch::Contains(message));
		}
	}
}
