#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/execution/operator/persistent/physical_update.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_join.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/catalog/duck_catalog.hpp"

namespace duckdb {

//! Whether a row of the updated table can reach the update more than once
static bool SourceCanRepeatRows(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_GET:
		return false;
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return SourceCanRepeatRows(*op.children[0]);
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
		// these joins return every row of one side at most once
		switch (op.Cast<LogicalJoin>().join_type) {
		case JoinType::SEMI:
		case JoinType::ANTI:
		case JoinType::MARK:
			return SourceCanRepeatRows(*op.children[0]);
		case JoinType::RIGHT_SEMI:
		case JoinType::RIGHT_ANTI:
			return SourceCanRepeatRows(*op.children[1]);
		default:
			return true;
		}
	default:
		return true;
	}
}

PhysicalOperator &DuckCatalog::PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
                                          PhysicalOperator &plan) {
	auto &update = planner.Make<PhysicalUpdate>(op.types, op.table.Cast<DuckTableEntry>(), op.table.GetStorage(),
	                                            op.columns, std::move(op.expressions), std::move(op.bound_defaults),
	                                            std::move(op.bound_constraints), op.estimated_cardinality,
	                                            op.return_chunk, op.capture_old_rows, std::move(op.old_row_columns));
	auto &cast_update = update.Cast<PhysicalUpdate>();
	cast_update.update_is_del_and_insert = op.update_is_del_and_insert;
	// an update that is planned without its logical child may get any rows
	cast_update.source_can_repeat_rows = op.children.empty() || SourceCanRepeatRows(*op.children[0]);
	cast_update.children.push_back(plan);
	return update;
}

PhysicalOperator &Catalog::PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op) {
	auto &plan = planner.CreatePlan(*op.children[0]);
	return PlanUpdate(context, planner, op, plan);
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalUpdate &op) {
	D_ASSERT(op.children.size() == 1);
	dependencies.AddDependency(op.table);
	return op.table.catalog.PlanUpdate(context, *this, op);
}

} // namespace duckdb
