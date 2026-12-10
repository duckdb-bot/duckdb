//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/index_binder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/unbound_index.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb {

class BoundColumnRefExpression;
class ConstantExpression;
class LogicalOperator;

//! The keys of an index while they are bound
struct IndexKeyBinding {
	//! The storage version the keys are stored at
	StorageVersion version;
	//! Whether the keys are stored keys, bound as the engines of their version bound them, rather than new keys
	bool stored;
	//! The first cast between BIGNUM and DECIMAL that the engines before wide decimals compute otherwise, if any
	string legacy_cast;
};

//! What the bind of a new key finds for a place of the key that could name the row of the table
struct IndexKeyRowPlace {
	//! The class of the expression in the place
	ExpressionClass expression_class = ExpressionClass::INVALID;
	//! A bind reads the name as the row
	bool is_row = false;
	//! A bind reads the name as something else, a column or a parameter of a lambda
	bool is_other = false;
};

//! The IndexBinder binds indexes and expressions within index statements.
class IndexBinder : public ExpressionBinder {
public:
	IndexBinder(Binder &binder, ClientContext &context, optional_ptr<TableCatalogEntry> table = nullptr,
	            optional_ptr<CreateIndexInfo> info = nullptr);

	//! Binds a stored index. An index whose stored keys the engines of its storage version compute otherwise is
	//! refused, or left unbound (nullptr) when skip_mismatched_keys is set, for a read that can do without it
	unique_ptr<BoundIndex> BindIndex(const UnboundIndex &index, bool skip_mismatched_keys = false);
	unique_ptr<LogicalOperator> BindCreateIndex(ClientContext &context, unique_ptr<CreateIndexInfo> create_index_info,
	                                            TableCatalogEntry &table_entry, unique_ptr<LogicalOperator> plan,
	                                            unique_ptr<AlterTableInfo> alter_table_info);

	static void InitCreateIndexInfo(LogicalGet &get, CreateIndexInfo &info);
	//! Throws when the database cannot store index keys of one of the types at its storage version
	static void CheckKeyTypesAreSupported(AttachedDatabase &db, const vector<LogicalType> &key_types);

	//! The storage version from which on VARIANT values can be index keys
	static constexpr StorageVersion VARIANT_KEYS_VERSION_ADDED = StorageVersion::V2_1_0;
	//! Deprecated: the schema is derived from the table the index is created on
	static void InitCreateIndexInfo(LogicalGet &get, CreateIndexInfo &info, const Identifier &schema);

protected:
	BindResult BindExpression(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth,
	                          bool root_expression = false) override;
	string UnsupportedAggregateMessage() override;

private:
	//! Binds a literal of a stored key as the engines before wide decimals bound it
	BindResult BindLegacyConstant(ConstantExpression &expr);
	//! Binds the casts between BIGNUM and DECIMAL of a bound key node as the engines before wide decimals bound them
	void BindLegacyCasts(unique_ptr<Expression> &expr);
	void BindLegacyCast(unique_ptr<Expression> &expr);
	//! Stores the names of new keys that are the row of the table as a struct of the columns that the table has
	//! now, so that the row of a stored key does not follow the columns that the table gets later
	void StoreRowColumns(CreateIndexInfo &info, TableCatalogEntry &table_entry, const IndexKeyBinding &key_binding);
	//! What the bind of a copy of a key gives, with what it leaves behind for the checks of a new key
	struct KeyCopy {
		unique_ptr<Expression> bound;
		bool requires_rebind = false;
		string legacy_cast;

		bool Equals(const KeyCopy &other) const {
			return bound && other.bound && bound->Equals(*other.bound) && requires_rebind == other.requires_rebind &&
			       legacy_cast == other.legacy_cast;
		}
	};
	//! Binds a copy of a key in a binder of its own, without a bound key when it does not bind there. With places,
	//! every expression binder of that binder records how it resolves the names that are marked in the key
	KeyCopy BindKeyCopy(Binder &key_binder, const ParsedExpression &key, const IndexKeyBinding &key_binding,
	                    optional_ptr<vector<IndexKeyRowPlace>> places = nullptr);

private:
	// Only for WAL replay.
	optional_ptr<TableCatalogEntry> table;
	optional_ptr<CreateIndexInfo> info;
	//! The keys being bound, set while BindIndex or BindCreateIndex binds them
	optional_ptr<IndexKeyBinding> keys;
};

} // namespace duckdb
