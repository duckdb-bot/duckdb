#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

using namespace duckdb;

namespace {

//! The statements that were pushed into the remote catalog
struct PushedStatements : public StorageExtensionInfo {
	vector<string> statements;
};

//! A local catalog that accepts whole statements and answers every pushed statement with a single "pushed" row
class TestStatementCatalog : public DuckCatalog {
public:
	TestStatementCatalog(AttachedDatabase &db, PushedStatements &pushed_p) : DuckCatalog(db), pushed(pushed_p) {
	}

public:
	using DuckCatalog::RemoteExecute;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_STATEMENT;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<SQLStatement> statement) override {
		pushed.statements.push_back(statement->ToString());
		auto result = make_uniq<SelectNode>();
		result->select_list.push_back(ConstantExpression::String("pushed"));
		result->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(result);
		return make_uniq<SubqueryRef>(std::move(select));
	}

private:
	PushedStatements &pushed;
};

struct TestStatementStorageExtension : StorageExtension {
	TestStatementStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo> storage_info, ClientContext &, AttachedDatabase &db,
		            const string &, AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, TestStatementCatalog>(db, static_cast<PushedStatements &>(*storage_info));
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("A pushed ALTER SEQUENCE names its owner without the remote catalog", "[api]") {
	auto pushed = make_shared_ptr<PushedStatements>();
	auto extension = make_shared_ptr<TestStatementStorageExtension>();
	extension->storage_info = pushed;
	DBConfig config;
	StorageExtension::Register(config, "test_statement_pushdown", std::move(extension));
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_statement_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS other"));

	// the catalog of the owner is stripped like the one of the sequence
	auto result = con.Query("ALTER SEQUENCE s.sch.seq OWNED BY s.sch.t");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed->statements.back() == "ALTER SEQUENCE sch.seq OWNED BY sch.t;");

	// a nested schema path of the owner is kept
	result = con.Query("ALTER SEQUENCE s.a.b.seq OWNED BY s.a.b.t");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed->statements.back() == "ALTER SEQUENCE a.b.seq OWNED BY a.b.t;");

	// an owner that names no catalog stays as written
	result = con.Query("ALTER SEQUENCE s.sch.seq OWNED BY sch.t");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed->statements.back() == "ALTER SEQUENCE sch.seq OWNED BY sch.t;");
	result = con.Query("ALTER SEQUENCE s.sch.seq OWNED BY t");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed->statements.back() == "ALTER SEQUENCE sch.seq OWNED BY t;");

	// an owner in another catalog keeps that catalog, so that the remote catalog can refuse it
	result = con.Query("ALTER SEQUENCE s.sch.seq OWNED BY other.sch.t");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed->statements.back() == "ALTER SEQUENCE sch.seq OWNED BY other.sch.t;");
	REQUIRE(pushed->statements.size() == 5);
}

TEST_CASE("The text of an ALTER SEQUENCE keeps the default schema of its owner", "[api]") {
	auto pushed = make_shared_ptr<PushedStatements>();
	auto extension = make_shared_ptr<TestStatementStorageExtension>();
	extension->storage_info = pushed;
	DBConfig config;
	StorageExtension::Register(config, "test_statement_pushdown", std::move(extension));
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_statement_pushdown)"));

	// the remote catalog looks an owner without a schema up in its current schema first
	auto result = con.Query("ALTER SEQUENCE s.sch.seq OWNED BY s.main.t");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed->statements.back() == "ALTER SEQUENCE sch.seq OWNED BY main.t;");
	result = con.Query("ALTER SEQUENCE s.sch.seq OWNED BY main.t");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed->statements.back() == "ALTER SEQUENCE sch.seq OWNED BY main.t;");
	REQUIRE(pushed->statements.size() == 2);

	// the owner in separate parts with the default schema, and an owner with its catalog
	ChangeOwnershipInfo from_parts(CatalogType::SEQUENCE_ENTRY, "h", "s", "seq", DEFAULT_SCHEMA, "t",
	                               OnEntryNotFound::THROW_EXCEPTION);
	REQUIRE(from_parts.ToString() == "ALTER SEQUENCE h.s.seq OWNED BY main.t;");
	ChangeOwnershipInfo with_catalog(CatalogType::SEQUENCE_ENTRY, QualifiedName("h", "s", "seq"),
	                                 QualifiedName("h", "main", "t"), OnEntryNotFound::THROW_EXCEPTION);
	REQUIRE(with_catalog.ToString() == "ALTER SEQUENCE h.s.seq OWNED BY h.main.t;");
}

TEST_CASE("Releases before v2.1.0 read the owner of a sequence in a one-level schema", "[api][serialization]") {
	auto write = [](const ChangeOwnershipInfo &info, StorageVersion version) {
		SerializationOptions options;
		options.storage_compatibility.storage_version = version;
		Allocator allocator;
		MemoryStream stream(allocator);
		BinarySerializer::Serialize(info, stream, options);
		return Blob::ToString(
		    string_t(const_char_ptr_cast(stream.GetData()), UnsafeNumericCast<uint32_t>(stream.GetPosition())));
	};
	auto read = [](const string &written) {
		auto data = Blob::ToBlob(written);
		MemoryStream stream(data_ptr_cast(&data[0]), data.size());
		return BinaryDeserializer::Deserialize<ParseInfo>(stream)->Cast<AlterInfo>().ToString();
	};

	// v2.0.1 writes these bytes, which hold the schema and the name of the owner but not its catalog
	string old_release =
	    R"(d\x00\x00\xC8\x00\x04\xC9\x00\x01h\xCA\x00\x01s\xCB\x00\x03seq\xCC\x00\x00\xCE\x00d\x00\x03\x01h)"
	    R"(\x01s\x03seq\xFF\xFF,\x01\x06-\x01\x01s.\x01\x01t\xFF\xFF)";
	ChangeOwnershipInfo one_level(CatalogType::SEQUENCE_ENTRY, QualifiedName("h", "s", "seq"),
	                              QualifiedName("h", "s", "t"), OnEntryNotFound::THROW_EXCEPTION);
	REQUIRE(write(one_level, StorageVersion::V2_0_0) == old_release);
	REQUIRE(read(old_release) == "ALTER SEQUENCE h.s.seq OWNED BY s.t;");
	REQUIRE(read(write(one_level, StorageVersion::V2_1_0)) == "ALTER SEQUENCE h.s.seq OWNED BY h.s.t;");

	// an owner in a nested schema is written with its whole name for every version, so that no other owner is read
	ChangeOwnershipInfo nested(CatalogType::SEQUENCE_ENTRY, QualifiedName({"h", "a", "b"}, "seq"),
	                           QualifiedName({"h", "a", "b"}, "t"), OnEntryNotFound::THROW_EXCEPTION);
	REQUIRE(read(write(nested, StorageVersion::V2_0_0)) == "ALTER SEQUENCE h.a.b.seq OWNED BY h.a.b.t;");
	REQUIRE(read(write(nested, StorageVersion::V2_1_0)) == "ALTER SEQUENCE h.a.b.seq OWNED BY h.a.b.t;");
}

TEST_CASE("The catalog finds an owner of a sequence that was not bound", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS h"));
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS g"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA h.s"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA g.s"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE h.s.t (x INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE h.main.t (x INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE g.s.t (x INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE h.s.seq_parts"));
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE h.s.seq_name"));
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE h.s.seq_other"));

	auto alter = [&](ChangeOwnershipInfo &info) {
		con.context->RunFunctionInTransaction([&]() {
			auto &catalog = Catalog::GetCatalog(*con.context, "h");
			MetaTransaction::Get(*con.context)
			    .ModifyDatabase(*con.context, catalog.GetAttached(), DatabaseModificationType::ALTER_TABLE);
			catalog.Alter(*con.context, info);
		});
	};
	auto sequences = "SELECT sequence_name FROM duckdb_sequences() WHERE database_name = 'h' ORDER BY sequence_name";

	// the owner in separate parts, a schema and a name
	ChangeOwnershipInfo from_parts(CatalogType::SEQUENCE_ENTRY, "h", "s", "seq_parts", "s", "t",
	                               OnEntryNotFound::THROW_EXCEPTION);
	REQUIRE(from_parts.ToString() == "ALTER SEQUENCE h.s.seq_parts OWNED BY s.t;");
	alter(from_parts);
	// an owner without a schema is in the default schema
	ChangeOwnershipInfo from_name(CatalogType::SEQUENCE_ENTRY, QualifiedName("h", "s", "seq_name"),
	                              QualifiedName(Identifier("t")), OnEntryNotFound::THROW_EXCEPTION);
	alter(from_name);
	// an owner in another catalog is not looked up in this one
	ChangeOwnershipInfo from_other(CatalogType::SEQUENCE_ENTRY, QualifiedName("h", "s", "seq_other"),
	                               QualifiedName("g", "s", "t"), OnEntryNotFound::THROW_EXCEPTION);
	REQUIRE_THROWS(alter(from_other));

	REQUIRE_NO_FAIL(con.Query("DROP TABLE h.s.t"));
	auto result = con.Query(sequences);
	REQUIRE(CHECK_COLUMN(result, 0, {"seq_name", "seq_other"}));
	REQUIRE_NO_FAIL(con.Query("DROP TABLE h.main.t"));
	result = con.Query(sequences);
	REQUIRE(CHECK_COLUMN(result, 0, {"seq_other"}));
}
