#include "test_capi_v2.hpp"

#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <future>

// ---------------------------------------------------------------------------
// V2 options: values written and read by name on an instance, connection or
// context, and described by a descriptor handle. Scope enforcement reuses
// PhysicalSet::GetSettingScope so error messages are DuckDB's own.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

// A VARCHAR value holding SQL `SET` text.
struct TextValue {
	TextValue(duckdb_v2_factory_handle factory, const std::string_view *text) {
		REQUIRE(duckdb_v2_value_create_varchar(factory, text->data(), text->size(), &value, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
	}
	~TextValue() {
		duckdb_v2_value_destroy(&value);
	}
	duckdb_v2_value_handle value = nullptr;
};

// The value of a setting in `config`, rendered as text, plus the scope it was read from.
std::string Setting(duckdb_v2_config_handle config, std::string_view name,
                    DUCKDB_V2_SETTING_SCOPE *out_scope = nullptr) {
	duckdb_v2_value_handle value = nullptr;
	DUCKDB_V2_SETTING_SCOPE scope = DUCKDB_V2_SETTING_SCOPE_DEFAULT;
	REQUIRE(duckdb_v2_config_get_option_value(config, name.data(), name.size(), &value, &scope, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	auto result = Render(value);
	duckdb_v2_value_destroy(&value);
	if (out_scope) {
		*out_scope = scope;
	}
	return result;
}

// What the exec callback read through the context.
struct OptionProbe {
	std::string setting;
	DUCKDB_V2_SETTING_SCOPE scope = DUCKDB_V2_SETTING_SCOPE_DEFAULT;
	idx_t count = 0;
	DUCKDB_V2_ERROR unknown_rc = DUCKDB_V2_ERROR_NONE;
	DUCKDB_V2_ERROR by_index_rc = DUCKDB_V2_ERROR_NONE;
} option_probe;

void OptionProbeExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                     duckdb_v2_error_info_handle *err) {
	duckdb_v2_config_handle config = nullptr;
	if (duckdb_v2_context_get_config(context, &config, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	duckdb_v2_option_handle opt = nullptr;
	std::string_view name_str = "max_execution_time";
	duckdb_v2_value_handle value = nullptr;
	DUCKDB_V2_SETTING_SCOPE scope = DUCKDB_V2_SETTING_SCOPE_DEFAULT;
	if (duckdb_v2_config_get_option_value(config, name_str.data(), name_str.size(), &value, &scope, err) !=
	    DUCKDB_V2_ERROR_NONE) {
		return;
	}
	option_probe.setting = Render(value);
	option_probe.scope = scope;
	duckdb_v2_value_destroy(&value);

	if (duckdb_v2_config_get_option_count(config, &option_probe.count, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	std::string_view name_str2 = "no_such_option";
	option_probe.unknown_rc =
	    duckdb_v2_config_get_option_by_name(config, name_str2.data(), name_str2.size(), &opt, nullptr);
	option_probe.by_index_rc = duckdb_v2_config_get_option_by_index(config, 0, &opt, nullptr);
	duckdb_v2_option_destroy(&opt);

	duckdb_v2_vector_handle out = nullptr;
	void *raw = nullptr;
	if (duckdb_v2_scalar_function_exec_get_result(info, &out, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(out, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	static_cast<int32_t *>(raw)[0] = 1;
}

void RegisterOptionProbe(EnvFixture &fx) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "probe_option";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, OptionProbeExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&integer);
}

} // namespace

TEST_CASE("V2 db option: set + get round-trip", "[capi_v2][db][option]") {
	EnvFixture fx;

	// Read the default before mutating so we can compare against it.
	auto default_value = Setting(fx.instance_config, "memory_limit");
	std::string_view name_str = "memory_limit";
	std::string_view setting_str = "1GB";
	REQUIRE(duckdb_v2_config_set_option_value(fx.instance_config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value,
	                                          DUCKDB_V2_SETTING_SCOPE_DEFAULT, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto after = Setting(fx.instance_config, "memory_limit");
	REQUIRE(!after.empty());
	REQUIRE(after != default_value); // mutation visible
	// ... and visible to a connection, as a GLOBAL write.
	REQUIRE(Setting(fx.config, "memory_limit") == after);
}

TEST_CASE("V2 db option: get populates description and aliases", "[capi_v2][db][option]") {
	EnvFixture fx;

	duckdb_v2_option_handle opt = nullptr;
	std::string_view name_str = "memory_limit";
	REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str.data(), name_str.size(), &opt, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);

	// "memory_limit" is an alias; the canonical name is "max_memory", and the alias list carries "memory_limit".
	const char *name = nullptr;
	idx_t name_length = 0;
	duckdb_v2_option_get_name(opt, &name, &name_length, nullptr);
	REQUIRE(std::string_view(name, name_length) == "max_memory");
	idx_t alias_count = 0;
	duckdb_v2_option_get_alias_count(opt, &alias_count, nullptr);
	bool has_memory_limit = false;
	for (idx_t i = 0; i < alias_count; i++) {
		const char *alias = nullptr;
		idx_t alias_length = 0;
		duckdb_v2_option_get_alias(opt, i, &alias, &alias_length, nullptr);
		if (std::string_view(alias, alias_length) == "memory_limit") {
			has_memory_limit = true;
			break;
		}
	}
	REQUIRE(has_memory_limit);

	const char *desc = nullptr;
	idx_t desc_length = 0;
	duckdb_v2_option_get_description(opt, &desc, &desc_length, nullptr);
	REQUIRE(desc != nullptr);
	REQUIRE(desc_length != 0);

	duckdb_v2_option_destroy(&opt);

	// The supported scopes are reported; allow_community_extensions can only be written GLOBAL.
	std::string_view name_str2 = "allow_community_extensions";
	REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str2.data(), name_str2.size(), &opt,
	                                            nullptr) == DUCKDB_V2_ERROR_NONE);
	bool supported = false;
	REQUIRE(duckdb_v2_option_supports_scope(opt, DUCKDB_V2_SETTING_SCOPE_GLOBAL, &supported, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(supported);
	REQUIRE(duckdb_v2_option_supports_scope(opt, DUCKDB_V2_SETTING_SCOPE_SESSION, &supported, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE_FALSE(supported);
	DUCKDB_V2_SETTING_SCOPE scope = DUCKDB_V2_SETTING_SCOPE_DEFAULT;
	REQUIRE(duckdb_v2_option_get_default_scope(opt, &scope, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(scope == DUCKDB_V2_SETTING_SCOPE_GLOBAL);
	duckdb_v2_option_destroy(&opt);

	// max_execution_time can be written at either scope, and a bare SET writes the session.
	std::string_view name_str3 = "max_execution_time";
	REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str3.data(), name_str3.size(), &opt,
	                                            nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_option_supports_scope(opt, DUCKDB_V2_SETTING_SCOPE_GLOBAL, &supported, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(supported);
	REQUIRE(duckdb_v2_option_supports_scope(opt, DUCKDB_V2_SETTING_SCOPE_SESSION, &supported, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(supported);
	REQUIRE(duckdb_v2_option_get_default_scope(opt, &scope, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(scope == DUCKDB_V2_SETTING_SCOPE_SESSION);
	duckdb_v2_option_destroy(&opt);
}

TEST_CASE("V2 db option: get unknown name errors", "[capi_v2][db][option]") {
	EnvFixture fx;
	duckdb_v2_option_handle out = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	std::string_view name_str = "this_option_does_not_exist";
	REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str.data(), name_str.size(), &out, &err) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(out == nullptr);
	REQUIRE(err != nullptr);
	duckdb_v2_error_info_destroy(&err);
}

TEST_CASE("V2 db option: get_option_count and get_option_by_index", "[capi_v2][db][option]") {
	EnvFixture fx;
	idx_t count = 0;
	REQUIRE(duckdb_v2_config_get_option_count(fx.instance_config, &count, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(count > 0);

	// Walk the first few entries — each should produce a populated handle.
	idx_t to_check = count < 5 ? count : 5;
	for (idx_t i = 0; i < to_check; i++) {
		duckdb_v2_option_handle opt = nullptr;
		REQUIRE(duckdb_v2_config_get_option_by_index(fx.instance_config, i, &opt, nullptr) == DUCKDB_V2_ERROR_NONE);
		const char *name = nullptr;
		idx_t name_length = 0;
		duckdb_v2_option_get_name(opt, &name, &name_length, nullptr);
		REQUIRE(name != nullptr);
		REQUIRE(name_length != 0);
		duckdb_v2_option_destroy(&opt);
	}

	duckdb_v2_option_handle out_of_range = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	REQUIRE(duckdb_v2_config_get_option_by_index(fx.instance_config, count + 100, &out_of_range, &err) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_destroy(&err);
}

TEST_CASE("V2 db option: set rejects an unparseable setting and a null value", "[capi_v2][db][option]") {
	EnvFixture fx;
	duckdb_v2_error_info_handle err = nullptr;
	std::string_view name_str = "threads";
	std::string_view setting_str = "lots";
	REQUIRE(duckdb_v2_config_set_option_value(fx.instance_config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value,
	                                          DUCKDB_V2_SETTING_SCOPE_DEFAULT, &err) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(err != nullptr);
	duckdb_v2_error_info_destroy(&err);
	// A null value is caught up front.
	REQUIRE(duckdb_v2_config_set_option_value(fx.instance_config, name_str.data(), name_str.size(), nullptr,
	                                          DUCKDB_V2_SETTING_SCOPE_DEFAULT,
	                                          nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
}

TEST_CASE("V2 conn option: set SESSION is invisible to other connections", "[capi_v2][conn][option]") {
	EnvFixture fx;
	duckdb_v2_connection_handle other = nullptr;
	duckdb_v2_connection_create(fx.instance, &other, nullptr);
	duckdb_v2_config_handle other_config = nullptr;
	duckdb_v2_connection_get_config(other, &other_config, nullptr);

	// max_execution_time is LOCAL_DEFAULT, so a LOCAL-scope write stays
	// session-local — perfect for this test.
	std::string_view name_str = "max_execution_time";
	std::string_view setting_str = "5000";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value,
	                                          DUCKDB_V2_SETTING_SCOPE_SESSION, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, "max_execution_time") == "5000");
	// The other connection sees the static default ("0"), not "5000".
	REQUIRE(Setting(other_config, "max_execution_time") != "5000");

	duckdb_v2_connection_destroy(&other);
}

TEST_CASE("V2 conn option: set GLOBAL is visible everywhere", "[capi_v2][conn][option]") {
	EnvFixture fx;
	duckdb_v2_connection_handle other = nullptr;
	duckdb_v2_connection_create(fx.instance, &other, nullptr);
	duckdb_v2_config_handle other_config = nullptr;
	duckdb_v2_connection_get_config(other, &other_config, nullptr);

	std::string_view name_str = "memory_limit";
	std::string_view setting_str = "2GB";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value, DUCKDB_V2_SETTING_SCOPE_GLOBAL,
	                                          nullptr) == DUCKDB_V2_ERROR_NONE);

	auto fx_setting = Setting(fx.config, "memory_limit");
	REQUIRE(!fx_setting.empty());
	REQUIRE(fx_setting == Setting(other_config, "memory_limit"));       // GLOBAL write seen identically by both
	REQUIRE(fx_setting == Setting(fx.instance_config, "memory_limit")); // ... and by the database itself

	duckdb_v2_connection_destroy(&other);
}

TEST_CASE("V2 conn option: scope enforcement matches SQL", "[capi_v2][conn][option]") {
	EnvFixture fx;
	duckdb_v2_error_info_handle err = nullptr;

	// GLOBAL_ONLY × LOCAL: rejected. allow_community_extensions is GLOBAL_ONLY.
	std::string_view name_str = "allow_community_extensions";
	std::string_view setting_str = "false";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value,
	                                          DUCKDB_V2_SETTING_SCOPE_SESSION, &err) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_destroy(&err);
}

TEST_CASE("V2 conn option: DEFAULT scope mirrors bare SQL `SET`", "[capi_v2][conn][option]") {
	EnvFixture fx;
	// max_execution_time is LOCAL_DEFAULT → AUTOMATIC resolves to SESSION → write succeeds.
	std::string_view name_str = "max_execution_time";
	std::string_view setting_str = "5000";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value,
	                                          DUCKDB_V2_SETTING_SCOPE_DEFAULT, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, "max_execution_time") == "5000");
}

TEST_CASE("V2 conn option: unknown name errors", "[capi_v2][conn][option]") {
	EnvFixture fx;
	duckdb_v2_error_info_handle err = nullptr;
	std::string_view name_str = "no_such_option_xyz";
	std::string_view setting_str = "1";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value,
	                                          DUCKDB_V2_SETTING_SCOPE_DEFAULT, &err) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(err != nullptr);
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_option_handle opt = nullptr;
	REQUIRE(duckdb_v2_config_get_option_by_name(fx.config, name_str.data(), name_str.size(), &opt, &err) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(opt == nullptr);
	duckdb_v2_error_info_destroy(&err);
}

TEST_CASE("V2 db option: startup options are applied when the instance is created", "[capi_v2][db][option]") {
	duckdb_v2_environment_handle env = nullptr;
	duckdb_v2_environment_create(&env, nullptr);

	SECTION("a startup option is applied, under its canonical name or an alias") {
		duckdb_v2_instance_handle plain = nullptr;
		REQUIRE(duckdb_v2_instance_create(env, &plain, nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_config_handle plain_config = nullptr;
		duckdb_v2_instance_get_config(plain, &plain_config, nullptr);
		auto default_value = Setting(plain_config, "memory_limit");
		duckdb_v2_instance_destroy(&plain);

		StrArray names = {std::string_view("max_memory"), std::string_view("threads")};
		StrArray values = {std::string_view("2GB"), std::string_view("3")};
		duckdb_v2_instance_handle instance = nullptr;
		REQUIRE(duckdb_v2_instance_create_with_options(env, names.ptrs(), names.lengths(), values.ptrs(),
		                                               values.lengths(), 2, &instance,
		                                               nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_config_handle instance_config = nullptr;
		duckdb_v2_instance_get_config(instance, &instance_config, nullptr);
		auto applied = Setting(instance_config, "memory_limit");
		REQUIRE(applied != default_value);
		REQUIRE(Setting(instance_config, "threads") == "3");

		duckdb_v2_connection_handle conn = nullptr;
		duckdb_v2_connection_create(instance, &conn, nullptr);
		duckdb_v2_config_handle conn_config = nullptr;
		duckdb_v2_connection_get_config(conn, &conn_config, nullptr);
		REQUIRE(Setting(conn_config, "memory_limit") == applied);
		duckdb_v2_connection_destroy(&conn);
		duckdb_v2_instance_destroy(&instance);
	}

	SECTION("a construction-time option is accepted at creation and rejected after") {
		auto path = duckdb::TestCreatePath("v2_option_readonly.db");
		duckdb::DeleteDatabase(path);
		{
			duckdb_v2_instance_handle instance = nullptr;
			OpenInstance(env, std::string_view(path), &instance, nullptr);
			duckdb_v2_connection_handle conn = nullptr;
			duckdb_v2_connection_create(instance, &conn, nullptr);
			ExecSQL(conn, "CREATE TABLE t(i INTEGER)");
			duckdb_v2_connection_destroy(&conn);
			duckdb_v2_instance_destroy(&instance);
		}

		StrArray names = {"access_mode"};
		StrArray values = {"READ_ONLY"};
		duckdb_v2_instance_handle instance = nullptr;
		REQUIRE(duckdb_v2_instance_create_with_options(env, names.ptrs(), names.lengths(), values.ptrs(),
		                                               values.lengths(), 1, &instance,
		                                               nullptr) == DUCKDB_V2_ERROR_NONE);
		auto path_str = std::string_view(path);
		REQUIRE(duckdb_v2_instance_attach(instance, nullptr, 0, path_str.data(), path_str.size(), nullptr, true,
		                                  nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_connection_handle conn = nullptr;
		duckdb_v2_connection_create(instance, &conn, nullptr);

		duckdb_v2_result_handle r = nullptr;
		duckdb_v2_error_info_handle err = nullptr;
		REQUIRE(Query(conn, "INSERT INTO t VALUES (1)", &r, &err) != DUCKDB_V2_ERROR_NONE);
		duckdb_v2_error_info_destroy(&err);

		// Once the instance exists, access_mode can no longer change: the same error SET GLOBAL gives.
		duckdb_v2_config_handle instance_config = nullptr;
		duckdb_v2_instance_get_config(instance, &instance_config, nullptr);
		std::string_view access_mode = "access_mode";
		std::string_view read_write = "READ_WRITE";
		REQUIRE(duckdb_v2_config_set_option_value(instance_config, access_mode.data(), access_mode.size(),
		                                          TextValue(FactoryOf(conn), &read_write).value,
		                                          DUCKDB_V2_SETTING_SCOPE_DEFAULT,
		                                          &err) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(err != nullptr);
		duckdb_v2_error_info_destroy(&err);

		duckdb_v2_connection_destroy(&conn);
		duckdb_v2_instance_destroy(&instance);
		duckdb::DeleteDatabase(path);
	}

	SECTION("an option no one claims fails creation") {
		StrArray names = {"no_such_option_xyz"};
		StrArray values = {"1"};
		duckdb_v2_instance_handle instance = nullptr;
		duckdb_v2_error_info_handle err = nullptr;
		REQUIRE(duckdb_v2_instance_create_with_options(env, names.ptrs(), names.lengths(), values.ptrs(),
		                                               values.lengths(), 1, &instance, &err) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(instance == nullptr);
		REQUIRE(err != nullptr);
		const char *msg = nullptr;
		idx_t msg_length = 0;
		duckdb_v2_error_info_get_text(err, &msg, &msg_length);
		REQUIRE(std::string(msg, msg_length).find("no_such_option_xyz") != std::string::npos);
		duckdb_v2_error_info_destroy(&err);
	}

	SECTION("an option that needs a running instance is written through the config instead") {
		StrArray names = {"allowed_directories"};
		StrArray values = {"[]"};
		duckdb_v2_instance_handle instance = nullptr;
		REQUIRE(duckdb_v2_instance_create_with_options(env, names.ptrs(), names.lengths(), values.ptrs(),
		                                               values.lengths(), 1, &instance,
		                                               nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(instance == nullptr);
	}

	SECTION("malformed option arrays are rejected") {
		duckdb_v2_instance_handle instance = nullptr;
		StrArray names = {"threads"};
		StrArray values = {"2"};
		REQUIRE(duckdb_v2_instance_create_with_options(env, nullptr, nullptr, values.ptrs(), values.lengths(), 1,
		                                               &instance, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_instance_create_with_options(env, names.ptrs(), names.lengths(), nullptr, nullptr, 1,
		                                               &instance, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(instance == nullptr);
		// No options at all is the same as instance_create.
		REQUIRE(duckdb_v2_instance_create_with_options(env, nullptr, nullptr, nullptr, nullptr, 0, &instance,
		                                               nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_instance_destroy(&instance);
	}

	duckdb_v2_environment_destroy(&env);
}

TEST_CASE("V2 context option: read through a context inside a callback", "[capi_v2][context][option]") {
	EnvFixture fx;
	option_probe = OptionProbe {};
	RegisterOptionProbe(fx);
	std::string_view name_str = "max_execution_time";
	std::string_view setting_str = "4242";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &setting_str).value,
	                                          DUCKDB_V2_SETTING_SCOPE_SESSION, nullptr) == DUCKDB_V2_ERROR_NONE);

	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT probe_option()", &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);

	// The context sees the connection's LOCAL override, and the same option space.
	REQUIRE(option_probe.setting == "4242");
	REQUIRE(option_probe.scope == DUCKDB_V2_SETTING_SCOPE_SESSION);
	idx_t count = 0;
	duckdb_v2_config_get_option_count(fx.config, &count, nullptr);
	REQUIRE(option_probe.count == count);
	REQUIRE(option_probe.unknown_rc == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(option_probe.by_index_rc == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 option: descriptor accessors", "[capi_v2][option]") {
	EnvFixture fx;
	duckdb_v2_option_handle opt = nullptr;
	std::string_view name_str = "threads";
	REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str.data(), name_str.size(), &opt, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);

	SECTION("get_default_value is populated") {
		duckdb_v2_value_handle def = nullptr;
		REQUIRE(duckdb_v2_option_get_default_value(opt, &def, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(def != nullptr);
		duckdb_v2_value_destroy(&def);
	}

	SECTION("borrowed pointers stay stable across reads") {
		const char *first_name = nullptr;
		idx_t first_name_length = 0;
		const char *second_name = nullptr;
		idx_t second_name_length = 0;
		duckdb_v2_option_get_name(opt, &first_name, &first_name_length, nullptr);
		duckdb_v2_option_get_name(opt, &second_name, &second_name_length, nullptr);
		REQUIRE(std::string_view(first_name, first_name_length) == std::string_view(second_name, second_name_length));
		REQUIRE(std::string_view(first_name, first_name_length) == "threads");
	}

	SECTION("get_alias out-of-range surfaces a descriptive error") {
		const char *alias = nullptr;
		idx_t alias_length = 0;
		duckdb_v2_error_info_handle err = nullptr;
		REQUIRE(duckdb_v2_option_get_alias(opt, 99, &alias, &alias_length, &err) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(alias == nullptr);
		REQUIRE(err != nullptr);
		const char *msg = nullptr;
		idx_t msg_length = 0;
		duckdb_v2_error_info_get_text(err, &msg, &msg_length);
		REQUIRE(std::string(msg, msg_length).find("out of range") != std::string::npos);
		duckdb_v2_error_info_destroy(&err);
		// err == nullptr is tolerated on the failure path.
		REQUIRE(duckdb_v2_option_get_alias(opt, 99, &alias, &alias_length, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}

	SECTION("destroy nulls the slot and is safe to repeat") {
		REQUIRE(duckdb_v2_option_destroy(&opt) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(opt == nullptr);
		REQUIRE(duckdb_v2_option_destroy(&opt) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_option_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
	}

	SECTION("handles are independent") {
		duckdb_v2_option_handle other = nullptr;
		std::string_view name_str2 = "memory_limit";
		REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str2.data(), name_str2.size(), &other,
		                                            nullptr) == DUCKDB_V2_ERROR_NONE);
		duckdb_v2_option_destroy(&other);
		const char *still = nullptr;
		idx_t still_length = 0;
		REQUIRE(duckdb_v2_option_get_name(opt, &still, &still_length, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(std::string_view(still, still_length) == "threads");
	}

	duckdb_v2_option_destroy(&opt);
}

TEST_CASE("V2 option: accessor null-arg validation", "[capi_v2][option]") {
	EnvFixture fx;
	duckdb_v2_option_handle opt = nullptr;
	std::string_view name_str = "threads";
	REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str.data(), name_str.size(), &opt, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);

	SECTION("get_name rejects null option") {
		const char *out = nullptr;
		idx_t out_length = 0;
		REQUIRE(duckdb_v2_option_get_name(nullptr, &out, &out_length, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("get_name rejects null out_name") {
		REQUIRE(duckdb_v2_option_get_name(opt, nullptr, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("get_default_value rejects null option") {
		duckdb_v2_value_handle out = nullptr;
		REQUIRE(duckdb_v2_option_get_default_value(nullptr, &out, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("get_default_value rejects null out_value") {
		REQUIRE(duckdb_v2_option_get_default_value(opt, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("get_description rejects null option") {
		const char *out = nullptr;
		idx_t out_length = 0;
		REQUIRE(duckdb_v2_option_get_description(nullptr, &out, &out_length, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("supports_scope and get_default_scope reject null arguments") {
		bool supported = false;
		DUCKDB_V2_SETTING_SCOPE s = DUCKDB_V2_SETTING_SCOPE_DEFAULT;
		REQUIRE(duckdb_v2_option_supports_scope(nullptr, DUCKDB_V2_SETTING_SCOPE_GLOBAL, &supported, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_option_supports_scope(opt, DUCKDB_V2_SETTING_SCOPE_GLOBAL, nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_option_get_default_scope(nullptr, &s, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_option_get_default_scope(opt, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("get_alias_count rejects null option") {
		idx_t c;
		REQUIRE(duckdb_v2_option_get_alias_count(nullptr, &c, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("get_alias rejects null option") {
		const char *out = nullptr;
		idx_t out_length = 0;
		REQUIRE(duckdb_v2_option_get_alias(nullptr, 0, &out, &out_length, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	}
	SECTION("set_option / get_option reject null and malformed arguments") {
		std::string_view setting_str = "1";
		REQUIRE(duckdb_v2_config_set_option_value(
		            nullptr, name_str.data(), name_str.size(), TextValue(fx.factory, &setting_str).value,
		            DUCKDB_V2_SETTING_SCOPE_DEFAULT, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_config_set_option_value(
		            fx.instance_config, nullptr, 1, TextValue(fx.factory, &setting_str).value,
		            DUCKDB_V2_SETTING_SCOPE_DEFAULT, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_option_handle out = nullptr;
		REQUIRE(duckdb_v2_config_get_option_by_name(fx.instance_config, name_str.data(), name_str.size(), nullptr,
		                                            nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_config_set_option_value(
		            nullptr, name_str.data(), name_str.size(), TextValue(fx.factory, &setting_str).value,
		            DUCKDB_V2_SETTING_SCOPE_DEFAULT, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_config_get_option_by_name(fx.config, name_str.data(), name_str.size(), nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_config_get_option_by_name(nullptr, name_str.data(), name_str.size(), &out, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
	}

	duckdb_v2_option_destroy(&opt);
}

TEST_CASE("V2 option values report the scope they were read from", "[capi_v2][option]") {
	EnvFixture fx;
	DUCKDB_V2_SETTING_SCOPE scope = DUCKDB_V2_SETTING_SCOPE_DEFAULT;

	// An option nobody set reads as GLOBAL: its default.
	Setting(fx.config, "max_execution_time", &scope);
	REQUIRE(scope == DUCKDB_V2_SETTING_SCOPE_GLOBAL);

	// A session write is read back as SESSION by the connection, and leaves the instance's value alone.
	std::string_view name_str = "max_execution_time";
	std::string_view session = "5000";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &session).value, DUCKDB_V2_SETTING_SCOPE_SESSION,
	                                          nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, "max_execution_time", &scope) == "5000");
	REQUIRE(scope == DUCKDB_V2_SETTING_SCOPE_SESSION);
	REQUIRE(Setting(fx.instance_config, "max_execution_time", &scope) != "5000");
	REQUIRE(scope == DUCKDB_V2_SETTING_SCOPE_GLOBAL);

	// A GLOBAL write through a context reaches every connection.
	std::string_view global = "4242";
	REQUIRE(duckdb_v2_config_set_option_value(fx.config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &global).value, DUCKDB_V2_SETTING_SCOPE_GLOBAL,
	                                          nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_connection_handle other = nullptr;
	REQUIRE(duckdb_v2_connection_create(fx.instance, &other, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_config_handle other_config = nullptr;
	REQUIRE(duckdb_v2_connection_get_config(other, &other_config, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(other_config, "max_execution_time", &scope) == "4242");
	REQUIRE(scope == DUCKDB_V2_SETTING_SCOPE_GLOBAL);
	duckdb_v2_connection_destroy(&other);

	// An instance has no SESSION scope.
	REQUIRE(duckdb_v2_config_set_option_value(fx.instance_config, name_str.data(), name_str.size(),
	                                          TextValue(fx.factory, &global).value, DUCKDB_V2_SETTING_SCOPE_SESSION,
	                                          nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	// The text setter is the one-call form, and casts like SQL `SET`.
	std::string_view text = "1234";
	REQUIRE(duckdb_v2_config_set_option_text(fx.config, name_str.data(), name_str.size(), text.data(), text.size(),
	                                         DUCKDB_V2_SETTING_SCOPE_SESSION, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, "max_execution_time", &scope) == "1234");
	REQUIRE(scope == DUCKDB_V2_SETTING_SCOPE_SESSION);
	std::string_view bad = "not-a-number";
	REQUIRE(duckdb_v2_config_set_option_text(fx.config, name_str.data(), name_str.size(), bad.data(), bad.size(),
	                                         DUCKDB_V2_SETTING_SCOPE_SESSION, nullptr) != DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_config_set_option_text(nullptr, name_str.data(), name_str.size(), text.data(), text.size(),
	                                         DUCKDB_V2_SETTING_SCOPE_SESSION,
	                                         nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_config_set_option_text(fx.config, name_str.data(), name_str.size(), nullptr, 1,
	                                         DUCKDB_V2_SETTING_SCOPE_SESSION,
	                                         nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);

	// Unknown names fail on every read.
	duckdb_v2_value_handle value = nullptr;
	std::string_view unknown = "no_such_option";
	REQUIRE(duckdb_v2_config_get_option_value(fx.config, unknown.data(), unknown.size(), &value, &scope, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_config_get_option_value(fx.instance_config, unknown.data(), unknown.size(), &value, &scope,
	                                          nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(value == nullptr);
}

namespace {

// Writes an option from text, as SQL SET spells it.
DUCKDB_V2_ERROR SetOptionText(duckdb_v2_config_handle config, std::string_view name, std::string_view setting,
                              DUCKDB_V2_SETTING_SCOPE scope = DUCKDB_V2_SETTING_SCOPE_DEFAULT) {
	return duckdb_v2_config_set_option_text(config, name.data(), name.size(), setting.data(), setting.size(), scope,
	                                        nullptr);
}

// The same through a value handle.
DUCKDB_V2_ERROR SetOptionValue(duckdb_v2_factory_handle factory, duckdb_v2_config_handle config, std::string_view name,
                               std::string_view setting) {
	return duckdb_v2_config_set_option_value(config, name.data(), name.size(), TextValue(factory, &setting).value,
	                                         DUCKDB_V2_SETTING_SCOPE_DEFAULT, nullptr);
}

// What an exec callback got when it wrote options through its context.
struct OptionWriteProbe {
	DUCKDB_V2_ERROR known_rc = DUCKDB_V2_ERROR_RUNTIME_INTERNAL;
	DUCKDB_V2_ERROR unknown_rc = DUCKDB_V2_ERROR_NONE;
};

void OptionWriteExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                     duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	duckdb_v2_config_handle config = nullptr;
	if (duckdb_v2_scalar_function_exec_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_context_get_config(context, &config, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &probe = *static_cast<OptionWriteProbe *>(user_data);
	probe.known_rc = SetOptionText(config, "default_collation", "nocase", DUCKDB_V2_SETTING_SCOPE_SESSION);
	probe.unknown_rc = SetOptionText(config, "default_collation", "no_such_collation", DUCKDB_V2_SETTING_SCOPE_SESSION);

	duckdb_v2_vector_handle out = nullptr;
	void *raw = nullptr;
	if (duckdb_v2_scalar_function_exec_get_result(info, &out, err) != DUCKDB_V2_ERROR_NONE ||
	    duckdb_v2_vector_get_data_mutable(out, &raw, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	static_cast<int32_t *>(raw)[0] = 1;
}

void RegisterOptionWriteProbe(EnvFixture &fx, OptionWriteProbe &probe) {
	auto integer = MakeType(fx.factory, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER);
	duckdb_v2_scalar_function_handle function = nullptr;
	REQUIRE(duckdb_v2_scalar_function_create(fx.factory, &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "probe_option_write";
	REQUIRE(duckdb_v2_scalar_function_set_name(function, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_function_signature_handle sig = nullptr;
	REQUIRE(duckdb_v2_scalar_function_get_signature(function, &sig, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_function_signature_set_return_type(sig, integer, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_set_exec_callback(function, OptionWriteExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_opaque user_data = {&probe, nullptr, nullptr};
	REQUIRE(duckdb_v2_scalar_function_set_user_data(function, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_scalar_function(fx.conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_scalar_function_destroy(&function) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_logical_type_destroy(&integer);
}

// What the callbacks of a connection state got when they wrote an option.
struct EndCallbackWrites {
	// when set, the callbacks write through this config of the connection, otherwise through that of their context
	duckdb_v2_config_handle connection_config = nullptr;
	DUCKDB_V2_ERROR commit_rc = DUCKDB_V2_ERROR_RUNTIME_INTERNAL;
	DUCKDB_V2_ERROR query_end_rc = DUCKDB_V2_ERROR_RUNTIME_INTERNAL;
	idx_t commits = 0;
	idx_t failed_commit_writes = 0;
	idx_t query_ends = 0;
};

DUCKDB_V2_ERROR WriteInCallback(const EndCallbackWrites &writes, duckdb_v2_context_handle context,
                                std::string_view name, std::string_view setting) {
	auto config = writes.connection_config;
	if (!config) {
		auto rc = duckdb_v2_context_get_config(context, &config, nullptr);
		if (rc != DUCKDB_V2_ERROR_NONE) {
			return rc;
		}
	}
	return SetOptionText(config, name, setting, DUCKDB_V2_SETTING_SCOPE_SESSION);
}

void WriteOnCommit(duckdb_v2_context_handle context, void *user_data) {
	auto &writes = *static_cast<EndCallbackWrites *>(user_data);
	writes.commits++;
	writes.commit_rc = WriteInCallback(writes, context, "default_order", "desc");
	if (writes.commit_rc != DUCKDB_V2_ERROR_NONE) {
		writes.failed_commit_writes++;
	}
}

void WriteOnQueryEnd(duckdb_v2_context_handle context, void *user_data, const char *, idx_t) {
	auto &writes = *static_cast<EndCallbackWrites *>(user_data);
	writes.query_ends++;
	writes.query_end_rc = WriteInCallback(writes, context, "default_null_order", "nulls_first");
}

void InitEndCallbackWrites(duckdb_v2_context_handle, void *init_user_data, duckdb_v2_context_state_handle state,
                           duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque data = {init_user_data, nullptr, nullptr};
	duckdb_v2_context_state_set_user_data(state, &data, err);
	duckdb_v2_context_state_set_transaction_commit_callback(state, WriteOnCommit, err);
	duckdb_v2_context_state_set_query_end_callback(state, WriteOnQueryEnd, err);
}

// What the callbacks of a connection state saw when its connection went away inside a transaction.
struct TeardownWrites {
	// when set, the rollback callback writes through this config of a connection, otherwise through that of its
	// context
	duckdb_v2_config_handle connection_config = nullptr;
	DUCKDB_V2_ERROR rollback_rc = DUCKDB_V2_ERROR_RUNTIME_INTERNAL;
	idx_t begins = 0;
	idx_t commits = 0;
	idx_t rollbacks = 0;
};

void CountBegin(duckdb_v2_context_handle, void *user_data, duckdb_v2_error_info_handle *) {
	static_cast<TeardownWrites *>(user_data)->begins++;
}

void CountCommit(duckdb_v2_context_handle, void *user_data) {
	static_cast<TeardownWrites *>(user_data)->commits++;
}

void WriteOnRollback(duckdb_v2_context_handle context, void *user_data) {
	auto &writes = *static_cast<TeardownWrites *>(user_data);
	writes.rollbacks++;
	auto config = writes.connection_config;
	writes.rollback_rc = DUCKDB_V2_ERROR_NONE;
	if (!config) {
		writes.rollback_rc = duckdb_v2_context_get_config(context, &config, nullptr);
	}
	if (writes.rollback_rc == DUCKDB_V2_ERROR_NONE) {
		writes.rollback_rc =
		    SetOptionText(config, "default_null_order", "nulls_first", DUCKDB_V2_SETTING_SCOPE_SESSION);
	}
}

// The callback of a connection state that hands an option write to another thread.
enum class HandOver { ON_COMMIT, ON_ROLLBACK, ON_QUERY_END };

// An option write that a callback of a statement hands to another thread, which the callback then waits for.
struct HandedOverWrite {
	duckdb_v2_config_handle connection_config = nullptr;
	HandOver callback = HandOver::ON_COMMIT;
	// set for the one statement whose callback hands the write over
	std::atomic<bool> armed {false};
	std::future<DUCKDB_V2_ERROR> result;
	// whether the other thread came back while the callback waited for it
	bool returned_to_callback = false;
};

void HandWriteToOtherThread(void *user_data, HandOver callback) {
	auto &write = *static_cast<HandedOverWrite *>(user_data);
	if (write.callback != callback || !write.armed.exchange(false)) {
		return;
	}
	// this option looks nothing up in the catalog, so it can be written where no transaction is open
	write.result = std::async(std::launch::async, [&write]() {
		return SetOptionText(write.connection_config, "default_null_order", "nulls_first",
		                     DUCKDB_V2_SETTING_SCOPE_SESSION);
	});
	write.returned_to_callback = write.result.wait_for(std::chrono::seconds(120)) == std::future_status::ready;
}

void HandWriteOnCommit(duckdb_v2_context_handle, void *user_data) {
	HandWriteToOtherThread(user_data, HandOver::ON_COMMIT);
}

void HandWriteOnRollback(duckdb_v2_context_handle, void *user_data) {
	HandWriteToOtherThread(user_data, HandOver::ON_ROLLBACK);
}

void HandWriteOnQueryEnd(duckdb_v2_context_handle, void *user_data, const char *, idx_t) {
	HandWriteToOtherThread(user_data, HandOver::ON_QUERY_END);
}

void InitHandedOverWrite(duckdb_v2_context_handle, void *init_user_data, duckdb_v2_context_state_handle state,
                         duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque data = {init_user_data, nullptr, nullptr};
	duckdb_v2_context_state_set_user_data(state, &data, err);
	duckdb_v2_context_state_set_transaction_commit_callback(state, HandWriteOnCommit, err);
	duckdb_v2_context_state_set_transaction_rollback_callback(state, HandWriteOnRollback, err);
	duckdb_v2_context_state_set_query_end_callback(state, HandWriteOnQueryEnd, err);
}

void InitTeardownWrites(duckdb_v2_context_handle, void *init_user_data, duckdb_v2_context_state_handle state,
                        duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque data = {init_user_data, nullptr, nullptr};
	duckdb_v2_context_state_set_user_data(state, &data, err);
	duckdb_v2_context_state_set_transaction_begin_callback(state, CountBegin, err);
	duckdb_v2_context_state_set_transaction_commit_callback(state, CountCommit, err);
	duckdb_v2_context_state_set_transaction_rollback_callback(state, WriteOnRollback, err);
}

// Runs a statement whose callback hands an option write to another thread, and requires that this thread came back
// to the callback that waited for it.
void RequireHandedOverWriteReturns(HandOver callback, std::string_view sql, bool statement_succeeds) {
	// declared in front of the fixture, the state of the connection points at it
	HandedOverWrite write;
	EnvFixture fx;
	auto null_order = Setting(fx.config, "default_null_order");
	std::string_view key = "v2_test.handed_over_write";
	REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key.data(), key.size(), InitHandedOverWrite, &write,
	                                                 nullptr, nullptr) == DUCKDB_V2_ERROR_NONE);
	write.connection_config = fx.config;
	write.callback = callback;
	// whatever the registration itself ran hands nothing over
	write.armed = true;

	// The statement holds the connection in its callback and has no transaction any more, and the callback waits for
	// the other thread. The write of that thread must not wait for the connection, which would never return. It is
	// written as it is
	auto statement_rc = RunSql(fx.conn, sql);
	REQUIRE(write.result.valid());
	if (write.result.wait_for(std::chrono::seconds(120)) != std::future_status::ready) {
		std::fprintf(stderr, "deadlock: an option write of a second thread did not return\n");
		std::abort();
	}
	REQUIRE((statement_rc == DUCKDB_V2_ERROR_NONE) == statement_succeeds);
	REQUIRE(write.returned_to_callback);
	REQUIRE(write.result.get() == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, "default_null_order") != null_order);
	REQUIRE(duckdb_v2_connection_remove_state(fx.conn, key.data(), key.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
}

// What the update callback of a custom option got when it ran a statement on the connection that wrote the option.
struct StatementInUpdate {
	duckdb_v2_connection_handle conn = nullptr;
	idx_t calls = 0;
	DUCKDB_V2_ERROR statement_rc = DUCKDB_V2_ERROR_RUNTIME_INTERNAL;
};

void RunStatementOnUpdate(duckdb_v2_custom_option_update_info_handle info, duckdb_v2_context_handle,
                          duckdb_v2_error_info_handle *err) {
	void *user_data = nullptr;
	if (duckdb_v2_custom_option_update_get_user_data(info, &user_data, err) != DUCKDB_V2_ERROR_NONE) {
		return;
	}
	auto &update = *static_cast<StatementInUpdate *>(user_data);
	update.calls++;
	update.statement_rc = RunSql(update.conn, "SELECT 42");
}

} // namespace

TEST_CASE("V2 conn option: a write that looks into the catalog needs no open transaction", "[capi_v2][conn][option]") {
	EnvFixture fx;
	// An instance of this interface starts without a database.
	ExecSQL(fx.conn, "ATTACH ':memory:' AS mem");
	ExecSQL(fx.conn, "USE mem");
	ExecSQL(fx.conn, "CREATE SCHEMA other");

	// schema and search_path resolve their schemas and default_collation resolves its collation when they are
	// set. That needs a transaction, which a SET statement has and a connection between two statements has not.
	REQUIRE(SetOptionText(fx.config, "schema", "other") == DUCKDB_V2_ERROR_NONE);
	ExecSQL(fx.conn, "CREATE TABLE in_other (i INTEGER)");
	REQUIRE(RunSql(fx.conn, "SELECT i FROM mem.other.in_other") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT i FROM mem.main.in_other") != DUCKDB_V2_ERROR_NONE);

	REQUIRE(SetOptionText(fx.config, "search_path", "main,other") == DUCKDB_V2_ERROR_NONE);
	ExecSQL(fx.conn, "CREATE TABLE in_main (i INTEGER)");
	REQUIRE(RunSql(fx.conn, "SELECT i FROM mem.main.in_main") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT i FROM in_other") == DUCKDB_V2_ERROR_NONE);

	REQUIRE(SetOptionText(fx.config, "default_collation", "nocase") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, "default_collation") == "nocase");

	// The value form takes the same way.
	REQUIRE(SetOptionValue(fx.factory, fx.config, "schema", "main") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(SetOptionValue(fx.factory, fx.config, "search_path", "other") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(SetOptionValue(fx.factory, fx.config, "default_collation", "noaccent") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, "default_collation") == "noaccent");

	// What the catalog does not have is the error that SQL SET gives, and the option keeps its value.
	REQUIRE(SetOptionText(fx.config, "schema", "no_such_schema") == DUCKDB_V2_ERROR_DATABASE_CATALOG);
	REQUIRE(SetOptionText(fx.config, "search_path", "main,no_such_schema") == DUCKDB_V2_ERROR_DATABASE_CATALOG);
	REQUIRE(SetOptionText(fx.config, "default_collation", "no_such_collation") == DUCKDB_V2_ERROR_DATABASE_CATALOG);
	REQUIRE(Setting(fx.config, "default_collation") == "noaccent");
	REQUIRE(RunSql(fx.conn, "SELECT i FROM in_other") == DUCKDB_V2_ERROR_NONE);

	// Inside a transaction the writes use it, and a failed write leaves it open.
	ExecSQL(fx.conn, "BEGIN");
	REQUIRE(SetOptionText(fx.config, "schema", "other") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(SetOptionText(fx.config, "schema", "no_such_schema") == DUCKDB_V2_ERROR_DATABASE_CATALOG);
	ExecSQL(fx.conn, "CREATE TABLE in_transaction (i INTEGER)");
	ExecSQL(fx.conn, "COMMIT");
	REQUIRE(RunSql(fx.conn, "SELECT i FROM mem.other.in_transaction") == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 context option: a write through a context inside a callback", "[capi_v2][context][option]") {
	EnvFixture fx;
	OptionWriteProbe probe;
	RegisterOptionWriteProbe(fx, probe);

	// The statement that runs the callback holds the connection and has its transaction, so the write uses that one.
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(fx.conn, "SELECT probe_option_write()", &result) == DUCKDB_V2_ERROR_NONE);
	auto chunk = StepChunk(result);
	REQUIRE(chunk != nullptr);
	duckdb_v2_data_chunk_destroy(&chunk);
	duckdb_v2_result_destroy(&result);

	REQUIRE(probe.known_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(probe.unknown_rc == DUCKDB_V2_ERROR_DATABASE_CATALOG);
	REQUIRE(Setting(fx.config, "default_collation") == "nocase");
}

TEST_CASE("V2 context option: a write in a callback that has no transaction", "[capi_v2][context][option]") {
	// through the config of the context of the callback, and through the config of the connection itself
	for (auto through_connection : {false, true}) {
		CAPTURE(through_connection);
		// declared in front of the fixture, the state of the connection points at it
		EndCallbackWrites writes;
		EnvFixture fx;
		auto null_order = Setting(fx.config, "default_null_order");
		auto order = Setting(fx.config, "default_order");
		std::string_view key = "v2_test.option_writes";
		REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key.data(), key.size(), InitEndCallbackWrites,
		                                                 &writes, nullptr, nullptr) == DUCKDB_V2_ERROR_NONE);
		// whatever the registration itself ran is not counted
		writes = EndCallbackWrites();
		if (through_connection) {
			writes.connection_config = fx.config;
		}

		// When the transaction of a statement and the statement itself end, the statement still holds the
		// connection and no transaction is open. A write there cannot get one. It is written as it is and must not
		// wait for the connection, which would never return
		auto run = std::async(std::launch::async, [&]() { return RunSql(fx.conn, "SELECT 42"); });
		if (run.wait_for(std::chrono::seconds(120)) != std::future_status::ready) {
			std::fprintf(stderr, "deadlock: an option write in a callback without a transaction did not return\n");
			std::abort();
		}
		REQUIRE(run.get() == DUCKDB_V2_ERROR_NONE);
		REQUIRE(writes.commits == 1);
		REQUIRE(writes.query_ends == 1);
		REQUIRE(writes.commit_rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(writes.query_end_rc == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Setting(fx.config, "default_order") != order);
		REQUIRE(Setting(fx.config, "default_null_order") != null_order);
		REQUIRE(duckdb_v2_connection_remove_state(fx.conn, key.data(), key.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	}
}

TEST_CASE("V2 conn option: a write in the commit callback of a COMMIT statement", "[capi_v2][conn][option]") {
	// declared in front of the fixture, the state of the connection points at it
	EndCallbackWrites writes;
	EnvFixture fx;
	std::string_view key = "v2_test.commit_statement_writes";
	REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key.data(), key.size(), InitEndCallbackWrites, &writes,
	                                                 nullptr, nullptr) == DUCKDB_V2_ERROR_NONE);
	// whatever the registration itself ran is not counted
	writes = EndCallbackWrites();
	writes.connection_config = fx.config;

	// A COMMIT statement ends its transaction while the statement is still running, on whichever thread runs its
	// task, and that thread need not hold the connection. The write of the commit callback is written as it is there
	// as well. A transaction of its own would begin inside the commit, and its commit would call the callback again
	const idx_t statements = 20;
	auto run = std::async(std::launch::async, [&]() {
		idx_t failed = 0;
		for (idx_t i = 0; i < statements; i++) {
			failed += RunSql(fx.conn, "BEGIN") == DUCKDB_V2_ERROR_NONE ? 0 : 1;
			failed += RunSql(fx.conn, "COMMIT") == DUCKDB_V2_ERROR_NONE ? 0 : 1;
		}
		return failed;
	});
	if (run.wait_for(std::chrono::seconds(120)) != std::future_status::ready) {
		std::fprintf(stderr, "deadlock: an option write in the commit callback of a COMMIT did not return\n");
		std::abort();
	}
	REQUIRE(run.get() == 0);
	REQUIRE(writes.commits == statements);
	REQUIRE(writes.failed_commit_writes == 0);
	REQUIRE(duckdb_v2_connection_remove_state(fx.conn, key.data(), key.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 context option: a write in the rollback callback of a connection that goes away",
          "[capi_v2][context][option]") {
	// declared in front of the fixture, the state of the connection points at it
	TeardownWrites writes;
	EnvFixture fx;
	duckdb_v2_connection_handle conn = nullptr;
	REQUIRE(duckdb_v2_connection_create(fx.instance, &conn, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view key = "v2_test.teardown_writes";
	REQUIRE(duckdb_v2_connection_get_or_create_state(conn, key.data(), key.size(), InitTeardownWrites, &writes, nullptr,
	                                                 nullptr) == DUCKDB_V2_ERROR_NONE);
	// whatever the registration itself ran is not counted
	writes = TeardownWrites();
	ExecSQL(conn, "BEGIN");

	// A connection that goes away rolls its open transaction back, and nothing holds the connection then. The write
	// of the rollback callback is written as it is, a transaction of its own would begin inside that rollback
	REQUIRE(duckdb_v2_connection_destroy(&conn) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(writes.begins == 1);
	REQUIRE(writes.commits == 0);
	REQUIRE(writes.rollbacks == 1);
	REQUIRE(writes.rollback_rc == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 conn option: a write in the rollback callback of a connection that goes away",
          "[capi_v2][conn][option]") {
	// declared in front of the fixture, the state of the connection points at it
	TeardownWrites writes;
	EnvFixture fx;
	duckdb_v2_connection_handle conn = nullptr;
	REQUIRE(duckdb_v2_connection_create(fx.instance, &conn, nullptr) == DUCKDB_V2_ERROR_NONE);
	// The config that a connection lends out goes away with the connection, in front of this rollback. This handle
	// is of the same kind for the same client, and it stays valid
	duckdb::capiv2::CV2ConnectionContext handle(*duckdb::capiv2::Convert(conn)->context);
	duckdb::capiv2::CV2Config *config = &handle.config_handle;
	std::string_view key = "v2_test.teardown_connection_writes";
	REQUIRE(duckdb_v2_connection_get_or_create_state(conn, key.data(), key.size(), InitTeardownWrites, &writes, nullptr,
	                                                 nullptr) == DUCKDB_V2_ERROR_NONE);
	// whatever the registration itself ran is not counted
	writes = TeardownWrites();
	writes.connection_config = duckdb::capiv2::Convert(config);
	ExecSQL(conn, "BEGIN");

	// The rollback callback writes through a config of the connection here, where a write between two statements
	// gets a transaction of its own. None can begin inside that rollback, so the option is written as it is
	REQUIRE(duckdb_v2_connection_destroy(&conn) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(writes.begins == 1);
	REQUIRE(writes.commits == 0);
	REQUIRE(writes.rollbacks == 1);
	REQUIRE(writes.rollback_rc == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 conn option: a write that a commit callback hands to another thread", "[capi_v2][conn][option]") {
	RequireHandedOverWriteReturns(HandOver::ON_COMMIT, "SELECT 42", true);
}

TEST_CASE("V2 conn option: a write that a query end callback hands to another thread", "[capi_v2][conn][option]") {
	RequireHandedOverWriteReturns(HandOver::ON_QUERY_END, "SELECT 42", true);
}

TEST_CASE("V2 conn option: a write that a rollback callback hands to another thread", "[capi_v2][conn][option]") {
	// a statement that fails rolls its transaction back when it ends
	RequireHandedOverWriteReturns(HandOver::ON_ROLLBACK, "SELECT i FROM no_such_table", false);
}

TEST_CASE("V2 conn option: a write of a custom option whose update callback runs a statement",
          "[capi_v2][conn][option]") {
	// declared in front of the fixture, the option of the instance points at it
	StatementInUpdate update;
	EnvFixture fx;
	update.conn = fx.conn;
	duckdb_v2_custom_option_handle option = nullptr;
	REQUIRE(duckdb_v2_custom_option_create(fx.factory, &option, nullptr) == DUCKDB_V2_ERROR_NONE);
	std::string_view name = "statement_in_update";
	REQUIRE(duckdb_v2_custom_option_set_name(option, name.data(), name.size(), nullptr) == DUCKDB_V2_ERROR_NONE);
	auto default_value = MakeVarcharValue(fx.factory, "unwritten");
	REQUIRE(duckdb_v2_custom_option_set_default_value(option, default_value, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_value_destroy(&default_value);
	duckdb_v2_opaque user_data = {&update, nullptr, nullptr};
	REQUIRE(duckdb_v2_custom_option_set_user_data(option, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_custom_option_set_update_callback(option, RunStatementOnUpdate, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_custom_option(fx.conn, option, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_custom_option_destroy(&option);

	// The update callback is code of the application, which can run a statement on the connection. The write must
	// not hold the connection around it, which would never return. Such an option is written as it is
	auto run = std::async(std::launch::async,
	                      [&]() { return SetOptionText(fx.config, name, "written", DUCKDB_V2_SETTING_SCOPE_SESSION); });
	if (run.wait_for(std::chrono::seconds(120)) != std::future_status::ready) {
		std::fprintf(stderr, "deadlock: a write of an option whose update callback runs a statement did not return\n");
		std::abort();
	}
	REQUIRE(run.get() == DUCKDB_V2_ERROR_NONE);
	REQUIRE(update.calls == 1);
	REQUIRE(update.statement_rc == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.config, name) == "written");
}

TEST_CASE("V2 db option: a write to the instance that looks into the catalog", "[capi_v2][db][option]") {
	EnvFixture fx;
	// The instance writes through a connection of its own, which has no transaction either.
	REQUIRE(SetOptionText(fx.instance_config, "default_collation", "nocase", DUCKDB_V2_SETTING_SCOPE_GLOBAL) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.instance_config, "default_collation") == "nocase");
	REQUIRE(Setting(fx.config, "default_collation") == "nocase");
	REQUIRE(SetOptionText(fx.instance_config, "default_collation", "no_such_collation",
	                      DUCKDB_V2_SETTING_SCOPE_GLOBAL) == DUCKDB_V2_ERROR_DATABASE_CATALOG);
	REQUIRE(Setting(fx.instance_config, "default_collation") == "nocase");
	// A connection writes GLOBAL the same way.
	REQUIRE(SetOptionText(fx.config, "default_collation", "noaccent", DUCKDB_V2_SETTING_SCOPE_GLOBAL) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(Setting(fx.instance_config, "default_collation") == "noaccent");
}

} // namespace test_capi_v2
