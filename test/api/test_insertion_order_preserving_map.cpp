#include "catch.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/common/insertion_order_preserving_map.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

TEST_CASE("Test Insertion Order Preserving Map: duplicate insert", "[api][.]") {
	InsertionOrderPreservingMap<int> map;

	map.insert("a", 1);
	map.insert("b", 2);
	map.insert("c", 3);
	map.insert("b", 4);

	auto it = map.find(string("c"));
	map.erase(it);

	int count = 0;
	for (auto it = map.begin(); it != map.end(); it++) {
		count++;
	}
	REQUIRE(count == 2);
}

TEST_CASE("Test Insertion Order Preserving Map: double erase", "[api][.]") {
	InsertionOrderPreservingMap<idx_t> map;
	map.insert("a", 1);
	map.insert("b", 2);
	map.insert("c", 3);
	map.insert("b", 4);
	map.erase(map.find("c"));

	int count = 0;
	for (auto it = map.begin(); it != map.end(); it++) {
		count++;
	}

	REQUIRE(count == 2);

	map.insert("a", 1);
	map.insert("b", 2);
	map.insert("c", 3);
	map.insert("b", 4);
	map.erase(map.find("c"));
	map.erase(map.find("b"));

	count = 0;
	for (auto it = map.begin(); it != map.end(); it++) {
		count++;
	}

	REQUIRE(count == 1);
	REQUIRE(map.find("b") == map.end());
}

TEST_CASE("Test Insertion Order Preserving Map: insert in front", "[api][.]") {
	InsertionOrderPreservingMap<int32_t> map;

	map.insert_front("b", 2);
	map.insert("c", 3);
	map.insert_front("a", 1);
	// an existing key keeps its value and its place
	map.insert_front("C", 4);

	REQUIRE(map.size() == 3);
	REQUIRE(map.Keys() == vector<string> {"a", "b", "c"});
	REQUIRE(map.at("a") == 1);
	REQUIRE(map.at("b") == 2);
	REQUIRE(map.at("c") == 3);
	REQUIRE(map.find("b")->second == 2);
	REQUIRE(map.begin()->first == "a");

	map.erase(map.find("a"));
	REQUIRE(map.Keys() == vector<string> {"b", "c"});
	REQUIRE(map.at("c") == 3);

	map.insert_front("d", 5);
	map.erase(map.find("c"));
	REQUIRE(map.Keys() == vector<string> {"d", "b"});
	REQUIRE(map.at("b") == 2);
	REQUIRE(map.find("c") == map.end());

	auto copy = map;
	REQUIRE(copy == map);
	copy.insert_front("e", 6);
	REQUIRE(copy != map);

	// an entry between two others
	copy.erase(copy.find("d"));
	REQUIRE(copy.Keys() == vector<string> {"e", "b"});
	REQUIRE(copy.at("e") == 6);
	REQUIRE(copy.at("b") == 2);
	REQUIRE(copy.find("d") == copy.end());
}
