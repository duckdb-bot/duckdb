#include "duckdb/storage/index_storage_info.hpp"

namespace duckdb {

static constexpr const char *STORAGE_VERSION_OPTION = "storage_version";

// Release 1.5 recorded its serialization version as the storage version of an index, the releases after it record
// the storage version of the database file. Those releases only read whether the number is below their own number
// of v1.5.0. So a version before v1.5.0 is recorded as its serialization version and every other version as the
// storage version, which all of them read alike. No release that records the number opens a file of a storage
// version as small as a serialization version

StorageVersion IndexStorageInfo::GetStorageVersion() const {
	auto entry = options.find(STORAGE_VERSION_OPTION);
	if (entry == options.end()) {
		return StorageVersion::INVALID;
	}
	auto recorded = entry->second.GetValue<uint64_t>();
	switch (recorded) {
	case static_cast<uint64_t>(SerializationVersionDeprecated::V0_10_2):
	case static_cast<uint64_t>(SerializationVersionDeprecated::V1_0_0):
	case static_cast<uint64_t>(SerializationVersionDeprecated::V1_1_0):
		return StorageVersion::V0_10_2;
	case static_cast<uint64_t>(SerializationVersionDeprecated::V1_2_0):
		return StorageVersion::V1_2_0;
	case static_cast<uint64_t>(SerializationVersionDeprecated::V1_3_0):
		return StorageVersion::V1_3_0;
	case static_cast<uint64_t>(SerializationVersionDeprecated::V1_4_0):
		return StorageVersion::V1_4_0;
	case static_cast<uint64_t>(SerializationVersionDeprecated::V1_5_0):
		return StorageVersion::V1_5_0;
	default:
		return static_cast<StorageVersion>(recorded);
	}
}

void IndexStorageInfo::SetStorageVersion(StorageVersion storage_version) {
	auto recorded = static_cast<uint64_t>(storage_version);
	switch (storage_version) {
	case StorageVersion::V0_10_2:
		recorded = static_cast<uint64_t>(SerializationVersionDeprecated::V0_10_2);
		break;
	case StorageVersion::V1_2_0:
		recorded = static_cast<uint64_t>(SerializationVersionDeprecated::V1_2_0);
		break;
	case StorageVersion::V1_3_0:
		recorded = static_cast<uint64_t>(SerializationVersionDeprecated::V1_3_0);
		break;
	case StorageVersion::V1_4_0:
		recorded = static_cast<uint64_t>(SerializationVersionDeprecated::V1_4_0);
		break;
	default:
		break;
	}
	options[STORAGE_VERSION_OPTION] = Value::UBIGINT(recorded);
}

} // namespace duckdb
