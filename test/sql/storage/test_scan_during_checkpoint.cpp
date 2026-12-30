#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/row_group_collection.hpp"
#include "duckdb/storage/table/row_group_segment_tree.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/transaction_data.hpp"
#include "test_helpers.hpp"

#include <thread>

using namespace duckdb;

#ifndef DUCKDB_NO_THREADS
namespace {

//! The row groups that a scan reads and the end of their rows
struct ScanRange {
	shared_ptr<RowGroupSegmentTree> row_groups;
	idx_t max_row;

	bool operator==(const ScanRange &other) const {
		return row_groups == other.row_groups && max_row == other.max_row;
	}
};

ScanRange StartScan(RowGroupCollection &collection, ClientContext &context) {
	vector<StorageIndex> column_ids;
	column_ids.emplace_back(0);
	TableScanState state;
	state.Initialize(column_ids);
	collection.InitializeScan(context.GetContext(), state.table_state, column_ids, nullptr);
	return {state.table_state.row_groups, state.table_state.max_row};
}

ScanRange StartParallelScan(RowGroupCollection &collection) {
	ParallelCollectionScanState state;
	collection.InitializeParallelScan(state);
	return {state.row_groups, state.max_row};
}

} // namespace

TEST_CASE("Test that a scan which starts during a checkpoint reads row groups up to their own end", "[storage]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection reader_con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS FROM range(100) r(i)"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT"));

	con.BeginTransaction();
	auto collection =
	    Catalog::GetEntry<TableCatalogEntry>(*con.context, QualifiedName(INVALID_CATALOG, DEFAULT_SCHEMA, "t"))
	        .GetStorage()
	        .GetRowGroupCollection();
	con.Commit();

	for (idx_t round = 0; round < 300; round++) {
		// more than half of the rows are replaced, so that the checkpoint merges the row groups with every vector size
		REQUIRE_NO_FAIL(con.Query("DELETE FROM t WHERE rowid < 60"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t FROM range(60)"));
		REQUIRE(collection->GetRowGroupCount() == 2);

		const auto before = StartParallelScan(*collection);
		vector<ScanRange> later_ranges;
		atomic<bool> started {false};
		atomic<bool> finished {false};
		std::thread reader([&]() {
			do {
				for (auto &range : {StartScan(*collection, *reader_con.context), StartParallelScan(*collection)}) {
					if (!(range == before)) {
						later_ranges.push_back(range);
					}
				}
				started = true;
			} while (!finished);
		});
		while (!started) {
			std::this_thread::yield();
		}
		// the merge of the two row groups gives the rows new row ids, so the table ends at a lower one
		auto result = con.Query("CHECKPOINT");
		finished = true;
		reader.join();

		REQUIRE_NO_FAIL(*result);
		REQUIRE(collection->GetRowGroupCount() == 1);
		const auto after = StartParallelScan(*collection);
		idx_t mixed_ranges = 0;
		for (auto &range : later_ranges) {
			mixed_ranges += !(range == after);
		}
		REQUIRE(mixed_ranges == 0);
	}
}

TEST_CASE("Test that the statistics of a table count every row during a checkpoint", "[storage]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS FROM range(100) r(i)"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT"));

	con.BeginTransaction();
	auto collection =
	    Catalog::GetEntry<TableCatalogEntry>(*con.context, QualifiedName(INVALID_CATALOG, DEFAULT_SCHEMA, "t"))
	        .GetStorage()
	        .GetRowGroupCollection();
	con.Commit();

	const TransactionData committed_rows(0, VisibilityBound::AllCommitted());
	for (idx_t round = 0; round < 300; round++) {
		REQUIRE_NO_FAIL(con.Query("DELETE FROM t WHERE rowid < 60"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t FROM range(60)"));

		idx_t wrong_counts = 0;
		atomic<bool> started {false};
		atomic<bool> finished {false};
		std::thread reader([&]() {
			do {
				// a count(*) without a filter is the sum of these counts
				idx_t count = 0;
				for (auto &partition : collection->GetPartitionStats(committed_rows)) {
					count += partition.count;
				}
				wrong_counts += count != 100;
				started = true;
			} while (!finished);
		});
		while (!started) {
			std::this_thread::yield();
		}
		auto result = con.Query("CHECKPOINT");
		finished = true;
		reader.join();

		REQUIRE_NO_FAIL(*result);
		REQUIRE(wrong_counts == 0);
	}
}
#endif
