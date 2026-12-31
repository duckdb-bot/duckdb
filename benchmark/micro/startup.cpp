#include "benchmark_runner.hpp"
#include "duckdb_benchmark_macro.hpp"

using namespace duckdb;

DUCKDB_BENCHMARK(InMemoryCoreFunctionStartup, "[startup]")
void Load(DuckDBBenchmarkState *state) override {
}
void RunBenchmark(DuckDBBenchmarkState *state) override {
	DuckDB db(nullptr);
	Connection con(db);
	state->result = con.Query("SELECT list_sort([2,1])");
}
string VerifyResult(QueryResult *result) override {
	if (!result || result->HasError()) {
		return result ? result->GetError() : "No result";
	}
	if (result->RowCount() != 1 || result->ColumnCount() != 1 ||
	    result->Collection().GetValue(0, 0) != Value::LIST({Value(1), Value(2)})) {
		return "Expected the sorted list [1, 2]";
	}
	return string();
}
string BenchmarkInfo() override {
	return "Open an in-memory database and run a core function";
}
FINISH_BENCHMARK(InMemoryCoreFunctionStartup)

#define STARTUP_DATABASE_COUNT 100

DUCKDB_BENCHMARK(InMemoryDatabasesStartup, "[startup]")
void Load(DuckDBBenchmarkState *state) override {
}
void RunBenchmark(DuckDBBenchmarkState *state) override {
	vector<unique_ptr<DuckDB>> databases;
	vector<unique_ptr<Connection>> connections;
	for (idx_t i = 0; i < STARTUP_DATABASE_COUNT; i++) {
		DBConfig config;
		config.SetOptionByName("threads", Value::BIGINT(1));
		databases.push_back(make_uniq<DuckDB>(nullptr, &config));
		connections.push_back(make_uniq<Connection>(*databases.back()));
		auto result = connections.back()->Query("CREATE TABLE t1 (i1 INTEGER)");
		if (result->HasError()) {
			result->ThrowError();
		}
	}
}
string VerifyResult(QueryResult *result) override {
	return string();
}
string BenchmarkInfo() override {
	return "Open " + to_string(STARTUP_DATABASE_COUNT) +
	       " in-memory databases with one thread each, create a table in each and close them";
}
FINISH_BENCHMARK(InMemoryDatabasesStartup)
