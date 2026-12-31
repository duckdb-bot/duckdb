#include "catch.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/storage/metadata/metadata_manager.hpp"

using namespace duckdb;

// What a header frees is handed back at the end of a transaction, where an error is only logged, so the free list
// of a block is rebuilt in the memory it has and no allocation can fail there.
TEST_CASE("The free list of a metadata block is rebuilt in place", "[storage]") {
	const idx_t all_blocks = NumericLimits<idx_t>::Maximum();
	const idx_t few_blocks = (idx_t(1) << 3) | (idx_t(1) << 1);
	const idx_t spread_blocks = (idx_t(1) << 63) | (idx_t(1) << 32) | (idx_t(1) << 2) | idx_t(1);
	// the room for every block is there once the list is set, also for a block in which nothing is free
	MetadataBlock block;
	block.FreeBlocksFromInteger(0);
	REQUIRE(block.free_blocks.empty());
	REQUIRE(block.free_blocks.capacity() >= MetadataManager::METADATA_BLOCK_COUNT);

	block.FreeBlocksFromInteger(1);
	REQUIRE(block.FreeBlocksToInteger() == 1);
	auto data = block.free_blocks.data();

	block.FreeBlocksFromInteger(all_blocks);
	REQUIRE(block.free_blocks.data() == data);
	REQUIRE(block.free_blocks.size() == MetadataManager::METADATA_BLOCK_COUNT);
	REQUIRE(block.FreeBlocksToInteger() == all_blocks);
	// the lowest block is handed out first
	REQUIRE(block.free_blocks.back() == 0);

	// a partial list holds its blocks from the highest to the lowest, in the same memory
	block.FreeBlocksFromInteger(spread_blocks);
	REQUIRE(block.free_blocks == vector<uint8_t> {63, 32, 2, 0});
	REQUIRE(block.free_blocks.data() == data);

	block.FreeBlocksFromInteger(0);
	REQUIRE(block.free_blocks.empty());
	block.FreeBlocksFromInteger(1);
	REQUIRE(block.free_blocks.data() == data);

	// a block that is read with free blocks has the room as well and keeps that memory
	block.FreeBlocksFromInteger(few_blocks);
	MemoryStream stream;
	block.Write(stream);
	stream.Rewind();
	auto read_block = MetadataBlock::Read(stream);
	REQUIRE(read_block.free_blocks == vector<uint8_t> {3, 1});
	REQUIRE(read_block.free_blocks.capacity() >= MetadataManager::METADATA_BLOCK_COUNT);
	auto read_data = read_block.free_blocks.data();
	read_block.FreeBlocksFromInteger(all_blocks);
	REQUIRE(read_block.free_blocks.data() == read_data);
	REQUIRE(read_block.free_blocks.size() == MetadataManager::METADATA_BLOCK_COUNT);
}
