//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_drop.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"

namespace duckdb {

//! LogicalDrop represents a DROP statement
class LogicalDrop : public LogicalOperator {
public:
	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_DROP;

public:
	explicit LogicalDrop(unique_ptr<DropInfo> info);
	~LogicalDrop() override;

	unique_ptr<DropInfo> info;
	//! Whether the binder found no entry under the name of the statement, which IF EXISTS allows. The statement is
	//! then bound to change nothing
	bool entry_not_found = false;

public:
	void Serialize(Serializer &serializer) const override;
	static unique_ptr<LogicalOperator> Deserialize(Deserializer &deserializer);
	idx_t EstimateCardinality(ClientContext &context) override;

protected:
	void ResolveTypes() override;

private:
	explicit LogicalDrop(unique_ptr<ParseInfo> info);
};

} // namespace duckdb
