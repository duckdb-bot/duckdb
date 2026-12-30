#include "duckdb/execution/operator/persistent/physical_export.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parallel/meta_pipeline.hpp"
#include "duckdb/parallel/pipeline.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/catalog/dependency_manager.hpp"

#include <algorithm>
#include <sstream>

namespace duckdb {

void ReorderTableEntries(catalog_entry_vector_t &tables);

using duckdb::stringstream;

PhysicalExport::PhysicalExport(PhysicalPlan &physical_plan, vector<LogicalType> types, CopyFunction function,
                               unique_ptr<CopyInfo> info, idx_t estimated_cardinality,
                               unique_ptr<BoundExportData> exported_tables)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXPORT, std::move(types), estimated_cardinality),
      function(std::move(function)), info(std::move(info)), exported_tables(std::move(exported_tables)) {
}

namespace {

//! Storage before v2.0.0 reads lambdas back as arrows, which new SQL only accepts as the JSON operator
class StoredLambdaRewriter {
public:
	explicit StoredLambdaRewriter(ClientContext &context) : context(context), retriever(context) {
	}

	//! Gives the lambdas of a view or macro their keyword back, other entries cannot have lambdas
	void Rewrite(CreateInfo &info) {
		if (info.type == CatalogType::VIEW_ENTRY) {
			Rewrite(*info.Cast<CreateViewInfo>().query->node);
		} else if (info.type == CatalogType::MACRO_ENTRY || info.type == CatalogType::TABLE_MACRO_ENTRY) {
			for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
				if (macro->type == MacroType::TABLE_MACRO) {
					Rewrite(*macro->Cast<TableMacroFunction>().query_node);
				} else {
					Rewrite(*macro->Cast<ScalarMacroFunction>().expression);
				}
			}
		}
	}

private:
	void Rewrite(QueryNode &query) {
		reference_set_t<ParsedExpression> table_calls;
		ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
		    query, [](unique_ptr<ParsedExpression> &) {},
		    [&](TableRef &ref) {
			    if (ref.type == TableReferenceType::TABLE_FUNCTION) {
				    table_calls.insert(*ref.Cast<TableFunctionRef>().function);
			    }
		    },
		    [](QueryNode &) {});
		ParsedExpressionIterator::EnumerateAllQueryNodeChildren(query, [&](unique_ptr<ParsedExpression> &expr) {
			Rewrite(*expr, table_calls.find(*expr) != table_calls.end());
		});
	}

	void Rewrite(ParsedExpression &expr, bool is_table_call = false) {
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			Rewrite(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node);
		} else if (expr.GetExpressionClass() == ExpressionClass::FUNCTION && !is_table_call) {
			// no table function takes a lambda
			RewriteArguments(expr.Cast<FunctionExpression>());
		}
		ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { Rewrite(child); });
	}

	//! Turns the arrow that the called function binds as a lambda into a keyword lambda
	void RewriteArguments(FunctionExpression &call) {
		for (idx_t i = 0; i < call.GetArguments().size(); i++) {
			auto &argument = *call.GetArgumentsMutable()[i].GetExpressionMutable();
			if (argument.GetExpressionClass() != ExpressionClass::LAMBDA) {
				continue;
			}
			auto &lambda = argument.Cast<LambdaExpression>();
			if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::SINGLE_ARROW_STORAGE) {
				continue;
			}
			string error_message;
			lambda.ExtractColumnRefExpressions(error_message);
			if (error_message.empty() && TakesLambda(call.GetQualifiedName(), i)) {
				lambda.GetLambdaSyntaxTypeMutable() = LambdaSyntaxType::LAMBDA_KEYWORD;
			}
		}
	}

	//! Whether a call of this name binds the argument as a lambda. The arguments of a macro stay arrows, because only
	//! the expanded macro shows how it uses them.
	bool TakesLambda(const QualifiedName &name, idx_t argument_idx) {
		const QualifiedName function_name(name.Name());
		auto function = Catalog::GetSystemCatalog(context)
		                    .LookupEntry(retriever, LookupInfo(function_name), OnEntryNotFound::RETURN_NULL)
		                    .entry;
		if (!function || function->type != CatalogType::SCALAR_FUNCTION_ENTRY ||
		    !function->Cast<ScalarFunctionCatalogEntry>().functions.functions.front()->HasBindLambdaCallback()) {
			return false;
		}
		if (HasMacro(function_name) || Lookup(function_name) != function) {
			return false;
		}
		if (!name.Schema().empty()) {
			auto entry = Lookup(name);
			if (!entry && name.Catalog().empty()) {
				// a lone qualifier that is no schema can be a database
				entry = Lookup(QualifiedName(name.Schema(), Identifier(), name.Name()));
			}
			if (!entry) {
				// a method call has its first argument as the qualifier
				argument_idx++;
			} else if (entry != function) {
				return false;
			}
		}
		// the list functions take the list before the lambda
		return argument_idx == (function->name == "invoke" ? 0 : 1);
	}

	//! Whether any schema has a macro of this name. In the body of a macro it can hide the function, because the
	//! calling view decides where the names are looked up, and that can be a view of another database.
	bool HasMacro(const QualifiedName &name) {
		for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
			auto &catalog = database->GetCatalog();
			if (!catalog.IsDuckCatalog() || catalog.IsSystemCatalog()) {
				continue;
			}
			auto transaction = catalog.GetCatalogTransaction(context);
			for (auto &schema : catalog.GetSchemas(context)) {
				if (schema.get().LookupEntry(transaction, LookupInfo(name))) {
					return true;
				}
			}
		}
		return false;
	}

	static EntryLookupInfo LookupInfo(const QualifiedName &name) {
		return EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, name);
	}

	optional_ptr<CatalogEntry> Lookup(const QualifiedName &name) {
		return retriever.GetEntry(LookupInfo(name), OnEntryNotFound::RETURN_NULL);
	}

	ClientContext &context;
	CatalogEntryRetriever retriever;
};

} // namespace

static void WriteCatalogEntries(ClientContext &context, stringstream &ss, catalog_entry_vector_t &entries) {
	StoredLambdaRewriter lambda_rewriter(context);
	for (auto &entry : entries) {
		if (entry.get().internal) {
			continue;
		}
		auto create_info = entry.get().GetInfo();
		lambda_rewriter.Rewrite(*create_info);
		try {
			// the catalog is implied by the database the export is imported into - keep only the schema path
			create_info->StripCatalogQualification();
			auto to_string = create_info->ToString();
			ss << to_string;
		} catch (const NotImplementedException &) {
			ss << entry.get().ToSQL();
		}
		ss << '\n';
	}
	ss << '\n';
}

static void WriteStringStreamToFile(FileSystem &fs, stringstream &ss, const string &path) {
	auto ss_string = ss.str();
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW |
	                                    FileLockType::WRITE_LOCK);
	fs.Write(*handle, (void *)ss_string.c_str(), NumericCast<int64_t>(ss_string.size()));
	// Close explicitly: destroying the handle does not finalize a remote (e.g. S3 multipart) upload
	handle->Close();
	handle.reset();
}

static void WriteCopyStatement(FileSystem &fs, stringstream &ss, CopyInfo &info, ExportedTableData &exported_table) {
	ss << "COPY ";

	//! NOTE: The catalog is explicitly not set here
	auto table_name = exported_table.qualified_name;
	table_name.StripCatalog();
	auto file_path = StringUtil::Replace(exported_table.file_path, "\\", "/");
	ss << StringUtil::Format("%s FROM %s (", table_name.ToString(QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA),
	                         SQLString(file_path));
	// write the copy options
	ss << "FORMAT '" << info.format << "'";
	if (info.format == "csv") {
		info.options.erase("force_not_null");
		for (auto &not_null_column : exported_table.not_null_columns) {
			info.options["force_not_null"].push_back(not_null_column);
		}
		// empty strings are written as quoted empty values, which must not be read back as NULL
		if (info.options.find("allow_quoted_nulls") == info.options.end()) {
			ss << ", allow_quoted_nulls false";
		}
	}
	for (auto &copy_option : info.options) {
		if (copy_option.second.empty()) {
			// empty options are interpreted as TRUE
			copy_option.second.push_back(true);
		}
		ss << ", " << copy_option.first << " ";
		if (copy_option.second.size() == 1) {
			ss << copy_option.second[0].ToSQLString();
		} else {
			// For Lists
			ss << "(";
			for (idx_t i = 0; i < copy_option.second.size(); i++) {
				ss << copy_option.second[i].ToSQLString();
				if (i != copy_option.second.size() - 1) {
					ss << ", ";
				}
			}
			ss << ")";
		}
	}
	ss << ");" << '\n';
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
class ExportSourceState : public GlobalSourceState {
public:
	ExportSourceState() : finished(false) {
	}

	bool finished;
};

unique_ptr<GlobalSourceState> PhysicalExport::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<ExportSourceState>();
}

void PhysicalExport::ExtractEntries(ClientContext &context, vector<reference<SchemaCatalogEntry>> &schema_list,
                                    ExportEntries &result) {
	for (auto &schema_p : schema_list) {
		auto &schema = schema_p.get();
		auto &catalog = schema.ParentCatalog();
		if (catalog.IsSystemCatalog() || catalog.IsTemporaryCatalog()) {
			continue;
		}
		if (!schema.internal) {
			result.schemas.push_back(schema);
		}
		schema.Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			if (entry.type != CatalogType::TABLE_ENTRY) {
				result.views.push_back(entry);
			}
			if (entry.type == CatalogType::TABLE_ENTRY) {
				result.tables.push_back(entry);
			}
		});
		schema.Scan(context, CatalogType::SEQUENCE_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			result.sequences.push_back(entry);
		});
		schema.Scan(context, CatalogType::TYPE_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			result.custom_types.push_back(entry);
		});
		schema.Scan(context, CatalogType::INDEX_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			result.indexes.push_back(entry);
		});
		schema.Scan(context, CatalogType::MACRO_ENTRY, [&](CatalogEntry &entry) {
			if (!entry.internal && entry.type == CatalogType::MACRO_ENTRY) {
				result.macros.push_back(entry);
			}
		});
		schema.Scan(context, CatalogType::TABLE_MACRO_ENTRY, [&](CatalogEntry &entry) {
			if (!entry.internal && entry.type == CatalogType::TABLE_MACRO_ENTRY) {
				result.macros.push_back(entry);
			}
		});
	}
}

static void AddEntries(catalog_entry_vector_t &all_entries, catalog_entry_vector_t &to_add) {
	for (auto &entry : to_add) {
		all_entries.push_back(entry);
	}
	to_add.clear();
}

catalog_entry_vector_t PhysicalExport::GetNaiveExportOrder(ClientContext &context, Catalog &catalog) {
	// gather all catalog types to export
	ExportEntries entries;
	auto schema_list = catalog.GetSchemas(context);
	PhysicalExport::ExtractEntries(context, schema_list, entries);

	ReorderTableEntries(entries.tables);

	// order macro's by timestamp so nested macro's are imported nicely
	sort(entries.macros.begin(), entries.macros.end(),
	     [](const reference<CatalogEntry> &lhs, const reference<CatalogEntry> &rhs) {
		     return lhs.get().oid < rhs.get().oid;
	     });

	catalog_entry_vector_t catalog_entries;
	idx_t size = 0;
	size += entries.schemas.size();
	size += entries.custom_types.size();
	size += entries.sequences.size();
	size += entries.tables.size();
	size += entries.views.size();
	size += entries.indexes.size();
	size += entries.macros.size();
	catalog_entries.reserve(size);
	AddEntries(catalog_entries, entries.schemas);
	AddEntries(catalog_entries, entries.sequences);
	AddEntries(catalog_entries, entries.custom_types);
	AddEntries(catalog_entries, entries.tables);
	AddEntries(catalog_entries, entries.macros);
	AddEntries(catalog_entries, entries.views);
	AddEntries(catalog_entries, entries.indexes);
	return catalog_entries;
}

SourceResultType PhysicalExport::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                 OperatorSourceInput &input) const {
	auto &state = input.global_state.Cast<ExportSourceState>();
	if (state.finished) {
		return SourceResultType::FINISHED;
	}

	auto &ccontext = context.client;
	auto &fs = FileSystem::GetFileSystem(ccontext);

	auto &catalog = Catalog::GetCatalog(ccontext, info->GetQualifiedName().Catalog());

	catalog_entry_vector_t catalog_entries;
	catalog_entries = GetNaiveExportOrder(context.client, catalog);
	auto dependency_manager = catalog.GetDependencyManager();
	if (dependency_manager) {
		dependency_manager->ReorderEntries(catalog_entries, ccontext);
	}

	// write the schema.sql file
	stringstream ss;
	WriteCatalogEntries(ccontext, ss, catalog_entries);
	WriteStringStreamToFile(fs, ss, fs.JoinPath(info->file_path, "schema.sql"));

	// write the load.sql file
	// for every table, we write COPY INTO statement with the specified options
	stringstream load_ss;
	for (idx_t i = 0; i < exported_tables->data.size(); i++) {
		auto exported_table_info = exported_tables->data[i].table_data;
		WriteCopyStatement(fs, load_ss, *info, exported_table_info);
	}
	WriteStringStreamToFile(fs, load_ss, fs.JoinPath(info->file_path, "load.sql"));
	state.finished = true;

	return SourceResultType::FINISHED;
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
SinkResultType PhysicalExport::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	// nop
	return SinkResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// Pipeline Construction
//===--------------------------------------------------------------------===//
void PhysicalExport::BuildPipelines(Pipeline &current, MetaPipeline &meta_pipeline) {
	// EXPORT has an optional child
	// we only need to schedule child pipelines if there is a child
	auto &state = meta_pipeline.GetState();
	state.SetPipelineSource(current, *this);
	if (children.empty()) {
		return;
	}
	PhysicalOperator::BuildPipelines(current, meta_pipeline);
}

vector<const_reference<PhysicalOperator>> PhysicalExport::GetSources() const {
	return {*this};
}

} // namespace duckdb
