#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <chrono>
#include <thread>

using namespace duckdb;

namespace {

//! An index key that acts on a client while it is armed, which is while a commit maintains the index
struct InterruptingKey : public ScalarFunctionInfo {
	optional_ptr<ClientContext> client;
	//! How often the armed key was evaluated
	atomic<idx_t> interrupts {0};
	//! Stay in the key until the test releases it, for two seconds at most, so that the commit runs while the test
	//! takes a step
	atomic<bool> hold {false};
	atomic<bool> released {false};
	atomic<bool> hold_expired {false};
	//! Interrupt nothing, wait for an interrupt of the client and stop for it as cancellable work does
	atomic<bool> wait_for_interrupt {false};
	atomic<bool> saw_interrupt {false};
};

template <class CONDITION>
void WaitFor(CONDITION condition, idx_t milliseconds) {
	for (idx_t i = 0; i < milliseconds && !condition(); i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

void InterruptingKeyFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &key = state.expr.Cast<BoundFunctionExpression>().Function().GetExtraFunctionInfo().Cast<InterruptingKey>();
	if (key.client) {
		auto &client = *key.client;
		if (key.wait_for_interrupt) {
			key.interrupts++;
			WaitFor([&]() { return client.IsInterrupted(); }, 2000);
			key.saw_interrupt = client.IsInterrupted();
			// stops once, so that an evaluation while the commit is undone would not stop again
			key.wait_for_interrupt = false;
			client.InterruptCheck();
		} else {
			client.Interrupt();
			key.interrupts++;
			if (key.hold) {
				WaitFor([&]() { return key.released.load(); }, 2000);
				key.hold_expired = !key.released;
			} else {
				// gives the thread that waits for the statement the time to see the interrupt before the commit ends
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
		}
	}
	result.Reference(args.data[0]);
}

shared_ptr<InterruptingKey> CreateInterruptingKey(Connection &con) {
	auto key = make_shared_ptr<InterruptingKey>();
	ScalarFunction function("interrupting_key", {LogicalType::INTEGER}, LogicalType::INTEGER, InterruptingKeyFunction);
	function.SetExtraFunctionInfo(key);
	CreateScalarFunctionInfo info(function);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
	return key;
}

//! Waits until a worker has evaluated the armed key, which only the commit does
bool WaitForInterrupt(const InterruptingKey &key) {
	WaitFor([&]() { return key.interrupts > 0; }, 10000);
	return key.interrupts > 0;
}

} // namespace

TEST_CASE("A COMMIT that is interrupted while it runs reports what happened to the transaction", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto key = CreateInterruptingKey(con);
	// with several threads a worker runs a submitted commit while this thread waits for it
	REQUIRE_NO_FAIL(con.Query("SET threads = 4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (id INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE INDEX t_key ON t (interrupting_key(id))"));
	int64_t expected_rows = 0;
	auto begin = [&]() {
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1)"));
		expected_rows++;
		key->interrupts = 0;
		key->client = *con.context;
	};

	SECTION("Query") {
		for (idx_t round = 0; round < 5; round++) {
			begin();
			auto result = con.Query("COMMIT");
			key->client = nullptr;
			// the commit evaluated the key, so the interrupt came after it had started
			REQUIRE(key->interrupts > 0);
			REQUIRE_NO_FAIL(*result);
		}
	}

	SECTION("Submit and Complete") {
		begin();
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		handle->Complete();
		key->client = nullptr;
		REQUIRE_NO_FAIL(*handle);
	}

	SECTION("Submit and ExecuteTask") {
		key->hold = true;
		begin();
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		// the worker is held inside the commit, for two seconds at most, while this step sees the interrupt
		auto state = handle->ExecuteTask();
		REQUIRE(state != QueryResultState::EXECUTION_ERROR);
		key->released = true;
		while (!IsTerminal(state)) {
			state = handle->ExecuteTask();
		}
		key->client = nullptr;
		// the step was taken while the commit ran
		REQUIRE(!key->hold_expired);
		REQUIRE_NO_FAIL(*handle);
	}

	SECTION("A prepared COMMIT") {
		auto prepared = con.Prepare("COMMIT");
		REQUIRE(!prepared->HasError());
		begin();
		auto handle = prepared->Submit();
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		handle->Complete();
		key->client = nullptr;
		REQUIRE_NO_FAIL(*handle);
	}

	SECTION("A stream that fetches") {
		begin();
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		QueryResultStream<> stream(std::move(handle));
		while (stream.Fetch()) {
		}
		key->client = nullptr;
		REQUIRE(!stream.HasError());
	}

	SECTION("A stream that polls") {
		key->hold = true;
		begin();
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		QueryResultStream<> stream(std::move(handle));
		auto state = stream.Poll();
		REQUIRE(state != QueryResultState::EXECUTION_ERROR);
		key->released = true;
		while (!IsTerminal(state)) {
			state = stream.Poll();
		}
		key->client = nullptr;
		REQUIRE(!key->hold_expired);
		REQUIRE(!stream.HasError());
	}

	SECTION("A stream that tries to fetch") {
		key->hold = true;
		begin();
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		QueryResultStream<> stream(std::move(handle));
		unique_ptr<DataChunk> chunk;
		auto state = stream.TryFetch(chunk);
		REQUIRE(state != QueryResultState::EXECUTION_ERROR);
		key->released = true;
		while (!IsTerminal(state)) {
			state = stream.TryFetch(chunk);
		}
		key->client = nullptr;
		REQUIRE(!key->hold_expired);
		REQUIRE(!stream.HasError());
	}

	SECTION("Closing the result of a running commit interrupts the work of the commit") {
		key->wait_for_interrupt = true;
		begin();
		expected_rows = 0;
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		handle->Close();
		key->client = nullptr;
		// the key saw the interrupt and stopped the commit
		REQUIRE(key->saw_interrupt);
		con.Query("ROLLBACK");
	}

	SECTION("Cancelling the transaction of a running commit interrupts the work of the commit") {
		key->wait_for_interrupt = true;
		begin();
		expected_rows = 0;
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		con.context->CancelTransaction();
		key->client = nullptr;
		REQUIRE(key->saw_interrupt);
		con.Query("ROLLBACK");
	}

	SECTION("An interrupt that arrives before the commit starts stops it") {
		// with one thread the commit only runs when this thread executes its task
		REQUIRE_NO_FAIL(con.Query("SET threads = 1"));
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1)"));
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		con.Interrupt();
		auto state = QueryResultState::NOT_READY;
		while (state == QueryResultState::NOT_READY) {
			state = handle->ExecuteTask();
		}
		REQUIRE(state == QueryResultState::EXECUTION_ERROR);
		REQUIRE(StringUtil::Contains(handle->GetError(), "Interrupted"));
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
	}

	SECTION("A commit that fails while it is interrupted reports an error") {
		Connection other(db);
		REQUIRE_NO_FAIL(con.Query("CREATE UNIQUE INDEX t_unique ON t (id)"));
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1)"));
		// the row of the other connection is committed first, so the commit of this one meets its key
		REQUIRE_NO_FAIL(other.Query("INSERT INTO t VALUES (1)"));
		expected_rows = 1;
		key->client = *con.context;
		auto handle = con.Submit("COMMIT");
		REQUIRE(!handle->HasError());
		REQUIRE(WaitForInterrupt(*key));
		handle->Complete();
		key->client = nullptr;
		REQUIRE(handle->HasError());
	}

	// the statement after the commit is not interrupted, and the table has what the commits reported
	auto count = con.Query("SELECT count(*) FROM t");
	REQUIRE(CHECK_COLUMN(count, 0, {Value::BIGINT(expected_rows)}));
}
