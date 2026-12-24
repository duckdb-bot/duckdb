//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/sniffer/sniff_result.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/operator/csv_scanner/csv_state_machine.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

//! Struct to store the result of the Sniffer
struct SnifferResult {
	SnifferResult(vector<LogicalType> return_types_p, vector<Identifier> names_p)
	    : return_types(std::move(return_types_p)), names(std::move(names_p)) {
	}
	//! Return Types that were detected
	vector<LogicalType> return_types;
	//! Column Names that were detected
	vector<Identifier> names;
	//! Number of columns that only VARCHAR was detected for, even if the user gave them another type
	idx_t varchar_columns = 0;

	//! If the sniffer prefers these columns to those of another delimiter
	bool HasBetterColumns(const SnifferResult &other) const {
		if (return_types.size() != other.return_types.size()) {
			return return_types.size() > other.return_types.size();
		}
		return varchar_columns < other.varchar_columns;
	}
};

struct AdaptiveSnifferResult : SnifferResult {
	AdaptiveSnifferResult(vector<LogicalType> return_types_p, vector<Identifier> names_p, bool more_than_one_row_p)
	    : SnifferResult(std::move(return_types_p), std::move(names_p)), more_than_one_row(more_than_one_row_p) {
	}
	bool more_than_one_row;
	//! If the file has comment lines, which the minimal sniffer counts as rows
	bool has_comments = false;
	SnifferResult ToSnifferResult() {
		return {return_types, names};
	}
};
} // namespace duckdb
