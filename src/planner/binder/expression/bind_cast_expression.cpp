#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {

BindResult ExpressionBinder::BindExpression(const CastExpression &expr, idx_t depth) {
	// first try to bind the child of the cast expression
	auto result = Bind(expr.Child(), depth);
	if (result.HasError()) {
		return result;
	}
	// FIXME: We can also implement 'hello'::schema.custom_type; and pass by the schema down here.
	// Right now just considering its DEFAULT_SCHEMA always
	auto target_type = binder.BindLogicalType(expr.TargetType());
	// the children have been successfully resolved
	auto child = std::move(result.expression);
	auto &child_type = child->GetReturnType();
	// an index key is built without the renaming, so that the keys of a stored index and new keys agree
	const bool renames_members = !binder.IsBindingIndexKey();
	if (renames_members && child_type == target_type && !child_type.EqualsIncludingMemberSpelling(target_type)) {
		// the cast renames a member that is spelled in another case, AddCastToType adds no cast between equal types
		GetCastFunctionInput get_input(context);
		get_input.query_location = child->GetQueryLocation();
		get_input.renames_member_spelling = true;
		auto bound_cast = CastFunctionSet::Get(context).GetCastFunction(child_type, target_type, get_input);
		return BindResult(
		    BoundCastExpression::Create(std::move(child), target_type, std::move(bound_cast), expr.IsTryCast()));
	}
	if (expr.IsTryCast()) {
		if (ExpressionBinder::GetExpressionReturnType(*child) == target_type) {
			// no cast required: type matches
			return BindResult(std::move(child));
		}
		child = BoundCastExpression::AddCastToType(context, std::move(child), target_type, true);
	} else {
		// otherwise add a cast to the target type
		child = BoundCastExpression::AddCastToType(context, std::move(child), target_type);
	}
	return BindResult(std::move(child));
}
} // namespace duckdb
