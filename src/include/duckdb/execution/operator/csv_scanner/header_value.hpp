//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/header_value.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/string_type.hpp"

namespace duckdb {
struct HeaderValue {
	HeaderValue() : is_null(true) {
	}
	explicit HeaderValue(const string_t value_p) {
		value = value_p.GetString();
	}
	bool IsNull() {
		return is_null;
	}
	bool is_null = false;
	//! Whether it is one of the dates of a column that is text because no format reads them all
	bool is_date = false;
	//! Whether its column has a type that the user gave and that the detection did not find, it then counts as text
	bool has_added_type = false;
	string value;
};
} // namespace duckdb
