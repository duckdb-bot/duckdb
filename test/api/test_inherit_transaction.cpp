#include "duckdb/function/table_function_input.hpp"
#include "catch.hpp"
#include "duckdb.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/function/table_function_input.hpp"
#include "duckdb/planner/extension_callback.hpp"

using namespace duckdb;

namespace {

static void RequireValue(Connection &con, const string &query, int64_t expected) {
	auto result = con.Query(query);
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(expected)}));
}

//! sql_in_bind(sql): runs `sql` in the binder's transaction and returns the first value it produced as VARCHAR
struct SQLInBindData : public TableFunctionData {
	Value value;
};

struct SQLInBindState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> SQLInBindBind(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto con = Connection::CreateInTransaction(context);
	auto result = con.Query(StringValue::Get(input.inputs[0]));
	if (result->HasError()) {
		result->ThrowError();
	}
	auto data = make_uniq<SQLInBindData>();
	auto &collection = result->Collection();
	data->value = collection.Count() == 0 ? Value(LogicalType::VARCHAR) : collection.GetValue(0, 0).ToString();
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("value");
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> SQLInBindInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SQLInBindState>();
}

void SQLInBindScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SQLInBindState>();
	if (state.done) {
		output.SetChildCardinality(0);
		return;
	}
	state.done = true;
	output.data[0].Append(input.bind_data->Cast<SQLInBindData>().value);
	output.SetChildCardinality(1);
}

//! sql_in_scan(sql): runs `sql` in the scan and returns whether it succeeded, swallowing its error
unique_ptr<FunctionData> SQLInScanBind(ClientContext &, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto data = make_uniq<SQLInBindData>();
	data->value = input.inputs[0];
	return_types.push_back(LogicalType::BOOLEAN);
	names.emplace_back("success");
	return std::move(data);
}

void SQLInScanScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SQLInBindState>();
	if (state.done) {
		output.SetChildCardinality(0);
		return;
	}
	state.done = true;
	auto con = Connection::CreateInTransaction(context);
	auto result = con.Query(StringValue::Get(input.bind_data->Cast<SQLInBindData>().value));
	output.data[0].Append(Value::BOOLEAN(!result->HasError()));
	output.SetChildCardinality(1);
}

void RegisterFunctions(Connection &con) {
	con.BeginTransaction();
	auto &context = *con.context;
	TableFunction in_bind("sql_in_bind", {LogicalType::VARCHAR}, SQLInBindScan, SQLInBindBind, SQLInBindInit);
	CreateTableFunctionInfo bind_info(in_bind);
	Catalog::GetSystemCatalog(context).CreateFunction(context, bind_info);
	TableFunction in_scan("sql_in_scan", {LogicalType::VARCHAR}, SQLInScanScan, SQLInScanBind, SQLInBindInit);
	CreateTableFunctionInfo scan_info(in_scan);
	Catalog::GetSystemCatalog(context).CreateFunction(context, scan_info);
	con.Commit();
}

} // namespace

TEST_CASE("Test a connection that inherits the transaction of another connection", "[api][transaction]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection other(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (1)"));

	SECTION("changes and temporary objects are visible both ways, and commit with the transaction") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (2)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TEMPORARY TABLE tmp AS SELECT 10 AS i"));
		{
			auto child = Connection::CreateInTransaction(*con.context);
			RequireValue(child, "SELECT SUM(i) FROM tbl", 3);
			RequireValue(child, "SELECT SUM(i) FROM tmp", 10);
			REQUIRE_NO_FAIL(child.Query("INSERT INTO tbl VALUES (3)"));
			REQUIRE_NO_FAIL(child.Query("CREATE TABLE tbl2 AS SELECT 100 AS i"));
			RequireValue(con, "SELECT SUM(i) FROM tbl", 6);
			RequireValue(con, "SELECT SUM(i) FROM tbl2", 100);
			RequireValue(other, "SELECT SUM(i) FROM tbl", 1);
			// a connection that inherited from an inheriting connection is in the same transaction
			auto grandchild = Connection::CreateInTransaction(*child.context);
			REQUIRE_NO_FAIL(grandchild.Query("INSERT INTO tbl VALUES (4)"));
			RequireValue(con, "SELECT SUM(i) FROM tbl", 10);
		}
		// closing the connections did not end the transaction
		RequireValue(other, "SELECT SUM(i) FROM tbl", 1);
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 10);
		RequireValue(other, "SELECT SUM(i) FROM tbl2", 100);
	}
	SECTION("a rollback undoes the changes of the inheriting connection") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		{
			auto child = Connection::CreateInTransaction(*con.context);
			REQUIRE_NO_FAIL(child.Query("INSERT INTO tbl VALUES (2)"));
		}
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
		RequireValue(con, "SELECT SUM(i) FROM tbl", 1);
	}
	SECTION("the inheriting connection cannot start or end a transaction") {
		for (auto &statement : {"COMMIT", "ROLLBACK", "BEGIN TRANSACTION", "JOIN TRANSACTION 'x'"}) {
			REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (2)"));
			{
				auto child = Connection::CreateInTransaction(*con.context);
				auto result = child.Query(statement);
				REQUIRE_FAIL(result);
				REQUIRE(StringUtil::Contains(result->GetError(), "inherited its transaction"));
				REQUIRE(!child.IsAutoCommit());
				REQUIRE(child.HasActiveTransaction());
				REQUIRE_THROWS(child.Commit());
			}
			// the refused statement failed in the transaction, which invalidated it: the COMMIT rolls back
			REQUIRE_FAIL(con.Query("SELECT 42"));
			REQUIRE_NO_FAIL(con.Query("COMMIT"));
			RequireValue(other, "SELECT SUM(i) FROM tbl", 1);
		}
	}
	SECTION("a failing statement of the inheriting connection invalidates the transaction") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (2)"));
		{
			auto child = Connection::CreateInTransaction(*con.context);
			REQUIRE_FAIL(child.Query("SELECT * FROM nonexistent"));
			REQUIRE_FAIL(child.Query("SELECT 42"));
		}
		REQUIRE_FAIL(con.Query("SELECT 42"));
		// the COMMIT of an invalidated transaction rolls it back
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
		RequireValue(con, "SELECT SUM(i) FROM tbl", 1);
	}
	SECTION("the transaction cannot commit while an inheriting connection is open") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (2)"));
		auto child = Connection::CreateInTransaction(*con.context);
		REQUIRE_NO_FAIL(child.Query("INSERT INTO tbl VALUES (3)"));
		auto result = con.Query("COMMIT");
		REQUIRE_FAIL(result);
		REQUIRE(StringUtil::Contains(result->GetError(), "inherited the transaction is still open"));
		// the transaction was rolled back, the inheriting connection can only be closed
		REQUIRE(con.IsAutoCommit());
		REQUIRE_FAIL(child.Query("SELECT 42"));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 1);
		child = Connection(db);
		RequireValue(con, "SELECT SUM(i) FROM tbl", 1);
		RequireValue(child, "SELECT SUM(i) FROM tbl", 1);
	}
	SECTION("a rollback while an inheriting connection is open") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		auto child = Connection::CreateInTransaction(*con.context);
		REQUIRE_NO_FAIL(child.Query("INSERT INTO tbl VALUES (3)"));
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
		REQUIRE_FAIL(child.Query("SELECT 42"));
		// the connection that left starts new transactions as usual
		REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (4)"));
		child = Connection(db);
		RequireValue(con, "SELECT SUM(i) FROM tbl", 5);
	}
	SECTION("a transaction is planned without table statistics only while an inheriting connection is open") {
		auto plan_prunes = [&]() {
			auto result = con.Query("EXPLAIN SELECT * FROM tbl WHERE i > 100");
			REQUIRE_NO_FAIL(*result);
			return StringUtil::Contains(result->ToString(), "Empty Result");
		};
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE(plan_prunes());
		{
			auto child = Connection::CreateInTransaction(*con.context);
			REQUIRE(!plan_prunes());
			RequireValue(child, "SELECT SUM(i) FROM tbl", 1);
		}
		REQUIRE(plan_prunes());
		{
			auto child = Connection::CreateInTransaction(*con.context);
			REQUIRE_NO_FAIL(child.Query("INSERT INTO tbl VALUES (200)"));
		}
		// the rows the connection wrote are in the statistics of the transaction
		REQUIRE(!plan_prunes());
		RequireValue(con, "SELECT COUNT(*) FROM tbl WHERE i > 100", 1);
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
	}
	SECTION("closing the inheriting connection leaves the transaction, also while one of its results is open") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		unique_ptr<QueryResult> result;
		{
			auto child = Connection::CreateInTransaction(*con.context);
			REQUIRE_NO_FAIL(child.Query("INSERT INTO tbl VALUES (2)"));
			result = child.Submit("SELECT * FROM range(100000)");
			REQUIRE_NO_FAIL(*result);
		}
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 3);
		result.reset();
	}
	SECTION("a transaction that was shared and joined") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		auto share_id = con.Query("SELECT share_transaction()")->Collection().GetValue(0, 0).ToString();
		REQUIRE_NO_FAIL(other.Query("JOIN TRANSACTION '" + share_id + "'"));
		auto child = Connection::CreateInTransaction(*other.context);
		REQUIRE_NO_FAIL(child.Query("INSERT INTO tbl VALUES (2)"));
		// one participant that did not inherit the transaction is left: it can still commit
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
		REQUIRE_FAIL(other.Query("COMMIT"));
		REQUIRE_FAIL(child.Query("SELECT 42"));
		child = Connection(db);
		RequireValue(con, "SELECT SUM(i) FROM tbl", 1);
	}
	SECTION("errors") {
		// no transaction is active on a connection without a running statement in auto-commit mode
		REQUIRE_THROWS(Connection::CreateInTransaction(*con.context));
		// an aborted transaction cannot be inherited
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE_FAIL(con.Query("SELECT * FROM nonexistent"));
		REQUIRE_THROWS(Connection::CreateInTransaction(*con.context));
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
		// a connection cannot inherit its own transaction
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE_THROWS(con.context->transaction.InheritTransaction(*con.context));
		auto child = Connection::CreateInTransaction(*con.context);
		REQUIRE_THROWS(child.context->transaction.InheritTransaction(*con.context));
		child = Connection(db);
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
	}
}

TEST_CASE("Test running SQL in a bind callback through an inheriting connection", "[api][transaction]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection other(db);
	RegisterFunctions(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (1), (2)"));

	SECTION("in auto-commit mode") {
		auto result = con.Query("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tbl')");
		REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
		// a write in the bind callback commits with the statement
		result = con.Query("SELECT * FROM sql_in_bind('INSERT INTO tbl VALUES (3)')");
		REQUIRE(CHECK_COLUMN(result, 0, {"1"}));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 6);
		// the outer statement sees what the bind callback wrote
		result = con.Query("SELECT (SELECT SUM(i) FROM tbl), * FROM sql_in_bind('INSERT INTO tbl VALUES (4)')");
		REQUIRE(CHECK_COLUMN(result, 0, {10}));
		// a write of the bind callback is rolled back with a statement that fails
		REQUIRE_FAIL(con.Query("SELECT error('fail'), * FROM sql_in_bind('INSERT INTO tbl VALUES (100)')"));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 10);
		// a failing query in the bind callback fails the statement
		REQUIRE_FAIL(con.Query("SELECT * FROM sql_in_bind('SELECT * FROM nonexistent')"));
		REQUIRE_NO_FAIL(con.Query("SELECT 42"));
	}
	SECTION("in an explicit transaction") {
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (10)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TEMPORARY TABLE tmp AS SELECT 5 AS i"));
		auto result = con.Query("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tbl')");
		REQUIRE(CHECK_COLUMN(result, 0, {"13"}));
		result = con.Query("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tmp')");
		REQUIRE(CHECK_COLUMN(result, 0, {"5"}));
		result = con.Query("SELECT * FROM sql_in_bind('INSERT INTO tbl VALUES (20)')");
		REQUIRE(CHECK_COLUMN(result, 0, {"1"}));
		RequireValue(con, "SELECT SUM(i) FROM tbl", 33);
		RequireValue(other, "SELECT SUM(i) FROM tbl", 3);
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 3);
	}
	SECTION("in the scan") {
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
		auto result = con.Query("SELECT * FROM sql_in_scan('INSERT INTO tbl VALUES (3)')");
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 6);
		// a statement that failed in the scan invalidated the transaction: the statement cannot commit
		result = con.Query("SELECT * FROM sql_in_scan('INSERT INTO tbl VALUES (''x'')')");
		REQUIRE_FAIL(result);
		REQUIRE(StringUtil::Contains(result->GetError(), "Failed to commit"));
		REQUIRE_NO_FAIL(con.Query("SELECT 42"));
		// in an explicit transaction, the failure aborts the transaction
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (4)"));
		result = con.Query("SELECT * FROM sql_in_scan('SELECT * FROM nonexistent')");
		REQUIRE(CHECK_COLUMN(result, 0, {false}));
		REQUIRE_FAIL(con.Query("SELECT 42"));
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
		RequireValue(other, "SELECT SUM(i) FROM tbl", 6);
	}
	SECTION("nested in the bind callback of an inheriting connection") {
		auto result = con.Query("SELECT * FROM sql_in_bind('SELECT * FROM sql_in_bind(''SELECT SUM(i) FROM tbl'')')");
		REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	}
	SECTION("names resolve through the search path of the source") {
		REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.only_in_s(i INTEGER)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO s.only_in_s VALUES (10), (20)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl(i INTEGER)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO s.tbl VALUES (100)"));
		REQUIRE_FAIL(con.Query("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM only_in_s')"));
		REQUIRE_NO_FAIL(con.Query("SET schema = 's'"));
		auto result = con.Query("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM only_in_s')");
		REQUIRE(CHECK_COLUMN(result, 0, {"30"}));
		result = con.Query("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tbl')");
		REQUIRE(CHECK_COLUMN(result, 0, {"100"}));
		result = con.Query("SELECT * FROM sql_in_bind('SELECT current_schema()')");
		REQUIRE(CHECK_COLUMN(result, 0, {"s"}));
		// a connection that did not set the schema still resolves through its own search path
		RequireValue(other, "SELECT SUM(i) FROM tbl", 3);
		REQUIRE_NO_FAIL(con.Query("RESET schema"));
		result = con.Query("SELECT * FROM sql_in_bind('SELECT SUM(i) FROM tbl')");
		REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	}
}

TEST_CASE("Test that an inheriting connection starts with the search path of its source", "[api][transaction]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterFunctions(con);
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS other_db"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA other_db.s"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE other_db.s.tbl AS SELECT 42 AS i"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl AS SELECT 1 AS i"));

	auto result = con.Query("SELECT * FROM sql_in_bind('SELECT current_database() || ''.'' || current_schema()')");
	REQUIRE(CHECK_COLUMN(result, 0, {"memory.main"}));

	REQUIRE_NO_FAIL(con.Query("USE other_db.s"));
	result = con.Query("SELECT * FROM sql_in_bind('SELECT current_database() || ''.'' || current_schema()')");
	REQUIRE(CHECK_COLUMN(result, 0, {"other_db.s"}));
	result = con.Query("SELECT * FROM sql_in_bind('SELECT i FROM tbl')");
	REQUIRE(CHECK_COLUMN(result, 0, {"42"}));
	// unqualified names created by the inheriting connection land in the default schema of the source
	REQUIRE_NO_FAIL(con.Query("SELECT * FROM sql_in_bind('CREATE TABLE created AS SELECT 7 AS i')"));
	RequireValue(con, "SELECT i::BIGINT FROM other_db.s.created", 7);

	// changing the search path of the inheriting connection leaves the source alone
	REQUIRE_NO_FAIL(con.Query("SELECT * FROM sql_in_bind('USE memory')"));
	result = con.Query("SELECT current_database() || '.' || current_schema()");
	REQUIRE(CHECK_COLUMN(result, 0, {"other_db.s"}));

	REQUIRE_NO_FAIL(con.Query("SET search_path = 'memory.main'"));
	result = con.Query("SELECT * FROM sql_in_bind('SELECT current_setting(''search_path'')')");
	REQUIRE(CHECK_COLUMN(result, 0, {"memory.main"}));
	result = con.Query("SELECT * FROM sql_in_bind('SELECT i FROM tbl')");
	REQUIRE(CHECK_COLUMN(result, 0, {"1"}));
}

namespace {

//! Counts the transactions it sees begin and end. It can reject one of the begins and fail one of the rollbacks
struct RejectingState : public ClientContextState {
	using ClientContextState::TransactionRollback;

	void TransactionBegin(MetaTransaction &, ClientContext &) override {
		begins++;
		if (begins == rejected_begin) {
			if (before_rejection) {
				before_rejection();
			}
			throw Exception(rejection_type, "the state rejects the transaction");
		}
	}
	void TransactionCommit(MetaTransaction &, ClientContext &) override {
		commits++;
	}
	void TransactionRollback(MetaTransaction &, ClientContext &, optional_ptr<ErrorData> error) override {
		rollbacks++;
		rollback_reason = error ? error->RawMessage() : string();
		if (rollbacks == failing_rollback) {
			throw Exception(rollback_failure_type, "the state fails the rollback");
		}
	}

	idx_t begins = 0;
	idx_t commits = 0;
	idx_t rollbacks = 0;
	//! The error that the last rollback came with
	string rollback_reason;
	//! The number of the begin to reject and of the rollback to fail, none if zero
	idx_t rejected_begin = 0;
	idx_t failing_rollback = 0;
	ExceptionType rejection_type = ExceptionType::IO;
	ExceptionType rollback_failure_type = ExceptionType::IO;
	//! Runs right before the state rejects a begin
	std::function<void()> before_rejection;
};

//! Two states on one connection, so that one of them is told about a transaction after the other
vector<shared_ptr<RejectingState>> RegisterRejectingStates(ClientContext &context) {
	vector<shared_ptr<RejectingState>> states;
	for (auto name : {"first_rejecting_state", "second_rejecting_state"}) {
		states.push_back(make_shared_ptr<RejectingState>());
		context.GetContext().GetRegisteredState().Insert(name, states.back());
	}
	return states;
}

//! Registers the two states on the next connection that opens, makes one of them reject its first transaction, and
//! keeps the context of that connection
struct RegisterStatesOnOpen : public ExtensionCallback {
	void OnConnectionOpened(ClientContext &context) override {
		if (!armed) {
			return;
		}
		armed = false;
		opened = context.shared_from_this();
		states = RegisterRejectingStates(context);
		states[rejecting]->rejected_begin = 1;
		if (rollback_fails) {
			states[rejecting]->failing_rollback = 1;
		}
	}

	bool armed = false;
	idx_t rejecting = 0;
	bool rollback_fails = false;
	//! The context of that connection, which a test takes over so that the database does not stay alive through it
	shared_ptr<ClientContext> opened;
	vector<shared_ptr<RejectingState>> states;
};

} // namespace

TEST_CASE("A state that rejects a joined transaction leaves its connection outside the transaction",
          "[api][transaction]") {
	DuckDB db(nullptr);
	Connection owner(db);
	REQUIRE_NO_FAIL(owner.Query("CREATE TABLE tbl(i INTEGER)"));
	// either state rejects in turn, so that one of them is the state that the other one comes after, and the
	// rejecting state fails the rollback of the rejected transaction as well in the second half
	for (idx_t round = 0; round < 4; round++) {
		const idx_t rejecting = round % 2;
		const bool rollback_fails = round >= 2;
		Connection joiner(db);
		auto states = RegisterRejectingStates(*joiner.context);
		REQUIRE_NO_FAIL(owner.Query("BEGIN TRANSACTION"));
		REQUIRE_NO_FAIL(owner.Query("INSERT INTO tbl VALUES (1)"));
		auto share_id = owner.Query("SELECT share_transaction()")->Collection().GetValue(0, 0).ToString();

		// the statement begins a transaction of its own, the joined one is the second that the states see
		states[rejecting]->rejected_begin = 2;
		if (rollback_fails) {
			states[rejecting]->failing_rollback = 2;
		}
		auto result = joiner.Query("JOIN TRANSACTION '" + share_id + "'");
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "the state rejects the transaction"));

		// the connection is not in the transaction, and each state saw both transactions begin and end
		REQUIRE(!joiner.context->transaction.HasActiveTransaction());
		REQUIRE(joiner.context->transaction.IsAutoCommit());
		for (auto &state : states) {
			REQUIRE(state->begins == 2);
			REQUIRE(state->rollbacks == 2);
			REQUIRE(state->commits == 0);
			REQUIRE(StringUtil::Contains(state->rollback_reason, "the state rejects the transaction"));
		}
		RequireValue(joiner, "SELECT COUNT(*) FROM tbl", 0);

		// the owner goes on in its transaction, which the rejected connection left as a rollback does
		RequireValue(owner, "SELECT COUNT(*) FROM tbl", 1);
		result = owner.Query("COMMIT");
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "a connection sharing the transaction rolled it back"));
		RequireValue(owner, "SELECT COUNT(*) FROM tbl", 0);
	}
}

TEST_CASE("A state that rejects an inherited transaction leaves the new connection outside the transaction",
          "[api][transaction]") {
	for (idx_t round = 0; round < 4; round++) {
		DBConfig config;
		auto callback = make_shared_ptr<RegisterStatesOnOpen>();
		callback->rejecting = round % 2;
		callback->rollback_fails = round >= 2;
		ExtensionCallback::Register(config, callback);
		DuckDB db(nullptr, &config);
		Connection owner(db);
		REQUIRE_NO_FAIL(owner.Query("CREATE TABLE tbl(i INTEGER)"));
		REQUIRE_NO_FAIL(owner.Query("BEGIN TRANSACTION"));
		REQUIRE_NO_FAIL(owner.Query("INSERT INTO tbl VALUES (1)"));

		callback->armed = true;
		REQUIRE_THROWS_WITH(Connection::CreateInTransaction(*owner.context),
		                    Catch::Contains("the state rejects the transaction"));

		// the context of the new connection is kept, so that nothing but the rejection has cleaned up after it
		auto opened = std::move(callback->opened);
		REQUIRE(opened);
		REQUIRE(!opened->transaction.HasActiveTransaction());
		REQUIRE(opened->transaction.IsAutoCommit());
		REQUIRE(!opened->transaction.IsInherited());
		// each state saw the transaction begin and end, also the one that comes after the rejecting one
		REQUIRE(callback->states.size() == 2);
		for (auto &state : callback->states) {
			REQUIRE(state->begins == 1);
			REQUIRE(state->rollbacks == 1);
			REQUIRE(state->commits == 0);
			REQUIRE(StringUtil::Contains(state->rollback_reason, "the state rejects the transaction"));
		}
		opened.reset();

		// a connection that inherits has no vote, the transaction of the owner goes on and commits
		RequireValue(owner, "SELECT COUNT(*) FROM tbl", 1);
		REQUIRE_NO_FAIL(owner.Query("COMMIT"));
		RequireValue(owner, "SELECT COUNT(*) FROM tbl", 1);
	}
}

TEST_CASE("A fatal or internal error of a state invalidates the database when another rejects a joined transaction",
          "[api][transaction]") {
	// a fatal or internal error of either state invalidates the database, whichever error is the one reported
	enum class Situation {
		//! both states reject the joined transaction, one of them with that error
		BOTH_REJECT,
		//! the rejecting state fails its rollback with that error
		ROLLBACK_FAILS,
		//! both states fail their rollback, one of them with that error
		BOTH_ROLLBACKS_FAIL,
		//! the owner leaves the transaction before the rejection, so that the rejected connection ends it
		OWNER_LEAVES
	};
	for (auto situation :
	     {Situation::BOTH_REJECT, Situation::ROLLBACK_FAILS, Situation::BOTH_ROLLBACKS_FAIL, Situation::OWNER_LEAVES}) {
		for (idx_t round = 0; round < 4; round++) {
			const idx_t invalidating = round % 2;
			const auto invalidating_type = round < 2 ? ExceptionType::FATAL : ExceptionType::INTERNAL;
			DuckDB db(nullptr);
			Connection owner(db);
			Connection joiner(db);
			REQUIRE_NO_FAIL(owner.Query("CREATE TABLE tbl(i INTEGER)"));
			auto states = RegisterRejectingStates(*joiner.context);
			REQUIRE_NO_FAIL(owner.Query("BEGIN TRANSACTION"));
			auto share_id = owner.Query("SELECT share_transaction()")->Collection().GetValue(0, 0).ToString();

			// the statement begins a transaction of its own, the joined one is the second that the states see
			states[invalidating]->rejected_begin = 2;
			bool owner_left = false;
			switch (situation) {
			case Situation::BOTH_REJECT:
				states[invalidating]->rejection_type = invalidating_type;
				states[1 - invalidating]->rejected_begin = 2;
				break;
			case Situation::BOTH_ROLLBACKS_FAIL:
				states[1 - invalidating]->failing_rollback = 2;
				DUCKDB_EXPLICIT_FALLTHROUGH;
			case Situation::ROLLBACK_FAILS:
				states[invalidating]->failing_rollback = 2;
				states[invalidating]->rollback_failure_type = invalidating_type;
				break;
			case Situation::OWNER_LEAVES:
				states[invalidating]->before_rejection = [&]() {
					owner_left = !owner.Query("ROLLBACK")->HasError();
				};
				states[invalidating]->failing_rollback = 2;
				states[invalidating]->rollback_failure_type = invalidating_type;
				break;
			}
			auto result = joiner.Query("JOIN TRANSACTION '" + share_id + "'");
			REQUIRE(result->HasError());
			REQUIRE(StringUtil::Contains(result->GetError(), "the state rejects the transaction"));
			REQUIRE(owner_left == (situation == Situation::OWNER_LEAVES));
			for (auto &state : states) {
				REQUIRE(state->begins == 2);
				REQUIRE(state->rollbacks == 2);
			}

			result = owner.Query("SELECT 42");
			REQUIRE(result->HasError());
			REQUIRE(StringUtil::Contains(result->GetError(), "database has been invalidated"));
		}
	}
}

TEST_CASE("A state that rejects the transaction of a filter query leaves its connection outside the transaction",
          "[api][transaction]") {
	// either state rejects in turn, first when the scan is a transaction of its own and then in a transaction block
	for (idx_t round = 0; round < 4; round++) {
		const bool in_transaction = round >= 2;
		DBConfig config;
		auto callback = make_shared_ptr<RegisterStatesOnOpen>();
		callback->rejecting = round % 2;
		ExtensionCallback::Register(config, callback);
		DuckDB db(nullptr, &config);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl(i INTEGER)"));
		auto path = TestCreatePath("rejected_filter_query.parquet");
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT range AS i FROM range(10)) TO '" + path + "' (FORMAT parquet)"));
		auto scan = "SELECT COUNT(*) FROM read_parquet([{'filename': '" + path +
		            "', 'filter_query': 'SELECT 2::BIGINT, 5::BIGINT, NULL::BIT'}])";
		RequireValue(con, scan, 3);
		if (in_transaction) {
			REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (1)"));
		}

		// the filter query runs on an internal connection, which inherits the transaction of the scan
		callback->armed = true;
		auto result = con.Query(scan);
		auto opened = std::move(callback->opened);
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "Failed to read the filter query of file"));
		REQUIRE(StringUtil::Contains(result->GetError(), "the state rejects the transaction"));

		// that connection is not in the transaction, and each state saw it begin and roll back, none saw a commit
		REQUIRE(opened);
		REQUIRE(!opened->transaction.HasActiveTransaction());
		REQUIRE(callback->states.size() == 2);
		for (auto &state : callback->states) {
			REQUIRE(state->begins == 1);
			REQUIRE(state->rollbacks == 1);
			REQUIRE(state->commits == 0);
			REQUIRE(StringUtil::Contains(state->rollback_reason, "the state rejects the transaction"));
		}
		opened.reset();

		// the scan failed as any statement does, which aborts the transaction block that it ran in
		REQUIRE(con.HasActiveTransaction() == in_transaction);
		if (in_transaction) {
			result = con.Query("SELECT COUNT(*) FROM tbl");
			REQUIRE(result->HasError());
			REQUIRE(StringUtil::Contains(result->GetError(), "Current transaction is aborted"));
			REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
			RequireValue(con, "SELECT COUNT(*) FROM tbl", 0);
		}
		// the next filter query of the connection runs
		RequireValue(con, scan, 3);
	}
}
