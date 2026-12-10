#include "catch.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/external_resources_manager.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/storage/checkpoint/table_index_writer.hpp"
#include "duckdb/storage/storage_info.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "test_helpers.hpp"

#include <chrono>
#include <condition_variable>
#include <stdexcept>

using namespace duckdb;

#ifndef DUCKDB_NO_THREADS

namespace {

//! How a checkpoint is made to fail
enum class CheckpointFailure { NONE, IO_ERROR, UNKNOWN_EXCEPTION, UNREADABLE_MESSAGE };

//! Thrown for a failure that is no exception of the standard library
struct UnknownFailure {};

//! A file system that can hold a checkpoint at its first write to the database file, and that remembers whether the
//! checkpoint WAL of the database was opened for writing
class CheckpointGateFileSystem : public LocalFileSystem {
public:
	explicit CheckpointGateFileSystem(string database_path_p) : database_path(std::move(database_path_p)) {
	}

	using LocalFileSystem::Write;

	void Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		if (StringUtil::EndsWith(handle.GetPath(), database_path)) {
			unique_lock<mutex> guard(lock);
			if (fail_next_write != CheckpointFailure::NONE) {
				const auto failure = fail_next_write;
				fail_next_write = CheckpointFailure::NONE;
				if (failure == CheckpointFailure::UNKNOWN_EXCEPTION) {
					throw UnknownFailure();
				}
				if (failure == CheckpointFailure::UNREADABLE_MESSAGE) {
					// a text that starts like a serialized error and is none
					throw std::runtime_error("{no error that can be read}");
				}
				throw IOException("Injected failure of a write to the database file");
			}
			if (armed) {
				armed = false;
				parked = true;
				cv.notify_all();
				if (!cv.wait_for(guard, std::chrono::seconds(120), [&]() { return released; })) {
					throw IOException("Timed out waiting for the release of the checkpoint");
				}
				if (fail_parked_write) {
					fail_parked_write = false;
					throw IOException("Injected failure of the write that the checkpoint was held at");
				}
			}
		}
		LocalFileSystem::Write(handle, buffer, nr_bytes, location);
	}

	duckdb::unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		if (flags.OpenForWriting() && StringUtil::EndsWith(path, database_path + ".wal.checkpoint")) {
			checkpoint_wal_opened = true;
		}
		return LocalFileSystem::OpenFile(context, path, flags);
	}

	//! The next write to the database file waits until Release is called
	void Arm() {
		lock_guard<mutex> guard(lock);
		armed = true;
		parked = false;
		released = false;
	}

	bool WaitUntilParked() {
		unique_lock<mutex> guard(lock);
		return cv.wait_for(guard, std::chrono::seconds(120), [&]() { return parked; });
	}

	//! Lets the write that waits go on, or lets it fail
	void Release(bool fail_write = false) {
		{
			lock_guard<mutex> guard(lock);
			released = true;
			armed = false;
			fail_parked_write = fail_write;
		}
		cv.notify_all();
	}

	//! The next write to the database file fails that way
	void FailNextWrite(CheckpointFailure failure) {
		lock_guard<mutex> guard(lock);
		fail_next_write = failure;
	}

	bool CheckpointWALOpened() const {
		return checkpoint_wal_opened;
	}

	void ForgetCheckpointWAL() {
		checkpoint_wal_opened = false;
	}

private:
	string database_path;
	mutex lock;
	std::condition_variable cv;
	bool armed = false;
	bool parked = false;
	bool released = false;
	CheckpointFailure fail_next_write = CheckpointFailure::NONE;
	bool fail_parked_write = false;
	atomic<bool> checkpoint_wal_opened {false};
};

//! What a commit that was issued while a checkpoint was held saw
struct CheckpointRaceResult {
	bool checkpoint_held = false;
	bool committed_during_checkpoint = false;
	bool checkpoint_wal_opened = false;
	string checkpoint_error;
	string commit_error;
	//! The error of the checkpoint, or else that of the commit
	string error;
};

//! Holds a checkpoint of the database in the middle and commits a transaction on another connection meanwhile. A
//! commit that has to wait for the checkpoint is given half a second to show that it does not. The checkpoint then
//! goes on, or fails at the write it was held at
CheckpointRaceResult CommitDuringCheckpoint(DuckDB &db, CheckpointGateFileSystem &gate, bool commit_waits,
                                            bool fail_checkpoint = false) {
	CheckpointRaceResult result;
	Connection writer(db);
	Connection checkpointer(db);
	auto begin = writer.Query("BEGIN");
	auto insert = writer.Query("INSERT INTO old.t VALUES (100)");
	if (begin->HasError() || insert->HasError()) {
		result.error = begin->HasError() ? begin->GetError() : insert->GetError();
		return result;
	}
	gate.ForgetCheckpointWAL();
	gate.Arm();
	string checkpoint_error;
	thread checkpoint_thread([&]() {
		auto checkpoint = checkpointer.Query("CHECKPOINT old");
		if (checkpoint->HasError()) {
			checkpoint_error = checkpoint->GetError();
		}
	});
	result.checkpoint_held = gate.WaitUntilParked();

	mutex commit_lock;
	std::condition_variable commit_cv;
	bool commit_done = false;
	string commit_error;
	thread commit_thread([&]() {
		auto commit = writer.Query("COMMIT");
		lock_guard<mutex> guard(commit_lock);
		if (commit->HasError()) {
			commit_error = commit->GetError();
		}
		commit_done = true;
		commit_cv.notify_all();
	});
	{
		unique_lock<mutex> guard(commit_lock);
		const auto patience = commit_waits ? std::chrono::milliseconds(500) : std::chrono::seconds(60);
		result.committed_during_checkpoint = commit_cv.wait_for(guard, patience, [&]() { return commit_done; });
	}
	result.checkpoint_wal_opened = gate.CheckpointWALOpened();
	gate.Release(fail_checkpoint);
	checkpoint_thread.join();
	commit_thread.join();
	result.checkpoint_error = checkpoint_error;
	result.commit_error = commit_error;
	result.error = checkpoint_error.empty() ? commit_error : checkpoint_error;
	return result;
}

//! What a statement that runs on a thread of its own came to
struct StatementRun {
	mutex lock;
	std::condition_variable cv;
	bool done = false;
	string error;
};

//! Runs CHECKPOINT of the database old on a connection and a thread of its own and waits for it for a minute. A
//! checkpoint that waits for a lock of its own thread never returns. Its thread is left alone then, and it keeps the
//! instance, which could not be closed. The connection gets the state, if there is one
bool CheckpointReturns(const shared_ptr<DuckDB> &db, string &error,
                       const shared_ptr<ClientContextState> &connection_state = nullptr) {
	auto run = make_shared_ptr<StatementRun>();
	thread checkpoint_thread([db, run, connection_state]() {
		Connection checkpointer(*db);
		if (connection_state) {
			checkpointer.context->GetContext().GetRegisteredState().Insert("checkpoint_state", connection_state);
		}
		auto checkpoint = checkpointer.Query("CHECKPOINT old");
		lock_guard<mutex> guard(run->lock);
		if (checkpoint->HasError()) {
			run->error = checkpoint->GetError();
		}
		run->done = true;
		run->cv.notify_all();
	});
	bool finished;
	{
		unique_lock<mutex> guard(run->lock);
		finished = run->cv.wait_for(guard, std::chrono::seconds(60), [&]() { return run->done; });
		error = run->error;
	}
	if (finished) {
		checkpoint_thread.join();
	} else {
		checkpoint_thread.detach();
	}
	return finished;
}

//! How the commits ended that the callbacks of a case made on connections of their own
class CallbackCommits {
public:
	void Record(QueryResult &result) {
		lock_guard<mutex> guard(lock);
		if (!result.HasError()) {
			commits++;
		} else if (error.empty()) {
			error = result.GetError();
		}
	}

	idx_t Count() {
		lock_guard<mutex> guard(lock);
		return commits;
	}

	string Error() {
		lock_guard<mutex> guard(lock);
		return error;
	}

private:
	mutex lock;
	idx_t commits = 0;
	string error;
};

//! An ART whose checkpoint commits to the database of its table, the way an index type of an extension can
class CommittingART : public ART {
public:
	explicit CommittingART(CreateIndexInput &input)
	    : ART(input.name, input.constraint_type, input.column_ids, input.table_io_manager, input.unbound_expressions,
	          input.db, nullptr, input.storage_info) {
	}

	IndexCheckpointResult Checkpoint(PartialBlockManager &manager, StorageVersion version) override {
		Connection connection(db.GetDatabase());
		auto result = connection.Query("SELECT nextval('old.index_checkpoints')");
		if (result->HasError()) {
			// the sequence moves also when the commit is refused, so a refusal fails the checkpoint
			result->ThrowError();
		}
		return ART::Checkpoint(manager, version);
	}
};

duckdb::unique_ptr<BoundIndex> CreateCommittingART(CreateIndexInput &input) {
	return make_uniq<CommittingART>(input);
}

//! Registers the ART under another name, with or without the checkpoint that commits
void RegisterCommittingART(DuckDB &db, bool commits) {
	auto index_type = ART::GetARTIndexType();
	index_type.name = "COMMITTING_ART";
	if (commits) {
		index_type.create_instance = CreateCommittingART;
	}
	DBConfig::GetConfig(*db.instance).GetIndexTypes().RegisterIndexType(index_type);
}

//! The state of a connection whose tasks commit to the database old while its checkpoint runs, once per thread. On the
//! connection of a checkpoint those are the tasks of the checkpoint, which run on other threads as well
class TaskAuditState : public ClientContextState {
public:
	explicit TaskAuditState(AttachedDatabase &attached_p) : attached(attached_p) {
	}

	void OnTaskStart(Context &) override {
		if (!DuckTransactionManager::Get(attached).GetActiveCheckpoint().IsValid()) {
			return;
		}
		const auto current = ThreadUtil::GetThreadId();
		{
			unique_lock<mutex> guard(lock);
			for (auto &seen : threads) {
				if (seen == current) {
					return;
				}
			}
			threads.push_back(current);
			cv.notify_all();
			// the first thread waits for a second one, so that not only the thread of the checkpoint commits
			cv.wait_for(guard, std::chrono::seconds(20), [&]() { return threads.size() > 1; });
		}
		Connection connection(attached.GetDatabase());
		auto result = connection.Query("SELECT nextval('old.audit')");
		commits.Record(*result);
	}

	//! The commits of the threads, one per thread that ran a task
	CallbackCommits commits;

private:
	AttachedDatabase &attached;
	mutex lock;
	std::condition_variable cv;
	duckdb::vector<thread_id> threads;
};

//! The state of a connection that commits to the database old whenever a transaction of its connection commits
class CommitAuditState : public ClientContextState {
public:
	CommitAuditState(weak_ptr<Connection> audit_p, shared_ptr<CallbackCommits> commits_p)
	    : audit(std::move(audit_p)), commits(std::move(commits_p)) {
	}

	void TransactionCommit(MetaTransaction &, ClientContext &) override {
		auto connection = audit.lock();
		if (!connection) {
			return;
		}
		// on a thread of its own, the way an extension with a worker thread commits
		auto &results = *commits;
		thread worker([connection, &results]() {
			auto result = connection->Query("SELECT nextval('old.audit')");
			results.Record(*result);
		});
		worker.join();
	}

private:
	//! Not owned, the instance keeps this state and the connection keeps the instance
	weak_ptr<Connection> audit;
	shared_ptr<CallbackCommits> commits;
};

//! Gives that state to every connection that is opened from now on, the way an extension does
class CommitAuditInstaller : public ExtensionCallback {
public:
	CommitAuditInstaller(weak_ptr<Connection> audit_p, shared_ptr<CallbackCommits> commits_p)
	    : audit(std::move(audit_p)), commits(std::move(commits_p)) {
	}

	void OnConnectionOpened(ClientContext &context) override {
		context.GetContext().GetRegisteredState().Insert("commit_audit",
		                                                 make_shared_ptr<CommitAuditState>(audit, commits));
	}

private:
	weak_ptr<Connection> audit;
	shared_ptr<CallbackCommits> commits;
};

//! The ways in which the checkpoint of a commit is made to fail
vector<CheckpointFailure> OwnCheckpointFailures() {
	vector<CheckpointFailure> failures {CheckpointFailure::IO_ERROR, CheckpointFailure::UNREADABLE_MESSAGE};
#ifndef DEBUG
	// A commit that fails with something that is no exception leaves its transaction open. Debug builds assert
	// that it has ended when the connection goes
	failures.push_back(CheckpointFailure::UNKNOWN_EXCEPTION);
#endif
	return failures;
}

} // namespace

TEST_CASE("A commit waits for the checkpoint of a database that older releases can open", "[storage][.]") {
	// releases before v1.5.0 replay one WAL file, so a commit during a checkpoint may not go to a second one
	for (auto &storage_version : {"v1.4.0", "v1.5.0"}) {
		CAPTURE(storage_version);
		const bool older = string(storage_version) == "v1.4.0";
		auto path = TestCreatePath(string("checkpoint_wal_") + (older ? "older" : "newer") + ".db");
		DeleteDatabase(path);
		auto config = GetTestConfig();
		auto file_system = make_uniq<CheckpointGateFileSystem>(path);
		auto &gate = *file_system;
		config->file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
		DuckDB db(nullptr, config.get());
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION '" + storage_version + "')"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t AS SELECT 7 AS i"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (1)"));

		// the first checkpoint of the new file, and the one after it
		for (idx_t checkpoint_idx = 0; checkpoint_idx < 2; checkpoint_idx++) {
			CAPTURE(checkpoint_idx);
			auto race = CommitDuringCheckpoint(db, gate, older);
			REQUIRE(race.error.empty());
			REQUIRE(race.checkpoint_held);
			// with the older storage version the commit waits, and the checkpoint WAL is never opened
			REQUIRE(race.committed_during_checkpoint == !older);
			REQUIRE(race.checkpoint_wal_opened == !older);
			REQUIRE(gate.CheckpointWALOpened() == !older);
		}

		auto result = con.Query("SELECT sum(i), count(*) FROM old.t");
		REQUIRE(CHECK_COLUMN(result, 0, {208}));
		REQUIRE(CHECK_COLUMN(result, 1, {4}));
		REQUIRE_NO_FAIL(con.Query("DETACH old"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old"));
		result = con.Query("SELECT sum(i), count(*) FROM old.t");
		REQUIRE(CHECK_COLUMN(result, 0, {208}));
		REQUIRE(CHECK_COLUMN(result, 1, {4}));
		REQUIRE_NO_FAIL(con.Query("DETACH old"));
		DeleteDatabase(path);
	}
}

TEST_CASE("A commit waits for the checkpoint that raises the storage version of an older database", "[storage][.]") {
	auto path = TestCreatePath("checkpoint_wal_upgrade.db");
	auto header_path = TestCreatePath("checkpoint_wal_upgrade_header.db");
	DeleteDatabase(path);
	DeleteDatabase(header_path);
	auto config = GetTestConfig();
	auto file_system = make_uniq<CheckpointGateFileSystem>(path);
	auto &gate = *file_system;
	config->file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
	DuckDB db(nullptr, config.get());
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION 'v1.4.0')"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t AS SELECT 7 AS i"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT old"));
	REQUIRE_NO_FAIL(con.Query("DETACH old"));

	// the storage version of the header in the file is the one that a copy of the file is attached with
	auto header_version = [&]() {
		REQUIRE_NO_FAIL(
		    con.Query("COPY (SELECT content FROM read_blob('" + path + "')) TO '" + header_path + "' (FORMAT BLOB)"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + header_path + "' AS header (READ_ONLY)"));
		auto result =
		    con.Query("SELECT tags['storage_version'] FROM duckdb_databases() WHERE database_name = 'header'");
		REQUIRE_NO_FAIL(*result);
		auto version = result->Collection().GetValue(0, 0).ToString();
		REQUIRE_NO_FAIL(con.Query("DETACH header"));
		return version;
	};
	REQUIRE(header_version() == "v1.4.0+");

	// the requested version is in the file once a checkpoint has written its header, which the attach may do itself
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION 'v1.5.0')"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (1)"));
	const bool older = header_version() == "v1.4.0+";
	auto race = CommitDuringCheckpoint(db, gate, older);
	REQUIRE(race.error.empty());
	REQUIRE(race.checkpoint_held);
	// as long as older releases can open the file the commit waits, and the checkpoint WAL is not opened
	REQUIRE(race.committed_during_checkpoint == !older);
	REQUIRE(gate.CheckpointWALOpened() == !older);

	// that checkpoint has written the header, and the next one lets commits through
	REQUIRE(header_version() == "v1.5.0+");
	race = CommitDuringCheckpoint(db, gate, false);
	REQUIRE(race.error.empty());
	REQUIRE(race.checkpoint_held);
	REQUIRE(race.committed_during_checkpoint);
	REQUIRE(race.checkpoint_wal_opened);

	auto result = con.Query("SELECT sum(i), count(*) FROM old.t");
	REQUIRE(CHECK_COLUMN(result, 0, {208}));
	REQUIRE(CHECK_COLUMN(result, 1, {4}));
	REQUIRE_NO_FAIL(con.Query("DETACH old"));
	DeleteDatabase(path);
	DeleteDatabase(header_path);
}

TEST_CASE("A checkpoint that keeps commits out ends its transaction without the commit lock", "[storage]") {
	// what runs when the transaction of a checkpoint ends can commit to the same database. The teardown that the
	// rollback of an attached temporary external resource queues does, when its destroy function writes there
	for (auto &storage_version : {"v1.4.0", "v1.5.0"}) {
		for (auto failure : {CheckpointFailure::NONE, CheckpointFailure::IO_ERROR, CheckpointFailure::UNKNOWN_EXCEPTION,
		                     CheckpointFailure::UNREADABLE_MESSAGE}) {
			const bool failing_checkpoint = failure != CheckpointFailure::NONE;
			CAPTURE(storage_version, failing_checkpoint, failure == CheckpointFailure::UNKNOWN_EXCEPTION,
			        failure == CheckpointFailure::UNREADABLE_MESSAGE);
			auto path = TestCreatePath("checkpoint_wal_teardown.db");
			DeleteDatabase(path);
			auto config = GetTestConfig();
			auto file_system = make_uniq<CheckpointGateFileSystem>(path);
			auto &gate = *file_system;
			config->file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
			auto db = make_shared_ptr<DuckDB>(nullptr, config.get());
			Connection con(*db);
			REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
			REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION '" + storage_version + "')"));
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t AS SELECT 7 AS i"));
			REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE old.destroy_seq"));
			REQUIRE_NO_FAIL(con.Query("CREATE MACRO old.destroy_resource(h) AS TABLE "
			                          "SELECT nextval('old.destroy_seq') AS status"));
			REQUIRE_NO_FAIL(con.Query("CHECKPOINT old"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (1)"));

			// what such a rollback leaves in the queue until it has run it
			DatabaseManager::Get(*db->instance)
			    .AddPendingTeardown(make_uniq<ResourceDeleter>(*db->instance, "old.destroy_resource", Value::INTEGER(1),
			                                                   "probe", "resource"));
			if (failing_checkpoint) {
				gate.FailNextWrite(failure);
			}
			gate.ForgetCheckpointWAL();
			string error;
			REQUIRE(CheckpointReturns(db, error));
			REQUIRE(error.empty() == !failing_checkpoint);
			if (failing_checkpoint) {
				// The rollback of a failed checkpoint runs the teardown while the checkpoint WAL is the active one.
				// With the older storage version the database is invalid by then and nothing is written, whatever
				// the write threw
				const bool older = string(storage_version) == "v1.4.0";
				REQUIRE(gate.CheckpointWALOpened() == !older);
				if (older) {
					REQUIRE_FAIL(con.Query("INSERT INTO old.t VALUES (100)"));
				} else {
					// a newer database can stay valid on the checkpoint WAL, where a checkpoint is an internal error
					REQUIRE_NO_FAIL(con.Query("PRAGMA disable_checkpoint_on_shutdown"));
				}
				continue;
			}

			// the teardown has run once, with the checkpoint or with the next transaction that rolls back
			Connection other(*db);
			REQUIRE_NO_FAIL(other.Query("BEGIN"));
			REQUIRE_NO_FAIL(other.Query("INSERT INTO old.t VALUES (1000)"));
			REQUIRE_NO_FAIL(other.Query("ROLLBACK"));
			auto result = con.Query("SELECT currval('old.destroy_seq')");
			REQUIRE(CHECK_COLUMN(result, 0, {1}));
			// and commits go on
			REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (100)"));
			result = con.Query("SELECT sum(i), count(*) FROM old.t");
			REQUIRE(CHECK_COLUMN(result, 0, {108}));
			REQUIRE(CHECK_COLUMN(result, 1, {3}));
			REQUIRE_NO_FAIL(con.Query("DETACH old"));
			DeleteDatabase(path);
		}
	}

	// and so does a commit callback that an extension gives to the connection of the checkpoint
	for (auto &storage_version : {"v1.4.0", "v1.5.0"}) {
		CAPTURE(storage_version);
		auto path = TestCreatePath("checkpoint_wal_callback.db");
		DeleteDatabase(path);
		auto config = GetTestConfig();
		auto db = make_shared_ptr<DuckDB>(nullptr, config.get());
		Connection con(*db);
		auto audit = make_shared_ptr<Connection>(*db);
		REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION '" + storage_version + "')"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t AS SELECT 7 AS i"));
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE old.audit"));
		REQUIRE_NO_FAIL(con.Query("CHECKPOINT old"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (1)"));
		auto commits = make_shared_ptr<CallbackCommits>();
		ExtensionCallback::Register(DBConfig::GetConfig(*db->instance),
		                            make_shared_ptr<CommitAuditInstaller>(weak_ptr<Connection>(audit), commits));

		string error;
		REQUIRE(CheckpointReturns(db, error));
		REQUIRE(error.empty());
		// the commit of the callback went through, the sequence alone moves also when it is refused
		REQUIRE(commits->Error().empty());
		REQUIRE(commits->Count() >= 1);
		auto result = con.Query("SELECT currval('old.audit') >= 1");
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (100)"));
		result = con.Query("SELECT sum(i), count(*) FROM old.t");
		REQUIRE(CHECK_COLUMN(result, 0, {108}));
		REQUIRE(CHECK_COLUMN(result, 1, {3}));
		REQUIRE_NO_FAIL(con.Query("DETACH old"));
		audit.reset();
		DeleteDatabase(path);
	}
}

TEST_CASE("A commit that waited for a checkpoint that failed is refused", "[storage][.]") {
	// the checkpoint WAL stays the active one when a checkpoint fails, so a commit that waited may not go on
	for (auto &storage_version : {"v1.4.0", "v1.5.0"}) {
		CAPTURE(storage_version);
		const bool older = string(storage_version) == "v1.4.0";
		auto path = TestCreatePath(string("checkpoint_wal_failed_") + (older ? "older" : "newer") + ".db");
		DeleteDatabase(path);
		auto config = GetTestConfig();
		auto file_system = make_uniq<CheckpointGateFileSystem>(path);
		auto &gate = *file_system;
		config->file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
		DuckDB db(nullptr, config.get());
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION '" + storage_version + "')"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t AS SELECT 7 AS i"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (1)"));

		auto race = CommitDuringCheckpoint(db, gate, older, true);
		REQUIRE(race.checkpoint_held);
		REQUIRE(!race.checkpoint_error.empty());
		// with the older storage version the commit waited, is refused and is in no WAL
		REQUIRE(race.committed_during_checkpoint == !older);
		REQUIRE(race.commit_error.empty() == !older);
		REQUIRE(gate.CheckpointWALOpened() == !older);

		// what was acknowledged is there when the database is opened again, and nothing else
		REQUIRE_NO_FAIL(con.Query("DETACH old"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old"));
		auto result = con.Query("SELECT sum(i), count(*) FROM old.t");
		REQUIRE(CHECK_COLUMN(result, 0, {older ? 8 : 108}));
		REQUIRE(CHECK_COLUMN(result, 1, {older ? 2 : 3}));
		REQUIRE_NO_FAIL(con.Query("DETACH old"));
		DeleteDatabase(path);
	}
}

TEST_CASE("A commit of the thread of a checkpoint that keeps commits out is let through", "[storage]") {
	// such a commit cannot wait for the checkpoint that it is part of
	for (auto &storage_version : {"v1.4.0", "v1.5.0"}) {
		CAPTURE(storage_version);
		auto path = TestCreatePath("checkpoint_wal_index.db");
		DeleteDatabase(path);
		{
			auto config = GetTestConfig();
			DuckDB db(nullptr, config.get());
			RegisterCommittingART(db, false);
			Connection con(db);
			REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION '" + storage_version + "')"));
			REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE old.index_checkpoints"));
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t (i INTEGER)"));
			REQUIRE_NO_FAIL(con.Query("CREATE INDEX idx ON old.t USING COMMITTING_ART (i)"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (7)"));
			REQUIRE_NO_FAIL(con.Query("CHECKPOINT old"));
			REQUIRE_NO_FAIL(con.Query("DETACH old"));
		}
		auto config = GetTestConfig();
		auto db = make_shared_ptr<DuckDB>(nullptr, config.get());
		RegisterCommittingART(*db, true);
		Connection con(*db);
		REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (1)"));
		string error;
		REQUIRE(CheckpointReturns(db, error));
		REQUIRE(error.empty());
		// the checkpoint of the index has committed
		auto result = con.Query("SELECT nextval('old.index_checkpoints') > 1");
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (100)"));
		result = con.Query("SELECT sum(i), count(*) FROM old.t");
		REQUIRE(CHECK_COLUMN(result, 0, {108}));
		REQUIRE(CHECK_COLUMN(result, 1, {3}));
		REQUIRE_NO_FAIL(con.Query("DETACH old"));
		DeleteDatabase(path);
	}
}

TEST_CASE("A commit of a task of a checkpoint that keeps commits out is let through", "[storage]") {
	// the tasks of a checkpoint run on other threads as well, and what a state of the connection does when a task
	// starts can commit to the database. Such a commit cannot wait for the checkpoint either
	for (auto &storage_version : {"v1.4.0", "v1.5.0"}) {
		CAPTURE(storage_version);
		auto path = TestCreatePath("checkpoint_wal_task.db");
		DeleteDatabase(path);
		auto config = GetTestConfig();
		config->SetOptionByName("threads", Value::BIGINT(4));
		auto db = make_shared_ptr<DuckDB>(nullptr, config.get());
		Connection con(*db);
		REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION '" + storage_version + "')"));
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE old.audit"));
		// four row groups, each written by a task of the checkpoint
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t AS SELECT range AS i FROM range(" +
		                          to_string(4 * DEFAULT_ROW_GROUP_SIZE) + ")"));
		auto attached = DatabaseManager::Get(*db->instance).GetDatabase(Identifier("old"));
		REQUIRE(attached);
		auto state = make_shared_ptr<TaskAuditState>(*attached);

		string error;
		REQUIRE(CheckpointReturns(db, error, state));
		REQUIRE(error.empty());
		// a thread that is not the thread of the checkpoint has committed as well, and no commit was refused
		REQUIRE(state->commits.Error().empty());
		REQUIRE(state->commits.Count() > 1);
		auto result = con.Query("SELECT currval('old.audit') > 1");
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (-1)"));
		result = con.Query("SELECT count(*) FROM old.t");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(NumericCast<int64_t>(4 * DEFAULT_ROW_GROUP_SIZE + 1))}));
		state.reset();
		attached.reset();
		REQUIRE_NO_FAIL(con.Query("DETACH old"));
		DeleteDatabase(path);
	}
}

TEST_CASE("A commit whose own checkpoint fails leaves the checkpoint WAL to no later commit", "[storage]") {
	// a commit that skips its WAL write checkpoints under its own commit lock, so the writer does not hold the lock
	for (auto &storage_version : {"v1.4.0", "v1.5.0"}) {
		for (auto failure : OwnCheckpointFailures()) {
			CAPTURE(storage_version, failure == CheckpointFailure::UNKNOWN_EXCEPTION,
			        failure == CheckpointFailure::UNREADABLE_MESSAGE);
			const bool older = string(storage_version) == "v1.4.0";
			auto path = TestCreatePath("checkpoint_wal_own_checkpoint.db");
			DeleteDatabase(path);
			auto config = GetTestConfig();
			auto file_system = make_uniq<CheckpointGateFileSystem>(path);
			auto &gate = *file_system;
			config->file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
			DuckDB db(nullptr, config.get());
			Connection con(db);
			REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
			REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION '" + storage_version + "')"));
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE old.t AS SELECT 7 AS i"));
			REQUIRE_NO_FAIL(con.Query("CHECKPOINT old"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (1)"));

			// the next commit checkpoints itself, and the first write of that checkpoint to the file fails
			REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='0B'"));
			REQUIRE_NO_FAIL(con.Query("SET auto_checkpoint_skip_wal_threshold=0"));
			REQUIRE_NO_FAIL(con.Query("BEGIN"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO old.t VALUES (10)"));
			gate.FailNextWrite(failure);
			gate.ForgetCheckpointWAL();
			REQUIRE_FAIL(con.Query("COMMIT"));

			Connection later(db);
			REQUIRE_NO_FAIL(later.Query("SET checkpoint_threshold='1TB'"));
			auto insert = later.Query("INSERT INTO old.t VALUES (100)");
			if (older) {
				// the database is invalid, so nothing is written to the checkpoint WAL, which is still the active one
				REQUIRE(insert->HasError());
				REQUIRE(!gate.CheckpointWALOpened());
			} else {
				// A newer database is invalid after an IO error. Whether it is after another failure is not
				// asked here, a commit that goes through is written to the checkpoint WAL
				if (failure == CheckpointFailure::IO_ERROR) {
					REQUIRE(insert->HasError());
				}
				REQUIRE(gate.CheckpointWALOpened() == !insert->HasError());
				// a newer database can stay valid on the checkpoint WAL, where a checkpoint is an internal error
				REQUIRE_NO_FAIL(later.Query("PRAGMA disable_checkpoint_on_shutdown"));
			}
		}
	}
}

#endif
