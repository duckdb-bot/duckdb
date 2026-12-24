#include "capi_tester.hpp"

using namespace duckdb;

static void SevenFunction(duckdb_function_info, duckdb_data_chunk input, duckdb_vector output) {
	auto data = static_cast<int64_t *>(duckdb_vector_get_data(output));
	const auto count = duckdb_data_chunk_get_size(input);
	for (idx_t i = 0; i < count; i++) {
		data[i] = 7;
	}
}

static void SevenStructFunction(duckdb_function_info, duckdb_data_chunk input, duckdb_vector output) {
	auto data = static_cast<int64_t *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(output, 0)));
	const auto count = duckdb_data_chunk_get_size(input);
	for (idx_t i = 0; i < count; i++) {
		data[i] = 7;
	}
}

//! Registers a scalar function without arguments that returns a STRUCT(a BIGINT) under the name of a state
static void RegisterNamedStructFunction(duckdb_connection connection, const char *name) {
	auto child_type = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
	const char *child_name = "a";
	auto type = duckdb_create_struct_type(&child_type, &child_name, 1);
	duckdb_logical_type_set_alias(type, "AGGREGATE_STATE");
	auto function = duckdb_create_scalar_function();
	duckdb_scalar_function_set_name(function, name);
	duckdb_scalar_function_set_return_type(function, type);
	duckdb_scalar_function_set_function(function, SevenStructFunction);
	REQUIRE(duckdb_register_scalar_function(connection, function) == DuckDBSuccess);
	duckdb_destroy_scalar_function(&function);
	duckdb_destroy_logical_type(&type);
	duckdb_destroy_logical_type(&child_type);
}

//! Registers a scalar function without arguments that returns a BIGINT under the given type name
static void RegisterNamedBigintFunction(duckdb_connection connection, const char *name, const char *type_name) {
	auto type = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
	duckdb_logical_type_set_alias(type, type_name);
	auto function = duckdb_create_scalar_function();
	duckdb_scalar_function_set_name(function, name);
	duckdb_scalar_function_set_return_type(function, type);
	duckdb_scalar_function_set_function(function, SevenFunction);
	REQUIRE(duckdb_register_scalar_function(connection, function) == DuckDBSuccess);
	duckdb_destroy_scalar_function(&function);
	duckdb_destroy_logical_type(&type);
}

//! The statement is refused by the binder because its argument only has the name of a state
static void RequireNoExportedState(CAPITester &tester, const string &query) {
	auto result = tester.Query(query);
	REQUIRE(result->HasError());
	const string error = result->ErrorMessage();
	INFO(query);
	INFO(error);
	REQUIRE(duckdb::StringUtil::Contains(error, "Binder Error"));
	REQUIRE(duckdb::StringUtil::Contains(error, "a type that only has the name AGGREGATE_STATE"));
}

TEST_CASE("Test that a type with only the name of an aggregate state is no aggregate state", "[capi]") {
	CAPITester tester;
	duckdb::unique_ptr<CAPIResult> result;
	REQUIRE(tester.OpenDatabase(nullptr));

	RegisterNamedBigintFunction(tester.connection, "mk_state", "AGGREGATE_STATE");
	RegisterNamedBigintFunction(tester.connection, "mk_other", "MY_TYPE");
	RegisterNamedStructFunction(tester.connection, "mk_struct_state");

	result = tester.Query("SELECT typeof(mk_state())");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<string>(0, 0) == "AGGREGATE_STATE");

	// another name is refused as before
	result = tester.Query("SELECT finalize(mk_other())");
	REQUIRE(result->HasError());
	REQUIRE(duckdb::StringUtil::Contains(result->ErrorMessage(), "Binder Error"));

	RequireNoExportedState(tester, "SELECT finalize(mk_state())");
	RequireNoExportedState(tester, "SELECT combine(mk_state(), mk_state())");
	RequireNoExportedState(tester, "SELECT combine_aggr(mk_state())");
	RequireNoExportedState(tester, "SELECT combine_aggr(mk_state(), 2)");
	RequireNoExportedState(tester, "SELECT finalize(combine_aggr(mk_state()))");
	RequireNoExportedState(tester, "SELECT finalize(any_value(mk_state()))");
	// whatever the type under the name is
	RequireNoExportedState(tester, "SELECT finalize(mk_struct_state())");
	RequireNoExportedState(tester, "SELECT combine(mk_struct_state(), mk_struct_state())");
	RequireNoExportedState(tester, "SELECT combine_aggr(mk_struct_state())");

	// a column of such a type
	REQUIRE_NO_FAIL(tester.Query("CREATE TABLE x AS SELECT mk_state() AS s FROM range(3)"));
	RequireNoExportedState(tester, "SELECT finalize(s) FROM x");
	RequireNoExportedState(tester, "SELECT combine_aggr(s) FROM x");
	REQUIRE_NO_FAIL(tester.Query("CREATE VIEW x_view AS SELECT s FROM x"));
	RequireNoExportedState(tester, "SELECT finalize(s) FROM x_view");
	RequireNoExportedState(tester, "PREPARE p AS SELECT finalize(s) FROM x");
	result = tester.Query("SELECT count(*) FROM x");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 3);

	// next to a state that was exported, on either side of combine, whether the layouts differ or not
	REQUIRE_NO_FAIL(tester.Query("CREATE TABLE avg_state AS SELECT avg(i) EXPORT_STATE AS s FROM range(5) t(i)"));
	REQUIRE_NO_FAIL(tester.Query("CREATE TABLE count_state AS SELECT count(*) EXPORT_STATE AS s FROM range(5)"));
	RequireNoExportedState(tester, "SELECT finalize(combine(s, mk_state())) FROM avg_state");
	RequireNoExportedState(tester, "SELECT finalize(combine(mk_state(), s)) FROM avg_state");
	RequireNoExportedState(tester, "SELECT finalize(combine(s, mk_state())) FROM count_state");
	RequireNoExportedState(tester, "SELECT finalize(combine(mk_state(), s)) FROM count_state");

	// a set operation does not cast a state that was exported to the type of the client
	result = tester.Query("SELECT finalize(s) FROM (SELECT mk_state() AS s UNION ALL SELECT s FROM count_state)");
	REQUIRE(result->HasError());
	REQUIRE(duckdb::StringUtil::Contains(result->ErrorMessage(), "Cannot cast an aggregate state to the state of a"));

	// a second argument without that name gets the error that it got before
	result = tester.Query("SELECT combine(s, 42::BIGINT) FROM count_state");
	REQUIRE(result->HasError());
	REQUIRE(duckdb::StringUtil::Contains(result->ErrorMessage(), "Cannot COMBINE aggregate states from different"));

	// states that were exported work as before
	result = tester.Query("SELECT finalize(s) FROM avg_state");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<double>(0, 0) == 2.0);
	result = tester.Query("SELECT finalize(combine(s, s)) FROM count_state");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 10);
	result = tester.Query("SELECT finalize(combine_aggr(s)) FROM count_state");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 5);
}

TEST_CASE("Test a registered type and a parameter with the name of an aggregate state", "[capi]") {
	CAPITester tester;
	duckdb::unique_ptr<CAPIResult> result;
	REQUIRE(tester.OpenDatabase(nullptr));

	// a type that a client registers under that name
	auto type = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
	duckdb_logical_type_set_alias(type, "AGGREGATE_STATE");
	REQUIRE(duckdb_register_logical_type(tester.connection, type, nullptr) == DuckDBSuccess);
	duckdb_destroy_logical_type(&type);
	RequireNoExportedState(tester, "SELECT finalize(1::AGGREGATE_STATE)");
	REQUIRE_NO_FAIL(tester.Query("CREATE TABLE registered (s AGGREGATE_STATE)"));
	REQUIRE_NO_FAIL(tester.Query("INSERT INTO registered VALUES (1)"));
	RequireNoExportedState(tester, "SELECT finalize(s) FROM registered");

	// a parameter whose struct type has that name
	auto child_type = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
	const char *child_name = "a";
	auto struct_type = duckdb_create_struct_type(&child_type, &child_name, 1);
	duckdb_logical_type_set_alias(struct_type, "AGGREGATE_STATE");
	auto child_value = duckdb_create_int64(7);
	auto struct_value = duckdb_create_struct_value(struct_type, &child_value);
	duckdb_prepared_statement prepared;
	REQUIRE(duckdb_prepare(tester.connection, "SELECT finalize(?)", &prepared) == DuckDBSuccess);
	REQUIRE(duckdb_bind_value(prepared, 1, struct_value) == DuckDBSuccess);
	duckdb_result prepared_result;
	REQUIRE(duckdb_execute_prepared(prepared, &prepared_result) == DuckDBError);
	const string error = duckdb_result_error(&prepared_result);
	REQUIRE(duckdb::StringUtil::Contains(error, "Binder Error"));
	REQUIRE(duckdb::StringUtil::Contains(error, "a type that only has the name AGGREGATE_STATE"));
	duckdb_destroy_result(&prepared_result);
	duckdb_destroy_prepare(&prepared);
	duckdb_destroy_value(&struct_value);
	duckdb_destroy_value(&child_value);
	duckdb_destroy_logical_type(&struct_type);
	duckdb_destroy_logical_type(&child_type);
}

TEST_CASE("Test a stored column that only has the name of an aggregate state", "[capi]") {
	auto path = TestCreatePath("capi_aggregate_state_name.db");
	TestDeleteFile(path);
	{
		CAPITester tester;
		REQUIRE(tester.OpenDatabase(path.c_str()));
		RegisterNamedBigintFunction(tester.connection, "mk_state", "AGGREGATE_STATE");
		REQUIRE_NO_FAIL(tester.Query("CREATE TABLE x AS SELECT mk_state() AS s FROM range(3)"));
	}
	// the file keeps the name, and a connection without the function of the client reads it
	CAPITester tester;
	duckdb::unique_ptr<CAPIResult> result;
	REQUIRE(tester.OpenDatabase(path.c_str()));
	result = tester.Query("SELECT typeof(s), s::BIGINT FROM x LIMIT 1");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<string>(0, 0) == "AGGREGATE_STATE");
	REQUIRE(result->Fetch<int64_t>(1, 0) == 7);
	RequireNoExportedState(tester, "SELECT finalize(s) FROM x");
	RequireNoExportedState(tester, "SELECT combine_aggr(s) FROM x");
	result = tester.Query("SELECT count(*) FROM x");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Fetch<int64_t>(0, 0) == 3);
}
