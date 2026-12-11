#include "duckdb/optimizer/removed_subtree_effects.hpp"

#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_window.hpp"

namespace duckdb {

RemovedSubtreeEffects::RemovedSubtreeEffects(LogicalOperator &plan) {
	CollectDefinitions(plan);
}

void RemovedSubtreeEffects::CollectDefinitions(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		materialized_ctes.emplace(op.Cast<LogicalCTE>().table_index, op);
	} else if (op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
		recursive_ctes.emplace(op.Cast<LogicalCTE>().table_index, op);
	}
	for (auto &child : op.children) {
		CollectDefinitions(*child);
	}
}

bool RemovedSubtreeEffects::DefinitionHasEffect(TableIndex cte_index) {
	auto known = definition_has_effect.find(cte_index);
	if (known != definition_has_effect.end()) {
		return known->second;
	}
	auto cte = materialized_ctes.find(cte_index);
	if (cte == materialized_ctes.end()) {
		// A reference to something not defined in this plan may have effects.
		return true;
	}
	// Materialized CTE definitions cannot reference themselves.
	const bool has_effect = HasEffect(*cte->second.get().children[0]);
	definition_has_effect.emplace(cte_index, has_effect);
	return has_effect;
}

bool RemovedSubtreeEffects::HasEffect(LogicalOperator &subtree) {
	bool is_volatile = false;
	LogicalOperatorVisitor::EnumerateExpressions(
	    subtree, [&](const unique_ptr<Expression> *expr) { is_volatile |= (*expr)->IsVolatile(); });
	if (is_volatile) {
		return true;
	}
	switch (subtree.type) {
	case LogicalOperatorType::LOGICAL_INSERT:
	case LogicalOperatorType::LOGICAL_DELETE:
	case LogicalOperatorType::LOGICAL_UPDATE:
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		return true;
	case LogicalOperatorType::LOGICAL_GET:
		if (subtree.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE) {
			return true;
		}
		break;
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		auto cte_index = subtree.Cast<LogicalCTERef>().cte_index;
		if (recursive_ctes.find(cte_index) == recursive_ctes.end() && DefinitionHasEffect(cte_index)) {
			return true;
		}
		break;
	}
	default:
		break;
	}
	for (auto &child : subtree.children) {
		if (HasEffect(*child)) {
			return true;
		}
	}
	return false;
}

namespace {

//! The expressions and operators that compute the columns of a subtree
struct ColumnProducers {
	//! The expression that computes a column of a projection, an aggregate, a window or an unnest
	column_binding_map_t<reference<const Expression>> expressions;
	//! The columns of the children that a column of a set operation or of a recursive CTE returns
	column_binding_map_t<vector<ColumnBinding>> inputs;
	//! The CTE that a CTE reference reads
	unordered_map<TableIndex, TableIndex> cte_refs;
	//! The CTEs whose definition has been collected
	unordered_set<TableIndex> definitions;

	void AddExpressions(TableIndex table_index, const vector<unique_ptr<Expression>> &list) {
		for (idx_t i = 0; i < list.size(); i++) {
			expressions.emplace(ColumnBinding(table_index, ProjectionIndex(i)), *list[i]);
		}
	}

	//! A column of `op` returns the columns of its children at the same position, payload aggregates aside
	void AddInputs(TableIndex table_index, LogicalOperator &op) {
		for (auto &child : op.children) {
			auto child_bindings = child->GetColumnBindings();
			for (idx_t i = 0; i < child_bindings.size(); i++) {
				inputs[ColumnBinding(table_index, ProjectionIndex(i))].push_back(child_bindings[i]);
			}
		}
	}

	void Collect(LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
			AddExpressions(op.Cast<LogicalProjection>().table_index, op.expressions);
			break;
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggr = op.Cast<LogicalAggregate>();
			AddExpressions(aggr.group_index, aggr.groups);
			AddExpressions(aggr.aggregate_index, aggr.expressions);
			break;
		}
		case LogicalOperatorType::LOGICAL_WINDOW:
			AddExpressions(op.Cast<LogicalWindow>().window_index, op.expressions);
			break;
		case LogicalOperatorType::LOGICAL_UNNEST:
			AddExpressions(op.Cast<LogicalUnnest>().unnest_index, op.expressions);
			break;
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			AddInputs(op.Cast<LogicalSetOperation>().table_index, op);
			break;
		case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
			// a reference to the recursion reads these columns as well
			AddInputs(op.Cast<LogicalCTE>().table_index, op);
			definitions.insert(op.Cast<LogicalCTE>().table_index);
			break;
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
			definitions.insert(op.Cast<LogicalCTE>().table_index);
			break;
		case LogicalOperatorType::LOGICAL_CTE_REF: {
			auto &cte_ref = op.Cast<LogicalCTERef>();
			cte_refs.emplace(cte_ref.table_index, cte_ref.cte_index);
			break;
		}
		default:
			break;
		}
		for (auto &child : op.children) {
			Collect(*child);
		}
	}
};

} // namespace

bool RemovedSubtreeEffects::ReadsColumnWithEffect(LogicalOperator &reader, LogicalOperator &source) {
	vector<ColumnBinding> pending;
	LogicalOperatorVisitor::EnumerateExpressions(reader, [&](unique_ptr<Expression> *expr) {
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
		    **expr, [&](const BoundColumnRefExpression &ref) { pending.push_back(ref.Binding()); });
	});
	if (pending.empty()) {
		return false;
	}
	ColumnProducers producers;
	producers.Collect(source);
	// a column has an effect when its expression is volatile or reads a column that has one
	column_binding_set_t visited;
	while (!pending.empty()) {
		auto binding = pending.back();
		pending.pop_back();
		if (!visited.insert(binding).second) {
			continue;
		}
		auto cte_ref = producers.cte_refs.find(binding.table_index);
		if (cte_ref != producers.cte_refs.end()) {
			auto cte_index = cte_ref->second;
			auto recursion = recursive_ctes.find(cte_index);
			if (recursion != recursive_ctes.end()) {
				// the working table of a recursion holds the columns of the recursive CTE, which can be above the
				// source
				if (producers.definitions.insert(cte_index).second) {
					producers.Collect(recursion->second.get());
				}
				pending.emplace_back(cte_index, binding.column_index);
				continue;
			}
			auto cte = materialized_ctes.find(cte_index);
			if (cte == materialized_ctes.end()) {
				// a reference to something that is not defined in this plan counts as an effect
				return true;
			}
			// the column of the definition that the reference returns at this position
			auto &definition = *cte->second.get().children[0];
			if (producers.definitions.insert(cte_index).second) {
				producers.Collect(definition);
			}
			auto definition_bindings = definition.GetColumnBindings();
			if (binding.column_index.GetIndex() >= definition_bindings.size()) {
				return true;
			}
			pending.push_back(definition_bindings[binding.column_index.GetIndex()]);
			continue;
		}
		auto input = producers.inputs.find(binding);
		if (input != producers.inputs.end()) {
			pending.insert(pending.end(), input->second.begin(), input->second.end());
			continue;
		}
		auto expression = producers.expressions.find(binding);
		if (expression == producers.expressions.end()) {
			continue;
		}
		if (expression->second.get().IsVolatile()) {
			return true;
		}
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
		    expression->second.get(), [&](const BoundColumnRefExpression &ref) { pending.push_back(ref.Binding()); });
	}
	return false;
}

} // namespace duckdb
