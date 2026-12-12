#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/types/conflict_manager.hpp"
#include "duckdb/common/types/constraint_conflict_info.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/append_state.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "test_helpers.hpp"

using namespace duckdb; // NOLINT

TEST_CASE("An older version of a table hands out the indexes of its own version", "[api]") {
	auto config = GetTestConfig();
	DuckDB db(nullptr, config.get());
	Connection con(db);
	Connection con_old(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE q (k INTEGER PRIMARY KEY, v BIGINT)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO q SELECT i, i FROM range(100) t(i)"));

	// con_old keeps the version with two columns
	con_old.BeginTransaction();
	auto result = con_old.Query("SELECT count(*) FROM q");
	REQUIRE(CHECK_COLUMN(result, 0, {100}));

	// a later version with a unique index over its third column and the key
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("ALTER TABLE q ADD COLUMN c BIGINT DEFAULT 7"));
	REQUIRE_NO_FAIL(con.Query("CREATE UNIQUE INDEX qc ON q(c, k)"));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));

	const QualifiedName table_name(INVALID_CATALOG, DEFAULT_SCHEMA, "q");
	const duckdb::unordered_set<column_t> key_column {0};
	const duckdb::unordered_set<column_t> no_target;
	ConflictInfo every_unique_index(no_target);

	auto &context = *con_old.context;
	auto &table = Catalog::GetEntry<TableCatalogEntry>(context, table_name);
	auto &storage = table.GetStorage();
	REQUIRE(table.GetColumns().PhysicalColumnCount() == 2);
	REQUIRE(storage.HasUniqueIndexes());
	REQUIRE(storage.GetIndexedColumns() == key_column);
	REQUIRE(storage.GetUniqueIndexColumns() == key_column);
	REQUIRE(storage.GetStorageInfo().index_info.size() == 1);
	auto conflict_targets = storage.GetConflictTargetColumns(every_unique_index);
	REQUIRE(conflict_targets.size() == 1);
	REQUIRE(conflict_targets[0] == key_column);

	// a row of the older version is checked against the primary key alone
	DataChunk chunk;
	chunk.Initialize(Allocator::Get(context), storage.GetTypes());
	chunk.SetValue(0, 0, Value::INTEGER(1000));
	chunk.SetValue(1, 0, Value::BIGINT(6));
	chunk.SetCardinality(1);
	auto binder = Binder::CreateBinder(context);
	auto bound_constraints = binder->BindConstraints(table);
	auto constraint_state = storage.InitializeConstraintState(table, bound_constraints);

	// with every unique index as the conflict target
	ConflictManager target_manager(VerifyExistenceType::APPEND, chunk.size(), &every_unique_index);
	REQUIRE_NOTHROW(storage.VerifyAppendConstraints(*constraint_state, context, chunk, nullptr, &target_manager));
	REQUIRE(!target_manager.HasConflicts());

	// with a conflict target that no index has, so that the primary key is one of the other indexes
	const duckdb::unordered_set<column_t> value_column {1};
	ConflictInfo no_index(value_column);
	ConflictManager other_manager(VerifyExistenceType::APPEND, chunk.size(), &no_index);
	REQUIRE_NOTHROW(storage.VerifyAppendConstraints(*constraint_state, context, chunk, nullptr, &other_manager));
	con_old.Rollback();

	// the newest version has both indexes
	con.BeginTransaction();
	auto &new_storage = Catalog::GetEntry<TableCatalogEntry>(*con.context, table_name).GetStorage();
	const duckdb::unordered_set<column_t> key_and_new_column {0, 2};
	REQUIRE(new_storage.GetIndexedColumns() == key_and_new_column);
	REQUIRE(new_storage.GetUniqueIndexColumns() == key_and_new_column);
	REQUIRE(new_storage.GetStorageInfo().index_info.size() == 2);
	REQUIRE(new_storage.GetConflictTargetColumns(every_unique_index).size() == 2);
	con.Rollback();
}

TEST_CASE("An INSERT plan with ON CONFLICT fields writes to an older version of a table", "[api]") {
	// the binder turns ON CONFLICT into MERGE INTO, a plan that is deserialized can still have the fields
	for (auto with_conflict_target : {false, true}) {
		auto config = GetTestConfig();
		DuckDB db(nullptr, config.get());
		Connection con(db);
		Connection con_old(db);

		REQUIRE_NO_FAIL(con.Query("CREATE TABLE q (k INTEGER PRIMARY KEY, v BIGINT)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO q VALUES (1, 5)"));

		con_old.BeginTransaction();
		auto result = con_old.Query("SELECT count(*) FROM q");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));

		auto &context = *con_old.context;
		Parser parser(context);
		parser.ParseQuery("INSERT INTO q VALUES (1000, 6)");
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &insert = planner.plan->Cast<LogicalInsert>();
		insert.on_conflict_info.action_type = OnConflictAction::NOTHING;
		if (with_conflict_target) {
			insert.on_conflict_info.on_conflict_filter.insert(0);
		}
		auto deserialized_plan = planner.plan->Copy(context);

		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("ALTER TABLE q ADD COLUMN c BIGINT DEFAULT 7"));
		REQUIRE_NO_FAIL(con.Query("CREATE UNIQUE INDEX qc ON q(c, k)"));
		REQUIRE_NO_FAIL(con.Query("COMMIT"));

		result = con_old.Query(make_uniq<LogicalPlanStatement>(std::move(deserialized_plan)));
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "Transaction conflict"));
		con_old.Rollback();

		result = con.Query("SELECT count(*) FROM q");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
	}
}
