#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/index_storage_info.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/storage/table/table_index_list.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

//! The storage version that an index with the recorded number is read as
static StorageVersion ReadRecordedVersion(uint64_t recorded) {
	IndexStorageInfo info;
	info.options["storage_version"] = Value::UBIGINT(recorded);
	return info.GetStorageVersion();
}

//! The number that an index of the storage version records
static uint64_t RecordVersion(StorageVersion storage_version) {
	IndexStorageInfo info;
	info.SetStorageVersion(storage_version);
	return info.options["storage_version"].GetValue<uint64_t>();
}

TEST_CASE("Test the storage version that an index records in its options", "[storage]") {
	IndexStorageInfo info;
	REQUIRE(info.GetStorageVersion() == StorageVersion::INVALID);

	// release 1.5 recorded its serialization version, 7 at v1.5.0
	REQUIRE(ReadRecordedVersion(7) == StorageVersion::V1_5_0);
	REQUIRE(ReadRecordedVersion(6) == StorageVersion::V1_4_0);
	REQUIRE(ReadRecordedVersion(5) == StorageVersion::V1_3_0);
	REQUIRE(ReadRecordedVersion(4) == StorageVersion::V1_2_0);
	REQUIRE(ReadRecordedVersion(3) == StorageVersion::V0_10_2);
	REQUIRE(ReadRecordedVersion(2) == StorageVersion::V0_10_2);
	REQUIRE(ReadRecordedVersion(1) == StorageVersion::V0_10_2);

	// the releases after it record the storage version, 68 at v1.5.0
	REQUIRE(ReadRecordedVersion(64) == StorageVersion::V0_10_2);
	REQUIRE(ReadRecordedVersion(65) == StorageVersion::V1_2_0);
	REQUIRE(ReadRecordedVersion(66) == StorageVersion::V1_3_0);
	REQUIRE(ReadRecordedVersion(67) == StorageVersion::V1_4_0);
	REQUIRE(ReadRecordedVersion(68) == StorageVersion::V1_5_0);
	REQUIRE(ReadRecordedVersion(69) == StorageVersion::V2_0_0);
	REQUIRE(ReadRecordedVersion(70) == StorageVersion::V2_1_0);

	// a version before v1.5.0 is recorded with the number of release 1.5, the others with the storage version
	REQUIRE(RecordVersion(StorageVersion::V0_10_2) == 1);
	REQUIRE(RecordVersion(StorageVersion::V1_2_0) == 4);
	REQUIRE(RecordVersion(StorageVersion::V1_3_0) == 5);
	REQUIRE(RecordVersion(StorageVersion::V1_4_0) == 6);
	REQUIRE(RecordVersion(StorageVersion::V1_5_0) == 68);
	REQUIRE(RecordVersion(StorageVersion::V2_0_0) == 69);
	REQUIRE(RecordVersion(StorageVersion::V2_1_0) == 70);

	// a number of neither scale is read and recorded as it is, no release recorded 8 or 9 for an index
	for (auto recorded : {uint64_t(0), uint64_t(8), uint64_t(9), uint64_t(63), uint64_t(71), uint64_t(1) << 40,
	                      NumericLimits<uint64_t>::Maximum()}) {
		REQUIRE(ReadRecordedVersion(recorded) == static_cast<StorageVersion>(recorded));
		REQUIRE(RecordVersion(static_cast<StorageVersion>(recorded)) == recorded);
	}

	// every release reads from the recorded number whether the version is before v1.5.0
	for (auto version :
	     {StorageVersion::V0_10_2, StorageVersion::V1_2_0, StorageVersion::V1_3_0, StorageVersion::V1_4_0,
	      StorageVersion::V1_5_0, StorageVersion::V2_0_0, StorageVersion::V2_1_0}) {
		auto recorded = RecordVersion(version);
		auto before_v1_5_0 = version < StorageVersion::V1_5_0;
		REQUIRE(ReadRecordedVersion(recorded) == version);
		// release 1.5 compares with 7, releases 2.0 with 68
		REQUIRE((recorded < 7) == before_v1_5_0);
		REQUIRE((recorded < 68) == before_v1_5_0);
	}
}

//! The numbers that the indexes of a table record when they are written, by the name of the index
static map<string, uint64_t> WrittenVersions(Connection &con, const string &database, const string &table_name) {
	map<string, uint64_t> result;
	con.context->RunFunctionInTransaction([&]() {
		QualifiedName name(Identifier(database), Identifier(DEFAULT_SCHEMA), Identifier(table_name));
		auto &storage = Catalog::GetEntry<TableCatalogEntry>(*con.context, name).Cast<DuckTableEntry>().GetStorage();
		storage.BindIndexes(*con.context);
		auto storage_version = storage.GetAttached().GetStorageManager().GetStorageVersion();
		for (auto entry : storage.GetDataTableInfo()->GetIndexes().IndexEntries()) {
			auto info = entry->SerializeToWAL(storage_version);
			result[entry->GetName().GetIdentifierName()] = info.options["storage_version"].GetValue<uint64_t>();
		}
	});
	return result;
}

//! Reverts the append of a chunk without rows in the indexes of a table
static void RevertAppendWithoutRows(Connection &con, const string &database, const string &table_name) {
	con.context->RunFunctionInTransaction([&]() {
		QualifiedName name(Identifier(database), Identifier(DEFAULT_SCHEMA), Identifier(table_name));
		auto &storage = Catalog::GetEntry<TableCatalogEntry>(*con.context, name).Cast<DuckTableEntry>().GetStorage();
		storage.BindIndexes(*con.context);
		DataChunk chunk;
		chunk.Initialize(Allocator::DefaultAllocator(), storage.GetTypes());
		chunk.SetChildCardinality(0);
		storage.GetDataTableInfo()->GetIndexes().RevertAppend(chunk, 0);
	});
}

//! Unzips a database file of data/storage into the test directory and returns its path
static string UnzipStorageFile(const string &name) {
	constexpr int64_t BUFFER_SIZE = 1 << 20;
	auto path = TestCreatePath(name + ".db");
	DeleteDatabase(path);
	VirtualFileSystem fs;
	FileOpenFlags read_flags(FileFlags::FILE_FLAGS_READ);
	read_flags.SetCompression(FileCompressionType::GZIP);
	auto source = fs.OpenFile(TestServicesContext(), OpenFileInfo("data/storage/" + name + ".db.gz"), read_flags);
	FileOpenFlags write_flags(FileOpenFlags::FILE_FLAGS_FILE_CREATE | FileOpenFlags::FILE_FLAGS_WRITE);
	auto target = fs.OpenFile(TestServicesContext(), OpenFileInfo(path), write_flags);
	auto buffer = make_unsafe_uniq_array<char>(BUFFER_SIZE);
	while (true) {
		auto bytes_read = source->Read(buffer.get(), BUFFER_SIZE);
		if (bytes_read == 0) {
			break;
		}
		target->Write(buffer.get(), bytes_read);
	}
	return path;
}

TEST_CASE("Test the storage version that an index records for its GEOMETRY keys", "[storage]") {
	DuckDB db(nullptr);
	Connection con(db);

	// a new index records the storage version of its database, a version before v1.5.0 with the number of release 1.5
	auto created_path = TestCreatePath("index_storage_version_created.db");
	for (auto &created : map<string, uint64_t> {{"v1.0.0", 1},
	                                            {"v1.2.0", 4},
	                                            {"v1.3.0", 5},
	                                            {"v1.4.0", 6},
	                                            {"v1.5.0", 68},
	                                            {"v2.0.0", 69},
	                                            {"v2.1.0", 70}}) {
		DeleteDatabase(created_path);
		REQUIRE_NO_FAIL(
		    con.Query("ATTACH '" + created_path + "' AS created (STORAGE_VERSION '" + created.first + "')"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE created.t (i INTEGER, q GEOMETRY)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO created.t VALUES (1, NULL), (2, 'POINT(1 2)'), (3, 'POINT(3 4)')"));
		REQUIRE_NO_FAIL(con.Query("CREATE INDEX idx_t ON created.t (q)"));
		REQUIRE(WrittenVersions(con, "created", "t") == map<string, uint64_t> {{"idx_t", created.second}});
		REQUIRE_NO_FAIL(con.Query("DETACH created"));
	}
	DeleteDatabase(created_path);

	// a build with another vector size cannot read the files of the releases
	if (STANDARD_VECTOR_SIZE != DEFAULT_STANDARD_VECTOR_SIZE) {
		return;
	}

	// release 1.5 created these indexes at v1.5.0 and release 2.0 stored their keys, in the form of the storage
	// versions before v1.5.0. They are recorded as v1.4.0, and the index without keys as v1.5.0
	auto path = UnzipStorageFile("geometry_index_empty_v1_5_6_rows_v2_0_1_storage_v1_5_0");
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS later_rows"));
	REQUIRE(WrittenVersions(con, "later_rows", "t") == map<string, uint64_t> {{"idx_t", 6}});
	REQUIRE(WrittenVersions(con, "later_rows", "tpk") == map<string, uint64_t> {{"PRIMARY_tpk_0", 6}});
	REQUIRE(WrittenVersions(con, "later_rows", "tu") == map<string, uint64_t> {{"idx_tu", 6}});
	REQUIRE(WrittenVersions(con, "later_rows", "tc") ==
	        map<string, uint64_t> {{"idx_tc", 6}, {"idx_te", 6}, {"idx_tq", 6}});
	REQUIRE(WrittenVersions(con, "later_rows", "t1") == map<string, uint64_t> {{"UNIQUE_t1_0", 6}});
	REQUIRE(WrittenVersions(con, "later_rows", "tn") == map<string, uint64_t> {{"idx_tn", 68}});
	REQUIRE_NO_FAIL(con.Query("DETACH later_rows"));
	DeleteDatabase(path);

	// release 2.0 created these indexes at v1.4.0 and release 1.5 stored their keys, the values as they are. They
	// are recorded as v1.5.0, and the index without keys as v1.4.0
	path = UnzipStorageFile("geometry_index_empty_v2_0_1_rows_v1_5_6_storage_v1_4_0");
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS earlier_rows"));
	REQUIRE(WrittenVersions(con, "earlier_rows", "t") == map<string, uint64_t> {{"idx_t", 68}});
	REQUIRE(WrittenVersions(con, "earlier_rows", "tpk") == map<string, uint64_t> {{"PRIMARY_tpk_0", 68}});
	REQUIRE(WrittenVersions(con, "earlier_rows", "tu") == map<string, uint64_t> {{"idx_tu", 68}});
	REQUIRE(WrittenVersions(con, "earlier_rows", "tc") ==
	        map<string, uint64_t> {{"idx_tc", 68}, {"idx_te", 68}, {"idx_tq", 68}});
	REQUIRE(WrittenVersions(con, "earlier_rows", "t1") == map<string, uint64_t> {{"UNIQUE_t1_0", 68}});
	REQUIRE(WrittenVersions(con, "earlier_rows", "tn") == map<string, uint64_t> {{"idx_tn", 6}});
	REQUIRE_NO_FAIL(con.Query("DETACH earlier_rows"));
	DeleteDatabase(path);

	// both releases stored keys in these indexes, which keep the number that each release reads in its own way
	path = UnzipStorageFile("geometry_index_v1_5_6_more_rows_v2_0_1_storage_v1_5_0");
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS both_rows"));
	REQUIRE(WrittenVersions(con, "both_rows", "t") == map<string, uint64_t> {{"idx_t", 7}});
	REQUIRE(WrittenVersions(con, "both_rows", "tpk") == map<string, uint64_t> {{"PRIMARY_tpk_0", 7}});
	REQUIRE(WrittenVersions(con, "both_rows", "tu") == map<string, uint64_t> {{"idx_tu", 7}});
	REQUIRE(WrittenVersions(con, "both_rows", "tfk") == map<string, uint64_t> {{"FOREIGN_tfk_0", 68}});
	// a chunk without rows has no keys, in either form
	REQUIRE_NOTHROW(RevertAppendWithoutRows(con, "both_rows", "t"));
	REQUIRE_NOTHROW(RevertAppendWithoutRows(con, "both_rows", "tpk"));
	REQUIRE_NO_FAIL(con.Query("DETACH both_rows"));
	DeleteDatabase(path);
}
