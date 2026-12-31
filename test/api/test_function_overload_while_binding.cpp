#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/function/table_function_input.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension/linked_extension_registry.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "test_helpers.hpp"

#include <thread>

using namespace duckdb;

namespace {

//! The overloads that binding inner_function adds
unique_ptr<ScalarFunction> pending_overload;
unique_ptr<TableFunction> pending_table_overload;

void AddOneFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<int32_t, int32_t>(args.data[0], result, args.size(),
	                                         [](int32_t input) { return input + 1; });
}

void EchoFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(args.data[0]);
}

void DuckFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value("duck"), count_t(args.size()));
}

//! A table function that returns its argument as a single row
struct ArgumentRowBindData : public TableFunctionData {
	Value argument;
};

struct ArgumentRowState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> ArgumentRowBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ArgumentRowBindData>();
	result->argument = input.inputs[0];
	return_types.push_back(result->argument.type());
	names.emplace_back("argument");
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> ArgumentRowInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<ArgumentRowState>();
}

void ArgumentRowScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ArgumentRowState>();
	if (state.done) {
		return;
	}
	output.data[0].Reference(input.bind_data->Cast<ArgumentRowBindData>().argument, count_t(1));
	output.SetChildCardinality(1);
	state.done = true;
}

void RegisterFunction(DatabaseInstance &db, ScalarFunction function) {
	ExtensionLoader loader(db, "overload_test");
	loader.RegisterFunction(std::move(function));
}

void RegisterFunction(DatabaseInstance &db, TableFunction function) {
	ExtensionLoader loader(db, "overload_test");
	loader.RegisterFunction(std::move(function));
}

//! Registers a function in a transaction of the connection, as the C API does
void RegisterInTransaction(Connection &con, CreateFunctionInfo &info) {
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

void RegisterFunction(Connection &con, ScalarFunction function) {
	CreateScalarFunctionInfo info(std::move(function));
	RegisterInTransaction(con, info);
}

void RegisterFunction(Connection &con, TableFunction function) {
	CreateTableFunctionInfo info(std::move(function));
	RegisterInTransaction(con, info);
}

// Adds the pending overloads while a call that they overload is bound, as autoloading an extension does
unique_ptr<FunctionData> RegisterOverloadBind(BindScalarFunctionInput &input) {
	auto &db = DatabaseInstance::GetDatabase(input.GetClientContext());
	if (pending_overload) {
		auto overload = std::move(*pending_overload);
		pending_overload.reset();
		RegisterFunction(db, std::move(overload));
	}
	if (pending_table_overload) {
		auto overload = std::move(*pending_table_overload);
		pending_table_overload.reset();
		RegisterFunction(db, std::move(overload));
	}
	return nullptr;
}

unique_ptr<ScalarFunction> EchoOverload(const string &name, vector<LogicalType> arguments = {LogicalType::VARCHAR}) {
	return make_uniq<ScalarFunction>(Identifier(name), std::move(arguments), LogicalType::VARCHAR, EchoFunction);
}

unique_ptr<TableFunction> ArgumentRowOverload(const string &name, vector<LogicalType> arguments) {
	return make_uniq<TableFunction>(Identifier(name), std::move(arguments), ArgumentRowScan, ArgumentRowBind,
	                                ArgumentRowInit);
}

//! Registers outer_function(INTEGER), outer_table_function(INTEGER), and inner_function() whose bind adds the pending
//! overloads
void RegisterTestFunctions(DuckDB &db) {
	RegisterFunction(*db.instance,
	                 ScalarFunction("outer_function", {LogicalType::INTEGER}, LogicalType::INTEGER, AddOneFunction));
	RegisterFunction(*db.instance, std::move(*ArgumentRowOverload("outer_table_function", {LogicalType::INTEGER})));
	ScalarFunction inner("inner_function", {}, LogicalType::VARCHAR, DuckFunction);
	inner.SetBindCallback(RegisterOverloadBind);
	RegisterFunction(*db.instance, std::move(inner));
}

//! Opens a database that autoloads the extensions linked into this binary instead of loading them
unique_ptr<DuckDB> OpenWithoutLoadedExtensions() {
	DBConfig config;
	config.options.load_extensions = false;
	config.SetOptionByName("autoload_known_extensions", true);
	config.SetOptionByName("autoinstall_known_extensions", false);
	return make_uniq<DuckDB>(nullptr, &config);
}

//! Adds overloads of a new function from several threads, one of them in a transaction and the others as extensions do
template <class FUNCTION_SET, class MAKE_OVERLOAD>
void AddOverloadsFromThreads(Connection &con, const string &name, MAKE_OVERLOAD make_overload) {
	constexpr idx_t THREAD_COUNT = 3;
	// copying this many overloads takes long enough for the threads to meet
	constexpr idx_t OVERLOAD_COUNT = 200;
	auto &db = *con.context->db;
	auto overload_with_arguments = [&](idx_t argument_count) {
		return *make_overload(name, vector<LogicalType>(argument_count, LogicalType::VARCHAR));
	};
	FUNCTION_SET functions {Identifier(name)};
	for (idx_t argument_count = 1; argument_count <= OVERLOAD_COUNT; argument_count++) {
		functions.AddFunction(overload_with_arguments(argument_count));
	}
	ExtensionLoader(db, "overload_test").RegisterFunction(std::move(functions));

	vector<string> errors(THREAD_COUNT);
	vector<std::thread> threads;
	for (idx_t thread_idx = 0; thread_idx < THREAD_COUNT; thread_idx++) {
		threads.emplace_back([&, thread_idx]() {
			auto overload = overload_with_arguments(OVERLOAD_COUNT + 1 + thread_idx);
			try {
				if (thread_idx == 0) {
					RegisterFunction(con, std::move(overload));
				} else {
					RegisterFunction(db, std::move(overload));
				}
			} catch (const std::exception &ex) {
				errors[thread_idx] = ErrorData(ex).Message();
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}

	// an overload is either there or its thread got an error
	auto overload_count = OVERLOAD_COUNT;
	for (auto &error : errors) {
		if (error.empty()) {
			overload_count++;
		} else {
			REQUIRE_THAT(error, Catch::Contains("write-write conflict"));
		}
	}
	auto result = con.Query("SELECT count(*) FROM duckdb_functions() WHERE function_name = '" + name + "'");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(NumericCast<int64_t>(overload_count))}));
}

} // namespace

TEST_CASE("Test adding an overload of a function while one of its arguments is bound", "[api]") {
	DuckDB db(nullptr);
	RegisterTestFunctions(db);
	Connection con(db);

	// the call is bound with the overload that binding its argument adds
	pending_overload = EchoOverload("outer_function");
	auto result = con.Query("SELECT outer_function(inner_function())");
	REQUIRE(CHECK_COLUMN(result, 0, {"duck"}));
	REQUIRE(!pending_overload);
	result = con.Query("SELECT outer_function('duck'), outer_function(1)");
	REQUIRE(CHECK_COLUMN(result, 0, {"duck"}));
	REQUIRE(CHECK_COLUMN(result, 1, {2}));
}

TEST_CASE("Test adding an overload of a table function while one of its parameters is bound", "[api]") {
	DuckDB db(nullptr);
	RegisterTestFunctions(db);
	Connection con(db);

	// the call is bound with the overload that binding its parameter adds
	pending_table_overload = ArgumentRowOverload("outer_table_function", {LogicalType::VARCHAR});
	auto result = con.Query("SELECT * FROM outer_table_function(inner_function())");
	REQUIRE(CHECK_COLUMN(result, 0, {"duck"}));
	REQUIRE(!pending_table_overload);
	result = con.Query("SELECT * FROM outer_table_function('duck')");
	REQUIRE(CHECK_COLUMN(result, 0, {"duck"}));
	result = con.Query("SELECT * FROM outer_table_function(1)");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
}

TEST_CASE("Test adding an overload of a lambda function while its lambda is bound", "[api]") {
	DuckDB db(nullptr);
	RegisterTestFunctions(db);
	Connection con(db);

	pending_overload = EchoOverload("list_transform");
	auto result = con.Query("SELECT list_transform([1, 2], lambda x: x + length(inner_function()))::VARCHAR");
	REQUIRE(CHECK_COLUMN(result, 0, {"[5, 6]"}));
	REQUIRE(!pending_overload);
}

TEST_CASE("Test adding an overload of a function while an arrow is bound as a lambda", "[api]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("json")) {
		SUCCEED("json is not linked into this binary, so the arrow cannot be bound as a JSON operator");
		return;
	}
	RegisterTestFunctions(db);
	Connection con(db);

	// an arrow that does not bind as a lambda is bound again as a JSON operator, with the overload added meanwhile
	pending_overload = EchoOverload("list_filter", {LogicalType::VARCHAR, LogicalType::ANY});
	auto result = con.Query("SELECT list_filter(inner_function(), '{\"a\": 1}' -> '$.a')");
	REQUIRE(CHECK_COLUMN(result, 0, {"duck"}));
	REQUIRE(!pending_overload);
}

TEST_CASE("Test adding an overload of a function that an open transaction has altered", "[api]") {
	DuckDB db(nullptr);
	RegisterTestFunctions(db);
	Connection con(db);

	con.BeginTransaction();
	RegisterFunction(con, *EchoOverload("outer_function", {LogicalType::VARCHAR, LogicalType::VARCHAR}));
	RegisterFunction(con, *ArgumentRowOverload("outer_table_function", {LogicalType::BLOB}));

	// an overload of the version that the transaction has replaced would be lost when it commits
	REQUIRE_THROWS_WITH(RegisterFunction(*db.instance, *EchoOverload("outer_function")),
	                    Catch::Contains("write-write conflict"));
	REQUIRE_THROWS_WITH(
	    RegisterFunction(*db.instance, *ArgumentRowOverload("outer_table_function", {LogicalType::VARCHAR})),
	    Catch::Contains("write-write conflict"));
	con.Rollback();
	REQUIRE_FAIL(con.Query("SELECT outer_function('two', 'strings')"));

	RegisterFunction(*db.instance, *EchoOverload("outer_function"));
	RegisterFunction(*db.instance, *ArgumentRowOverload("outer_table_function", {LogicalType::VARCHAR}));
	auto result = con.Query("SELECT outer_function(argument) FROM outer_table_function('duck')");
	REQUIRE(CHECK_COLUMN(result, 0, {"duck"}));
}

TEST_CASE("Test adding overloads of a function from several threads", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	for (idx_t round = 0; round < 5; round++) {
		AddOverloadsFromThreads<ScalarFunctionSet>(con, "shared_function_" + to_string(round), EchoOverload);
		AddOverloadsFromThreads<TableFunctionSet>(con, "shared_table_function_" + to_string(round),
		                                          ArgumentRowOverload);
	}
}

TEST_CASE("Test autoloading an extension while a function call is bound", "[api]") {
	bool icu_linked = false;
	for (auto &linked : LinkedExtensionRegistry::Get()) {
		icu_linked = icu_linked || linked.name == "icu";
	}
	if (!icu_linked || !ExtensionHelper::CanAutoloadExtension(*OpenWithoutLoadedExtensions()->instance, "icu")) {
		SUCCEED("icu is not linked into this binary or cannot be autoloaded");
		return;
	}
	struct AutoloadCase {
		string query;
		Value expected;
	};
	vector<AutoloadCase> cases {
	    // current_date loads icu while the arithmetic around it is bound, in the select list and in a WHERE clause
	    {"SELECT (current_date + 1) - current_date", Value::BIGINT(1)},
	    {"SELECT 42 WHERE current_date - 1 < current_date", Value::INTEGER(42)},
	    // date_part of a TIMESTAMPTZ loads icu from its bind callback
	    {"SELECT date_part('year', now()) + 1 > 2000", Value::BOOLEAN(true)},
	    // icu adds overloads of the table function range
	    {"SELECT count(*) FROM range(current_date, current_date + 3, INTERVAL 1 DAY)", Value::BIGINT(3)},
	    // a call with only scalar arguments binds them one by one, and the first one loads icu
	    {"SELECT count(*) FROM range(current_date(), current_date() + 3, INTERVAL 1 DAY)", Value::BIGINT(3)},
	    // a subquery or a lambda in an argument loads icu
	    {"SELECT 1 + (SELECT current_date - current_date)", Value::BIGINT(1)},
	    {"SELECT list_transform([1, 2], lambda x: (current_date + x) - current_date)::VARCHAR", Value("[1, 2]")},
	    // the call is bound with the overload of + that icu adds
	    {"SELECT typeof(current_date::TIMESTAMPTZ + INTERVAL 1 DAY)", Value("TIMESTAMP WITH TIME ZONE")},
	};
	for (auto &autoload_case : cases) {
		auto db = OpenWithoutLoadedExtensions();
		Connection con(*db);
		REQUIRE(!db->ExtensionIsLoaded("icu"));
		auto result = con.Query(autoload_case.query);
		REQUIRE(CHECK_COLUMN(result, 0, {autoload_case.expected}));
		REQUIRE(db->ExtensionIsLoaded("icu"));
	}

	// a call without a matching overload is still an error
	auto db = OpenWithoutLoadedExtensions();
	Connection con(*db);
	auto result = con.Query("SELECT current_date + [1]");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "No function matches"));
}
