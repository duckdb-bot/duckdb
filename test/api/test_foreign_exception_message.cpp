#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <stdexcept>

using namespace duckdb;

namespace {

//! Messages of exceptions that are not DuckDB's and that start like the JSON of an Exception
vector<string> ForeignMessages() {
	return {"{\"error\": \"service said no\"}", "{service said no}", "{}", "{"};
}

//! Throws its argument as the message of an exception that is not DuckDB's
void ThrowMessage(DataChunk &args, ExpressionState &, Vector &) {
	throw std::runtime_error(args.data[0].GetValue(0).ToString());
}

//! Registers a scalar function of the application
void RegisterFunction(Connection &con, ScalarFunction function) {
	CreateScalarFunctionInfo info(std::move(function));
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

//! The hooks that a ThrowingState can throw from
enum class ThrowingHook { NONE, QUERY_BEGIN, TRANSACTION_BEGIN, TRANSACTION_ROLLBACK, STATEMENT_END };

//! Counts the calls of its hooks, and throws from one of them once
struct ThrowingState : public ClientContextState {
	using ClientContextState::QueryEnd;
	using ClientContextState::StatementEnd;
	using ClientContextState::TransactionRollback;

	void QueryBegin(ClientContext &) override {
		query_begins++;
		ThrowOnce(ThrowingHook::QUERY_BEGIN);
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData>) override {
		query_ends++;
	}
	void StatementEnd(ClientContext &, optional_ptr<ErrorData>) override {
		statement_ends++;
		ThrowOnce(ThrowingHook::STATEMENT_END);
	}
	void TransactionBegin(MetaTransaction &, ClientContext &) override {
		transaction_begins++;
		ThrowOnce(ThrowingHook::TRANSACTION_BEGIN);
	}
	void TransactionRollback(MetaTransaction &, ClientContext &, optional_ptr<ErrorData>) override {
		transaction_rollbacks++;
		ThrowOnce(ThrowingHook::TRANSACTION_ROLLBACK);
	}
	void ThrowOnce(ThrowingHook hook) {
		if (throwing_hook == hook) {
			throwing_hook = ThrowingHook::NONE;
			throw std::runtime_error("{service said no}");
		}
	}

	//! The hook that throws the next time it is called
	ThrowingHook throwing_hook = ThrowingHook::NONE;
	idx_t query_begins = 0;
	idx_t query_ends = 0;
	idx_t statement_ends = 0;
	idx_t transaction_begins = 0;
	idx_t transaction_rollbacks = 0;
};

//! The statement reported the exception of a hook and left its connection ready for the next statement
void RequireHookExceptionReported(Connection &con, QueryResult &result) {
	REQUIRE(result.HasError());
	REQUIRE(result.GetErrorObject().RawMessage() == "{service said no}");
	REQUIRE(!con.context->transaction.HasActiveTransaction());
	REQUIRE_NO_FAIL(con.Query("SELECT 43"));
}

} // namespace

TEST_CASE("An exception that is not DuckDB's keeps a message that starts with a brace", "[api]") {
	for (auto &message : ForeignMessages()) {
		std::runtime_error exception(message);
		ErrorData error(exception);
		REQUIRE(error.HasError());
		REQUIRE(error.Type() == ExceptionType::INVALID);
		REQUIRE(error.RawMessage() == message);
		REQUIRE(error.ExtraInfo().empty());
	}
	// an exception of DuckDB is read as before, with its extra info
	unordered_map<string, string> extra_info;
	extra_info["position"] = "7";
	Exception exception(extra_info, ExceptionType::IO, "{disk said no}");
	ErrorData error(exception);
	REQUIRE(error.Type() == ExceptionType::IO);
	REQUIRE(error.RawMessage() == "{disk said no}");
	REQUIRE(error.ExtraInfo().at("position") == "7");
}

TEST_CASE("A query reports an exception that is not DuckDB's with its message", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterFunction(con, ScalarFunction("throw_message", {LogicalType::VARCHAR}, LogicalType::INTEGER, ThrowMessage));

	for (auto &message : ForeignMessages()) {
		auto result = con.Query("SELECT throw_message(" + SQLString(message) + ")");
		REQUIRE(result->HasError());
		REQUIRE(result->GetErrorType() == ExceptionType::INVALID);
		REQUIRE(result->GetErrorObject().RawMessage() == message);
	}

	// with errors_as_json the error is the JSON of an Exception that holds the message
	REQUIRE_NO_FAIL(con.Query("SET errors_as_json = true"));
	for (auto &message : ForeignMessages()) {
		auto result = con.Query("SELECT throw_message(" + SQLString(message) + ")");
		REQUIRE(result->HasError());
		auto json = StringUtil::ParseJSONMap(result->GetError());
		REQUIRE(json["exception_type"] == Exception::ExceptionTypeToString(ExceptionType::INVALID));
		REQUIRE(json["exception_message"] == message);
	}
}

TEST_CASE("A worker thread reports an exception that is not DuckDB's with its message", "[api]") {
	static constexpr idx_t TEST_THREAD_WAIT_MS = 50;
	DuckDB db(nullptr);
	Connection con(db);
	// the function throws on every thread but this one, so an error shows that a worker thread ran it
	auto test_thread = ThreadUtil::GetThreadId();
	ScalarFunction function("throw_message_on_worker", {LogicalType::VARCHAR}, LogicalType::INTEGER,
	                        [test_thread](DataChunk &args, ExpressionState &state, Vector &result) {
		                        if (ThreadUtil::GetThreadId() != test_thread) {
			                        ThrowMessage(args, state, result);
		                        }
		                        // this thread waits, which leaves the rows to the worker threads
		                        ThreadUtil::SleepMs(TEST_THREAD_WAIT_MS);
		                        ConstantVector::SetNull(result, count_t(args.size()));
	                        });
	// the exception of a fallible function is converted by the task of the thread that ran it
	function.SetFallible();
	RegisterFunction(con, std::move(function));
	REQUIRE_NO_FAIL(con.Query("SET threads = 4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE messages AS SELECT '{service said no}' AS message FROM range(2000000)"));

	auto result = con.Query("SELECT sum(throw_message_on_worker(message)) FROM messages");
	REQUIRE(result->HasError());
	REQUIRE(result->GetErrorType() == ExceptionType::INVALID);
	REQUIRE(result->GetErrorObject().RawMessage() == "{service said no}");
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
}

TEST_CASE("A hook that throws an exception that is not DuckDB's does not stop the hooks of the other state", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &registry = con.context->GetContext().GetRegisteredState();
	auto first = make_shared_ptr<ThrowingState>();
	auto second = make_shared_ptr<ThrowingState>();
	registry.Insert("first_throwing_state", first);
	registry.Insert("second_throwing_state", second);
	// the state that throws is the one that the registry calls first
	for (auto &state : registry.States()) {
		if (state.get() == first.get()) {
			break;
		}
		if (state.get() == second.get()) {
			std::swap(first, second);
			break;
		}
	}

	SECTION("QueryBegin") {
		first->throwing_hook = ThrowingHook::QUERY_BEGIN;
		auto result = con.Query("SELECT 42");
		REQUIRE(second->query_begins == 1);
		REQUIRE(first->query_ends == 1);
		REQUIRE(second->query_ends == 1);
		RequireHookExceptionReported(con, *result);
	}
	SECTION("TransactionBegin") {
		first->throwing_hook = ThrowingHook::TRANSACTION_BEGIN;
		auto result = con.Query("SELECT 42");
		REQUIRE(second->transaction_begins == 1);
		REQUIRE(first->transaction_rollbacks == 1);
		REQUIRE(second->transaction_rollbacks == 1);
		RequireHookExceptionReported(con, *result);
	}
	SECTION("TransactionRollback") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		first->throwing_hook = ThrowingHook::TRANSACTION_ROLLBACK;
		auto result = con.Query("ROLLBACK");
		REQUIRE(second->transaction_rollbacks == 1);
		RequireHookExceptionReported(con, *result);
	}
	SECTION("StatementEnd") {
		first->throwing_hook = ThrowingHook::STATEMENT_END;
		unique_ptr<QueryResult> result;
		REQUIRE_NOTHROW(result = con.Query("SELECT 42"));
		REQUIRE(second->statement_ends == 1);
		RequireHookExceptionReported(con, *result);
	}
}
