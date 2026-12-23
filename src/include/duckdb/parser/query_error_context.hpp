//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/query_error_context.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/query_location.hpp"

namespace duckdb {
class ParsedExpression;

//! Where the text of a statement comes from. A QueryLocation counts from the start of the parsed input.
struct QuerySource {
	//! The bytes of the input before the text
	idx_t offset = 0;
	//! The line breaks of the input before the text
	idx_t line_breaks = 0;
	//! The text itself, if the query of the statement is generated
	string text;

	//! Move to the start of a later statement in the same input
	void MoveTo(const string &input, idx_t new_offset);
};

class QueryErrorContext {
public:
	QueryErrorContext(const ParsedExpression &expr); // NOLINT: allow implicit conversion from expression
	explicit QueryErrorContext(QueryLocation query_location_p = QueryLocation()) : query_location(query_location_p) {
	}

	//! The source location in which the error should be thrown
	QueryLocation query_location;

public:
	static string Format(const string &query, const string &error_message, optional_idx error_loc,
	                     idx_t error_length = 0, bool add_line_indicator = true,
	                     const QuerySource &query_source = QuerySource());
};

} // namespace duckdb
