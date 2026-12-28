#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/concurrent_row_id_set.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <thread>

using namespace duckdb; // NOLINT

namespace {

//! Adds the row ids to the set and returns the positions of the ones that were not in it
vector<idx_t> RegisterRowIds(ConcurrentRowIdSet &set, const vector<row_t> &row_ids) {
	Vector ids(LogicalType::ROW_TYPE, row_ids.size());
	{
		auto writer = FlatVector::Writer<row_t>(ids, row_ids.size());
		for (auto row_id : row_ids) {
			writer.WriteValue(row_id);
		}
	}
	SelectionVector sel(row_ids.size());
	auto count = set.Register(ids, row_ids.size(), sel);
	vector<idx_t> result;
	for (idx_t i = 0; i < count; i++) {
		result.push_back(sel.get_index(i));
	}
	return result;
}

} // namespace

TEST_CASE("A concurrent row id set selects the first row of every row id", "[concurrent_row_id_set]") {
	DuckDB db;
	Connection con(db);
	ConcurrentRowIdSet set(*con.context, 1000, 1000);

	// row ids that repeat within one call are selected once, in input order
	REQUIRE(RegisterRowIds(set, {5, 5, 6, 70, 5, 70}) == vector<idx_t> {0, 2, 3});
	// row ids of an earlier call are not selected again
	REQUIRE(RegisterRowIds(set, {6, 7, 70, 71}) == vector<idx_t> {1, 3});
	// the ends of a bitmap word and of a range of row ids
	REQUIRE(RegisterRowIds(set, {63, 64, 131071, 131072, 64, 131071}) == vector<idx_t> {0, 1, 2, 3});
	// row ids beyond the rows the set was created for, and row ids of the local storage of a transaction
	REQUIRE(RegisterRowIds(set, {1000000, 1000001, 1000000, MAX_ROW_ID, MAX_ROW_ID + 5, MAX_ROW_ID}) ==
	        vector<idx_t> {0, 1, 3, 4});
	REQUIRE(RegisterRowIds(set, {1000001, MAX_ROW_ID + 5, MAX_ROW_ID + 6}) == vector<idx_t> {2});
	// the last row id of the local storage that the set expects, and row ids of the local storage beyond it
	const row_t unexpected = (MAX_ROW_ID / 131072 + 2) * 131072;
	REQUIRE(RegisterRowIds(set, {MAX_ROW_ID + 5000000, unexpected - 1, MAX_ROW_ID + 5000000, MAX_ROW_ID + 5000001,
	                             unexpected, unexpected - 1}) == vector<idx_t> {0, 1, 3, 4});
	REQUIRE(RegisterRowIds(set, {MAX_ROW_ID + 5000001, unexpected, MAX_ROW_ID + 6, MAX_ROW_ID + 7}) ==
	        vector<idx_t> {3});
	// the row ids of the table and of the local storage do not meet
	REQUIRE(RegisterRowIds(set, {0, MAX_ROW_ID - 1, MAX_ROW_ID + 1}) == vector<idx_t> {0, 1, 2});

	// a set that is created for more rows than a directory holds works with bounded directories
	ConcurrentRowIdSet huge(*con.context, NumericLimits<idx_t>::Maximum(), NumericLimits<idx_t>::Maximum());
	const row_t far = row_t(1) << 40;
	REQUIRE(RegisterRowIds(huge, {0, 5, 5, MAX_ROW_ID + 3, MAX_ROW_ID - 1, far, far, MAX_ROW_ID + far}) ==
	        vector<idx_t> {0, 1, 3, 4, 5, 7});
	REQUIRE(RegisterRowIds(huge, {far, far + 1, MAX_ROW_ID + far, 5}) == vector<idx_t> {1});
}

#ifndef DUCKDB_NO_THREADS
TEST_CASE("Threads that add the same row ids to a concurrent row id set select every row id once",
          "[concurrent_row_id_set]") {
	static constexpr idx_t ROW_COUNT = 400000;
	static constexpr idx_t THREAD_COUNT = 8;
	DuckDB db;
	Connection con(db);
	// the set expects half of the row ids, so that the other half takes the path of unexpected row ids
	ConcurrentRowIdSet set(*con.context, ROW_COUNT / 2, ROW_COUNT / 2);

	// every thread adds every row id of the table and of the local storage once, half of the threads in order and
	// half of them scattered
	vector<vector<row_t>> selected(THREAD_COUNT);
	vector<std::thread> threads;
	for (idx_t thread_idx = 0; thread_idx < THREAD_COUNT; thread_idx++) {
		threads.emplace_back([&set, &selected, thread_idx]() {
			const idx_t stride = thread_idx % 2 == 0 ? 1 : 7919;
			Vector ids(LogicalType::ROW_TYPE, STANDARD_VECTOR_SIZE);
			SelectionVector sel(STANDARD_VECTOR_SIZE);
			for (idx_t start = 0; start < 2 * ROW_COUNT; start += STANDARD_VECTOR_SIZE) {
				const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, 2 * ROW_COUNT - start);
				{
					auto writer = FlatVector::Writer<row_t>(ids, count);
					for (idx_t i = 0; i < count; i++) {
						const auto position = (start + i + thread_idx * 1000) * stride % (2 * ROW_COUNT);
						const auto local = position >= ROW_COUNT;
						const auto row_id = NumericCast<row_t>(local ? position - ROW_COUNT : position);
						writer.WriteValue(local ? MAX_ROW_ID + row_id : row_id);
					}
				}
				const auto new_count = set.Register(ids, count, sel);
				auto values = ids.Values<row_t>();
				for (idx_t i = 0; i < new_count; i++) {
					selected[thread_idx].push_back(values[sel.get_index(i)].GetValue());
				}
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}

	vector<idx_t> times_selected(2 * ROW_COUNT, 0);
	idx_t total = 0;
	for (auto &row_ids : selected) {
		for (auto row_id : row_ids) {
			const auto local = row_id >= MAX_ROW_ID;
			const auto position = NumericCast<idx_t>(local ? row_id - MAX_ROW_ID : row_id);
			times_selected[local ? position + ROW_COUNT : position]++;
			total++;
		}
	}
	REQUIRE(total == 2 * ROW_COUNT);
	REQUIRE(std::all_of(times_selected.begin(), times_selected.end(), [](idx_t times) { return times == 1; }));
}
#endif
