#include "capi_tester.hpp"

using namespace duckdb;

// Casts VARCHAR to STRUCT(a BIGINT) and refuses negative numbers. It reports the error for the batch and returns
// false, as a plain CAST expects, without marking a row and without a look at the cast mode
static bool RefuseNegativeWithoutRow(duckdb_function_info info, idx_t count, duckdb_vector input,
                                     duckdb_vector output) {
	const auto source = static_cast<duckdb_string_t *>(duckdb_vector_get_data(input));
	const auto target = static_cast<int64_t *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(output, 0)));
	const auto validity = duckdb_vector_get_validity(input);
	for (idx_t i = 0; i < count; i++) {
		if (validity && !duckdb_validity_row_is_valid(validity, i)) {
			continue;
		}
		const auto value = std::stoll(string(duckdb_string_t_data(&source[i]), duckdb_string_t_length(source[i])));
		if (value < 0) {
			duckdb_cast_function_set_error(info, "the registered cast refuses a negative value");
			return false;
		}
		target[i] = value;
	}
	return true;
}

// The same cast, marking every refused row and converting the others
static bool RefuseNegativeMarkingRows(duckdb_function_info info, idx_t count, duckdb_vector input,
                                      duckdb_vector output) {
	const auto source = static_cast<duckdb_string_t *>(duckdb_vector_get_data(input));
	const auto target = static_cast<int64_t *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(output, 0)));
	const auto validity = duckdb_vector_get_validity(input);
	bool converted = true;
	for (idx_t i = 0; i < count; i++) {
		if (validity && !duckdb_validity_row_is_valid(validity, i)) {
			continue;
		}
		const auto value = std::stoll(string(duckdb_string_t_data(&source[i]), duckdb_string_t_length(source[i])));
		if (value < 0) {
			duckdb_cast_function_set_row_error(info, "the registered cast refuses a negative value", i, output);
			converted = false;
			continue;
		}
		target[i] = value;
	}
	return converted;
}

// The same cast once more, which returns false for a negative number and says nothing
static bool RefuseNegativeSilently(duckdb_function_info, idx_t count, duckdb_vector input, duckdb_vector output) {
	const auto source = static_cast<duckdb_string_t *>(duckdb_vector_get_data(input));
	const auto target = static_cast<int64_t *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(output, 0)));
	const auto validity = duckdb_vector_get_validity(input);
	for (idx_t i = 0; i < count; i++) {
		if (validity && !duckdb_validity_row_is_valid(validity, i)) {
			continue;
		}
		const auto value = std::stoll(string(duckdb_string_t_data(&source[i]), duckdb_string_t_length(source[i])));
		if (value < 0) {
			return false;
		}
		target[i] = value;
	}
	return true;
}

static void RegisterRefusingCast(duckdb_connection connection, duckdb_cast_function_t function) {
	auto source = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
	auto member = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
	const char *member_name = "a";
	auto target = duckdb_create_struct_type(&member, &member_name, 1);
	auto cast = duckdb_create_cast_function();
	duckdb_cast_function_set_source_type(cast, source);
	duckdb_cast_function_set_target_type(cast, target);
	duckdb_cast_function_set_function(cast, function);
	REQUIRE(duckdb_register_cast_function(connection, cast) == DuckDBSuccess);
	duckdb_destroy_cast_function(&cast);
	duckdb_destroy_logical_type(&source);
	duckdb_destroy_logical_type(&member);
	duckdb_destroy_logical_type(&target);
}

TEST_CASE("Test CSV reads through a registered cast that fails without marking a row", "[capi]") {
	const auto small_file = TestCreatePath("capi_cast_refused_small.csv");
	const auto large_file = TestCreatePath("capi_cast_refused_large.csv");
	const auto clean_file = TestCreatePath("capi_cast_refused_clean.csv");
	const auto wide_file = TestCreatePath("capi_cast_refused_wide.csv");
	const string options = ", header = false, auto_detect = false";
	const auto typed_read = [&](const string &file, const string &more) {
		return "SELECT count(v.a), sum(v.a) FROM read_csv('" + file + "', columns = {'v': 'STRUCT(a BIGINT)'}" +
		       options + more + ")";
	};
	const auto cast_read = [&](const string &file) {
		return "SELECT CAST(v AS STRUCT(a BIGINT)) FROM read_csv('" + file + "', columns = {'v': 'VARCHAR'}" + options +
		       ")";
	};
	// the column with the cast is the second of three
	const auto wide_read = [&](const string &select_list) {
		return "SELECT " + select_list + " FROM read_csv('" + wide_file +
		       "', columns = {'k': 'VARCHAR', 'v': 'STRUCT(a BIGINT)', 'w': 'VARCHAR'}" + options + ")";
	};

	{
		CAPITester tester;
		duckdb::unique_ptr<CAPIResult> result;
		REQUIRE(tester.OpenDatabase(nullptr));
		REQUIRE_NO_FAIL(
		    tester.Query("COPY (SELECT * FROM (VALUES (1), (-2), (3))) TO '" + small_file + "' (HEADER false)"));
		// the refused value is in the second chunk of the file
		REQUIRE_NO_FAIL(
		    tester.Query("COPY (SELECT CASE WHEN i = 3000 THEN -i ELSE i END FROM range(1, 5001) t(i)) TO '" +
		                 large_file + "' (HEADER false)"));
		REQUIRE_NO_FAIL(
		    tester.Query("COPY (SELECT i FROM range(1, 5001) t(i)) TO '" + clean_file + "' (HEADER false)"));
		REQUIRE_NO_FAIL(
		    tester.Query("COPY (SELECT * FROM (VALUES ('k1', 1, 'w1'), ('k2', -2, 'w2'), ('k3', 3, 'w3'))) TO '" +
		                 wide_file + "' (HEADER false)"));
		RegisterRefusingCast(tester.connection, RefuseNegativeWithoutRow);

		// no row is marked, so the reader has no line to name and none to skip. It reports the error of the cast
		for (auto &file : {small_file, large_file}) {
			for (auto &query : {typed_read(file, ""), typed_read(file, ", ignore_errors = true"),
			                    typed_read(file, ", store_rejects = true"), cast_read(file)}) {
				result = tester.Query(query);
				REQUIRE_FAIL(result);
				REQUIRE(result->ErrorType() == DUCKDB_ERROR_CONVERSION);
				REQUIRE_THAT(result->ErrorMessage(), Catch::Matchers::Contains("Could not convert column \"v\""));
				REQUIRE_THAT(result->ErrorMessage(), Catch::Matchers::Contains("capi_cast_refused_"));
				REQUIRE_THAT(result->ErrorMessage(), Catch::Matchers::Contains("to 'STRUCT(a BIGINT)'"));
				REQUIRE_THAT(result->ErrorMessage(),
				             Catch::Matchers::Contains("the registered cast refuses a negative value"));
				// the database is still in use
				result = tester.Query("SELECT 42");
				REQUIRE_NO_FAIL(*result);
				REQUIRE(result->Fetch<int64_t>(0, 0) == 42);
			}
		}

		// the error names the column of the file, whichever columns the query reads
		for (auto &query : {wide_read("*"), wide_read("v"), wide_read("w, v"), wide_read("v, k")}) {
			result = tester.Query(query);
			REQUIRE_FAIL(result);
			REQUIRE(result->ErrorType() == DUCKDB_ERROR_CONVERSION);
			REQUIRE_THAT(result->ErrorMessage(), Catch::Matchers::Contains("Could not convert column \"v\""));
		}
		// a query that does not read the column does not call the cast
		result = tester.Query(wide_read("k, w"));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->row_count() == 3);

		// a file that the cast accepts is read
		result = tester.Query(typed_read(clean_file, ""));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Fetch<int64_t>(0, 0) == 5000);
		REQUIRE(result->Fetch<int64_t>(1, 0) == 12502500);
	}

	{
		// a cast that fails without a message gets one
		CAPITester tester;
		duckdb::unique_ptr<CAPIResult> result;
		REQUIRE(tester.OpenDatabase(nullptr));
		RegisterRefusingCast(tester.connection, RefuseNegativeSilently);
		for (auto &query : {typed_read(small_file, ""), typed_read(small_file, ", ignore_errors = true")}) {
			result = tester.Query(query);
			REQUIRE_FAIL(result);
			REQUIRE(result->ErrorType() == DUCKDB_ERROR_CONVERSION);
			REQUIRE_THAT(result->ErrorMessage(), Catch::Matchers::Contains("Could not convert column \"v\""));
			REQUIRE_THAT(result->ErrorMessage(), Catch::Matchers::Contains("the cast failed without a message"));
			result = tester.Query("SELECT 42");
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Fetch<int64_t>(0, 0) == 42);
		}
	}

	// a cast that marks the rows it refuses gets its line named, and the row skipped on request
	CAPITester tester;
	duckdb::unique_ptr<CAPIResult> result;
	REQUIRE(tester.OpenDatabase(nullptr));
	RegisterRefusingCast(tester.connection, RefuseNegativeMarkingRows);
	result = tester.Query(typed_read(small_file, ""));
	REQUIRE_FAIL(result);
	REQUIRE_THAT(result->ErrorMessage(), Catch::Matchers::Contains("CSV Error on Line: 2"));
	result = tester.Query(typed_read(small_file, ", ignore_errors = true"));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 2);
	REQUIRE(result->Fetch<int64_t>(1, 0) == 4);
	result = tester.Query(typed_read(large_file, ", ignore_errors = true"));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 4999);
	REQUIRE(result->Fetch<int64_t>(1, 0) == 12499500);
}

TEST_CASE("Test CSV rejects of a registered cast that marks the rows it refuses", "[capi]") {
	const auto file = TestCreatePath("capi_cast_marked_rejects.csv");
	CAPITester tester;
	duckdb::unique_ptr<CAPIResult> result;
	REQUIRE(tester.OpenDatabase(nullptr));
	REQUIRE_NO_FAIL(tester.Query("COPY (SELECT * FROM (VALUES (1), (-2), (3))) TO '" + file + "' (HEADER false)"));
	RegisterRefusingCast(tester.connection, RefuseNegativeMarkingRows);

	// the marked row is stored as a reject and the other rows are returned
	result = tester.Query("SELECT count(*), count(v.a), sum(v.a) FROM read_csv('" + file +
	                      "', columns = {'v': 'STRUCT(a BIGINT)'}, header = false, auto_detect = false, "
	                      "store_rejects = true)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 2);
	REQUIRE(result->Fetch<int64_t>(1, 0) == 2);
	REQUIRE(result->Fetch<int64_t>(2, 0) == 4);
	result = tester.Query("SELECT line, column_name, error_type::VARCHAR, csv_line FROM reject_errors");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->row_count() == 1);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 2);
	REQUIRE(result->Fetch<string>(1, 0) == "v");
	REQUIRE(result->Fetch<string>(2, 0) == "CAST");
	REQUIRE(result->Fetch<string>(3, 0) == "-2");
}
