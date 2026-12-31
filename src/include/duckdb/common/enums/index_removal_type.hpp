//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/enums/index_removal_type.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

namespace duckdb {

enum class IndexRemovalType {
	//! Remove from main index, insert into deleted_rows_in_use
	MAIN_INDEX,
	//! Remove from main index only
	MAIN_INDEX_ONLY,
	//! Revert MAIN_INDEX, i.e. append to main index and remove from deleted_rows_in_use
	REVERT_MAIN_INDEX,
	//! Revert MAIN_INDEX_ONLY, i.e. append to main index
	REVERT_MAIN_INDEX_ONLY,
	//! Remove from deleted_rows_in_use
	DELETED_ROWS_IN_USE
};

//! How the part of an index that is on disk and not in memory is measured
enum class NotLoadedMeasure {
	//! By the size of all buffers of the index, an upper bound that needs no look at the buffers
	ALL_BUFFERS,
	//! By the size of the buffers that are not in memory, which looks at every buffer
	NOT_LOADED_BUFFERS
};

} // namespace duckdb
