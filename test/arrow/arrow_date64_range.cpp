// Arrow scans of date64 arrays whose day does not fit in a DATE, in rows that are read and in rows that are NULL.

#include "catch.hpp"

#include "arrow/arrow_test_helper.hpp"
#include "duckdb/common/adbc/single_batch_array_stream.hpp"

#include <string>

using namespace duckdb;

namespace arrow_date64_range_test {

// Exports the BIGINT column of the query to Arrow, declares its values as date64 and scans it.
unique_ptr<QueryResult> ScanDates(Connection &con, const string &query, void (*change)(ArrowArray &) = nullptr) {
	auto rows = con.Query("SELECT * FROM (" + query + ") t(v)");
	REQUIRE_NO_FAIL(*rows);
	auto options = con.context->GetClientProperties();
	ArrowSchema schema {};
	ArrowConverter::ToArrowSchema(&schema, rows->GetTypes(), IdentifiersToStrings(rows->GetNames()), options);
	REQUIRE(string(schema.children[0]->format) == "l");
	schema.children[0]->format = "tdm";
	// one array for all chunks
	ArrowAppender appender(rows->GetTypes(), rows->RowCount(), options, {});
	while (auto chunk = rows->Fetch()) {
		appender.Append(*chunk, 0, chunk->size(), chunk->size());
	}
	ArrowArray array = appender.Finalize();
	if (change) {
		change(*array.children[0]);
	}
	ArrowArrayStream stream {};
	AdbcError error {};
	REQUIRE(duckdb_adbc::BatchToArrayStream(&array, &schema, &stream, &error) == ADBC_STATUS_OK);
	ArrowTestHelper::CreateArrowScanView(con, ArrowTestHelper::ConstructArrowScan(stream), "dates", true, true);
	return con.Query("SELECT v::VARCHAR FROM dates");
}

// Hides the value of the second row behind a NULL.
void SetSecondRowNull(ArrowArray &array) {
	static const uint8_t VALIDITY[1] = {0xFD};
	array.buffers[0] = VALIDITY;
	array.null_count = 1;
}

} // namespace arrow_date64_range_test

using namespace arrow_date64_range_test;

TEST_CASE("Arrow scan of date64 values whose day is outside of the range of DATE", "[arrow]") {
	DuckDB db(nullptr);
	Connection con(db);
	const string day = "86400000::BIGINT";

	// the days of a DATE to its last one in either direction, and the two days that stand for infinity
	auto result = ScanDates(con, "SELECT unnest([0, -" + day + ", 2147483646 * " + day + ", -2147483646 * " + day +
	                                 ", 2147483647 * " + day + ", -2147483647 * " + day + "]::BIGINT[])");
	REQUIRE(CHECK_COLUMN(result, 0,
	                     {"1970-01-01", "1969-12-31", "5881580-07-10", "5877642-06-25 (BC)", "infinity", "-infinity"}));
	REQUIRE(result->RowCount() == 6);

	// a part of a day is cut off towards 1970, also in the last milliseconds that still fit in either direction
	result = ScanDates(con, "SELECT unnest([-1, -86399999, -86400001, -2147483648 * " + day +
	                            ", -185542587273599999, 185542587187199999]::BIGINT[])");
	REQUIRE(CHECK_COLUMN(
	    result, 0, {"1970-01-01", "1970-01-01", "1969-12-31", "5877642-06-23 (BC)", "5877642-06-23 (BC)", "infinity"}));
	REQUIRE(result->RowCount() == 6);

	// a day that needs more than 32 bits is refused with its value, and the connection goes on
	const string values[] = {"4294967296 * " + day, "2147483648 * " + day, "-2147483649 * " + day,
	                         "-9223372036854775808", "9223372036854775807"};
	const string errors[] = {"371085174374400000", "185542587187200000", "-185542587273600000", "-9223372036854775808",
	                         "9223372036854775807"};
	for (idx_t i = 0; i < 5; i++) {
		result = ScanDates(con, "SELECT unnest([0, " + values[i] + "]::BIGINT[])");
		REQUIRE_THAT(result->GetError(), Catch::Contains("Conversion Error: Invalid DATE value " + errors[i]));
		REQUIRE_NO_FAIL(con.Query("SELECT 42"));
		// a NULL can have any value
		result = ScanDates(con, "SELECT unnest([0, " + values[i] + "]::BIGINT[])", SetSecondRowNull);
		REQUIRE(CHECK_COLUMN(result, 0, {"1970-01-01", Value()}));
		REQUIRE(result->RowCount() == 2);
	}
}
