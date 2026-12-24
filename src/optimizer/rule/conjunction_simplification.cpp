
#include "duckdb/optimizer/rule/conjunction_simplification.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

namespace duckdb {

ConjunctionSimplificationRule::ConjunctionSimplificationRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// match on a ComparisonExpression that has a ConstantExpression as a check
	auto op = make_uniq<ConjunctionExpressionMatcher>();
	op->matchers.push_back(make_uniq<FoldableConstantMatcher>());
	op->policy = SetMatcher::Policy::SOME;
	root = std::move(op);
}

unique_ptr<Expression> ConjunctionSimplificationRule::RemoveExpression(BoundConjunctionExpression &conj,
                                                                       const Expression &expr) {
	for (idx_t i = 0; i < conj.GetChildren().size(); i++) {
		if (conj.GetChildren()[i].get() == &expr) {
			// erase the expression
			conj.GetChildrenMutable().erase_at(i);
			break;
		}
	}
	if (conj.GetChildren().size() == 1) {
		// one expression remaining: simply return that expression and erase the conjunction
		return std::move(conj.GetChildrenMutable()[0]);
	}
	return nullptr;
}

//! Whether a volatile child stands in front of the constant, whose evaluation replacing the conjunction would drop
static bool HasVolatileChildBefore(const BoundConjunctionExpression &conj, const Expression &constant_expr) {
	for (auto &child : conj.GetChildren()) {
		if (child.get() == &constant_expr) {
			break;
		}
		if (child->IsVolatile()) {
			return true;
		}
	}
	return false;
}

//! Replacing a conjunction with a constant drops its other children, which must then not be volatile, nor able to throw
//! inside TRY, as TRY would then return a value instead of NULL
static bool CanReplaceWithConstant(const BoundConjunctionExpression &conjunction, bool in_try) {
	for (auto &child : conjunction.GetChildren()) {
		if (child->IsVolatile() || (in_try && child->CanThrow())) {
			return false;
		}
	}
	return true;
}

unique_ptr<Expression> ConjunctionSimplificationRule::Apply(LogicalOperator &op,
                                                            vector<reference<Expression>> &bindings, bool &changes_made,
                                                            bool is_root) {
	auto &conjunction = bindings[0].get().Cast<BoundConjunctionExpression>();
	auto &constant_expr = bindings[1].get();
	// the constant_expr is a scalar expression that we have to fold
	// use an ExpressionExecutor to execute the expression
	D_ASSERT(constant_expr.IsFoldable());
	Value constant_value;
	if (!ExpressionExecutor::TryEvaluateScalar(GetContext(), constant_expr, constant_value)) {
		return nullptr;
	}
	constant_value = constant_value.CastAs(GetContext(), LogicalType::BOOLEAN);
	if (constant_value.IsNull()) {
		// FALSE and NULL have the same effect in filters and joins
		if (conjunction.GetExpressionType() != ExpressionType::CONJUNCTION_OR || !is_root ||
		    (op.type != LogicalOperatorType::LOGICAL_FILTER && op.type != LogicalOperatorType::LOGICAL_ANY_JOIN)) {
			return nullptr;
		}
		// Continue until every NULL is removed
		changes_made = true;
		return RemoveExpression(conjunction, constant_expr);
	}
	if (conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		if (!BooleanValue::Get(constant_value)) {
			if (HasVolatileChildBefore(conjunction, constant_expr)) {
				return nullptr;
			}
			// FALSE in AND, result of expression is false
			if (!CanReplaceWithConstant(conjunction, rewriter.InTry())) {
				return nullptr;
			}
			return make_uniq<BoundConstantExpression>(Value::BOOLEAN(false));
		} else {
			// TRUE in AND, remove the expression from the set
			return RemoveExpression(conjunction, constant_expr);
		}
	} else {
		D_ASSERT(conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_OR);
		if (!BooleanValue::Get(constant_value)) {
			// FALSE in OR, remove the expression from the set
			return RemoveExpression(conjunction, constant_expr);
		} else {
			if (HasVolatileChildBefore(conjunction, constant_expr)) {
				return nullptr;
			}
			// TRUE in OR, result of expression is true
			if (!CanReplaceWithConstant(conjunction, rewriter.InTry())) {
				return nullptr;
			}
			return make_uniq<BoundConstantExpression>(Value::BOOLEAN(true));
		}
	}
}

} // namespace duckdb
