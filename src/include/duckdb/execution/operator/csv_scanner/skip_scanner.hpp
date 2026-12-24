//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/skip_scanner.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/operator/csv_scanner/csv_buffer_manager.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_state_machine.hpp"
#include "duckdb/execution/operator/csv_scanner/scanner_boundary.hpp"
#include "duckdb/execution/operator/csv_scanner/string_value_scanner.hpp"
#include "duckdb/execution/operator/csv_scanner/base_scanner.hpp"

namespace duckdb {

class SkipResult : public ScannerResult {
public:
	static constexpr bool BLOCK_SCAN = false;

	SkipResult(CSVStates &states, CSVStateMachine &state_machine, idx_t rows_to_skip);

	idx_t row_count = 0;
	idx_t rows_to_skip;
	//! The lines that were read from the last start on. A comment line is a line and not a row
	idx_t line_count = 0;
	//! The scanner stops behind this many lines. Set when it goes back to the start of a row
	optional_idx lines_to_read;
	//! The count of lines in front of a row that the dialect cannot read
	optional_idx unreadable_line;

	//! Adds a Value to the result
	static inline void AddValue(SkipResult &result, const idx_t buffer_pos);
	//! Adds a Row to the result
	static inline bool AddRow(SkipResult &result, const idx_t buffer_pos);
	//! Behavior when hitting an invalid state
	static inline void InvalidState(SkipResult &result);
	//! Handles EmptyLine states
	static inline bool EmptyLine(SkipResult &result, const idx_t buffer_pos);
	//! Handles QuotedNewline State
	static inline void QuotedNewLine(SkipResult &result);
	//! Code to set comment
	static inline void SetComment(SkipResult &result, idx_t buffer_pos);
	//! Code to unset comment
	static inline bool UnsetComment(SkipResult &result, idx_t buffer_pos);
	//! Internal code to add a row
	inline void InternalAddRow();
	//! Counts a line, returns whether the scanner stops behind it
	inline bool AddLine();
	//! Whether the scanner stops reading
	bool Done() const;
};

//! A position from which the skip scanner reads lines with the dialect
struct SkipScannerStart {
	CSVIterator iterator;
	CSVState state = CSVState::NOT_SET;
	//! The rows and the lines of the scanner that are in front of the position
	idx_t row_count = 0;
	idx_t lines_read = 0;
};

//! Scanner used to skip lines in a CSV File
class SkipScanner : public BaseScanner {
public:
	SkipScanner(shared_ptr<CSVBufferManager> buffer_manager, const shared_ptr<CSVStateMachine> &state_machine,
	            shared_ptr<CSVErrorHandler> error_handler, idx_t rows_to_skip);

	SkipResult &ParseChunk() override;

	SkipResult &GetResult() override;

private:
	void Initialize() override;

	void FinalizeChunkProcess() override;

	//! Moves the scanner to the start position
	void GoToStart();
	//! Ends the scan at a row that is neither read nor passed over, the rows behind it are not known
	void LeaveRowUnread();
	//! Passes over a row that the dialect cannot read as one line of text. Returns whether the scanner reads on
	bool PassUnreadableRow();

	SkipResult result;
	//! Where the scanner started, or the end of the last line that was passed over as text
	SkipScannerStart start;
};

} // namespace duckdb
