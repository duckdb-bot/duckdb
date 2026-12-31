#include "duckdb/execution/operator/csv_scanner/column_count_scanner.hpp"

namespace duckdb {

ColumnCountResult::ColumnCountResult(CSVStates &states, CSVStateMachine &state_machine, idx_t result_size,
                                     CSVErrorHandler &error_handler)
    : ScannerResult(states, state_machine, result_size), error_handler(error_handler) {
	column_counts.resize(result_size);
}

string ColumnCountResult::GetText(const LinePosition &begin, const idx_t end) const {
	string text;
	for (auto &entry : buffer_handles) {
		if (entry.first < begin.buffer_idx) {
			continue;
		}
		auto &buffer = *entry.second;
		const idx_t first = entry.first == begin.buffer_idx ? begin.buffer_pos : 0;
		// the position is the maximum at the end of the file
		const idx_t last = entry.first == cur_buffer_idx ? MinValue(end, buffer.actual_size) : buffer.actual_size;
		text.append(buffer.Ptr() + first, last - first);
	}
	return text;
}

bool ColumnCountResult::IsNullString(const idx_t end, const idx_t delimiter_size) const {
	auto &options = state_machine.options;
	const char quote = state_machine.state_machine_options.quote.GetValue();
	const string text = GetText(value_start, end);
	idx_t first = 0;
	idx_t last = text.size() - delimiter_size;
	const idx_t open_quote = MinValue<idx_t>(text.find_first_not_of(' '), last);
	if (quote != '\0' && open_quote < last && text[open_quote] == quote) {
		// the scan reads what is between the quotes, without the spaces around them
		while (text[last - 1] == ' ') {
			last--;
		}
		first = open_quote + 1;
		if (!options.allow_quoted_nulls || first == last || text[last - 1] != quote) {
			return false;
		}
		last--;
	}
	for (auto &null_str : options.null_str) {
		if (text.compare(first, last - first, null_str) == 0) {
			return true;
		}
	}
	return false;
}

void ColumnCountResult::CountValue(const idx_t end, const idx_t delimiter_size) {
	// the first value is never behind the last column
	if (current_column_count == 0 || !IsNullString(end, delimiter_size)) {
		columns_without_nulls = current_column_count + 1;
	}
}

void ColumnCountResult::AddValue(ColumnCountResult &result, idx_t buffer_pos) {
	if (result.count_as_scan) {
		result.CountValue(buffer_pos + 1, result.state_machine.state_machine_options.delimiter.GetValue().size());
		result.value_start = {result.cur_buffer_idx, buffer_pos + 1, result.current_buffer_size};
	}
	result.current_column_count++;
}

inline void ColumnCountResult::InternalAddRow() {
	const idx_t column_count = current_column_count + 1;
	column_counts[result_position].number_of_columns = column_count;
	column_counts[result_position].columns_without_nulls = columns_without_nulls;
	column_counts[result_position].empty_lines = empty_lines;
	rows_per_column_count[column_count]++;
	current_column_count = 0;
	columns_without_nulls = 0;
}

idx_t ColumnCountResult::GetMostFrequentColumnCount() const {
	if (rows_per_column_count.empty()) {
		return 1;
	}
	idx_t column_count = 0;
	idx_t current_max = 0;
	for (auto &rpc : rows_per_column_count) {
		if (rpc.second > current_max) {
			current_max = rpc.second;
			column_count = rpc.first;
		} else if (rpc.second == current_max) {
			// We pick the largest to untie
			if (rpc.first > column_count) {
				column_count = rpc.first;
			}
		}
	}
	return column_count;
}

idx_t ColumnCountResult::GetColumnCountWithoutExtra() const {
	auto &options = state_machine.options;
	if (options.null_padding.GetValue() && !rows_per_column_count.empty()) {
		// shorter rows are padded
		return rows_per_column_count.rbegin()->first;
	}
	const idx_t most_frequent = GetMostFrequentColumnCount();
	if (options.IgnoreExtraColumns() || options.ignore_errors.GetValue()) {
		// the extra values can be data, so a short row must not decide
		return most_frequent;
	}
	// the last rows that can be read with the same number of columns are the table, rows above them are notes
	idx_t num_cols = most_frequent;
	idx_t columns_with_values = 0;
	for (idx_t row = result_position; row > 0; row--) {
		auto &count = column_counts[row - 1];
		columns_with_values = MaxValue(columns_with_values, count.columns_without_nulls);
		if (columns_with_values > MinValue(num_cols, count.number_of_columns)) {
			break;
		}
		num_cols = MinValue(num_cols, count.number_of_columns);
	}
	return num_cols;
}

bool ColumnCountResult::DropExtraValues(const idx_t num_cols) {
	if (comment_columns >= num_cols) {
		// a row can be lost because the comment character is only a guess
		return false;
	}
	auto &options = state_machine.options;
	for (idx_t row = 0; row < result_position; row++) {
		auto &count = column_counts[row];
		if (count.number_of_columns <= num_cols) {
			continue;
		}
		if (count.columns_without_nulls <= num_cols || options.IgnoreExtraColumns()) {
			count.number_of_columns = num_cols;
		} else if (!options.ignore_errors.GetValue()) {
			return false;
		}
	}
	return true;
}

bool ColumnCountResult::AddRow(ColumnCountResult &result, idx_t buffer_pos) {
	const LinePosition cur_position(result.cur_buffer_idx, buffer_pos + 1, result.current_buffer_size);
	if (cur_position - result.last_position > result.state_machine.options.maximum_line_size.GetValue() &&
	    buffer_pos != NumericLimits<idx_t>::Maximum()) {
		LinesPerBoundary lines_per_batch;
		FullLinePosition current_line_position;
		current_line_position.begin = result.last_position;
		current_line_position.end = cur_position;
		bool mock = false;
		string csv_row = current_line_position.ReconstructCurrentLine(mock, result.buffer_handles, true);
		auto error = CSVError::LineSizeError(
		    result.state_machine.options, lines_per_batch, csv_row,
		    result.last_position.GetGlobalPosition(result.state_machine.options.buffer_size_option.GetValue(), false),
		    result.state_machine.options.file_path);
		result.error_handler.Error(error);
		result.error = true;
	}
	if (result.count_as_scan) {
		result.CountValue(buffer_pos, 0);
	}
	result.InternalAddRow();
	result.last_position = cur_position;
	if (!result.states.EmptyLastValue()) {
		idx_t col_count_idx = result.result_position;
		for (idx_t i = 0; i < result.result_position + 1; i++) {
			if (!result.column_counts[col_count_idx].last_value_always_empty) {
				break;
			}
			result.column_counts[col_count_idx--].last_value_always_empty = false;
		}
	}
	result.result_position++;
	if (result.result_position >= result.result_size) {
		// We sniffed enough rows
		return true;
	}
	return false;
}

void ColumnCountResult::SetComment(ColumnCountResult &result, idx_t buffer_pos) {
	if (!result.states.WasStandard() && !result.states.WasState(CSVState::DELIMITER) &&
	    !result.states.IsDelimiterBytes()) {
		result.cur_line_starts_as_comment = true;
	}
	result.comment = true;
}

bool ColumnCountResult::SkipComment(const idx_t buffer_pos) {
	if (!state_machine.options.dialect_options.state_machine_options.comment.IsSetByUser()) {
		// nobody gave the comment character, so the line can be a row with up to this number of columns
		const string line = GetText(last_position, buffer_pos);
		const string delimiter = state_machine.state_machine_options.delimiter.GetValue();
		idx_t columns = 1;
		for (idx_t pos = line.find(delimiter); pos != string::npos; pos = line.find(delimiter, pos + 1)) {
			columns++;
		}
		comment_columns = MaxValue(comment_columns, columns);
		// a guess must not read a long file of such lines to its end
		skipped_comments++;
		error = skipped_comments / result_size >= state_machine.options.sample_size_chunks;
	}
	last_position = {cur_buffer_idx, buffer_pos + 1, current_buffer_size};
	comment = false;
	cur_line_starts_as_comment = false;
	return error;
}

bool ColumnCountResult::UnsetComment(ColumnCountResult &result, idx_t buffer_pos) {
	if (result.count_as_scan) {
		if (result.cur_line_starts_as_comment) {
			return result.SkipComment(buffer_pos);
		}
		if (!result.state_machine.options.dialect_options.state_machine_options.comment.IsSetByUser()) {
			// nobody gave the comment character, so it can be a part of the value in front of it
			result.comment_columns = NumericLimits<idx_t>::Maximum();
		}
	}
	// If we are unsetting a comment, it means this row started with a comment char.
	// We add the row but tag it as a comment
	bool done = result.AddRow(result, buffer_pos);
	if (result.cur_line_starts_as_comment) {
		result.column_counts[result.result_position - 1].is_comment = true;
	} else {
		result.column_counts[result.result_position - 1].is_mid_comment = true;
	}
	result.comment = false;
	result.cur_line_starts_as_comment = false;
	return done;
}

void ColumnCountResult::InvalidState(ColumnCountResult &result) {
	result.result_position = 0;
	result.error = true;
}

bool ColumnCountResult::EmptyLine(ColumnCountResult &result, idx_t buffer_pos) {
	result.empty_lines++;
	// the next line starts behind the empty line, the empty lines before a row are not part of its size
	result.last_position = {result.cur_buffer_idx, buffer_pos + 1, result.current_buffer_size};
	return false;
}

void ColumnCountResult::QuotedNewLine(ColumnCountResult &result) {
	// nop
}

ColumnCountScanner::ColumnCountScanner(shared_ptr<CSVBufferManager> buffer_manager,
                                       const shared_ptr<CSVStateMachine> &state_machine,
                                       shared_ptr<CSVErrorHandler> error_handler_p, idx_t result_size_p,
                                       CSVIterator iterator)
    : BaseScanner(std::move(buffer_manager), state_machine, std::move(error_handler_p), true, nullptr, iterator),
      result(states, *state_machine, result_size_p, *error_handler), column_count(1), result_size(result_size_p) {
	sniffing = true;
	idx_t actual_size = 0;
	if (cur_buffer_handle) {
		actual_size = cur_buffer_handle->actual_size;
		result.buffer_handles[iterator.pos.buffer_idx] = cur_buffer_handle;
	}
	result.last_position = {iterator.pos.buffer_idx, iterator.pos.buffer_pos, actual_size};
	result.current_buffer_size = actual_size;
	result.cur_buffer_idx = iterator.pos.buffer_idx;
}

unique_ptr<StringValueScanner> ColumnCountScanner::UpgradeToStringValueScanner() {
	idx_t rows_to_skip = state_machine->dialect_options.skip_rows.GetValue();
	auto iterator = SkipCSVRows(buffer_manager, state_machine, rows_to_skip);
	if (iterator.done) {
		CSVIterator it {};
		return make_uniq<StringValueScanner>(0U, buffer_manager, state_machine, error_handler, nullptr, true, it,
		                                     result_size);
	}
	return make_uniq<StringValueScanner>(0U, buffer_manager, state_machine, error_handler, nullptr, true, iterator,
	                                     result_size);
}

ColumnCountResult &ColumnCountScanner::ParseChunk() {
	result.result_position = 0;
	column_count = 1;
	if (cur_buffer_handle) {
		result.current_buffer_size = cur_buffer_handle->actual_size;
	}
	ParseChunkInternal(result);
	return result;
}

ColumnCountResult &ColumnCountScanner::GetResult() {
	return result;
}

void ColumnCountScanner::Initialize() {
	states.Initialize();
}

void ColumnCountScanner::FinalizeChunkProcess() {
	if (result.result_position == result.result_size || result.error) {
		// We are done
		return;
	}
	// We run until we have a full chunk, or we are done scanning
	while (!FinishedFile() && result.result_position < result.result_size && !result.error) {
		if (iterator.pos.buffer_pos == cur_buffer_handle->actual_size) {
			// Move to next buffer
			cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);

			if (!cur_buffer_handle) {
				buffer_handle_ptr = nullptr;
				const auto &user_options = state_machine->options.dialect_options.state_machine_options;
				// a quote the user set and reads as a value when it never closes is no sign of a wrong dialect
				const bool open_quote_is_value = user_options.UnterminatedAsValue() && user_options.quote.IsSetByUser();
				const bool in_quotes = result.count_as_scan ? result.FileEndsInsideQuotes()
				                                            : states.IsQuotedCurrent() && !states.IsUnquoted();
				if (in_quotes && !state_machine->state_machine_options.LineRecords() && !open_quote_is_value) {
					// the file ended inside a quote that never closed, which only line records accept as a NULL field
					result.error = true;
					return;
				}
				if (states.EmptyLine() || states.NewRow() || states.IsCurrentNewRow() || states.IsNotSet()) {
					return;
				}
				// This means we reached the end of the file, we must add a last line if there is any to be added
				if (result.comment) {
					// If it's a comment we add the last line via unset comment
					result.UnsetComment(result, NumericLimits<idx_t>::Maximum());
				} else {
					// OW, we do a regular AddRow
					result.AddRow(result, NumericLimits<idx_t>::Maximum());
				}
				return;
			} else {
				result.buffer_handles[iterator.pos.buffer_idx] = cur_buffer_handle;
				result.cur_buffer_idx = iterator.pos.buffer_idx;
				result.current_buffer_size = cur_buffer_handle->actual_size;
				// Do a quick check that the line is still sane
				const LinePosition cur_position(result.cur_buffer_idx, 0, result.current_buffer_size);
				LinesPerBoundary lines_per_batch;
				if (cur_position - result.last_position > result.state_machine.options.maximum_line_size.GetValue()) {
					FullLinePosition current_line_position;
					current_line_position.begin = result.last_position;
					current_line_position.end = cur_position;
					bool mock = false;
					string csv_row = current_line_position.ReconstructCurrentLine(mock, result.buffer_handles, true);
					auto error =
					    CSVError::LineSizeError(result.state_machine.options, lines_per_batch, csv_row,
					                            result.last_position.GetGlobalPosition(
					                                result.state_machine.options.buffer_size_option.GetValue(), false),
					                            result.state_machine.options.file_path);
					error_handler->Error(error);
					result.error = true;
					return;
				}
			}
			if (result.buffer_handles.size() > 2) {
				// pop lowest value
				result.buffer_handles.erase(result.buffer_handles.begin());
			}
			iterator.pos.buffer_pos = 0;
			buffer_handle_ptr = cur_buffer_handle->Ptr();
		}
		Process(result);
	}
}
} // namespace duckdb
