#include "catch.hpp"
#include "duckdb/storage/index_storage_info.hpp"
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

	// a number of neither scale is read and recorded as it is, 8 and 9 were never recorded for an index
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
