// Arrow scans of a record batch that begins at an offset and has a validity bitmap of its own, over several vectors.

#include "catch.hpp"

#include "arrow/arrow_test_helper.hpp"
#include "duckdb/common/adbc/single_batch_array_stream.hpp"
#include "duckdb/common/string_util.hpp"

#include <functional>
#include <string>
#include <vector>

using namespace duckdb;

namespace arrow_record_batch_offset_test {

const idx_t ROWS = 5000;

// The rows from begin to end, with_nulls for a batch whose bitmap marks each row at 4 above a multiple of 8
string Columns(idx_t begin, idx_t end, bool with_nulls) {
	string null_row = with_nulls ? "i % 8 = 4" : "false";
	string mood = "['sad', 'ok', 'happy'][i % 3 + 1]::mood";
	string number_or_text = "CASE WHEN i % 2 = 0 THEN i::UNION(n BIGINT, s VARCHAR) "
	                        "ELSE ('u' || i)::UNION(n BIGINT, s VARCHAR) END";
	vector<string> columns;
	for (auto &column : vector<string> {"i", "'v' || i", "CASE WHEN i % 5 = 0 THEN NULL ELSE 's' || i END",
	                                    "[i, i + 1]", "{'a': i, 'b': 'w' || i, 'm': " + mood + "}",
	                                    "map([i], ['m' || i])", "[i, i + 1]::BIGINT[2]", mood, number_or_text}) {
		auto name = "c" + to_string(columns.size());
		columns.push_back("CASE WHEN " + null_row + " THEN NULL ELSE " + column + " END AS " + name);
	}
	return "SELECT " + StringUtil::Join(columns, ", ") + " FROM range(" + to_string(begin) + ", " + to_string(end) +
	       ") t(i)";
}

// Exports all rows as one Arrow array, changes the record batch and scans it once, into the table scanned.
unique_ptr<QueryResult> ScanBatch(Connection &con, const std::function<void(ArrowArray &)> &change) {
	auto rows = con.Query(Columns(0, ROWS, false));
	REQUIRE_NO_FAIL(*rows);
	auto options = con.context->GetClientProperties();
	ArrowSchema schema {};
	ArrowConverter::ToArrowSchema(&schema, rows->GetTypes(), IdentifiersToStrings(rows->GetNames()), options);
	DataChunk all_rows;
	all_rows.Initialize(Allocator::DefaultAllocator(), rows->GetTypes(), ROWS);
	while (true) {
		auto chunk = rows->Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		all_rows.Append(*chunk);
	}
	REQUIRE(all_rows.size() == ROWS);
	ArrowArray array {};
	ArrowConverter::ToArrowArray(all_rows, &array, options, {});
	change(array);
	ArrowArrayStream stream {};
	AdbcError error {};
	REQUIRE(duckdb_adbc::BatchToArrayStream(&array, &schema, &stream, &error) == ADBC_STATUS_OK);
	ArrowTestHelper::CreateArrowScanView(con, ArrowTestHelper::ConstructArrowScan(stream), "batch", true, true);
	return con.Query("CREATE OR REPLACE TABLE scanned AS SELECT * FROM batch");
}

// Whether the scanned rows are the expected rows, counted with duplicates.
bool SameRows(Connection &con, const string &expected) {
	string scanned = "SELECT * FROM scanned";
	auto result = con.Query("SELECT (SELECT count(*) FROM (" + scanned + " EXCEPT ALL " + expected +
	                        ")) + (SELECT count(*) FROM (" + expected + " EXCEPT ALL " + scanned + "))");
	return CHECK_COLUMN(result, 0, {0});
}

} // namespace arrow_record_batch_offset_test

using namespace arrow_record_batch_offset_test;

TEST_CASE("Arrow scan of a record batch with an offset and a validity bitmap", "[arrow]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')"));
	// the bit of a row is clear when its place in the columns is 4 above a multiple of 8
	std::vector<uint8_t> validity(ROWS / 8 + 1, 0xEF);

	SECTION("the batch ends before its columns") {
		auto result = ScanBatch(con, [](ArrowArray &array) { array.length = 4500; });
		REQUIRE(CHECK_COLUMN(result, 0, {4500}));
		REQUIRE(SameRows(con, Columns(0, 4500, false)));
	}
	SECTION("the batch begins at an offset") {
		auto result = ScanBatch(con, [](ArrowArray &array) {
			array.offset = 3;
			array.length = 4500;
		});
		REQUIRE(CHECK_COLUMN(result, 0, {4500}));
		REQUIRE(SameRows(con, Columns(3, 4503, false)));
	}
	SECTION("the batch is empty behind the last row of its columns") {
		auto result = ScanBatch(con, [](ArrowArray &array) {
			array.offset = ROWS;
			array.length = 0;
		});
		REQUIRE(CHECK_COLUMN(result, 0, {0}));
	}
	SECTION("the batch marks rows as NULL") {
		auto result = ScanBatch(con, [&](ArrowArray &array) {
			array.buffers[0] = validity.data();
			array.null_count = ROWS / 8;
		});
		REQUIRE(CHECK_COLUMN(result, 0, {5000}));
		REQUIRE(SameRows(con, Columns(0, ROWS, true)));
		// such a row is NULL in every column, with the field of a struct and the tag and the member of a union
		result = con.Query("SELECT count(*) FROM scanned WHERE c0 IS NULL AND c1 IS NULL AND c2 IS NULL AND "
		                   "c3 IS NULL AND c4 IS NULL AND c4.m IS NULL AND c5 IS NULL AND c6 IS NULL AND "
		                   "c7 IS NULL AND c8 IS NULL AND union_tag(c8) IS NULL AND c8.n IS NULL");
		REQUIRE(CHECK_COLUMN(result, 0, {625}));
	}
	SECTION("the batch begins at an offset and marks rows as NULL") {
		auto result = ScanBatch(con, [&](ArrowArray &array) {
			array.offset = 3;
			array.length = 4500;
			array.buffers[0] = validity.data();
			array.null_count = -1;
		});
		REQUIRE(CHECK_COLUMN(result, 0, {4500}));
		REQUIRE(SameRows(con, Columns(3, 4503, true)));
	}
	SECTION("the columns end before the batch that begins at an offset") {
		auto result = ScanBatch(con, [](ArrowArray &array) { array.offset = 1; });
		REQUIRE_THAT(result->GetError(), Catch::Contains("array is shorter than the offset and length"));
	}
}
