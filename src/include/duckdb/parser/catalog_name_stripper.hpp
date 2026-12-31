//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/catalog_name_stripper.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/parser/tokens.hpp"

#include <functional>

namespace duckdb {
struct AlterInfo;
struct CreateInfo;
struct QualifiedName;
class MacroFunction;

//! Drops the qualifier of a catalog from every name in a parse tree, so that the tree can be shipped to that catalog.
//! A two-part name (e.g. "db1.t") parses as schema.name, so the catalog can sit in either slot
class CatalogNameStripper {
public:
	//! Called for the name of a table reference before the catalog is stripped from it, and can rewrite the name
	using table_name_callback_t = std::function<void(QualifiedName &name)>;

	static void Strip(SQLStatement &statement, const Identifier &catalog_name);
	static void Strip(QueryNode &node, const Identifier &catalog_name);
	//! Strip the catalog from a query, asking the callback about every table reference first
	static void Strip(QueryNode &node, const Identifier &catalog_name,
	                  const table_name_callback_t &table_name_callback);
	static void Strip(TableRef &ref, const Identifier &catalog_name);
	static void Strip(CreateInfo &info, const Identifier &catalog_name);
	static void Strip(AlterInfo &info, const Identifier &catalog_name);
	//! Strip the catalog prefix from the column references, functions, types and subqueries in an expression tree
	static void Strip(ParsedExpression &expr, const Identifier &catalog_name);
	//! Strip the catalog from a single (table) name
	static void Strip(QualifiedName &name, const Identifier &catalog_name);
	//! Strip the catalog prefix from the body, default values and unbound types of a macro
	static void StripMacroFunction(MacroFunction &macro, const Identifier &catalog_name);
};

} // namespace duckdb
