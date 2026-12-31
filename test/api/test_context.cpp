#include "catch.hpp"
#include "duckdb.hpp"
#include "test_helpers.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/storage/temporary_memory_manager.hpp"

using namespace duckdb;

TEST_CASE("Test Context", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET max_execution_time=12345"));

	SECTION("services owned by a ClientContext") {
		auto &context = con.context->GetContext();
		REQUIRE(context.IsClient());
		REQUIRE(context.TryGetClientContext().get() == con.context.get());
		REQUIRE(&context.GetDatabase() == db.instance.get());
		REQUIRE(context.TryGetQueryProfiler());
		REQUIRE(&context.GetClientConfig() == &ClientConfig::GetConfig(*con.context));
		REQUIRE(&context.GetLogger() == &con.context->GetLogger());
		(void)context.GetTaskScheduler();
		Value result;
		auto lookup = context.TryGetCurrentSetting(Identifier("max_execution_time"), result);
		bool found = lookup;
		REQUIRE(found);
		REQUIRE(result.GetValue<int64_t>() == 12345);
	}
	SECTION("services created from a DatabaseInstance") {
		auto &services = db.instance->GetContext();
		REQUIRE(!services.IsClient());
		REQUIRE(!services.TryGetClientContext());
		REQUIRE(!services.TryGetQueryProfiler());
		REQUIRE(!services.TryGetClientConfig());
		REQUIRE(&services.GetDatabase() == db.instance.get());
		Value result;
		auto lookup = services.TryGetCurrentSetting(Identifier("max_execution_time"), result);
		bool found = lookup;
		REQUIRE(found);
		// the connection-local SET is not visible through the database-wide services
		REQUIRE(result.GetValue<int64_t>() == 0);
		(void)services.GetLogger();
		(void)services.GetFileSystem();
		(void)services.GetMetricsManager();
		(void)services.GetTaskScheduler();
	}
	SECTION("TaskExecutor from services") {
		auto &services = db.instance->GetContext();
		TaskExecutor executor(services);
		executor.WorkOnTasks();
	}
}

TEST_CASE("Test Context keeps the connection operator_memory_limit", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='1GiB'"));
	REQUIRE_NO_FAIL(con.Query("SET temp_directory='" + TestCreatePath("test_context_operator_memory") + "'"));
	REQUIRE_NO_FAIL(con.Query("SET operator_memory_limit='8MiB'"));

	auto &context = con.context->GetContext();
	auto state = TemporaryMemoryManager::Get(context).Register(context);
	state->SetMinimumReservation(1);
	state->SetRemainingSizeAndUpdateReservation(context, 64ULL * 1024 * 1024);
	REQUIRE(state->GetReservation() == 8ULL * 1024 * 1024);
}

namespace {

enum class FailingHook { NONE, QUERY_BEGIN, TRANSACTION_BEGIN, TRANSACTION_ROLLBACK };

//! Counts the calls of its hooks and fails one of them once
struct FailingState : public ClientContextState {
	using ClientContextState::TransactionRollback;

	void Call(FailingHook hook) {
		calls[static_cast<idx_t>(hook)]++;
		if (failing != hook) {
			return;
		}
		failing = FailingHook::NONE;
		if (scoped_database) {
			// the attached database takes the fatal error as its own
			scoped_database->ScopeFatalError(ErrorData(type, message)).Throw();
		}
		if (type == ExceptionType::INVALID) {
			// no error of DuckDB, and no JSON either
			throw std::runtime_error(message);
		}
		throw Exception(type, message);
	}
	void QueryBegin(ClientContext &) override {
		Call(FailingHook::QUERY_BEGIN);
	}
	void TransactionBegin(MetaTransaction &, ClientContext &) override {
		Call(FailingHook::TRANSACTION_BEGIN);
	}
	void TransactionRollback(MetaTransaction &, ClientContext &, optional_ptr<ErrorData>) override {
		Call(FailingHook::TRANSACTION_ROLLBACK);
	}
	void FailWith(FailingHook hook, ExceptionType type_p, string message_p) {
		failing = hook;
		type = type_p;
		message = std::move(message_p);
	}
	idx_t Calls(FailingHook hook) const {
		return calls[static_cast<idx_t>(hook)];
	}

	FailingHook failing = FailingHook::NONE;
	ExceptionType type = ExceptionType::IO;
	string message;
	optional_ptr<AttachedDatabase> scoped_database;
	idx_t calls[4] = {0, 0, 0, 0};
};

//! States on one connection, in the order in which their hooks run
vector<shared_ptr<FailingState>> RegisterFailingStates(Connection &con, idx_t count) {
	auto &registry = con.context->GetContext().GetRegisteredState();
	vector<shared_ptr<FailingState>> inserted;
	for (idx_t i = 0; i < count; i++) {
		inserted.push_back(make_shared_ptr<FailingState>());
		registry.Insert("failing_state_" + to_string(i), inserted.back());
	}
	vector<shared_ptr<FailingState>> states;
	for (auto &registered : registry.States()) {
		for (auto &state : inserted) {
			if (registered.get() == state.get()) {
				states.push_back(state);
			}
		}
	}
	return states;
}

//! The error of a statement, also when it is thrown
string StatementError(Connection &con, const string &sql) {
	try {
		auto result = con.Query(sql);
		return result->HasError() ? result->GetError() : string();
	} catch (std::exception &ex) {
		return ErrorData(ex).Message();
	}
}

} // namespace

TEST_CASE("A fatal error of a state invalidates the database whichever error is reported", "[api]") {
	for (auto severe : {ExceptionType::FATAL, ExceptionType::INTERNAL}) {
		// two states fail the same hook, the severe failure being the first or the second of the two
		for (auto hook :
		     {FailingHook::QUERY_BEGIN, FailingHook::TRANSACTION_BEGIN, FailingHook::TRANSACTION_ROLLBACK}) {
			for (idx_t severe_state = 0; severe_state < 2; severe_state++) {
				DuckDB db(nullptr);
				Connection con(db);
				auto states = RegisterFailingStates(con, 2);
				REQUIRE(states.size() == 2);
				if (hook == FailingHook::TRANSACTION_ROLLBACK) {
					REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
				}
				states[severe_state]->FailWith(hook, severe, "severe failure of a state");
				states[1 - severe_state]->FailWith(hook, ExceptionType::IO, "ordinary failure of a state");
				auto error = StatementError(con, hook == FailingHook::TRANSACTION_ROLLBACK ? "ROLLBACK" : "SELECT 42");
				// the first failure is the one reported
				REQUIRE(StringUtil::Contains(error, states[0]->message));
				REQUIRE(!StringUtil::Contains(error, states[1]->message));
				REQUIRE(StringUtil::Contains(StatementError(con, "SELECT 43"), "database has been invalidated"));
			}
		}
		// one state rejects the transaction, and the other one fails the rollback of the rejected transaction
		for (idx_t severe_state = 0; severe_state < 2; severe_state++) {
			DuckDB db(nullptr);
			Connection con(db);
			auto states = RegisterFailingStates(con, 2);
			REQUIRE(states.size() == 2);
			states[severe_state]->FailWith(FailingHook::TRANSACTION_ROLLBACK, severe, "severe failure of a state");
			states[1 - severe_state]->FailWith(FailingHook::TRANSACTION_BEGIN, ExceptionType::IO,
			                                   "ordinary failure of a state");
			auto error = StatementError(con, "SELECT 42");
			REQUIRE(StringUtil::Contains(error, "ordinary failure of a state"));
			REQUIRE(!StringUtil::Contains(error, "severe failure of a state"));
			REQUIRE(StringUtil::Contains(StatementError(con, "SELECT 43"), "database has been invalidated"));
		}
	}
}

TEST_CASE("A state error that cannot be read keeps the reported error and the other states", "[api]") {
	for (auto hook : {FailingHook::QUERY_BEGIN, FailingHook::TRANSACTION_BEGIN, FailingHook::TRANSACTION_ROLLBACK}) {
		DuckDB db(nullptr);
		Connection con(db);
		auto states = RegisterFailingStates(con, 3);
		REQUIRE(states.size() == 3);
		if (hook == FailingHook::TRANSACTION_ROLLBACK) {
			REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		}
		states[0]->FailWith(hook, ExceptionType::IO, "ordinary failure of a state");
		// a message that starts like the JSON of an error of DuckDB, and is none
		states[1]->FailWith(hook, ExceptionType::INVALID, "{failure of a library");
		auto calls = states[2]->Calls(hook);
		auto error = StatementError(con, hook == FailingHook::TRANSACTION_ROLLBACK ? "ROLLBACK" : "SELECT 42");
		REQUIRE(StringUtil::Contains(error, "ordinary failure of a state"));
		// the state after the two failing ones saw the hook, and nothing stays open
		REQUIRE(states[2]->Calls(hook) == calls + 1);
		REQUIRE(!con.context->transaction.HasActiveTransaction());
		REQUIRE_NO_FAIL(con.Query("SELECT 43"));
	}
}

TEST_CASE("A fatal or internal error of a single state invalidates the database for every connection", "[api]") {
	for (auto severe : {ExceptionType::FATAL, ExceptionType::INTERNAL}) {
		for (auto hook :
		     {FailingHook::QUERY_BEGIN, FailingHook::TRANSACTION_BEGIN, FailingHook::TRANSACTION_ROLLBACK}) {
			DuckDB db(nullptr);
			Connection con(db);
			Connection other(db);
			auto states = RegisterFailingStates(con, 1);
			REQUIRE(states.size() == 1);
			if (hook == FailingHook::TRANSACTION_ROLLBACK) {
				REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
			}
			states[0]->FailWith(hook, severe, "severe failure of a state");
			const auto error =
			    StatementError(con, hook == FailingHook::TRANSACTION_ROLLBACK ? "ROLLBACK" : "SELECT 42");
			REQUIRE(StringUtil::Contains(error, states[0]->message));
			// no second failure is needed, and a connection without the state is refused as well
			REQUIRE(StringUtil::Contains(StatementError(con, "SELECT 43"), "database has been invalidated"));
			REQUIRE(StringUtil::Contains(StatementError(other, "SELECT 44"), "database has been invalidated"));
		}
	}
}

TEST_CASE("A fatal error of a state outside a statement invalidates the database", "[api]") {
	DuckDB db(nullptr);
	auto con = make_uniq<Connection>(db);
	Connection other(db);
	auto states = RegisterFailingStates(*con, 1);
	REQUIRE(states.size() == 1);
	auto &state = *states[0];

	SECTION("Connection::BeginTransaction") {
		state.FailWith(FailingHook::TRANSACTION_BEGIN, ExceptionType::FATAL, "severe failure of a state");
		REQUIRE_THROWS(con->BeginTransaction());
	}
	SECTION("Connection::Rollback") {
		REQUIRE_NOTHROW(con->BeginTransaction());
		state.FailWith(FailingHook::TRANSACTION_ROLLBACK, ExceptionType::FATAL, "severe failure of a state");
		REQUIRE_THROWS(con->Rollback());
	}
	SECTION("the begin of RunFunctionInTransaction") {
		state.FailWith(FailingHook::TRANSACTION_BEGIN, ExceptionType::FATAL, "severe failure of a state");
		REQUIRE_THROWS(con->context->RunFunctionInTransaction([]() {}));
	}
	SECTION("the rollback of RunFunctionInTransaction after its function failed") {
		state.FailWith(FailingHook::TRANSACTION_ROLLBACK, ExceptionType::FATAL, "severe failure of a state");
		REQUIRE_THROWS(con->context->RunFunctionInTransaction([]() { throw IOException("failure of the function"); }));
	}
	SECTION("a connection destroyed inside a transaction") {
		REQUIRE_NO_FAIL(con->Query("BEGIN TRANSACTION"));
		state.FailWith(FailingHook::TRANSACTION_ROLLBACK, ExceptionType::FATAL, "severe failure of a state");
		con.reset();
	}
	// the hook has thrown, and a connection that ran nothing finds the database invalidated
	REQUIRE(state.failing == FailingHook::NONE);
	REQUIRE(StringUtil::Contains(StatementError(other, "SELECT 44"), "database has been invalidated"));
}

TEST_CASE("A fatal error of a state invalidates the database when a failed statement is rolled back", "[api]") {
	for (auto severe : {ExceptionType::FATAL, ExceptionType::INTERNAL}) {
		DuckDB db(nullptr);
		Connection con(db);
		Connection other(db);
		auto states = RegisterFailingStates(con, 2);
		REQUIRE(states.size() == 2);
		// both states fail the rollback of the statement's transaction, the ordinary failure first
		states[0]->FailWith(FailingHook::TRANSACTION_ROLLBACK, ExceptionType::IO, "ordinary failure of a state");
		states[1]->FailWith(FailingHook::TRANSACTION_ROLLBACK, severe, "severe failure of a state");
		const auto error = StatementError(con, "SELECT * FROM missing_table");
		// the statement reports its own error
		REQUIRE(StringUtil::Contains(error, "missing_table"));
		REQUIRE(states[1]->failing == FailingHook::NONE);
		REQUIRE(StringUtil::Contains(StatementError(con, "SELECT 43"), "database has been invalidated"));
		REQUIRE(StringUtil::Contains(StatementError(other, "SELECT 44"), "database has been invalidated"));
	}
}

TEST_CASE("A fatal error of an attached database thrown by a state leaves the instance valid", "[api]") {
	for (auto hook : {FailingHook::QUERY_BEGIN, FailingHook::TRANSACTION_BEGIN, FailingHook::TRANSACTION_ROLLBACK}) {
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS attached"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE attached.t AS SELECT 42 AS i"));
		auto attached = DatabaseManager::Get(*con.context).GetDatabase("attached");
		REQUIRE(attached);
		auto states = RegisterFailingStates(con, 1);
		REQUIRE(states.size() == 1);
		if (hook == FailingHook::TRANSACTION_ROLLBACK) {
			REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		}
		states[0]->FailWith(hook, ExceptionType::FATAL, "severe failure of a state");
		states[0]->scoped_database = attached.get();
		const auto error = StatementError(con, hook == FailingHook::TRANSACTION_ROLLBACK ? "ROLLBACK" : "SELECT 42");
		REQUIRE(StringUtil::Contains(error, states[0]->message));
		// only the attached database is invalidated
		REQUIRE_NO_FAIL(con.Query("SELECT 43"));
		const auto attached_error = StatementError(con, "SELECT i FROM attached.t");
		REQUIRE(StringUtil::Contains(attached_error, "has been invalidated because of a fatal error"));
	}
}
