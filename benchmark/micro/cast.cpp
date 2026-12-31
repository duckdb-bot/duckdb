#include "benchmark_runner.hpp"
#include "duckdb_benchmark_macro.hpp"
#include "duckdb/main/appender.hpp"

#include <random>

using namespace duckdb;

#define CAST_COUNT 10000000

DUCKDB_BENCHMARK(CastDateToString, "[cast]")
void Load(DuckDBBenchmarkState *state) override {
	std::uniform_int_distribution<> year_dist(1990, 2010), day_dist(1, 28), month_dist(1, 12);
	std::mt19937 gen;
	gen.seed(42);

	state->conn.Query("CREATE TABLE dates(d DATE);");
	Appender appender(state->conn, "dates");
	// insert the elements into the database
	for (int i = 0; i < CAST_COUNT; i++) {
		appender.AppendRow(Value::DATE(year_dist(gen), month_dist(gen), day_dist(gen)));
	}
}
string GetQuery() override {
	return "SELECT CAST(d AS VARCHAR) FROM dates";
}
string VerifyResult(QueryResult *result) override {
	if (result->HasError()) {
		return result->GetError();
	}
	return string();
}
string BenchmarkInfo() override {
	return "Cast date to string";
}
FINISH_BENCHMARK(CastDateToString)

DUCKDB_BENCHMARK(CastTimeToString, "[cast]")
void Load(DuckDBBenchmarkState *state) override {
	std::uniform_int_distribution<> hour_dist(0, 23), min_dist(0, 59);
	std::mt19937 gen;
	gen.seed(42);

	state->conn.Query("CREATE TABLE times(d TIME);");
	Appender appender(state->conn, "times");
	// insert the elements into the database
	for (int i = 0; i < CAST_COUNT; i++) {
		appender.AppendRow(Value::TIME(hour_dist(gen), min_dist(gen), min_dist(gen), 0));
	}
}
string GetQuery() override {
	return "SELECT CAST(d AS VARCHAR) FROM times";
}
string VerifyResult(QueryResult *result) override {
	if (result->HasError()) {
		return result->GetError();
	}
	return string();
}
string BenchmarkInfo() override {
	return "Cast time to string";
}
FINISH_BENCHMARK(CastTimeToString)

DUCKDB_BENCHMARK(CastTimestampToString, "[cast]")
void Load(DuckDBBenchmarkState *state) override {
	std::uniform_int_distribution<> year_dist(1990, 2010), day_dist(1, 28), month_dist(1, 12);
	std::uniform_int_distribution<> hour_dist(0, 23), min_dist(0, 59);
	std::mt19937 gen;
	gen.seed(42);

	state->conn.Query("CREATE TABLE timestamps(d TIMESTAMP);");
	Appender appender(state->conn, "timestamps");
	// insert the elements into the database
	for (int i = 0; i < CAST_COUNT; i++) {
		appender.AppendRow(Value::TIMESTAMP(year_dist(gen), month_dist(gen), day_dist(gen), hour_dist(gen),
		                                    min_dist(gen), min_dist(gen), 0));
	}
}
string GetQuery() override {
	return "SELECT CAST(d AS VARCHAR) FROM timestamps";
}
string VerifyResult(QueryResult *result) override {
	if (result->HasError()) {
		return result->GetError();
	}
	return string();
}
string BenchmarkInfo() override {
	return "Cast timestamp to string";
}
FINISH_BENCHMARK(CastTimestampToString)

#define VARIANT_TO_SQL_STRING_COUNT 1000

DUCKDB_BENCHMARK(VariantToSQLString, "[cast]")
//! An object, a list and an object that is nested ten levels deep
vector<Value> values;
vector<string> value_sql;

void Load(DuckDBBenchmarkState *state) override {
	auto result = state->conn.Query("SELECT {'a': 42, 'b': ['x', 'y'], 'c': {'d': 42, 'e': [1, 2, 3]}}::VARIANT, "
	                                "range(20)::VARIANT, "
	                                "{'a': {'a': {'a': {'a': {'a': {'a': {'a': {'a': {'a': {'a': 1}}}}}}}}}}::VARIANT");
	values.clear();
	for (idx_t col_idx = 0; col_idx < result->ColumnCount(); col_idx++) {
		values.push_back(result->Collection().GetValue(col_idx, 0));
	}
}
void RunBenchmark(DuckDBBenchmarkState *state) override {
	for (idx_t i = 0; i < VARIANT_TO_SQL_STRING_COUNT; i++) {
		value_sql.clear();
		for (auto &value : values) {
			value_sql.push_back(value.ToSQLString());
		}
	}
}
string VerifyResult(QueryResult *result) override {
	// the SQL has to give the values back
	DuckDB db(nullptr);
	Connection conn(db);
	for (idx_t i = 0; i < values.size(); i++) {
		auto read_back = conn.Query("SELECT " + value_sql[i]);
		if (read_back->HasError()) {
			return read_back->GetError();
		}
		if (read_back->Collection().GetValue(0, 0).ToString() != values[i].ToString()) {
			return "The SQL gives another value back: " + value_sql[i];
		}
	}
	return string();
}
string BenchmarkInfo() override {
	return "Write VARIANT objects and lists as SQL";
}
FINISH_BENCHMARK(VariantToSQLString)
