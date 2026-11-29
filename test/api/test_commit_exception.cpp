#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

static atomic<bool> throw_after_commit {false};

//! Throws in the hook that runs after a commit, or after the rollback of a commit that failed
class ThrowingTransactionManager : public DuckTransactionManager {
public:
	explicit ThrowingTransactionManager(AttachedDatabase &db) : DuckTransactionManager(db) {
	}

protected:
	void OnCommitCheckpointDecision(const CheckpointDecision &decision, DuckTransaction &transaction) override {
		if (throw_after_commit) {
			throw IOException("The hook after the commit failed");
		}
	}
};

struct ThrowingStorageExtension : StorageExtension {
	ThrowingStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &, AttachOptions &) -> unique_ptr<Catalog> {
			return make_uniq_base<Catalog, DuckCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<ThrowingTransactionManager>(db);
		};
	}
};

TEST_CASE("A commit that throws after it committed or rolled back ends the transaction", "[api][transaction]") {
	auto path = TestCreatePath("commit_exception.db");
	DeleteDatabase(path);
	DBConfig config;
	StorageExtension::Register(config, "throwing", make_shared_ptr<ThrowingStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS file (TYPE throwing)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE file.t AS SELECT 1 AS v"));

	// the hook throws after the commit, so the update stays committed and its transaction has ended
	throw_after_commit = true;
	REQUIRE_FAIL(con.Query("UPDATE file.t SET v = v + 1"));
	throw_after_commit = false;
	auto result = con.Query("SELECT v FROM file.t");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE_NO_FAIL(con.Query("UPDATE file.t SET v = v + 10"));
	// an update keeps checkpoints out until its transaction has ended
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT file"));

	// the hook throws after the rollback of a commit that failed, and that transaction has ended as well
	REQUIRE_NO_FAIL(con.Query("SET debug_force_commit_failure = true"));
	throw_after_commit = true;
	REQUIRE_FAIL(con.Query("UPDATE file.t SET v = v + 100"));
	REQUIRE_FAIL(con.Query("CREATE TABLE file.u AS SELECT 1 AS w"));
	throw_after_commit = false;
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
