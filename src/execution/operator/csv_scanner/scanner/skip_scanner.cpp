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
	quoted_new_line = false;
}

void SkipResult::QuotedNewLine(SkipResult &result) {
	result.quoted_new_line = true;
}

void SkipResult::SetQuoted(SkipResult &result, const idx_t quoted_position) {
	if (result.states.WasState(CSVState::ESCAPE)) {
		// A line break behind an escape character, or as the escape character, is inside the quoted value
		const auto escape = result.state_machine.state_machine_options.escape.GetValue();
		const auto escaped_byte = result.buffer_ptr[quoted_position];
		if (escape == '\n' || escape == '\r' || escaped_byte == '\n' || escaped_byte == '\r') {
			result.quoted_new_line = true;
		}
	}
	ScannerResult::SetQuoted(result, quoted_position);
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
	bool done = false;
	if (!result.cur_line_starts_as_comment) {
		done = result.AddRow(result, buffer_pos);
	}
	result.comment = false;
	result.cur_line_starts_as_comment = false;
	return done;
}

bool SkipResult::AddRow(SkipResult &result, const idx_t buffer_pos) {
	result.InternalAddRow();
	if (result.row_count >= result.rows_to_skip) {
		// We skipped enough rows
		return true;
	}
	return false;
}

void SkipResult::InvalidState(SkipResult &result) {
	// nop
}

bool SkipResult::EmptyLine(SkipResult &result, const idx_t buffer_pos) {
	return AddRow(result, buffer_pos);
}

SkipScanner::SkipScanner(shared_ptr<CSVBufferManager> buffer_manager, const shared_ptr<CSVStateMachine> &state_machine,
                         shared_ptr<CSVErrorHandler> error_handler, idx_t rows_to_skip)
    : BaseScanner(std::move(buffer_manager), state_machine, std::move(error_handler)),
      result(states, *state_machine, rows_to_skip) {
	result.buffer_ptr = buffer_handle_ptr;
}

SkipResult &SkipScanner::ParseChunk() {
	ParseChunkInternal(result);
	return result;
}

SkipResult &SkipScanner::GetResult() {
	return result;
}

void SkipScanner::Initialize() {
	states.Initialize();
}

bool SkipScanner::SkipInvalidLine() {
	if (!invalid_line) {
		if (!states.IsInvalid() || result.quoted_new_line || iterator.pos.buffer_pos == 0) {
			return false;
		}
		const auto invalid_byte = buffer_handle_ptr[iterator.pos.buffer_pos - 1];
		if (invalid_byte == '\n' || invalid_byte == '\r') {
			// a line break that the dialect does not take
			return false;
		}
		// The dialect cannot read a value of this line, the rest of the line is text up to its line break
		invalid_line = true;
	}
	while (iterator.pos.buffer_pos < cur_buffer_handle->actual_size) {
		const auto byte = buffer_handle_ptr[iterator.pos.buffer_pos];
		CSVStates next_states = states;
		state_machine->Transition(next_states, byte);
		if (next_states.IsCurrentNewRow()) {
			// the line break ends the row, the rows behind it are skipped as before
			invalid_line = false;
			Process(result);
			return true;
		}
		if (byte == '\n' || byte == '\r') {
			// a line break that the dialect does not take, the line is left as it is
			invalid_line = false;
			return false;
		}
		iterator.pos.buffer_pos++;
	}
	// the line goes on in the next buffer
	return false;
}

void SkipScanner::FinalizeChunkProcess() {
	// We continue skipping until we skipped enough rows, or we have nothing else to read.
	while (!FinishedFile() && result.row_count < result.rows_to_skip) {
		if (SkipInvalidLine()) {
			continue;
		}
		cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);
		if (cur_buffer_handle) {
			iterator.pos.buffer_pos = 0;
			buffer_handle_ptr = cur_buffer_handle->Ptr();
			result.buffer_ptr = buffer_handle_ptr;
			if (!invalid_line) {
				Process(result);
			}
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
