#include "duckdb/function/table_function_input.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/multi_file/base_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_column_mapper.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/multi_file/multi_file_states.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/function/table_function_input.hpp"

using namespace duckdb;

namespace {
class MappingTestReader : public BaseFileReader {
public:
	MappingTestReader() : BaseFileReader(OpenFileInfo("mapping-test")) {
	}
	bool TryInitializeScan(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &) override {
		throw InternalException("Mapping test does not scan");
	}
	AsyncResult Scan(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &, DataChunk &) override {
		throw InternalException("Mapping test does not scan");
	}
	string GetReaderType() const override {
		return "mapping test";
	}
};

MultiFileColumnDefinition Field(const string &name, const LogicalType &type, int32_t id) {
	MultiFileColumnDefinition result(name, type);
	result.identifier = Value::INTEGER(id);
	return result;
}
} // namespace

TEST_CASE("Field-id mapping requires a match or an explicit default", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto reader = make_shared_ptr<MappingTestReader>();
	MultiFileReaderData reader_data(reader);
	MultiFileReader multi_file_reader;
	SimpleMultiFileList files({OpenFileInfo("mapping-test")});
	vector<MultiFileColumnDefinition> columns;
	columns.push_back(Field("required_field", LogicalType::INTEGER, 42));
	vector<ColumnIndex> indexes {ColumnIndex(0)};
	virtual_column_map_t virtual_columns;
	MultiFileColumnMapper mapper(*con.context, multi_file_reader, reader_data, columns, indexes, nullptr, files,
	                             virtual_columns);

	SECTION("Missing field without a default raises a recoverable error") {
		REQUIRE_THROWS_WITH(
		    mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID),
		    Catch::Contains("(field id 42) is missing from the file schema and has no default expression"));
	}
	SECTION("Matching field does not need a default") {
		reader->columns.push_back(Field("file_field", LogicalType::INTEGER, 42));
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader->column_ids.size() == 1);
	}
	SECTION("Explicit NULL and non-NULL defaults are accepted") {
		auto value = GENERATE(Value(LogicalType::INTEGER), Value::INTEGER(7));
		columns[0].default_expression = ConstantExpression::FromValue(value);
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(ValueOperations::NotDistinctFrom(reader_data.expressions[0]->Cast<BoundConstantExpression>().GetValue(),
		                                         value));
	}
	SECTION("Missing MAP key without a default raises a recoverable error") {
		auto map_type = LogicalType::MAP(LogicalType::INTEGER, LogicalType::INTEGER);
		columns[0] = Field("m", map_type, 1);
		columns[0].children.push_back(Field("key", LogicalType::INTEGER, 42));
		columns[0].children.push_back(Field("value", LogicalType::INTEGER, 43));
		auto local_map = Field("m", map_type, 1);
		MultiFileColumnDefinition key_value("key_value", ListType::GetChildType(map_type));
		key_value.children.push_back(Field("key", LogicalType::INTEGER, 99));
		key_value.children.push_back(Field("value", LogicalType::INTEGER, 43));
		local_map.children.push_back(key_value);
		reader->columns.push_back(local_map);
		REQUIRE_THROWS_WITH(
		    mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID),
		    Catch::Contains("(field id 42) is missing from the file schema and has no default expression"));
	}
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
}

TEST_CASE("A file column that equals its result column is mapped without remap_struct", "[multifile]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	con.BeginTransaction();
	auto reader = make_shared_ptr<MappingTestReader>();
	MultiFileReaderData reader_data(reader);
	MultiFileReader multi_file_reader;
	SimpleMultiFileList files({OpenFileInfo("mapping-test")});
	vector<MultiFileColumnDefinition> columns;
	vector<ColumnIndex> indexes {ColumnIndex(0)};
	virtual_column_map_t virtual_columns;
	MultiFileColumnMapper mapper(*con.context, multi_file_reader, reader_data, columns, indexes, nullptr, files,
	                             virtual_columns);

	auto element_type = LogicalType::STRUCT({{"x", LogicalType::BIGINT}, {"y", LogicalType::VARCHAR}});
	auto list_type = LogicalType::LIST(element_type);
	auto map_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::BIGINT);
	auto inner_type = LogicalType::STRUCT({{"l", list_type}, {"m", map_type}});
	auto struct_type = LogicalType::STRUCT({{"a", LogicalType::BIGINT}, {"inner", inner_type}});

	SECTION("A struct that holds a list and a map is referenced directly") {
		// a result column describes the fields of its structs only, a file column every nested child
		columns.push_back(MultiFileColumnDefinition::CreateFromNameAndType(Identifier("s"), struct_type));
		reader->columns.push_back(MultiFileColumnDefinition::CreateNested(Identifier("s"), struct_type));
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_NAME) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(reader_data.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_REF);
		REQUIRE(reader_data.expressions[0]->GetReturnType() == struct_type);
	}
	SECTION("A field name in another case is remapped") {
		// equal types can differ in the case of a field name
		auto result_field_type = LogicalType::STRUCT({{"c", LogicalType::BIGINT}});
		auto file_field_type = LogicalType::STRUCT({{"C", LogicalType::BIGINT}});
		auto result_type = LogicalType::STRUCT({{"l", list_type}, {"b", result_field_type}});
		auto file_type = LogicalType::STRUCT({{"l", list_type}, {"b", file_field_type}});
		columns.push_back(MultiFileColumnDefinition::CreateFromNameAndType(Identifier("s"), result_type));
		reader->columns.push_back(MultiFileColumnDefinition::CreateNested(Identifier("s"), file_type));
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_NAME) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(reader_data.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
		REQUIRE(reader_data.expressions[0]->Cast<BoundFunctionExpression>().Function().GetName() == "remap_struct");
		auto &mapped_field_type = StructType::GetChildType(reader_data.expressions[0]->GetReturnType(), 1);
		REQUIRE(StructType::GetChildName(mapped_field_type, 0).GetIdentifierName() == "c");
	}
	SECTION("Fields in another order are remapped") {
		auto swapped_type = LogicalType::STRUCT({{"inner", inner_type}, {"a", LogicalType::BIGINT}});
		columns.push_back(MultiFileColumnDefinition::CreateFromNameAndType(Identifier("s"), struct_type));
		reader->columns.push_back(MultiFileColumnDefinition::CreateNested(Identifier("s"), swapped_type));
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_NAME) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(reader_data.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
		REQUIRE(reader_data.expressions[0]->Cast<BoundFunctionExpression>().Function().GetName() == "remap_struct");
		REQUIRE(reader_data.expressions[0]->GetReturnType() == struct_type);
	}
	SECTION("Fields of one type whose field ids are swapped are remapped") {
		auto pair_type = LogicalType::STRUCT({{"a", LogicalType::BIGINT}, {"b", LogicalType::BIGINT}});
		auto global_column = Field("s", pair_type, 1);
		global_column.children.push_back(Field("a", LogicalType::BIGINT, 2));
		global_column.children.push_back(Field("b", LogicalType::BIGINT, 3));
		auto local_column = Field("s", pair_type, 1);
		local_column.children.push_back(Field("a", LogicalType::BIGINT, 3));
		local_column.children.push_back(Field("b", LogicalType::BIGINT, 2));
		columns.push_back(global_column);
		reader->columns.push_back(local_column);
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(reader_data.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
		REQUIRE(reader_data.expressions[0]->Cast<BoundFunctionExpression>().Function().GetName() == "remap_struct");
	}
	SECTION("A map with described keys and values is remapped") {
		auto global_column = Field("m", map_type, 1);
		global_column.children.push_back(Field("key", LogicalType::VARCHAR, 2));
		global_column.children.push_back(Field("value", LogicalType::BIGINT, 3));
		MultiFileColumnDefinition key_value("key_value", ListType::GetChildType(map_type));
		key_value.children.push_back(Field("key", LogicalType::VARCHAR, 2));
		key_value.children.push_back(Field("value", LogicalType::BIGINT, 3));
		auto local_column = Field("m", map_type, 1);
		local_column.children.push_back(key_value);
		columns.push_back(global_column);
		reader->columns.push_back(local_column);
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(reader_data.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
		REQUIRE(reader_data.expressions[0]->Cast<BoundFunctionExpression>().Function().GetName() == "remap_struct");
	}
	SECTION("A struct whose list has no field id for its element is referenced directly") {
		auto id_list_type = LogicalType::LIST(LogicalType::BIGINT);
		auto id_struct_type = LogicalType::STRUCT({{"a", LogicalType::BIGINT}, {"l", id_list_type}});
		auto global_column = Field("s", id_struct_type, 1);
		global_column.children.push_back(Field("a", LogicalType::BIGINT, 2));
		global_column.children.push_back(Field("l", id_list_type, 3));
		auto local_list = Field("l", id_list_type, 3);
		local_list.children.push_back(Field("element", LogicalType::BIGINT, 4));
		auto local_column = Field("s", id_struct_type, 1);
		local_column.children.push_back(Field("a", LogicalType::BIGINT, 2));
		local_column.children.push_back(local_list);
		columns.push_back(global_column);
		reader->columns.push_back(local_column);
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(reader_data.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_REF);
	}
	SECTION("A filter on a list, a map or a variant reaches the reader without an expression") {
		// a file describes the element of a list, the entries of a map and the parts of a variant
		auto column_type =
		    GENERATE(LogicalType::LIST(LogicalType::BIGINT),
		             LogicalType::MAP(LogicalType::VARCHAR, LogicalType::BIGINT), LogicalType::VARIANT());
		auto file_column = MultiFileColumnDefinition::CreateNested(Identifier("c"), column_type);
		if (column_type.id() == LogicalTypeId::VARIANT) {
			file_column.children.emplace_back("metadata", LogicalType::BLOB);
			file_column.children.emplace_back("value", LogicalType::BLOB);
		}
		columns.push_back(MultiFileColumnDefinition::CreateFromNameAndType(Identifier("c"), column_type));
		reader->columns.push_back(file_column);
		// a comparison of the column with itself is a filter that the mapper can hand on but not convert
		TableFilterSet filters;
		auto comparison = BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
		                                                    make_uniq<BoundReferenceExpression>(column_type, 0ULL),
		                                                    make_uniq<BoundReferenceExpression>(column_type, 0ULL));
		filters.SetFilterByColumnIndex(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(comparison)));
		MultiFileColumnMapper filter_mapper(*con.context, multi_file_reader, reader_data, columns, indexes, &filters,
		                                    files, virtual_columns);
		REQUIRE(filter_mapper.CreateMapping(MultiFileColumnMappingMode::BY_NAME) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(reader_data.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_REF);
		REQUIRE(reader->filters);
		REQUIRE(reader->filters->HasFilter(ProjectionIndex(0)));
		REQUIRE(reader->expression_map.empty());
	}
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
}
