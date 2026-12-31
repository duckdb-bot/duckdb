#include "duckdb/execution/operator/csv_scanner/sniffer/csv_sniffer.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_casting.hpp"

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
			vector<LogicalType> &col_type_candidates = best_sql_types_candidates_per_column_idx[col];
			const auto previous_type = col_type_candidates.back();
			auto &value = column_values[col];
			while (col_type_candidates.size() > 1) {
				const auto &sql_type = col_type_candidates.back();
				if (TryCastVector(parse_chunk.data[col], parse_chunk.size(), sql_type)) {
					if (!ReadsValuesOf(buffer_manager->context, options, sniffing_state_machine.dialect_options,
					                   sql_type, previous_type, value)) {
						// The type does not read the chunks before this one, which are gone, so the column is text
						col_type_candidates = {LogicalType::VARCHAR};
					}
					break;
				}
				col_type_candidates.pop_back();
			}
			value = FindValue(parse_chunk.data[col], 0, parse_chunk.size(), value);
		}
		// reset parse chunk for the next iteration
		parse_chunk.Reset();
	}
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

//! Whether a value is a word such as infinity, dates and timestamps read these words with every format
static bool IsDateWord(const string_t &value) {
	date_t date;
	idx_t pos;
	bool special;
	return Date::TryConvertDate(value.GetData(), value.GetSize(), pos, date, special) == DateCastResult::SUCCESS &&
	       special;
}

string CSVSniffer::FindValue(const Vector &column, const idx_t begin, const idx_t end, string value) {
	const auto values = column.Values<string_t>();
	for (idx_t row_idx = begin; row_idx < end && (value.empty() || IsDateWord(value)); row_idx++) {
		const auto entry = values[row_idx];
		if (!entry.IsValid()) {
			continue;
		}
		// Numbers read infinity but not epoch, so epoch is the word to keep
		const auto &next_value = entry.GetValue();
		if (value.empty() || !IsDateWord(next_value) || StringUtil::CIEquals(next_value.GetString(), "epoch")) {
			value = next_value.GetString();
		}
	}
	return value;
}

static bool IsNumberType(const LogicalType &type) {
	return type.IsNumeric() || type.id() == LogicalTypeId::BIGNUM;
}

//! Reads a text like a column of a date or timestamp type, with the format of the type or with the cast
static bool TryReadTimestamp(const DialectOptions &options, const LogicalTypeId type_id, const string &text,
                             timestamp_t &result) {
	const auto entry = options.date_format.find(type_id);
	if (entry != options.date_format.end() && !entry->second.GetValue().Empty()) {
		return entry->second.GetValue().TryParseTimestamp(text.c_str(), text.size(), result);
	}
	return Timestamp::TryConvertTimestamp(text.c_str(), text.size(), result, false) == TimestampCastResult::SUCCESS;
}

bool CSVSniffer::ReadsValuesOf(ClientContext &context, const CSVReaderOptions &options,
                               const DialectOptions &dialect_options, const LogicalType &type,
                               const LogicalType &previous_type, const string &value) {
	if (type == previous_type || type.id() == LogicalTypeId::VARCHAR || previous_type.id() == LogicalTypeId::SQLNULL) {
		return true;
	}
	if (IsNumberType(previous_type)) {
		return IsNumberType(type);
	}
	if (previous_type.id() != LogicalTypeId::DATE && previous_type.id() != LogicalTypeId::TIMESTAMP) {
		return false;
	}
	if (IsNumberType(type)) {
		// Dates can be written with digits only, and infinity is a number too
		return CanYouCastIt(context, value, type, dialect_options, false, options.decimal_separator[0],
		                    options.thousands_separator);
	}
	if (IsDateWord(value)) {
		return true;
	}
	string format = "%Y-%m-%d";
	const auto entry = dialect_options.date_format.find(previous_type.id());
	if (entry != dialect_options.date_format.end() && !entry->second.GetValue().Empty()) {
		// A timestamp has no name of a time zone to write
		format = StringUtil::Replace(entry->second.GetValue().format_specifier, "%Z", "UTC");
	}
	// Every part of this example shows when the two types take it for another one
	const auto example = Timestamp::FromDatetime(Date::FromDate(1999, 2, 3), Time::FromTime(16, 5, 6));
	const auto text = StrfTimeFormat::Format(example, format);
	timestamp_t previous_value;
	timestamp_t new_value;
	return TryReadTimestamp(dialect_options, previous_type.id(), text, previous_value) &&
	       TryReadTimestamp(dialect_options, type.id(), text, new_value) && new_value == previous_value;
}

} // namespace duckdb
