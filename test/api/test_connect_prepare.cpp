#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb.h"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/grammar_change.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! The SQL of every statement routed to the connected database
vector<string> routed_queries;

//! A catalog that can be CONNECT-ed to, and answers every routed statement with its SQL and the catalog name
class RoutingCatalog : public DuckCatalog {
public:
	explicit RoutingCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::CONNECT;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, const string &sql) override {
		if (sql == "UNREACHABLE") {
			throw IOException("the connected database is unreachable");
		}
		routed_queries.push_back(sql);
		auto node = make_uniq<SelectNode>();
		if (sql == "FAILING") {
			// fails when it runs
			vector<unique_ptr<ParsedExpression>> message;
			message.push_back(ConstantExpression::String("the statement failed"));
			node->select_list.push_back(make_uniq<FunctionExpression>(Identifier("error"), std::move(message)));
		}
		node->select_list.push_back(ConstantExpression::String(sql));
		node->select_list.push_back(ConstantExpression::String(GetName().GetIdentifierName()));
		node->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(node);
		return make_uniq<SubqueryRef>(std::move(select));
	}
};

struct RoutingStorageExtension : StorageExtension {
	RoutingStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, RoutingCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

//! A database whose statements are parsed with the built-in grammar while CONNECT-ed to it
struct BuiltinGrammarRoutingStorageExtension : RoutingStorageExtension {
	BuiltinGrammarRoutingStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			db.SetConnectedGrammar(CompiledGrammar::DefaultGrammar());
			return make_uniq_base<Catalog, RoutingCatalog>(db);
		};
	}
};

//! Adds the statement FROBNICATE, which is only ever matched here
class FrobnicateGrammarExtension final : public GrammarExtension {
public:
	FrobnicateGrammarExtension() : GrammarExtension("frobnicate", "FrobnicateGrammarExtension") {
	}

	vector<GrammarChange> GetChanges() const override {
		vector<GrammarChange> changes;
		changes.push_back(GrammarChange::AddRule("FrobnicateStatement <- 'FROBNICATE'"));
		changes.push_back(GrammarChange::PrependChoice("Statement", "FrobnicateStatement"));
		return changes;
	}
};

//! An Arrow stream of one INTEGER column that counts the calls made on it
struct CountingArrowStream {
	ArrowSchema child_schema = {};
	ArrowSchema *schema_children[1] = {&child_schema};
	idx_t schema_calls = 0;
	idx_t next_calls = 0;
	ArrowArrayStream stream = {};

	CountingArrowStream() {
		stream.get_schema = GetSchema;
		stream.get_next = GetNext;
		stream.get_last_error = GetLastError;
		stream.release = ReleaseStream;
		stream.private_data = this;
	}

	static int GetSchema(ArrowArrayStream *stream, ArrowSchema *out) {
		auto &self = *static_cast<CountingArrowStream *>(stream->private_data);
		self.schema_calls++;
		self.child_schema = {};
		self.child_schema.format = "i";
		self.child_schema.name = "value";
		self.child_schema.flags = ARROW_FLAG_NULLABLE;
		self.child_schema.release = ReleaseSchema;
		*out = {};
		out->format = "+s";
		out->n_children = 1;
		out->children = self.schema_children;
		out->release = ReleaseSchema;
		return 0;
	}
	static int GetNext(ArrowArrayStream *stream, ArrowArray *out) {
		static_cast<CountingArrowStream *>(stream->private_data)->next_calls++;
		*out = {};
		return 0;
	}
	static const char *GetLastError(ArrowArrayStream *) {
		return nullptr;
	}
	static void ReleaseSchema(ArrowSchema *schema) {
		schema->release = nullptr;
	}
	static void ReleaseStream(ArrowArrayStream *stream) {
		stream->release = nullptr;
	}
};

} // namespace

TEST_CASE("duckdb_arrow_scan fails while CONNECT-ed", "[api][connect][capi][arrow]") {
	DBConfig config;
	StorageExtension::Register(config, "connect_routing_test", make_shared_ptr<RoutingStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto c_connection = reinterpret_cast<duckdb_connection>(&con);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'routed' AS remote (TYPE connect_routing_test)"));
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	routed_queries.clear();

	CountingArrowStream arrow_stream;
	REQUIRE(duckdb_arrow_scan(c_connection, "arrow_input",
	                          reinterpret_cast<duckdb_arrow_stream>(&arrow_stream.stream)) == DuckDBError);
	REQUIRE(routed_queries.empty());
	REQUIRE(arrow_stream.schema_calls == 1);
	REQUIRE(arrow_stream.next_calls == 0);
	REQUIRE(con.context->IsConnected());

	REQUIRE_NO_FAIL(con.Query("DISCONNECT"));
	auto result = con.Query("SELECT count(*) FROM duckdb_views() WHERE view_name = 'arrow_input'");
	REQUIRE(CHECK_COLUMN(result, 0, {0}));
}

TEST_CASE("A DISCONNECT prepared before CONNECT disconnects while CONNECT-ed", "[api][connect][capi]") {
	DBConfig config;
	StorageExtension::Register(config, "connect_routing_test", make_shared_ptr<RoutingStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'routed' AS remote (TYPE connect_routing_test)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE remote.r (i INTEGER)"));
	auto disconnect = con.Prepare("DISCONNECT");
	REQUIRE(!disconnect->HasError());
	auto select = con.Prepare("SELECT 42");
	REQUIRE(!select->HasError());
	auto c_connection = reinterpret_cast<duckdb_connection>(&con);
	duckdb_prepared_statement c_disconnect;
	REQUIRE(duckdb_prepare(c_connection, "DISCONNECT", &c_disconnect) == DuckDBSuccess);
	// there is nothing to disconnect from yet
	REQUIRE_FAIL(disconnect->Execute());

	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	routed_queries.clear();
	// the other statements prepared before CONNECT run on the connected database
	auto result = select->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"SELECT 42"}));
	REQUIRE(routed_queries.size() == 1);
	// the DISCONNECT runs locally
	REQUIRE_NO_FAIL(disconnect->Execute());
	REQUIRE(!con.context->IsConnected());
	REQUIRE_FAIL(con.Query("DISCONNECT"));
	result = select->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {42}));

	// at each execution
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	auto handle = disconnect->Submit();
	REQUIRE_NO_FAIL(*handle);
	handle->Complete();
	REQUIRE(!con.context->IsConnected());

	// through the C API
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	duckdb_result c_result;
	REQUIRE(duckdb_execute_prepared(c_disconnect, &c_result) == DuckDBSuccess);
	duckdb_destroy_result(&c_result);
	duckdb_destroy_prepare(&c_disconnect);
	REQUIRE(!con.context->IsConnected());

	// a parameter value is refused as it is when not CONNECT-ed
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	vector<Value> values {Value::INTEGER(1)};
	result = disconnect->Execute(values);
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "count mismatch"));
	REQUIRE(con.context->IsConnected());
	REQUIRE_NO_FAIL(disconnect->Execute());
	REQUIRE(!con.context->IsConnected());

	// in an aborted transaction, like a DISCONNECT that was not prepared
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO remote.r VALUES (1)"));
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	REQUIRE_FAIL(con.Query("FAILING"));
	result = select->Execute();
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "transaction is aborted"));
	REQUIRE_NO_FAIL(disconnect->Execute());
	REQUIRE(!con.context->IsConnected());
	REQUIRE_NO_FAIL(con.Query("ROLLBACK"));

	// once another connection detached the connected database
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	Connection detacher(db);
	REQUIRE_NO_FAIL(detacher.Query("DETACH remote"));
	REQUIRE_FAIL(select->Execute());
	REQUIRE_NO_FAIL(disconnect->Execute());
	REQUIRE(!con.context->IsConnected());
	REQUIRE(routed_queries == vector<string> {"SELECT 42", "FAILING", "SELECT 42"});
}

TEST_CASE("Prepare statements while CONNECT-ed", "[api][connect]") {
	DBConfig config;
	StorageExtension::Register(config, "connect_routing_test", make_shared_ptr<RoutingStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("ATTACH 'routed' AS remote (TYPE connect_routing_test)"));
	// parsed before CONNECT, with the local grammar
	auto parsed_insert = con.ExtractStatements("INSERT INTO t VALUES (2)");
	auto parsed_connect = con.ExtractStatements("CONNECT remote");
	auto parameterized = con.ExtractStatements("SELECT $1::INTEGER");
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	routed_queries.clear();

	// preparing routes nothing
	auto select = con.Prepare("SELECT 42");
	REQUIRE(!select->HasError());
	auto insert = con.Prepare("INSERT INTO t VALUES (1)");
	REQUIRE(!insert->HasError());
	REQUIRE(routed_queries.empty());

	// each execution routes the statement as written
	auto result = select->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"SELECT 42"}));
	result = insert->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"INSERT INTO t VALUES (1)"}));
	result = insert->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"INSERT INTO t VALUES (1)"}));
	REQUIRE(routed_queries == vector<string> {"SELECT 42", "INSERT INTO t VALUES (1)", "INSERT INTO t VALUES (1)"});
	auto parsed = con.Prepare(std::move(parsed_insert[0]));
	REQUIRE(!parsed->HasError());
	REQUIRE(routed_queries.size() == 3);
	result = parsed->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"INSERT INTO t VALUES (2)"}));
	REQUIRE(routed_queries.size() == 4);
	auto handle = select->Submit();
	REQUIRE_NO_FAIL(*handle);
	handle->Complete();
	REQUIRE(CHECK_COLUMN(handle, 0, {"SELECT 42"}));
	REQUIRE(CHECK_COLUMN(handle, 1, {"remote"}));
	REQUIRE(routed_queries.size() == 5);
	// the result is known only at execution
	REQUIRE(!select->MetadataAvailable());
	REQUIRE(select->GetStatementType() == StatementType::PASSTHROUGH_STATEMENT);

	// parameter values cannot be routed
	REQUIRE(insert->GetParameterCount() == 0);
	vector<Value> values {Value::INTEGER(1)};
	result = insert->Execute(values);
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "cannot be executed while CONNECT-ed"));
	auto prepared = con.Prepare(std::move(parameterized[0]));
	REQUIRE(prepared->HasError());
	REQUIRE(StringUtil::Contains(prepared->GetError(), "cannot be executed while CONNECT-ed"));
	REQUIRE_FAIL(insert->Submit(values));
	REQUIRE(routed_queries.size() == 5);

	// CONNECT is routed too, however it was parsed
	auto connect = con.Prepare("CONNECT remote");
	REQUIRE(!connect->HasError());
	result = connect->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"CONNECT remote"}));
	auto parsed_connect_prepared = con.Prepare(std::move(parsed_connect[0]));
	REQUIRE(!parsed_connect_prepared->HasError());
	result = parsed_connect_prepared->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"CONNECT remote"}));
	REQUIRE(routed_queries.size() == 7);

	// DISCONNECT prepared while CONNECT-ed runs locally
	auto disconnect = con.Prepare("DISCONNECT");
	REQUIRE(!disconnect->HasError());
	REQUIRE_NO_FAIL(disconnect->Execute());
	REQUIRE(!con.context->IsConnected());
	REQUIRE(routed_queries.size() == 7);

	// statements prepared for the connected database do not run locally
	REQUIRE_FAIL(select->Execute());
	REQUIRE_FAIL(insert->Execute());
	REQUIRE_FAIL(parsed->Execute());
	REQUIRE_FAIL(connect->Execute());
	REQUIRE_FAIL(parsed_connect_prepared->Execute());
	REQUIRE(!con.context->IsConnected());
	result = con.Query("SELECT count(*) FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {0}));
	REQUIRE(routed_queries.size() == 7);

	// they run on the database that is connected at execution
	REQUIRE_NO_FAIL(con.Query("ATTACH 'routed' AS other (TYPE connect_routing_test)"));
	REQUIRE_NO_FAIL(con.Query("CONNECT other"));
	result = select->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {"SELECT 42"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"other"}));
	REQUIRE(routed_queries.size() == 8);

	// a statement that cannot be routed fails at execution, and the connection stays usable
	auto unreachable = con.Prepare("UNREACHABLE");
	REQUIRE(!unreachable->HasError());
	result = unreachable->Execute();
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "unreachable"));
	REQUIRE_FAIL(unreachable->Submit());
	result = select->Execute();
	REQUIRE(CHECK_COLUMN(result, 1, {"other"}));
	REQUIRE(routed_queries.size() == 9);

	// they fail once another connection detached the connected database
	Connection detacher(db);
	REQUIRE_NO_FAIL(detacher.Query("DETACH other"));
	result = select->Execute();
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "has been detached"));
	REQUIRE(routed_queries.size() == 9);
	REQUIRE_NO_FAIL(con.Query("DISCONNECT"));
}

TEST_CASE("A syntax error names no grammar extension while CONNECT-ed", "[api][connect][grammar_extension]") {
	DBConfig config;
	StorageExtension::Register(config, "connect_grammar_test",
	                           make_shared_ptr<BuiltinGrammarRoutingStorageExtension>());
	DuckDB db(nullptr, &config);
	GrammarExtension::Register(*db.instance, make_shared_ptr<FrobnicateGrammarExtension>());
	Connection con(db);
	const string extension_line = "The grammar extension \"frobnicate\" accepts this statement as it is written";

	auto result = con.Query("FROBNICATE");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), extension_line));

	// the statements go to the connected database, CALL add_grammar_extension as well: the line could not be followed
	REQUIRE_NO_FAIL(con.Query("ATTACH 'routed' AS remote (TYPE connect_grammar_test)"));
	REQUIRE_NO_FAIL(con.Query("CONNECT remote"));
	result = con.Query("FROBNICATE");
	REQUIRE(result->HasError());
	REQUIRE(result->GetErrorObject().Type() == ExceptionType::PARSER);
	REQUIRE(!StringUtil::Contains(result->GetError(), "grammar extension"));

	REQUIRE_NO_FAIL(con.Query("DISCONNECT"));
	result = con.Query("FROBNICATE");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), extension_line));
}
