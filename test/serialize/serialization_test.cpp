#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/logical_type_info.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/storage/data_pointer.hpp"
#include "duckdb/storage/storage_info.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"

namespace duckdb {

struct Bar {
	uint32_t b;
	void Serialize(Serializer &serializer) const {
		serializer.WriteProperty<uint32_t>(1, "b", b);
	}

	static unique_ptr<Bar> Deserialize(Deserializer &deserializer) {
		auto result = make_uniq<Bar>();
		deserializer.ReadProperty<uint32_t>(1, "b", result->b);
		return result;
	}
};

struct Foo {
	int32_t a;
	unique_ptr<Bar> bar;
	int32_t c;

	void Serialize(Serializer &serializer) const {
		serializer.WriteProperty<int32_t>(1, "a", a);
		serializer.WritePropertyWithDefault<unique_ptr<Bar>>(2, "bar", bar, unique_ptr<Bar>());
		serializer.WriteProperty<int32_t>(3, "c", c);
	}

	static unique_ptr<Foo> Deserialize(Deserializer &deserializer) {
		auto result = make_uniq<Foo>();
		deserializer.ReadProperty<int32_t>(1, "a", result->a);
		deserializer.ReadPropertyWithExplicitDefault<unique_ptr<Bar>>(2, "bar", result->bar, unique_ptr<Bar>());
		deserializer.ReadProperty<int32_t>(3, "c", result->c);
		return result;
	}
};

TEST_CASE("Test default values", "[serialization]") {
	Foo foo_in;
	foo_in.a = 42;
	foo_in.bar = make_uniq<Bar>();
	foo_in.bar->b = 43;
	foo_in.c = 44;

	Allocator allocator;
	MemoryStream stream(allocator);
	SerializationOptions options;
	options.serialize_default_values = false;
	BinarySerializer::Serialize(foo_in, stream, options);
	auto pos1 = stream.GetPosition();
	stream.Rewind();
	auto foo_out_ptr = BinaryDeserializer::Deserialize<Foo>(stream);
	auto &foo_out = *foo_out_ptr.get();

	REQUIRE(foo_in.a == foo_out.a);
	REQUIRE(foo_in.bar->b == foo_out.bar->b);
	REQUIRE(foo_in.c == foo_out.c);

	// Now try with a default value
	foo_in.bar = nullptr;

	stream.Rewind();

	options.serialize_default_values = false;
	BinarySerializer::Serialize(foo_in, stream, options);
	auto pos2 = stream.GetPosition();
	stream.Rewind();

	foo_out_ptr = BinaryDeserializer::Deserialize<Foo>(stream);
	auto &foo_out2 = *foo_out_ptr.get();

	REQUIRE(foo_in.a == foo_out2.a);
	REQUIRE(foo_out2.bar == nullptr);
	REQUIRE(foo_in.c == foo_out2.c);

	// We should not have written the default value
	REQUIRE(pos1 > pos2);
}

//------------------------------------------------------
// Test deleted properties
//------------------------------------------------------

struct Complex {
	int c1;
	string c2;
	Complex(int c1, string c2) : c1(c1), c2(c2) {
	}
	Complex() : c1(0), c2("") {
	}

	void Serialize(Serializer &serializer) const {
		serializer.WriteProperty<int>(1, "c1", c1);
		serializer.WriteProperty<string>(2, "c2", c2);
	}

	static unique_ptr<Complex> Deserialize(Deserializer &deserializer) {
		auto result = make_uniq<Complex>();
		deserializer.ReadProperty<int>(1, "c1", result->c1);
		deserializer.ReadProperty<string>(2, "c2", result->c2);
		return result;
	}
};

struct FooV1 {
	int p1;
	vector<unique_ptr<Complex>> p2;
	int p3;
	unique_ptr<Complex> p4;

	void Serialize(Serializer &serializer) const {
		serializer.WriteProperty<int>(1, "p1", p1);
		serializer.WritePropertyWithDefault<vector<unique_ptr<Complex>>>(2, "p2", p2);
		serializer.WriteProperty<int>(3, "p3", p3);
		serializer.WriteProperty<unique_ptr<Complex>>(4, "p4", p4);
	}

	static unique_ptr<FooV1> Deserialize(Deserializer &deserializer) {
		auto result = make_uniq<FooV1>();
		deserializer.ReadProperty<int>(1, "p1", result->p1);
		deserializer.ReadPropertyWithDefault<vector<unique_ptr<Complex>>>(2, "p2", result->p2);
		deserializer.ReadProperty<int>(3, "p3", result->p3);
		deserializer.ReadProperty<unique_ptr<Complex>>(4, "p4", result->p4);
		return result;
	}
};

struct FooV2 {
	int p1;
	/*vector<unique_ptr<Complex>> p2;*/ // In v2, this is deleted
	int p3;
	unique_ptr<Complex> p4;
	unique_ptr<Complex> p5; // In v2, this is added

	void Serialize(Serializer &serializer) const {
		serializer.WriteProperty<int>(1, "p1", p1);
		// This field is deleted!
		/* serializer.WriteDeletedProperty<vector<unique_ptr<Complex>>>(2, "p2"); */
		serializer.WriteProperty<int>(3, "p3", p3);
		serializer.WriteProperty<unique_ptr<Complex>>(4, "p4", p4);

		// Because this is a new field, we have to provide a default value
		// to try to preserve backwards compatibility (in best case)
		serializer.WritePropertyWithDefault<unique_ptr<Complex>>(5, "p5", p5);
	}

	static unique_ptr<FooV2> Deserialize(Deserializer &deserializer) {
		auto result = make_uniq<FooV2>();
		deserializer.ReadProperty(1, "p1", result->p1);
		deserializer.ReadDeletedProperty<vector<unique_ptr<Complex>>>(2, "p2");
		deserializer.ReadProperty(3, "p3", result->p3);
		deserializer.ReadProperty(4, "p4", result->p4);
		deserializer.ReadPropertyWithDefault<unique_ptr<Complex>>(5, "p5", result->p5);
		return result;
	}
};

TEST_CASE("Test deleted values", "[serialization]") {
	FooV1 v1_in = {1, {}, 6, make_uniq<Complex>(1, "foo")};
	v1_in.p2.push_back(make_uniq<Complex>(2, "3"));
	v1_in.p2.push_back(make_uniq<Complex>(4, "5"));

	FooV2 v2_in = {1, 3, make_uniq<Complex>(1, "foo"), nullptr};

	Allocator allocator;
	MemoryStream stream(allocator);
	SerializationOptions options;
	options.serialize_default_values = false;
	// First of, sanity check that foov1 <-> foov1 works
	BinarySerializer::Serialize(v1_in, stream, options);
	{
		stream.Rewind();
		auto v1_out_ptr = BinaryDeserializer::Deserialize<FooV1>(stream);
		auto &v1_out = *v1_out_ptr.get();
		REQUIRE(v1_in.p1 == v1_out.p1);
		REQUIRE(v1_in.p2.size() == v1_out.p2.size());
		REQUIRE(v1_in.p2[0]->c1 == v1_out.p2[0]->c1);
		REQUIRE(v1_in.p2[0]->c2 == v1_out.p2[0]->c2);
		REQUIRE(v1_in.p2[1]->c1 == v1_out.p2[1]->c1);
		REQUIRE(v1_in.p2[1]->c2 == v1_out.p2[1]->c2);
		REQUIRE(v1_in.p3 == v1_out.p3);
		REQUIRE(v1_in.p4->c1 == v1_out.p4->c1);
		REQUIRE(v1_in.p4->c2 == v1_out.p4->c2);
	}

	stream.Rewind();

	// Also check that foov2 <-> foov2 works
	options.serialize_default_values = false;
	BinarySerializer::Serialize(v2_in, stream, options);
	{
		stream.Rewind();
		auto v2_out_ptr = BinaryDeserializer::Deserialize<FooV2>(stream);
		auto &v2_out = *v2_out_ptr.get();
		REQUIRE(v2_in.p1 == v2_out.p1);
		REQUIRE(v2_in.p3 == v2_out.p3);
		REQUIRE(v2_in.p4->c1 == v2_out.p4->c1);
		REQUIRE(v2_in.p4->c2 == v2_out.p4->c2);
		REQUIRE(v2_in.p5 == v2_out.p5);
	}

	// Check that foov1 -> foov2 works (backwards compatible)
	stream.Rewind();
	options.serialize_default_values = false;
	BinarySerializer::Serialize(v1_in, stream, options);
	{
		stream.Rewind();
		auto v2_out_ptr = BinaryDeserializer::Deserialize<FooV2>(stream);
		auto &v2_out = *v2_out_ptr.get();
		REQUIRE(v1_in.p1 == v2_out.p1);
		REQUIRE(v1_in.p3 == v2_out.p3);
		REQUIRE(v1_in.p4->c1 == v2_out.p4->c1);
		REQUIRE(v1_in.p4->c2 == v2_out.p4->c2);
		REQUIRE(v2_out.p5 == nullptr);
	}

	// Check that foov2 -> foov1 works (forwards compatible)
	// This should be ok, since the property we deleted was optional (had a default value)
	stream.Rewind();
	options.serialize_default_values = false;
	BinarySerializer::Serialize(v2_in, stream, options);
	{
		stream.Rewind();
		auto v1_out_ptr = BinaryDeserializer::Deserialize<FooV1>(stream);
		auto &v1_out = *v1_out_ptr.get();
		REQUIRE(v2_in.p1 == v1_out.p1);
		REQUIRE(v2_in.p3 == v1_out.p3);
		REQUIRE(v2_in.p4->c1 == v1_out.p4->c1);
		REQUIRE(v2_in.p4->c2 == v1_out.p4->c2);
		REQUIRE(v1_out.p2.empty());
	}

	// If we change the new value in foov2 to something thats not the default, we break forwards compatibility.
	// But thats life. Tough shit.
	stream.Rewind();
	v2_in.p5 = make_uniq<Complex>(2, "foo");
	options.serialize_default_values = false;
	BinarySerializer::Serialize(v2_in, stream, options);
	{
		stream.Rewind();
		REQUIRE_THROWS(BinaryDeserializer::Deserialize<FooV1>(stream));
	}

	// However, the new value should be read correctly!
	stream.Rewind();
	options.serialize_default_values = false;
	BinarySerializer::Serialize(v2_in, stream, options);
	{
		stream.Rewind();
		auto v2_out_ptr = BinaryDeserializer::Deserialize<FooV2>(stream);
		auto &v2_out = *v2_out_ptr.get();
		REQUIRE(v2_in.p1 == v2_out.p1);
		REQUIRE(v2_in.p3 == v2_out.p3);
		REQUIRE(v2_in.p4->c1 == v2_out.p4->c1);
		REQUIRE(v2_in.p4->c2 == v2_out.p4->c2);
		REQUIRE(v2_out.p5->c1 == 2);
		REQUIRE(v2_out.p5->c2 == "foo");
	}
}

static DataPointer DeserializeDataPointer(MemoryStream &stream, const LogicalType &type) {
	BinaryDeserializer deserializer(stream);
	deserializer.Set<const LogicalType &>(type);
	deserializer.Begin();
	auto result = DataPointer::Deserialize(deserializer);
	deserializer.End();
	return result;
}

TEST_CASE("Test DataPointer byte size storage version compatibility", "[serialization]") {
	Allocator allocator;
	MemoryStream stream(allocator);
	auto type = LogicalType::INTEGER;
	DataPointer pointer(BaseStatistics::CreateUnknown(type));
	pointer.tuple_count = 42;
	pointer.block_pointer = BlockPointer(7, 11);
	pointer.compression_type = CompressionType::COMPRESSION_UNCOMPRESSED;
	pointer.byte_size = 1234;

	SerializationOptions options;
	options.storage_compatibility.storage_version = StorageVersion::V2_0_0;
	BinarySerializer::Serialize(pointer, stream, options);
	stream.Rewind();
	auto current = DeserializeDataPointer(stream, type);
	REQUIRE(current.byte_size == pointer.byte_size);

	stream.Rewind();
	options.storage_compatibility.storage_version = StorageVersion::V1_5_0;
	BinarySerializer::Serialize(pointer, stream, options);
	stream.Rewind();
	auto legacy = DeserializeDataPointer(stream, type);
	REQUIRE(!legacy.byte_size);
}

TEST_CASE("Test the empty member name STRUCT marker is only written for v2.1.0 readers", "[serialization]") {
	// readers before v2.1.0 fail on the unknown marker, and read a STRUCT with only empty member names as a TUPLE
	child_list_t<LogicalType> children;
	children.emplace_back(Identifier(string()), LogicalType::INTEGER);
	auto type = LogicalType::STRUCT(children);
	REQUIRE(type.id() == LogicalTypeId::STRUCT);
	for (auto version : {StorageVersion::V1_5_0, StorageVersion::V2_0_0, StorageVersion::V2_1_0}) {
		INFO(GetStorageVersionName(version, false));
		Allocator allocator;
		MemoryStream stream(allocator);
		SerializationOptions options;
		options.storage_compatibility.storage_version = version;
		BinarySerializer::Serialize(type, stream, options);
		stream.Rewind();
		BinaryDeserializer deserializer(stream);
		deserializer.Begin();
		auto copy = LogicalType::Deserialize(deserializer);
		deserializer.End();
		auto expected = version >= StorageVersion::V2_1_0 ? LogicalTypeId::STRUCT : LogicalTypeId::TUPLE;
		REQUIRE(copy.id() == expected);
	}
}

TEST_CASE("Constraint check mode survives serialization", "[serialization][deferred]") {
	for (auto check_mode :
	     {ConstraintCheckMode::DEFAULT, ConstraintCheckMode::IMMEDIATE, ConstraintCheckMode::DEFERRED}) {
		for (auto primary_key : {false, true}) {
			UniqueConstraint constraint(vector<Identifier> {Identifier("i")}, primary_key, check_mode);

			Allocator allocator;
			MemoryStream stream(allocator);
			SerializationOptions options;
			options.storage_compatibility = StorageCompatibility::Latest();
			BinarySerializer::Serialize(constraint, stream, options);
			stream.Rewind();
			auto restored = BinaryDeserializer::Deserialize<Constraint>(stream);
			REQUIRE(restored->Cast<UniqueConstraint>().check_mode == check_mode);
			REQUIRE(restored->ToString() == constraint.ToString());
		}
	}
}

//! How an unbound type is stored, read field by field
struct StoredUnboundTypeInfo {
	string description;

	static unique_ptr<StoredUnboundTypeInfo> Deserialize(Deserializer &deserializer) {
		auto result = make_uniq<StoredUnboundTypeInfo>();
		deserializer.ReadProperty<LogicalTypeInfoType>(100, "type");
		deserializer.ReadPropertyWithDefault<string>(101, "alias");
		deserializer.ReadDeletedProperty<vector<Value>>(102, "modifiers");
		deserializer.ReadPropertyWithDefault<unique_ptr<ExtensionTypeInfo>>(103, "extension_info");
		// the storage versions before v1.5.0 store a USER type, a name with constant modifiers
		auto name = deserializer.ReadPropertyWithDefault<string>(200, "name");
		deserializer.ReadPropertyWithDefault<string>(201, "catalog");
		deserializer.ReadPropertyWithDefault<string>(202, "schema");
		auto modifiers = deserializer.ReadPropertyWithDefault<vector<Value>>(203, "user_type_modifiers");
		// later storage versions store the type expression
		auto expr = deserializer.ReadPropertyWithDefault<unique_ptr<ParsedExpression>>(204, "expr");
		if (expr) {
			result->description = "unbound type " + expr->ToString();
		} else {
			auto modifier_list =
			    StringUtil::Join(modifiers, ", ", [](const Value &modifier) { return modifier.ToString(); });
			result->description = "USER type " + name + "(" + modifier_list + ")";
		}
		return result;
	}
};

//! How a type is stored, read field by field
struct StoredType {
	string description;

	static StoredType Deserialize(Deserializer &deserializer) {
		StoredType result;
		auto id = deserializer.ReadProperty<LogicalTypeId>(100, "id");
		if (id == LogicalTypeId::UNBOUND) {
			auto type_info = deserializer.ReadPropertyWithDefault<unique_ptr<StoredUnboundTypeInfo>>(101, "type_info");
			result.description = type_info ? type_info->description : "unbound type without a type info";
		} else {
			auto type_info = deserializer.ReadPropertyWithDefault<unique_ptr<LogicalTypeInfo>>(101, "type_info");
			result.description = "bound type " + LogicalType(id, std::move(type_info)).ToString();
		}
		return result;
	}
};

//! The options of a serializer for a storage version, with the option that only the checkpoint writer sets
static SerializationOptions StoredTypeOptions(StorageVersion version, bool at_checkpoint) {
	SerializationOptions options;
	options.storage_compatibility.storage_version = version;
	if (at_checkpoint) {
		options.serialize_unbound_cast_targets = true;
	}
	return options;
}

//! Writes a type and describes how it is stored
static string WriteLogicalType(const LogicalType &type, StorageVersion version, bool at_checkpoint) {
	Allocator allocator;
	MemoryStream stream(allocator);
	BinarySerializer::Serialize(type, stream, StoredTypeOptions(version, at_checkpoint));
	stream.Rewind();
	BinaryDeserializer deserializer(stream);
	deserializer.Begin();
	auto stored_type = StoredType::Deserialize(deserializer);
	deserializer.End();
	return stored_type.description;
}

//! Writes a cast and describes how its target is stored
static string WriteCastTarget(const ParsedExpression &cast, StorageVersion version, bool at_checkpoint) {
	Allocator allocator;
	MemoryStream stream(allocator);
	BinarySerializer::Serialize(cast, stream, StoredTypeOptions(version, at_checkpoint));
	// however the target is stored, the cast reads back as it was
	stream.Rewind();
	auto restored = BinaryDeserializer::Deserialize<ParsedExpression>(stream);
	REQUIRE(restored->ToString() == cast.ToString());

	stream.Rewind();
	BinaryDeserializer deserializer(stream);
	deserializer.Begin();
	deserializer.ReadProperty<ExpressionClass>(100, "class");
	deserializer.ReadProperty<ExpressionType>(101, "type");
	deserializer.ReadPropertyWithDefault<Identifier>(102, "alias");
	deserializer.ReadPropertyWithExplicitDefault<optional_idx>(103, "query_location", optional_idx());
	deserializer.ReadPropertyWithExplicitDefault<uint32_t>(104, "query_location_length", 0);
	deserializer.ReadPropertyWithDefault<unique_ptr<ParsedExpression>>(200, "child");
	// the storage versions before v2.0.0 store the target as a type
	auto cast_type = deserializer.ReadPropertyWithExplicitDefault<StoredType>(201, "cast_type", StoredType());
	deserializer.ReadPropertyWithDefault<bool>(202, "try_cast");
	// later storage versions store it as a type expression
	auto type_expr = deserializer.ReadPropertyWithDefault<unique_ptr<ParsedExpression>>(203, "type_expr");
	deserializer.End();
	if (type_expr) {
		// the type expression is stored instead of the type
		REQUIRE(cast_type.description.empty());
		return "type expression " + type_expr->ToString();
	}
	return cast_type.description;
}

TEST_CASE("Test the target of a cast to a wide DECIMAL written at a checkpoint", "[serialization]") {
	auto parser = Parser::GetBuiltinParser();
	auto plain = parser.ParseExpressionList("CAST(x AS DECIMAL(50, 4)), TRY_CAST(x AS DECIMAL(39, 0))");
	auto nested = parser.ParseExpressionList("CAST(x AS DECIMAL(50, 4)[]), CAST(x AS STRUCT(d DECIMAL(50, 4)))");
	auto narrow = parser.ParseExpressionList("CAST(x AS DECIMAL(38, 4)), CAST(x AS DECIMAL(18, 3)[])");
	const bool at_checkpoint = true;

	// from v1.5.0 on the unbound target is stored as its type expression
	auto version = StorageVersion::V1_5_0;
	REQUIRE(WriteCastTarget(*plain[0], version, at_checkpoint) == "unbound type DECIMAL(50, 4)");
	REQUIRE(WriteCastTarget(*plain[1], version, at_checkpoint) == "unbound type DECIMAL(39, 0)");
	REQUIRE(WriteCastTarget(*nested[0], version, at_checkpoint) == "unbound type DECIMAL(50, 4)[]");
	REQUIRE(WriteCastTarget(*nested[1], version, at_checkpoint) == "unbound type STRUCT(d DECIMAL(50, 4))");
	REQUIRE(WriteCastTarget(*narrow[0], version, at_checkpoint) == "bound type DECIMAL(38,4)");
	REQUIRE(WriteCastTarget(*narrow[1], version, at_checkpoint) == "bound type DECIMAL(18,3)[]");

	for (auto legacy_version : {StorageVersion::V1_0_0, StorageVersion::V1_4_0}) {
		INFO(GetStorageVersionName(legacy_version, false));
		// before v1.5.0 an unbound type is stored as a USER type
		REQUIRE(WriteCastTarget(*plain[0], legacy_version, at_checkpoint) == "USER type DECIMAL(50, 4)");
		REQUIRE(WriteCastTarget(*plain[1], legacy_version, at_checkpoint) == "USER type DECIMAL(39, 0)");
		// a USER type holds constants only, so a nested type is written bound
		REQUIRE(WriteCastTarget(*nested[0], legacy_version, at_checkpoint) == "bound type DECIMAL(50,4)[]");
		REQUIRE(WriteCastTarget(*nested[1], legacy_version, at_checkpoint) == "bound type STRUCT(d DECIMAL(50,4))");
		REQUIRE(WriteCastTarget(*narrow[0], legacy_version, at_checkpoint) == "bound type DECIMAL(38,4)");
		REQUIRE(WriteCastTarget(*narrow[1], legacy_version, at_checkpoint) == "bound type DECIMAL(18,3)[]");
		// the cast hands the wide type over unbound
		auto wide_type = LogicalType::UNBOUND(plain[0]->Cast<CastExpression>().TargetType().Copy());
		REQUIRE(WriteLogicalType(wide_type, legacy_version, at_checkpoint) == "USER type DECIMAL(50, 4)");
		// an unbound type that these storage versions hold is default bound
		auto narrow_type = LogicalType::UNBOUND(narrow[0]->Cast<CastExpression>().TargetType().Copy());
		REQUIRE(WriteLogicalType(narrow_type, legacy_version, at_checkpoint) == "bound type DECIMAL(38,4)");
	}

	for (auto type_expression_version : {StorageVersion::V2_0_0, StorageVersion::LATEST}) {
		INFO(GetStorageVersionName(type_expression_version, false));
		REQUIRE(WriteCastTarget(*plain[0], type_expression_version, at_checkpoint) == "type expression DECIMAL(50, 4)");
		REQUIRE(WriteCastTarget(*nested[0], type_expression_version, at_checkpoint) ==
		        "type expression DECIMAL(50, 4)[]");
	}
}

TEST_CASE("Test the target of a cast to a wide DECIMAL written outside of a checkpoint", "[serialization]") {
	auto parser = Parser::GetBuiltinParser();
	auto plain = parser.ParseExpressionList("CAST(x AS DECIMAL(50, 4)), TRY_CAST(x AS DECIMAL(39, 0))");
	auto nested = parser.ParseExpressionList("CAST(x AS DECIMAL(50, 4)[]), CAST(x AS STRUCT(d DECIMAL(50, 4)))");
	const bool at_checkpoint = false;

	// the write ahead log and every other serializer default bind the target
	for (auto version : {StorageVersion::V1_0_0, StorageVersion::V1_4_0, StorageVersion::V1_5_0}) {
		INFO(GetStorageVersionName(version, false));
		REQUIRE(WriteCastTarget(*plain[0], version, at_checkpoint) == "bound type DECIMAL(50,4)");
		REQUIRE(WriteCastTarget(*plain[1], version, at_checkpoint) == "bound type DECIMAL(39,0)");
		REQUIRE(WriteCastTarget(*nested[0], version, at_checkpoint) == "bound type DECIMAL(50,4)[]");
		REQUIRE(WriteCastTarget(*nested[1], version, at_checkpoint) == "bound type STRUCT(d DECIMAL(50,4))");
	}

	// and so is an unbound type before v1.5.0
	auto unbound_type = LogicalType::UNBOUND(plain[0]->Cast<CastExpression>().TargetType().Copy());
	for (auto legacy_version : {StorageVersion::V1_0_0, StorageVersion::V1_4_0}) {
		INFO(GetStorageVersionName(legacy_version, false));
		REQUIRE(WriteLogicalType(unbound_type, legacy_version, at_checkpoint) == "bound type DECIMAL(50,4)");
	}

	for (auto type_expression_version : {StorageVersion::V2_0_0, StorageVersion::LATEST}) {
		INFO(GetStorageVersionName(type_expression_version, false));
		REQUIRE(WriteCastTarget(*plain[0], type_expression_version, at_checkpoint) == "type expression DECIMAL(50, 4)");
		REQUIRE(WriteCastTarget(*nested[0], type_expression_version, at_checkpoint) ==
		        "type expression DECIMAL(50, 4)[]");
	}
}

TEST_CASE("Test window expression type survives serialization", "[serialization]") {
	auto parser = Parser::GetBuiltinParser();
	auto expressions = parser.ParseExpressionList(
	    "row_number() OVER (), lag(x, 1) OVER (ORDER BY x), sum(x) OVER (PARTITION BY y), first_value(x) OVER ()");
	for (auto version : {StorageVersion::V1_5_0, StorageVersion::V2_0_0}) {
		for (auto &expr : expressions) {
			INFO(expr->ToString());
			Allocator allocator;
			MemoryStream stream(allocator);
			SerializationOptions options;
			options.storage_compatibility.storage_version = version;
			BinarySerializer::Serialize(*expr, stream, options);
			stream.Rewind();
			auto copy = BinaryDeserializer::Deserialize<ParsedExpression>(stream);
			REQUIRE(copy->GetExpressionType() == expr->GetExpressionType());
		}
	}
}

TEST_CASE("Test KeyValueSecret deserialization validates redact_keys", "[serialization]") {
	for (bool valid : {true, false}) {
		Allocator allocator;
		MemoryStream stream(allocator);
		BinarySerializer serializer(stream);
		serializer.Begin();
		auto map_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::ANY);
		serializer.WriteProperty(201, "secret_map", Value::MAP(ListType::GetChildType(map_type), vector<Value>()));
		auto redact_keys = valid ? Value::LIST(LogicalType::VARCHAR, vector<Value>()) : Value::INTEGER(42);
		serializer.WriteProperty(202, "redact_keys", redact_keys);
		serializer.End();
		stream.Rewind();

		BinaryDeserializer deserializer(stream);
		deserializer.Begin();
		BaseSecret base({"s3://"}, Identifier("s3"), Identifier("config"), Identifier("name"));
		if (valid) {
			REQUIRE_NOTHROW(KeyValueSecret::Deserialize<KeyValueSecret>(deserializer, base));
		} else {
			REQUIRE_THROWS_WITH(KeyValueSecret::Deserialize<KeyValueSecret>(deserializer, base),
			                    Catch::Contains("Secret redact_keys must be a non-NULL list"));
		}
	}
}

TEST_CASE("Test refresh metadata redaction with legacy redaction lists", "[serialization][secrets]") {
	DuckDB db(nullptr);
	KeyValueSecret secret({"s3://"}, "s3", "config", "legacy_refresh");
	secret.redact_keys = {"secret", "session_token"};
	secret.secret_map["key_id"] = "visible-key";
	auto refresh_info = Value::STRUCT({{"secret", "dummy-secret"}, {"session_token", "dummy-session-token"}});
	secret.secret_map["REFRESH_INFO"] = refresh_info;

	auto check_redaction = [&](const KeyValueSecret &value) {
		auto redacted = value.ToString();
		REQUIRE(StringUtil::Contains(redacted, "REFRESH_INFO=redacted"));
		REQUIRE(StringUtil::Contains(redacted, "key_id=visible-key"));
		REQUIRE_FALSE(StringUtil::Contains(redacted, "dummy-secret"));
		REQUIRE_FALSE(StringUtil::Contains(redacted, "dummy-session-token"));
		auto unredacted = value.ToString(SecretDisplayType::UNREDACTED);
		REQUIRE(StringUtil::Contains(unredacted, refresh_info.ToString()));
		REQUIRE(Value::NotDistinctFrom(value.TryGetValue("refresh_info"), refresh_info));
	};
	check_redaction(secret);

	Allocator allocator;
	MemoryStream stream(allocator);
	BinarySerializer::Serialize(secret, stream);
	stream.Rewind();
	BinaryDeserializer deserializer(stream);
	deserializer.Begin();
	auto restored = SecretManager::Get(*db.instance).DeserializeSecret(deserializer);
	deserializer.End();
	check_redaction(restored->Cast<KeyValueSecret>());
}

} // namespace duckdb
