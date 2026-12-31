#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/operator/decimal_cast_operators.hpp"
#include "duckdb/common/operator/double_cast_operator.hpp"
#include "duckdb/common/operator/integer_cast_operator.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/bignum.hpp"
#include "duckdb/common/types/decimal_helper.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/execution/operator/csv_scanner/sniffer/csv_sniffer.hpp"
#include "duckdb/main/database.hpp"

namespace duckdb {
struct TryCastFloatingOperator {
	template <class OP, class T>
	static bool Operation(string_t input) {
		T result;
		string error_message;
		CastParameters parameters(false, &error_message);
		return OP::Operation(input, result, parameters);
	}
};

bool CSVSniffer::StartsWithNumericDate(string &separator, const string_t &value) {
	auto begin = value.GetData();
	auto end = begin + value.GetSize();

	//	StrpTimeFormat::Parse will skip whitespace, so we can too
	auto field1 = std::find_if_not(begin, end, StringUtil::CharacterIsSpace);
	if (field1 == end) {
		return false;
	}

	//	first numeric field must start immediately
	if (!StringUtil::CharacterIsDigit(*field1)) {
		return false;
	}
	auto literal1 = std::find_if_not(field1, end, StringUtil::CharacterIsDigit);
	if (literal1 == end) {
		return false;
	}

	//	second numeric field must exist
	auto field2 = std::find_if(literal1, end, StringUtil::CharacterIsDigit);
	if (field2 == end) {
		return false;
	}
	auto literal2 = std::find_if_not(field2, end, StringUtil::CharacterIsDigit);
	if (literal2 == end) {
		return false;
	}

	//	third numeric field must exist
	auto field3 = std::find_if(literal2, end, StringUtil::CharacterIsDigit);
	if (field3 == end) {
		return false;
	}

	//	second literal must match first
	if (((field3 - literal2) != (field2 - literal1)) ||
	    strncmp(literal1, literal2, NumericCast<size_t>((field2 - literal1))) != 0) {
		return false;
	}

	//	copy the literal as the separator, escaping percent signs
	separator.clear();
	while (literal1 < field2) {
		const auto literal_char = *literal1++;
		if (literal_char == '%') {
			separator.push_back(literal_char);
		}
		separator.push_back(literal_char);
	}

	return true;
}

string GenerateDateFormat(const string &separator, const char *format_template) {
	string format_specifier = format_template;
	const auto amount_of_dashes = NumericCast<idx_t>(std::count(format_specifier.begin(), format_specifier.end(), '-'));
	// All our date formats must have at least one -
	D_ASSERT(amount_of_dashes);
	string result;
	result.reserve(format_specifier.size() - amount_of_dashes + (amount_of_dashes * separator.size()));
	for (const auto &character : format_specifier) {
		if (character == '-') {
			result += separator;
		} else {
			result += character;
		}
	}
	return result;
}

void CSVSniffer::SetDateFormat(CSVStateMachine &candidate, const string &format_specifier,
                               const LogicalTypeId &sql_type) {
	StrpTimeFormat strpformat;
	StrTimeFormat::ParseFormatSpecifier(format_specifier, strpformat);
	candidate.dialect_options.date_format[sql_type].Set(strpformat, false);
}

idx_t CSVSniffer::LinesSniffed() const {
	return lines_sniffed;
}

bool CSVSniffer::EmptyOrOnlyHeader() const {
	return (single_row_file && best_candidate->state_machine->dialect_options.header.GetValue()) || lines_sniffed == 0;
}

bool CSVSniffer::CanYouCastBignum(const char *value_ptr, idx_t value_size) {
	while (value_size > 0 && StringUtil::CharacterIsSpace(*value_ptr)) {
		value_ptr++;
		value_size--;
	}
	if (value_size == 0 || *value_ptr == '+') {
		return false;
	}
	auto trimmed_size = value_size;
	while (trimmed_size > 0 && StringUtil::CharacterIsSpace(value_ptr[trimmed_size - 1])) {
		trimmed_size--;
	}
	if (trimmed_size == 0) {
		return false;
	}
	idx_t digit_pos = value_ptr[0] == '-' ? 1 : 0;
	if (digit_pos == trimmed_size) {
		return false;
	}
	if (!StringUtil::CharacterIsDigit(value_ptr[digit_pos])) {
		return false;
	}
	if (digit_pos + 1 < trimmed_size && value_ptr[digit_pos] == '0' &&
	    StringUtil::CharacterIsDigit(value_ptr[digit_pos + 1])) {
		return false;
	}
	for (idx_t pos = digit_pos + 1; pos < trimmed_size; pos++) {
		if (!StringUtil::CharacterIsDigit(value_ptr[pos])) {
			return false;
		}
	}
	try {
		Bignum::VarcharToBignum(string_t(value_ptr, NumericCast<uint32_t>(trimmed_size)));
		return true;
	} catch (const ConversionException &) {
		return false;
	}
}

//! Whether a value parses as a decimal of the tier, with the separator of the CSV
template <class T>
static bool TryParseDecimal(const char *value_ptr, idx_t value_size, uint32_t width, uint32_t scale,
                            char decimal_separator) {
	typename DecimalHelper<T>::OWNED parsed;
	return DecimalHelper<T>::TryParse(value_ptr, value_size, width, scale, parsed, decimal_separator);
}

bool CSVSniffer::CanYouCastIt(ClientContext &context, const string_t value, const LogicalType &type,
                              const DialectOptions &dialect_options, const bool is_null, const char decimal_separator,
                              const char thousands_separator, const bool strict_boolean) {
	if (is_null) {
		return true;
	}
	auto value_ptr = value.GetData();
	auto value_size = value.GetSize();
	string strip_thousands;
	if ((type.IsNumeric() || type.id() == LogicalTypeId::BIGNUM) && thousands_separator != '\0') {
		// If we have a thousands separator we should try to use that
		strip_thousands = BaseScanner::RemoveSeparator(value_ptr, value_size, thousands_separator);
		value_ptr = strip_thousands.c_str();
		value_size = strip_thousands.size();
	}
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN: {
		bool dummy_value;
		return TryCastStringBool(value_ptr, value_size, dummy_value, strict_boolean);
	}
	case LogicalTypeId::TINYINT: {
		int8_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, false);
	}
	case LogicalTypeId::SMALLINT: {
		int16_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, true);
	}
	case LogicalTypeId::INTEGER: {
		int32_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, true);
	}
	case LogicalTypeId::BIGINT: {
		int64_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, true);
	}
	case LogicalTypeId::HUGEINT: {
		hugeint_t dummy_value;
		return TryCast::Operation<string_t, hugeint_t>(string_t(value_ptr, NumericCast<uint32_t>(value_size)),
		                                               dummy_value, true);
	}
	case LogicalTypeId::UTINYINT: {
		uint8_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, true);
	}
	case LogicalTypeId::USMALLINT: {
		uint16_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, true);
	}
	case LogicalTypeId::UINTEGER: {
		uint32_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, true);
	}
	case LogicalTypeId::UBIGINT: {
		uint64_t dummy_value;
		return TrySimpleIntegerCast(value_ptr, value_size, dummy_value, true);
	}
	case LogicalTypeId::UHUGEINT: {
		uhugeint_t dummy_value;
		return TryCast::Operation<string_t, uhugeint_t>(string_t(value_ptr, NumericCast<uint32_t>(value_size)),
		                                                dummy_value, true);
	}
	case LogicalTypeId::BIGNUM:
		return CanYouCastBignum(value_ptr, value_size);
	case LogicalTypeId::DOUBLE: {
		double dummy_value;
		return TryDoubleCast<double>(value_ptr, value_size, dummy_value, true, decimal_separator);
	}
	case LogicalTypeId::FLOAT: {
		float dummy_value;
		return TryDoubleCast<float>(value_ptr, value_size, dummy_value, true, decimal_separator);
	}
	case LogicalTypeId::DATE: {
		if (!dialect_options.date_format.find(LogicalTypeId::DATE)->second.GetValue().Empty()) {
			date_t result;
			string error_message;
			return dialect_options.date_format.find(LogicalTypeId::DATE)
			    ->second.GetValue()
			    .TryParseDate(value, result, error_message);
		}
		idx_t pos;
		bool special;
		date_t dummy_value;
		return Date::TryConvertDate(value_ptr, value_size, pos, dummy_value, special, true) == DateCastResult::SUCCESS;
	}
	case LogicalTypeId::TIMESTAMP: {
		timestamp_t dummy_value;
		if (!dialect_options.date_format.find(LogicalTypeId::TIMESTAMP)->second.GetValue().Empty()) {
			string error_message;
			return dialect_options.date_format.find(LogicalTypeId::TIMESTAMP)
			    ->second.GetValue()
			    .TryParseTimestamp(value, dummy_value, error_message);
		}
		return Timestamp::TryConvertTimestamp(value_ptr, value_size, dummy_value, false, nullptr, true) ==
		       TimestampCastResult::SUCCESS;
	}
	case LogicalTypeId::TIME: {
		idx_t pos;
		dtime_t dummy_value;
		return Time::TryConvertTime(value_ptr, value_size, pos, dummy_value, true);
	}
	case LogicalTypeId::DECIMAL: {
		uint32_t width, scale;
		type.GetDecimalProperties(width, scale);
		if (decimal_separator != ',' && decimal_separator != '.') {
			throw InvalidInputException("Decimals can only have ',' and '.' as decimal separators");
		}
		switch (type.InternalType()) {
		case PhysicalType::INT16:
			return TryParseDecimal<int16_t>(value_ptr, value_size, width, scale, decimal_separator);
		case PhysicalType::INT32:
			return TryParseDecimal<int32_t>(value_ptr, value_size, width, scale, decimal_separator);
		case PhysicalType::INT64:
			return TryParseDecimal<int64_t>(value_ptr, value_size, width, scale, decimal_separator);
		case PhysicalType::INT128:
			return TryParseDecimal<hugeint_t>(value_ptr, value_size, width, scale, decimal_separator);
		case PhysicalType::VARCHAR:
			return TryParseDecimal<bignum_t>(value_ptr, value_size, width, scale, decimal_separator);
		default:
			throw InternalException("Invalid Physical Type for Decimal Value. Physical Type: " +
			                        TypeIdToString(type.InternalType()));
		}
	}
	case LogicalTypeId::VARCHAR:
		return true;
	default: {
		// We do Value Try Cast for non-basic types.
		string error_message;
		Value str_value(value);
		auto new_value = str_value.TryCastAs(context, type, &error_message, true);
		return new_value.has_value() && error_message.empty();
	}
	}
}

vector<string> CSVSniffer::GenerateDateFormats(const string &separator, const LogicalTypeId type_id) const {
	vector<string> formats;
	auto entry = format_template_candidates.find(type_id);
	if (entry != format_template_candidates.end()) {
		for (const auto &format_template : entry->second) {
			const auto format_string = GenerateDateFormat(separator, format_template);
			// don't parse ISO 8601
			if (format_string.find("%Y-%m-%d") == string::npos) {
				formats.emplace_back(format_string);
			}
		}
	}
	return formats;
}

void CSVSniffer::InitializeDateAndTimeStampDetection(CSVStateMachine &candidate, const string &separator,
                                                     const LogicalType &sql_type) {
	auto &format_candidate = format_candidates[sql_type.id()];
	if (!format_candidate.initialized) {
		format_candidate.initialized = true;
		// if user set a format, we add that as well
		auto user_format = options.dialect_options.date_format.find(sql_type.id());
		if (user_format->second.IsSetByUser()) {
			format_candidate.format.emplace_back(user_format->second.GetValue().format_specifier);
		} else {
			format_candidate.format = GenerateDateFormats(separator, sql_type.id());
		}
		// order by preference
		original_format_candidates = format_candidates;
	}
	//	initialise the first candidate
	//	all formats are constructed to be valid
	SetDateFormat(candidate, format_candidate.format.back(), sql_type.id());
}

bool ValidSeparator(const string &separator) {
	// We use https://en.wikipedia.org/wiki/List_of_date_formats_by_country as reference
	return separator == "-" || separator == "." || separator == "/" || separator == " ";
}
void CSVSniffer::DetectDateAndTimeStampFormats(CSVStateMachine &candidate, const LogicalType &sql_type,
                                               const string &separator, const string_t &dummy_val) {
	if (!ValidSeparator(separator)) {
		return;
	}
	// If it is the first time running date/timestamp detection we must initialize the format variables
	InitializeDateAndTimeStampDetection(candidate, separator, sql_type);
	// generate date format candidates the first time through
	auto &type_format_candidates = format_candidates[sql_type.id()].format;
	// check all formats and keep the first one that works
	StrpTimeFormat::ParseResult result;
	auto save_format_candidates = type_format_candidates;
	const bool had_format_candidates = !save_format_candidates.empty();
	const bool initial_format_candidates =
	    save_format_candidates.size() == original_format_candidates.at(sql_type.id()).format.size();
	const bool is_set_by_user = options.dialect_options.date_format.find(sql_type.id())->second.IsSetByUser();
	while (!type_format_candidates.empty() && !is_set_by_user) {
		//	avoid using exceptions for flow control...
		auto &current_format = candidate.dialect_options.date_format[sql_type.id()].GetValue();
		if (current_format.Parse(dummy_val, result, true)) {
			format_candidates[sql_type.id()].had_match = true;
			break;
		}
		//	doesn't work - move to the next one
		type_format_candidates.pop_back();
		if (!type_format_candidates.empty()) {
			SetDateFormat(candidate, type_format_candidates.back(), sql_type.id());
		}
	}
	//	if none match, then this is not a value of type sql_type,
	if (type_format_candidates.empty()) {
		//	so restore the candidates that did work.
		//	or throw them out if they were generated by this value.
		if (had_format_candidates) {
			if (initial_format_candidates && !format_candidates[sql_type.id()].had_match) {
				// we reset the whole thing because we tried to sniff the wrong type.
				format_candidates[sql_type.id()].initialized = false;
				format_candidates[sql_type.id()].format.clear();
				SetDateFormat(candidate, "", sql_type.id());
				return;
			}
			type_format_candidates.swap(save_format_candidates);
			SetDateFormat(candidate, type_format_candidates.back(), sql_type.id());
		}
	}
}

//! Whether a format reads a value of the type, and the date that it reads. A strict year has at least two digits
static bool ReadsDate(const StrpTimeFormat &format, const LogicalTypeId type_id, const string_t &value, date_t &date,
                      const bool strict = false) {
	timestamp_t timestamp;
	if (format.Empty()) {
		// The cast of the type reads the value
		if (type_id == LogicalTypeId::DATE) {
			idx_t pos;
			bool special;
			return Date::TryConvertDate(value.GetData(), value.GetSize(), pos, date, special, true) ==
			       DateCastResult::SUCCESS;
		}
		if (Timestamp::TryConvertTimestamp(value.GetData(), value.GetSize(), timestamp, false, nullptr, true) !=
		    TimestampCastResult::SUCCESS) {
			return false;
		}
		date = Timestamp::GetDate(timestamp);
		return true;
	}
	StrpTimeFormat::ParseResult result;
	if (!format.Parse(value, result, strict)) {
		return false;
	}
	if (type_id == LogicalTypeId::DATE) {
		return result.TryToDate(date);
	}
	if (!result.TryToTimestamp(timestamp)) {
		return false;
	}
	date = Timestamp::GetDate(timestamp);
	return true;
}

//! A date or timestamp format that is tried in place of the settled one, an empty one stands for the cast of the type
struct FormatCandidate {
	FormatCandidate(const string &format_specifier, const LogicalTypeId type_id_p) : type_id(type_id_p) {
		StrTimeFormat::ParseFormatSpecifier(format_specifier, format);
		has_full_year = format_specifier.find("%Y") != string::npos;
		if (has_full_year) {
			StrTimeFormat::ParseFormatSpecifier(StringUtil::Replace(format_specifier, "%Y", "%y"), short_year_format);
		}
	}

	//! Whether the format reads the value, where the full year does not stand for a year of two digits
	bool Reads(const string_t &value, const bool strict = false) const {
		date_t date;
		if (!ReadsDate(format, type_id, value, date, strict)) {
			return false;
		}
		if (format.Empty()) {
			// The cast reads a year of two digits as a year of the first century
			return !Value::IsFinite(date) || Date::ExtractYear(date) >= 100;
		}
		// The format with the short year reads a year of two digits as another date, and a word like epoch as the same
		date_t short_year_date;
		return !has_full_year || !ReadsDate(short_year_format, type_id, value, short_year_date) ||
		       short_year_date == date;
	}

	LogicalTypeId type_id;
	StrpTimeFormat format;
	StrpTimeFormat short_year_format;
	bool has_full_year;
};

//! Whether every value of a column from a row on fulfils a condition
template <class CONDITION>
static bool ColumnFulfils(const Vector &column, const idx_t first_row, CONDITION &&condition) {
	for (auto entry : column.ValidValues<string_t>()) {
		if (entry.GetIndex() >= first_row && !condition(entry.GetValue())) {
			return false;
		}
	}
	return true;
}

//! Whether a format reads every value of a column from a row on
static bool ReadsColumn(const FormatCandidate &format, const Vector &column, const idx_t first_row,
                        const bool strict = false) {
	return ColumnFulfils(column, first_row, [&](const string_t &value) { return format.Reads(value, strict); });
}

bool CSVSniffer::IsDateValue(const string_t &value) const {
	const auto begin = value.GetData();
	const auto end = begin + value.GetSize();
	date_t date;
	idx_t date_size;
	bool special;
	if (Date::TryConvertDate(begin, value.GetSize(), date_size, date, special) == DateCastResult::SUCCESS) {
		if (special) {
			// Infinity is a date, but the word epoch is rather the name of a column
			return !Value::IsFinite(date);
		}
	} else {
		// In the other formats a date ends with its third number
		auto date_end = begin;
		for (idx_t number = 0; number < 3; number++) {
			date_end = std::find_if(date_end, end, StringUtil::CharacterIsDigit);
			date_end = std::find_if_not(date_end, end, StringUtil::CharacterIsDigit);
		}
		date_size = UnsafeNumericCast<idx_t>(date_end - begin);
		const string_t date_text(begin, UnsafeNumericCast<uint32_t>(date_size));
		string separator;
		if (!StartsWithNumericDate(separator, date_text) || !ValidSeparator(separator)) {
			return false;
		}
		const auto formats = GenerateDateFormats(separator, LogicalTypeId::DATE);
		if (std::none_of(formats.begin(), formats.end(), [&](const string &format_specifier) {
			    return FormatCandidate(format_specifier, LogicalTypeId::DATE).Reads(date_text, true);
		    })) {
			return false;
		}
	}
	// Only a time can follow, other text makes it a name, and so does (BC) because that year has no leap day
	auto time_text = "2000-02-29" + string(begin + date_size, end);
	StringUtil::RTrim(time_text);
	timestamp_t timestamp;
	return Timestamp::TryConvertTimestamp(time_text.c_str(), time_text.size(), timestamp, false) ==
	       TimestampCastResult::SUCCESS;
}

bool CSVSniffer::FirstRowHasDate(const vector<HeaderValue> &first_row) const {
	bool has_date = false;
	for (idx_t col_idx = 0; col_idx < first_row.size(); col_idx++) {
		auto &value = first_row[col_idx];
		const bool is_date = IsDateValue(value.value);
		if (!is_date && !value.is_null && given_types.IsDateColumn(col_idx)) {
			// The name of a column of dates shows that the other dates are names too
			return false;
		}
		has_date = has_date || is_date;
	}
	return has_date;
}

GivenTypes CSVSniffer::FindGivenTypes(vector<HeaderValue> first_row) const {
	GivenTypes result;
	const idx_t column_count = first_row.size();
	const bool by_name = !options.columns_set && !options.sql_types_per_column.empty();
	vector<Identifier> column_names;
	vector<Identifier> names_without_header;
	if (by_name) {
		vector<HeaderValue> no_header;
		names_without_header = GetHeaderNames(no_header, column_count, options);
		const auto &header = options.dialect_options.header;
		const bool has_no_header = header.IsSetByUser() && !header.GetValue();
		column_names = has_no_header ? names_without_header : GetHeaderNames(first_row, column_count, options);
		std::copy_n(options.name_list.begin(), MinValue<idx_t>(options.name_list.size(), column_count),
		            column_names.begin());
	}
	const bool icu_loaded = buffer_manager->context.db->ExtensionIsLoaded("icu");
	for (idx_t col_idx = 0; col_idx < column_count; col_idx++) {
		idx_t type_idx = col_idx;
		if (by_name) {
			const auto entry = options.sql_types_per_column.find(column_names[col_idx]);
			type_idx = entry == options.sql_types_per_column.end() ? options.sql_type_list.size() : entry->second;
		}
		if (type_idx >= options.sql_type_list.size()) {
			result.untyped_columns.push_back(col_idx);
			continue;
		}
		auto &type = options.sql_type_list[type_idx];
		// The scan casts timestamps with a time zone as the ones without, unless ICU casts them
		const bool is_timestamp =
		    type.id() == LogicalTypeId::TIMESTAMP_TZ && StringValueScanner::CanDirectlyCast(type, icu_loaded);
		const auto format_type = is_timestamp ? LogicalTypeId::TIMESTAMP : type.id();
		result.format_types[col_idx] = format_type;
		result.given_columns[format_type].push_back(col_idx);
		// An empty name becomes the one of a file without a header, so it does not show that there is one
		result.has_header = result.has_header || (by_name && col_idx >= options.name_list.size() &&
		                                          column_names[col_idx] != names_without_header[col_idx]);
	}
	// The names of a file without a header are not in its first row, so a missing one can be the name of any column
	result.knows_columns =
	    !by_name || result.has_header || result.format_types.size() >= options.sql_types_per_column.size();
	return result;
}

bool CSVSniffer::CanTurnInto(const LogicalTypeId type_id, const LogicalType &column_type) const {
	if (column_type.id() == LogicalTypeId::VARCHAR) {
		return true;
	}
	// The files of a list have to agree on dates or timestamps, and here only one of them is known
	if (options.multi_file_reader) {
		return false;
	}
	return column_type.id() == LogicalTypeId::TIMESTAMP_TZ ||
	       (column_type.id() == LogicalTypeId::TIMESTAMP && type_id == LogicalTypeId::DATE);
}

vector<string> CSVSniffer::FindFormatsToTry(const DataChunk &data_chunk, const idx_t first_row,
                                            const LogicalTypeId type_id, const vector<UnreadColumn> &unread_columns,
                                            const string &settled_format, const bool for_given) const {
	// The settled format was not tried for the columns in front of the first one that it reads
	vector<string> formats {settled_format};
	if (options.dialect_options.date_format.at(type_id).IsSetByUser()) {
		return formats;
	}
	const auto is_new_format = [&](const string &format_specifier) {
		return std::find(formats.begin(), formats.end(), format_specifier) == formats.end();
	};
	if (for_given && is_new_format(string())) {
		// A scan without a format casts the values, which reads more than a format with the year first
		formats.emplace_back();
	}
	for (auto &column : unread_columns) {
		const bool is_given = given_types.UsesFormat(column.col_idx, type_id);
		if (!is_given && (for_given || given_types.format_types.count(column.col_idx) > 0)) {
			continue;
		}
		// The separator of a date gives the other formats that can read its column, the last one is preferred
		auto column_formats = GenerateDateFormats(column.separator, type_id);
		std::reverse(column_formats.begin(), column_formats.end());
		for (auto &format_specifier : column_formats) {
			// A text column whose dates none of them reads does not decide which separator comes first
			if (is_new_format(format_specifier) && ReadsColumn(FormatCandidate(format_specifier, type_id),
			                                                   data_chunk.data[column.col_idx], first_row, !is_given)) {
				formats.push_back(format_specifier);
			}
		}
	}
	// The sniffer leaves ISO dates without a format
	if (is_new_format(string())) {
		formats.emplace_back();
	}
	return formats;
}

void CSVSniffer::MarkFirstRowOfData(vector<HeaderValue> &first_row) const {
	bool has_date_column = false;
	for (idx_t col_idx = 0; col_idx < first_row.size(); col_idx++) {
		has_date_column = has_date_column || given_types.IsDateColumn(col_idx);
	}
	const bool has_date = has_date_column && FirstRowHasDate(first_row);
	for (idx_t col_idx = 0; col_idx < first_row.size(); col_idx++) {
		if ((has_date || given_types.IsDateColumn(col_idx)) && IsDateValue(first_row[col_idx].value)) {
			first_row[col_idx].is_date = true;
		}
	}
}

FormatMoves CSVSniffer::NarrowDateAndTimeStampFormats(
    DataChunk &data_chunk, CSVStateMachine &candidate,
    unordered_map<idx_t, vector<LogicalType>> &sql_types_candidates_per_column_idx,
    const map<LogicalTypeId, vector<UnreadColumn>> &unread_columns, vector<HeaderValue> &first_row_values,
    const idx_t start_idx_detection) {
	auto &sql_types_candidates = sql_types_candidates_per_column_idx;
	FormatMoves moves;
	if (!given_types.knows_columns) {
		return moves;
	}
	// A first row that the types make a row of data has to be read as well, unless it is known to be a header
	const bool can_be_data =
	    start_idx_detection > 0 && !options.dialect_options.header.IsSetByUser() && !given_types.has_header;
	auto first_row_of_data = [&]() {
		const bool is_data = can_be_data && !FirstRowIsHeader(buffer_manager->context, first_row_values,
		                                                      candidate.dialect_options, sql_types_candidates, options);
		return is_data ? 0 : start_idx_detection;
	};
	if (can_be_data && !unread_columns.empty()) {
		MarkFirstRowOfData(first_row_values);
	}
	// First a format that reads all columns that are given the type, it is final because they keep the type. Then one
	// that reads more of the columns without a given type as well
	for (const bool for_given : {true, false}) {
		for (auto &unread : unread_columns) {
			const auto type_id = unread.first;
			const auto &given = given_types.given_columns[type_id];
			const auto &untyped = given_types.untyped_columns;
			idx_t first_row = first_row_of_data();
			const auto reads_column = [&](const FormatCandidate &format, const idx_t col_idx, const bool strict) {
				return ReadsColumn(format, data_chunk.data[col_idx], first_row, strict);
			};
			const auto reads_given = [&](const FormatCandidate &format) {
				return std::all_of(given.begin(), given.end(),
				                   [&](const idx_t col_idx) { return reads_column(format, col_idx, false); });
			};
			const auto settled_format = candidate.dialect_options.date_format[type_id].GetValue().format_specifier;
			if (for_given == reads_given(FormatCandidate(settled_format, type_id))) {
				continue;
			}
			if (!for_given) {
				// Later chunks have to confirm the given columns with values too, so these have the type from here on
				for (auto &col_idx : given) {
					auto &candidates = sql_types_candidates[col_idx];
					if (candidates.back().id() != type_id && candidates.back().id() != LogicalTypeId::SQLNULL) {
						candidates.emplace_back(type_id);
						first_row_values[col_idx].has_added_type = true;
					}
				}
			}
			for (auto &format_specifier :
			     FindFormatsToTry(data_chunk, first_row, type_id, unread.second, settled_format, for_given)) {
				const FormatCandidate format(format_specifier, type_id);
				if (!reads_given(format)) {
					continue;
				}
				// Whether a column that does not have the type gets it, numbers of versions stay text
				const auto is_new_column = [&](const idx_t col_idx) {
					return given_types.format_types.count(col_idx) == 0 &&
					       CanTurnInto(type_id, sql_types_candidates[col_idx].back()) &&
					       reads_column(format, col_idx, true);
				};
				const auto keeps_column = [&](const idx_t col_idx) {
					return sql_types_candidates[col_idx].back().id() != type_id || reads_column(format, col_idx, false);
				};
				if (!for_given) {
					// The format has to read such a column and every column of the type
					if (std::none_of(untyped.begin(), untyped.end(), is_new_column) ||
					    !std::all_of(untyped.begin(), untyped.end(), keeps_column)) {
						continue;
					}
					// The chunks that follow have to confirm it, so what it replaces is kept, once for each column
					moves.previous_formats.emplace(type_id, settled_format);
				}
				for (idx_t col_idx = 0; col_idx < data_chunk.ColumnCount(); col_idx++) {
					auto &candidates = sql_types_candidates[col_idx];
					const bool is_new = is_new_column(col_idx);
					// A column that has the type among its candidates can still become a column of the type
					if (!is_new &&
					    std::find(candidates.begin(), candidates.end(), LogicalType(type_id)) == candidates.end()) {
						continue;
					}
					if (!for_given) {
						moves.previous_candidates.emplace(col_idx, candidates);
					}
					if (is_new) {
						candidates.emplace_back(type_id);
					} else if (!keeps_column(col_idx)) {
						MakeDateColumnText(candidates, first_row_values[col_idx]);
					}
				}
				// The candidates of the sniffer stay as they are, the other dialects start from them
				SetDateFormat(candidate, format_specifier, type_id);
				if (for_given) {
					break;
				}
				first_row = first_row_of_data();
			}
		}
	}
	// A column can still become a column of a moved type in a later chunk, when the new format reads it here as well
	for (auto &previous_format : moves.previous_formats) {
		const auto type_id = previous_format.first;
		const idx_t first_row = first_row_of_data();
		const FormatCandidate format(candidate.dialect_options.date_format[type_id].GetValue().format_specifier,
		                             type_id);
		for (auto &previous : moves.previous_candidates) {
			const auto col_idx = previous.first;
			auto &candidates = sql_types_candidates[col_idx];
			if (std::find(candidates.begin(), candidates.end(), LogicalType(type_id)) == candidates.end()) {
				continue;
			}
			if (candidates.back().id() == type_id || ReadsColumn(format, data_chunk.data[col_idx], first_row)) {
				moves.read_columns[type_id].insert(col_idx);
			}
		}
	}
	return moves;
}

void CSVSniffer::MakeDateColumnText(vector<LogicalType> &type_candidates, HeaderValue &first_value) const {
	// The first row stays a row of data when its value fits the dates, unless it has the names of the given types
	first_value.is_date = !given_types.has_header && (first_value.IsNull() || IsDateValue(first_value.value));
	type_candidates = {LogicalType::VARCHAR};
}

void CSVSniffer::RemoveMixedDateColumns(DataChunk &data_chunk, CSVStateMachine &candidate,
                                        const idx_t start_idx_detection) {
	for (const auto type_id : {LogicalTypeId::DATE, LogicalTypeId::TIMESTAMP}) {
		for (idx_t col_idx = 0; col_idx < data_chunk.ColumnCount(); col_idx++) {
			auto &type_candidates = best_sql_types_candidates_per_column_idx[col_idx];
			const LogicalType type = type_candidates.back();
			if (type.id() != type_id) {
				continue;
			}
			const auto reads_value = [&](const string_t &value) {
				return CanYouCastIt(buffer_manager->context, value, type, candidate.dialect_options, false,
				                    candidate.options.decimal_separator[0], candidate.options.thousands_separator);
			};
			// A column that is given the type stays one and keeps the format
			if (!given_types.UsesFormat(col_idx, type_id) &&
			    !ColumnFulfils(data_chunk.data[col_idx], start_idx_detection, reads_value)) {
				MakeDateColumnText(type_candidates, best_header_row[col_idx]);
			}
			// The first column of the type has settled the format for the others
			break;
		}
	}
}

map<LogicalTypeId, vector<UnreadColumn>>
CSVSniffer::SniffTypes(DataChunk &data_chunk, CSVStateMachine &state_machine,
                       unordered_map<idx_t, vector<LogicalType>> &info_sql_types_candidates,
                       idx_t start_idx_detection) {
	const idx_t chunk_size = data_chunk.size();
	HasType has_type;
	// The columns with a value that looks like a date and that the format in use does not read
	map<LogicalTypeId, vector<UnreadColumn>> unread_columns;
	for (idx_t col_idx = 0; col_idx < data_chunk.ColumnCount(); col_idx++) {
		auto &cur_vector = data_chunk.data[col_idx];
		D_ASSERT(cur_vector.GetVectorType() == VectorType::FLAT_VECTOR);
		D_ASSERT(cur_vector.GetType() == LogicalType::VARCHAR);
		auto vector_data = FlatVector::GetData<string_t>(cur_vector);
		auto null_mask = FlatVector::ValidityMutable(cur_vector);
		auto &col_type_candidates = info_sql_types_candidates[col_idx];
		for (idx_t row_idx = start_idx_detection; row_idx < chunk_size; row_idx++) {
			// col_type_candidates can't be empty since anything in a CSV file should at least be a string
			// and we validate utf-8 compatibility when creating the type
			D_ASSERT(!col_type_candidates.empty());
			auto cur_top_candidate = col_type_candidates.back();
			// try cast from string to sql_type
			while (col_type_candidates.size() > 1) {
				const auto &sql_type = col_type_candidates.back();
				// try formatting for date types if the user did not specify one, and it starts with numeric
				// values.
				string separator;
				// If Value is not Null, Has a numeric date format, and the current investigated candidate is
				// either a timestamp or a date
				if (null_mask.RowIsValid(row_idx) && StartsWithNumericDate(separator, vector_data[row_idx]) &&
				    ((col_type_candidates.back().id() == LogicalTypeId::TIMESTAMP && !has_type.timestamp) ||
				     (col_type_candidates.back().id() == LogicalTypeId::DATE && !has_type.date))) {
					DetectDateAndTimeStampFormats(state_machine, sql_type, separator, vector_data[row_idx]);
				}
				// try cast from string to sql_type
				if (sql_type == LogicalType::VARCHAR) {
					// Nothing to convert it to
					continue;
				}
				if (CanYouCastIt(buffer_manager->context, vector_data[row_idx], sql_type, state_machine.dialect_options,
				                 !null_mask.RowIsValid(row_idx), state_machine.options.decimal_separator[0],
				                 state_machine.options.thousands_separator)) {
					break;
				}
				if ((sql_type.id() == LogicalTypeId::DATE || sql_type.id() == LogicalTypeId::TIMESTAMP) &&
				    StartsWithNumericDate(separator, vector_data[row_idx]) && ValidSeparator(separator)) {
					unread_columns[sql_type.id()].push_back({col_idx, separator});
				}
				D_ASSERT(cur_top_candidate.id() == LogicalTypeId::VARCHAR || col_type_candidates.size() > 1);
				if (row_idx != start_idx_detection &&
				    (cur_top_candidate == LogicalType::BOOLEAN || cur_top_candidate == LogicalType::DATE ||
				     cur_top_candidate == LogicalType::TIME ||
				     (cur_top_candidate == LogicalType::TIMESTAMP &&
				      col_type_candidates[col_type_candidates.size() - 2] != LogicalType::TIMESTAMP_TZ) ||
				     cur_top_candidate == LogicalType::TIMESTAMP_TZ)) {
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
		if (col_type_candidates.back().id() == LogicalTypeId::DATE) {
			has_type.date = true;
		}
		if (col_type_candidates.back().id() == LogicalTypeId::TIMESTAMP) {
			has_type.timestamp = true;
		}
	}
	return unread_columns;
}

// If we have a predefined date/timestamp format we set it
void CSVSniffer::SetUserDefinedDateTimeFormat(CSVStateMachine &candidate) const {
	const vector<LogicalTypeId> data_time_formats {LogicalTypeId::DATE, LogicalTypeId::TIMESTAMP};
	for (auto &date_time_format : data_time_formats) {
		auto &user_option = options.dialect_options.date_format.at(date_time_format);
		if (user_option.IsSetByUser()) {
			SetDateFormat(candidate, user_option.GetValue().format_specifier, date_time_format);
		}
	}
}
void CSVSniffer::DetectTypes() {
	idx_t min_varchar_cols = max_columns_found + 1;
	idx_t min_errors = NumericLimits<idx_t>::Maximum();
	vector<LogicalType> return_types;
	// The formats that a minimal sniff of the file has ruled out count again
	format_candidates.clear();
	original_format_candidates.clear();
	// check which info candidate leads to the minimum number of non-varchar columns...
	for (auto &candidate_cc : candidates) {
		auto &sniffing_state_machine = candidate_cc->GetStateMachine();
		unordered_map<idx_t, vector<LogicalType>> info_sql_types_candidates;
		for (idx_t i = 0; i < max_columns_found; i++) {
			info_sql_types_candidates[i] = sniffing_state_machine.options.auto_type_candidates;
		}
		D_ASSERT(max_columns_found > 0);

		// Set all return_types to VARCHAR, so we can do datatype detection based on VARCHAR values
		return_types.clear();
		return_types.assign(max_columns_found, LogicalType::VARCHAR);

		// Reset candidate for parsing
		auto candidate = candidate_cc->UpgradeToStringValueScanner();
		SetUserDefinedDateTimeFormat(*candidate->state_machine);
		// Parse chunk and read csv with info-candidate
		auto &data_chunk = candidate->ParseChunk().ToChunk();
		if (candidate->error_handler->AnyErrors() && !candidate->error_handler->HasError(MAXIMUM_LINE_SIZE) &&
		    !candidate->state_machine->options.ignore_errors.GetValue()) {
			continue;
		}
		idx_t start_idx_detection = 0;
		idx_t chunk_size = data_chunk.size();
		if (chunk_size > 1 &&
		    (!options.dialect_options.header.IsSetByUser() ||
		     (options.dialect_options.header.IsSetByUser() && options.dialect_options.header.GetValue()))) {
			// This means we have more than one row, hence we can use the first row to detect if we have a header
			start_idx_detection = 1;
		}
		// First line where we start our type detection
		const auto unread_columns =
		    SniffTypes(data_chunk, sniffing_state_machine, info_sql_types_candidates, start_idx_detection);

		// Count the number of varchar columns
		idx_t varchar_cols = 0;
		for (idx_t col = 0; col < info_sql_types_candidates.size(); col++) {
			auto &col_type_candidates = info_sql_types_candidates[col];
			// check the number of varchar columns
			const auto &col_type = col_type_candidates.back();
			if (col_type == LogicalType::VARCHAR) {
				varchar_cols++;
			}
		}

		// it's good if the dialect creates more non-varchar columns
		const bool has_less_varchar_cols = varchar_cols < min_varchar_cols;
		// but only if we sacrifice < 30% of best_num_cols.
		const bool acceptable_best_num_cols =
		    static_cast<double>(info_sql_types_candidates.size()) > static_cast<double>(max_columns_found) * 0.7;
		const idx_t number_of_errors = candidate->error_handler->GetSize();
		const bool better_strictness = best_candidate_is_strict ? !candidate->used_unstrictness : true;
		const bool acceptable_candidate = has_less_varchar_cols && acceptable_best_num_cols && better_strictness;
		// If we escaped an unquoted character when strict is false.
		if (!best_candidate ||
		    (acceptable_candidate && (!options.ignore_errors.GetValue() || number_of_errors < min_errors))) {
			min_errors = number_of_errors;
			best_header_row.clear();
			// we have a new best_options candidate
			best_candidate = std::move(candidate);
			min_varchar_cols = varchar_cols;
			best_candidate_is_strict = !best_candidate->used_unstrictness;
			best_sql_types_candidates_per_column_idx = info_sql_types_candidates;
			for (auto &format_candidate : format_candidates) {
				best_format_candidates[format_candidate.first] = format_candidate.second.format;
			}
			if (chunk_size > 0) {
				single_row_file = chunk_size == 1;
				for (idx_t col_idx = 0; col_idx < data_chunk.ColumnCount(); col_idx++) {
					auto &cur_vector = data_chunk.data[col_idx];
					auto vector_data = FlatVector::GetData<string_t>(cur_vector);
					auto null_mask = FlatVector::ValidityMutable(cur_vector);
					if (null_mask.RowIsValid(0)) {
						auto value = HeaderValue(vector_data[0]);
						best_header_row.push_back(value);
					} else {
						best_header_row.push_back({});
					}
				}
			}
			given_types = FindGivenTypes(best_header_row);
			RemoveMixedDateColumns(data_chunk, sniffing_state_machine, start_idx_detection);
			// The candidate is chosen by the types of the detection, and only then another format can read more of it
			format_moves = NarrowDateAndTimeStampFormats(data_chunk, sniffing_state_machine,
			                                             best_sql_types_candidates_per_column_idx, unread_columns,
			                                             best_header_row, start_idx_detection);
		}
	}
	if (!best_candidate) {
		DialectCandidates dialect_candidates(options.dialect_options.state_machine_options);
		auto error = CSVError::SniffingError(options, dialect_candidates.Print(), max_columns_found, set_columns, true);
		error_handler->Error(error, true);
	}
	// Assert that it's all good at this point.
	D_ASSERT(best_candidate && !best_format_candidates.empty());
}

} // namespace duckdb
