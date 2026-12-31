#include "duckdb/execution/operator/csv_scanner/sniffer/csv_sniffer.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_casting.hpp"
#include "duckdb/main/database.hpp"

namespace duckdb {
bool CSVSniffer::TryCastVector(Vector &parse_chunk_col, idx_t size, const LogicalType &sql_type) const {
	auto &sniffing_state_machine = best_candidate->GetStateMachine();
	// try vector-cast from string to sql_type
	Vector dummy_result(sql_type, size);
	if (!sniffing_state_machine.dialect_options.date_format[LogicalTypeId::DATE].GetValue().Empty() &&
	    sql_type.id() == LogicalTypeId::DATE) {
		// use the date format to cast the chunk
		string error_message;
		CastParameters parameters(false, &error_message);
		idx_t line_error;
		return CSVCast::TryCastDateVector(sniffing_state_machine.dialect_options.date_format, parse_chunk_col,
		                                  dummy_result, size, parameters, line_error);
	}
	if (!sniffing_state_machine.dialect_options.date_format[LogicalTypeId::TIMESTAMP].GetValue().Empty() &&
	    sql_type.id() == LogicalTypeId::TIMESTAMP) {
		// use the timestamp format to cast the chunk
		string error_message;
		CastParameters parameters(false, &error_message);
		return CSVCast::TryCastTimestampVector(sniffing_state_machine.dialect_options.date_format, parse_chunk_col,
		                                       dummy_result, size, parameters);
	}
	if ((sql_type.id() == LogicalTypeId::DOUBLE || sql_type.id() == LogicalTypeId::FLOAT) &&
	    options.decimal_separator == ",") {
		string error_message;
		CastParameters parameters(false, &error_message);
		idx_t line_error;
		return CSVCast::TryCastFloatingVectorCommaSeparated(options, parse_chunk_col, dummy_result, size, parameters,
		                                                    sql_type, line_error);
	}
	if (sql_type.id() == LogicalTypeId::DECIMAL && options.decimal_separator == ",") {
		string error_message;
		CastParameters parameters(false, &error_message);
		idx_t line_error;
		return CSVCast::TryCastDecimalVectorCommaSeparated(options, parse_chunk_col, dummy_result, size, parameters,
		                                                   sql_type, line_error);
	}
	if (sql_type.id() == LogicalTypeId::BIGNUM) {
		auto vector_data = FlatVector::GetData<string_t>(parse_chunk_col);
		auto &validity = FlatVector::ValidityMutable(parse_chunk_col);
		string strip_thousands;
		for (idx_t row_idx = 0; row_idx < size; row_idx++) {
			if (validity.RowIsValid(row_idx)) {
				auto value_ptr = vector_data[row_idx].GetData();
				auto value_size = vector_data[row_idx].GetSize();
				if (sniffing_state_machine.options.thousands_separator != '\0') {
					strip_thousands = BaseScanner::RemoveSeparator(value_ptr, value_size,
					                                               sniffing_state_machine.options.thousands_separator);
					value_ptr = strip_thousands.c_str();
					value_size = strip_thousands.size();
				}
				if (!CSVSniffer::CanYouCastBignum(value_ptr, value_size)) {
					return false;
				}
			}
		}
		return true;
	}
	// target type is not varchar: perform a cast
	string error_message;
	return VectorOperations::TryCast(buffer_manager->context, parse_chunk_col, dummy_result, size, &error_message,
	                                 true);
}

void CSVSniffer::RefineColumnTypes(Vector &parse_chunk_col, const idx_t size,
                                   vector<LogicalType> &col_type_candidates) const {
	bool is_bool_type = col_type_candidates.back() == LogicalType::BOOLEAN;
	while (col_type_candidates.size() > 1) {
		const auto &sql_type = col_type_candidates.back();
		if (TryCastVector(parse_chunk_col, size, sql_type)) {
			break;
		}
		if (col_type_candidates.back() == LogicalType::BOOLEAN && is_bool_type) {
			// If we thought this was a boolean value (i.e., T,F, True, False) and it is not, we
			// immediately pop to varchar.
			while (col_type_candidates.back() != LogicalType::VARCHAR) {
				col_type_candidates.pop_back();
			}
			break;
		}
		col_type_candidates.pop_back();
	}
}

void CSVSniffer::RefineReadColumns(DataChunk &parse_chunk) {
	for (auto &read : format_moves.read_columns) {
		const LogicalType type(read.first);
		for (auto column = read.second.begin(); column != read.second.end();) {
			auto &candidates = best_sql_types_candidates_per_column_idx[*column];
			const bool has_type = std::find(candidates.begin(), candidates.end(), type) != candidates.end();
			// The refinement has read a column of the type with the format already
			const bool is_read = has_type && (candidates.back() == type ||
			                                  TryCastVector(parse_chunk.data[*column], parse_chunk.size(), type));
			column = is_read ? std::next(column) : read.second.erase(column);
		}
	}
}

void CSVSniffer::SwapFormatMoves() {
	auto &sniffing_state_machine = best_candidate->GetStateMachine();
	for (auto &previous : format_moves.previous_formats) {
		const auto format =
		    sniffing_state_machine.dialect_options.date_format[previous.first].GetValue().format_specifier;
		SetDateFormat(sniffing_state_machine, previous.second, previous.first);
		previous.second = format;
	}
}

void CSVSniffer::ConfirmFormatMoves() {
	if (format_moves.previous_formats.empty()) {
		return;
	}
	auto &dialect_options = best_candidate->GetStateMachine().dialect_options;
	auto &sql_types_candidates = best_sql_types_candidates_per_column_idx;
	// A column of a moved type has to be one that the new format reads in every chunk of the sample
	bool confirmed = true;
	set<LogicalTypeId> gained_types;
	for (auto &previous : format_moves.previous_candidates) {
		auto &sql_type = sql_types_candidates[previous.first].back();
		const bool keeps_type = sql_type == previous.second.back();
		const auto is_read_as = [&](const LogicalTypeId type_id) {
			const auto read_columns = format_moves.read_columns.find(type_id);
			return read_columns != format_moves.read_columns.end() && read_columns->second.count(previous.first) > 0;
		};
		const auto given_type = given_types.format_types.find(previous.first);
		if (given_type != given_types.format_types.end()) {
			// The scan reads the column as the given type, so the new format of another type is not for it
			confirmed = confirmed && (format_moves.previous_formats.count(given_type->second) == 0 ||
			                          is_read_as(given_type->second));
			continue;
		}
		if (keeps_type && format_moves.previous_formats.count(sql_type.id()) == 0) {
			continue;
		}
		confirmed = confirmed && is_read_as(sql_type.id()) &&
		            (keeps_type || CanTurnInto(sql_type.id(), previous.second.back()));
		if (!keeps_type) {
			gained_types.insert(sql_type.id());
		}
	}
	// Each move has to gain such a column
	confirmed = confirmed && gained_types.size() == format_moves.previous_formats.size();
	// A scan that casts timestamps with a time zone itself reads them with the timestamp format, which no chunk tried
	const bool icu_loaded = buffer_manager->context.db->ExtensionIsLoaded("icu");
	if (StringValueScanner::CanDirectlyCast(LogicalType::TIMESTAMP_TZ, icu_loaded) &&
	    format_moves.previous_formats.count(LogicalTypeId::TIMESTAMP) > 0) {
		for (auto &candidates : sql_types_candidates) {
			confirmed = confirmed && candidates.second.back().id() != LogicalTypeId::TIMESTAMP_TZ;
		}
	}
	auto previous_types_candidates = sql_types_candidates;
	for (auto &previous : format_moves.previous_candidates) {
		previous_types_candidates[previous.first] = previous.second;
	}
	// It must not turn the first row into a header, and into a row of data only when that has a date
	const bool types_decide_header = !set_columns.IsSet() && !options.dialect_options.header.IsSetByUser() &&
	                                 !best_header_row.empty() && best_header_row.size() <= sql_types_candidates.size();
	if (confirmed && types_decide_header) {
		const bool is_header =
		    FirstRowIsHeader(buffer_manager->context, best_header_row, dialect_options, sql_types_candidates, options);
		const bool has_date = FirstRowHasDate(best_header_row);
		SwapFormatMoves();
		confirmed = (!is_header && has_date && !given_types.has_header) ||
		            is_header == FirstRowIsHeader(buffer_manager->context, best_header_row, dialect_options,
		                                          previous_types_candidates, options);
		SwapFormatMoves();
	}
	if (!confirmed) {
		SwapFormatMoves();
		sql_types_candidates = std::move(previous_types_candidates);
	}
	format_moves = FormatMoves();
}

void CSVSniffer::RefineTypes() {
	auto &sniffing_state_machine = best_candidate->GetStateMachine();
	// if data types were provided, exit here if the number of columns does not match
	detected_types.assign(sniffing_state_machine.dialect_options.num_cols, LogicalType::VARCHAR);
	if (sniffing_state_machine.options.all_varchar) {
		// return all types varchar
		return;
	}
	for (idx_t i = 1; i < sniffing_state_machine.options.sample_size_chunks; i++) {
		bool finished_file = best_candidate->FinishedFile();
		if (finished_file) {
			// we finished the file: stop
			ConfirmFormatMoves();
			// set sql types
			detected_types.clear();
			for (idx_t column_idx = 0; column_idx < best_sql_types_candidates_per_column_idx.size(); column_idx++) {
				LogicalType d_type = best_sql_types_candidates_per_column_idx[column_idx].back();
				detected_types.push_back(d_type);
			}
			return;
		}
		auto &parse_chunk = best_candidate->ParseChunk().ToChunk();

		for (idx_t col = 0; col < parse_chunk.ColumnCount(); col++) {
			RefineColumnTypes(parse_chunk.data[col], parse_chunk.size(), best_sql_types_candidates_per_column_idx[col]);
		}
		// A column that takes a moved type in a later chunk has to be read with the new format in this one as well
		RefineReadColumns(parse_chunk);
		// The columns of a format move are also followed with the format that it replaced
		SwapFormatMoves();
		for (auto &previous : format_moves.previous_candidates) {
			RefineColumnTypes(parse_chunk.data[previous.first], parse_chunk.size(), previous.second);
		}
		SwapFormatMoves();
		// reset parse chunk for the next iteration
		parse_chunk.Reset();
	}
	ConfirmFormatMoves();
	detected_types.clear();
	// set sql types
	for (idx_t column_idx = 0; column_idx < best_sql_types_candidates_per_column_idx.size(); column_idx++) {
		LogicalType d_type = best_sql_types_candidates_per_column_idx[column_idx].back();
		if (best_sql_types_candidates_per_column_idx[column_idx].size() ==
		        best_candidate->GetStateMachine().options.auto_type_candidates.size() &&
		    default_null_to_varchar && !best_candidate->FinishedFile()) {
			// We only default SQLNull to Varchar if we haven't finished the file yet.
			d_type = LogicalType::VARCHAR;
		}
		detected_types.push_back(d_type);
	}
}
} // namespace duckdb
