//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/stored_expression_names.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {
class Catalog;
class ClientContext;
class ColumnDefinition;
class ColumnList;
class ParsedExpression;
class SchemaCatalogEntry;

//! Names the functions and types in the stored expressions of a table, so that they mean the same in every session.
//! An entry of the table's own database is stored with its schema and an empty catalog
class StoredExpressionNames {
public:
	//! Adds the schema to the names in the generated columns of a new table, which are looked up in its schema first
	static void AddSchemas(ClientContext &context, SchemaCatalogEntry &schema, ColumnList &columns);
	//! Fills the empty catalogs in, which has to be done before the expression is bound
	static void AddCatalog(const Catalog &catalog, ParsedExpression &expr);
	static void AddCatalog(const Catalog &catalog, ColumnDefinition &column);
	//! Whether a name with an empty catalog is still one after the database is opened again
	static bool CanStoreEmptyCatalog(Catalog &catalog);
};

} // namespace duckdb
