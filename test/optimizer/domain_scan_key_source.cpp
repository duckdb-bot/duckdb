#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

// SQL has no table whose scan cannot be serialized, a storage extension can have one
static void RefuseSerialization(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	for (auto &child : plan->children) {
		RefuseSerialization(input, child);
	}
	if (plan->type != LogicalOperatorType::LOGICAL_GET) {
		return;
	}
	auto &function = plan->Cast<LogicalGet>().function;
	function.serialize = [](Serializer &, const optional_ptr<const FunctionData>, const BoundTableFunction &) {
		throw NotImplementedException("this scan cannot be serialized");
	};
	function.deserialize = [](Deserializer &, BoundTableFunction &) -> unique_ptr<FunctionData> {
		throw NotImplementedException("this scan cannot be deserialized");
	};
}

TEST_CASE("Aggregate domains do not need a scan that can be copied", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	OptimizerExtension extension;
	extension.pre_optimize_function = RefuseSerialization;
	OptimizerExtension::Register(DBConfig::GetConfig(*con.context), std::move(extension));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT (i % 100)::INTEGER k, (i // 100)::DOUBLE v "
	                          "FROM range(10000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE dimension AS SELECT i::INTEGER k, i < 5 AS selected FROM range(100) t(i)"));
	auto result = con.Query("SELECT sum(f.v)::BIGINT FROM fact f, dimension d WHERE f.k = d.k AND d.selected "
	                        "AND f.v < (SELECT 0.2 * avg(i.v) FROM fact i WHERE i.k = d.k)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {225}));
}
