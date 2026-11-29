#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parser/keyword_helper.hpp"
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

//! Counts the begins and ends of the queries, and throws from QueryBegin once when armed
struct ThrowingState : public ClientContextState {
	using ClientContextState::QueryEnd;

	void QueryBegin(ClientContext &) override {
		begins++;
		if (armed) {
			armed = false;
			throw std::runtime_error("{service said no}");
		}
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData>) override {
		ends++;
	}

	bool armed = false;
	idx_t begins = 0;
	idx_t ends = 0;
};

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
	ScalarFunction function("throw_message", {LogicalType::VARCHAR}, LogicalType::INTEGER, ThrowMessage);
	CreateScalarFunctionInfo info(function);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });

	for (auto &message : ForeignMessages()) {
		auto result = con.Query("SELECT throw_message(" + KeywordHelper::WriteQuoted(message, '\'') + ")");
		REQUIRE(result->HasError());
		REQUIRE(result->GetErrorType() == ExceptionType::INVALID);
		REQUIRE(result->GetErrorObject().RawMessage() == message);
	}

	// with errors_as_json the error is the JSON of an Exception that holds the message
	REQUIRE_NO_FAIL(con.Query("SET errors_as_json = true"));
	for (auto &message : ForeignMessages()) {
		auto result = con.Query("SELECT throw_message(" + KeywordHelper::WriteQuoted(message, '\'') + ")");
		REQUIRE(result->HasError());
		auto json = StringUtil::ParseJSONMap(result->GetError());
		REQUIRE(json["exception_type"] == Exception::ExceptionTypeToString(ExceptionType::INVALID));
		REQUIRE(json["exception_message"] == message);
	}
	REQUIRE_NO_FAIL(con.Query("RESET errors_as_json"));

	// such an exception from the QueryBegin of the state that is called first does not stop the other state,
	// nor the end of the query
	auto &registry = con.context->GetContext().GetRegisteredState();
	auto first = make_shared_ptr<ThrowingState>();
	auto second = make_shared_ptr<ThrowingState>();
	registry.Insert("first_throwing_state", first);
	registry.Insert("second_throwing_state", second);
	for (auto &state : registry.States()) {
		if (state.get() == first.get()) {
			break;
		}
		if (state.get() == second.get()) {
			std::swap(first, second);
			break;
		}
	}
	first->armed = true;
	auto begins = second->begins;
	auto ends = second->ends;
	auto result = con.Query("SELECT 42");
	REQUIRE(result->HasError());
	REQUIRE(result->GetErrorObject().RawMessage() == "{service said no}");
	REQUIRE(second->begins == begins + 1);
	REQUIRE(second->ends == ends + 1);
	REQUIRE(!con.context->transaction.HasActiveTransaction());
	REQUIRE_NO_FAIL(con.Query("SELECT 43"));
}
