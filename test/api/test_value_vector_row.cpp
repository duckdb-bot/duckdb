#include "catch.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"

using namespace duckdb;

TEST_CASE("A value of a vector row holds a copy of the row", "[api]") {
	const auto list_type = LogicalType::LIST(LogicalType::VARCHAR);
	const string long_string(1000, 'x');
	const auto list =
	    Value::LIST(LogicalType::VARCHAR, {Value("short"), Value(long_string), Value(LogicalType::VARCHAR)});

	Value value;
	{
		Vector source(list_type, 3);
		source.SetValue(0, Value::LIST(LogicalType::VARCHAR, {Value("other")}));
		source.SetValue(1, Value(list_type));
		source.SetValue(2, list);
		FlatVector::SetSize(source, 3);
		value = Value::FromVectorRow(source, 2);

		// a NULL row gives a NULL value, which holds no vector
		auto null_value = Value::FromVectorRow(source, 1);
		REQUIRE(null_value.IsNull());
		REQUIRE(null_value.type() == list_type);
		REQUIRE(!null_value.GetVectorRow());
	}

	// the source is gone, and the row of the value is its own
	auto row = value.GetVectorRow();
	REQUIRE(row);
	REQUIRE(row->GetType() == list_type);
	REQUIRE(row->size() == 1);
	REQUIRE(row->GetValue(0) == list);
	REQUIRE(!value.IsNull());
	REQUIRE(value == list);
	REQUIRE(value.ToString() == list.ToString());

	// the children are those of the row, and a copy of the value shares them
	auto &children = ListValue::GetChildren(value);
	REQUIRE(children.size() == 3);
	REQUIRE(children[0] == Value("short"));
	REQUIRE(children[1] == Value(long_string));
	REQUIRE(children[2].IsNull());
	Value copy(value);
	REQUIRE(copy.GetVectorRow().get() == row.get());
	REQUIRE(&ListValue::GetChildren(copy) == &children);

	// a value that was made from its children holds no vector
	REQUIRE(!list.GetVectorRow());
	REQUIRE(!Value::BIGINT(42).GetVectorRow());
}

TEST_CASE("A constant vector shares the row of a value of a vector row", "[api]") {
	const auto list_type = LogicalType::LIST(LogicalType::BIGINT);
	vector<Value> elements;
	for (idx_t i = 0; i < 5000; i++) {
		elements.push_back(Value::BIGINT(NumericCast<int64_t>(i)));
	}
	const auto list = Value::LIST(LogicalType::BIGINT, elements);
	Vector source(list_type, 1);
	source.SetValue(0, list);
	FlatVector::SetSize(source, 1);
	auto value = Value::FromVectorRow(source, 0);
	auto row = value.GetVectorRow();
	REQUIRE(row);

	// the constant reads the elements of the row in place
	Vector constant(list_type);
	ConstantVector::Reference(constant, value, count_t(3000));
	REQUIRE(constant.GetVectorType() == VectorType::CONSTANT_VECTOR);
	REQUIRE(constant.size() == 3000);
	REQUIRE(FlatVector::GetData<int64_t>(ListVector::GetChild(constant)) ==
	        FlatVector::GetData<int64_t>(ListVector::GetChild(*row)));
	REQUIRE(constant.GetValue(2999) == list);

	// the constant keeps the elements when the value is gone
	Vector outliving(list_type);
	{
		auto short_lived = Value::FromVectorRow(source, 0);
		ConstantVector::Reference(outliving, short_lived, count_t(10));
	}
	REQUIRE(outliving.GetValue(9) == list);

	// a value with another type than its row gives the constant its children
	auto aliased_type = list_type.WithAlias("numbers");
	auto aliased = value.WithType(aliased_type);
	REQUIRE(aliased.GetVectorRow().get() == row.get());
	Vector aliased_constant(aliased_type);
	ConstantVector::Reference(aliased_constant, aliased, count_t(10));
	REQUIRE(aliased_constant.GetType() == aliased_type);
	REQUIRE(FlatVector::GetData<int64_t>(ListVector::GetChild(aliased_constant)) !=
	        FlatVector::GetData<int64_t>(ListVector::GetChild(*row)));
	REQUIRE(ListValue::GetChildren(aliased_constant.GetValue(9)) == elements);
}

TEST_CASE("A value of a vector row copies the row that a selection points at", "[api]") {
	const auto struct_type =
	    LogicalType::STRUCT({{"a", LogicalType::BIGINT}, {"b", LogicalType::LIST(LogicalType::VARCHAR)}});
	vector<Value> rows;
	for (idx_t i = 0; i < 4; i++) {
		auto list = Value::LIST(LogicalType::VARCHAR, {Value("row " + to_string(i)), Value(string(100, 'y'))});
		rows.push_back(Value::STRUCT({{"a", Value::BIGINT(NumericCast<int64_t>(i))}, {"b", std::move(list)}}));
	}
	Vector source(struct_type, 4);
	for (idx_t i = 0; i < 4; i++) {
		source.SetValue(i, rows[i]);
	}
	FlatVector::SetSize(source, 4);

	// the second row of the slice is the fourth row of the vector
	SelectionVector sel(2);
	sel.set_index(0, 1);
	sel.set_index(1, 3);
	source.Slice(sel, 2);
	auto value = Value::FromVectorRow(source, 1);
	REQUIRE(value == rows[3]);
	REQUIRE(value.GetVectorRow()->GetValue(0) == rows[3]);
	auto &children = StructValue::GetChildren(value);
	REQUIRE(children.size() == 2);
	REQUIRE(children[0] == Value::BIGINT(3));
	REQUIRE(ListValue::GetChildren(children[1]).size() == 2);

	// a list that is sliced is a dictionary
	Vector lists(LogicalType::LIST(LogicalType::VARCHAR), 4);
	for (idx_t i = 0; i < 4; i++) {
		lists.SetValue(i, StructValue::GetChildren(rows[i])[1]);
	}
	FlatVector::SetSize(lists, 4);
	lists.Slice(sel, 2);
	REQUIRE(lists.GetVectorType() == VectorType::DICTIONARY_VECTOR);
	REQUIRE(Value::FromVectorRow(lists, 0) == StructValue::GetChildren(rows[1])[1]);
	REQUIRE(Value::FromVectorRow(lists, 1) == StructValue::GetChildren(rows[3])[1]);
}

#ifndef DUCKDB_NO_THREADS
TEST_CASE("Threads that ask for the children of a value of a vector row together get the same children", "[api]") {
	static constexpr idx_t ELEMENT_COUNT = 20000;
	static constexpr idx_t THREAD_COUNT = 8;
	vector<Value> elements;
	for (idx_t i = 0; i < ELEMENT_COUNT; i++) {
		elements.push_back(Value::BIGINT(NumericCast<int64_t>(i)));
	}
	Vector source(LogicalType::LIST(LogicalType::BIGINT), 1);
	source.SetValue(0, Value::LIST(LogicalType::BIGINT, elements));
	FlatVector::SetSize(source, 1);

	for (idx_t round = 0; round < 20; round++) {
		// nothing has asked for the children of a new value yet
		auto value = Value::FromVectorRow(source, 0);
		atomic<idx_t> ready(0);
		atomic<bool> start(false);
		vector<const vector<Value> *> seen(THREAD_COUNT, nullptr);
		vector<idx_t> complete(THREAD_COUNT, 0);
		vector<thread> threads;
		for (idx_t thread_idx = 0; thread_idx < THREAD_COUNT; thread_idx++) {
			threads.emplace_back([&, thread_idx]() {
				Value copy(value);
				ready++;
				while (!start) {
					std::this_thread::yield();
				}
				// the children are complete when a thread gets them
				auto &children = ListValue::GetChildren(copy);
				seen[thread_idx] = &children;
				complete[thread_idx] = children == elements;
			});
		}
		// every thread holds its copy before the first of them asks
		while (ready != THREAD_COUNT) {
			std::this_thread::yield();
		}
		start = true;
		for (auto &thread : threads) {
			thread.join();
		}
		for (idx_t thread_idx = 0; thread_idx < THREAD_COUNT; thread_idx++) {
			REQUIRE(seen[thread_idx] == seen[0]);
			REQUIRE(complete[thread_idx] == 1);
		}
	}
}
#endif
