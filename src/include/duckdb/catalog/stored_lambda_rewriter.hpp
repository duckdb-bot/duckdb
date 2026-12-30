//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/catalog/stored_lambda_rewriter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_entry_retriever.hpp"

namespace duckdb {

struct CreateInfo;
class FunctionExpression;
class ParsedExpression;
class QueryNode;

//! Storage before v2.0.0 reads lambdas back as arrows, which new SQL only accepts as the JSON operator
class StoredLambdaRewriter {
public:
	explicit StoredLambdaRewriter(ClientContext &context);

	//! Gives the lambdas of a view or macro their keyword back, other entries cannot have lambdas
	void Rewrite(CreateInfo &info);
	void Rewrite(QueryNode &query);
	void Rewrite(ParsedExpression &expr);

private:
	//! Turns the arrow that the called function binds as a lambda into a keyword lambda
	void RewriteArguments(FunctionExpression &call);
	//! Whether a call of this name binds the argument as a lambda. The arguments of a macro stay arrows, because only
	//! the expanded macro shows how it uses them.
	bool TakesLambda(const QualifiedName &name, idx_t argument_idx);
	//! Whether any schema has a macro of this name. In the body of a macro it can hide the function, because the
	//! calling view decides where the names are looked up, and that can be a view of another database.
	bool HasMacro(const QualifiedName &name);
	optional_ptr<CatalogEntry> Lookup(const QualifiedName &name);

private:
	ClientContext &context;
	CatalogEntryRetriever retriever;
};

} // namespace duckdb
