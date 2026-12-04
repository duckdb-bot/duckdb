#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/parser/sql_statement.hpp"

using namespace duckdb;

TEST_CASE("Test prepared statements API", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	// prepare no statements
	REQUIRE_FAIL(con.Prepare(""));

	// PrepareAndExecute with no values
	duckdb::vector<Value> values;
	REQUIRE_FAIL(con.Submit("", values));

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a (i TINYINT)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO a VALUES (11), (12), (13)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE strings(s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO strings VALUES (NULL), ('test')"));

	// query using a prepared statement
	// integer:
	result = con.Query("SELECT COUNT(*) FROM a WHERE i=$1", 12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	// strings:
	result = con.Query("SELECT COUNT(*) FROM strings WHERE s=$1", "test");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	// multiple parameters
	result = con.Query("SELECT COUNT(*) FROM a WHERE i>$1 AND i<$2", 10, 13);
	REQUIRE(CHECK_COLUMN(result, 0, {2}));

	// test various integer types
	result = con.Query("SELECT COUNT(*) FROM a WHERE i=$1", (int8_t)12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	result = con.Query("SELECT COUNT(*) FROM a WHERE i=$1", (int16_t)12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	result = con.Query("SELECT COUNT(*) FROM a WHERE i=$1", (int32_t)12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	result = con.Query("SELECT COUNT(*) FROM a WHERE i=$1", (int64_t)12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));

	// create a prepared statement and use it to query
	auto prepare = con.Prepare("SELECT COUNT(*) FROM a WHERE i=$1");

	result = prepare->Execute(12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	result = prepare->Execute(13);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(prepare->GetParameterCount() == 1);
}

TEST_CASE("Test type resolution of function with parameter expressions", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	duckdb::unique_ptr<QueryResult> result;

	// can deduce type of prepared parameter here
	auto prepared = con.Prepare("select 1 + $1");
	REQUIRE(!prepared->HasError());

	result = prepared->Execute(1);
	REQUIRE(CHECK_COLUMN(result, 0, {2}));

	// no prepared statement
	REQUIRE_FAIL(con.Query("SELECT ?"));
}

TEST_CASE("Test prepared EXPLAIN ANALYZE", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);

	auto prepared = con.Prepare("EXPLAIN ANALYZE SELECT 42");
	REQUIRE(!prepared->HasError());
	// run another query between preparing and executing, and execute more than once
	REQUIRE_NO_FAIL(con.Query("SELECT 1"));
	for (idx_t i = 0; i < 2; i++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		auto plan = result->Collection().GetValue(1, 0).ToString();
		REQUIRE(!StringUtil::Contains(plan, "Query profiling is disabled"));
		REQUIRE(StringUtil::Contains(plan, "Total Time"));
	}
}

TEST_CASE("Test prepared statements and dependencies", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db), con2(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(i TINYINT)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO a VALUES (11), (12), (13)"));

	// query using a prepared statement in con1
	result = con.Query("SELECT COUNT(*) FROM a WHERE i=$1", 12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	// now delete the table in con2
	REQUIRE_NO_FAIL(con2.Query("DROP TABLE a"));

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(i TINYINT)"));

	// keep a prepared statement around
	auto prepare = con.Prepare("SELECT COUNT(*) FROM a WHERE i=$1");

	// we can drop the table
	REQUIRE_NO_FAIL(con2.Query("DROP TABLE a"));

	// now the prepared statement fails when executing
	REQUIRE_FAIL(prepare->Execute(11));
}

TEST_CASE("Prepared temp table insert is invalidated after drop", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TEMP TABLE t(i INTEGER)"));
	auto prepared = con.Prepare("INSERT INTO t VALUES (42)");
	REQUIRE(!prepared->HasError());

	REQUIRE_NO_FAIL(con.Query("DROP TABLE t"));

	auto result = prepared->Execute();
	REQUIRE(result->HasError());
	REQUIRE(result->GetError().find("does not exist") != string::npos);
}

TEST_CASE("Writes to temporary objects register a modification of the temp catalog", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TEMP TABLE t(i INTEGER PRIMARY KEY)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TEMP TABLE audit(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TEMP SEQUENCE s"));

	auto read = con.Prepare("SELECT * FROM t");
	REQUIRE(!read->HasError());
	REQUIRE(read->GetStatementProperties().modified_databases.empty());

	vector<string> writes {
	    "INSERT INTO t VALUES (1)",
	    "UPDATE t SET i = 2",
	    "DELETE FROM t",
	    "INSERT OR REPLACE INTO t VALUES (1)",
	    "MERGE INTO t USING (SELECT 1 AS i) s ON t.i = s.i WHEN NOT MATCHED THEN INSERT VALUES (s.i)",
	    "CREATE TEMP TABLE t2(i INTEGER)",
	    "CREATE TEMP VIEW v AS SELECT 42",
	    "CREATE TRIGGER trg AFTER INSERT ON t FOR EACH STATEMENT INSERT INTO audit VALUES (1)",
	    "CREATE INDEX t_i ON t(i)",
	    "ALTER TABLE t RENAME TO t3",
	    "COMMENT ON TABLE t IS 'c'",
	    "DROP TABLE t",
	    "SELECT nextval('s')",
	};
	for (auto &write : writes) {
		INFO(write);
		auto prepared = con.Prepare(write);
		REQUIRE(!prepared->HasError());
		auto &modified = prepared->GetStatementProperties().modified_databases;
		REQUIRE(modified.size() == 1);
		REQUIRE(modified.count(Identifier::TempCatalog()) == 1);
	}
}

TEST_CASE("Dropping connection with prepared statement resets dependencies", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	auto con = make_uniq<Connection>(db);
	Connection con2(db);

	REQUIRE_NO_FAIL(con->Query("CREATE TABLE a(i TINYINT)"));
	REQUIRE_NO_FAIL(con->Query("INSERT INTO a VALUES (11), (12), (13)"));

	auto prepared = con->Prepare("SELECT COUNT(*) FROM a WHERE i=$1");
	result = prepared->Execute(12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));

	// we can drop the table
	REQUIRE_NO_FAIL(con2.Query("DROP TABLE a"));

	// after the table is dropped, the prepared statement no longer succeeds when run
	REQUIRE_FAIL(prepared->Execute(12));
	REQUIRE_FAIL(prepared->Execute(12));
}

TEST_CASE("Alter table and prepared statements", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	auto con = make_uniq<Connection>(db);
	Connection con2(db);

	REQUIRE_NO_FAIL(con->Query("CREATE TABLE a(i TINYINT)"));
	REQUIRE_NO_FAIL(con->Query("INSERT INTO a VALUES (11), (12), (13)"));

	auto prepared = con->Prepare("SELECT * FROM a WHERE i=$1");
	result = prepared->Execute(12);
	REQUIRE(CHECK_COLUMN(result, 0, {12}));

	REQUIRE(prepared->ColumnCount() == 1);
	REQUIRE(prepared->GetStatementType() == StatementType::SELECT_STATEMENT);
	REQUIRE(prepared->GetTypes()[0].id() == LogicalTypeId::TINYINT);
	REQUIRE(prepared->GetNames()[0] == "i");

	// we can alter the type of the column
	REQUIRE_NO_FAIL(con2.Query("ALTER TABLE a ALTER i TYPE BIGINT USING i"));

	// after the table is altered, the return types change, but the rebind is still successful
	result = prepared->Execute(12);
	REQUIRE(CHECK_COLUMN(result, 0, {12}));
}

TEST_CASE("Test that prepared statements live in the client context", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);

	auto prepared_statement_count = [&con]() {
		auto result = con.Query("SELECT count(*) FROM duckdb_prepared_statements()");
		return result->Collection().GetValue(0, 0).GetValue<int64_t>();
	};
	REQUIRE(prepared_statement_count() == 0);

	auto prepared = con.Prepare("SELECT $1::INTEGER");
	REQUIRE(!prepared->HasError());
	// the statement is prepared under a generated name in the client context
	REQUIRE(prepared_statement_count() == 1);
	REQUIRE(StringUtil::StartsWith(prepared->GetName(), "duckdb_prepare_internal_"));
	auto names = con.Query("SELECT name FROM duckdb_prepared_statements()");
	REQUIRE(CHECK_COLUMN(names, 0, {Value(prepared->GetName())}));

	auto result = prepared->Execute(42);
	REQUIRE(CHECK_COLUMN(result, 0, {42}));

	// destroying the prepared statement deallocates it again
	prepared.reset();
	REQUIRE(prepared_statement_count() == 0);
}

TEST_CASE("Test destructors of prepared statements", "[api]") {
	duckdb::unique_ptr<DuckDB> db;
	duckdb::unique_ptr<Connection> con;
	duckdb::unique_ptr<PreparedStatement> prepare;
	duckdb::unique_ptr<QueryResult> result;

	// test destruction of connection
	db = make_uniq<DuckDB>(nullptr);
	con = make_uniq<Connection>(*db);
	// create a prepared statement
	prepare = con->Prepare("SELECT $1::INTEGER+$2::INTEGER");
	// we can execute it
	result = prepare->Execute(3, 5);
	REQUIRE(CHECK_COLUMN(result, 0, {8}));
	// now destroy the connection
	con.reset();
	// the prepared statement lives in the connection - it can no longer be executed
	REQUIRE_FAIL(prepare->Execute(3, 5));
	// destroying the prepared statement is fine
	prepare.reset();

	// test destruction of db
	// create a connection and prepared statement again
	con = make_uniq<Connection>(*db);
	prepare = con->Prepare("SELECT $1::INTEGER+$2::INTEGER");
	// we can execute it
	result = prepare->Execute(3, 5);
	REQUIRE(CHECK_COLUMN(result, 0, {8}));
	// destroy the db
	db.reset();
	// we can still use the prepared statement
	REQUIRE_NO_FAIL(prepare->Execute(3, 5));
	// and the connection
	REQUIRE_NO_FAIL(con->Query("SELECT 42"));
	// we can also prepare new statements
	prepare = con->Prepare("SELECT $1::INTEGER+$2::INTEGER");
	REQUIRE(!prepare->HasError());
}

TEST_CASE("Test incorrect usage of prepared statements API", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a (i TINYINT)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO a VALUES (11), (12), (13)"));

	// this fails if there is a mismatch between number of arguments in prepare and in variadic
	// too few:
	REQUIRE_FAIL(con.Query("SELECT COUNT(*) FROM a WHERE i=$1 AND i>$2", 11));
	// too many:
	REQUIRE_FAIL(con.Query("SELECT COUNT(*) FROM a WHERE i=$1 AND i>$2", 11, 13, 17));

	// prepare an SQL string with a parse error
	auto prepare = con.Prepare("SELEC COUNT(*) FROM a WHERE i=$1");
	// we cannot execute this prepared statement
	REQUIRE(prepare->HasError());
	REQUIRE_FAIL(prepare->Execute(12));

	// cannot prepare multiple statements at once
	prepare = con.Prepare("SELECT COUNT(*) FROM a WHERE i=$1; SELECT 42+$2;");
	REQUIRE(prepare->HasError());
	REQUIRE_FAIL(prepare->Execute(12));

	// also not in the Query syntax
	REQUIRE_FAIL(con.Query("SELECT COUNT(*) FROM a WHERE i=$1; SELECT 42+$2", 11));
}

TEST_CASE("Test multiple prepared statements", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a (i TINYINT)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO a VALUES (11), (12), (13)"));

	// test that we can have multiple open prepared statements at a time
	auto prepare = con.Prepare("SELECT COUNT(*) FROM a WHERE i=$1");
	auto prepare2 = con.Prepare("SELECT COUNT(*) FROM a WHERE i>$1");

	result = prepare->Execute(12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	result = prepare2->Execute(11);
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
}

TEST_CASE("Test prepared statements and transactions", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	// create prepared statements in a transaction
	REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a (i TINYINT)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO a VALUES (11), (12), (13)"));

	auto prepare = con.Prepare("SELECT COUNT(*) FROM a WHERE i=$1");
	auto prepare2 = con.Prepare("SELECT COUNT(*) FROM a WHERE i>$1");

	result = prepare->Execute(12);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	result = prepare2->Execute(11);
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	// now if we rollback our prepared statements are invalidated
	REQUIRE_NO_FAIL(con.Query("ROLLBACK"));

	REQUIRE_FAIL(prepare->Execute(12));
	REQUIRE_FAIL(prepare2->Execute(11));
}

TEST_CASE("Test prepared statement parameter counting", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	auto p0 = con.Prepare("SELECT 42");
	REQUIRE(!p0->HasError());
	REQUIRE(p0->GetNamedParameterMap().empty());

	auto p1 = con.Prepare("SELECT $1::int");
	REQUIRE(!p1->HasError());
	REQUIRE(p1->GetParameterCount() == 1);

	p1 = con.Prepare("SELECT ?::int");
	REQUIRE(!p1->HasError());
	REQUIRE(p1->GetParameterCount() == 1);

	auto p2 = con.Prepare("SELECT $1::int");
	REQUIRE(!p2->HasError());
	REQUIRE(p2->GetParameterCount() == 1);

	auto p3 = con.Prepare("SELECT ?::int, ?::string");
	REQUIRE(!p3->HasError());
	REQUIRE(p3->GetParameterCount() == 2);

	auto p4 = con.Prepare("SELECT $1::int, $2::string");
	REQUIRE(!p4->HasError());
	REQUIRE(p4->GetParameterCount() == 2);
}

TEST_CASE("Test ANALYZE", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	// ANALYZE runs without errors, note that ANALYZE is actually just ignored
	REQUIRE_NO_FAIL(con.Query("ANALYZE"));
	REQUIRE_NO_FAIL(con.Query("VACUUM"));

	auto prep = con.Prepare("ANALYZE");
	REQUIRE(!prep->HasError());
	auto res = prep->Execute();
	REQUIRE(!res->HasError());

	prep = con.Prepare("VACUUM");
	REQUIRE(!prep->HasError());
	res = prep->Execute();
	REQUIRE(!res->HasError());
}

TEST_CASE("Test DECIMAL with PreparedStatement", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	auto ps = con.Prepare("SELECT $1::DECIMAL(4,1), $2::DECIMAL(9,1), $3::DECIMAL(18,3), $4::DECIMAL(38,8)");
	result = ps->Execute(1.1, 100.1, 1401.123, "12481204981084098124.12398");
	REQUIRE(CHECK_COLUMN(result, 0, {1.1}));
	REQUIRE(CHECK_COLUMN(result, 1, {100.1}));
	REQUIRE(CHECK_COLUMN(result, 2, {1401.123}));
	REQUIRE(CHECK_COLUMN(result, 3, {12481204981084098124.12398}));
}

TEST_CASE("Test BLOB with PreparedStatement", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	// Creating a blob buffer with almost ALL ASCII chars
	uint8_t num_chars = 256 - 5; // skipping: '\0', '\n', '\15', ',', '\32'
	auto blob_chars = make_unsafe_uniq_array<char>(num_chars);
	char ch = '\0';
	idx_t buf_idx = 0;
	for (idx_t i = 0; i < 255; ++i, ++ch) {
		// skip chars: '\0', new line, shift in, comma, and crtl+Z
		if (ch == '\0' || ch == '\n' || ch == '\15' || ch == ',' || ch == '\32') {
			continue;
		}
		blob_chars[buf_idx] = ch;
		++buf_idx;
	}

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE blobs (b BYTEA);"));

	// Insert blob values through a PreparedStatement
	Value blob_val = Value::BLOB(const_data_ptr_cast(blob_chars.get()), num_chars);
	duckdb::unique_ptr<PreparedStatement> ps = con.Prepare("INSERT INTO blobs VALUES (?::BYTEA)");
	ps->Execute(blob_val);
	REQUIRE(!ps->HasError());
	ps.reset();

	// Testing if the bytes are stored correctly
	result = con.Query("SELECT OCTET_LENGTH(b) FROM blobs");
	REQUIRE(CHECK_COLUMN(result, 0, {num_chars}));

	result = con.Query("SELECT count(b) FROM blobs");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));

	result = con.Query("SELECT b FROM blobs");
	REQUIRE(CHECK_COLUMN(result, 0, {blob_val}));

	blob_chars.reset();
}

TEST_CASE("PREPARE for INSERT with dates", "[prepared]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	// prepared DATE insert
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE dates(d DATE)"));
	REQUIRE_NO_FAIL(con.Query("PREPARE s1 AS INSERT INTO dates VALUES ($1)"));
	REQUIRE_NO_FAIL(con.Query("EXECUTE s1 (DATE '1992-01-01')"));

	result = con.Query("SELECT * FROM dates");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::DATE(1992, 1, 1)}));

	REQUIRE_NO_FAIL(con.Query("DELETE FROM dates"));

	auto prepared = con.Prepare("INSERT INTO dates VALUES ($1)");
	REQUIRE_NO_FAIL(prepared->Execute(Value::DATE(1992, 1, 3)));

	result = con.Query("SELECT * FROM dates");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::DATE(1992, 1, 3)}));
}

TEST_CASE("PREPARE multiple statements", "[prepared]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	string query = "SELECT $1::INTEGER; SELECT $1::INTEGER;";
	// cannot prepare multiple statements like this
	auto prepared = con.Prepare(query);
	REQUIRE(prepared->HasError());
	// we can use ExtractStatements to execute the individual statements though
	auto statements = con.ExtractStatements(query);
	for (auto &statement : statements) {
		string stmt = query.substr(statement->stmt_location.offset, statement->stmt_location.length);
		prepared = con.Prepare(stmt);
		REQUIRE(!prepared->HasError());

		result = prepared->Execute(1);
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
	}
}

static duckdb::unique_ptr<QueryResult> TestExecutePrepared(Connection &con, string query) {
	auto prepared = con.Prepare(query);
	REQUIRE(!prepared->HasError());
	return prepared->Execute();
}

TEST_CASE("Prepare all types of statements", "[prepared]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);
	auto &fs = db.GetFileSystem();

	string csv_path = TestCreatePath("prepared_files");
	if (fs.DirectoryExists(csv_path)) {
		fs.RemoveDirectory(csv_path);
	}

	// TRANSACTION
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "BEGIN TRANSACTION"));
	// SELECT
	result = TestExecutePrepared(con, "SELECT 42");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	// CREATE_SCHEMA
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "CREATE SCHEMA test"));
	// CREATE_TABLE
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "CREATE TABLE test.a(i INTEGER)"));
	// CREATE_TABLE
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "CREATE TABLE b(i INTEGER)"));
	// CREATE_INDEX
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "CREATE INDEX i_index ON test.a(i)"));
	// CREATE_VIEW
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "CREATE VIEW v1 AS SELECT * FROM test.a WHERE i=2"));
	// CREATE_SEQUENCE
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "CREATE SEQUENCE seq"));
	// PRAGMA
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "PRAGMA table_info('b')"));
	// EXPLAIN
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "EXPLAIN SELECT 42"));
	// COPY
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "COPY test.a TO '" + csv_path + "'"));
	// INSERT
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "INSERT INTO test.a VALUES (1), (2), (3)"));
	// UPDATE
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "UPDATE test.a SET i=i+1"));
	// DELETE
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "DELETE FROM test.a WHERE i<4"));
	// PREPARE
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "PREPARE p1 AS SELECT * FROM test.a"));
	// EXECUTE
	result = TestExecutePrepared(con, "EXECUTE p1");
	REQUIRE(CHECK_COLUMN(result, 0, {4}));
	// DROP
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "DROP SEQUENCE seq"));
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "DROP VIEW v1"));
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "DROP TABLE test.a CASCADE"));
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "DROP SCHEMA test CASCADE"));

	// TRANSACTION
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "COMMIT"));
}

TEST_CASE("Test ambiguous prepared statement parameter types", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	result = con.Query("SELECT ?", 42);
	REQUIRE(CHECK_COLUMN(result, 0, {42}));

	result = con.Query("SELECT ?", "hello");
	REQUIRE(CHECK_COLUMN(result, 0, {"hello"}));

	auto prep = con.Prepare("SELECT ?");
	result = prep->Execute(42);
	REQUIRE(CHECK_COLUMN(result, 0, {42}));

	result = prep->Execute("hello");
	REQUIRE(CHECK_COLUMN(result, 0, {"hello"}));
}

TEST_CASE("Test prepared statements with SET", "[api]") {
	duckdb::unique_ptr<QueryResult> result;
	DuckDB db(nullptr);
	Connection con(db);

	// create a prepared statement and use it to query
	auto prepare = con.Prepare("SET default_null_order=$1");
	REQUIRE(!prepare->HasError());

	// too many parameters
	REQUIRE_FAIL(prepare->Execute("xxx", "yyy"));
	// too few parameters
	REQUIRE_FAIL(prepare->Execute());
	// unsupported setting
	REQUIRE_FAIL(prepare->Execute("unsupported_mode"));
	// this works
	REQUIRE_NO_FAIL(prepare->Execute("NULLS FIRST"));
}

TEST_CASE("Test prepared statements that require rebind", "[api]") {
	DuckDB db(nullptr);
	Connection con1(db);

	auto prepared = con1.Prepare("DROP TABLE IF EXISTS t1");

	Connection con2(db);
	REQUIRE_NO_FAIL(con2.Query("CREATE OR REPLACE TABLE t1 (c1 varchar)"));
	REQUIRE_NO_FAIL(prepared->Execute());
}

TEST_CASE("EXECUTE sees inserts after an API-prepared PREPARE", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT 0 AS i"));
	REQUIRE_NO_FAIL(TestExecutePrepared(con, "PREPARE p AS SELECT count(*) FROM t WHERE i = 1"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1)"));
	auto result = con.Query("EXECUTE p");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
}

TEST_CASE("Prepared PRAGMA show_tables follows schema changes", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA a"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA a.b"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA b"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a.b.nested_table(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE b.top_table(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("USE a.b"));

	auto prepared = con.Prepare("PRAGMA show_tables");
	REQUIRE(!prepared->HasError());
	auto result = prepared->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"nested_table"}));

	REQUIRE_NO_FAIL(con.Query("USE b"));
	result = prepared->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"top_table"}));

	REQUIRE_NO_FAIL(con.Query("USE a.b"));
	result = prepared->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"nested_table"}));
}

class TestExtensionState : public ClientContextState {
public:
	bool CanRequestRebind() override {
		return true;
	}
};

TEST_CASE("Test prepared statements with extension that can request a rebind", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE t1 (c1 INTEGER)"));

	// https://github.com/duckdb/duckdb/pull/11096
	con.context->GetContext().GetRegisteredState().Insert("test_extension", make_shared_ptr<TestExtensionState>());

	// SelectStatement
	REQUIRE_NO_FAIL(con.Prepare("SELECT ?")->Execute(42));

	// InsertStatement
	REQUIRE_NO_FAIL(con.Prepare("INSERT INTO t1 VALUES(?)")->Execute(42));

	// UpdateStatement
	REQUIRE_NO_FAIL(con.Prepare("UPDATE t1 SET c1 = ?")->Execute(43));

	// SetVariableStatement
	REQUIRE_NO_FAIL(con.Prepare("SET VARIABLE test_var = ?")->Execute(42));
}

TEST_CASE("Prepared CREATE VIEW stores the values of its parameters", "[api]") {
	auto path = TestCreatePath("prepared_view_parameters.db");
	{
		DuckDB db(path);
		Connection con(db);
		auto prepared = con.Prepare("CREATE OR REPLACE VIEW v AS SELECT ?::INTEGER AS a, (SELECT ?) AS b FROM "
		                            "read_csv(?, header = false) WHERE column0 > ? LIMIT 1");
		REQUIRE(!prepared->HasError());
		REQUIRE_NO_FAIL(prepared->Execute(42, "x", "data/csv/test/test.csv", 1));
		auto result = con.Query("SELECT * FROM v");
		REQUIRE(CHECK_COLUMN(result, 0, {42}));
		REQUIRE(CHECK_COLUMN(result, 1, {"x"}));
		result = con.Query("SELECT sql FROM duckdb_views() WHERE view_name = 'v'");
		REQUIRE(
		    CHECK_COLUMN(result, 0,
		                 {"CREATE VIEW v AS SELECT CAST(CAST(42 AS INTEGER) AS INTEGER) AS a, (SELECT 'x') AS b FROM "
		                  "read_csv('data/csv/test/test.csv', (\"header\" = false)) WHERE (column0 > CAST(1 AS "
		                  "INTEGER)) LIMIT 1;"}));
		// executing it again stores the new values
		REQUIRE_NO_FAIL(prepared->Execute(43, "y", "data/csv/test/test.csv", 1));
		result = con.Query("SELECT * FROM v");
		REQUIRE(CHECK_COLUMN(result, 0, {43}));
		REQUIRE(CHECK_COLUMN(result, 1, {"y"}));

		// LIMIT, a CTE and a lambda, with the values passed directly
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW l AS WITH c AS (SELECT list_transform([1, 2], lambda x: x + ?) AS l) "
		                          "SELECT unnest(l) AS v FROM c LIMIT ?",
		                          10, 1));
		result = con.Query("SELECT * FROM l");
		REQUIRE(CHECK_COLUMN(result, 0, {11}));
		// creating the view binds it once, so the sequence advances once
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE s MINVALUE 0 START 1 MAXVALUE 1"));
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW sv AS SELECT ? AS c FROM range(nextval('s'))", 7));
		// a view whose binding is deferred, over a table that does not exist yet
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW d WITH (DEFER_BINDING) AS SELECT ? AS c FROM later", 3));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE later AS SELECT 1 AS i"));
		// a value in ORDER BY or GROUP BY is a constant, not a column index, also for a deferred view
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW o AS SELECT a FROM (VALUES (2), (1)) t(a) ORDER BY ?", 1));
		result = con.Query("SELECT * FROM o");
		REQUIRE(CHECK_COLUMN(result, 0, {2, 1}));
		REQUIRE_NO_FAIL(
		    con.Query("CREATE VIEW od WITH (DEFER_BINDING) AS SELECT a FROM (VALUES (2), (1)) t(a) ORDER BY ?", 1));
		result = con.Query("SELECT * FROM od");
		REQUIRE(CHECK_COLUMN(result, 0, {2, 1}));
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW g AS SELECT count(*) AS c FROM (VALUES (2), (1)) t(a) GROUP BY ?", 1));
		result = con.Query("SELECT * FROM g");
		REQUIRE(CHECK_COLUMN(result, 0, {2}));
		// a string stays a literal that compares with a date, as a bound parameter does
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW dt AS SELECT DATE '2024-01-02' > ? AS c", "2024-01-01"));
		result = con.Query("SELECT * FROM dt");
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		// an integer keeps its width, also one bound as an integer literal
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW w1 AS SELECT ? AS s, ? AS b", Value::SMALLINT(1), Value::BIGINT(2)));
		result = con.Query("SELECT typeof(s), typeof(b) FROM w1");
		REQUIRE(CHECK_COLUMN(result, 0, {"SMALLINT"}));
		REQUIRE(CHECK_COLUMN(result, 1, {"BIGINT"}));
		auto literal = con.Prepare("CREATE VIEW o2 AS SELECT a FROM (VALUES (2), (1)) t(a) ORDER BY ?");
		identifier_map_t<BoundParameterData> literal_values;
		literal_values[Identifier("1")] =
		    BoundParameterData(Value::INTEGER(1), LogicalType::INTEGER_LITERAL(Value::INTEGER(1)));
		REQUIRE_NO_FAIL(literal->Execute(literal_values));
		result = con.Query("SELECT * FROM o2");
		REQUIRE(CHECK_COLUMN(result, 0, {2, 1}));
		// a value is cast to the type it is bound as, also in DISTINCT ON
		identifier_map_t<BoundParameterData> double_values;
		double_values[Identifier("1")] = BoundParameterData(Value::INTEGER(42), LogicalType::DOUBLE);
		auto bound_double = con.Prepare("CREATE VIEW dbl AS SELECT ? AS c");
		REQUIRE_NO_FAIL(bound_double->Execute(double_values));
		result = con.Query("SELECT typeof(c), c FROM dbl");
		REQUIRE(CHECK_COLUMN(result, 0, {"DOUBLE"}));
		REQUIRE(CHECK_COLUMN(result, 1, {42.0}));
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW lst AS SELECT ? AS c",
		                          Value::LIST(LogicalType::SMALLINT, {Value::SMALLINT(1), Value::SMALLINT(2)})));
		result = con.Query("SELECT typeof(c), c::VARCHAR FROM lst");
		REQUIRE(CHECK_COLUMN(result, 0, {"SMALLINT[]"}));
		REQUIRE(CHECK_COLUMN(result, 1, {"[1, 2]"}));
		// a collation stays outside the cast, so the stored SQL parses
		identifier_map_t<BoundParameterData> collated_values;
		collated_values[Identifier("1")] = BoundParameterData(Value("a"), LogicalType::VARCHAR_COLLATION("nocase"));
		auto collated = con.Prepare("CREATE VIEW col AS SELECT ? = 'A' AS c");
		REQUIRE_NO_FAIL(collated->Execute(collated_values));
		result = con.Query("SELECT * FROM col");
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		// the stored SQL creates the same views when it is parsed again
		result =
		    con.Query("SELECT sql FROM duckdb_views() WHERE view_name IN ('dbl', 'lst', 'col') ORDER BY view_name");
		REQUIRE(!result->HasError());
		DuckDB reparsed_db(nullptr);
		Connection reparsed(reparsed_db);
		auto &views = result->Collection();
		REQUIRE(views.Count() == 3);
		for (idx_t i = 0; i < views.Count(); i++) {
			REQUIRE_NO_FAIL(reparsed.Query(views.GetValue(0, i).ToString()));
		}
		auto reparsed_result = reparsed.Query("SELECT typeof(c), c::VARCHAR FROM dbl UNION ALL SELECT typeof(c), "
		                                      "c::VARCHAR FROM lst UNION ALL SELECT typeof(c), c::VARCHAR FROM col");
		REQUIRE(CHECK_COLUMN(reparsed_result, 0, {"DOUBLE", "SMALLINT[]", "BOOLEAN"}));
		REQUIRE(CHECK_COLUMN(reparsed_result, 1, {"42.0", "[1, 2]", "true"}));
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW dist AS SELECT DISTINCT ON (?) a FROM (VALUES (2), (1)) t(a)", true));
		result = con.Query("SELECT count(*) FROM dist");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
		// a NULL keeps its type from the query
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW n AS SELECT ?::INTEGER + 1 AS c", Value()));
		result = con.Query("SELECT * FROM n");
		REQUIRE(CHECK_COLUMN(result, 0, {Value()}));

		// a named parameter without a value still reads the variable when the view is queried
		REQUIRE_NO_FAIL(con.Query("SET VARIABLE x = 5"));
		auto named = con.Prepare("CREATE OR REPLACE VIEW w AS SELECT $x AS c");
		REQUIRE(!named->HasError());
		REQUIRE_NO_FAIL(named->Execute());
		REQUIRE_NO_FAIL(con.Query("SET VARIABLE x = 6"));
		REQUIRE_NO_FAIL(named->Execute());
		REQUIRE_NO_FAIL(con.Query("SET VARIABLE x = 7"));
		result = con.Query("SELECT * FROM w");
		REQUIRE(CHECK_COLUMN(result, 0, {7}));
		// an explicit value of a named parameter is not stored either
		identifier_map_t<BoundParameterData> named_values;
		named_values[Identifier("x")] = BoundParameterData(Value::INTEGER(42));
		REQUIRE_NO_FAIL(named->Execute(named_values));
		result = con.Query("SELECT * FROM w");
		REQUIRE(CHECK_COLUMN(result, 0, {7}));

		// a positional parameter needs a value
		REQUIRE_FAIL(con.Query("CREATE VIEW u AS SELECT ? AS c"));
		// a value in the values of a PIVOT is stored as well
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW pv AS FROM (SELECT 1 AS a, 'x' AS b) PIVOT (sum(a) FOR b IN (?))", "x"));
		result = con.Query("SELECT x FROM pv");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
	}
	DuckDB db(path);
	Connection con(db);
	auto result = con.Query("SELECT * FROM v");
	REQUIRE(CHECK_COLUMN(result, 0, {43}));
	REQUIRE(CHECK_COLUMN(result, 1, {"y"}));
	result = con.Query("SELECT * FROM d");
	REQUIRE(CHECK_COLUMN(result, 0, {3}));
	result = con.Query("SELECT x FROM pv");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
}

TEST_CASE("Prepared CREATE VIEW checks the types of its parameter values against the storage version", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto path = TestCreatePath("prepared_view_parameters_v1_4_0.db");
	DeleteDatabase(path);
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS old (STORAGE_VERSION 'v1.4.0')"));
	// a parameter value of a decimal wider than 38 digits is refused like an explicit cast to that type
	REQUIRE_FAIL(con.Query("CREATE VIEW old.v AS SELECT CAST(1 AS DECIMAL(50, 4)) AS c"));
	auto wide = Value("1").DefaultCastAs(LogicalType::DECIMAL(50, 4));
	auto result = con.Query("CREATE VIEW old.v AS SELECT ? AS c", wide);
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "storage versions prior to v2.1.0"));
	result = con.Query("SELECT count(*) FROM duckdb_views() WHERE database_name = 'old'");
	REQUIRE(CHECK_COLUMN(result, 0, {0}));
	// a value within 38 digits is stored
	auto narrow = Value("1").DefaultCastAs(LogicalType::DECIMAL(18, 4));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW old.n AS SELECT ? AS c", narrow));
	result = con.Query("SELECT typeof(c), c::VARCHAR FROM old.n");
	REQUIRE(CHECK_COLUMN(result, 0, {"DECIMAL(18,4)"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"1.0000"}));
	// a view whose binding is deferred stores its values before they are checked as well
	auto deferred = con.Prepare("CREATE VIEW old.d WITH (DEFER_BINDING) AS SELECT ? AS c FROM missing_table");
	REQUIRE(!deferred->HasError());
	result = deferred->Execute(wide);
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "storage versions prior to v2.1.0"));
	REQUIRE_NO_FAIL(deferred->Execute(narrow));
	result = con.Query("SELECT view_name FROM duckdb_views() WHERE database_name = 'old' ORDER BY view_name");
	REQUIRE(result->RowCount() == 2);
	REQUIRE(CHECK_COLUMN(result, 0, {"d", "n"}));
}

static atomic<idx_t> execute_pre_binds {0};
static atomic<idx_t> post_binds {0};

static void CountExecutePreBind(PlannerExtensionInput &input, SQLStatement &statement) {
	if (statement.type == StatementType::EXECUTE_STATEMENT) {
		execute_pre_binds++;
	}
}

static void CountPostBind(PlannerExtensionInput &input, BoundStatement &statement) {
	post_binds++;
}

TEST_CASE("Planner extension hooks run for EXECUTE", "[api]") {
	DBConfig config;
	PlannerExtension extension;
	extension.pre_bind_function = CountExecutePreBind;
	extension.post_bind_function = CountPostBind;
	PlannerExtension::Register(config, extension);
	DuckDB db(nullptr, &config);
	Connection con(db);

	// a statement without a data source re-uses its cached plan: only the pre-bind hook sees the EXECUTE
	REQUIRE_NO_FAIL(con.Query("PREPARE constant AS SELECT $1::INTEGER + 1"));
	execute_pre_binds = 0;
	post_binds = 0;
	auto result = con.Query("EXECUTE constant(41)");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	REQUIRE(execute_pre_binds == 1);
	REQUIRE(post_binds == 0);

	auto prepared = con.Prepare("SELECT $1::INTEGER + 1");
	REQUIRE(!prepared->HasError());
	execute_pre_binds = 0;
	post_binds = 0;
	result = prepared->Execute(41);
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	REQUIRE(execute_pre_binds == 1);
	REQUIRE(post_binds == 0);

	// a statement reading a table is planned again: the post-bind hooks see the re-planned statement and the EXECUTE
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (42)"));
	REQUIRE_NO_FAIL(con.Query("PREPARE scan AS SELECT i FROM t"));
	execute_pre_binds = 0;
	post_binds = 0;
	result = con.Query("EXECUTE scan");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	REQUIRE(execute_pre_binds == 1);
	REQUIRE(post_binds == 2);
}
