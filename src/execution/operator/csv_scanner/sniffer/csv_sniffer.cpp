#include "duckdb/execution/operator/csv_scanner/sniffer/csv_sniffer.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/database.hpp"

namespace duckdb {

CSVSniffer::CSVSniffer(CSVReaderOptions &options_p, const MultiFileOptions &file_options,
                       shared_ptr<CSVBufferManager> buffer_manager_p, CSVStateMachineCache &state_machine_cache_p,
                       bool default_null_to_varchar_p)
    : state_machine_cache(state_machine_cache_p), options(options_p), file_options(file_options),
      buffer_manager(std::move(buffer_manager_p)), lines_sniffed(0),
      default_null_to_varchar(default_null_to_varchar_p) {
	// Initialize Format Candidates
	for (const auto &format_template : format_template_candidates) {
		auto &logical_type = format_template.first;
		best_format_candidates[logical_type].clear();
	}
	// Initialize max columns found to either 0, or however many were set
	max_columns_found = set_columns.Size();
	error_handler = make_shared_ptr<CSVErrorHandler>(options.ignore_errors.GetValue());
	detection_error_handler = make_shared_ptr<CSVErrorHandler>(true);
	if (options.columns_set) {
		set_columns = SetColumns(&options.sql_type_list, &options.name_list);
	}
}

template <class T>
void MatchAndReplace(CSVOption<T> &original, CSVOption<T> &sniffed, const string &name, string &error) {
	if (original.IsSetByUser()) {
		// We verify that the user input matches the sniffed value
		if (original != sniffed) {
			error += "CSV Sniffer: Sniffer detected value different than the user input for the " + name;
			error += " options \n Set: " + original.FormatValue() + ", Sniffed: " + sniffed.FormatValue() + "\n";
		}
	} else {
		// We replace the value of original with the sniffed value
		original.Set(sniffed.GetValue(), false);
	}
}

void MatchAndReplaceUserSetVariables(DialectOptions &original, DialectOptions &sniffed, string &error, bool found_date,
                                     bool found_timestamp) {
	MatchAndReplace(original.header, sniffed.header, "Header", error);
	if (sniffed.state_machine_options.new_line.GetValue() != NewLineIdentifier::NOT_SET) {
		// Is sniffed line is not set (e.g., single-line file) , we don't try to replace and match.
		MatchAndReplace(original.state_machine_options.new_line, sniffed.state_machine_options.new_line, "New Line",
		                error);
	}
	MatchAndReplace(original.skip_rows, sniffed.skip_rows, "Skip Rows", error);
	MatchAndReplace(original.state_machine_options.delimiter, sniffed.state_machine_options.delimiter, "Delimiter",
	                error);
	MatchAndReplace(original.state_machine_options.quote, sniffed.state_machine_options.quote, "Quote", error);
	MatchAndReplace(original.state_machine_options.escape, sniffed.state_machine_options.escape, "Escape", error);
	MatchAndReplace(original.state_machine_options.comment, sniffed.state_machine_options.comment, "Comment", error);
	if (found_date) {
		MatchAndReplace(original.date_format[LogicalTypeId::DATE], sniffed.date_format[LogicalTypeId::DATE],
		                "Date Format", error);
	}
	if (found_timestamp) {
		MatchAndReplace(original.date_format[LogicalTypeId::TIMESTAMP], sniffed.date_format[LogicalTypeId::TIMESTAMP],
		                "Timestamp Format", error);
	}
}
// Set the CSV Options in the reference
void CSVSniffer::SetResultOptions() const {
	bool found_date = false;
	bool found_timestamp = false;
	for (auto &type : detected_types) {
		if (type == LogicalType::DATE) {
			found_date = true;
		} else if (type == LogicalType::TIMESTAMP) {
			found_timestamp = true;
		}
	}
	MatchAndReplaceUserSetVariables(options.dialect_options, best_candidate->GetStateMachine().dialect_options,
	                                options.sniffer_user_mismatch_error, found_date, found_timestamp);
	options.dialect_options.num_cols = best_candidate->GetStateMachine().dialect_options.num_cols;
	options.dialect_options.rows_until_header = best_candidate->GetStateMachine().dialect_options.rows_until_header;
}

AdaptiveSnifferResult CSVSniffer::MinimalSniff() {
	if (set_columns.IsSet()) {
		// Nothing to see here
		return AdaptiveSnifferResult(*set_columns.types, *set_columns.names, true);
	}
	// Return Types detected
	vector<LogicalType> return_types;
	// Column Names detected
	buffer_manager->sniffing = true;
	constexpr idx_t result_size = STANDARD_VECTOR_SIZE;

	auto state_machine =
	    make_shared_ptr<CSVStateMachine>(options, options.dialect_options.state_machine_options, state_machine_cache);
	ColumnCountScanner count_scanner(buffer_manager, state_machine, error_handler, result_size);
	auto &sniffed_column_counts = count_scanner.ParseChunk();
	if (sniffed_column_counts.result_position == 0) {
		// The file is an empty file, we just return
		return {{}, {}, false};
	}

	state_machine->dialect_options.num_cols = sniffed_column_counts[0].number_of_columns;
	options.dialect_options.num_cols = sniffed_column_counts[0].number_of_columns;

	// First figure out the number of columns on this configuration
	auto scanner = count_scanner.UpgradeToStringValueScanner();
	scanner->error_handler->SetIgnoreErrors(true);
	// Parse chunk and read csv with info candidate
	auto &data_chunk = scanner->ParseChunk().ToChunk();
	idx_t start_row = 0;
	const bool should_skip_header =
	    !options.dialect_options.header.IsSetByUser() || options.dialect_options.header.GetValue();
	if (sniffed_column_counts.result_position > 1 && should_skip_header) {
		// Skip the potential header when detecting types
		start_row = 1;
	}

	// Gather Types
	for (idx_t i = 0; i < state_machine->dialect_options.num_cols; i++) {
		best_sql_types_candidates_per_column_idx[i] = state_machine->options.auto_type_candidates;
	}
	SniffTypes(data_chunk, *state_machine, best_sql_types_candidates_per_column_idx, start_row);

	// Possibly Gather Header
	vector<HeaderValue> potential_header;
	if (data_chunk.size() > 0) {
		for (idx_t col_idx = 0; col_idx < data_chunk.ColumnCount(); col_idx++) {
			auto &cur_vector = data_chunk.data[col_idx];
			const auto vector_data = FlatVector::GetData<string_t>(cur_vector);
			auto &validity = FlatVector::ValidityMutable(cur_vector);
			HeaderValue val;
			if (validity.RowIsValid(0)) {
				val = HeaderValue(vector_data[0]);
			}
			potential_header.emplace_back(val);
		}
	}

	auto names = DetectHeaderInternal(buffer_manager->context, potential_header, *state_machine, set_columns,
	                                  best_sql_types_candidates_per_column_idx, options, file_options, *error_handler);

	for (idx_t column_idx = 0; column_idx < best_sql_types_candidates_per_column_idx.size(); column_idx++) {
		LogicalType d_type = best_sql_types_candidates_per_column_idx[column_idx].back();
		if (best_sql_types_candidates_per_column_idx[column_idx].size() == options.auto_type_candidates.size()) {
			d_type = LogicalType::VARCHAR;
		}
		detected_types.push_back(d_type);
	}
	return {detected_types, names, sniffed_column_counts.result_position > 1};
}

//! Whether the scan reads a column of this type with the date or timestamp format of the given type
static bool ScanUsesFormat(const LogicalTypeId column_type, const LogicalTypeId format_type, const bool icu_loaded) {
	if (column_type == format_type) {
		return true;
	}
	// A timestamp with time zone that the scan converts itself is read as a timestamp
	return column_type == LogicalTypeId::TIMESTAMP_TZ && format_type == LogicalTypeId::TIMESTAMP &&
	       StringValueScanner::CanDirectlyCast(LogicalType::TIMESTAMP_TZ, icu_loaded);
}

//! Whether a format reads a DATE or TIMESTAMP value as strictly as the sniffer, for which a year has two digits at
//! least, and the number that the type stores for the value
static bool TryReadValue(const string_t &value, const LogicalTypeId type_id, const StrpTimeFormat &format,
                         int64_t &result) {
	StrpTimeFormat::ParseResult parse_result;
	if (!format.Parse(value, parse_result, true)) {
		return false;
	}
	if (type_id == LogicalTypeId::DATE) {
		date_t date;
		if (!parse_result.TryToDate(date)) {
			return false;
		}
		result = date.days;
		return true;
	}
	timestamp_t timestamp;
	if (!parse_result.TryToTimestamp(timestamp)) {
		return false;
	}
	result = timestamp.value;
	return true;
}

StrpTimeFormat CSVSniffer::FitScanFormat(const set<idx_t> &columns, const LogicalTypeId type_id,
                                         const StrpTimeFormat &scan_format) {
	// The years of the file can be shorter or longer than those of the scan
	StrpTimeFormat short_year_format;
	StrpTimeFormat full_year_format;
	StrTimeFormat::ParseFormatSpecifier(StringUtil::Replace(scan_format.format_specifier, "%Y", "%y"),
	                                    short_year_format);
	StrTimeFormat::ParseFormatSpecifier(StringUtil::Replace(scan_format.format_specifier, "%y", "%Y"),
	                                    full_year_format);
	bool short_year_fits = true;
	bool full_year_fits = true;
	bool has_short_year = false;
	auto state_machine =
	    make_shared_ptr<CSVStateMachine>(options, options.dialect_options.state_machine_options, state_machine_cache);
	state_machine->dialect_options.num_cols = options.dialect_options.num_cols;
	try {
		const auto sample_start = BaseScanner::SkipCSVRows(buffer_manager, state_machine, options.GetSkipRows());
		if (sample_start.done) {
			return StrpTimeFormat();
		}
		StringValueScanner scanner(0U, buffer_manager, state_machine, make_shared_ptr<CSVErrorHandler>(true), nullptr,
		                           true, sample_start, CSVReaderOptions::sniff_size);
		// The first row of the sample is the header when the file has one
		idx_t first_value = options.dialect_options.header.GetValue() ? 1 : 0;
		for (idx_t chunk_idx = 0; chunk_idx < options.sample_size_chunks && !scanner.FinishedFile(); chunk_idx++) {
			auto &chunk = scanner.ParseChunk().ToChunk();
			for (auto &column_idx : columns) {
				for (auto entry : chunk.data[column_idx].ValidValues<string_t>()) {
					if (entry.GetIndex() < first_value) {
						continue;
					}
					const auto value = entry.GetValue();
					int64_t short_year_value = 0;
					int64_t full_year_value = 0;
					short_year_fits =
					    short_year_fits && TryReadValue(value, type_id, short_year_format, short_year_value);
					full_year_fits = full_year_fits && TryReadValue(value, type_id, full_year_format, full_year_value);
					if (!short_year_fits && !full_year_fits) {
						return StrpTimeFormat();
					}
					// The full year reads a year of two digits as a year of the first century
					if (!full_year_fits || short_year_value != full_year_value) {
						has_short_year = true;
					}
				}
			}
			first_value = 0;
			chunk.Reset();
		}
	} catch (const Exception &) {
		// The sniffer has read these rows, and an error in them is left to the scan in any case
		return StrpTimeFormat();
	}
	if (!short_year_fits) {
		// The sniffer leaves ISO dates without a format, which reads more than the format does
		const bool is_iso = StringUtil::Contains(full_year_format.format_specifier, "%Y-%m-%d");
		return is_iso ? StrpTimeFormat() : full_year_format;
	}
	return has_short_year ? short_year_format : scan_format;
}

void CSVSniffer::KeepScanFormats(const map<LogicalTypeId, CSVOption<StrpTimeFormat>> &scan_formats,
                                 const vector<vector<LogicalType>> &scan_column_types) {
	const bool icu_loaded = buffer_manager->context.db->ExtensionIsLoaded("icu");
	for (const auto type_id : {LogicalTypeId::DATE, LogicalTypeId::TIMESTAMP}) {
		auto &scan_format = scan_formats.at(type_id).GetValue();
		auto &file_format = options.dialect_options.date_format[type_id];
		if (scan_format.Empty() || scan_format.format_specifier == file_format.GetValue().format_specifier) {
			continue;
		}
		set<idx_t> columns;
		for (idx_t column_idx = 0; column_idx < scan_column_types.size(); column_idx++) {
			for (auto &scan_type : scan_column_types[column_idx]) {
				if (ScanUsesFormat(scan_type.id(), type_id, icu_loaded)) {
					columns.insert(column_idx);
				}
			}
		}
		if (columns.empty()) {
			continue;
		}
		// The full sniffer takes the first format that fits the file, where the one of the scan can fit as well
		const auto fitting_format = FitScanFormat(columns, type_id, scan_format);
		if (!fitting_format.Empty()) {
			file_format.Set(fitting_format, false);
		}
	}
}

SnifferResult CSVSniffer::AdaptiveSniff(const CSVSchema &file_schema, const vector<Identifier> &scan_names,
                                        const vector<LogicalType> &scan_types) {
	auto min_sniff_res = MinimalSniff();
	bool run_full = error_handler->AnyErrors() || detection_error_handler->AnyErrors();
	// Check if we are happy with the result or if we need to do more sniffing
	if (!error_handler->AnyErrors() && !detection_error_handler->AnyErrors()) {
		// If we got no errors, we also run full if schemas do not match.
		if (!set_columns.IsSet()) {
			string error;
			run_full = !file_schema.SchemasMatch(error, min_sniff_res, options.file_path, true);
		}
	}
	if (run_full) {
		// The formats that the scan reads dates and timestamps with, which are those of the first file of a list
		const auto scan_formats = options.dialect_options.date_format;
		// We run full sniffer
		auto full_sniffer = SniffCSV();
		if (!set_columns.IsSet() && !file_options.AnySet()) {
			string error;
			if (!file_schema.SchemasMatch(error, full_sniffer, options.file_path, false) &&
			    !options.ignore_errors.GetValue()) {
				throw InvalidInputException(error);
			}
		}
		// The scan reads a column from the first column of the file that has its name, in any case of the letters
		D_ASSERT(scan_names.size() == scan_types.size());
		case_insensitive_map_t<idx_t> file_columns;
		for (idx_t column_idx = 0; column_idx < full_sniffer.names.size(); column_idx++) {
			file_columns.emplace(full_sniffer.names[column_idx].GetIdentifierName(), column_idx);
		}
		// A column uses a format by the type that the file has for it or by a type of the scan
		vector<vector<LogicalType>> scan_column_types;
		for (auto &file_type : full_sniffer.return_types) {
			scan_column_types.push_back({file_type});
		}
		for (idx_t scan_idx = 0; scan_idx < scan_names.size(); scan_idx++) {
			const auto file_column = file_columns.find(scan_names[scan_idx].GetIdentifierName());
			if (file_column != file_columns.end()) {
				scan_column_types[file_column->second].push_back(scan_types[scan_idx]);
			}
		}
		KeepScanFormats(scan_formats, scan_column_types);
		return full_sniffer;
	}
	return min_sniff_res.ToSnifferResult();
}

SnifferResult CSVSniffer::SniffCSV(const bool force_match) {
	buffer_manager->sniffing = true;
	// 1. Dialect Detection
	DetectDialect();
	if (buffer_manager->file_handle->compression_type != FileCompressionType::UNCOMPRESSED &&
	    buffer_manager->IsBlockUnloaded(0)) {
		buffer_manager->ResetBufferManager();
	}
	// 2. Type Detection
	DetectTypes();
	// 3. Type Refinement
	RefineTypes();
	// 4. Header Detection
	DetectHeader();
	// 5. Type Replacement
	ReplaceTypes();

	// We reset the buffer for compressed files
	// This is done because we can't easily seek on compressed files, if a buffer goes out of scope we must read from
	// the start
	if (buffer_manager->file_handle->compression_type != FileCompressionType::UNCOMPRESSED) {
		buffer_manager->ResetBufferManager();
	}
	buffer_manager->sniffing = false;
	if (best_candidate->error_handler->AnyErrors() && !options.ignore_errors.GetValue()) {
		best_candidate->error_handler->ErrorIfTypeExists(MAXIMUM_LINE_SIZE);
	}
	D_ASSERT(best_sql_types_candidates_per_column_idx.size() == names.size());
	// We are done, Set the CSV Options in the reference. Construct and return the result.
	SetResultOptions();
	options.auto_detect = true;
	// Check if everything matches
	auto &error = options.sniffer_user_mismatch_error;
	if (set_columns.IsSet()) {
		bool match = true;
		// Columns and their types were set, let's validate they match
		if (options.dialect_options.header.GetValue()) {
			// If the header exists it should match
			string header_error = "The Column names set by the user do not match the ones found by the sniffer. \n";
			auto &set_names = *set_columns.names;
			if (set_names.size() == names.size()) {
				for (idx_t i = 0; i < set_columns.Size(); i++) {
					if (set_names[i] != names[i]) {
						header_error += "Column at position: " + to_string(i) + ", Set name: " + set_names[i] +
						                ", Sniffed Name: " + names[i] + "\n";
						match = false;
					}
				}
			}

			if (!match) {
				error += header_error;
			}
		}
		match = true;
		string type_error = "The Column types set by the user do not match the ones found by the sniffer. \n";
		auto &set_types = *set_columns.types;
		if (detected_types.size() == set_columns.Size()) {
			for (idx_t i = 0; i < set_columns.Size(); i++) {
				if (set_types[i] != detected_types[i]) {
					type_error += "Column at position: " + to_string(i) + " Set type: " + set_types[i].ToString() +
					              " Sniffed type: " + detected_types[i].ToString() + "\n";
					detected_types[i] = set_types[i];
					manually_set[i] = true;
					match = false;
				}
			}
		}

		if (!match) {
			error += type_error;
		}

		if (!error.empty() && force_match) {
			throw InvalidInputException(error);
		}
		options.was_type_manually_set = manually_set;
	}
	if (!error.empty() && force_match) {
		throw InvalidInputException(error);
	}
	options.was_type_manually_set = manually_set;
	if (set_columns.IsSet()) {
		return SnifferResult(*set_columns.types, *set_columns.names);
	}
	return SnifferResult(detected_types, names);
}

} // namespace duckdb
