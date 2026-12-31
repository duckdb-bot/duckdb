//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/concurrent_row_id_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class ClientContext;

//! A set of row ids that threads add to at the same time. Row ids are dense, so the set keeps a bitmap for every
//! range of row ids it has seen a row of, and the thread that sets the bit of a row id is its first. A thread takes
//! a lock only to create a bitmap, and for a row id beyond the rows the set expects.
class ConcurrentRowIdSet {
public:
	//! row_count and local_row_count are the rows of the table and of the local storage of the transaction. They only
	//! size the two directories, up to MAX_DIRECTORY_SIZE. A row id beyond them is accepted, at the cost of a lock.
	ConcurrentRowIdSet(ClientContext &context, idx_t row_count, idx_t local_row_count);

	//! Adds the first count row ids, which are valid and not negative, selects those that were not in the set in
	//! input order and returns their number. The selection has room for count rows.
	idx_t Register(const Vector &row_ids, idx_t count, SelectionVector &sel);

private:
	using bitmap_word_t = atomic<uint64_t>;
	//! The rows of one bitmap
	static constexpr idx_t SEGMENT_SHIFT = 17;
	static constexpr idx_t SEGMENT_ROWS = idx_t(1) << SEGMENT_SHIFT;
	static constexpr idx_t SEGMENT_WORDS = SEGMENT_ROWS / 64;
	//! The most ranges of row ids that a directory holds, whatever number of rows the set is created for
	static constexpr idx_t MAX_DIRECTORY_SIZE = idx_t(1) << 20;

	//! The bitmap of a range of row ids, created by the first thread that needs it
	bitmap_word_t *GetSegment(idx_t segment_index);
	bitmap_word_t *GetSegment(atomic<bitmap_word_t *> &entry);
	bitmap_word_t *CreateSegment();

private:
	Allocator &allocator;
	//! The bitmaps of the row ids of the table, and those of the row ids of the local storage of the transaction
	vector<atomic<bitmap_word_t *>> segments;
	vector<atomic<bitmap_word_t *>> local_segments;
	//! The range that holds the first row id of the local storage of a transaction
	idx_t local_segment_start;
	//! Guards the creation of a bitmap, and the bitmaps of the row ids beyond the expected rows
	mutex lock;
	unordered_map<idx_t, bitmap_word_t *> overflow_segments;
	vector<AllocatedData> owned_segments;
};

} // namespace duckdb
