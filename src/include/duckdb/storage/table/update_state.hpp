//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/table/update_state.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/storage/storage_index.hpp"
#include "duckdb/storage/table/append_state.hpp"

namespace duckdb {
class TableCatalogEntry;

//! A generated column that is computed from an updated column
struct UpdatedGeneratedColumn {
	UpdatedGeneratedColumn(LogicalIndex index, unique_ptr<Expression> expression)
	    : index(index), expression(std::move(expression)) {
	}

	LogicalIndex index;
	//! The expression of the column, bound to the physical columns of the table
	unique_ptr<Expression> expression;
};

struct TableUpdateState {
	unique_ptr<ConstraintState> constraint_state;
	//! The generated columns to verify
	vector<UpdatedGeneratedColumn> generated_columns;
	//! The columns they are computed from that are not updated, which are fetched from the table
	vector<StorageIndex> fetch_columns;
	DataChunk fetch_chunk;
};

} // namespace duckdb
