//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/constraints/foreign_key_constraint.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class ForeignKeyConstraint : public Constraint {
public:
	static constexpr const ConstraintType TYPE = ConstraintType::FOREIGN_KEY;

public:
	DUCKDB_API ForeignKeyConstraint(vector<Identifier> pk_columns, vector<Identifier> fk_columns, ForeignKeyInfo info);

	//! The set of main key table's columns
	vector<Identifier> pk_columns;
	//! The set of foreign key table's columns
	vector<Identifier> fk_columns;
	ForeignKeyInfo info;
	//! The referenced table, including its schema path
	QualifiedName referenced_table;

public:
	//! Renders the constraint without a default schema that is the only qualification of the referenced table, because
	//! the binder writes it into every reference. Extensions pass this text on, and SQLite refuses a schema here.
	DUCKDB_API string ToString() const override;
	//! Renders the constraint of a statement: DEFAULT keeps the referenced table as the statement names it
	DUCKDB_API string ToString(QualifiedNameToStringMode mode) const;

	DUCKDB_API unique_ptr<Constraint> Copy() const override;
	//! Strip the default schema that the SQL of a catalog entry leaves out of the referenced table
	DUCKDB_API void StripImpliedQualification();

	DUCKDB_API void Serialize(Serializer &serializer) const override;
	DUCKDB_API static unique_ptr<Constraint> Deserialize(Deserializer &deserializer);

private:
	ForeignKeyConstraint();
};

} // namespace duckdb
