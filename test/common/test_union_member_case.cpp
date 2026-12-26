#include "catch.hpp"
#include "duckdb/common/types/value.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

// SQL refuses a UNION type whose member names differ only in case, so this builds the values through the API
TEST_CASE("A UNION whose member names differ only in case casts every member", "[value]") {
	child_list_t<LogicalType> members {{"a", LogicalType::BIGINT}, {"A", LogicalType::VARCHAR}};
	auto first = Value::UNION(members, 0, Value::BIGINT(1));
	auto second = Value::UNION(members, 1, Value("x"));

	REQUIRE(first.ToString() == "1");
	REQUIRE(second.ToString() == "x");
	REQUIRE(first.DefaultCastAs(LogicalType::VARCHAR) == Value("1"));
	REQUIRE(second.DefaultCastAs(LogicalType::VARCHAR) == Value("x"));

	// a cast to a UNION with other member types keeps the member that holds the value
	child_list_t<LogicalType> wider {{"a", LogicalType::HUGEINT}, {"A", LogicalType::VARCHAR}};
	auto wider_type = LogicalType::UNION(wider);
	auto wider_first = first.DefaultCastAs(wider_type);
	auto wider_second = second.DefaultCastAs(wider_type);
	REQUIRE(UnionValue::GetTag(wider_first) == 0);
	REQUIRE(UnionValue::GetValue(wider_first) == Value::HUGEINT(1));
	REQUIRE(UnionValue::GetTag(wider_second) == 1);
	REQUIRE(UnionValue::GetValue(wider_second) == Value("x"));

	// a member that the target spells in another way is still found by its name
	child_list_t<LogicalType> upper {{"B", LogicalType::BIGINT}};
	child_list_t<LogicalType> lower {{"b", LogicalType::HUGEINT}};
	auto renamed = Value::UNION(upper, 0, Value::BIGINT(7)).DefaultCastAs(LogicalType::UNION(lower));
	REQUIRE(UnionValue::GetTag(renamed) == 0);
	REQUIRE(UnionValue::GetValue(renamed) == Value::HUGEINT(7));
}
