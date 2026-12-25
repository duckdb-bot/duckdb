#include "duckdb/function/scalar_function_input.hpp"
#include "duckdb/function/scalar/generic_functions.hpp"

#include "duckdb/common/type_visitor.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"

namespace duckdb {

namespace {

void PivotKeyFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	throw InternalException("The pivot key function cannot be executed directly");
}

//! Whether the values of a type and their texts are not one to one
bool TextDiffersFromValue(const LogicalType &type) {
	return TypeVisitor::Contains(type, [](const LogicalType &child_type) {
		switch (child_type.id()) {
		case LogicalTypeId::UNION:
		case LogicalTypeId::VARIANT:
		case LogicalTypeId::GEOMETRY:
		case LogicalTypeId::GEOGRAPHY:
			// different values can have the same text, as two members of a union or two empty points
			return true;
		case LogicalTypeId::INTERVAL:
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE:
			// values that are equal can have different texts, as a month and thirty days or the two zeros
			return true;
		default:
			return false;
		}
	});
}

unique_ptr<Expression> BindPivotKeyFunction(FunctionBindExpressionInput &input) {
	auto &type = input.children[0]->GetReturnType();
	if (type.id() == LogicalTypeId::UNKNOWN) {
		// a parameter that has no type yet
		throw ParameterNotResolvedException();
	}
	if (!TextDiffersFromValue(type)) {
		return std::move(input.children[0]);
	}
	// PIVOT matches a value by its text, so the rows of a value are the rows with that text
	return BoundCastExpression::AddCastToType(input.context, std::move(input.children[0]), LogicalType::VARCHAR);
}

} // namespace

ScalarFunction PivotKeyFun::GetFunction() {
	auto fun = ScalarFunction({}, LogicalType::ANY, PivotKeyFunction);
	fun.GetSignature().AddParameter("arg", LogicalType::ANY);
	fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	fun.SetBindExpressionCallback(BindPivotKeyFunction);
	return fun;
}

} // namespace duckdb
