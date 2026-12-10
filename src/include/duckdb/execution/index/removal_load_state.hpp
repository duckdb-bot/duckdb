//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/index/removal_load_state.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/unordered_set.hpp"

namespace duckdb {
class BoundIndex;

//! What the pass that loads index data before a commit has read already, so that the chunks of its deletes do not
//! read it again
struct RemovalLoadState {
	//! The leaves of the deprecated layout whose chains were read, by index
	reference_map_t<const BoundIndex, unordered_set<idx_t>> loaded_leaves;
};

} // namespace duckdb
