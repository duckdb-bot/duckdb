#include "duckdb/logging/log_type.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/common/algorithm.hpp"
#include "duckdb/logging/log_sink.hpp"
#include "duckdb/logging/file_system_logger.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/settings/logging.hpp"
#include "duckdb/common/local_file_system.hpp"

namespace duckdb {

struct DeprecatedLogSinkName {
	const char *old_name;
	const char *new_name;
};

static const DeprecatedLogSinkName DEPRECATED_LOG_SINK_NAMES[] = {{"shell_log_storage", "shell_log_sink"}};

//! Maps a deprecated sink name to its new name and warns. Call it without holding the LogManager lock
static string ResolveDeprecatedLogSinkName(DatabaseInstance &db, const string &sink_name) {
	for (auto &entry : DEPRECATED_LOG_SINK_NAMES) {
		if (StringUtil::CIEquals(sink_name, entry.old_name)) {
			DUCKDB_LOG_WARNING(db, "The log sink '%s' has been renamed to '%s', the old name is deprecated",
			                   entry.old_name, entry.new_name);
			return entry.new_name;
		}
	}
	return sink_name;
}

unique_ptr<Logger> LogManager::CreateLogger(const LoggingContext &context, bool thread_safe, bool mutable_settings) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	if (mutable_settings) {
		return make_uniq<MutableLogger>(*config, RegisterLoggingContextInternal(context), *this);
	}
	if (!thread_safe) {
		// TODO: implement ThreadLocalLogger and return it here
	}
	return CreateLoggerInternal(context, config);
}

unique_ptr<Logger> LogManager::CreateLogger(const LoggingContext &context, const LogConfigSnapshot &snapshot) {
	if (snapshot.config && snapshot.version == config_version.load()) {
		return CreateLoggerInternal(context, snapshot.config);
	}
	annotated_unique_lock<annotated_mutex> lck(lock);
	return CreateLoggerInternal(context, config);
}

unique_ptr<Logger> LogManager::CreateLogger(const LoggingContext &context, LogConfigSnapshot &snapshot) {
	if (!snapshot.config || snapshot.version != config_version.load()) {
		annotated_unique_lock<annotated_mutex> lck(lock);
		snapshot.config = config;
		snapshot.version = config_version.load();
	}
	return CreateLoggerInternal(context, snapshot.config);
}

unique_ptr<Logger> LogManager::CreateLoggerInternal(const LoggingContext &context,
                                                    const shared_ptr<const LogConfig> &logger_config) {
	if (!logger_config->enabled) {
		return make_uniq<NopLogger>(*this);
	}
	return make_uniq<ThreadSafeLogger>(logger_config, RegisterLoggingContextInternal(context), *this);
}

RegisteredLoggingContext LogManager::RegisterLoggingContext(const LoggingContext &context) {
	return RegisterLoggingContextInternal(context);
}

bool LogManager::IsBuiltInLogSinkName(const string &name) {
	auto lower_name = StringUtil::Lower(name);
	return lower_name == LogConfig::IN_MEMORY_STORAGE_NAME || lower_name == LogConfig::STDOUT_STORAGE_NAME ||
	       lower_name == LogConfig::FILE_STORAGE_NAME;
}

bool LogManager::RegisterLogSink(const string &name, shared_ptr<LogSink> &sink, const string &extension_name) {
	// SET logging_sink lowercases its value, so the registered name is lowercase too
	auto lower_name = StringUtil::Lower(name);
	annotated_unique_lock<annotated_mutex> lck(lock);
	if (IsBuiltInLogSinkName(lower_name) || registered_log_sinks.find(lower_name) != registered_log_sinks.end()) {
		return false;
	}
	registered_log_sinks.insert({lower_name, LogSinkRegistration {std::move(sink), extension_name}});
	return true;
}

vector<RegisteredLogSinkType> LogManager::GetLogSinkTypes() {
	annotated_unique_lock<annotated_mutex> lck(lock);
	vector<RegisteredLogSinkType> result;
	// the built-in sinks exist without being registered
	result.push_back(RegisteredLogSinkType {LogConfig::IN_MEMORY_STORAGE_NAME, string(), true});
	result.push_back(RegisteredLogSinkType {LogConfig::STDOUT_STORAGE_NAME, string(), true});
	result.push_back(RegisteredLogSinkType {LogConfig::FILE_STORAGE_NAME, string(), true});
	for (auto &entry : registered_log_sinks) {
		result.push_back(RegisteredLogSinkType {entry.first, entry.second.extension_name, false});
	}
	std::sort(result.begin(), result.end(),
	          [](const RegisteredLogSinkType &a, const RegisteredLogSinkType &b) { return a.name < b.name; });
	return result;
}

Logger &LogManager::GlobalLogger() {
	return *global_logger;
}

shared_ptr<Logger> LogManager::GlobalLoggerReference() {
	return global_logger;
}

void LogManager::Flush() {
	annotated_unique_lock<annotated_mutex> lck(lock);
	log_sink->FlushAll();
}

shared_ptr<LogSink> LogManager::GetLogSink() {
	annotated_unique_lock<annotated_mutex> lck(lock);
	return log_sink;
}

bool LogManager::CanScan(LoggingTargetTable table) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	return log_sink->CanScan(table);
}

LogManager::LogManager(DatabaseInstance &db, LogConfig config_p)
    : config(make_shared_ptr<const LogConfig>(std::move(config_p))), db_instance(db) {
	log_sink = make_uniq<InMemoryLogSink>(db);
}

LogManager::~LogManager() {
}

void LogManager::Initialize() {
	LoggingContext context(LogContextScope::DATABASE);
	global_logger = CreateLogger(context, true, true);

	RegisterDefaultLogTypes();
}

LogManager &LogManager::Get(ClientContext &context) {
	return context.db->GetLogManager();
}

RegisteredLoggingContext LogManager::RegisterLoggingContextInternal(const LoggingContext &context) {
	auto context_id = next_registered_logging_context_index++;
	if (context_id >= NumericLimits<idx_t>::Maximum() - 1) {
		throw InternalException("Ran out of available log context ids.");
	}
	return {context_id, context};
}

void LogManager::WriteLogEntry(timestamp_t timestamp, const char *log_type, LogLevel log_level, const char *log_message,
                               const RegisteredLoggingContext &context) {
	if (log_level == LogLevel::LOG_WARNING && Settings::Get<WarningsAsErrorsSetting>(db_instance)) {
		throw InvalidInputException(log_message);
	} else {
		annotated_unique_lock<annotated_mutex> lck(lock);
		log_sink->WriteLogEntry(timestamp, log_level, log_type, log_message, context);
	}
}

void LogManager::FlushCachedLogEntries(DataChunk &chunk, const RegisteredLoggingContext &context) {
	throw NotImplementedException("FlushCachedLogEntries");
}

void LogManager::VerifyFileSinkPath(const string &sink_name, const case_insensitive_map_t<Value> &sink_config) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	VerifyFileSinkPathInternal(sink_name, sink_config);
}

void LogManager::VerifyFileSinkPathInternal(const string &sink_name, const case_insensitive_map_t<Value> &sink_config) {
	if (StringUtil::Lower(sink_name) != LogConfig::FILE_STORAGE_NAME) {
		return;
	}
	// A file sink that is already active keeps its path, only a switch to one needs a path.
	if (StringUtil::Lower(config->storage) == LogConfig::FILE_STORAGE_NAME) {
		return;
	}
	auto path_entry = sink_config.find("path");
	bool has_usable_path =
	    path_entry != sink_config.end() && !path_entry->second.IsNull() && !path_entry->second.ToString().empty();
	if (!has_usable_path) {
		throw InvalidInputException(
		    "Cannot enable 'file' log storage without a valid path. Provide one via storage_path, "
		    "e.g. CALL enable_logging(storage='file', storage_path='mylog.csv');");
	}
}

void LogManager::EnableLogging(DatabaseInstance &db, const LogConfig &config_p, vector<string> &log_types,
                               case_insensitive_map_t<Value> &sink_config) {
	auto sink_name = ResolveDeprecatedLogSinkName(db, config_p.storage);

	// released behind the lock, as a memory sink frees its entries with it
	shared_ptr<LogSink> previous_sink;
	annotated_unique_lock<annotated_mutex> lck(lock);

	// another connection may have switched the sink since the call was bound
	VerifyFileSinkPathInternal(sink_name, sink_config);

	// other connections log and flush meanwhile, so the config is published once, with a sink that has its config
	auto new_config = config_p;
	if (log_types.empty()) {
		new_config.enabled = true;
		new_config.mode = LogMode::LEVEL_ONLY;
	} else {
		EnableStructuredLoggersInternal(new_config, log_types);
	}
	previous_sink = log_sink;
	auto previous_config = config;
	try {
		SetLogSinkInternal(db, new_config, sink_name);
		if (!sink_config.empty()) {
			log_sink->UpdateConfig(db, sink_config);
		}
		SetConfigInternal(std::move(new_config));
	} catch (...) {
		// the sink and the config of before, a sink that stays active keeps what it applied of its config
		log_sink = previous_sink;
		if (config != previous_config) {
			config = std::move(previous_config);
			config_version++;
		}
		throw;
	}
}

void LogManager::SetEnableLogging(bool enable) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	auto new_config = *config;
	new_config.enabled = enable;
	SetConfigInternal(std::move(new_config));
}

void LogManager::SetLogMode(LogMode mode) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	auto new_config = *config;
	new_config.mode = mode;
	SetConfigInternal(std::move(new_config));
}

void LogManager::SetLogLevel(LogLevel level) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	auto new_config = *config;
	new_config.level = level;
	SetConfigInternal(std::move(new_config));
}

void LogManager::SetEnabledLogTypes(optional_ptr<unordered_set<string>> enabled_log_types) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	auto new_config = *config;
	if (enabled_log_types) {
		new_config.enabled_log_types = *enabled_log_types;
	} else {
		new_config.enabled_log_types = {};
	}
	SetConfigInternal(std::move(new_config));
}

void LogManager::SetDisabledLogTypes(optional_ptr<unordered_set<string>> disabled_log_types) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	auto new_config = *config;
	if (disabled_log_types) {
		new_config.disabled_log_types = *disabled_log_types;
	} else {
		new_config.disabled_log_types = {};
	}
	SetConfigInternal(std::move(new_config));
}

void LogManager::SetLogSink(DatabaseInstance &db, const string &requested_sink_name) {
	auto sink_name = ResolveDeprecatedLogSinkName(db, requested_sink_name);

	annotated_unique_lock<annotated_mutex> lck(lock);
	// 'SET logging_sink' cannot supply the path that file sink requires, so reject the switch
	// here (active sink preserved) and point users at enable_logging instead of installing a
	// path-less sink that throws on every later flush.
	auto sink_name_to_lower = StringUtil::Lower(sink_name);
	if (sink_name_to_lower == LogConfig::FILE_STORAGE_NAME && config->storage != sink_name_to_lower) {
		throw InvalidConfigurationException(
		    "Cannot select 'file' log sink via 'SET logging_sink' because it requires a path. "
		    "Use CALL enable_logging(storage='file', storage_path='...') instead.");
	}
	auto new_config = *config;
	SetLogSinkInternal(db, new_config, sink_name);
	SetConfigInternal(std::move(new_config));
}

void LogManager::SetLogSinkInternal(DatabaseInstance &db, LogConfig &new_config, const string &sink_name) {
	auto sink_name_to_lower = StringUtil::Lower(sink_name);

	// keep the lowercased name, so that it is recognized when set again
	new_config.storage = sink_name_to_lower;
	if (config->storage == sink_name_to_lower) {
		return;
	}

	if (sink_name_to_lower == LogConfig::FILE_STORAGE_NAME) {
		if (VirtualFileSystem::Get(db).SubSystemIsDisabled("LocalFileSystem")) {
			throw InvalidConfigurationException("Can not enable file logging with the LocalFileSystem disabled");
		}
	}

	// Flush the old sink, we are going to replace it.
	log_sink->FlushAll();

	if (sink_name_to_lower == LogConfig::IN_MEMORY_STORAGE_NAME) {
		log_sink = make_shared_ptr<InMemoryLogSink>(db);
	} else if (sink_name_to_lower == LogConfig::STDOUT_STORAGE_NAME) {
		log_sink = make_shared_ptr<StdOutLogSink>(db);
	} else if (sink_name_to_lower == LogConfig::FILE_STORAGE_NAME) {
		log_sink = make_shared_ptr<FileLogSink>(db);
	} else if (registered_log_sinks.find(sink_name_to_lower) != registered_log_sinks.end()) {
		log_sink = registered_log_sinks[sink_name_to_lower].sink;
	} else {
		throw InvalidInputException("Log sink '%s' is not yet registered", sink_name);
	}
}

void LogManager::EnableStructuredLoggersInternal(LogConfig &new_config, vector<string> &enabled_logger_types) {
	new_config.enabled_log_types.clear();

	LogLevel min_log_level = LogLevel::LOG_FATAL;

	for (const auto &enabled_logger_type : enabled_logger_types) {
		auto lookup = LookupLogTypeInternal(enabled_logger_type);
		if (!lookup) {
			throw InvalidInputException("Unknown log type: '%s'", enabled_logger_type);
		}

		new_config.enabled_log_types.insert(lookup->name);

		min_log_level = MinValue(min_log_level, lookup->level);
	}

	new_config.level = min_log_level;
	new_config.mode = LogMode::ENABLE_SELECTED;
	new_config.enabled = true;
}

void LogManager::TruncateLogSink() {
	annotated_unique_lock<annotated_mutex> lck(lock);
	log_sink->Truncate();
}

LogConfig LogManager::GetConfig() {
	annotated_unique_lock<annotated_mutex> lck(lock);
	return *config;
}

optional_ptr<const LogType> LogManager::LookupLogType(const string &type) {
	annotated_unique_lock<annotated_mutex> lck(lock);
	return LookupLogTypeInternal(type);
}

DUCKDB_API void RegisterDefaultLogTypes() {
}

optional_ptr<const LogType> LogManager::LookupLogTypeInternal(const string &type) {
	auto lookup = registered_log_types.find(type);
	if (lookup != registered_log_types.end()) {
		return *lookup->second;
	}
	return nullptr;
}

void LogManager::SetConfigInternal(LogConfig new_config) {
	config = make_shared_ptr<const LogConfig>(std::move(new_config));
	config_version++;
	global_logger->UpdateConfig(*config);
}

void LogManager::RegisterLogType(unique_ptr<LogType> type) {
	annotated_unique_lock<annotated_mutex> lck(lock);

	auto lookup = registered_log_types.find(type->name);
	if (lookup != registered_log_types.end()) {
		throw InvalidInputException("Registered log type '%s' already exists", type->name);
	}

	registered_log_types[type->name] = std::move(type);
}

vector<RegisteredLogType> LogManager::GetLogTypes() {
	annotated_unique_lock<annotated_mutex> lck(lock);
	vector<RegisteredLogType> result;
	for (auto &entry : registered_log_types) {
		auto &type = *entry.second;
		result.push_back(RegisteredLogType {type.name, type.level, type.is_structured, type.extension_name});
	}
	std::sort(result.begin(), result.end(),
	          [](const RegisteredLogType &a, const RegisteredLogType &b) { return a.name < b.name; });
	return result;
}

void LogManager::RegisterDefaultLogTypes() {
	RegisterLogType(make_uniq<DefaultLogType>());
	RegisterLogType(make_uniq<FileSystemLogType>());
	RegisterLogType(make_uniq<HTTPLogType>());
	RegisterLogType(make_uniq<QueryLogType>());
	RegisterLogType(make_uniq<PhysicalOperatorLogType>());
	RegisterLogType(make_uniq<MetricsLogType>());
	RegisterLogType(make_uniq<AdaptiveFilterLogType>());
	RegisterLogType(make_uniq<ParquetPrefetchLogType>());
	RegisterLogType(make_uniq<AsyncTaskScheduleLogType>());
	RegisterLogType(make_uniq<ReadAheadBudgetLogType>());
	RegisterLogType(make_uniq<ExternalFileCacheLogType>());
	RegisterLogType(make_uniq<ExternalResourceLogType>());
	RegisterLogType(make_uniq<ProgressVerificationLogType>());
}

} // namespace duckdb
