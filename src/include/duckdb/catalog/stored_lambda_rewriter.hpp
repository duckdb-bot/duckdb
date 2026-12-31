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
class LambdaExpression;
class MacroFunction;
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
	//! The macro parameters that a lambda can reach
	struct LambdaParameters;

	template <class T>
	void RewriteLambdas(T &body);
	//! Turns the arrows that a called function binds as a lambda into keyword lambdas, and returns those of macros
	void RewriteArguments(ParsedExpression &expr, CatalogType function_type,
	                      vector<reference<LambdaExpression>> &macro_lambdas);
	//! Whether the called function binds the argument as a lambda or is a macro that gets it as one of the parameters
	bool TakesLambda(const FunctionExpression &call, idx_t argument_idx, CatalogType function_type,
	                 LambdaParameters &parameters);
	bool FunctionTakesLambda(CatalogEntry &function, const QualifiedName &name, idx_t argument_idx);
	//! Adds the parameters that get the argument in the macros of a name, one macro has to take the call
	bool MacrosTakeLambda(const vector<reference<CatalogEntry>> &macros, const FunctionExpression &call,
	                      idx_t argument_idx, LambdaParameters &parameters);
	//! Whether all macros that get the lambda use it only as a lambda
	bool AllPassOnLambda(LambdaParameters &reached);
	//! Whether a macro uses the parameter only as a lambda
	bool PassesOnLambda(const MacroFunction &macro, const Identifier &parameter, LambdaParameters &parameters);
	//! Whether a macro that the body calls has macros in a WITH clause, which also hide others in its arguments
	template <class T>
	bool ReachesLocalMacros(T &body);
	//! The macros of a name in all schemas. In the body of a macro each of them can be the one that is called, because
	//! the calling view decides where the names are looked up, and that can be a view of another database.
	vector<reference<CatalogEntry>> GetMacros(const EntryLookupInfo &lookup);
	optional_ptr<CatalogEntry> Lookup(const QualifiedName &name);

private:
	ClientContext &context;
	CatalogEntryRetriever retriever;
};

} // namespace duckdb
