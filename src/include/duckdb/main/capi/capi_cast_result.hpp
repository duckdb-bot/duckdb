//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/main/capi/capi_cast_result.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types/vector.hpp"

namespace duckdb {
class Context;

//! The result vector that a cast callback of the C APIs writes in a try cast. A callback can report an error before
//! it wrote every row, so the rows start from a value instead of from whatever the buffer held
struct CAPICastResult {
	//! Sets `count` rows of a new vector to the zero value of its type. That is zero, an empty string or list, the
	//! first member of an ENUM or UNION, an empty point or a VARIANT holding 0 (which needs the context), recursively
	//! for nested types. A type without a listed zero value, such as a wide DECIMAL, GEOGRAPHY or an ENUM without
	//! members, gets NULL rows if `null_without_zero_value` is set, which requires a callback that marks the rows it
	//! writes valid. Otherwise such a type is left as it is, and so is a UNION, whose zero value needs NULL members.
	//! A TUPLE gets NULL rows with the flag and the zero values of its fields without it
	static void ZeroInitialize(optional_ptr<Context> context, Vector &vector, idx_t count,
	                           bool null_without_zero_value);
};

} // namespace duckdb
