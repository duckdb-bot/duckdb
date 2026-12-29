//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/mark_join_row_comparison.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/types/data_chunk.hpp"

namespace duckdb {

struct MarkJoinRowComparison {
	static void Compare(const Vector &left, const Vector &right, ExpressionType comparison_type, Vector &result);
	//! Compares the values of one join condition by ordinary equality, so the fields of a TUPLE are values
	static void CompareEquality(const Vector &left, idx_t left_row, idx_t left_count, const Vector &right,
	                            idx_t right_count, bool row_is_false[], bool row_is_unknown[]);
	//! Compares rows that one TUPLE condition holds field by field, where a NULL field is unknown
	static void CompareRowEquality(const Vector &left, idx_t left_row, idx_t left_count, const Vector &right,
	                               idx_t right_count, bool row_is_false[], bool row_is_unknown[]);
};

} // namespace duckdb
