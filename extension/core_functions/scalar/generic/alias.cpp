#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function_input.hpp"
#include "core_functions/scalar/generic_functions.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"

namespace duckdb {

namespace {
struct AliasBindData final : public FunctionData {
	explicit AliasBindData(Identifier alias_p, bool fixed_p = false) : alias(std::move(alias_p)), fixed(fixed_p) {
	}

	Identifier alias;
	//! Whether the call returns the alias whatever alias the bound call has, which a plan before v2.1.0 and the key of
	//! an index do not
	bool fixed;

	//! The alias that the bound call returns
	const Identifier &GetResult(const Expression &call) const {
		return !fixed && call.HasAlias() ? call.GetAlias() : alias;
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<AliasBindData>(alias, fixed);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<AliasBindData>();
		return alias == other.alias && fixed == other.fixed;
	}
};

unique_ptr<FunctionData> AliasBind(BindScalarFunctionInput &input) {
	if (input.HasBinder() && input.GetBinder().IsBindingIndexKey()) {
		// the keys of an index are stored, so they keep the name that other versions compute for them
		return make_uniq<AliasBindData>(input.GetArguments()[0]->GetName());
	}
	// the alias written on the call, which can be empty, and else the name of the argument
	auto call_alias = input.GetCallAlias();
	if (call_alias) {
		return make_uniq<AliasBindData>(*call_alias, true);
	}
	return make_uniq<AliasBindData>(input.GetArguments()[0]->GetName(), true);
}

void AliasSerialize(Serializer &serializer, const optional_ptr<const FunctionData> data, const BoundScalarFunction &) {
	auto &bind_data = data->Cast<AliasBindData>();
	serializer.WriteProperty(100, "alias", bind_data.alias);
	if (serializer.ShouldSerialize(StorageVersion::V2_1_0)) {
		serializer.WritePropertyWithDefault(101, "fixed", bind_data.fixed, false);
	}
}

unique_ptr<FunctionData> AliasDeserialize(Deserializer &deserializer, BoundScalarFunction &) {
	auto alias = deserializer.ReadProperty<Identifier>(100, "alias");
	auto fixed = deserializer.ReadPropertyWithExplicitDefault<bool>(101, "fixed", false);
	return make_uniq<AliasBindData>(std::move(alias), fixed);
}
unique_ptr<ParsedExpression> AliasUnbind(FunctionUnbindInput &input) {
	auto &expression = input.expression;
	if (input.children.size() != 1 || (!expression.HasAlias() && !expression.BindInfo())) {
		return nullptr;
	}
	auto bind_info = expression.BindInfo();
	auto value = Value(bind_info ? bind_info->Cast<AliasBindData>().GetResult(expression) : expression.GetAlias());
	auto call = make_uniq<FunctionExpression>(expression.Function().GetDefinition()->GetQualifiedName(),
	                                          std::move(input.children));
	auto result = make_uniq<CaseExpression>();
	result->CaseChecksMutable().push_back(
	    {make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, std::move(call)),
	     ConstantExpression::FromValue(value)});
	result->ElseMutable() = ConstantExpression::FromValue(value);
	return std::move(result);
}
} // namespace

static void AliasFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &bind_data = func_expr.BindInfo()->Cast<AliasBindData>();
	Value v(bind_data.GetResult(state.expr));
	result.Reference(v, count_t(args.size()));
}

ScalarFunction AliasFun::GetFunction() {
	auto fun = ScalarFunction({}, LogicalType::VARCHAR, AliasFunction, AliasBind);
	fun.GetSignature().AddParameter("expr", LogicalType::ANY);
	fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	fun.GetProperties().SetRequiresExpressionNames(true);
	fun.SetSerializeCallback(AliasSerialize);
	fun.SetDeserializeCallback(AliasDeserialize);
	fun.SetUnbindCallback(AliasUnbind);
	return fun;
}

} // namespace duckdb
