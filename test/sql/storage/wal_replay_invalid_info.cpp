#include "catch.hpp"
#include "duckdb/common/checksum.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/enums/wal_type.hpp"
#include "duckdb/main/settings/storage.hpp"
#include "duckdb/main/settings/debug.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/transaction_info.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

//! Append a framed [size][checksum][payload] entry to the WAL
static void AppendWALEntry(FileSystem &fs, const string &path, MemoryStream &payload) {
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_APPEND);
	uint64_t size = payload.GetPosition();
	uint64_t checksum = Checksum(payload.GetData(), size);
	handle->Write(TestServicesContext(), &size, sizeof(uint64_t));
	handle->Write(TestServicesContext(), &checksum, sizeof(uint64_t));
	handle->Write(TestServicesContext(), payload.GetData(), size);
}

//! Create a database whose WAL ends with the entries that the callbacks write and a flush, and return its path
static string CreateDatabaseWithEntries(DBConfig &config, const string &name,
                                        const vector<std::function<void(Serializer &)>> &write_entries) {
	auto storage_database = TestCreatePath(name);
	auto storage_wal = storage_database + ".wal";

	auto &lfs = TestLocalFileSystem();
	config.options.checkpoint_wal_size = idx_t(-1);
	config.SetOption(CheckpointOnShutdownSetting::SettingIndex, Value::BOOLEAN(false));
	// a deserialization error in an entry is otherwise taken for the torn end of the WAL
	config.SetOption(DebugAbortOnWalFailureSetting::SettingIndex, Value::BOOLEAN(true));
	DeleteDatabase(storage_database);
	{
		DuckDB db(storage_database, &config);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT 1 AS i, {'x': 1, 'y': 2} AS s;"));
	}
	REQUIRE(lfs.FileExists(storage_wal));

	// the entries, followed by a flush
	for (auto &write_entry : write_entries) {
		MemoryStream entry;
		BinarySerializer serializer(entry);
		serializer.Begin();
		write_entry(serializer);
		serializer.End();
		AppendWALEntry(lfs, storage_wal, entry);
	}
	{
		MemoryStream flush_entry;
		BinarySerializer serializer(flush_entry);
		serializer.Begin();
		serializer.WriteProperty(100, "wal_type", WALType::WAL_FLUSH);
		serializer.End();
		AppendWALEntry(lfs, storage_wal, flush_entry);
	}
	return storage_database;
}

//! Replay a WAL whose only new entries are written by the callbacks and followed by a flush, expecting the given error
static void TestReplayInvalidEntries(const string &name, const vector<std::function<void(Serializer &)>> &write_entries,
                                     const string &expected_error) {
	auto config = GetTestConfig();
	auto storage_database = CreateDatabaseWithEntries(*config, name, write_entries);
	REQUIRE_THROWS_WITH(DuckDB(storage_database, config.get()), Catch::Contains(expected_error));
	DeleteDatabase(storage_database);
}

static void TestReplayInvalidEntry(const string &name, const std::function<void(Serializer &)> &write_entry,
                                   const string &expected_error) {
	TestReplayInvalidEntries(name, {write_entry}, expected_error);
}

//! Replay a WAL whose only new entry is an ALTER_INFO with the given info, expecting the given error
static void TestReplayInvalidAlterInfo(const string &name, unique_ptr<ParseInfo> info, const string &expected_error) {
	TestReplayInvalidEntry(
	    name,
	    [&](Serializer &serializer) {
		    serializer.WriteProperty(100, "wal_type", WALType::ALTER_INFO);
		    serializer.WriteProperty(101, "info", info);
	    },
	    expected_error);
}

TEST_CASE("Test WAL alter entry carrying non-alter information", "[storage][.]") {
	TestReplayInvalidAlterInfo("wal_alter_wrong_info", make_uniq<TransactionInfo>(TransactionType::BEGIN_TRANSACTION),
	                           "alter entry does not carry alter information");
}

TEST_CASE("Test WAL add constraint entry without a constraint", "[storage][.]") {
	AlterEntryData data(QualifiedName(Identifier(""), Identifier("main"), Identifier("t")),
	                    OnEntryNotFound::THROW_EXCEPTION);
	TestReplayInvalidAlterInfo("wal_add_constraint_without_constraint", make_uniq<AddConstraintInfo>(data, nullptr),
	                           "add constraint entry is missing its constraint");
}

TEST_CASE("Test WAL add column entry with a type that no column can have", "[storage][.]") {
	AlterEntryData data(QualifiedName(Identifier(""), Identifier("main"), Identifier("t")),
	                    OnEntryNotFound::THROW_EXCEPTION);
	// a type without a physical type, as a column and as the child of a LIST
	TestReplayInvalidAlterInfo(
	    "wal_add_column_literal_type",
	    make_uniq<AddColumnInfo>(data, ColumnDefinition(Identifier("c"), LogicalType(LogicalTypeId::INTEGER_LITERAL)),
	                             false, AddColumnConstraints()),
	    "add column entry with a type that no column can have");
	TestReplayInvalidAlterInfo(
	    "wal_add_column_list_of_literal_type",
	    make_uniq<AddColumnInfo>(
	        data, ColumnDefinition(Identifier("c"), LogicalType::LIST(LogicalType(LogicalTypeId::INTEGER_LITERAL))),
	        false, AddColumnConstraints()),
	    "add column entry with a type that no column can have");
}

TEST_CASE("Test WAL entries with values that do not belong to the alter entry behind them", "[storage][.]") {
	const auto values = [](const vector<Value> &rows, const LogicalType &type, bool for_all_rows = false) {
		return [=](Serializer &serializer) {
			DataChunk chunk;
			chunk.Initialize(Allocator::DefaultAllocator(), {type});
			for (auto &value : rows) {
				chunk.data[0].Append(value);
			}
			chunk.SetChildCardinality(rows.size());
			serializer.WriteProperty(100, "wal_type", WALType::ALTER_VALUES);
			serializer.WriteProperty(101, "chunk", chunk);
			serializer.WriteProperty(102, "for_all_rows", for_all_rows);
		};
	};
	const auto alter = [](const AlterInfo &info) {
		return [&](Serializer &serializer) {
			auto copy = unique_ptr_cast<AlterInfo, ParseInfo>(info.Copy());
			serializer.WriteProperty(100, "wal_type", WALType::ALTER_INFO);
			serializer.WriteProperty(101, "info", copy);
		};
	};
	AlterEntryData data(QualifiedName(Identifier(""), Identifier("main"), Identifier("t")),
	                    OnEntryNotFound::THROW_EXCEPTION);
	ChangeColumnTypeInfo change_type(data, {Identifier("i")}, LogicalType::BIGINT,
	                                 make_uniq<ColumnRefExpression>(Identifier("i")));
	RenameColumnInfo rename(data, Identifier("i"), Identifier("j"));

	TestReplayInvalidEntries("wal_alter_values_rows", {values({}, LogicalType::BIGINT), alter(change_type)},
	                         "the values of an alter entry do not match its table");
	TestReplayInvalidEntries("wal_alter_values_type", {values({Value("7")}, LogicalType::VARCHAR), alter(change_type)},
	                         "the values of an alter entry do not match its table");
	TestReplayInvalidEntries(
	    "wal_alter_values_all_rows",
	    {values({Value::BIGINT(7), Value::BIGINT(8)}, LogicalType::BIGINT, true), alter(change_type)},
	    "the values of an alter entry do not match its table");
	const auto all_rows = values({Value::BIGINT(7)}, LogicalType::BIGINT, true);
	const auto row = values({Value::BIGINT(7)}, LogicalType::BIGINT);
	const auto no_rows_after_all = values({}, LogicalType::BIGINT, true);
	for (auto &entries : vector<vector<std::function<void(Serializer &)>>> {
	         {all_rows, row, alter(change_type)}, {row, no_rows_after_all, alter(change_type)}}) {
		TestReplayInvalidEntries("wal_alter_values_mixed", entries,
		                         "the value for all rows of an alter entry is not its only one");
	}
	TestReplayInvalidEntries("wal_alter_values_types",
	                         {values({}, LogicalType::BIGINT), values({}, LogicalType::VARCHAR), alter(change_type)},
	                         "the values of an alter entry have different types");
	TestReplayInvalidEntries("wal_alter_values_rename", {values({}, LogicalType::BIGINT), alter(rename)},
	                         "values in front of an alter entry that computes none");
	TestReplayInvalidEntries("wal_alter_values_alone", {values({}, LogicalType::BIGINT)},
	                         "the values of an alter entry are not in front of it");

	const auto test_replay = [&](const string &name, const vector<std::function<void(Serializer &)>> &write_entries,
	                             const string &column, const Value &expected) {
		auto config = GetTestConfig();
		auto storage_database = CreateDatabaseWithEntries(*config, name, write_entries);
		{
			DuckDB db(storage_database, config.get());
			Connection con(db);
			auto result = con.Query("SELECT " + column + " FROM t");
			REQUIRE(CHECK_COLUMN(*result, 0, {expected}));
		}
		DeleteDatabase(storage_database);
	};
	// rows of a refused commit can leave values behind the last row
	test_replay("wal_alter_values_more",
	            {values({Value::BIGINT(7), Value::BIGINT(8)}, LogicalType::BIGINT), alter(change_type)}, "i",
	            Value::BIGINT(7));
	// older versions write no values, so the replay computes them
	test_replay("wal_alter_no_values", {alter(change_type)}, "i", Value::BIGINT(1));

	// the values of a changed field are those of its whole column
	AddFieldInfo add_field(data, {Identifier("s")}, ColumnDefinition(Identifier("z"), LogicalType::INTEGER), false);
	RemoveFieldInfo remove_field(data, {Identifier("s"), Identifier("y")}, false, false);
	RenameFieldInfo rename_field(data, {Identifier("s"), Identifier("x")}, Identifier("z"));
	for (auto &field_alter : vector<pair<reference<AlterInfo>, vector<string>>> {
	         {add_field, {"x", "y", "z"}}, {remove_field, {"x"}}, {rename_field, {"z", "y"}}}) {
		child_list_t<Value> fields;
		for (auto &field : field_alter.second) {
			fields.emplace_back(field, Value::INTEGER(7));
		}
		const auto value = Value::STRUCT(std::move(fields));
		const auto alter_field = alter(field_alter.first.get());
		test_replay("wal_alter_values_field", {values({value}, value.type(), true), alter_field}, "s", value);
		TestReplayInvalidEntries("wal_alter_values_field_rows",
		                         {values({value, value}, value.type(), true), alter_field},
		                         "the values of an alter entry do not match its table");
	}
}

//! Replay a WAL whose only new entry is an INSERT_TUPLE with a chunk of one column, whose type the callback writes
static void TestReplayInvalidInsertType(const string &name, const std::function<void(Serializer &)> &write_type,
                                        const string &expected_error) {
	TestReplayInvalidEntry(
	    name,
	    [&](Serializer &serializer) {
		    serializer.WriteProperty(100, "wal_type", WALType::INSERT_TUPLE);
		    serializer.WriteObject(101, "chunk", [&](Serializer &chunk) {
			    chunk.WriteProperty<sel_t>(100, "rows", 1);
			    chunk.WriteList(101, "types", 1, [&](Serializer::List &list, idx_t) { list.WriteObject(write_type); });
			    chunk.WriteList(102, "columns", 0, [&](Serializer::List &, idx_t) {});
		    });
	    },
	    expected_error);
}

TEST_CASE("Test WAL insert entry with a chunk of a type that no vector can hold", "[storage][.]") {
	TestReplayInvalidInsertType(
	    "wal_insert_literal_type",
	    [&](Serializer &type) { LogicalType(LogicalTypeId::INTEGER_LITERAL).Serialize(type); },
	    "a vector cannot hold the type INTEGER_LITERAL");
	// an ENUM without its values: the error names the type by its id
	TestReplayInvalidInsertType(
	    "wal_insert_enum_without_values",
	    [&](Serializer &type) { type.WriteProperty<LogicalTypeId>(100, "id", LogicalTypeId::ENUM); }, "type ENUM");
	// a VARIANT whose child types are not those of a VARIANT
	auto child_types = LogicalType::STRUCT({{"keys", LogicalType(LogicalTypeId::INTEGER_LITERAL)}});
	TestReplayInvalidInsertType(
	    "wal_insert_variant_child_types",
	    [&](Serializer &type) {
		    type.WriteProperty<LogicalTypeId>(100, "id", LogicalTypeId::VARIANT);
		    optional_ptr<const LogicalTypeInfo> type_info = &child_types.GetTypeInfo();
		    type.WritePropertyWithDefault<optional_ptr<const LogicalTypeInfo>>(101, "type_info", type_info);
	    },
	    "a vector cannot hold the type VARIANT");
}

TEST_CASE("Test WAL entries with a chunk whose columns do not match its types", "[storage][.]") {
	const auto chunk_entry = [](WALType wal_type, idx_t type_count, idx_t column_count) {
		return [=](Serializer &serializer) {
			Vector column(Value::INTEGER(7), count_t(1));
			serializer.WriteProperty(100, "wal_type", wal_type);
			serializer.WriteObject(101, "chunk", [&](Serializer &chunk) {
				chunk.WriteProperty<sel_t>(100, "rows", 1);
				chunk.WriteList(101, "types", type_count,
				                [&](Serializer::List &list, idx_t) { list.WriteElement(column.GetType()); });
				chunk.WriteList(102, "columns", column_count, [&](Serializer::List &list, idx_t) {
					list.WriteObject([&](Serializer &object) { column.Serialize(object); });
				});
			});
			if (wal_type == WALType::ALTER_VALUES) {
				serializer.WriteProperty(102, "for_all_rows", false);
			}
		};
	};
	for (auto wal_type : {WALType::INSERT_TUPLE, WALType::ALTER_VALUES}) {
		TestReplayInvalidEntry("wal_chunk_no_columns", chunk_entry(wal_type, 0, 0), "it has no columns");
		TestReplayInvalidEntry("wal_chunk_more_columns", chunk_entry(wal_type, 1, 2), "more columns than types");
		TestReplayInvalidEntry("wal_chunk_more_types", chunk_entry(wal_type, 2, 1), "more types than columns");
	}
}

TEST_CASE("Test WAL drop trigger entry without a base table", "[storage][.]") {
	TestReplayInvalidEntry(
	    "wal_drop_trigger_without_table",
	    [&](Serializer &serializer) {
		    serializer.WriteProperty(100, "wal_type", WALType::DROP_TRIGGER);
		    serializer.WritePropertyWithDefault<Identifier>(101, "schema", Identifier("main"));
		    serializer.WritePropertyWithDefault<Identifier>(102, "name", Identifier("trg"));
	    },
	    "drop trigger entry is missing its base table");
}
