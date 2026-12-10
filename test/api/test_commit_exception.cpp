#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

//! Says whether the hook after a commit throws, owned by the storage extension of one test
struct ThrowingStorageInfo : StorageExtensionInfo {
	atomic<bool> throw_after_commit {false};
};

//! Throws in the hook that runs after a commit, or after the rollback of a commit that failed
class ThrowingTransactionManager : public DuckTransactionManager {
public:
	ThrowingTransactionManager(AttachedDatabase &db, const ThrowingStorageInfo &info)
	    : DuckTransactionManager(db), info(info) {
	}

protected:
	void OnCommitCheckpointDecision(const CheckpointDecision &decision, DuckTransaction &transaction) override {
		if (info.throw_after_commit) {
			throw IOException("The hook after the commit failed");
		}
	}

private:
	const ThrowingStorageInfo &info;
};

struct ThrowingStorageExtension : StorageExtension {
	explicit ThrowingStorageExtension(shared_ptr<ThrowingStorageInfo> info) {
		storage_info = std::move(info);
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &, AttachOptions &) -> unique_ptr<Catalog> {
			return make_uniq_base<Catalog, DuckCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo> extension_info, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			auto &throwing_info = static_cast<const ThrowingStorageInfo &>(*extension_info);
			return make_uniq<ThrowingTransactionManager>(db, throwing_info);
		};
	}
};

//! A database whose storage extension opens files with the throwing transaction manager
struct ThrowingCommitFixture {
	explicit ThrowingCommitFixture(const string &file_name, bool open_as_initial_database = false)
	    : storage_info(make_shared_ptr<ThrowingStorageInfo>()), path(TestCreatePath(file_name)) {
		DeleteDatabase(path);
		DBConfig config;
		StorageExtension::Register(config, "throwing", make_shared_ptr<ThrowingStorageExtension>(storage_info));
		if (open_as_initial_database) {
			db = make_uniq<DuckDB>("throwing:" + path, &config);
		} else {
			db = make_uniq<DuckDB>(nullptr, &config);
		}
	}

	void ThrowAfterCommit(bool enabled) {
		storage_info->throw_after_commit = enabled;
	}

	string AttachStatement() const {
		return "ATTACH '" + path + "' AS file (TYPE throwing)";
	}

	shared_ptr<ThrowingStorageInfo> storage_info;
	string path;
	unique_ptr<DuckDB> db;
};

static void RequireHookError(unique_ptr<QueryResult> result) {
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "The hook after the commit failed"));
}

TEST_CASE("A commit that throws after it committed or rolled back ends the transaction", "[api][transaction]") {
	ThrowingCommitFixture fixture("commit_exception.db");
	Connection con(*fixture.db);
	REQUIRE_NO_FAIL(con.Query(fixture.AttachStatement()));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE file.t AS SELECT 1 AS v"));

	// the hook throws after the commit, so the update stays committed and its transaction has ended
	fixture.ThrowAfterCommit(true);
	RequireHookError(con.Query("UPDATE file.t SET v = v + 1"));
	fixture.ThrowAfterCommit(false);
	auto result = con.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE_NO_FAIL(con.Query("UPDATE file.t SET v = v + 10"));
	// an update keeps checkpoints out until its transaction has ended
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT file"));

	// the hook throws after the rollback of a commit that failed, and that transaction has ended as well
	REQUIRE_NO_FAIL(con.Query("SET debug_force_commit_failure = true"));
	fixture.ThrowAfterCommit(true);
	RequireHookError(con.Query("UPDATE file.t SET v = v + 100"));
	RequireHookError(con.Query("CREATE TABLE file.u AS SELECT 1 AS w"));
	fixture.ThrowAfterCommit(false);
	REQUIRE_NO_FAIL(con.Query("SET debug_force_commit_failure = false"));
	result = con.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {12}));
	REQUIRE_NO_FAIL(con.Query("UPDATE file.t SET v = v + 1000"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE file.u AS SELECT 2 AS w"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT file"));
	result = con.Query("SELECT v, w FROM file.t, file.u");
	REQUIRE(CHECK_COLUMN(result, 0, {1012}));
	REQUIRE(CHECK_COLUMN(result, 1, {2}));
}

TEST_CASE("A commit that throws while its sync is pending is synced before its transaction ends",
          "[api][transaction]") {
	ThrowingCommitFixture fixture("commit_exception_sync.db");
	Connection con(*fixture.db);
	Connection observer(*fixture.db);
	REQUIRE_NO_FAIL(con.Query(fixture.AttachStatement()));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE file.t AS SELECT 1 AS v"));

	// the open snapshot of the observer makes the commit leave its sync for after the hook
	REQUIRE_NO_FAIL(observer.Query("BEGIN"));
	auto result = observer.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	fixture.ThrowAfterCommit(true);
	RequireHookError(con.Query("UPDATE file.t SET v = v + 1"));
	fixture.ThrowAfterCommit(false);
	result = con.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	result = observer.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE_NO_FAIL(observer.Query("COMMIT"));
	REQUIRE_NO_FAIL(observer.Query("UPDATE file.t SET v = v + 10"));
	REQUIRE_NO_FAIL(con.Query("UPDATE file.t SET v = v + 100"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT file"));
	REQUIRE_NO_FAIL(con.Query("DETACH file"));
	REQUIRE_NO_FAIL(con.Query(fixture.AttachStatement()));
	result = con.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {112}));

	// a table that such a commit creates is in the catalog of a new snapshot and not of the open one
	REQUIRE_NO_FAIL(observer.Query("BEGIN"));
	result = observer.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {112}));
	fixture.ThrowAfterCommit(true);
	RequireHookError(con.Query("CREATE TABLE file.u AS SELECT 3 AS w"));
	fixture.ThrowAfterCommit(false);
	result = con.Query("SELECT w FROM file.u");
	REQUIRE(CHECK_COLUMN(result, 0, {3}));
	result = observer.Query("SELECT w FROM file.u");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "does not exist"));
	REQUIRE_NO_FAIL(observer.Query("ROLLBACK"));
	REQUIRE_NO_FAIL(observer.Query("INSERT INTO file.u VALUES (4)"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT file"));
	REQUIRE_NO_FAIL(con.Query("DETACH file"));
	REQUIRE_NO_FAIL(con.Query(fixture.AttachStatement()));
	result = con.Query("SELECT w FROM file.u ORDER BY w");
	REQUIRE(CHECK_COLUMN(result, 0, {3, 4}));

	// a sync that fails there invalidates the database, as it does after a commit that does not throw
	REQUIRE_NO_FAIL(observer.Query("BEGIN"));
	result = observer.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {112}));
	REQUIRE_NO_FAIL(con.Query("SET debug_force_wal_fsync_failure = true"));
	fixture.ThrowAfterCommit(true);
	RequireHookError(con.Query("UPDATE file.t SET v = v + 1000"));
	fixture.ThrowAfterCommit(false);
	REQUIRE_NO_FAIL(con.Query("SET debug_force_wal_fsync_failure = false"));
	result = con.Query("SELECT v FROM file.t");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "has been invalidated because syncing its WAL failed"));
}

TEST_CASE("A failed sync of a commit that throws invalidates a database that cannot be detached",
          "[api][transaction]") {
	ThrowingCommitFixture fixture("commit_exception_initial.db", true);
	Connection con(*fixture.db);
	Connection observer(*fixture.db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT 1 AS v"));

	REQUIRE_NO_FAIL(observer.Query("BEGIN"));
	auto result = observer.Query("SELECT v FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE_NO_FAIL(con.Query("SET debug_force_wal_fsync_failure = true"));
	fixture.ThrowAfterCommit(true);
	RequireHookError(con.Query("UPDATE t SET v = v + 1"));
	fixture.ThrowAfterCommit(false);
	result = con.Query("SELECT v FROM t");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "syncing the WAL after a commit failed"));
}

//! Throws on the log entry that a commit writes after one of its steps failed and before it rolls back
class ThrowingLogSink : public LogSink {
public:
	atomic<bool> throw_before_rollback {false};

public:
	const string GetSinkName() override {
		return "ThrowingLogSink";
	}
	void WriteLogEntry(timestamp_t timestamp, LogLevel level, const string &log_type, const string &log_message,
	                   const RegisteredLoggingContext &context) override {
		if (throw_before_rollback && StringUtil::Contains(log_message, "Rollback (after failed commit)")) {
			throw IOException("The log sink failed");
		}
	}
	void WriteLogEntries(DataChunk &chunk, const RegisteredLoggingContext &context) override {
	}
	void FlushAll() override {
	}
	void Flush(LoggingTargetTable table) override {
	}
	bool IsEnabled(LoggingTargetTable table) override {
		return table == LoggingTargetTable::ALL_LOGS;
	}
};

TEST_CASE("A commit that throws between a failed step and its rollback rolls the transaction back",
          "[api][transaction]") {
	ThrowingCommitFixture fixture("commit_exception_log.db");
	auto log_sink = make_shared_ptr<ThrowingLogSink>();
	shared_ptr<LogSink> registered_sink = log_sink;
	REQUIRE(fixture.db->instance->GetLogManager().RegisterLogSink("throwing_log_sink", registered_sink));
	Connection con(*fixture.db);
	REQUIRE_NO_FAIL(con.Query(fixture.AttachStatement()));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE file.t AS SELECT 1 AS v"));
	// the transaction manager logs at the debug level
	REQUIRE_NO_FAIL(con.Query("SET logging_sink = 'throwing_log_sink'"));
	REQUIRE_NO_FAIL(con.Query("SET logging_level = 'debug'"));
	REQUIRE_NO_FAIL(con.Query("SET enable_logging = true"));

	// the commit fails, and the log entry before its rollback throws
	REQUIRE_NO_FAIL(con.Query("SET debug_force_commit_failure = true"));
	log_sink->throw_before_rollback = true;
	auto result = con.Query("UPDATE file.t SET v = v + 1");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "The log sink failed"));
	log_sink->throw_before_rollback = false;
	REQUIRE_NO_FAIL(con.Query("SET debug_force_commit_failure = false"));

	// the update is rolled back and its transaction has ended, so the row can change and a checkpoint runs
	result = con.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE_NO_FAIL(con.Query("UPDATE file.t SET v = v + 10"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT file"));
	REQUIRE_NO_FAIL(con.Query("DETACH file"));
	REQUIRE_NO_FAIL(con.Query(fixture.AttachStatement()));
	result = con.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {11}));
}
