#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/types/string.hpp"

namespace duckdb {

class Binder;
class ClientContext;
class DatabaseInstance;
class CastFunctionSet;
struct DBConfig;

class TypeManager {
public:
	explicit TypeManager(DBConfig &config);

	~TypeManager();

	//! Get the CastFunctionSet from the TypeManager
	CastFunctionSet &GetCastFunctions();
	const CastFunctionSet &GetCastFunctions() const;

	//! Try to parse and bind a logical type from a string. Throws an exception if the type could not be parsed.
	//! Decimals are bound within the limit, if one is given, else within the max_decimal_width setting
	LogicalType ParseLogicalType(const string &type_str, ClientContext &context,
	                             optional_ptr<const DecimalWidthLimit> decimal_width_limit = nullptr) const;
	//! Parse and bind a logical type from a string with the default parser, resolving the built-in types only.
	LogicalType ParseLogicalType(const string &type_str) const;
	//! Write the names of the user types in a type string in full, returns whether there are any. The binder of a view
	//! finds them like the types that are written in the view. A name that it does not find stays as it is.
	bool QualifyUserTypes(string &type_str, ClientContext &context, Binder &binder) const;

	//! Get the TypeManager from the DatabaseInstance
	static TypeManager &Get(DatabaseInstance &db);
	static TypeManager &Get(ClientContext &context);

private:
	//! These have to be function pointers to avoid the compiler inlining the implementation and
	//! blowing up the binary size of extensions that include type_manager.hpp
	LogicalType (*parse_function)(const string &, ClientContext &, optional_ptr<const DecimalWidthLimit>);
	bool (*qualify_function)(string &, ClientContext &, Binder &);

	//! The set of cast functions
	unique_ptr<CastFunctionSet> cast_functions;
};

} // namespace duckdb
