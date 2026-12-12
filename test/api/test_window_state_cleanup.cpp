#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

//! Counts the states that the aggregate below creates and destroys
struct StateCounts : public AggregateFunctionInfo {
	atomic<idx_t> initialized {0};
	atomic<idx_t> destroyed {0};
	//! The finalize states that the aggregate was asked to make
	atomic<idx_t> finalize_states {0};
	//! Whether the finalize state of the aggregate refuses to be made while states are live
	atomic<bool> refuse_finalize_state {false};
	//! The request for a finalize state from which on every request is refused, counted from one, or zero for none
	atomic<idx_t> refuse_from_request {0};
};

struct CountedSumState {
	int64_t sum;
};

StateCounts &GetCounts(const BoundAggregateFunction &function) {
	return function.GetExtraFunctionInfo().Cast<StateCounts>();
}

idx_t CountedSumSize(AggregateStateInput &) {
	return sizeof(CountedSumState);
}

void CountedSumInit(AggregateStateInput &input, data_ptr_t *states, idx_t count) {
	for (idx_t i = 0; i < count; i++) {
		reinterpret_cast<CountedSumState *>(states[i])->sum = 0;
	}
	GetCounts(input.function).initialized += count;
}

//! Adds up its values and refuses a negative one
void CountedSumUpdate(Vector inputs[], AggregateInputData &, idx_t, Vector &state_vector, idx_t count) {
	auto values = inputs[0].Values<int64_t>();
	auto states = state_vector.Values<CountedSumState *>();
	for (idx_t i = 0; i < count; i++) {
		const auto value = values[i];
		if (!value.IsValid()) {
			continue;
		}
		if (value.GetValue() < 0) {
			throw InvalidInputException("counted_sum refuses a negative value");
		}
		states[i].GetValue()->sum += value.GetValue();
	}
}

void CountedSumCombine(Vector &source, Vector &target, AggregateInputData &, idx_t count) {
	auto sources = source.Values<const CountedSumState *>();
	auto targets = target.Values<CountedSumState *>();
	for (idx_t i = 0; i < count; i++) {
		targets[i].GetValue()->sum += sources[i].GetValue()->sum;
	}
}

void CountedSumFinalize(Vector &state_vector, AggregateFinalizeInputData &, Vector &result, idx_t count, idx_t offset) {
	auto states = state_vector.Values<CountedSumState *>();
	auto writer = FlatVector::Writer<int64_t>(result, count, offset);
	for (idx_t i = 0; i < count; i++) {
		writer.WriteValue(states[i].GetValue()->sum);
	}
}

void CountedSumDestroy(Vector &, AggregateInputData &input, idx_t count) {
	GetCounts(input.function).destroyed += count;
}

//! The finalize state of counted_sum. It holds nothing, and it can be told to fail once states exist
unique_ptr<FunctionLocalState> CountedSumFinalizeState(const BoundAggregateFunction &function,
                                                       optional_ptr<const FunctionData>) {
	auto &counts = GetCounts(function);
	const idx_t request = ++counts.finalize_states;
	if (counts.refuse_finalize_state && counts.initialized.load() > counts.destroyed.load()) {
		throw InvalidInputException("counted_sum refuses to make its finalize state");
	}
	const idx_t refuse_from = counts.refuse_from_request.load();
	if (refuse_from != 0 && request >= refuse_from) {
		throw InvalidInputException("counted_sum refuses to make its finalize state");
	}
	return make_uniq<FunctionLocalState>();
}

shared_ptr<StateCounts> RegisterCountedSum(Connection &con) {
	auto counts = make_shared_ptr<StateCounts>();
	AggregateFunction function("counted_sum", {LogicalType::BIGINT}, LogicalType::BIGINT, CountedSumSize,
	                           CountedSumInit, CountedSumUpdate, CountedSumCombine, CountedSumFinalize,
	                           FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, nullptr, CountedSumDestroy);
	function.SetInitLocalStateFinalizeCallback(CountedSumFinalizeState);
	function.SetExtraFunctionInfo(counts);
	CreateAggregateFunctionInfo info(function);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
	return counts;
}

//! Runs a query whose finalize states are refused after the first accepted_states, then the same query unhindered
void RequireCleanupAfterRefusal(Connection &con, StateCounts &counts, const string &query,
                                const duckdb::vector<Value> &rows, idx_t accepted_states = 0) {
	CAPTURE(query);
	// the states of the query exist when a finalize state is refused, and destroying them may not ask for one again
	const auto initialized_before = counts.initialized.load();
	counts.refuse_from_request = counts.finalize_states.load() + accepted_states + 1;
	auto result = con.Query(query);
	counts.refuse_from_request = 0;
	REQUIRE(result->HasError());
	REQUIRE_THAT(result->GetError(), Catch::Contains("counted_sum refuses to make its finalize state"));
	REQUIRE(counts.initialized.load() > initialized_before);
	REQUIRE(counts.destroyed.load() == counts.initialized.load());

	// the same query works once every finalize state can be made
	result = con.Query(query);
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, rows));
	REQUIRE(counts.destroyed.load() == counts.initialized.load());
}

} // namespace

TEST_CASE("A naive window aggregate destroys the states that a failed evaluation leaves", "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 1 AS p, i, i % 4 AS x FROM range(8) t(i)"));
	// a DISTINCT aggregate whose argument is ordered by another expression goes to the naive aggregator, which makes
	// a state for every row
	const string window = " OVER (PARTITION BY p ORDER BY i ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING)";

	// every state of a query that succeeds is destroyed
	auto result = con.Query("SELECT counted_sum(DISTINCT x + 1 ORDER BY x)" + window + " FROM numbers ORDER BY i");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {10, 10, 10, 10, 10, 10, 10, 10}));
	REQUIRE(counts->initialized.load() >= 8);
	REQUIRE(counts->destroyed.load() == counts->initialized.load());

	// and so is every state of a query whose aggregate fails in the middle of the evaluation
	const auto initialized_before = counts->initialized.load();
	result = con.Query("SELECT counted_sum(DISTINCT x - 2 ORDER BY x)" + window + " FROM numbers ORDER BY i");
	REQUIRE(result->HasError());
	REQUIRE_THAT(result->GetError(), Catch::Contains("counted_sum refuses a negative value"));
	REQUIRE(counts->initialized.load() > initialized_before);
	REQUIRE(counts->destroyed.load() == counts->initialized.load());

	// the same inside a recursive CTE, with and without the reuse of operator states
	for (auto &caching : {"true", "false"}) {
		CAPTURE(caching);
		REQUIRE_NO_FAIL(con.Query("SET enable_caching_operators=" + string(caching)));
		for (auto &argument : {"x + 1", "x - 2"}) {
			CAPTURE(argument);
			result = con.Query("WITH RECURSIVE r(i, p, x, s, depth) AS ("
			                   "SELECT i, p, x, 0::BIGINT, 0 FROM numbers UNION ALL "
			                   "SELECT i, p, x, counted_sum(DISTINCT " +
			                   string(argument) + " ORDER BY x)" + window +
			                   ", depth + 1 FROM r WHERE depth < 2) "
			                   "SELECT count(*) FROM r WHERE s = 10");
			if (string(argument) == "x + 1") {
				REQUIRE_NO_FAIL(*result);
				REQUIRE(CHECK_COLUMN(result, 0, {16}));
			} else {
				REQUIRE(result->HasError());
				REQUIRE_THAT(result->GetError(), Catch::Contains("counted_sum refuses a negative value"));
			}
			REQUIRE(counts->destroyed.load() == counts->initialized.load());
		}
	}
}

TEST_CASE("A window aggregate destroys its states when the finalize state cannot be made", "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 1 AS p, i, i % 4 AS x FROM range(8) t(i)"));
	// the first query goes to the naive aggregator, the second to the segment tree
	struct WindowForm {
		string query;
		duckdb::vector<Value> sums;
	};
	const duckdb::vector<WindowForm> forms {
	    {"SELECT counted_sum(DISTINCT x + 1 ORDER BY x) OVER (PARTITION BY p ORDER BY i ROWS BETWEEN UNBOUNDED "
	     "PRECEDING AND UNBOUNDED FOLLOWING) FROM numbers ORDER BY i",
	     {10, 10, 10, 10, 10, 10, 10, 10}},
	    {"SELECT counted_sum(x) OVER (PARTITION BY p ORDER BY i ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM "
	     "numbers ORDER BY i",
	     {0, 1, 3, 5, 3, 1, 3, 5}}};
	for (auto &form : forms) {
		CAPTURE(form.query);
		// the states exist when the finalize state is asked for, and destroying them may not ask for it again
		const auto initialized_before = counts->initialized.load();
		counts->refuse_finalize_state = true;
		auto result = con.Query(form.query);
		REQUIRE(result->HasError());
		REQUIRE_THAT(result->GetError(), Catch::Contains("counted_sum refuses to make its finalize state"));
		REQUIRE(counts->initialized.load() > initialized_before);
		REQUIRE(counts->destroyed.load() == counts->initialized.load());

		// the same query works once the finalize state can be made
		counts->refuse_finalize_state = false;
		result = con.Query(form.query);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, form.sums));
		REQUIRE(counts->destroyed.load() == counts->initialized.load());
	}
}

TEST_CASE("A segment tree destroys both parts of an EXCLUDE frame when the finalize state cannot be made",
          "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 1 AS p, i, i % 4 AS x FROM range(8) t(i)"));
	// the excluded row splits each frame in two parts, and the states of the right part are destroyed for every chunk
	RequireCleanupAfterRefusal(con, *counts,
	                           "SELECT counted_sum(x) OVER (PARTITION BY p ORDER BY i ROWS BETWEEN 1 PRECEDING AND 1 "
	                           "FOLLOWING EXCLUDE CURRENT ROW) FROM numbers ORDER BY i",
	                           {1, 2, 4, 2, 4, 2, 4, 2});
}

TEST_CASE("An EXCLUDE frame asks for as many finalize states as the same frame without it", "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 1 AS p, i, i % 4 AS x FROM range(8) t(i)"));
	const string frame = "PARTITION BY p ORDER BY i ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING";

	auto states_before = counts->finalize_states.load();
	auto result = con.Query("SELECT counted_sum(x) OVER (" + frame + ") FROM numbers ORDER BY i");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 3, 6, 5, 4, 3, 6, 5}));
	const auto plain_states = counts->finalize_states.load() - states_before;
	REQUIRE(plain_states > 0);

	// destroying the states of the right part after every chunk needs no finalize state of its own
	states_before = counts->finalize_states.load();
	result = con.Query("SELECT counted_sum(x) OVER (" + frame + " EXCLUDE CURRENT ROW) FROM numbers ORDER BY i");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2, 4, 2, 4, 2, 4, 2}));
	REQUIRE(counts->finalize_states.load() - states_before == plain_states);
	REQUIRE(counts->destroyed.load() == counts->initialized.load());
}

TEST_CASE("A naive window aggregate over a sorted argument destroys its states when the finalize state cannot be made",
          "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 1 AS p, i, i % 4 AS x FROM range(8) t(i)"));
	// an argument order that the window order does not give goes to the naive aggregator, also without DISTINCT
	RequireCleanupAfterRefusal(con, *counts,
	                           "SELECT counted_sum(x ORDER BY x DESC) OVER (PARTITION BY p ORDER BY i ROWS BETWEEN 1 "
	                           "PRECEDING AND CURRENT ROW) FROM numbers ORDER BY i",
	                           {0, 1, 3, 5, 3, 1, 3, 5});
}

TEST_CASE("A running total destroys its states when the finalize state cannot be made", "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 1 AS p, i, i % 4 AS x FROM range(8) t(i)"));
	// an aggregate with a state destructor does not stream, so the segment tree computes its running total
	RequireCleanupAfterRefusal(con, *counts,
	                           "SELECT max(total) FROM (SELECT counted_sum(x) OVER (ROWS BETWEEN UNBOUNDED PRECEDING "
	                           "AND CURRENT ROW) AS total FROM numbers)",
	                           {12});
}

TEST_CASE("A segment tree inside a recursive CTE destroys its states when the finalize state cannot be made",
          "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 1 AS p, i, i % 4 AS x FROM range(8) t(i)"));
	// every iteration of the recursion evaluates the window again
	RequireCleanupAfterRefusal(con, *counts,
	                           "WITH RECURSIVE r(i, p, x, s, depth) AS ("
	                           "SELECT i, p, x, 0::BIGINT, 0 FROM numbers UNION ALL "
	                           "SELECT i, p, x, counted_sum(x + 1) OVER (PARTITION BY p ORDER BY i ROWS BETWEEN 1 "
	                           "PRECEDING AND CURRENT ROW), depth + 1 FROM r WHERE depth < 2) "
	                           "SELECT sum(s)::BIGINT FROM r",
	                           {72});
}

TEST_CASE("A naive window aggregate destroys its states when the finalize state of a later chunk cannot be made",
          "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT i % 4 AS p, i, i % 7 AS x FROM range(20000) t(i)"));
	// several threads evaluate the chunks of four partitions, and the first three chunks get their finalize state
	RequireCleanupAfterRefusal(con, *counts,
	                           "SELECT sum(total)::BIGINT FROM (SELECT counted_sum(x ORDER BY x DESC) OVER (PARTITION "
	                           "BY p ORDER BY i ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) AS total FROM numbers)",
	                           {179955}, 3);
}

TEST_CASE("A segment tree destroys its states when the finalize state of a later chunk cannot be made",
          "[api][window]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto counts = RegisterCountedSum(con);
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT i % 4 AS p, i, i % 7 AS x FROM range(20000) t(i)"));
	// several threads evaluate the chunks of four partitions, and the first three chunks get their finalize state
	RequireCleanupAfterRefusal(con, *counts,
	                           "SELECT sum(total)::BIGINT FROM (SELECT counted_sum(x) OVER (PARTITION BY p ORDER BY i "
	                           "ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) AS total FROM numbers)",
	                           {179955}, 3);
}
