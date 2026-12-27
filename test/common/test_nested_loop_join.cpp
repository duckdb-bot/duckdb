#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/chrono.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"
#include "duckdb/execution/operator/scan/physical_dummy_scan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "test_exception_matcher.hpp"

namespace duckdb {

//! Joins one chunk of equal rows with copies of itself, finds no match, and has to stop when the time is up
static void RequireNestedLoopJoinTimeout(JoinType join_type, const vector<Value> &row, idx_t right_chunks) {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;

	vector<LogicalType> types;
	for (auto &value : row) {
		types.push_back(value.type());
	}
	INFO(EnumUtil::ToString(join_type) << " join on " << types[0].ToString());
	DataChunk input;
	input.Initialize(Allocator::Get(context), types);
	for (idx_t i = 0; i < row.size(); i++) {
		input.data[i].Reference(row[i], count_t(STANDARD_VECTOR_SIZE));
	}
	input.CheckCardinality(STANDARD_VECTOR_SIZE);

	// with a second column, the first one matches and a predicate on the second one filters out every pair
	const bool has_predicate = types.size() > 1;
	vector<JoinCondition> conditions;
	conditions.emplace_back(make_uniq<BoundReferenceExpression>(types[0], 0),
	                        make_uniq<BoundReferenceExpression>(types[0], 0),
	                        has_predicate ? ExpressionType::COMPARE_EQUAL : ExpressionType::COMPARE_NOTEQUAL);
	if (has_predicate) {
		conditions.emplace_back(BoundComparisonExpression::CreateOnColumns(context, ExpressionType::COMPARE_NOTEQUAL,
		                                                                   types[1], 1, types[1], 3));
	}

	LogicalComparisonJoin logical(join_type);
	logical.types = types;
	if (join_type == JoinType::INNER) {
		logical.types.insert(logical.types.end(), types.begin(), types.end());
	} else if (join_type == JoinType::MARK) {
		logical.types.push_back(LogicalType::BOOLEAN);
	}
	PhysicalPlan plan(Allocator::Get(context));
	auto &child = plan.Make<PhysicalDummyScan>(types, idx_t(1));
	auto &join =
	    plan.Make<PhysicalNestedLoopJoin>(context, logical, child, child, std::move(conditions), join_type, idx_t(1));

	ThreadContext thread(context);
	ExecutionContext execution(context, thread, nullptr);
	InterruptState interrupt;
	join.sink_state = join.GetGlobalSinkState(context);
	auto local_sink = join.GetLocalSinkState(execution);
	OperatorSinkInput sink {*join.sink_state, *local_sink, interrupt};
	for (idx_t i = 0; i < right_chunks; i++) {
		join.Sink(execution, input, sink);
	}

	DataChunk result;
	result.Initialize(Allocator::Get(context), join.GetTypes());
	auto global_state = join.GetGlobalOperatorState(context);
	auto state = join.GetOperatorState(execution);
	const auto now = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
	context.query_deadline = NumericCast<idx_t>(now) + 5;
	REQUIRE_THROWS_MATCHES(
	    join.Execute(execution, input, result, *global_state, *state), std::exception,
	    ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("exceeded maximum execution time")));
}

TEST_CASE("Nested loop joins stop in the middle of their right side when the time is up", "[join]") {
	if (STANDARD_VECTOR_SIZE < 2048) {
		// smaller chunks are joined before the time is up
		return;
	}
	const auto number = Value::BIGINT(0);
	const auto list = Value::LIST(vector<Value>(5, number));

	// numbers compare fast, so the time is up after some of the chunks
	RequireNestedLoopJoinTimeout(JoinType::INNER, {number}, 200);
	RequireNestedLoopJoinTimeout(JoinType::SEMI, {number}, 200);
	RequireNestedLoopJoinTimeout(JoinType::RIGHT_SEMI, {number}, 200);

	// lists compare slowly, so the time is up within the only chunk
	RequireNestedLoopJoinTimeout(JoinType::SEMI, {number, list}, 1);
	RequireNestedLoopJoinTimeout(JoinType::MARK, {list}, 1);
	RequireNestedLoopJoinTimeout(JoinType::MARK, {Value::TUPLE({list})}, 1);
}

} // namespace duckdb
