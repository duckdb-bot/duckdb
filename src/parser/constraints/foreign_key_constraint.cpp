#include "duckdb/parser/constraints/foreign_key_constraint.hpp"

#include "duckdb/common/limits.hpp"
#include "duckdb/parser/keyword_helper.hpp"

namespace duckdb {

ForeignKeyConstraint::ForeignKeyConstraint() : Constraint(ConstraintType::FOREIGN_KEY) {
}

ForeignKeyConstraint::ForeignKeyConstraint(vector<Identifier> pk_columns, vector<Identifier> fk_columns,
                                           ForeignKeyInfo info)
    : Constraint(ConstraintType::FOREIGN_KEY), pk_columns(std::move(pk_columns)), fk_columns(std::move(fk_columns)),
      info(std::move(info)) {
}

string ForeignKeyConstraint::ToString() const {
	return ToString(QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA);
}

string ForeignKeyConstraint::ToString(QualifiedNameToStringMode mode) const {
	if (info.type == ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE ||
	    info.type == ForeignKeyType::FK_TYPE_SELF_REFERENCE_TABLE) {
		string base = "FOREIGN KEY (";

		for (idx_t i = 0; i < fk_columns.size(); i++) {
			if (i > 0) {
				base += ", ";
			}
			base += SQLIdentifier(fk_columns[i]);
		}
		base += ") REFERENCES ";
		auto table_name =
		    referenced_table.Path().empty() ? QualifiedName(Identifier(), info.schema, info.table) : referenced_table;
		base += table_name.ToString(mode);
		if (!pk_columns.empty()) {
			base += "(";

			for (idx_t i = 0; i < pk_columns.size(); i++) {
				if (i > 0) {
					base += ", ";
				}
				base += SQLIdentifier(pk_columns[i]);
			}
			base += ")";
		}

		return base;
	}

	return "";
}

unique_ptr<Constraint> ForeignKeyConstraint::Copy() const {
	return make_uniq<ForeignKeyConstraint>(*this);
}

void ForeignKeyConstraint::StripImpliedQualification() {
	if (referenced_table.Path().empty()) {
		// a constraint of an older storage version names the schema and the table only
		referenced_table = QualifiedName(Identifier(), info.schema, info.table);
	}
	// only a default schema that stands alone is implied, a longer path is kept as it is
	referenced_table.StripDefaultSchema();
}

} // namespace duckdb
