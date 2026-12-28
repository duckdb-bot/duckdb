#include "duckdb/execution/concurrent_row_id_set.hpp"

#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"

namespace duckdb {

ConcurrentRowIdSet::ConcurrentRowIdSet(ClientContext &context, idx_t row_count, idx_t local_row_count)
    : allocator(BufferAllocator::Get(context)),
      segments(MinValue<idx_t>(row_count / SEGMENT_ROWS + 1, MAX_DIRECTORY_SIZE)),
      local_segments(MinValue<idx_t>(local_row_count / SEGMENT_ROWS + 2, MAX_DIRECTORY_SIZE)),
      local_segment_start(NumericCast<idx_t>(MAX_ROW_ID) / SEGMENT_ROWS) {
	static_assert(sizeof(bitmap_word_t) == sizeof(uint64_t), "a bitmap word is one 64-bit integer");
}

ConcurrentRowIdSet::bitmap_word_t *ConcurrentRowIdSet::CreateSegment() {
	owned_segments.push_back(allocator.Allocate(SEGMENT_WORDS * sizeof(bitmap_word_t)));
	auto words = reinterpret_cast<bitmap_word_t *>(owned_segments.back().get());
	for (idx_t word_idx = 0; word_idx < SEGMENT_WORDS; word_idx++) {
		new (&words[word_idx]) bitmap_word_t(0);
	}
	return words;
}

ConcurrentRowIdSet::bitmap_word_t *ConcurrentRowIdSet::GetSegment(idx_t segment_index) {
	if (segment_index < segments.size()) {
		return GetSegment(segments[segment_index]);
	}
	if (segment_index >= local_segment_start && segment_index - local_segment_start < local_segments.size()) {
		return GetSegment(local_segments[segment_index - local_segment_start]);
	}
	// a row beyond the rows that the table and the local storage had when the set was created
	lock_guard<mutex> guard(lock);
	auto entry = overflow_segments.find(segment_index);
	if (entry != overflow_segments.end()) {
		return entry->second;
	}
	auto segment = CreateSegment();
	overflow_segments.emplace(segment_index, segment);
	return segment;
}

ConcurrentRowIdSet::bitmap_word_t *ConcurrentRowIdSet::GetSegment(atomic<bitmap_word_t *> &entry) {
	auto segment = entry.load(std::memory_order_acquire);
	if (!segment) {
		lock_guard<mutex> guard(lock);
		segment = entry.load(std::memory_order_relaxed);
		if (!segment) {
			segment = CreateSegment();
			entry.store(segment, std::memory_order_release);
		}
	}
	return segment;
}

idx_t ConcurrentRowIdSet::Register(const Vector &row_ids, idx_t count, SelectionVector &sel) {
	auto ids = row_ids.Values<row_t>();
	idx_t new_count = 0;
	idx_t current_index = DConstants::INVALID_INDEX;
	bitmap_word_t *segment = nullptr;
	idx_t i = 0;
	while (i < count) {
		// the row ids of a scan follow each other, so the rows that share a bitmap word are added in one step
		const auto word_index = NumericCast<idx_t>(ids[i].GetValue()) / 64;
		uint64_t run_mask = 0;
		idx_t run_end = i;
		for (; run_end < count; run_end++) {
			const auto row_id = NumericCast<idx_t>(ids[run_end].GetValue());
			if (row_id / 64 != word_index) {
				break;
			}
			run_mask |= uint64_t(1) << (row_id % 64);
		}
		const auto segment_index = word_index / SEGMENT_WORDS;
		if (segment_index != current_index) {
			segment = GetSegment(segment_index);
			current_index = segment_index;
		}
		// a bit is set once, by the thread whose row is the first of its row id
		auto seen = segment[word_index % SEGMENT_WORDS].fetch_or(run_mask, std::memory_order_relaxed);
		for (; i < run_end; i++) {
			const auto mask = uint64_t(1) << (NumericCast<idx_t>(ids[i].GetValue()) % 64);
			if ((seen & mask) == 0) {
				sel.set_index(new_count++, i);
				seen |= mask;
			}
		}
	}
	return new_count;
}

} // namespace duckdb
