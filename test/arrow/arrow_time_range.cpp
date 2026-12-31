// Arrow scans of time32 and time64 arrays with values outside of a day, in rows that are read and in rows that are not.

#include "catch.hpp"

#include "arrow/arrow_test_helper.hpp"
#include "duckdb/common/adbc/single_batch_array_stream.hpp"

#include <string>
#include <vector>

using namespace duckdb;

namespace arrow_time_range_test {

void SetTimeFormat(ArrowSchema &schema, const char *format) {
	const string number_format = schema.format;
	if (number_format == "i" || number_format == "l") {
		schema.format = format;
	}
	for (int64_t i = 0; i < schema.n_children; i++) {
		SetTimeFormat(*schema.children[i], format);
	}
}

// Exports the column of the query to Arrow, turns its INTEGER or BIGINT values into times and scans it.
unique_ptr<QueryResult> ScanTimes(Connection &con, const string &query, const char *format = "tts",
                                  void (*change)(ArrowArray &) = nullptr) {
	auto rows = con.Query("SELECT * FROM (" + query + ") t(v)");
	REQUIRE_NO_FAIL(*rows);
	auto options = con.context->GetClientProperties();
	ArrowSchema schema {};
	ArrowConverter::ToArrowSchema(&schema, rows->GetTypes(), IdentifiersToStrings(rows->GetNames()), options);
	SetTimeFormat(schema, format);
	ArrowArray array {};
	ArrowConverter::ToArrowArray(*rows->Fetch(), &array, options, {});
	if (change) {
		change(*array.children[0]);
	}
	ArrowArrayStream stream {};
	AdbcError error {};
	REQUIRE(duckdb_adbc::BatchToArrayStream(&array, &schema, &stream, &error) == ADBC_STATUS_OK);
	ArrowTestHelper::CreateArrowScanView(con, ArrowTestHelper::ConstructArrowScan(stream), "times", true, true);
	return con.Query("SELECT v::VARCHAR FROM times");
}

// Hides the values of the second row behind a NULL.
void SetSecondRowNull(ArrowArray &array) {
	static const uint8_t VALIDITY[1] = {0xFD};
	array.buffers[0] = VALIDITY;
	array.null_count = 1;
}

// The end of a day and a time of 100 hours.
void SetTimesWithTimeZone(ArrowArray &array) {
	static const dtime_tz_t TIMES[2] = {dtime_tz_t(dtime_t(Interval::MICROS_PER_DAY), 0),
	                                    dtime_tz_t(dtime_t(100 * Interval::MICROS_PER_HOUR), 0)};
	array.buffers[1] = TIMES;
}

} // namespace arrow_time_range_test

using namespace arrow_time_range_test;

TEST_CASE("Arrow scan of times outside of a day", "[arrow]") {
	DuckDB db(nullptr);
	Connection con(db);
	struct TimeUnit {
		const char *format;
		const char *type;
		int64_t units_per_day;
	};
	const TimeUnit units[] = {{"tts", "INTEGER", 86400},
	                          {"ttm", "INTEGER", 86400000},
	                          {"ttu", "BIGINT", 86400000000},
	                          {"ttn", "BIGINT", 86400000000000}};
	for (auto &unit : units) {
		auto day = to_string(unit.units_per_day);
		auto result = ScanTimes(con, "SELECT unnest([0, " + day + "]::" + unit.type + "[])", unit.format);
		REQUIRE(CHECK_COLUMN(result, 0, {"00:00:00", "24:00:00"}));
		for (auto value : {string("-1"), to_string(unit.units_per_day + 1)}) {
			result = ScanTimes(con, "SELECT unnest([0, " + value + "]::" + unit.type + "[])", unit.format);
			REQUIRE_THAT(result->GetError(), Catch::Contains("Conversion Error: Invalid TIME value " + value));
			REQUIRE_NO_FAIL(con.Query("SELECT 42"));
			// a NULL can have any value
			result =
			    ScanTimes(con, "SELECT unnest([0, " + value + "]::" + unit.type + "[])", unit.format, SetSecondRowNull);
			REQUIRE(CHECK_COLUMN(result, 0, {"00:00:00", Value()}));
		}
	}
}

TEST_CASE("Arrow scan of times with a time zone outside of a day", "[arrow]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET arrow_lossless_conversion = true"));
	auto values = "SELECT unnest(['01:00:00+00', '02:00:00+00']::TIMETZ[])";
	auto result = ScanTimes(con, values, "tts", SetTimesWithTimeZone);
	REQUIRE_THAT(result->GetError(), Catch::Contains("Invalid TIME value 360000000000 in Arrow array"));
	result = ScanTimes(con, values, "tts", [](ArrowArray &array) {
		SetTimesWithTimeZone(array);
		SetSecondRowNull(array);
	});
	REQUIRE(CHECK_COLUMN(result, 0, {"24:00:00+00", Value()}));
}

TEST_CASE("Arrow scan of nested times outside of a day in rows that are not read", "[arrow]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET arrow_output_version = '1.4'"));
	for (auto list_view : {"false", "true"}) {
		REQUIRE_NO_FAIL(con.Query(string("SET arrow_output_list_view = ") + list_view));
		struct NestedValue {
			const char *prefix;
			const char *suffix;
			const char *text_prefix;
			const char *text_suffix;
		};
		const NestedValue nested_values[] = {{"[", "]", "['", "']"},
		                                     {"[NULL, [", "]]", "[NULL, ['", "']]"},
		                                     {"[{'a': ", "}]", "[{'a': '", "'}]"},
		                                     {"[NULL, [", "]::INTEGER[1]]", "[NULL, ['", "']]"},
		                                     {"[", "]::INTEGER[1]", "['", "']"},
		                                     {"[[", "]]::INTEGER[][1]", "[['", "']]"},
		                                     {"{'a': ", "}", "{'a': '", "'}"},
		                                     {"{'a': [", "]}", "{'a': ['", "']}"},
		                                     {"MAP {1::TINYINT: ", "}", "{1='", "'}"}};
		for (auto &nested : nested_values) {
			auto values = string("SELECT unnest([") + nested.prefix + "1" + nested.suffix + ", " + nested.prefix +
			              "-1" + nested.suffix + "])";
			auto result = ScanTimes(con, values);
			REQUIRE_THAT(result->GetError(), Catch::Contains("Invalid TIME value -1 in Arrow array"));
			result = ScanTimes(con, values, "tts", SetSecondRowNull);
			auto expected = string(nested.text_prefix) + "00:00:01" + nested.text_suffix;
			REQUIRE(CHECK_COLUMN(result, 0, {expected, Value()}));
		}
		// the elements of a NULL list can fill whole words of the validity mask
		for (auto size : {"63", "191", "300"}) {
			auto result = ScanTimes(con, string("SELECT [[1], list_resize([-1], ") + size + ", -1), [2]]", "tts",
			                        [](ArrowArray &array) { SetSecondRowNull(*array.children[0]); });
			REQUIRE(CHECK_COLUMN(result, 0, {"[['00:00:01'], NULL, ['00:00:02']]"}));
		}
	}

	// the lists of a view can skip an element, overlap and have any order
	auto result = ScanTimes(con, "SELECT [[1, -1], [2, 3], [4]]", "tts", [](ArrowArray &array) {
		static const int32_t OFFSETS[3] = {2, 3, 0};
		static const int32_t SIZES[3] = {3, 1, 1};
		array.children[0]->buffers[1] = OFFSETS;
		array.children[0]->buffers[2] = SIZES;
	});
	REQUIRE(CHECK_COLUMN(result, 0, {"[['00:00:02', '00:00:03', '00:00:04'], ['00:00:03'], ['00:00:01']]"}));

	// a member of a union can have any value in the rows of another member
	auto unions = "SELECT unnest([union_value(t := 1)::UNION(t INTEGER, s VARCHAR), union_value(s := 'x')])";
	result = ScanTimes(con, unions, "tts", [](ArrowArray &array) {
		static const int32_t TIMES[2] = {1, -1};
		array.children[0]->buffers[1] = TIMES;
		array.children[0]->null_count = 0;
	});
	REQUIRE(CHECK_COLUMN(result, 0, {"00:00:01", "x"}));
}
