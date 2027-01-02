//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/catalog/database_name_updater.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/enums/catalog_type.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class Catalog;
class ColumnDefinition;
class DuckTableEntry;
class FunctionExpression;
class IndexCatalogEntry;
class ParsedExpression;
class SchemaCatalogEntry;
class TableCatalogEntry;
struct AlterInfo;
struct CreateIndexInfo;
struct QualifiedName;

//! A database can be attached under another name than the one its tables and indexes were written with. The functions,
//! types and sequences of the database that their expressions name with the old name then get the present one. This
//! changes the entries in memory, the file keeps them as they are until they are altered
class DatabaseNameUpdater {
public:
	DatabaseNameUpdater(Catalog &catalog, CatalogTransaction transaction);

	//! Whether the database had another name when an entry was written
	static bool IsRenamed(const Catalog &catalog, const Identifier &stored_database);
	void Update(DuckTableEntry &table, const Identifier &stored_database);
	//! Updates the entry and the info of the index that is not bound yet
	void Update(IndexCatalogEntry &index, CreateIndexInfo &info, const Identifier &stored_database);
	void Update(AlterInfo &info);

private:
	//! What the names in an expression can lead to
	struct NameContext {
		const Identifier &stored_database;
		//! The schema of the table
		SchemaCatalogEntry &schema;
		//! Whether the table, a column or a lambda parameter has the old name too, a function can be a method of these
		bool has_methods;
	};

	static NameContext GetContext(TableCatalogEntry &table, const Identifier &stored_database);
	void UpdateColumn(ColumnDefinition &column, const NameContext &context);
	void UpdateExpression(ParsedExpression &expr, const NameContext &context);
	//! Updates the text that names the sequence of a nextval, currval or setval
	void UpdateSequence(FunctionExpression &function, const NameContext &context);
	//! Returns false when the name stays as it is
	bool UpdateName(CatalogType type, QualifiedName &name, const NameContext &context) const;
	bool HasEntry(CatalogType type, const vector<Identifier> &schema_path, const Identifier &name) const;
	//! The sequence functions whose names are also macros of the database
	const identifier_set_t &GetSequenceMacros();

private:
	Catalog &catalog;
	CatalogTransaction transaction;
	optional<identifier_set_t> sequence_macros;
};

} // namespace duckdb
