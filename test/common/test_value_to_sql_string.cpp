#include "catch.hpp"
#include "test_helpers.hpp"

using namespace duckdb;
using namespace std;

// Evaluates `SELECT <expr>` and returns the resulting scalar Value.
static Value EvalScalar(Connection &con, const string &expr) {
	auto result = con.Query("SELECT " + expr);
	REQUIRE_NO_FAIL(*result);
	return result->Collection().GetValue(0, 0);
}

// Asserts the round-trip contract of Value::ToSQLString(): rendering a Value to
// SQL and re-parsing it yields a Value with the same type and contents.
static void RequireRoundTrip(Connection &con, const string &expr) {
	auto original = EvalScalar(con, expr);
	auto sql = original.ToSQLString();
	INFO("expr=" << expr << " ToSQLString=" << sql);
	auto roundtripped = EvalScalar(con, sql);
	REQUIRE(roundtripped.type() == original.type());
	REQUIRE(roundtripped.ToString() == original.ToString());
}

TEST_CASE("Value::ToSQLString round-trips MAP values", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);

	// flat string-keyed map
	RequireRoundTrip(con, "MAP {'a': 'b', 'c': 'd'}");
	// integer-keyed / integer-valued map
	RequireRoundTrip(con, "MAP {1: 10, 2: 20}");
	// empty map needs an explicit cast to keep its element types
	RequireRoundTrip(con, "MAP {}::MAP(VARCHAR, VARCHAR)");
	// nested map
	RequireRoundTrip(con, "MAP {'a': MAP {'b': 1}}");
	// map with LIST values
	RequireRoundTrip(con, "MAP {'a': [1, 2, 3]}");
	// map with STRUCT values
	RequireRoundTrip(con, "MAP {'a': {'x': 1, 'y': 2}}");
	// map with a NULL value
	RequireRoundTrip(con, "MAP {'k': NULL}::MAP(VARCHAR, VARCHAR)");
	// keys/values that require single-quote escaping
	RequireRoundTrip(con, "MAP {'it''s': 'a''b'}");
	// the explicit cast also preserves narrower integer subtypes
	RequireRoundTrip(con, "MAP {1::SMALLINT: 2::SMALLINT}");
}

TEST_CASE("Value::ToSQLString round-trips STRUCT, BIT and UNION values", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);

	SECTION("STRUCT key containing a quote") {
		RequireRoundTrip(con, "{'it''s': 42}");
	}
	SECTION("BIT value") {
		RequireRoundTrip(con, "'101'::BIT");
	}
	SECTION("UNION member types") {
		RequireRoundTrip(con, "union_value(i := 42::SMALLINT)::UNION(i SMALLINT, s VARCHAR)");
	}
}

TEST_CASE("Value::ToSQLString round-trips typed VARIANT payloads", "[api][value_sql]") {
	DuckDB db;
	Connection con(db);
	duckdb::vector<string> payloads {"NULL",
	                                 "true",
	                                 "false",
	                                 "'hello'",
	                                 "'it''s a duck'",
	                                 "''",
	                                 "'🦆'",
	                                 "chr(0)",
	                                 "'a' || chr(0) || 'b'",
	                                 "chr(0) || chr(0)",
	                                 "-7::TINYINT",
	                                 "-7::SMALLINT",
	                                 "-7::INTEGER",
	                                 "-7::BIGINT",
	                                 "-7::HUGEINT",
	                                 "7::UTINYINT",
	                                 "7::USMALLINT",
	                                 "7::UINTEGER",
	                                 "7::UBIGINT",
	                                 "7::UHUGEINT",
	                                 "1.25::FLOAT",
	                                 "1.25::DOUBLE",
	                                 "'NaN'::DOUBLE",
	                                 "'Infinity'::DOUBLE",
	                                 "'-Infinity'::FLOAT",
	                                 "12.34::DECIMAL(9,2)",
	                                 "12.34::DECIMAL(38,2)",
	                                 "1234567890123456789012345678901234567890::BIGNUM",
	                                 "DATE '2025-01-02'",
	                                 "TIME '12:34:56'",
	                                 "'12:34:56.123456789'::TIME_NS",
	                                 "'12:34:56+01'::TIMETZ",
	                                 "TIMESTAMP '2025-01-02 12:34:56'",
	                                 "'2025-01-02 12:34:56'::TIMESTAMP_S",
	                                 "'2025-01-02 12:34:56.123'::TIMESTAMP_MS",
	                                 "'2025-01-02 12:34:56.123456789'::TIMESTAMP_NS",
	                                 "'2025-01-02 12:34:56+01'::TIMESTAMPTZ",
	                                 "'2025-01-02 12:34:56.123456789+01'::TIMESTAMPTZ_NS",
	                                 "INTERVAL '1 day 2 seconds'",
	                                 "'00000000-0000-0000-0000-000000000001'::UUID",
	                                 "'a\\x00b'::BLOB",
	                                 "'a''b'::BLOB",
	                                 "'10101'::BIT",
	                                 "'POINT (1 2)'::GEOMETRY",
	                                 "[]::SMALLINT[]",
	                                 "[1::SMALLINT,2::SMALLINT,NULL]",
	                                 "[1::SMALLINT::VARIANT,'x'::VARIANT,NULL::VARIANT]",
	                                 "[NULL,NULL]",
	                                 "{}",
	                                 "{'empty': {}, 'n': NULL}",
	                                 "{'it''s': 7::SMALLINT, 'nested': ['x',NULL]}",
	                                 "{'slash\\key': {'🦆': 12.34::DECIMAL(9,2)}}",
	                                 "{'items': [1::SMALLINT::VARIANT, {'key': 'value'}::VARIANT]}"};
	// objects with an empty key or with keys that differ only in case, which no struct literal can write
	duckdb::vector<string> aggregate_payloads {
	    "(SELECT variant_group_object(k, v) FROM (VALUES ('', 1::SMALLINT::VARIANT)) t(k, v))",
	    "(SELECT variant_group_object(k, v) FROM (VALUES ('', 1::SMALLINT::VARIANT), ('a', 'x'::VARIANT), ('b', "
	    "NULL::VARIANT)) t(k, v))",
	    "{'a': (SELECT variant_group_object(k, v) FROM (VALUES ('', [2::TINYINT]::VARIANT)) t(k, v))}",
	    "[(SELECT variant_group_object(k, v) FROM (VALUES ('', 'it''s'::VARIANT)) t(k, v)), NULL::VARIANT]",
	    "(SELECT variant_group_object(k, v) FROM (VALUES ('', (SELECT variant_group_object(k, v) FROM (VALUES ('', "
	    "3::VARIANT)) t(k, v)))) t(k, v))",
	    "(SELECT variant_group_object(k, v) FROM (VALUES ('a', 1::SMALLINT::VARIANT), ('A', 'x'::VARIANT)) t(k, v))",
	    "[{'n': (SELECT variant_group_object(k, v) FROM (VALUES ('b', NULL::VARIANT), ('Key', 2::VARIANT), ('kEY', "
	    "[3::TINYINT]::VARIANT)) t(k, v))}]"};
	payloads.insert(payloads.end(), aggregate_payloads.begin(), aggregate_payloads.end());
	// the values under an empty key keep their types, also when a macro shadows the aggregate that builds the object
	auto flat = EvalScalar(con, "(" + aggregate_payloads[0] + ")::VARIANT").ToSQLString();
	auto nested = EvalScalar(con, "(" + aggregate_payloads[2] + ")::VARIANT").ToSQLString();
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO variant_group_object(k, v) AS NULL::VARIANT"));
	REQUIRE(EvalScalar(con, "variant_typeof(variant_extract(" + flat + ", ''))") == Value("INT16"));
	REQUIRE(EvalScalar(con, "variant_typeof(variant_extract(variant_extract(variant_extract(" + nested +
	                            ", 'a'), ''), 1))") == Value("INT8"));
	REQUIRE_NO_FAIL(con.Query("DROP MACRO variant_group_object"));
	for (auto &payload : payloads) {
		INFO(payload);
		auto expression = "(" + payload + ")::VARIANT";
		auto original = EvalScalar(con, expression);
		auto rendered = original.ToSQLString();
		INFO(rendered);
		auto rebound = EvalScalar(con, rendered);
		REQUIRE(rebound.type() == original.type());
		REQUIRE(EvalScalar(con, "(" + expression + ") IS NOT DISTINCT FROM (" + rendered + ")") ==
		        Value::BOOLEAN(true));
		REQUIRE(EvalScalar(con, "variant_typeof(" + rendered + ")") ==
		        EvalScalar(con, "variant_typeof(" + expression + ")"));
	}
	for (auto &expression : {"[1::SMALLINT::VARIANT,'x'::VARIANT]", "{'v': 7::SMALLINT::VARIANT}",
	                         "MAP {'v': 7::SMALLINT::VARIANT}", "union_value(v := 7::SMALLINT::VARIANT)"}) {
		RequireRoundTrip(con, expression);
	}
	for (auto &expression : {"[1::SMALLINT::VARIANT,'x'::VARIANT]::VARIANT", "{'v': 7::SMALLINT}::VARIANT"}) {
		auto rendered = EvalScalar(con, expression).ToSQLString();
		auto selector = expression[0] == '[' ? "[1]" : ".v";
		REQUIRE(EvalScalar(con, "variant_typeof((" + rendered + ")" + selector + ")") == Value("INT16"));
	}
	string deep = "{'it''s': [7::SMALLINT::VARIANT, 12.34::DECIMAL(9,2)::VARIANT, 'a''b'::VARIANT]}::VARIANT";
	string path;
	for (idx_t depth = 0; depth < 12; depth++) {
		deep = "{'nested': [" + deep + ", NULL::VARIANT]}::VARIANT";
		path += ".nested[1]";
	}
	auto rendered = EvalScalar(con, deep).ToSQLString();
	REQUIRE(EvalScalar(con, "(" + deep + ") IS NOT DISTINCT FROM (" + rendered + ")") == Value::BOOLEAN(true));
	for (auto index : {"[1]", "[2]", "[3]"}) {
		auto child_path = path + "['it''s']" + index;
		REQUIRE(EvalScalar(con, "variant_typeof((" + deep + ")" + child_path + ")") ==
		        EvalScalar(con, "variant_typeof((" + rendered + ")" + child_path + ")"));
	}
}

TEST_CASE("Value::ToSQLString round-trips JSON-derived supported VARIANT objects", "[api][value_sql]") {
	DuckDB db;
	Connection con(db);
	if (!db.instance->ExtensionIsLoaded("json")) {
		WARN("JSON extension required for empty VARIANT key coverage");
		return;
	}
	for (auto json : {"{}", "{\"a\":1}", "{\"outer\":{\"x\":2}}", "{\"\\u0000\":1}", "{\"a\":1,\"A\":2}"}) {
		auto original = "'" + string(json) + "'::JSON::VARIANT";
		auto rendered = EvalScalar(con, original).ToSQLString();
		REQUIRE(EvalScalar(con, "(" + original + ") IS NOT DISTINCT FROM (" + rendered + ")") == Value::BOOLEAN(true));
		for (auto function : {"variant_typeof", "variant_keys"}) {
			REQUIRE(EvalScalar(con, string(function) + "(" + original + ")") ==
			        EvalScalar(con, string(function) + "(" + rendered + ")"));
		}
	}
}

TEST_CASE("Value::ToSQLString renders VARIANT values of any nesting depth", "[api][value_sql]") {
	DuckDB db;
	Connection con(db);
	if (!db.instance->ExtensionIsLoaded("json")) {
		WARN("JSON extension required for deep VARIANT coverage");
		return;
	}
	auto array = [](idx_t levels) {
		auto depth = to_string(levels);
		return "(repeat('[', " + depth + ") || 'true' || repeat(']', " + depth + "))::JSON::VARIANT";
	};
	auto object = [](idx_t levels) {
		auto depth = to_string(levels);
		return "(repeat('{\"k\":', " + depth + ") || 'true' || repeat('}', " + depth + "))::JSON::VARIANT";
	};
	for (auto &original : {array(200), object(200)}) {
		auto rendered = EvalScalar(con, original).ToSQLString();
		REQUIRE(EvalScalar(con, "(" + original + ") IS NOT DISTINCT FROM (" + rendered + ")") == Value::BOOLEAN(true));
	}
	const idx_t levels = 5000;
	const string leaf = "CAST(CAST(true AS BOOLEAN) AS VARIANT)";
	REQUIRE(EvalScalar(con, array(levels)).ToSQLString() ==
	        StringUtil::Repeat("CAST([", levels) + leaf + StringUtil::Repeat("] AS VARIANT)", levels));
	REQUIRE(EvalScalar(con, object(levels)).ToSQLString() ==
	        StringUtil::Repeat("CAST({'k': ", levels) + leaf + StringUtil::Repeat("} AS VARIANT)", levels));
}

TEST_CASE("Value::ToSQLString preserves negative floating zero", "[api][value_sql]") {
	DuckDB db;
	Connection con(db);
	for (auto type : {"FLOAT", "DOUBLE"}) {
		for (auto suffix : {"", "::VARIANT"}) {
			auto expression = "'-0.0'::" + string(type) + suffix;
			auto original = EvalScalar(con, expression);
			auto rendered = original.ToSQLString();
			REQUIRE(EvalScalar(con, rendered).type() == original.type());
			REQUIRE(EvalScalar(con, "1.0 / (" + rendered + ")::DOUBLE") ==
			        EvalScalar(con, "1.0 / (" + expression + ")::DOUBLE"));
		}
	}
}
