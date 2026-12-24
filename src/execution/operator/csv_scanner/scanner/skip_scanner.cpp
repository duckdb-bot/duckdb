#include "duckdb/execution/operator/csv_scanner/skip_scanner.hpp"
#include "duckdb/execution/operator/csv_scanner/column_count_scanner.hpp"

namespace duckdb {

SkipResult::SkipResult(CSVStates &states, CSVStateMachine &state_machine, idx_t rows_to_skip_p)
    : ScannerResult(states, state_machine, STANDARD_VECTOR_SIZE), rows_to_skip(rows_to_skip_p) {
}

void SkipResult::AddValue(SkipResult &result, const idx_t buffer_pos) {
	// nop
}

inline void SkipResult::InternalAddRow() {
	row_count++;
}

void SkipResult::QuotedNewLine(SkipResult &result) {
	// nop
}

void SkipResult::SetComment(SkipResult &result, idx_t buffer_pos) {
	// The rule of the sniffer, which counts the lines to skip: a comment behind a delimiter does not start the line
	if (!result.states.WasStandard() && !result.states.WasState(CSVState::DELIMITER) &&
	    !result.states.IsDelimiterBytes()) {
		result.cur_line_starts_as_comment = true;
	}
	result.comment = true;
}

bool SkipResult::UnsetComment(SkipResult &result, idx_t buffer_pos) {
	// If we are unsetting a comment, it means this row started with a comment char.
	bool done;
	if (!result.cur_line_starts_as_comment) {
		done = result.AddRow(result, buffer_pos);
	} else {
		done = result.AddLine();
	}
	result.comment = false;
	result.cur_line_starts_as_comment = false;
	return done;
}

bool SkipResult::AddRow(SkipResult &result, const idx_t buffer_pos) {
	result.InternalAddRow();
	const bool last_line = result.AddLine();
	if (result.row_count >= result.rows_to_skip) {
		// We skipped enough rows
		return true;
	}
	return last_line;
}

inline bool SkipResult::AddLine() {
	line_count++;
	return lines_to_read.IsValid() && line_count >= lines_to_read.GetIndex();
}

bool SkipResult::Done() const {
	if (unreadable_line.IsValid()) {
		return true;
	}
	if (lines_to_read.IsValid() && line_count >= lines_to_read.GetIndex()) {
		return true;
	}
	return row_count >= rows_to_skip;
}

void SkipResult::InvalidState(SkipResult &result) {
	// The dialect cannot read this row. The scanner stops, and passes over the row as a line of text
	result.unreadable_line = result.line_count;
}

bool SkipResult::EmptyLine(SkipResult &result, const idx_t buffer_pos) {
	return AddRow(result, buffer_pos);
}

SkipScanner::SkipScanner(shared_ptr<CSVBufferManager> buffer_manager, const shared_ptr<CSVStateMachine> &state_machine,
                         shared_ptr<CSVErrorHandler> error_handler, idx_t rows_to_skip)
    : BaseScanner(std::move(buffer_manager), state_machine, std::move(error_handler)),
      result(states, *state_machine, rows_to_skip) {
}

SkipResult &SkipScanner::ParseChunk() {
	ParseChunkInternal(result);
	while (PassUnreadableRow()) {
		ParseChunkInternal(result);
	}
	return result;
}

SkipResult &SkipScanner::GetResult() {
	return result;
}

void SkipScanner::Initialize() {
	states.Initialize();
}

void SkipScanner::GoToStart() {
	iterator = start.iterator;
	iterator.done = false;
	cur_buffer_handle = buffer_manager->GetBuffer(iterator.pos.buffer_idx);
	buffer_handle_ptr = cur_buffer_handle ? cur_buffer_handle->Ptr() : nullptr;
	states.Initialize(start.state);
	lines_read = start.lines_read;
	result.row_count = start.row_count;
	result.line_count = 0;
	result.unreadable_line = optional_idx();
}

void SkipScanner::LeaveRowUnread() {
	// The scanner ends as it does behind a row without an end: in an invalid state, behind the last buffer
	while (cur_buffer_handle) {
		cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);
	}
	states.Initialize(CSVState::INVALID);
	iterator.done = true;
}

bool SkipScanner::PassUnreadableRow() {
	auto &options = state_machine->state_machine_options;
	if (!result.unreadable_line.IsValid()) {
		// an escape that is the last byte of the file was read inside quotes as well
		const bool ends_inside_quotes =
		    states.IsQuotedCurrent() || states.IsState(CSVState::ESCAPE) || states.IsState(CSVState::ESCAPE_NO_FIELD);
		if (result.Done() || !ends_inside_quotes ||
		    options.unterminated_quote.GetValue() != CSVUnterminatedQuote::THROW) {
			return false;
		}
		// The file ends inside a quoted value, so the dialect finds no end of the row
		result.unreadable_line = result.line_count;
	}
	// The scanner goes back to the start of the row, behind the lines that the dialect reads in front of it
	const auto lines_in_front = result.unreadable_line.GetIndex();
	GoToStart();
	if (lines_in_front > 0) {
		result.lines_to_read = lines_in_front;
		ParseChunkInternal(result);
		result.lines_to_read = optional_idx();
		if (result.unreadable_line.IsValid() || result.line_count != lines_in_front) {
			// The start of the row was not found
			LeaveRowUnread();
			return false;
		}
	}
	// The row is one line of text, up to the first line break that the dialect takes behind text
	while (cur_buffer_handle) {
		while (iterator.pos.buffer_pos < cur_buffer_handle->actual_size) {
			const auto byte = buffer_handle_ptr[iterator.pos.buffer_pos];
			CSVStates text;
			text.Initialize(CSVState::STANDARD);
			state_machine->Transition(text, byte);
			if (text.IsCurrentNewRow()) {
				// The scanner reads on at the line break, which ends the row
				start.iterator = iterator;
				start.state = CSVState::STANDARD;
				start.row_count = result.row_count;
				start.lines_read = lines_read;
				GoToStart();
				return true;
			}
			if (byte == '\n' || byte == '\r') {
				// A line break that the dialect does not take
				LeaveRowUnread();
				return false;
			}
			iterator.pos.buffer_pos++;
		}
		cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);
		iterator.pos.buffer_pos = 0;
		buffer_handle_ptr = cur_buffer_handle ? cur_buffer_handle->Ptr() : nullptr;
	}
	// The row is the last line of the file
	iterator.done = true;
	return false;
}

void SkipScanner::FinalizeChunkProcess() {
	// We continue skipping until we skipped enough rows, or we have nothing else to read.
	while (!FinishedFile() && !result.Done()) {
		cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);
		if (cur_buffer_handle) {
			iterator.pos.buffer_pos = 0;
			buffer_handle_ptr = cur_buffer_handle->Ptr();
			Process(result);
		}
	}
	// Skip the LF of a CRLF pair, which the next buffer holds when the CR ended this one
	if (states.IsCarriageReturn() && cur_buffer_handle && iterator.pos.buffer_pos >= cur_buffer_handle->actual_size &&
	    !cur_buffer_handle->is_last_buffer) {
		cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);
		if (cur_buffer_handle) {
			iterator.pos.buffer_pos = 0;
			buffer_handle_ptr = cur_buffer_handle->Ptr();
		}
	}
	if (states.IsCarriageReturn() && cur_buffer_handle && iterator.pos.buffer_pos < cur_buffer_handle->actual_size &&
	    buffer_handle_ptr[iterator.pos.buffer_pos] == '\n') {
		iterator.pos.buffer_pos++;
	}
	iterator.done = FinishedFile();
}
} // namespace duckdb
