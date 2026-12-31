#include "catch.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "test_helpers.hpp"

#include <fstream>

using namespace duckdb;

namespace {

//! Casts three strings to the type the way the CSV reader does. The second string has an inner value that does not
//! convert
bool CastStrings(Connection &con, const duckdb::vector<string> &values, Vector &result, bool nullify_parent) {
	Vector source(LogicalType::VARCHAR, values.size());
	{
		auto writer = FlatVector::Writer<string_t>(source, values.size());
		for (auto &value : values) {
			writer.WriteValue(value);
		}
	}
	string error_message;
	return VectorOperations::TryCast(*con.context, source, result, values.size(), &error_message, false,
	                                 nullify_parent);
}

//! Texts that are cast to one type together
struct TypedTexts {
	string type;
	duckdb::vector<string> texts;
};

//! Texts that are cast to a struct together, and whether the row of each is valid afterwards
struct StructTexts {
	duckdb::vector<string> texts;
	duckdb::vector<bool> valid;
};

//! A cast from VARCHAR that succeeds with a NULL for the text nil, fails for the text bad and gives 42 otherwise
bool NilCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto values = source.Values<string_t>();
	auto writer = FlatVector::Writer<int64_t>(result, count);
	bool all_converted = true;
	for (idx_t i = 0; i < count; i++) {
		const auto value = values[i];
		if (!value.IsValid()) {
			writer.WriteNull();
			continue;
		}
		const auto text = value.GetValue().GetString();
		if (text == "nil") {
			writer.WriteNull();
		} else if (text == "bad") {
			HandleCastError::AssignError("nil_int refuses the text bad", parameters);
			writer.WriteNull();
			all_converted = false;
		} else {
			writer.WriteValue(42);
		}
	}
	return all_converted;
}

//! The local state of the cast below, which counts its calls
struct RetryCastState : public FunctionLocalState {
	idx_t calls = 0;
};

duckdb::unique_ptr<FunctionLocalState> RetryCastInit(CastLocalStateParameters &) {
	return make_uniq<RetryCastState>();
}

//! A cast from VARCHAR that fails for the text once in the first call of a local state only, for the text crowd
//! when it is cast together with other values, and for the text always in every call. It succeeds with a NULL for
//! the text nil and gives 42 otherwise. Asked again about a value alone, it does not answer the same for crowd
bool RetryCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto &state = parameters.local_state->Cast<RetryCastState>();
	state.calls++;
	auto values = source.Values<string_t>();
	auto writer = FlatVector::Writer<int64_t>(result, count);
	bool all_converted = true;
	for (idx_t i = 0; i < count; i++) {
		const auto value = values[i];
		if (!value.IsValid()) {
			writer.WriteNull();
			continue;
		}
		const auto text = value.GetValue().GetString();
		if (text == "nil") {
			writer.WriteNull();
		} else if (text == "always" || (text == "once" && state.calls == 1) || (text == "crowd" && count > 1)) {
			HandleCastError::AssignError("retry_int refuses the text " + text, parameters);
			writer.WriteNull();
			all_converted = false;
		} else {
			writer.WriteValue(42);
		}
	}
	return all_converted;
}

//! How many local states the cast below was given, with and without a client context
struct ContextCastCounts {
	atomic<idx_t> with_context {0};
	atomic<idx_t> without_context {0};
};

struct ContextCastData : public BoundCastData {
	explicit ContextCastData(duckdb::shared_ptr<ContextCastCounts> counts_p) : counts(std::move(counts_p)) {
	}

	duckdb::unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<ContextCastData>(counts);
	}

	duckdb::shared_ptr<ContextCastCounts> counts;
};

struct ContextCastState : public FunctionLocalState {};

//! The local state of a cast that needs the client context of its query, the way a cast of an extension can
duckdb::unique_ptr<FunctionLocalState> ContextCastInit(CastLocalStateParameters &parameters) {
	auto &counts = *parameters.cast_data->Cast<ContextCastData>().counts;
	if (!parameters.context) {
		counts.without_context++;
		throw InvalidInputException("context_int needs the client context of its query");
	}
	counts.with_context++;
	return make_uniq<ContextCastState>();
}

LogicalType ParseType(Connection &con, const string &type_name) {
	auto result = con.Query("SELECT NULL::" + type_name);
	REQUIRE_NO_FAIL(*result);
	return result->GetTypes()[0];
}

} // namespace

TEST_CASE("A nested string cast that nullifies the parent sets the whole row to NULL", "[cast]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);

	// a struct. Its members are NULL in the row that is set to NULL, the members of a nested struct too
	const string struct_type_name = "STRUCT(a BIGINT, b VARCHAR, s STRUCT(x BIGINT, y VARCHAR))";
	const duckdb::vector<string> struct_values {"{'a': 1, 'b': p, 's': {'x': 1, 'y': p}}",
	                                            "{'a': x, 'b': q, 's': {'x': 2, 'y': q}}",
	                                            "{'a': 3, 'b': r, 's': {'x': 3, 'y': r}}"};
	const auto struct_type = ParseType(con, struct_type_name);
	con.BeginTransaction();
	for (bool nullify_parent : {false, true}) {
		CAPTURE(nullify_parent);
		Vector result(struct_type, struct_values.size());
		REQUIRE(!CastStrings(con, struct_values, result, nullify_parent));
		auto validity = result.Validity();
		REQUIRE(validity.IsValid(0));
		REQUIRE(validity.IsValid(1) == !nullify_parent);
		REQUIRE(validity.IsValid(2));
		auto &members = StructVector::GetEntries(result);
		REQUIRE(members.size() == 3);
		// the member that did not convert is NULL either way, the others only with their row
		REQUIRE(!members[0].Validity().IsValid(1));
		REQUIRE(members[1].Validity().IsValid(1) == !nullify_parent);
		REQUIRE(members[2].Validity().IsValid(1) == !nullify_parent);
		for (auto &nested_member : StructVector::GetEntries(members[2])) {
			REQUIRE(nested_member.Validity().IsValid(1) == !nullify_parent);
		}
		// the rows around it keep their values
		for (idx_t row : {0, 2}) {
			for (auto &member : members) {
				REQUIRE(member.Validity().IsValid(row));
			}
		}
		REQUIRE(result.GetValue(0).ToString() == "{'a': 1, 'b': p, 's': {'x': 1, 'y': p}}");
		REQUIRE(result.GetValue(2).ToString() == "{'a': 3, 'b': r, 's': {'x': 3, 'y': r}}");
	}

	// a member that fails inside a nested struct takes the outer row with it
	{
		const duckdb::vector<string> nested_values {"{'a': 1, 'b': p, 's': {'x': 1, 'y': p}}",
		                                            "{'a': 2, 'b': q, 's': {'x': x, 'y': q}}",
		                                            "{'a': 3, 'b': r, 's': {'x': 3, 'y': r}}"};
		Vector result(struct_type, nested_values.size());
		REQUIRE(!CastStrings(con, nested_values, result, true));
		REQUIRE(!result.Validity().IsValid(1));
		for (auto &member : StructVector::GetEntries(result)) {
			REQUIRE(!member.Validity().IsValid(1));
			REQUIRE(member.Validity().IsValid(0));
			REQUIRE(member.Validity().IsValid(2));
		}
	}
	con.Rollback();

	// a fixed size array and a map
	for (auto &entry : duckdb::vector<TypedTexts> {{"BIGINT[2]", {"[1, 2]", "[1, x]", "[3, 4]"}},
	                                               {"MAP(VARCHAR, BIGINT)", {"{k=1}", "{k=x}", "{k=3}"}}}) {
		const auto type = ParseType(con, entry.type);
		con.BeginTransaction();
		for (bool nullify_parent : {false, true}) {
			CAPTURE(entry.type, nullify_parent);
			Vector result(type, entry.texts.size());
			REQUIRE(!CastStrings(con, entry.texts, result, nullify_parent));
			auto validity = result.Validity();
			REQUIRE(validity.IsValid(0));
			REQUIRE(validity.IsValid(1) == !nullify_parent);
			REQUIRE(validity.IsValid(2));
			REQUIRE(result.GetValue(0).ToString() == entry.texts[0]);
			REQUIRE(result.GetValue(2).ToString() == entry.texts[2]);
		}
		con.Rollback();
	}
}

TEST_CASE("A nested string cast that nullifies the parent keeps a row whose NULL comes from a cast that worked",
          "[cast]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE nil_int AS BIGINT"));
	CastFunctionSet::Get(*con.context)
	    .RegisterCastFunction(LogicalType::VARCHAR, ParseType(con, "nil_int"), BoundCastInfo(NilCast));

	// in every type the first value has a NULL inside that is no failure, and the second value fails. The cast
	// registered for nil_int serves BIGINT as well, so the other struct member is an INTEGER
	duckdb::vector<TypedTexts> cases {
	    {"STRUCT(a INTEGER, b nil_int)", {"{'a': 1, 'b': nil}", "{'a': x, 'b': 7}", "{'a': 3, 'b': 7}"}},
	    {"nil_int[]", {"[nil, 7]", "[7, bad]", "[7]"}},
	    {"nil_int[2]", {"[nil, 7]", "[7, bad]", "[7, 7]"}},
	    {"MAP(VARCHAR, nil_int)", {"{k=nil}", "{k=bad}", "{k=7}"}},
	    {"STRUCT(a INTEGER, b nil_int)[]", {"[{'a': 1, 'b': nil}]", "[{'a': x, 'b': 7}]", "[{'a': 3, 'b': 7}]"}}};
	const duckdb::vector<string> first_values {"{'a': 1, 'b': NULL}", "[NULL, 42]", "[NULL, 42]", "{k=NULL}",
	                                           "[{'a': 1, 'b': NULL}]"};
	for (idx_t case_idx = 0; case_idx < cases.size(); case_idx++) {
		auto &entry = cases[case_idx];
		const auto type = ParseType(con, entry.type);
		con.BeginTransaction();
		for (bool nullify_parent : {false, true}) {
			CAPTURE(entry.type, nullify_parent);
			Vector result(type, entry.texts.size());
			REQUIRE(!CastStrings(con, entry.texts, result, nullify_parent));
			auto validity = result.Validity();
			REQUIRE(validity.IsValid(0));
			REQUIRE(validity.IsValid(1) == !nullify_parent);
			REQUIRE(validity.IsValid(2));
			REQUIRE(result.GetValue(0).ToString() == first_values[case_idx]);
		}
		con.Rollback();
	}

	// a row that the split refuses is NULL either way. Its own value that fails explains the failed cast, so the
	// NULL of the first row is no failure here either. Nor is it when the split is all that failed
	duckdb::vector<TypedTexts> split_cases {{"nil_int[]", {"[nil]", "[bad]tail", "[7]"}},
	                                        {"nil_int[]", {"[nil]", "[good]tail", "[good]"}},
	                                        {"nil_int[1]", {"[nil]", "[bad]tail", "[7]"}},
	                                        {"MAP(VARCHAR, nil_int)", {"{k=nil}", "{k=bad}tail", "{k=7}"}}};
	for (auto &entry : split_cases) {
		const auto type = ParseType(con, entry.type);
		con.BeginTransaction();
		for (bool nullify_parent : {false, true}) {
			CAPTURE(entry.type, nullify_parent);
			Vector result(type, entry.texts.size());
			REQUIRE(!CastStrings(con, entry.texts, result, nullify_parent));
			auto validity = result.Validity();
			REQUIRE(validity.IsValid(0));
			REQUIRE(!validity.IsValid(1));
			REQUIRE(validity.IsValid(2));
		}
		con.Rollback();
	}

	// the reader keeps that row, names the line that failed, and skips only that one
	const auto file = TestCreatePath("nullify_parent_cast.csv");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT unnest(['{''a'': 1, ''b'': nil}', '{''a'': x, ''b'': 7}', "
	                          "'{''a'': 3, ''b'': 7}'])) TO '" +
	                          file + "' (HEADER false, QUOTE '', DELIM '|')"));
	const string read = "SELECT v.a, v.b FROM read_csv('" + file +
	                    "', columns = {'v': 'STRUCT(a INTEGER, b nil_int)'}, header = false, auto_detect = false, "
	                    "delim = '|', quote = ''";
	auto result = con.Query(read + ")");
	REQUIRE(result->HasError());
	REQUIRE_THAT(result->GetError(), Catch::Contains("CSV Error on Line: 2"));
	result = con.Query(read + ", ignore_errors = true)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 3}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value(), 42}));

	// and with a line that the split refuses it names that line, not the one with the NULL
	const auto split_file = TestCreatePath("nullify_parent_cast_split.csv");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT unnest(['[nil]', '[bad]tail', '[7]'])) TO '" + split_file +
	                          "' (HEADER false, QUOTE '', DELIM '|')"));
	const string split_read = "SELECT v[1] FROM read_csv('" + split_file +
	                          "', columns = {'v': 'nil_int[1]'}, header = false, auto_detect = false, delim = '|', "
	                          "quote = ''";
	result = con.Query(split_read + ")");
	REQUIRE(result->HasError());
	REQUIRE_THAT(result->GetError(), Catch::Contains("CSV Error on Line: 2"));
	result = con.Query(split_read + ", ignore_errors = true)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {Value(), 42}));

	// the same for a list whose second line only the split refuses, every value of the file converts
	const auto parse_file = TestCreatePath("nullify_parent_cast_parse.csv");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT unnest(['[nil]', '[good]tail', '[good]'])) TO '" + parse_file +
	                          "' (HEADER false, QUOTE '', DELIM '|')"));
	const string parse_read = "SELECT v[1] FROM read_csv('" + parse_file +
	                          "', columns = {'v': 'nil_int[]'}, header = false, auto_detect = false, delim = '|', "
	                          "quote = ''";
	result = con.Query(parse_read + ")");
	REQUIRE(result->HasError());
	REQUIRE_THAT(result->GetError(), Catch::Contains("CSV Error on Line: 2"));
	result = con.Query(parse_read + ", ignore_errors = true)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {Value(), 42}));
}

TEST_CASE("A nested string cast that nullifies the parent finds the failed value under many levels", "[cast]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);

	// a list in a list, forty times. Finding the value that failed costs one more cast per level, not twice as many
	const idx_t depth = 40;
	LogicalType type = LogicalType::BIGINT;
	string open;
	string close;
	for (idx_t level = 0; level < depth; level++) {
		type = LogicalType::LIST(type);
		open += "[";
		close += "]";
	}
	const duckdb::vector<string> values {open + "1" + close, open + "x" + close, open + "3" + close};
	con.BeginTransaction();
	for (bool nullify_parent : {false, true}) {
		CAPTURE(nullify_parent);
		Vector result(type, values.size());
		REQUIRE(!CastStrings(con, values, result, nullify_parent));
		auto validity = result.Validity();
		REQUIRE(validity.IsValid(0));
		REQUIRE(validity.IsValid(1) == !nullify_parent);
		REQUIRE(validity.IsValid(2));
		REQUIRE(result.GetValue(0).ToString() == values[0]);
		REQUIRE(result.GetValue(2).ToString() == values[2]);
	}
	con.Rollback();
}

TEST_CASE("A nested string cast that nullifies the parent marks the row of a cast that fails only once", "[cast]") {
	// the cast is registered as volatile, or it only behaves that way
	for (bool is_volatile : {true, false}) {
		auto config = GetTestConfig();
		DuckDB db(nullptr, config.get());
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TYPE retry_int AS BIGINT"));
		BoundCastInfo cast(RetryCast, nullptr, RetryCastInit);
		if (is_volatile) {
			cast.SetStability(FunctionStability::VOLATILE);
		}
		CastFunctionSet::Get(*con.context)
		    .RegisterCastFunction(LogicalType::VARCHAR, ParseType(con, "retry_int"), std::move(cast));

		// the second value fails in the cast of the batch. Cast again alone, with a local state of its own, the
		// text once fails again and the text crowd does not
		duckdb::vector<TypedTexts> cases {
		    {"retry_int[]", {"[good]", "[once]", "[good]"}},
		    {"retry_int[1]", {"[good]", "[once]", "[good]"}},
		    {"MAP(VARCHAR, retry_int)", {"{k=good}", "{k=once}", "{k=good}"}},
		    {"STRUCT(a INTEGER, b retry_int)", {"{'a': 1, 'b': good}", "{'a': 2, 'b': once}", "{'a': 3, 'b': good}"}},
		    {"retry_int[]", {"[good]", "[crowd]", "[good]"}},
		    {"retry_int[1]", {"[good]", "[crowd]", "[good]"}},
		    {"MAP(VARCHAR, retry_int)", {"{k=good}", "{k=crowd}", "{k=good}"}},
		    {"STRUCT(a INTEGER, b retry_int)", {"{'a': 1, 'b': good}", "{'a': 2, 'b': crowd}", "{'a': 3, 'b': good}"}}};
		for (auto &entry : cases) {
			const auto type = ParseType(con, entry.type);
			con.BeginTransaction();
			for (bool nullify_parent : {false, true}) {
				CAPTURE(is_volatile, entry.type, nullify_parent);
				Vector result(type, entry.texts.size());
				REQUIRE(!CastStrings(con, entry.texts, result, nullify_parent));
				auto validity = result.Validity();
				REQUIRE(validity.IsValid(0));
				REQUIRE(validity.IsValid(1) == !nullify_parent);
				REQUIRE(validity.IsValid(2));
			}
			con.Rollback();
		}

		// a struct asks only the members whose cast failed, and each of them on its own
		const auto struct_type = ParseType(con, "STRUCT(a INTEGER, b retry_int)");
		duckdb::vector<StructTexts> member_cases {
		    // the NULL of a member cast that worked stays, also when that cast is volatile
		    {{"{'a': 1, 'b': nil}", "{'a': x, 'b': good}", "{'a': 3, 'b': good}"}, {true, false, true}},
		    // a member that fails only in the batch is not hidden by another member that fails
		    {{"{'a': 1, 'b': good}", "{'a': x, 'b': good}", "{'a': 3, 'b': once}"}, {true, false, false}},
		    {{"{'a': 1, 'b': good}", "{'a': x, 'b': good}", "{'a': 3, 'b': crowd}"}, {true, false, false}},
		    // a row that fails in two members leaves the other rows of the second member alone
		    {{"{'a': 1, 'b': nil}", "{'a': x, 'b': always}", "{'a': 3, 'b': good}"}, {!is_volatile, false, true}}};
		for (auto &entry : member_cases) {
			con.BeginTransaction();
			Vector result(struct_type, entry.texts.size());
			REQUIRE(!CastStrings(con, entry.texts, result, true));
			auto validity = result.Validity();
			for (idx_t row = 0; row < entry.texts.size(); row++) {
				CAPTURE(is_volatile, entry.texts[row]);
				const bool expected = entry.valid[row];
				REQUIRE(validity.IsValid(row) == expected);
			}
			con.Rollback();
		}

		// next to a value that fails again, the one that failed in the first call of its state fails again as well,
		// and the one that failed only among others is found for a volatile cast alone, which is not asked again
		const auto type = ParseType(con, "retry_int[]");
		for (auto &text : {"once", "crowd"}) {
			const duckdb::vector<string> values {"[good]", string("[") + text + "]", "[always]"};
			con.BeginTransaction();
			Vector result(type, values.size());
			REQUIRE(!CastStrings(con, values, result, true));
			auto validity = result.Validity();
			CAPTURE(is_volatile, text);
			REQUIRE(validity.IsValid(0));
			REQUIRE(validity.IsValid(1) == (string(text) == "crowd" && !is_volatile));
			REQUIRE(!validity.IsValid(2));
			con.Rollback();
		}
	}
}

TEST_CASE("A nested string cast that nullifies the parent asks again with the client context of its batch", "[cast]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE context_int AS BIGINT"));
	auto counts = make_shared_ptr<ContextCastCounts>();
	CastFunctionSet::Get(*con.context)
	    .RegisterCastFunction(LogicalType::VARCHAR, ParseType(con, "context_int"),
	                          BoundCastInfo(NilCast, make_uniq<ContextCastData>(counts), ContextCastInit));

	// the value that fails is cast again with a local state of its own, which the cast refuses to make without the
	// client context
	duckdb::vector<TypedTexts> cases {
	    {"context_int[]", {"[good]", "[bad]", "[good]"}},
	    {"context_int[1]", {"[good]", "[bad]", "[good]"}},
	    {"MAP(VARCHAR, context_int)", {"{k=good}", "{k=bad}", "{k=good}"}},
	    {"STRUCT(a INTEGER, b context_int)", {"{'a': 1, 'b': good}", "{'a': 2, 'b': bad}", "{'a': 3, 'b': good}"}},
	    {"context_int[][]", {"[[good]]", "[[bad]]", "[[good]]"}}};
	for (auto &entry : cases) {
		const auto type = ParseType(con, entry.type);
		con.BeginTransaction();
		const idx_t states_before = counts->with_context;
		Vector result(type, entry.texts.size());
		REQUIRE(!CastStrings(con, entry.texts, result, true));
		auto validity = result.Validity();
		CAPTURE(entry.type);
		REQUIRE(validity.IsValid(0));
		REQUIRE(!validity.IsValid(1));
		REQUIRE(validity.IsValid(2));
		// one state for the batch and at least one for the value that is asked again
		REQUIRE(counts->with_context >= states_before + 2);
		REQUIRE(counts->without_context == 0);
		con.Rollback();
	}

	// the CSV reader skips the line of that value
	auto path = TestCreatePath("nested_cast_context.csv");
	{
		std::ofstream file(path);
		file << "[good]\n[bad]\n[fine]\n";
	}
	auto result = con.Query("SELECT v FROM read_csv('" + path +
	                        "', columns = {'v': 'context_int[]'}, auto_detect = false, header = false, "
	                        "delim = '|', quote = '', ignore_errors = true)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 2);
	REQUIRE(result->Collection().GetValue(0, 0).ToString() == "[42]");
	REQUIRE(result->Collection().GetValue(0, 1).ToString() == "[42]");
	REQUIRE(counts->without_context == 0);
	TestDeleteFile(path);
}
