#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/enums/on_entry_not_found.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension_entries.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/lambdaref_expression.hpp"
#include "duckdb/planner/column_qualifier.hpp"

namespace duckdb {

//! The name a call such as name.function() is made on, if the function is qualified
static optional_ptr<const Identifier> CallQualifier(const FunctionExpression &function) {
	auto &path = function.GetQualifiedName().Path();
	if (path.size() < 2) {
		return nullptr;
	}
	return path[0];
}

static void EnumerateMacroBody(const MacroFunction &macro,
                               const std::function<void(const ParsedExpression &child)> &callback);

//! Calls back for the expressions of a query and of the macros in its WITH clauses
static void EnumerateQuery(QueryNode &node, const std::function<void(const ParsedExpression &child)> &callback) {
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &child) { callback(*child); }, [](TableRef &) {},
	    [&](QueryNode &child) {
		    for (auto &with_macro : child.cte_map.macros) {
			    for (auto &function : with_macro.functions) {
				    EnumerateMacroBody(*function, callback);
			    }
		    }
	    });
}

//! Calls back for the expressions in the body of a macro
static void EnumerateMacroBody(const MacroFunction &macro,
                               const std::function<void(const ParsedExpression &child)> &callback) {
	if (macro.type == MacroType::SCALAR_MACRO) {
		callback(*macro.Cast<ScalarMacroFunction>().expression);
	} else {
		EnumerateQuery(*macro.Cast<TableMacroFunction>().query_node, callback);
	}
}

//! Collects the names of the column references and the qualifiers of the calls in the expression, also in the
//! queries of its subqueries
static void CollectNames(const ParsedExpression &expr, identifier_set_t &names) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		for (auto &name : expr.Cast<ColumnRefExpression>().ColumnNames()) {
			names.insert(name);
		}
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		// the expressions of the query are no children of the subquery
		EnumerateQuery(*expr.Cast<SubqueryExpression>().Subquery()->node,
		               [&](const ParsedExpression &child) { CollectNames(child, names); });
	}
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto qualifier = CallQualifier(expr.Cast<FunctionExpression>());
		if (qualifier) {
			names.insert(*qualifier);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](const ParsedExpression &child) { CollectNames(child, names); });
}

//! A definition of a macro and the name of the macro
struct MacroDefinition {
	MacroDefinition(const Identifier &name, const MacroFunction &function) : name(name), function(function) {
	}

	const_reference<Identifier> name;
	const_reference<MacroFunction> function;
};

//! The macros in the WITH clauses of a macro body, which a binder only finds once it binds that body
struct BodyMacros {
	void Collect(const MacroFunction &macro) {
		auto collect = [&](QueryNode &node) {
			for (auto &with_macro : node.cte_map.macros) {
				names.insert(with_macro.name);
				for (auto &function : with_macro.functions) {
					definitions.emplace_back(with_macro.name, *function);
					EnumerateMacroBody(*function,
					                   [&](const ParsedExpression &expr) { CollectNames(expr, used_names); });
					Collect(*function);
				}
			}
		};
		if (macro.type == MacroType::SCALAR_MACRO) {
			ParsedExpressionIterator::EnumerateQueryNodes(*macro.Cast<ScalarMacroFunction>().expression, collect);
		} else {
			ParsedExpressionIterator::EnumerateQueryNodes(*macro.Cast<TableMacroFunction>().query_node, collect);
		}
	}

	bool Define(const Identifier &name) const {
		return names.find(name) != names.end();
	}

	identifier_set_t names;
	vector<MacroDefinition> definitions;
	//! The names that the bodies of these macros use
	identifier_set_t used_names;
};

//! Whether the function binds lambdas, so that an arrow in its arguments is a lambda and cannot be the JSON operator
static bool BindsLambdas(optional_ptr<CatalogEntry> entry) {
	if (!entry || entry->type != CatalogType::SCALAR_FUNCTION_ENTRY) {
		return false;
	}
	return entry->Cast<ScalarFunctionCatalogEntry>().functions.functions.front()->HasBindLambdaCallback();
}

//! The macros of every schema of the attached databases, of the system catalog and of the temporary catalog, and
//! those of the WITH clauses around the call and in the body of the called macro. Any of them can be expanded in a
//! lambda when it is bound, also by a call that the binder only makes then, as it does for a name such as current_date
struct AttachedMacros {
	AttachedMacros(Binder &binder, const BodyMacros &body_macros)
	    : context(binder.context), databases(DatabaseManager::Get(context).GetDatabases(context)),
	      with_macros(body_macros.names), macros(body_macros.definitions) {
		for (auto &with_macro : binder.GetVisibleScopedMacros()) {
			with_macros.insert(with_macro.get().name);
			Add(with_macro.get());
		}
		for (auto &database : databases) {
			for (auto &schema : database->GetCatalog().GetSchemas(context)) {
				schemas.push_back(schema);
				if (schema.get().catalog.IsSystemCatalog() && schema.get().name == DEFAULT_SCHEMA) {
					builtin_schema = schema.get();
				}
				schema.get().Scan(context, CatalogType::SCALAR_FUNCTION_ENTRY, [&](CatalogEntry &entry) {
					if (entry.type == CatalogType::MACRO_ENTRY) {
						Add(entry.Cast<ScalarMacroCatalogEntry>());
					}
				});
				schema.get().Scan(context, CatalogType::TABLE_FUNCTION_ENTRY, [&](CatalogEntry &entry) {
					if (entry.type == CatalogType::TABLE_MACRO_ENTRY) {
						Add(entry.Cast<TableMacroCatalogEntry>());
					}
				});
			}
		}
	}

	void Add(const MacroCatalogEntry &entry) {
		for (auto &function : entry.macros) {
			macros.emplace_back(entry.name, *function);
		}
	}

	//! Whether an arrow among the arguments of a call of this name is a lambda wherever the call is bound, which it
	//! is when every function of the name binds lambdas
	bool ArrowIsLambda(const Identifier &function_name) {
		auto known = arrow_is_lambda.find(function_name);
		if (known != arrow_is_lambda.end()) {
			return known->second;
		}
		bool found = false;
		bool binds_lambdas = with_macros.find(function_name) == with_macros.end();
		for (auto &schema : schemas) {
			auto entry = schema.get().GetEntry(schema.get().GetCatalogTransaction(context),
			                                   CatalogType::SCALAR_FUNCTION_ENTRY, function_name);
			if (entry) {
				found = true;
				binds_lambdas = binds_lambdas && BindsLambdas(entry);
			}
		}
		arrow_is_lambda[function_name] = found && binds_lambdas;
		return found && binds_lambdas;
	}

	//! Whether a lookup of a function of this name can load an extension. It does when it finds nothing and an
	//! extension that is not loaded has a function of the name. A call without a qualifier finds a function of the
	//! main schema of the system catalog on every search path
	bool LookupCanLoadExtension(const Identifier &function_name, bool qualified) {
		if (!qualified && builtin_schema &&
		    builtin_schema->GetEntry(builtin_schema->GetCatalogTransaction(context), CatalogType::SCALAR_FUNCTION_ENTRY,
		                             function_name)) {
			return false;
		}
		for (auto &extension : ExtensionHelper::FindExtensionInFunctionEntries(function_name, EXTENSION_FUNCTIONS)) {
			if (!context.db->ExtensionIsLoaded(extension.first)) {
				return true;
			}
		}
		return false;
	}

	ClientContext &context;
	//! Keeps the databases attached while their schemas and macros are looked at
	vector<shared_ptr<AttachedDatabase>> databases;
	vector<reference<SchemaCatalogEntry>> schemas;
	//! The main schema of the system catalog
	optional_ptr<SchemaCatalogEntry> builtin_schema;
	//! The names of the macros of WITH clauses
	identifier_set_t with_macros;
	vector<MacroDefinition> macros;
	identifier_map_t<bool> arrow_is_lambda;
};

//! Whether a column reference in the expression starts with the name, or a call in it is qualified with the name.
//! A lambda in the expression that declares the name has it for itself. An arrow can be the JSON operator, whose
//! left side is a reference, unless the macros of the catalogs are given and tell that the call it stands in
//! always binds a lambda. The query of a subquery is left out. A subquery is bound in a lambda only below an
//! aggregate, where a name that reads a lambda parameter is an error
static bool StartsWithName(const ParsedExpression &expr, const Identifier &name,
                           optional_ptr<AttachedMacros> attached = nullptr,
                           optional_ptr<const Identifier> call_name = nullptr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
		return expr.Cast<ColumnRefExpression>().ColumnNames()[0] == name;
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto qualifier = CallQualifier(function);
		if (qualifier && *qualifier == name) {
			return true;
		}
		bool result = false;
		ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
			result = result || StartsWithName(child, name, attached, function.FunctionName());
		});
		return result;
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda_expr = expr.Cast<LambdaExpression>();
		if (lambda_expr.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD &&
		    !(attached && call_name && attached->ArrowIsLambda(*call_name))) {
			break;
		}
		identifier_set_t parameters;
		CollectNames(lambda_expr.Left(), parameters);
		return parameters.find(name) == parameters.end() && StartsWithName(lambda_expr.Right(), name, attached);
	}
	default:
		break;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || StartsWithName(child, name, attached); });
	return result;
}

//! Whether the exception is an error of the binder or of the catalog, such as a table name that two tables have
static bool IsBinderOrCatalogError(const std::exception &ex) {
	auto type = ErrorData(ex).Type();
	return type == ExceptionType::BINDER || type == ExceptionType::CATALOG;
}

//! Whether one of the names is a marker with this prefix
static bool HasMarker(const identifier_set_t &names, const string &prefix, idx_t marker_count) {
	for (idx_t i = 0; i < marker_count; i++) {
		if (names.find(Identifier(prefix + to_string(i))) != names.end()) {
			return true;
		}
	}
	return false;
}

//! Keeps the catalog lookups of the binder to itself while it is alive. An entry that is only looked at to decide on
//! a name is not one that the statement depends on
struct SilentCatalogLookups {
	explicit SilentCatalogLookups(Binder &binder)
	    : retriever(binder.EntryRetriever()), callback(retriever.GetCallback()) {
		retriever.SetCallback(nullptr);
	}
	~SilentCatalogLookups() {
		retriever.SetCallback(std::move(callback));
	}

	CatalogEntryRetriever &retriever;
	catalog_entry_callback_t callback;
};

//! Whether the expansion of the expression would look a function up that can load an extension
static bool ExpansionCanLoadExtension(AttachedMacros &attached, const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &function = expr.Cast<FunctionExpression>();
		if (attached.LookupCanLoadExtension(function.FunctionName(), CallQualifier(function) != nullptr)) {
			return true;
		}
	}
	bool result = false;
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		EnumerateQuery(*expr.Cast<SubqueryExpression>().Subquery()->node, [&](const ParsedExpression &child) {
			result = result || ExpansionCanLoadExtension(attached, child);
		});
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || ExpansionCanLoadExtension(attached, child); });
	return result;
}

//! The body of a macro as a call expands it, with a name that the body does not have in place of each parameter.
//! The steps are those of UnfoldMacroExpression of the expression binder, so a parameter stays wherever a call
//! leaves it
static unique_ptr<ParsedExpression> ExpandWithMarkers(ExpressionBinder &expression_binder, const Identifier &macro_name,
                                                      const MacroFunction &macro) {
	auto body = macro.Cast<ScalarMacroFunction>().expression->Copy();
	identifier_set_t names;
	CollectNames(*body, names);
	string marker_name = "0_macro_argument";
	while (HasMarker(names, marker_name, macro.parameters.size())) {
		marker_name += "_";
	}
	vector<unique_ptr<ParsedExpression>> markers;
	for (idx_t i = 0; i < macro.parameters.size(); i++) {
		markers.push_back(make_uniq<ColumnRefExpression>(Identifier(marker_name + to_string(i))));
	}
	InsertionOrderPreservingMap<unique_ptr<ParsedExpression>, Identifier, identifier_map_t<idx_t>> named_markers;
	auto marker_binding = MacroFunction::CreateDummyBinding(macro, macro_name, markers, named_markers);
	auto &binder = expression_binder.GetBinder();
	auto dummy_binder = Binder::CreateBinder(binder.context);
	dummy_binder->InheritScopedMacros(binder);
	dummy_binder->macro_binding = marker_binding.get();
	ExpressionBinder::QualifyColumnNames(*dummy_binder, body);
	ExpressionBinder marker_binder(binder, binder.context);
	marker_binder.macro_binding = marker_binding.get();
	vector<identifier_set_t> lambda_params;
	marker_binder.ReplaceMacroParameters(body, lambda_params);
	return body;
}

//! Whether the body of the macro still holds the name after a call has replaced its parameters. A name that the
//! macro does not declare stays, and so does a parameter where the replacement leaves it, as on the left of an
//! arrow. Such a name is read where the macro is expanded
static bool HoldsFreeName(ExpressionBinder &expression_binder, AttachedMacros &attached, const Identifier &macro_name,
                          const MacroFunction &macro, const Identifier &name) {
	// a search for a name loads no extension, so what such a body holds after a call is not known either
	if (ExpansionCanLoadExtension(attached, *macro.Cast<ScalarMacroFunction>().expression)) {
		return true;
	}
	unique_ptr<ParsedExpression> body;
	try {
		body = ExpandWithMarkers(expression_binder, macro_name, macro);
	} catch (const std::exception &ex) {
		if (!IsBinderOrCatalogError(ex)) {
			throw;
		}
		// what such a body holds where it can be expanded is not known
		return true;
	}
	return StartsWithName(*body, name, attached);
}

//! Whether one of the scalar macros holds the name after a call has replaced its parameters. Collects the names
//! that the bodies of all macros use, the queries of the table macros included
static bool MacrosHoldFreeName(ExpressionBinder &expression_binder, AttachedMacros &attached, const Identifier &name,
                               identifier_set_t &used_names) {
	bool result = false;
	for (auto &macro : attached.macros) {
		auto &function = macro.function.get();
		identifier_set_t body_names;
		EnumerateMacroBody(function, [&](const ParsedExpression &expr) { CollectNames(expr, body_names); });
		used_names.insert(body_names.begin(), body_names.end());
		// only a body that has the name can hold it after the replacement, and a table macro is expanded in a query
		if (!result && function.type == MacroType::SCALAR_MACRO && body_names.find(name) != body_names.end()) {
			result = HoldsFreeName(expression_binder, attached, macro.name, function, name);
		}
	}
	return result;
}

//! How the binder reads a reference in a lambda that starts with the name of a parameter of that lambda
enum class ParameterReading {
	//! As the parameter
	PARAMETER,
	//! As something else, such as a column of a table with that name
	OTHER,
	//! Only the binding of the lambda can tell
	UNDECIDED
};

//! The references to a lambda parameter in its lambda, which get another name together with it
struct ParameterReferences {
	vector<reference<ColumnRefExpression>> columns;
	vector<reference<FunctionExpression>> calls;
	//! The columns in a function that reads the name of its argument
	vector<reference<ColumnRefExpression>> named_arguments;
};

//! Whether the function reads the name of a bare argument, as struct_pack(x) does for its field
static bool ReadsArgumentNames(const FunctionExpression &function) {
	return function.FunctionName() == "struct_pack" || function.FunctionName() == "alias";
}

//! Whether the expression holds a reference to a lambda parameter
static bool HasLambdaReference(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::LAMBDA_REF) {
		return true;
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || HasLambdaReference(child); });
	return result;
}

//! The lambda bindings in a lambda that has the name as its only parameter
static vector<DummyBinding> ParameterInScope(const Identifier &name) {
	vector<DummyBinding> result;
	result.emplace_back(vector<LogicalType> {LogicalType::UNKNOWN}, vector<Identifier> {name},
	                    name.GetIdentifierName());
	return result;
}

//! How the binder reads a reference such as x.a in a lambda with a parameter x
static ParameterReading ReadQualifiedReference(ExpressionBinder &expression_binder, ColumnRefExpression &col_ref,
                                               bool in_subquery) {
	if (in_subquery) {
		// the tables of the query that holds the lambda go first, and that query is not bound yet
		return ParameterReading::UNDECIDED;
	}
	// qualify the reference with only the parameter in scope, as the binder does in the lambda
	auto parameter = ParameterInScope(col_ref.ColumnNames()[0]);
	ColumnQualifier qualifier(expression_binder.GetBinder(), &parameter);
	try {
		ErrorData error;
		auto qualified = qualifier.QualifyColumnName(col_ref, error);
		if (!qualified) {
			return ParameterReading::UNDECIDED;
		}
		if (!HasLambdaReference(*qualified)) {
			return ParameterReading::OTHER;
		}
		// a field that the parameter does not have is looked for in the enclosing queries
		if (expression_binder.ScopeCount() > 1 && expression_binder.ResolveColumn(col_ref, 1).found) {
			return ParameterReading::UNDECIDED;
		}
	} catch (const std::exception &ex) {
		// an error about the name is for the binding of the lambda to report
		if (!IsBinderOrCatalogError(ex)) {
			throw;
		}
		return ParameterReading::UNDECIDED;
	}
	return ParameterReading::PARAMETER;
}

//! How the binder reads the qualifier of a call such as x.f() or x.a.f() in a lambda with a parameter x
static ParameterReading ReadCallQualifier(ExpressionBinder &expression_binder, const BodyMacros &body_macros,
                                          FunctionExpression &function, bool in_subquery) {
	if (ExpressionBinder::IsUnnestFunction(function.FunctionName()) || body_macros.Define(function.FunctionName())) {
		return ParameterReading::UNDECIDED;
	}
	// let the binder qualify a copy of the call with only the parameter in scope
	auto parameter = ParameterInScope(function.GetQualifiedName().Path()[0]);
	ColumnQualifier qualifier(expression_binder.GetBinder(), &parameter);
	auto copy = function.Copy();
	auto &call = copy->Cast<FunctionExpression>();
	try {
		qualifier.QualifyFunction(call);
	} catch (const std::exception &ex) {
		if (!IsBinderOrCatalogError(ex)) {
			throw;
		}
		return ParameterReading::UNDECIDED;
	}
	if (call.GetQualifiedName().Path().size() > 1) {
		// a function in a schema with that name, or no function at all
		return ParameterReading::OTHER;
	}
	// the qualifier is the first argument of the call now
	if (function.GetQualifiedName().Path().size() == 2) {
		// x.f() is a call on the parameter wherever the lambda is bound
		return ParameterReading::PARAMETER;
	}
	// x.a.f() is a call on the reference x.a
	ColumnRefExpression field(function.GetQualifiedName().Schema(), function.GetQualifiedName().Catalog());
	return ReadQualifiedReference(expression_binder, field, in_subquery);
}

//! Collects the references to the parameter with this name in a lambda. A lambda inside that declares the name again
//! is included, so that the two stay in step. Returns false if the reading of one reference is undecided
static bool FindParameterReferences(ExpressionBinder &expression_binder, const BodyMacros &body_macros,
                                    ParsedExpression &expr, const Identifier &name, bool in_subquery,
                                    ParameterReferences &references) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		if (col_ref.ColumnNames()[0] != name) {
			return true;
		}
		// a bare name is the parameter, x.a can be a column of a table x
		auto reading = ParameterReading::PARAMETER;
		if (col_ref.IsQualified()) {
			reading = ReadQualifiedReference(expression_binder, col_ref, in_subquery);
		}
		if (reading == ParameterReading::PARAMETER) {
			references.columns.push_back(col_ref);
		}
		return reading != ParameterReading::UNDECIDED;
	}
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		if (ReadsArgumentNames(function)) {
			for (auto &argument : function.GetArgumentsMutable()) {
				if (argument.GetExpression() == ColumnRefExpression(name)) {
					references.named_arguments.push_back(argument.GetExpressionMutable()->Cast<ColumnRefExpression>());
				}
			}
		}
		auto qualifier = CallQualifier(function);
		if (!qualifier || *qualifier != name) {
			break;
		}
		auto reading = ReadCallQualifier(expression_binder, body_macros, function, in_subquery);
		if (reading == ParameterReading::UNDECIDED) {
			return false;
		}
		if (reading == ParameterReading::PARAMETER) {
			references.calls.push_back(function);
		}
		break;
	}
	default:
		break;
	}
	bool decided = true;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) {
		decided =
		    FindParameterReferences(expression_binder, body_macros, child, name, in_subquery, references) && decided;
	});
	return decided;
}

//! Whether the references are the parameter as well once the parameter has the new name
static bool KeepReading(ExpressionBinder &expression_binder, const BodyMacros &body_macros,
                        ParameterReferences &references, const Identifier &new_name) {
	// a name that the query can read can come into the lambda later, behind a select alias
	ColumnRefExpression bare(new_name);
	try {
		if (expression_binder.ResolveColumn(bare, 0).found) {
			return false;
		}
	} catch (const std::exception &ex) {
		if (!IsBinderOrCatalogError(ex)) {
			throw;
		}
		return false;
	}
	for (auto &col_ref : references.columns) {
		if (!col_ref.get().IsQualified()) {
			continue;
		}
		// a table of the query can have the new name
		auto names = col_ref.get().ColumnNames();
		names[0] = new_name;
		ColumnRefExpression renamed(std::move(names));
		if (ReadQualifiedReference(expression_binder, renamed, false) != ParameterReading::PARAMETER) {
			return false;
		}
	}
	for (auto &function : references.calls) {
		// a schema can have the new name
		auto renamed = function.get().Copy();
		auto &call = renamed->Cast<FunctionExpression>();
		auto path = call.GetQualifiedName().Path();
		path[0] = new_name;
		call.SetQualifiedName(QualifiedName::FromPath(std::move(path)));
		if (ReadCallQualifier(expression_binder, body_macros, call, false) != ParameterReading::PARAMETER) {
			return false;
		}
	}
	return true;
}

//! Which arguments of the macro call end up in the lambda, found by replacing the parameters in a copy of its body.
//! A macro in a WITH clause of the same body can bring its arguments into the lambda as well
static vector<bool> ArgumentsInLambda(ExpressionBinder &expression_binder, const BodyMacros &body_macros,
                                      LambdaExpression &lambda_expr, vector<identifier_set_t> lambda_params,
                                      bool in_subquery) {
	// the parameters of the lambda hide macro parameters of the same name
	string error_message;
	for (auto &parameter : lambda_expr.ExtractColumnRefExpressions(error_message)) {
		lambda_params.back().emplace(parameter.get().Cast<ColumnRefExpression>().GetName());
	}
	// each parameter is replaced by a name that the body does not have, which tells which one it was
	auto body = lambda_expr.Right().Copy();
	identifier_set_t names;
	CollectNames(*body, names);
	auto marker_binding = *expression_binder.macro_binding;
	auto marker_count = marker_binding.arguments->size();
	string marker_name = "0_macro_argument";
	while (HasMarker(names, marker_name, marker_count)) {
		marker_name += "_";
	}
	vector<unique_ptr<ParsedExpression>> markers;
	for (idx_t i = 0; i < marker_count; i++) {
		markers.push_back(make_uniq<ColumnRefExpression>(Identifier(marker_name + to_string(i))));
	}
	marker_binding.arguments = &markers;
	auto &binder = expression_binder.GetBinder();
	ExpressionBinder marker_binder(binder, binder.context);
	marker_binder.macro_binding = &marker_binding;
	marker_binder.ReplaceMacroParameters(body, lambda_params, in_subquery);
	names.clear();
	CollectNames(*body, names);
	vector<bool> result;
	auto &used_names = body_macros.used_names;
	for (idx_t i = 0; i < marker_count; i++) {
		result.push_back(names.find(markers[i]->Cast<ColumnRefExpression>().GetColumnName()) != names.end() ||
		                 used_names.find(marker_binding.GetColumnNames()[i]) != used_names.end());
	}
	return result;
}

//! Gives a lambda parameter of a macro another name if a macro argument that is replaced in the lambda holds the
//! name, so that the lambda does not capture it. Returns the name the parameter has afterwards
static Identifier RenameCapturingLambdaParameter(ExpressionBinder &expression_binder, const Identifier &function_name,
                                                 LambdaExpression &lambda_expr, const Identifier &name,
                                                 const vector<identifier_set_t> &lambda_params, bool in_subquery) {
	D_ASSERT(expression_binder.macro_binding && expression_binder.macro_binding->arguments);
	auto &arguments = *expression_binder.macro_binding->arguments;
	// the arguments that hold the name
	vector<idx_t> holders;
	for (idx_t i = 0; i < arguments.size(); i++) {
		if (StartsWithName(*arguments[i], name)) {
			holders.push_back(i);
		}
	}
	if (holders.empty()) {
		return name;
	}
	// what is looked up from here on only decides on the name, the statement depends on what the binding finds
	auto &binder = expression_binder.GetBinder();
	SilentCatalogLookups silent_lookups(binder);
	BodyMacros body_macros;
	if (in_subquery) {
		body_macros.Collect(*expression_binder.macro_binding->macro);
	}
	if (body_macros.Define(function_name)) {
		// the lambda is an argument of a macro, for which an arrow can be the JSON operator
		return name;
	}
	auto in_lambda = ArgumentsInLambda(expression_binder, body_macros, lambda_expr, lambda_params, in_subquery);
	bool captures = false;
	for (auto &holder : holders) {
		captures = captures || in_lambda[holder];
	}
	if (!captures) {
		return name;
	}
	// a macro that is expanded in the lambda when it is bound can refer to the parameter in a lambda of its own, and
	// that cannot be renamed. Which macros that will be is only known then, so every macro counts
	AttachedMacros attached(binder, body_macros);
	identifier_set_t used_names;
	if (MacrosHoldFreeName(expression_binder, attached, name, used_names)) {
		return name;
	}
	ParameterReferences references;
	if (!FindParameterReferences(expression_binder, body_macros, *lambda_expr.LeftMutable(), name, in_subquery,
	                             references) ||
	    !FindParameterReferences(expression_binder, body_macros, *lambda_expr.RightMutable(), name, in_subquery,
	                             references)) {
		// renaming could change what a reference in the lambda reads, so the parameter keeps its name
		return name;
	}
	// a name that the lambda, the arguments and the macros do not use, and that the query cannot read
	CollectNames(lambda_expr, used_names);
	for (auto &argument : arguments) {
		CollectNames(*argument, used_names);
	}
	Identifier new_name("__lambda_" + name.GetIdentifierName());
	for (idx_t suffix = 1; used_names.find(new_name) != used_names.end() ||
	                       !KeepReading(expression_binder, body_macros, references, new_name);
	     suffix++) {
		new_name = Identifier("__lambda_" + name.GetIdentifierName() + "_" + to_string(suffix));
	}
	for (auto &col_ref : references.named_arguments) {
		col_ref.get().SetAlias(col_ref.get().GetColumnName());
	}
	for (auto &col_ref : references.columns) {
		col_ref.get().ColumnNamesMutable()[0] = new_name;
	}
	for (auto &function : references.calls) {
		auto path = function.get().GetQualifiedName().Path();
		path[0] = new_name;
		function.get().SetQualifiedName(QualifiedName::FromPath(std::move(path)));
	}
	return new_name;
}

void ExpressionBinder::ReplaceMacroParametersInLambda(FunctionExpression &function,
                                                      vector<identifier_set_t> &lambda_params, bool binds_lambdas,
                                                      bool in_subquery) {
	for (auto &child : function.GetArgumentsMutable()) {
		if (child.GetExpression().GetExpressionClass() != ExpressionClass::LAMBDA) {
			ReplaceMacroParameters(child.GetExpressionMutable(), lambda_params, in_subquery);
			continue;
		}

		// Special-handling for LHS lambda parameters.
		// We do not replace them, and we add them to the lambda_params vector.
		auto &lambda_expr = child.GetExpressionMutable()->Cast<LambdaExpression>();
		string error_message;
		auto column_ref_expressions = lambda_expr.ExtractColumnRefExpressions(error_message);

		if (!error_message.empty()) {
			// Possibly a JSON function, replace both LHS and RHS.
			ReplaceMacroParameters(lambda_expr.LeftMutable(), lambda_params, in_subquery);
			ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params, in_subquery);
			continue;
		}

		// an arrow can be the JSON operator, unless the function binds lambdas
		const bool is_lambda = binds_lambdas || lambda_expr.GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD;

		// Push the lambda parameter names of this level.
		lambda_params.emplace_back();
		for (const auto &column_ref_expr : column_ref_expressions) {
			auto parameter_name = column_ref_expr.get().Cast<ColumnRefExpression>().GetName();
			if (is_lambda) {
				// a name in a macro argument refers to what it refers to at the macro call, not to this parameter
				parameter_name = RenameCapturingLambdaParameter(*this, function.FunctionName(), lambda_expr,
				                                                parameter_name, lambda_params, in_subquery);
			}
			lambda_params.back().emplace(parameter_name);
		}

		// Only replace in the RHS of the expression.
		ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params, in_subquery);

		lambda_params.pop_back();
	}
}

void ExpressionBinder::ReplaceMacroParameters(unique_ptr<ParsedExpression> &expr,
                                              vector<identifier_set_t> &lambda_params, bool in_subquery) {
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		// If the expression is a column reference, we replace it with its argument.
		auto &col_ref = expr->Cast<ColumnRefExpression>();
		if (LambdaExpression::IsLambdaParameter(lambda_params, col_ref.GetColumnName())) {
			return;
		}

		bool bind_macro_parameter = false;
		if (col_ref.IsQualified()) {
			// the table qualifier is the component directly before the column name
			auto &names = col_ref.ColumnNames();
			if (names[names.size() - 2].StartsWith(DummyBinding::DUMMY_NAME)) {
				bind_macro_parameter = true;
			}
		} else {
			bind_macro_parameter = macro_binding->HasMatchingBinding(col_ref.GetColumnName());
		}

		if (bind_macro_parameter) {
			D_ASSERT(macro_binding->HasMatchingBinding(col_ref.GetColumnName()));
			expr = macro_binding->ParamToArg(col_ref);
		}
		return;
	}
	case ExpressionClass::FUNCTION: {
		// Special-handling for lambdas, which are inside function expressions.
		auto &function = expr->Cast<FunctionExpression>();
		if (function.IsLambdaFunction()) {
			EntryLookupInfo function_lookup(CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedName());
			auto entry = GetCatalogEntry(function_lookup, OnEntryNotFound::RETURN_NULL);
			if (!entry || entry->type != CatalogType::AGGREGATE_FUNCTION_ENTRY) {
				return ReplaceMacroParametersInLambda(function, lambda_params, BindsLambdas(entry), in_subquery);
			}
		}
		break;
	}
	case ExpressionClass::SUBQUERY: {
		auto &sq = (expr->Cast<SubqueryExpression>()).Subquery();
		ReplaceMacroParameters(*sq->node, lambda_params);
		break;
	}
	default:
		break;
	}

	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { ReplaceMacroParameters(child, lambda_params, in_subquery); });
}

void ExpressionBinder::ReplaceMacroParameters(QueryNode &node, vector<identifier_set_t> &lambda_params) {
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &child) { ReplaceMacroParameters(child, lambda_params, true); },
	    [](TableRef &) {},
	    [&](QueryNode &child) {
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    // the parameters of the macro shadow the parameters being replaced, like lambda parameters
				    lambda_params.emplace_back();
				    for (auto &param : function->parameters) {
					    lambda_params.back().insert(param->Cast<ColumnRefExpression>().GetColumnName());
				    }
				    for (auto &default_param : function->default_parameters) {
					    lambda_params.back().insert(default_param.first);
				    }
				    if (function->type == MacroType::SCALAR_MACRO) {
					    ReplaceMacroParameters(function->Cast<ScalarMacroFunction>().expression, lambda_params, true);
				    } else {
					    ReplaceMacroParameters(*function->Cast<TableMacroFunction>().query_node, lambda_params);
				    }
				    lambda_params.pop_back();
			    }
		    }
	    });
}

// Find aggregate expression children
void ExpressionBinder::FindAggregateExprs(ParsedExpression &expr, vector<reference<FunctionExpression>> &exprs) {
	if (expr.GetExpressionType() == ExpressionType::FUNCTION) {
		auto &fn_expr = expr.Cast<FunctionExpression>();

		// Look up the function in the catalog, check to see if it is actually an aggregate function
		EntryLookupInfo fn_entry(CatalogType::AGGREGATE_FUNCTION_ENTRY, fn_expr.GetQualifiedName());
		auto entry = GetCatalogEntry(fn_entry, OnEntryNotFound::RETURN_NULL);

		if (entry && entry->type == CatalogType::AGGREGATE_FUNCTION_ENTRY) {
			exprs.push_back(fn_expr);
			return;
		}
	}

	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](ParsedExpression &child) { FindAggregateExprs(child, exprs); });
}

static bool ApplyWindowToMacroAggregate(unique_ptr<ParsedExpression> &expr, FunctionExpression &agg_fn_expr,
                                        unique_ptr<ParsedExpression> &window) {
	if (expr.get() != &agg_fn_expr) {
		for (auto &child : expr->ChildrenMutable()) {
			if (ApplyWindowToMacroAggregate(child, agg_fn_expr, window)) {
				return true;
			}
		}
		return false;
	}

	// Transfer the macro function attributes
	auto &window_expr = window->Cast<WindowExpression>();
	window_expr.SetQualifiedName(agg_fn_expr.GetQualifiedName());
	window_expr.GetArgumentsMutable() = std::move(agg_fn_expr.GetArgumentsMutable());
	if (!window_expr.Distinct()) {
		window_expr.DistinctMutable() = agg_fn_expr.Distinct();
	}
	if (window_expr.Filter() && agg_fn_expr.Filter()) {
		// Two FILTER clauses: combine
		window_expr.FilterMutable() =
		    make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(window_expr.FilterMutable()),
		                                     std::move(agg_fn_expr.FilterMutable()));
	} else if (agg_fn_expr.Filter()) {
		//	One FILTER from the MACRO
		window_expr.FilterMutable() = std::move(agg_fn_expr.FilterMutable());
	}
	// An explicit ORDER BY in the macro body takes precedence over the caller's.
	if (agg_fn_expr.OrderBy() && !agg_fn_expr.OrderBy()->orders.empty()) {
		window_expr.ArgOrdersMutable() = std::move(agg_fn_expr.OrderByMutable()->orders);
	}

	// Replace the aggregate expression with the new window expression
	expr = std::move(window);
	return true;
}

MacroFunction &ExpressionBinder::UnfoldMacroExpression(const FunctionExpression &function,
                                                       ScalarMacroCatalogEntry &macro_func,
                                                       optional_ptr<const WindowExpression> window, idx_t depth,
                                                       unique_ptr<ParsedExpression> &result) {
	// validate the arguments and separate positional and default arguments
	vector<unique_ptr<ParsedExpression>> positional_arguments;
	InsertionOrderPreservingMap<unique_ptr<ParsedExpression>, Identifier, identifier_map_t<idx_t>> named_arguments;
	binder.lambda_bindings = lambda_bindings;
	auto bind_result = MacroFunction::BindMacroFunction(binder, macro_func.macros, macro_func.name, function,
	                                                    positional_arguments, named_arguments, depth, this);
	if (!bind_result.error.empty()) {
		if (window) {
			throw BinderException(*window, bind_result.error);
		}
		throw BinderException(function, bind_result.error);
	}
	auto &macro_def = macro_func.macros[bind_result.function_idx.GetIndex()]->Cast<ScalarMacroFunction>();

	auto new_macro_binding =
	    MacroFunction::CreateDummyBinding(macro_def, macro_func.name, positional_arguments, named_arguments);

	auto macro_body = macro_def.expression->Copy();
	// Select the aggregate from the original body. Qualification can move its owning slot.
	vector<reference<FunctionExpression>> aggregate_exprs;
	if (window) {
		FindAggregateExprs(*macro_body, aggregate_exprs);
		if (aggregate_exprs.size() != 1) {
			throw BinderException("Window function macro bodies must contain exactly one aggregate function");
		}
	}

	// Substitute before attaching the window so its clauses retain the caller's scope.
	{
		macro_binding = new_macro_binding.get();
		auto dummy_binder = Binder::CreateBinder(context);
		// a method call in the body may name a WITH clause macro
		dummy_binder->InheritScopedMacros(binder);
		dummy_binder->macro_binding = new_macro_binding.get();
		ExpressionBinder::QualifyColumnNames(*dummy_binder, macro_body);
		vector<identifier_set_t> lambda_params;
		ReplaceMacroParameters(macro_body, lambda_params);
	}
	if (!aggregate_exprs.empty()) {
		auto window_copy = window->Copy();
		if (!ApplyWindowToMacroAggregate(macro_body, aggregate_exprs[0], window_copy)) {
			throw InternalException("Window macro aggregate missing after parameter substitution");
		}
	}
	result = std::move(macro_body);
	return macro_def;
}

BindResult ExpressionBinder::BindMacro(const FunctionExpression &function, ScalarMacroCatalogEntry &macro_func,
                                       idx_t depth, optional_ptr<const WindowExpression> window) {
	auto stack_checker = StackCheck(function, 3);
	// expanding nested macros can take a long time, allow the query to be interrupted
	context.FastInterruptCheck();

	// unfold the macro expression
	unique_ptr<ParsedExpression> expr;
	auto &member = UnfoldMacroExpression(function, macro_func, window, depth, expr);
	if (function.IsCatalogOwned()) {
		// the body of a macro called from catalog-owned SQL is catalog-owned too
		Binder::MarkCatalogOwned(*expr);
	}

	// bind the unfolded macro
	auto result = BindExpression(*expr, depth);
	if (result.HasError()) {
		return result;
	}
	// enforce a declared RETURNS type by casting the member's result to it
	if (member.return_type.id() != LogicalTypeId::UNKNOWN) {
		result.expression =
		    BoundCastExpression::AddCastToType(context, std::move(result.expression), member.return_type);
	}
	return result;
}

} // namespace duckdb
