#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/function/table_function_input.hpp"
#include "duckdb/function/table/system_functions.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/logging.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings/logging.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_entries.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/function/table_function_input.hpp"

namespace duckdb {

class EnableLoggingBindData : public TableFunctionData {
public:
	EnableLoggingBindData() {
	}

	case_insensitive_map_t<Value> storage_config;
	LogConfig config;
	vector<string> log_types_to_set;
};

static void EnableLogging(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto bind_data = data.bind_data->Cast<EnableLoggingBindData>();

	auto &log_manager = context.db->GetLogManager();

	// warnings stop being printed in the CLI when they no longer reach the shell's sink
	static constexpr const char *SHELL_LOG_SINK = "shell_log_sink";
	static constexpr const char *DEPRECATED_SHELL_LOG_SINK = "shell_log_storage";
	const bool leaves_shell_sink = !StringUtil::CIEquals(bind_data.config.storage, SHELL_LOG_SINK) &&
	                               !StringUtil::CIEquals(bind_data.config.storage, DEPRECATED_SHELL_LOG_SINK);
	const bool drops_warnings = bind_data.config.level > LogLevel::LOG_WARNING || !bind_data.log_types_to_set.empty();
	if (StringUtil::CIEquals(log_manager.GetConfig().storage, SHELL_LOG_SINK) &&
	    (leaves_shell_sink || drops_warnings)) {
		DUCKDB_LOG_WARNING(context,
		                   "The logging settings have been changed so you may lose warnings printed in the CLI.\n"
		                   "To continue printing warnings to the console, set storage='shell_log_sink'.\n"
		                   "For more info see https://duckdb.org/docs/current/operations_manual/logging/overview.")
	}

	// other connections log meanwhile, so the manager applies the whole call under its lock
	log_manager.EnableLogging(*context.db, bind_data.config, bind_data.log_types_to_set, bind_data.storage_config);
}

//! Log types are registered by extensions when they are loaded, so an unknown type may just belong to an extension
//! that is not loaded yet
static void TryAutoloadLogTypeExtension(ClientContext &context, const string &log_type) {
	auto &db = *context.db;
	if (db.GetLogManager().LookupLogType(log_type)) {
		return;
	}
	ExtensionHelper::TryAutoloadFromEntry(db, Identifier(log_type), EXTENSION_LOG_TYPES);
}

static unique_ptr<FunctionData> BindEnableLogging(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() > 1) {
		throw InvalidInputException("EnableLogging: expected 0 or 1 parameter");
	}

	auto &config = DBConfig::GetConfig(context);
	config.CheckLock(EnableLogging::Name);
	config.CheckLock(EnabledLogTypes::Name);
	config.CheckLock(LoggingLevel::Name);
	config.CheckLock(LoggingMode::Name);
	config.CheckLock(LoggingSink::Name);

	auto result = make_uniq<EnableLoggingBindData>();

	bool storage_isset = false;

	for (const auto &param : input.named_parameters) {
		auto &key = param.first;
		if (key == "level") {
			if (param.second.IsNull()) {
				throw InvalidInputException("EnableLogging: level cannot be NULL");
			}
			result->config.level = EnumUtil::FromString<LogLevel>(param.second.ToString());
		} else if (key == "storage") {
			storage_isset = true;
			result->config.storage = param.second.ToString();
		} else if (key == "storage_config") {
			if (param.second.type().id() != LogicalTypeId::STRUCT) {
				throw InvalidInputException("EnableLogging: storage_config must be a struct");
			}
			auto &children = StructValue::GetChildren(param.second);
			for (idx_t i = 0; i < children.size(); i++) {
				result->storage_config[StructType::GetChildName(param.second.type(), i).GetIdentifierName()] =
				    children[i];
			}
		} else if (key == "storage_path") {
			result->storage_config["path"] = param.second;
		} else if (key == "storage_normalize") {
			result->storage_config["normalize"] = param.second;
		} else if (key == "storage_buffer_size") {
			result->storage_config["buffer_size"] = param.second;
		} else {
			throw InvalidInputException("EnableLogging: unknown named parameter: %s", param.first.c_str());
		}
	}

	// If the user didn't explicitly set storage=, infer it. A 'path' in storage_config (provided
	// either via storage_path= or storage_config={path:...}) implies file storage. Otherwise
	// preserve the currently configured storage so logging_sink isn't silently reset.
	if (!storage_isset) {
		if (result->storage_config.find("path") != result->storage_config.end()) {
			result->config.storage = LogConfig::FILE_STORAGE_NAME;
		} else {
			result->config.storage = context.db->GetLogManager().GetConfig().storage;
		}
	}

	// File logging requires a path, so a switch to file storage without one is refused before anything changes
	context.db->GetLogManager().VerifyFileSinkPath(result->config.storage, result->storage_config);

	// Process positional params
	if (!input.inputs.empty()) {
		if (input.inputs[0].type() == LogicalType::VARCHAR) {
			result->log_types_to_set.push_back(input.inputs[0].GetValue<string>());
		} else if (input.inputs[0].type() == LogicalType::LIST(LogicalType::VARCHAR)) {
			for (const auto &child : ListValue::GetChildren(input.inputs[0])) {
				result->log_types_to_set.push_back(child.GetValue<string>());
			}
		} else {
			throw BinderException("Unexpected type positional parameter to enable_logging");
		}
	}

	for (const auto &log_type : result->log_types_to_set) {
		TryAutoloadLogTypeExtension(context, log_type);
		// verify the log types before changing any of the logging settings
		if (!context.db->GetLogManager().LookupLogType(log_type)) {
			throw InvalidInputException("Unknown log type: '%s'", log_type);
		}
	}

	return_types.emplace_back(LogicalType::BOOLEAN);
	names.emplace_back("Success");

	return std::move(result);
}

//! Reset the logmanager to the defaults
static void DisableLogging(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	context.db->GetLogManager().SetEnableLogging(false);
}

//! Truncate the current log sink
static void TruncateLogs(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	context.db->GetLogManager().TruncateLogSink();
}

static unique_ptr<FunctionData> BindDisableLogging(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	DBConfig::GetConfig(context).CheckLock(EnableLogging::Name);
	return_types.emplace_back(LogicalType::BOOLEAN);
	names.emplace_back("Success");

	return std::move(make_uniq<EnableLoggingBindData>());
}

static unique_ptr<FunctionData> BindTruncateLogs(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types.emplace_back(LogicalType::BOOLEAN);
	names.emplace_back("Success");

	return make_uniq<EnableLoggingBindData>();
}

void EnableLoggingFun::RegisterFunction(BuiltinFunctions &set) {
	auto enable_fun = TableFunction("enable_logging", {}, EnableLogging, BindEnableLogging, nullptr, nullptr);

	enable_fun.GetSignature()
	    .AddArgs("args", LogicalType::ANY)
	    .AddKeywordOnly("level", LogicalType::VARCHAR, Value("INFO"))
	    .WithTypedKwargs("options", [](TypedKwargs &options) {
		    options.Add("storage", LogicalType::VARCHAR)
		        .Add("storage_config", LogicalType::ANY)
		        // forwarded to the storage_config struct as syntactic sugar
		        .Add("storage_path", LogicalType::VARCHAR)
		        .Add("storage_normalize", LogicalType::BOOLEAN)
		        .Add("storage_buffer_size", LogicalType::UBIGINT);
	    });

	// reconfigures the log storage per execution
	enable_fun.stability = FunctionStability::VOLATILE;
	set.AddFunction(enable_fun);

	auto disable_fun = TableFunction("disable_logging", {}, DisableLogging, BindDisableLogging, nullptr, nullptr);
	disable_fun.stability = FunctionStability::VOLATILE;
	set.AddFunction(disable_fun);

	auto truncate_fun = TableFunction("truncate_duckdb_logs", {}, TruncateLogs, BindTruncateLogs, nullptr, nullptr);
	truncate_fun.stability = FunctionStability::VOLATILE;
	set.AddFunction(truncate_fun);
}

} // namespace duckdb
