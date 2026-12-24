#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

using namespace duckdb;

namespace {
//! What the bind of the test function read from its two arguments
struct ReadConstants : public ScalarFunctionInfo {
	Value required;
	optional<Value> optional_value;
	//! Whether the argument is a constant and the value that was read holds the children of the constant
	bool required_is_the_constant = false;
	bool optional_is_the_constant = false;
};

//! Copies of a nested value hold the same children, a value that was read back from a vector has its own
bool HoldsChildrenOf(const Value &value, const Expression &argument) {
	if (argument.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	auto &constant = argument.Cast<BoundConstantExpression>().GetValue();
	if (value.type().InternalType() == PhysicalType::STRUCT) {
		return &StructValue::GetChildren(value) == &StructValue::GetChildren(constant);
	}
	if (value.type().InternalType() == PhysicalType::LIST) {
		return &ListValue::GetChildren(value) == &ListValue::GetChildren(constant);
	}
	return false;
}

unique_ptr<FunctionData> ReadConstantsBind(BindScalarFunctionInput &input) {
	auto &read = input.GetBoundFunction().GetExtraFunctionInfo().Cast<ReadConstants>();
	auto &arguments = input.GetArguments();
	read.required = input.GetConstant(0, false);
	read.optional_value = input.TryGetConstant(1);
	read.required_is_the_constant = HoldsChildrenOf(read.required, *arguments[0]);
	read.optional_is_the_constant = read.optional_value && HoldsChildrenOf(*read.optional_value, *arguments[1]);
	return nullptr;
}

void ReadConstantsExec(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value::BOOLEAN(true), count_t(args.size()));
}
} // namespace

TEST_CASE("A function bind reads a constant argument without rebuilding its value", "[api]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	auto read = make_shared_ptr<ReadConstants>();
	ScalarFunction function("read_constants", {LogicalType::ANY, LogicalType::ANY}, LogicalType::BOOLEAN,
	                        ReadConstantsExec);
	function.SetBindCallback(ReadConstantsBind);
	// the bind is also called for a NULL argument
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetExtraFunctionInfo(read);
	CreateScalarFunctionInfo info(std::move(function));
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });

	SECTION("A constant hands over its value") {
		// getvariable binds to a constant that holds the value of the variable
		REQUIRE_NO_FAIL(con.Query("SET VARIABLE nested = {'a': {'b': [1, 2, 3]}, 'c': 'text'}"));
		REQUIRE_NO_FAIL(con.Query("SET VARIABLE numbers = [[1, 2], [3]]"));
		REQUIRE_NO_FAIL(con.Query("SELECT read_constants(getvariable('nested'), getvariable('numbers'))"));
		Value nested;
		Value numbers;
		auto &client_config = ClientConfig::GetConfig(*con.context);
		REQUIRE(client_config.GetUserVariable(Identifier("nested"), nested));
		REQUIRE(client_config.GetUserVariable(Identifier("numbers"), numbers));
		REQUIRE(Value::NotDistinctFrom(read->required, nested));
		REQUIRE(read->optional_value.has_value());
		REQUIRE(Value::NotDistinctFrom(*read->optional_value, numbers));
		REQUIRE(read->required_is_the_constant);
		REQUIRE(read->optional_is_the_constant);
	}
	SECTION("An argument that is not a constant is evaluated") {
		REQUIRE_NO_FAIL(con.Query("SELECT read_constants({'a': 40 + 2}, [1 + 1, 3])"));
		REQUIRE(Value::NotDistinctFrom(read->required, Value::STRUCT({{"a", Value::INTEGER(42)}})));
		REQUIRE(read->optional_value.has_value());
		REQUIRE(Value::NotDistinctFrom(*read->optional_value,
		                               Value::LIST(LogicalType::INTEGER, {Value::INTEGER(2), Value::INTEGER(3)})));
		REQUIRE(!read->required_is_the_constant);
		REQUIRE(!read->optional_is_the_constant);
	}
	SECTION("A NULL constant is refused where NULL is not accepted") {
		auto result = con.Query("SELECT read_constants(NULL, 1)");
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "must not be NULL"));
	}
	SECTION("An argument that is not foldable has no constant") {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT range AS i FROM range(3)"));
		REQUIRE_NO_FAIL(con.Query("SELECT read_constants(42, i) FROM numbers"));
		REQUIRE(read->required.GetValue<int64_t>() == 42);
		REQUIRE(!read->optional_value.has_value());
	}
}
