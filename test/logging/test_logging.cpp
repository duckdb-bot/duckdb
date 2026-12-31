#include "duckdb/function/table_function_input.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/log_sink.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/function/table_function_input.hpp"

#include <thread>

using namespace duckdb;

template <class SOURCE, typename FUN>
void LogSimpleCustomType(SOURCE &src, FUN f) {
	f("custom_type", src, "log-a-lot: 'simple with type'");
}

template <class SOURCE, typename FUN>
void LogFormatStringCustomType(SOURCE &src, FUN f) {
	f("custom_type", src, "log-a-lot: '%s'", "format with type");
}

#define TEST_ALL_LOG_MACROS(LOG_LEVEL, SOURCE, LOG_TYPE)                                                               \
	DUCKDB_LOG_INTERNAL(SOURCE, "default", LOG_LEVEL, "log-a-lot: 'simple'")                                           \
	DUCKDB_LOG_INTERNAL(SOURCE, "default", LOG_LEVEL, "log-a-lot: '%s'", "format")                                     \
	DUCKDB_LOG_INTERNAL(SOURCE, "default", LOG_LEVEL, string("log-a-lot: 'string type'"))                              \
	DUCKDB_LOG_INTERNAL(SOURCE, "custom_type", LOG_LEVEL, "log-a-lot: 'simple with type'")                             \
	DUCKDB_LOG_INTERNAL(SOURCE, "custom_type", LOG_LEVEL, "log-a-lot: '%s'", "format with type")                       \
	DUCKDB_LOG_INTERNAL(SOURCE, "custom_type", LOG_LEVEL, string("log-a-lot: 'string type with type'"))

// Tests all Logger function entrypoints at the specified log level with the specified enabled/disabled loggers
void test_logging(const string &minimum_level, const string &enabled_log_types, const string &disabled_log_types) {
	DuckDB db(nullptr);
	Connection con(db);

	duckdb::vector<Value> default_types = {"default", "default"};
	duckdb::vector<string> log_levels = {"TRACE", "DEBUG", "INFO", "WARNING", "ERROR", "FATAL"};
	auto minimum_level_index = std::find(log_levels.begin(), log_levels.end(), minimum_level) - log_levels.begin();

	REQUIRE_NO_FAIL(con.Query("set enable_logging=true;"));
	REQUIRE_NO_FAIL(con.Query("set logging_level='" + minimum_level + "';"));
	if (!enabled_log_types.empty()) {
		REQUIRE_NO_FAIL(con.Query("set enabled_log_types='" + enabled_log_types + "';"));
		REQUIRE_NO_FAIL(con.Query("set logging_mode='enable_selected';"));
	}
	if (!disabled_log_types.empty()) {
		REQUIRE_NO_FAIL(con.Query("set disabled_log_types='" + disabled_log_types + "';"));
		REQUIRE_NO_FAIL(con.Query("set logging_mode='disable_selected';"));
	}

	bool level_only = (enabled_log_types.empty() && disabled_log_types.empty());
	bool enabled_mode = !enabled_log_types.empty();
	bool disabled_mode = !disabled_log_types.empty();

	// Log all to global logger
	TEST_ALL_LOG_MACROS(LogLevel::LOG_TRACE, *db.instance, DatabaseInstance);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_DEBUG, *db.instance, DatabaseInstance);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_INFO, *db.instance, DatabaseInstance);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_WARNING, *db.instance, DatabaseInstance);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_ERROR, *db.instance, DatabaseInstance);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_FATAL, *db.instance, DatabaseInstance);

	// Log all to client context logger
	TEST_ALL_LOG_MACROS(LogLevel::LOG_TRACE, *con.context, ClientContext);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_DEBUG, *con.context, ClientContext);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_INFO, *con.context, ClientContext);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_WARNING, *con.context, ClientContext);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_ERROR, *con.context, ClientContext);
	TEST_ALL_LOG_MACROS(LogLevel::LOG_FATAL, *con.context, ClientContext);

	// Generate expected log messages
	duckdb::vector<Value> expected_types;
	duckdb::vector<Value> expected_messages;
	duckdb::vector<Value> expected_log_levels;
	idx_t num_runs = 2;
	idx_t num_log_levels = 6;

	for (idx_t i = 0; i < num_runs; i++) {
		for (idx_t j = minimum_level_index; j < num_log_levels; j++) {
			if (level_only ||
			    (enabled_mode && enabled_log_types.find(default_types[i].ToString()) != enabled_log_types.npos) ||
			    (disabled_mode && disabled_log_types.find(default_types[i].ToString()) == enabled_log_types.npos)) {
				expected_messages.push_back("log-a-lot: 'simple'");
				expected_messages.push_back("log-a-lot: 'format'");
				expected_messages.push_back("log-a-lot: 'string type'");
				expected_types.push_back(default_types[i]);
				expected_types.push_back(default_types[i]);
				expected_types.push_back(default_types[i]);
				expected_log_levels.push_back(Value(log_levels[j]));
				expected_log_levels.push_back(Value(log_levels[j]));
				expected_log_levels.push_back(Value(log_levels[j]));
			}

			if (level_only || (enabled_mode && enabled_log_types.find("custom_type") != enabled_log_types.npos) ||
			    (disabled_mode && disabled_log_types.find("custom_type") == enabled_log_types.npos)) {
				expected_messages.push_back("log-a-lot: 'simple with type'");
				expected_messages.push_back("log-a-lot: 'format with type'");
				expected_messages.push_back("log-a-lot: 'string type with type'");
				expected_types.push_back("custom_type");
				expected_types.push_back("custom_type");
				expected_types.push_back("custom_type");
				expected_log_levels.push_back(Value(log_levels[j]));
				expected_log_levels.push_back(Value(log_levels[j]));
				expected_log_levels.push_back(Value(log_levels[j]));
			}
		}
	}

	auto res = con.Query("SELECT type, log_level, message, from duckdb_logs where starts_with(message, 'log-a-lot:')");
	REQUIRE(CHECK_COLUMN(res, 0, expected_types));
	REQUIRE(CHECK_COLUMN(res, 1, expected_log_levels));
	REQUIRE(CHECK_COLUMN(res, 2, expected_messages));
}

// This tests
// - all log levels
// - all combinations of log levels and having either enabled_log_types or disabled_log_types
TEST_CASE("Test logging", "[logging][.]") {
	duckdb::vector<string> log_levels = {"TRACE", "DEBUG", "INFO", "WARNING", "ERROR", "FATAL"};
	for (const auto &level : log_levels) {
		// Test in regular mode without explicitly enabled or disabled loggers
		test_logging(level, "", "");

		// Test various combinations of enabled and disabled loggers
		test_logging(level, "custom_type,default", "");
		test_logging(level, "custom_type", "");
		test_logging(level, "", "default");
		test_logging(level, "", "custom_type,default");
	}
}

namespace {

class MutableLoggerTest : public MutableLogger {
public:
	using MutableLogger::MutableLogger;

	void SetLockedConfig(const LogConfig &new_config) {
		// Model a config update between the reader's atomic checks and lock acquisition.
		lock_guard<mutex> guard(lock);
		config = new_config;
	}
};

} // namespace

TEST_CASE("Mutable logger rechecks configuration under the lock", "[logging]") {
	DuckDB db(nullptr);
	LoggingContext context(LogContextScope::DATABASE);
	LogConfig config;
	config.enabled = true;
	config.mode = LogMode::ENABLE_SELECTED;
	config.level = LogLevel::LOG_INFO;
	config.enabled_log_types.insert(DefaultLogType::NAME);
	MutableLoggerTest logger(config, context, db.instance->GetLogManager());

	SECTION("Logging mode switches to level only") {
		config.mode = LogMode::LEVEL_ONLY;
		config.enabled_log_types.clear();
		logger.SetLockedConfig(config);
		REQUIRE(logger.ShouldLog(FileSystemLogType::NAME, LogLevel::LOG_INFO));
	}
	SECTION("Logging becomes disabled") {
		config.enabled = false;
		logger.SetLockedConfig(config);
		REQUIRE_FALSE(logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_INFO));
	}
	SECTION("Minimum log level increases") {
		config.level = LogLevel::LOG_WARNING;
		logger.SetLockedConfig(config);
		REQUIRE_FALSE(logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_INFO));
	}
	SECTION("Logging mode switches to the exclusion list") {
		config.mode = LogMode::DISABLE_SELECTED;
		config.enabled_log_types.clear();
		config.disabled_log_types.insert(DefaultLogType::NAME);
		logger.SetLockedConfig(config);
		REQUIRE_FALSE(logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_INFO));
		REQUIRE(logger.ShouldLog(FileSystemLogType::NAME, LogLevel::LOG_INFO));
	}
}

struct TestLoggingData : public LocalTableFunctionState {
	explicit TestLoggingData(ExecutionContext &context_p) : context(context_p) {};
	ExecutionContext &context;
};

static duckdb::unique_ptr<LocalTableFunctionState>
TestLoggingInitLocal(ExecutionContext &context, TableFunctionInitInput &input, GlobalTableFunctionState *global_state) {
	return make_uniq<TestLoggingData>(context);
}

static duckdb::unique_ptr<FunctionData> TestLoggingBind(ClientContext &context, TableFunctionBindInput &input,
                                                        duckdb::vector<LogicalType> &return_types,
                                                        duckdb::vector<Identifier> &names) {
	names.emplace_back("value");
	return_types.emplace_back(LogicalType::INTEGER);

	return make_uniq<TableFunctionData>();
}

static void TestLoggingFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &local_state = data_p.local_state->Cast<TestLoggingData>();
	DUCKDB_LOG_INTERNAL(local_state.context, "duckdb.", LogLevel::LOG_INFO, "thread_logger");
}

// This test the thread context logger
TEST_CASE("Test thread context logger", "[logging][.]") {
	DuckDB db(nullptr);
	Connection con(db);

	duckdb::TableFunction tf("test_thread_logger", {}, TestLoggingFunction, TestLoggingBind, nullptr,
	                         TestLoggingInitLocal);
	ExtensionInfo extension_info {};
	ExtensionActiveLoad load_info {*db.instance, extension_info, "log_test_extension", ""};
	ExtensionLoader loader {load_info};
	loader.RegisterFunction(tf);

	REQUIRE_NO_FAIL(con.Query("set enable_logging=true;"));

	// Run our dummy table function to call the thread local logger
	REQUIRE_NO_FAIL(con.Query("FROM test_thread_logger()"));

	auto res = con.Query("SELECT scope, message, from duckdb_logs where starts_with(message, 'thread_logger')");
	REQUIRE(CHECK_COLUMN(res, 0, {"THREAD"}));
	REQUIRE(CHECK_COLUMN(res, 1, {"thread_logger"}));
}

static void CheckConcurrentLoggerCopies(idx_t iterations) {
	DuckDB db(nullptr);
	Connection con(db);

	atomic<bool> finished {false};
	atomic<idx_t> copies {0};
	std::thread reader([&]() {
		while (!finished) {
			auto logger = con.context->GetContext().GetLoggerPtr();
			logger->ShouldLog("QueryLog", LogLevel::LOG_INFO);
			copies++;
		}
	});

	bool success = true;
	for (idx_t i = 0; i < iterations || copies < iterations; i++) {
		success = success && !con.Query("SELECT 42")->HasError();
	}
	finished = true;
	reader.join();
	REQUIRE(success);
}

TEST_CASE("Test copying the connection logger while statements replace it", "[logging]") {
	CheckConcurrentLoggerCopies(256);
}

TEST_CASE("Stress copying the connection logger while statements replace it", "[logging][.]") {
	CheckConcurrentLoggerCopies(5000);
}

// Testing pluggable log sink
class MyLogSink : public LogSink {
public:
	void WriteLogEntry(timestamp_t timestamp, LogLevel level, const string &log_type, const string &log_message,
	                   const RegisteredLoggingContext &context) override {
		log_store.insert(log_message);
	};
	void WriteLogEntries(DataChunk &chunk, const RegisteredLoggingContext &context) override {};
	void Flush(LoggingTargetTable table) override {};
	void FlushAll() override {};
	bool IsEnabled(LoggingTargetTable table) override {
		return table == LoggingTargetTable::ALL_LOGS;
	}
	const string GetSinkName() override {
		return "MyLogSink";
	}

	unordered_set<string> log_store;
};

TEST_CASE("Test pluggable log sink", "[logging][.]") {
	DuckDB db(nullptr);
	Connection con(db);

	auto my_log_sink = make_shared_ptr<MyLogSink>();

	duckdb::shared_ptr<LogSink> base_ptr = my_log_sink;
	db.instance->GetLogManager().RegisterLogSink("my_log_sink", base_ptr);

	REQUIRE_NO_FAIL(con.Query("set enable_logging=true;"));
	REQUIRE_NO_FAIL(con.Query("set logging_sink='my_log_sink';"));

	REQUIRE_NO_FAIL(con.Query("select write_log('HELLO, BRO');"));

	REQUIRE(my_log_sink->log_store.find("HELLO, BRO") != my_log_sink->log_store.end());
}

TEST_CASE("Test log sink registration names", "[logging]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &log_manager = db.instance->GetLogManager();

	// the built-in names cannot be taken
	duckdb::shared_ptr<LogSink> sink = make_shared_ptr<MyLogSink>();
	REQUIRE(!log_manager.RegisterLogSink("stdout", sink));
	REQUIRE(!log_manager.RegisterLogSink("Memory", sink));

	// a sink registers under its lowercased name, which is what SET logging_sink and the listing use
	REQUIRE(log_manager.RegisterLogSink("MyCustomStorage", sink));
	REQUIRE(!log_manager.RegisterLogSink("mycustomstorage", sink));
	auto result = con.Query("SELECT name FROM duckdb_log_sink_types() WHERE extension_name IS NULL ORDER BY name");
	REQUIRE(CHECK_COLUMN(result, 0, {"file", "memory", "mycustomstorage", "stdout"}));
	REQUIRE_NO_FAIL(con.Query("set logging_sink='MyCustomStorage';"));
}

//! Fails the writes or the syncs of the log files with fail_name in their path
class FailingLogFileSystem : public LocalFileSystem {
public:
	string fail_name;
	bool fail_sync = false;
	//! The bytes that still fit on the disk in a write that fails
	int64_t space_left = 0;
	//! Files have no size, like a named pipe
	bool is_pipe = false;

	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		if (!fail_sync && Fails(handle)) {
			LocalFileSystem::Write(handle, buffer, MinValue<int64_t>(space_left, nr_bytes));
			throw IOException("Could not write file \"%s\": No space left on device", handle.GetPath());
		}
		return LocalFileSystem::Write(handle, buffer, nr_bytes);
	}

	void FileSync(FileHandle &handle) override {
		if (fail_sync && Fails(handle)) {
			throw IOException("Could not fsync file \"%s\": No space left on device", handle.GetPath());
		}
		LocalFileSystem::FileSync(handle);
	}

	int64_t GetFileSize(FileHandle &handle) override {
		return is_pipe ? 0 : LocalFileSystem::GetFileSize(handle);
	}

private:
	bool Fails(FileHandle &handle) const {
		return !fail_name.empty() && StringUtil::Contains(handle.GetPath(), fail_name);
	}
};

TEST_CASE("Test file log sink with flushes that fail", "[logging]") {
	const auto disk_full = Catch::Matchers::Contains("No space left on device");
	idx_t test_number = 0;
	// a directory holds a file for the entries and one for their contexts, a csv file holds both
	for (string path_suffix : {"", ".csv"}) {
		for (idx_t buffer_size : {0, 1, 2048}) {
			for (int64_t space_left : {0, 10, -1}) {
				auto file_system = make_uniq<FailingLogFileSystem>();
				auto &log_fs = *file_system;
				log_fs.space_left = space_left;
				log_fs.fail_sync = space_left < 0;
				DBConfig config;
				config.file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
				DuckDB db(nullptr, &config);
				Connection con(db);
				auto &log_manager = db.instance->GetLogManager();
				auto path = TestCreatePath("failed_log_flush_" + to_string(test_number++) + path_suffix);
				REQUIRE_NO_FAIL(con.Query("CALL enable_logging('', storage='file', storage_config={'path': '" + path +
				                          "', 'buffer_size': " + to_string(buffer_size) + "})"));

				auto log = [&](const string &message) {
					DUCKDB_LOG_INFO(*db.instance, message);
					log_manager.Flush();
				};
				// a long message does not fit in the buffer of the file
				const string padding(10000, 'x');
				log_fs.fail_name = "failed_log_flush";
				REQUIRE_THROWS_WITH(log("1"), disk_full);
				REQUIRE_THROWS_WITH(log_manager.Flush(), disk_full);
				log_fs.fail_name = "";
				log("2");
				log_fs.fail_name = "failed_log_flush";
				REQUIRE_THROWS_WITH(log("3" + padding), disk_full);
				REQUIRE_THROWS_WITH(log("not stored when the buffer is full"), disk_full);
				log_fs.fail_name = "";
				log("4");
				auto result = con.Query("SELECT left(message, 1), count(*), max(length(message)) FROM duckdb_logs "
				                        "WHERE message NOT LIKE 'not%' GROUP BY ALL ORDER BY ALL");
				REQUIRE(CHECK_COLUMN(result, 0, {"1", "2", "3", "4"}));
				REQUIRE(CHECK_COLUMN(result, 1, {1, 1, 1, 1}));
				REQUIRE(CHECK_COLUMN(result, 2, {1, 1, 10001, 1}));
				result = con.Query("SELECT count(*) FROM duckdb_logs WHERE message LIKE 'not%'");
				REQUIRE(CHECK_COLUMN(result, 0, {buffer_size > 1 ? 1 : 0}));
				// every file still starts with its header
				result = con.Query("SELECT bool_and(content LIKE 'context_id,%') FROM read_text('" + path +
				                   (path_suffix.empty() ? "/*.csv" : "") + "')");
				REQUIRE(CHECK_COLUMN(result, 0, {true}));

				// the entries that were not written are truncated as well
				log_fs.fail_name = "failed_log_flush";
				REQUIRE_THROWS_WITH(log("5" + padding), disk_full);
				log_manager.TruncateLogSink();
				REQUIRE_THROWS_WITH(log("6"), disk_full);
				log_fs.fail_name = "";
				log("7");
				result = con.Query("SELECT message, count(*) FROM duckdb_logs GROUP BY ALL ORDER BY ALL");
				REQUIRE(CHECK_COLUMN(result, 0, {"6", "7"}));
				REQUIRE(CHECK_COLUMN(result, 1, {1, 1}));
			}
		}
	}
}

TEST_CASE("Test file log sink with contexts that cannot be written", "[logging]") {
	const auto disk_full = Catch::Matchers::Contains("No space left on device");
	auto file_system = make_uniq<FailingLogFileSystem>();
	auto &log_fs = *file_system;
	DBConfig config;
	config.file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto &log_manager = db.instance->GetLogManager();
	REQUIRE_NO_FAIL(con.Query("CALL enable_logging('', storage='file', storage_config={'path': '" +
	                          TestCreatePath("failed_log_context") + "', 'buffer_size': 1})"));

	auto first = log_manager.CreateLogger(LoggingContext(LogContextScope::CONNECTION));
	auto second = log_manager.CreateLogger(LoggingContext(LogContextScope::THREAD));
	log_fs.fail_name = "duckdb_log_contexts";
	REQUIRE_THROWS_WITH(first->WriteLog("", LogLevel::LOG_INFO, "first"), disk_full);
	REQUIRE_THROWS_WITH(second->WriteLog("", LogLevel::LOG_INFO, "not stored"), disk_full);
	log_fs.fail_name = "";
	second->WriteLog("", LogLevel::LOG_INFO, "second");
	auto result = con.Query("SELECT message, scope FROM duckdb_logs ORDER BY ALL");
	REQUIRE(CHECK_COLUMN(result, 0, {"first", "second"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"CONNECTION", "THREAD"}));
}

TEST_CASE("Test file log sink with a file that has no size", "[logging]") {
	auto file_system = make_uniq<FailingLogFileSystem>();
	auto &log_fs = *file_system;
	DBConfig config;
	config.file_system = make_uniq<VirtualFileSystem>(std::move(file_system));
	DuckDB db(nullptr, &config);
	Connection con(db);
	log_fs.is_pipe = true;
	REQUIRE_NO_FAIL(con.Query("CALL enable_logging('', storage='file', storage_config={'path': '" +
	                          TestCreatePath("log_without_size.csv") + "'})"));
	REQUIRE_NO_FAIL(con.Query("SELECT write_log('first', scope := 'database')"));
	REQUIRE_NO_FAIL(con.Query("SELECT write_log('second', scope := 'database')"));
	log_fs.is_pipe = false;
	auto result = con.Query("SELECT message FROM duckdb_logs ORDER BY ALL");
	REQUIRE(CHECK_COLUMN(result, 0, {"first", "second"}));
}

static bool ContainsMessage(const unordered_set<string> &messages, const string &needle) {
	for (auto &message : messages) {
		if (StringUtil::Contains(message, needle)) {
			return true;
		}
	}
	return false;
}

TEST_CASE("Test deprecated logging_storage setting and shell_log_storage sink name", "[logging]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &log_manager = db.instance->GetLogManager();

	// The first sink records the deprecation warnings, the second is registered under the name the shell uses
	auto warning_sink = make_shared_ptr<MyLogSink>();
	auto shell_sink = make_shared_ptr<MyLogSink>();
	duckdb::shared_ptr<LogSink> warning_ptr = warning_sink;
	duckdb::shared_ptr<LogSink> shell_ptr = shell_sink;
	REQUIRE(log_manager.RegisterLogSink("warning_sink", warning_ptr));
	REQUIRE(log_manager.RegisterLogSink("shell_log_sink", shell_ptr));

	REQUIRE_NO_FAIL(con.Query("set enable_logging=true;"));
	REQUIRE_NO_FAIL(con.Query("set logging_sink='warning_sink';"));
	REQUIRE(!ContainsMessage(warning_sink->log_store, "is deprecated"));

	// the deprecated setting reads and writes the same sink, and warns
	auto result = con.Query("select current_setting('logging_storage')");
	REQUIRE(CHECK_COLUMN(result, 0, {"warning_sink"}));
	REQUIRE_NO_FAIL(con.Query("set logging_storage='warning_sink';"));
	REQUIRE(ContainsMessage(warning_sink->log_store, "the logging_storage setting is deprecated: use logging_sink"));

	// the old name of the shell sink resolves to the new one, and warns
	REQUIRE(!ContainsMessage(warning_sink->log_store, "has been renamed"));
	REQUIRE_NO_FAIL(con.Query("set logging_sink='shell_log_storage';"));
	REQUIRE(ContainsMessage(warning_sink->log_store, "'shell_log_storage' has been renamed to 'shell_log_sink'"));
	REQUIRE(log_manager.GetConfig().storage == "shell_log_sink");
	REQUIRE_NO_FAIL(con.Query("select write_log('HELLO, RENAMED SINK');"));
	REQUIRE(shell_sink->log_store.find("HELLO, RENAMED SINK") != shell_sink->log_store.end());

	// same through enable_logging
	REQUIRE_NO_FAIL(con.Query("set logging_sink='warning_sink';"));
	warning_sink->log_store.clear();
	REQUIRE_NO_FAIL(con.Query("call enable_logging(storage = 'shell_log_storage');"));
	REQUIRE(ContainsMessage(warning_sink->log_store, "'shell_log_storage' has been renamed to 'shell_log_sink'"));
	REQUIRE(log_manager.GetConfig().storage == "shell_log_sink");
}

struct CorrectLogType : public LogType {
	static constexpr const char *NAME = "CorrectLogType";
	static constexpr LogLevel LEVEL = LogLevel::LOG_INFO;

	// Correctly using the unstructured type constructor for VARCHAR
	CorrectLogType() : LogType(NAME, LEVEL) {
	}

	template <typename... ARGS>
	static string ConstructLogMessage(const string &str, ARGS... params) {
		return StringUtil::Format(str, params...);
	}
};

constexpr LogLevel CorrectLogType::LEVEL;

TEST_CASE("Add LogType with VARCHAR type", "[logging][.]") {
	DuckDB db(nullptr);
	Connection con(db);

	LogManager &log_manager = db.instance->GetLogManager();

	REQUIRE_NOTHROW(log_manager.RegisterLogType(make_uniq<CorrectLogType>()));
}
