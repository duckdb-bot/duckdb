#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/default_index_build.hpp"
#include "duckdb/execution/index/index_lock.hpp"
#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/schema/physical_create_index.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/index_storage_info.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

#include <chrono>
#include <condition_variable>
#include <thread>

using namespace duckdb;

#ifndef DUCKDB_NO_THREADS

// A commit appends its rows to the tables before it is final, and takes them out again when it is refused. These
// tests start a read while a commit stands behind its append, and let the read go on once the commit has ended.
// One adds a constraint there instead, which has to hold for the rows of the commit, two build an index, and the last
// one checks that the progress of a read is complete at its end
namespace {

//! Parks one call until it is released
class ParkedCall {
public:
	//! Parks the caller if armed, and returns whether the parked call has to fail
	bool Enter() {
		unique_lock<mutex> guard(lock);
		if (!armed) {
			return false;
		}
		armed = false;
		parked = true;
		cv.notify_all();
		cv.wait_for(guard, std::chrono::seconds(60), [&]() { return released; });
		return fail;
	}
	void Arm() {
		lock_guard<mutex> guard(lock);
		armed = true;
		parked = false;
		released = false;
		fail = false;
	}
	bool WaitUntilParked() {
		unique_lock<mutex> guard(lock);
		return cv.wait_for(guard, std::chrono::seconds(60), [&]() { return parked; });
	}
	void Release(bool fail_p = false) {
		{
			lock_guard<mutex> guard(lock);
			released = true;
			armed = false;
			fail = fail_p;
		}
		cv.notify_all();
	}

private:
	mutex lock;
	std::condition_variable cv;
	bool armed = false;
	bool parked = false;
	bool released = false;
	bool fail = false;
};

//! Counts the writes to the WAL, and parks the write with a chosen number
class GatedWalWriteFileSystem : public LocalFileSystem {
public:
	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		if (StringUtil::Contains(handle.GetPath(), ".wal")) {
			bool park;
			{
				lock_guard<mutex> guard(lock);
				write_count++;
				park = write_count == parked_write;
			}
			if (park && gate.Enter()) {
				throw IOException("the write to the WAL failed");
			}
		}
		return LocalFileSystem::Write(handle, buffer, nr_bytes);
	}
	//! Parks the write with this number, counted from the next write on
	void ParkWrite(idx_t number) {
		lock_guard<mutex> guard(lock);
		write_count = 0;
		parked_write = number;
		gate.Arm();
	}
	//! The number of writes since the last call
	idx_t TakeWriteCount() {
		lock_guard<mutex> guard(lock);
		auto result = write_count;
		write_count = 0;
		parked_write = 0;
		return result;
	}

	ParkedCall gate;

private:
	mutex lock;
	idx_t write_count = 0;
	idx_t parked_write = 0;
};

//! The text of the first row of a result
string RowText(QueryResult &result) {
	REQUIRE_NO_FAIL(result);
	string text;
	for (idx_t col = 0; col < result.ColumnCount(); col++) {
		text += (col > 0 ? "|" : "") + result.Collection().GetValue(col, 0).ToString();
	}
	return text;
}

string FirstRow(Connection &con, const string &query) {
	auto result = con.Query(query);
	return RowText(*result);
}

//! A database whose WAL writes can be parked, with a scalar function that parks the read that calls it
struct GatedDatabase {
	explicit GatedDatabase(const string &name) : path(TestCreatePath(name)) {
		DeleteDatabase(path);
		auto fs = make_uniq<GatedWalWriteFileSystem>();
		wal = fs.get();
		auto config = GetTestConfig();
		config->file_system = make_uniq<VirtualFileSystem>(std::move(fs));
		db = make_uniq<DuckDB>(path, config.get());
		Connection con(*db);
		REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold='1TB'"));
		ScalarFunction park_read("park_read", {LogicalType::INTEGER}, LogicalType::INTEGER,
		                         [&](DataChunk &args, ExpressionState &, Vector &result) {
			                         if (ChunkParks(args.data[0])) {
				                         read_gate.Enter();
			                         }
			                         result.Reference(args.data[0]);
		                         });
		CreateScalarFunctionInfo function_info(std::move(park_read));
		con.context->RegisterFunction(function_info);
	}
	~GatedDatabase() {
		db.reset();
		DeleteDatabase(path);
	}
	//! Whether a chunk of the read is one to park in
	bool ChunkParks(Vector &keys) {
		if (!park_key.IsValid()) {
			return true;
		}
		for (auto entry : keys.Values<int32_t>()) {
			if (entry.IsValid() && NumericCast<idx_t>(entry.GetValue()) == park_key.GetIndex()) {
				return true;
			}
		}
		return false;
	}

	string path;
	duckdb::unique_ptr<DuckDB> db;
	optional_ptr<GatedWalWriteFileSystem> wal;
	ParkedCall read_gate;
	//! The read parks in the chunk that holds this key, or in its first chunk
	optional_idx park_key;
};

//! A scan of the first column of a table through the storage API, the way extensions read a table
class StorageScan {
public:
	StorageScan(Connection &con, const string &table_name) : context(*con.context) {
		con.BeginTransaction();
		auto &table = Catalog::GetEntry<TableCatalogEntry>(
		    context, QualifiedName(INVALID_CATALOG, DEFAULT_SCHEMA, Identifier(table_name)));
		storage = table.GetStorage();
		transaction = DuckTransaction::Get(context, table.ParentCatalog());
		duckdb::vector<StorageIndex> column_ids;
		column_ids.emplace_back(0);
		storage->InitializeScan(context, *transaction, state, column_ids);
		chunk.Initialize(Allocator::Get(context), {storage->GetTypes()[0]});
	}
	//! The number of rows of the next chunk, 0 at the end of the table
	idx_t Next() {
		chunk.Reset();
		storage->Scan(*transaction, chunk, state);
		return chunk.size();
	}

private:
	ClientContext &context;
	optional_ptr<DataTable> storage;
	optional_ptr<DuckTransaction> transaction;
	TableScanState state;
	DataChunk chunk;
};

// one and a half vectors of committed rows, so that the commit fills a vector that holds rows and whole vectors
constexpr idx_t COMMITTED_ROWS = STANDARD_VECTOR_SIZE + STANDARD_VECTOR_SIZE / 2;
// more rows than the write buffer of the WAL holds, so the commit writes before its undo entries are committed
constexpr idx_t COMMIT_ROWS = 5000;

string CommittedSums() {
	return to_string(COMMITTED_ROWS) + "|" + to_string(COMMITTED_ROWS * (COMMITTED_ROWS - 1) / 2);
}

//! What a lookup of the keys from -10 to 9 finds, with or without the rows of the commit
string LookedUp(bool with_commit) {
	const idx_t committed = MinValue<idx_t>(COMMITTED_ROWS, 10);
	const int64_t sum = NumericCast<int64_t>(committed * (committed - 1) / 2) - (with_commit ? 55 : 0);
	return to_string(committed + (with_commit ? 10 : 0)) + "|" + to_string(sum);
}

//! What the tests see of the index type below
struct CountedIndexInfo : public IndexTypeInfo {
	atomic<idx_t> created {0};
	atomic<idx_t> entries {0};
};

//! An index without deltas that counts its entries
class CountedIndex : public BoundIndex {
public:
	static constexpr const char *TYPE_NAME = "COUNTED";

	explicit CountedIndex(CreateIndexInput &input)
	    : BoundIndex(input.name, TYPE_NAME, input.constraint_type, input.column_ids, input.table_io_manager,
	                 input.unbound_expressions, input.db),
	      info(input.index_info) {
		info->Cast<CountedIndexInfo>().created++;
	}

	static duckdb::unique_ptr<BoundIndex> Create(CreateIndexInput &input) {
		return make_uniq<CountedIndex>(input);
	}

	ErrorData Append(IndexLock &, DataChunk &chunk, Vector &) override {
		info->Cast<CountedIndexInfo>().entries += chunk.size();
		return ErrorData();
	}
	ErrorData Insert(IndexLock &, DataChunk &chunk, Vector &) override {
		info->Cast<CountedIndexInfo>().entries += chunk.size();
		return ErrorData();
	}
	void ResetStorage(IndexLock &) override {
	}
	idx_t GetInMemorySize(IndexLock &) const override {
		return 0;
	}
	bool MergeIndexes(IndexLock &, BoundIndex &) override {
		throw NotImplementedException("COUNTED indexes cannot be merged");
	}
	string GetConstraintViolationMessage(VerifyExistenceType, idx_t, DataChunk &) const override {
		throw NotImplementedException("COUNTED indexes do not support constraints");
	}
	void Vacuum(IndexLock &) override {
	}
	void Verify(IndexLock &) override {
	}
	void VerifyAllocations(IndexLock &) override {
	}
	string ToString(IndexLock &, bool) override {
		return string();
	}
	IndexStorageInfo SerializeToWAL(const StorageVersion) override {
		return IndexStorageInfo(name);
	}

private:
	shared_ptr<IndexTypeInfo> info;
};

//! The plan of the index type itself, a scan, a projection on the key and the row id, and the index build
PhysicalOperator &PlanCountedIndex(PlanIndexInput &input) {
	auto &op = input.op;
	duckdb::vector<LogicalType> types;
	duckdb::vector<duckdb::unique_ptr<Expression>> expressions;
	for (auto &expression : op.expressions) {
		types.push_back(expression->GetReturnType());
		expressions.push_back(std::move(expression));
	}
	types.push_back(LogicalType::ROW_TYPE);
	expressions.push_back(make_uniq<BoundReferenceExpression>(LogicalType::ROW_TYPE, op.info->scan_types.size() - 1));
	auto &projection =
	    input.planner.Make<PhysicalProjection>(std::move(types), std::move(expressions), op.estimated_cardinality);
	projection.children.push_back(input.table_scan);

	auto build_type = *input.context.db->config.GetIndexTypes().FindByName(op.info->index_type);
	auto bind_data = DefaultIndexBuild::Bind(build_type);
	const auto column_ids = op.info->column_ids;
	auto &create_index = input.planner.Make<PhysicalCreateIndex>(
	    op, op.table, column_ids, std::move(op.info), std::move(op.unbound_expressions), op.estimated_cardinality,
	    build_type, std::move(bind_data), std::move(op.alter_table_info));
	create_index.children.push_back(projection);
	return create_index;
}

//! Registers an index type with a plan of its own, whose builds have no building entry in the index list of the table
shared_ptr<CountedIndexInfo> RegisterCountedIndexType(DuckDB &db) {
	auto info = make_shared_ptr<CountedIndexInfo>();
	IndexType index_type;
	index_type.name = CountedIndex::TYPE_NAME;
	index_type.create_instance = CountedIndex::Create;
	index_type.create_plan = PlanCountedIndex;
	index_type.index_info = info;
	DBConfig::GetConfig(*db.instance).GetIndexTypes().RegisterIndexType(index_type);
	return info;
}

//! Waits until the build has its index, and a moment more, in which a build that does not wait reads its rows
bool WaitForIndexBuild(const CountedIndexInfo &info) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (info.created == 0) {
		if (std::chrono::steady_clock::now() > deadline) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	const auto moment = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
	while (info.entries == 0 && std::chrono::steady_clock::now() < moment) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return true;
}

//! Builds an index without a building entry while a commit stands behind its append, and checks its entries
void BuildIndexDuringCommit(const string &name, bool refuse_commit) {
	GatedDatabase gated(name);
	auto info = RegisterCountedIndexType(*gated.db);
	Connection committer(*gated.db), alterer(*gated.db), builder(*gated.db), watcher(*gated.db);
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t SELECT i, i FROM range(" + to_string(COMMITTED_ROWS) + ") s(i)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE other (a INTEGER, b INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE u (a INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO u VALUES (1)"));
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(
	    committer.Query("INSERT INTO t SELECT -i, -i FROM range(1, " + to_string(COMMIT_ROWS + 1) + ") s(i)"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO other VALUES (1, 1)"));
	// a transaction that has written, so the commit does not checkpoint in place of its WAL write
	REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
	REQUIRE_NO_FAIL(alterer.Query("UPDATE u SET a = a + 1"));

	gated.wal->ParkWrite(1);
	duckdb::unique_ptr<QueryResult> commit_result;
	std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
	auto commit_parked = gated.wal->gate.WaitUntilParked();
	if (refuse_commit) {
		// a change of the other table of the commit, which refuses it behind its appends
		REQUIRE_NO_FAIL(alterer.Query("ALTER TABLE other ALTER COLUMN b SET DEFAULT 1"));
	}
	duckdb::unique_ptr<QueryResult> build_result;
	std::thread build_thread([&]() { build_result = builder.Query("CREATE INDEX t_k ON t USING COUNTED (k)"); });
	auto build_started = WaitForIndexBuild(*info);

	gated.wal->gate.Release();
	commit_thread.join();
	build_thread.join();

	REQUIRE(commit_parked);
	REQUIRE(build_started);
	REQUIRE_NO_FAIL(*build_result);
	REQUIRE(commit_result->HasError() == refuse_commit);
	REQUIRE_NO_FAIL(alterer.Query("COMMIT"));
	// the index holds the rows of the table, with or without the rows of the commit
	const idx_t table_rows = COMMITTED_ROWS + (refuse_commit ? 0 : COMMIT_ROWS);
	REQUIRE(FirstRow(watcher, "SELECT count(*) FROM t") == to_string(table_rows));
	REQUIRE(info->entries == table_rows);
	// a checkpoint cannot write an index of this type
	REQUIRE_NO_FAIL(watcher.Query("DROP INDEX t_k"));
}

} // namespace

TEST_CASE("A read that starts during a commit does not return its rows when the commit is refused",
          "[api][transactions]") {
	GatedDatabase gated("read_during_refused_commit.db");
	Connection committer(*gated.db), alterer(*gated.db), reader(*gated.db), api_reader(*gated.db), watcher(*gated.db);
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t SELECT i, i FROM range(" + to_string(COMMITTED_ROWS) + ") s(i)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE INDEX t_k ON t(k)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE u (a INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO u VALUES (1)"));
	// the rows of the commit have negative keys
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(
	    committer.Query("INSERT INTO t SELECT -i, -i FROM range(1, " + to_string(COMMIT_ROWS + 1) + ") s(i)"));
	// a transaction that has written, so the commit does not checkpoint in place of its WAL write
	REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
	REQUIRE_NO_FAIL(alterer.Query("UPDATE u SET a = a + 1"));

	gated.wal->ParkWrite(1);
	duckdb::unique_ptr<QueryResult> commit_result;
	std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
	auto commit_parked = gated.wal->gate.WaitUntilParked();
	// a change of the catalog entry alone, which refuses the commit behind its append
	auto alter_result = alterer.Query("ALTER TABLE t ALTER COLUMN v SET DEFAULT 1");

	// the read stops in its first chunk, the rows of the commit lie behind it
	gated.read_gate.Arm();
	duckdb::unique_ptr<QueryResult> read_result;
	std::thread read_thread([&]() { read_result = reader.Query("SELECT count(*), sum(park_read(k)) FROM t"); });
	auto read_parked = gated.read_gate.WaitUntilParked();
	// a scan through the storage API has read its first chunk
	StorageScan api_scan(api_reader, "t");
	idx_t api_rows = api_scan.Next();
	// reads through the statistics and through the index see the committed rows alone, too
	auto counted = FirstRow(watcher, "SELECT count(*) FROM t");
	auto looked_up = FirstRow(watcher, "SELECT count(*), sum(k) FROM t WHERE k BETWEEN -10 AND 9");

	gated.wal->gate.Release();
	commit_thread.join();
	gated.read_gate.Release();
	read_thread.join();
	for (idx_t chunk_rows = api_scan.Next(); chunk_rows > 0; chunk_rows = api_scan.Next()) {
		api_rows += chunk_rows;
	}
	api_reader.Rollback();

	REQUIRE(commit_parked);
	REQUIRE_NO_FAIL(*alter_result);
	REQUIRE(read_parked);
	REQUIRE(commit_result->HasError());
	REQUIRE(StringUtil::Contains(commit_result->GetError(), "another transaction has"));
	REQUIRE(counted == to_string(COMMITTED_ROWS));
	REQUIRE(looked_up == LookedUp(false));
	// both reads went on behind the refused commit
	REQUIRE(RowText(*read_result) == CommittedSums());
	REQUIRE(api_rows == COMMITTED_ROWS);

	REQUIRE_NO_FAIL(alterer.Query("COMMIT"));
	REQUIRE(FirstRow(watcher, "SELECT count(*), sum(k) FROM t") == CommittedSums());
	REQUIRE(FirstRow(watcher, "SELECT count(*), sum(k) FROM t WHERE k BETWEEN -10 AND 9") == LookedUp(false));
}

TEST_CASE("A read that starts during a commit does not return its rows when the commit fails in the WAL",
          "[api][transactions]") {
	GatedDatabase gated("read_during_failed_commit.db");
	Connection committer(*gated.db), reader(*gated.db), watcher(*gated.db);
	// two tables with the same rows, the commit into the first one tells how many WAL writes a commit makes
	const idx_t committed_rows = STANDARD_VECTOR_SIZE;
	const idx_t commit_rows = 2 * STANDARD_VECTOR_SIZE;
	const duckdb::vector<string> tables {"ta", "tb"};
	for (auto &table : tables) {
		REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE " + table + " (k TINYINT)"));
		REQUIRE_NO_FAIL(
		    watcher.Query("INSERT INTO " + table + " SELECT 1 FROM range(" + to_string(committed_rows) + ")"));
	}
	// the reader has its transaction already, a new one cannot start while the commit publishes itself
	REQUIRE_NO_FAIL(reader.Query("BEGIN"));
	REQUIRE(FirstRow(reader, "SELECT count(*) FROM tb") == to_string(committed_rows));

	gated.wal->TakeWriteCount();
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO ta SELECT 2 FROM range(" + to_string(commit_rows) + ")"));
	REQUIRE_NO_FAIL(committer.Query("COMMIT"));
	auto writes_per_commit = gated.wal->TakeWriteCount();
	REQUIRE(writes_per_commit > 0);

	// the last write of the same commit into the other table fails, behind the commit of its undo entries
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO tb SELECT 2 FROM range(" + to_string(commit_rows) + ")"));
	gated.wal->ParkWrite(writes_per_commit);
	duckdb::unique_ptr<QueryResult> commit_result;
	std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
	auto commit_parked = gated.wal->gate.WaitUntilParked();

	gated.read_gate.Arm();
	duckdb::unique_ptr<QueryResult> read_result;
	std::thread read_thread(
	    [&]() { read_result = reader.Query("SELECT count(*), sum(park_read(k::INTEGER)) FROM tb"); });
	auto read_parked = gated.read_gate.WaitUntilParked();

	gated.wal->gate.Release(true);
	commit_thread.join();
	gated.read_gate.Release();
	read_thread.join();

	REQUIRE(commit_parked);
	REQUIRE(read_parked);
	REQUIRE(commit_result->HasError());
	REQUIRE(StringUtil::Contains(commit_result->GetError(), "the write to the WAL failed"));
	REQUIRE(RowText(*read_result) == to_string(committed_rows) + "|" + to_string(committed_rows));
	REQUIRE_NO_FAIL(reader.Query("COMMIT"));

	// the database goes on, and the table takes rows again
	REQUIRE(FirstRow(watcher, "SELECT count(*), sum(k) FROM tb") ==
	        to_string(committed_rows) + "|" + to_string(committed_rows));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO tb VALUES (3)"));
	REQUIRE(FirstRow(watcher, "SELECT count(*), sum(k) FROM tb") ==
	        to_string(committed_rows + 1) + "|" + to_string(committed_rows + 3));
}

TEST_CASE("A read that hands out single vectors does not reach the rows of a commit that is refused",
          "[api][transactions]") {
	GatedDatabase gated("read_vectors_during_refused_commit.db");
	Connection committer(*gated.db), alterer(*gated.db), reader(*gated.db), watcher(*gated.db);
	// one thread, so that no other thread takes the vectors behind the one that the read parks in
	REQUIRE_NO_FAIL(watcher.Query("SET threads=1"));
	REQUIRE_NO_FAIL(reader.Query("PRAGMA verify_parallelism"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t SELECT i, i FROM range(" + to_string(COMMITTED_ROWS) + ") s(i)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE u (a INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO u VALUES (1)"));
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(
	    committer.Query("INSERT INTO t SELECT -i, -i FROM range(1, " + to_string(COMMIT_ROWS + 1) + ") s(i)"));
	REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
	REQUIRE_NO_FAIL(alterer.Query("UPDATE u SET a = a + 1"));

	gated.wal->ParkWrite(1);
	duckdb::unique_ptr<QueryResult> commit_result;
	std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
	auto commit_parked = gated.wal->gate.WaitUntilParked();
	auto alter_result = alterer.Query("ALTER TABLE t ALTER COLUMN v SET DEFAULT 1");

	// the read stops in the vector of the last committed row, the next vector to hand out holds rows of the commit
	gated.park_key = COMMITTED_ROWS - 1;
	gated.read_gate.Arm();
	duckdb::unique_ptr<QueryResult> read_result;
	std::thread read_thread([&]() { read_result = reader.Query("SELECT count(*), sum(park_read(k)) FROM t"); });
	auto read_parked = gated.read_gate.WaitUntilParked();

	gated.wal->gate.Release();
	commit_thread.join();
	gated.read_gate.Release();
	read_thread.join();

	REQUIRE(commit_parked);
	REQUIRE_NO_FAIL(*alter_result);
	REQUIRE(read_parked);
	REQUIRE(commit_result->HasError());
	REQUIRE(StringUtil::Contains(commit_result->GetError(), "another transaction has"));
	REQUIRE(RowText(*read_result) == CommittedSums());
	REQUIRE_NO_FAIL(alterer.Query("COMMIT"));
	REQUIRE(FirstRow(watcher, "SELECT count(*), sum(k) FROM t") == CommittedSums());
}

TEST_CASE("A read that starts during a commit leaves its rows to the reads that start behind it",
          "[api][transactions]") {
	GatedDatabase gated("read_during_commit.db");
	Connection committer(*gated.db), reader(*gated.db), watcher(*gated.db);
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t SELECT i, i FROM range(" + to_string(COMMITTED_ROWS) + ") s(i)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE INDEX t_k ON t(k)"));
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(
	    committer.Query("INSERT INTO t SELECT -i, -i FROM range(1, " + to_string(COMMIT_ROWS + 1) + ") s(i)"));

	gated.wal->ParkWrite(1);
	duckdb::unique_ptr<QueryResult> commit_result;
	std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
	auto commit_parked = gated.wal->gate.WaitUntilParked();

	gated.read_gate.Arm();
	duckdb::unique_ptr<QueryResult> read_result;
	std::thread read_thread([&]() { read_result = reader.Query("SELECT count(*), sum(park_read(k)) FROM t"); });
	auto read_parked = gated.read_gate.WaitUntilParked();

	gated.wal->gate.Release();
	commit_thread.join();
	// the commit has ended, a read that starts now returns its rows through a scan, the statistics and the index
	const auto all_rows = to_string(COMMITTED_ROWS + COMMIT_ROWS);
	auto scanned = FirstRow(watcher, "SELECT count(*), count(k) FROM t");
	auto counted = FirstRow(watcher, "SELECT count(*) FROM t");
	auto looked_up = FirstRow(watcher, "SELECT count(*), sum(k) FROM t WHERE k BETWEEN -10 AND 9");
	gated.read_gate.Release();
	read_thread.join();

	REQUIRE(commit_parked);
	REQUIRE(read_parked);
	REQUIRE_NO_FAIL(*commit_result);
	REQUIRE(scanned == all_rows + "|" + all_rows);
	REQUIRE(counted == all_rows);
	REQUIRE(looked_up == LookedUp(true));
	// the read that started during the commit keeps to the rows that were committed before it
	REQUIRE(RowText(*read_result) == CommittedSums());
}

TEST_CASE("A new NOT NULL constraint is verified against the rows of a commit in progress", "[api][transactions]") {
	GatedDatabase gated("not_null_during_commit.db");
	Connection committer(*gated.db), alterer(*gated.db), watcher(*gated.db);
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t SELECT i, i FROM range(" + to_string(COMMITTED_ROWS) + ") s(i)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE u (a INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO u VALUES (1)"));
	// the last row of the commit has no value
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(committer.Query("INSERT INTO t SELECT -i, CASE WHEN i < " + to_string(COMMIT_ROWS) +
	                                " THEN -i END FROM range(1, " + to_string(COMMIT_ROWS + 1) + ") s(i)"));
	// a transaction that has written, so the commit does not checkpoint in place of its WAL write
	REQUIRE_NO_FAIL(alterer.Query("BEGIN"));
	REQUIRE_NO_FAIL(alterer.Query("UPDATE u SET a = a + 1"));

	gated.wal->ParkWrite(1);
	duckdb::unique_ptr<QueryResult> commit_result;
	std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
	auto commit_parked = gated.wal->gate.WaitUntilParked();
	// the commit goes on to succeed, so the constraint has to hold for its rows
	atomic<bool> altered {false};
	duckdb::unique_ptr<QueryResult> alter_result;
	std::thread alter_thread([&]() {
		alter_result = alterer.Query("ALTER TABLE t ALTER COLUMN v SET NOT NULL");
		altered = true;
	});
	// an alteration that waits for the commit ends only after it
	const auto moment = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	while (!altered && std::chrono::steady_clock::now() < moment) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	gated.wal->gate.Release();
	commit_thread.join();
	alter_thread.join();

	REQUIRE(commit_parked);
	REQUIRE(alter_result->HasError());
	REQUIRE(StringUtil::Contains(alter_result->GetError(), "NOT NULL constraint failed"));
	REQUIRE_NO_FAIL(*commit_result);
	REQUIRE_NO_FAIL(alterer.Query("ROLLBACK"));
	// the column holds the row without a value and takes another one
	const auto all_rows = COMMITTED_ROWS + COMMIT_ROWS;
	REQUIRE(FirstRow(watcher, "SELECT count(*), count(v) FROM t") ==
	        to_string(all_rows) + "|" + to_string(all_rows - 1));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t VALUES (-1, NULL)"));
}

TEST_CASE("An index built during a commit holds its rows when the commit succeeds", "[api][transactions]") {
	BuildIndexDuringCommit("index_build_during_commit.db", false);
}

TEST_CASE("An index built during a commit does not hold its rows when the commit is refused", "[api][transactions]") {
	BuildIndexDuringCommit("index_build_during_refused_commit.db", true);
}

TEST_CASE("The progress of a read that starts during a commit reaches 100%", "[api][transactions]") {
	GatedDatabase gated("read_progress_during_commit.db");
	Connection committer(*gated.db), writer(*gated.db), reader(*gated.db), watcher(*gated.db);
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE t (k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO t SELECT i, i FROM range(" + to_string(COMMITTED_ROWS) + ") s(i)"));
	REQUIRE_NO_FAIL(watcher.Query("CREATE TABLE u (a INTEGER)"));
	REQUIRE_NO_FAIL(watcher.Query("INSERT INTO u VALUES (1)"));
	REQUIRE_NO_FAIL(committer.Query("BEGIN"));
	REQUIRE_NO_FAIL(
	    committer.Query("INSERT INTO t SELECT -i, -i FROM range(1, " + to_string(COMMIT_ROWS + 1) + ") s(i)"));
	// a transaction that has written, so the commit does not checkpoint in place of its WAL write
	REQUIRE_NO_FAIL(writer.Query("BEGIN"));
	REQUIRE_NO_FAIL(writer.Query("UPDATE u SET a = a + 1"));
	// from here on a read of this connection fails when its progress ends below 100%
	REQUIRE_NO_FAIL(reader.Query("SET debug_verify_progress='error'"));

	gated.wal->ParkWrite(1);
	duckdb::unique_ptr<QueryResult> commit_result;
	std::thread commit_thread([&]() { commit_result = committer.Query("COMMIT"); });
	auto commit_parked = gated.wal->gate.WaitUntilParked();
	// a scan by row groups, one that orders them, and one that hands out single vectors
	auto scanned = reader.Query("SELECT count(*), sum(k) FROM t");
	auto ordered = reader.Query("SELECT k FROM t ORDER BY k DESC LIMIT 1");
	auto pragma = reader.Query("PRAGMA verify_parallelism");
	auto scanned_vectors = reader.Query("SELECT count(*), sum(k) FROM t");
	gated.wal->gate.Release();
	commit_thread.join();

	REQUIRE(commit_parked);
	REQUIRE_NO_FAIL(*commit_result);
	REQUIRE(RowText(*scanned) == CommittedSums());
	REQUIRE(RowText(*ordered) == to_string(COMMITTED_ROWS - 1));
	REQUIRE_NO_FAIL(*pragma);
	REQUIRE(RowText(*scanned_vectors) == CommittedSums());
	REQUIRE_NO_FAIL(writer.Query("COMMIT"));
}

#endif
