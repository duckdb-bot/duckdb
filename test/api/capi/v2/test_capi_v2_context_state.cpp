#include "test_capi_v2.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 extension state: connection state with query / transaction / profiling
// callbacks and a destructor.
//
// Callbacks avoid Catch assertions: they run inside DuckDB. They record what
// they see in their user data, and the test asserts on it afterwards.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

constexpr const char *STATE_KEY = "v2_test.state";

// Reports a failure through the live error slot a callback receives.
void RejectWith(duckdb_v2_error_info_handle *err, const char *message) {
	duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_error_info_set_text(*err, message, std::strlen(message));
}

// What the state saw, carried in its user data.
struct Recorder {
	std::vector<std::string> events;
	std::string last_query_error;
	bool fail_query_begin = false;
	bool fail_transaction_begin = false;
	bool fail_init = false;
	idx_t inits = 0;
	idx_t profiles = 0;
	bool *destroyed = nullptr;
	// when set, the destructor looks the state up on this connection
	duckdb_v2_connection_handle destructor_conn = nullptr;
	DUCKDB_V2_ERROR *destructor_lookup = nullptr;
	// filled in from inside a callback, to test the context-based lookups
	bool context_found_self = false;
	void *context_data = nullptr;
};

void DestroyRecorder(void *ptr) {
	auto recorder = static_cast<Recorder *>(ptr);
	if (recorder->destroyed) {
		*recorder->destroyed = true;
	}
	if (recorder->destructor_conn) {
		bool found = false;
		*recorder->destructor_lookup = duckdb_v2_connection_get_state(recorder->destructor_conn, STATE_KEY,
		                                                              std::strlen(STATE_KEY), &found, nullptr, nullptr);
	}
	delete recorder;
}

void OnQueryBegin(duckdb_v2_context_handle context, void *user_data, duckdb_v2_error_info_handle *err) {
	auto &recorder = *static_cast<Recorder *>(user_data);
	recorder.events.push_back("query_begin");
	const char *key = STATE_KEY;
	duckdb_v2_context_get_state(context, key, std::strlen(key), &recorder.context_found_self, &recorder.context_data,
	                            nullptr);
	if (recorder.fail_query_begin) {
		RejectWith(err, "query refused by the state");
	}
}

void OnQueryEnd(duckdb_v2_context_handle, void *user_data, const char *error, idx_t error_length) {
	auto &recorder = *static_cast<Recorder *>(user_data);
	recorder.events.push_back("query_end");
	recorder.last_query_error = error ? std::string(error, error_length) : std::string();
}

void OnTransactionBegin(duckdb_v2_context_handle, void *user_data, duckdb_v2_error_info_handle *err) {
	auto &recorder = *static_cast<Recorder *>(user_data);
	recorder.events.push_back("tx_begin");
	if (recorder.fail_transaction_begin) {
		RejectWith(err, "transaction refused by the state");
	}
}

void OnTransactionCommit(duckdb_v2_context_handle, void *user_data) {
	static_cast<Recorder *>(user_data)->events.push_back("tx_commit");
}

void OnTransactionRollback(duckdb_v2_context_handle, void *user_data) {
	static_cast<Recorder *>(user_data)->events.push_back("tx_rollback");
}

void OnProfile(duckdb_v2_context_state_profile_handle profile, void *user_data, duckdb_v2_error_info_handle *err) {
	static_cast<Recorder *>(user_data)->profiles++;
	const char *text = "v2 state profile\n";
	duckdb_v2_context_state_profile_write(profile, text, std::strlen(text), err);
}

// Configures a state to record into the Recorder handed in as the init's user data.
void InitRecording(duckdb_v2_context_handle, void *init_user_data, duckdb_v2_context_state_handle state,
                   duckdb_v2_error_info_handle *err) {
	auto recorder = static_cast<Recorder *>(init_user_data);
	recorder->inits++;
	duckdb_v2_opaque data = {recorder, DestroyRecorder, nullptr};
	duckdb_v2_context_state_set_user_data(state, &data, err);
	if (recorder->fail_init) {
		RejectWith(err, "init refused");
		return;
	}
	duckdb_v2_context_state_set_query_begin_callback(state, OnQueryBegin, err);
	duckdb_v2_context_state_set_query_end_callback(state, OnQueryEnd, err);
	duckdb_v2_context_state_set_transaction_begin_callback(state, OnTransactionBegin, err);
	duckdb_v2_context_state_set_transaction_commit_callback(state, OnTransactionCommit, err);
	duckdb_v2_context_state_set_transaction_rollback_callback(state, OnTransactionRollback, err);
	duckdb_v2_context_state_set_profiling_callback(state, OnProfile, err);
}

// Registers a recording state on the connection, which then owns the recorder.
DUCKDB_V2_ERROR RegisterRecorder(duckdb_v2_connection_handle conn, Recorder *recorder, const char *key = STATE_KEY) {
	return duckdb_v2_connection_get_or_create_state(conn, key, std::strlen(key), InitRecording, recorder, nullptr,
	                                                nullptr);
}

// Runs `fn` on a thread and aborts the process if it does not finish in time, so a deadlock fails instead of hanging.
template <class FN>
DUCKDB_V2_ERROR RunWithDeadline(FN fn) {
	auto task = std::async(std::launch::async, fn);
	if (task.wait_for(std::chrono::seconds(120)) != std::future_status::ready) {
		std::fprintf(stderr, "deadlock: a connection state call did not return\n");
		std::abort();
	}
	return task.get();
}

// An init that uses the context: looks up a secret, which starts a transaction, and registers another key's state.
void InitUsingContext(duckdb_v2_context_handle context, void *init_user_data, duckdb_v2_context_state_handle,
                      duckdb_v2_error_info_handle *err) {
	const char *secret_name = "v2_state_missing_secret";
	duckdb_v2_secret_handle secret = nullptr;
	duckdb_v2_context_get_secret_by_name(context, secret_name, std::strlen(secret_name), &secret, nullptr);
	if (secret) {
		duckdb_v2_secret_destroy(&secret);
	}
	const char *other_key = "v2_test.other";
	duckdb_v2_context_get_or_create_state(context, other_key, std::strlen(other_key), InitRecording, init_user_data,
	                                      nullptr, err);
}

// An init whose own key gets registered, with InitRecording, while it runs: it loses.
void InitRegisteringOwnKey(duckdb_v2_context_handle context, void *init_user_data, duckdb_v2_context_state_handle state,
                           duckdb_v2_error_info_handle *err) {
	auto recorders = static_cast<Recorder **>(init_user_data);
	duckdb_v2_opaque data = {recorders[0], DestroyRecorder, nullptr};
	duckdb_v2_context_state_set_user_data(state, &data, err);
	duckdb_v2_context_get_or_create_state(context, STATE_KEY, std::strlen(STATE_KEY), InitRecording, recorders[1],
	                                      nullptr, err);
}

// An option and the setting a callback writes to it.
struct OptionWrite {
	const char *name;
	const char *setting;
};

// What the callbacks of a state got when they wrote options through their context.
struct OptionWrites {
	std::vector<std::string> lines;
};

// Writes one option that needs no catalog, the three that look into it, and two settings of those for which nothing is
// looked up, and notes how each write ended.
void WriteOptions(duckdb_v2_context_handle context, void *user_data, const std::string &where) {
	auto &writes = *static_cast<OptionWrites *>(user_data);
	duckdb_v2_config_handle config = nullptr;
	if (duckdb_v2_context_get_config(context, &config, nullptr) != DUCKDB_V2_ERROR_NONE) {
		writes.lines.push_back(where + " has no config");
		return;
	}
	const OptionWrite options[] = {
	    {"default_null_order", "nulls_first"}, {"schema", "main"},  {"search_path", "main"},
	    {"default_collation", "nocase"},       {"search_path", ""}, {"default_collation", "binary"}};
	for (auto &option : options) {
		duckdb_v2_error_info_handle err = nullptr;
		auto rc = duckdb_v2_config_set_option_text(config, option.name, std::strlen(option.name), option.setting,
		                                           std::strlen(option.setting), DUCKDB_V2_SETTING_SCOPE_SESSION, &err);
		std::string outcome = rc == DUCKDB_V2_ERROR_NONE ? "written" : "refused with another error";
		if (err) {
			const char *text = nullptr;
			idx_t length = 0;
			duckdb_v2_error_info_get_raw_text(err, &text, &length);
			if (rc == DUCKDB_V2_ERROR_DATABASE_TRANSACTION &&
			    std::string(text, length).find("needs an active transaction") != std::string::npos) {
				outcome = "needs a transaction";
			}
			duckdb_v2_error_info_destroy(&err);
		}
		writes.lines.push_back(where + " " + option.name + "=" + option.setting + " " + outcome);
	}
}

void WriteOptionsOnQueryEnd(duckdb_v2_context_handle context, void *user_data, const char *, idx_t) {
	WriteOptions(context, user_data, "query end");
}

void WriteOptionsOnCommit(duckdb_v2_context_handle context, void *user_data) {
	WriteOptions(context, user_data, "commit");
}

void WriteOptionsOnRollback(duckdb_v2_context_handle context, void *user_data) {
	WriteOptions(context, user_data, "rollback");
}

void InitOptionWrites(duckdb_v2_context_handle, void *init_user_data, duckdb_v2_context_state_handle state,
                      duckdb_v2_error_info_handle *err) {
	duckdb_v2_opaque data = {init_user_data, nullptr, nullptr};
	duckdb_v2_context_state_set_user_data(state, &data, err);
	duckdb_v2_context_state_set_query_end_callback(state, WriteOptionsOnQueryEnd, err);
	duckdb_v2_context_state_set_transaction_commit_callback(state, WriteOptionsOnCommit, err);
	duckdb_v2_context_state_set_transaction_rollback_callback(state, WriteOptionsOnRollback, err);
}

// The lines of one callback in which no transaction is open.
std::vector<std::string> WithoutTransaction(const std::string &where) {
	return {where + " default_null_order=nulls_first written",
	        where + " schema=main needs a transaction",
	        where + " search_path=main needs a transaction",
	        where + " default_collation=nocase needs a transaction",
	        where + " search_path= written",
	        where + " default_collation=binary written"};
}

// The lines of one callback that has a transaction.
std::vector<std::string> WithTransaction(const std::string &where) {
	return {where + " default_null_order=nulls_first written",
	        where + " schema=main written",
	        where + " search_path=main written",
	        where + " default_collation=nocase written",
	        where + " search_path= written",
	        where + " default_collation=binary written"};
}

idx_t Count(const Recorder &recorder, const std::string &event) {
	idx_t count = 0;
	for (auto &entry : recorder.events) {
		count += entry == event ? 1 : 0;
	}
	return count;
}

} // namespace

TEST_CASE("V2 connection state: query and transaction callbacks", "[capi_v2][state]") {
	EnvFixture fx;
	auto recorder = new Recorder();
	REQUIRE(RegisterRecorder(fx.conn, recorder) == DUCKDB_V2_ERROR_NONE);

	REQUIRE(RunSql(fx.conn, "SELECT 42") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Count(*recorder, "query_begin") == 1);
	REQUIRE(Count(*recorder, "query_end") == 1);
	REQUIRE(recorder->last_query_error.empty());
	// from inside the callback, the context reaches the state
	REQUIRE(recorder->context_found_self);
	REQUIRE(recorder->context_data == recorder);

	recorder->events.clear();
	REQUIRE(RunSql(fx.conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "COMMIT") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Count(*recorder, "tx_begin") == 1);
	REQUIRE(Count(*recorder, "tx_commit") == 1);
	REQUIRE(Count(*recorder, "tx_rollback") == 0);

	recorder->events.clear();
	REQUIRE(RunSql(fx.conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "ROLLBACK") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(Count(*recorder, "tx_begin") == 1);
	REQUIRE(Count(*recorder, "tx_commit") == 0);
	REQUIRE(Count(*recorder, "tx_rollback") == 1);

	// a failing query still ends, and tells how
	recorder->events.clear();
	REQUIRE(RunSql(fx.conn, "SELECT * FROM v2_state_missing_table") != DUCKDB_V2_ERROR_NONE);
	REQUIRE(Count(*recorder, "query_end") == 1);
	REQUIRE(recorder->last_query_error.find("v2_state_missing_table") != std::string::npos);
}

TEST_CASE("V2 connection state: created once per key, destroyed with the connection", "[capi_v2][state]") {
	EnvFixture fx;
	bool destroyed = false;
	auto recorder = new Recorder();
	recorder->destroyed = &destroyed;
	const char *key = STATE_KEY;

	void *data = nullptr;
	REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key, std::strlen(key), InitRecording, recorder, &data,
	                                                 nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(data == recorder);
	REQUIRE(recorder->inits == 1);

	// the second get finds the state: no init, same data
	auto other = new Recorder();
	data = nullptr;
	REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key, std::strlen(key), InitRecording, other, &data,
	                                                 nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(data == recorder);
	REQUIRE(other->inits == 0);
	delete other;

	bool found = false;
	data = nullptr;
	REQUIRE(duckdb_v2_connection_get_state(fx.conn, key, std::strlen(key), &found, &data, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(found);
	REQUIRE(data == recorder);

	const char *missing = "v2_test.missing";
	REQUIRE(duckdb_v2_connection_get_state(fx.conn, missing, std::strlen(missing), &found, &data, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE_FALSE(found);

	// another connection has its own state
	duckdb_v2_connection_handle conn2 = nullptr;
	REQUIRE(duckdb_v2_connection_create(fx.instance, &conn2, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_get_state(conn2, key, std::strlen(key), &found, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE_FALSE(found);
	duckdb_v2_connection_destroy(&conn2);
	REQUIRE_FALSE(destroyed);

	duckdb_v2_connection_destroy(&fx.conn);
	REQUIRE(destroyed);
}

TEST_CASE("V2 connection state: remove", "[capi_v2][state]") {
	EnvFixture fx;
	bool destroyed = false;
	auto recorder = new Recorder();
	recorder->destroyed = &destroyed;
	REQUIRE(RegisterRecorder(fx.conn, recorder) == DUCKDB_V2_ERROR_NONE);

	const char *key = STATE_KEY;
	REQUIRE(duckdb_v2_connection_remove_state(fx.conn, key, std::strlen(key), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(destroyed);
	bool found = true;
	REQUIRE(duckdb_v2_connection_get_state(fx.conn, key, std::strlen(key), &found, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE_FALSE(found);
	// removing again is fine
	REQUIRE(duckdb_v2_connection_remove_state(fx.conn, key, std::strlen(key), nullptr) == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 connection state: a key held by engine state is refused", "[capi_v2][state]") {
	EnvFixture fx;
	// running a query registers state of the C API implementation itself under this key
	REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
	const char *key = "v2_connection_busy_slot";

	auto recorder = new Recorder();
	void *data = nullptr;
	REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key, std::strlen(key), InitRecording, recorder, &data,
	                                                 nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(recorder->inits == 0);
	delete recorder;
	bool found = false;
	REQUIRE(duckdb_v2_connection_get_state(fx.conn, key, std::strlen(key), &found, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_connection_remove_state(fx.conn, key, std::strlen(key), nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);

	// the connection keeps working, and its other keys are unaffected
	REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RegisterRecorder(fx.conn, new Recorder()) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_remove_state(fx.conn, STATE_KEY, std::strlen(STATE_KEY), nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 connection state: failures", "[capi_v2][state]") {
	EnvFixture fx;
	const char *key = STATE_KEY;

	SECTION("a failing init registers nothing and releases the user data") {
		bool destroyed = false;
		auto recorder = new Recorder();
		recorder->destroyed = &destroyed;
		recorder->fail_init = true;
		REQUIRE(RegisterRecorder(fx.conn, recorder) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(destroyed);
		bool found = true;
		REQUIRE(duckdb_v2_connection_get_state(fx.conn, key, std::strlen(key), &found, nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE_FALSE(found);
	}

	SECTION("an error from the query begin callback fails the query") {
		auto recorder = new Recorder();
		recorder->fail_query_begin = true;
		REQUIRE(RegisterRecorder(fx.conn, recorder) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "SELECT 1") != DUCKDB_V2_ERROR_NONE);
		recorder->fail_query_begin = false;
		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
	}

	SECTION("a query whose begin a state rejects ends, and leaves the connection usable") {
		// several states, so that some see the query begin before the rejecting one and some after it
		std::vector<Recorder *> others;
		const char *other_keys[] = {"v2_test.a", "v2_test.b", "v2_test.c", "v2_test.d"};
		for (auto other_key : other_keys) {
			others.push_back(new Recorder());
			REQUIRE(RegisterRecorder(fx.conn, others.back(), other_key) == DUCKDB_V2_ERROR_NONE);
		}
		auto recorder = new Recorder();
		recorder->fail_query_begin = true;
		REQUIRE(RegisterRecorder(fx.conn, recorder) == DUCKDB_V2_ERROR_NONE);

		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(Count(*recorder, "query_end") == 1);
		REQUIRE(recorder->last_query_error.find("query refused by the state") != std::string::npos);
		// the transaction the query started is rolled back
		REQUIRE(Count(*recorder, "tx_begin") == 1);
		REQUIRE(Count(*recorder, "tx_rollback") == 1);
		for (auto other : others) {
			REQUIRE(Count(*other, "query_begin") == 1);
			REQUIRE(Count(*other, "query_end") == 1);
			REQUIRE(Count(*other, "tx_rollback") == 1);
		}

		recorder->fail_query_begin = false;
		recorder->events.clear();
		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Count(*recorder, "query_begin") == 1);
		REQUIRE(Count(*recorder, "query_end") == 1);
		REQUIRE(Count(*recorder, "tx_commit") == 1);
		for (auto other : others) {
			REQUIRE(Count(*other, "query_begin") == 2);
			REQUIRE(Count(*other, "query_end") == 2);
		}

		// inside an explicit transaction, a rejected query aborts the transaction like any failed query
		REQUIRE(RunSql(fx.conn, "BEGIN") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "CREATE TABLE v2_state_t (i INTEGER)") == DUCKDB_V2_ERROR_NONE);
		recorder->fail_query_begin = true;
		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_INPUT_INVALID);
		recorder->fail_query_begin = false;
		REQUIRE(RunSql(fx.conn, "INSERT INTO v2_state_t VALUES (1)") == DUCKDB_V2_ERROR_DATABASE_TRANSACTION);
		REQUIRE(RunSql(fx.conn, "ROLLBACK") == DUCKDB_V2_ERROR_NONE);
		// the connection is usable again, and the rolled back table is gone
		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunSql(fx.conn, "SELECT * FROM v2_state_t") != DUCKDB_V2_ERROR_NONE);
	}

	SECTION("a transaction whose begin a state rejects is rolled back") {
		auto other = new Recorder();
		REQUIRE(RegisterRecorder(fx.conn, other, "v2_test.other") == DUCKDB_V2_ERROR_NONE);
		auto recorder = new Recorder();
		recorder->fail_transaction_begin = true;
		REQUIRE(RegisterRecorder(fx.conn, recorder) == DUCKDB_V2_ERROR_NONE);

		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(Count(*recorder, "tx_begin") == 1);
		REQUIRE(Count(*recorder, "tx_rollback") == 1);
		REQUIRE(Count(*recorder, "query_begin") == 0);
		REQUIRE(Count(*recorder, "query_end") == 0);
		REQUIRE(Count(*other, "tx_begin") == 1);
		REQUIRE(Count(*other, "tx_rollback") == 1);
		REQUIRE(Count(*other, "query_end") == 0);

		// the next query starts a transaction of its own
		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(Count(*recorder, "tx_begin") == 2);
		recorder->fail_transaction_begin = false;
		REQUIRE(RunSql(fx.conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Count(*recorder, "tx_begin") == 3);
		REQUIRE(Count(*recorder, "tx_commit") == 1);
		REQUIRE(Count(*recorder, "query_end") == 1);
		REQUIRE(Count(*other, "tx_begin") == 3);
		REQUIRE(Count(*other, "tx_rollback") == 2);
		REQUIRE(Count(*other, "tx_commit") == 1);
	}

	SECTION("null arguments") {
		REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, nullptr, 5, InitRecording, nullptr, nullptr,
		                                                 nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key, std::strlen(key), nullptr, nullptr, nullptr,
		                                                 nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
		REQUIRE(duckdb_v2_connection_get_state(fx.conn, key, std::strlen(key), nullptr, nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
	}
}

TEST_CASE("V2 connection state: profiling", "[capi_v2][state]") {
	EnvFixture fx;
	auto recorder = new Recorder();
	REQUIRE(RegisterRecorder(fx.conn, recorder) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "EXPLAIN ANALYZE SELECT 42") == DUCKDB_V2_ERROR_NONE);
	REQUIRE(recorder->profiles >= 1);
}

// A deadlock would hang these calls: each runs under RunWithDeadline.
TEST_CASE("V2 connection state: init and destructor may use the context", "[capi_v2][state]") {
	EnvFixture fx;
	const char *key = STATE_KEY;
	auto conn = fx.conn;

	SECTION("an init that starts a transaction and registers other state") {
		auto recorder = new Recorder();
		REQUIRE(RunWithDeadline([&]() {
			        return duckdb_v2_connection_get_or_create_state(conn, key, std::strlen(key), InitUsingContext,
			                                                        recorder, nullptr, nullptr);
		        }) == DUCKDB_V2_ERROR_NONE);
		bool found = false;
		// the init configured nothing, the other key holds the recorder
		REQUIRE(duckdb_v2_connection_get_state(conn, key, std::strlen(key), &found, nullptr, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(found);
		const char *other_key = "v2_test.other";
		void *data = nullptr;
		REQUIRE(duckdb_v2_connection_get_state(conn, other_key, std::strlen(other_key), &found, &data, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		REQUIRE(found);
		REQUIRE(data == recorder);
		REQUIRE(RunSql(conn, "SELECT 1") == DUCKDB_V2_ERROR_NONE);
		REQUIRE(Count(*recorder, "query_end") == 1);
	}

	SECTION("a state registered while the init runs wins, and the other is released") {
		bool loser_destroyed = false;
		DUCKDB_V2_ERROR loser_lookup = DUCKDB_V2_ERROR_API;
		auto loser = new Recorder();
		loser->destroyed = &loser_destroyed;
		loser->destructor_conn = conn;
		loser->destructor_lookup = &loser_lookup;
		auto winner = new Recorder();
		Recorder *recorders[] = {loser, winner};
		void *data = nullptr;
		REQUIRE(RunWithDeadline([&]() {
			        return duckdb_v2_connection_get_or_create_state(conn, key, std::strlen(key), InitRegisteringOwnKey,
			                                                        recorders, &data, nullptr);
		        }) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(data == winner);
		REQUIRE(loser_destroyed);
		REQUIRE(loser_lookup == DUCKDB_V2_ERROR_NONE);
	}

	SECTION("the user data of a failed init is released outside the lock") {
		bool destroyed = false;
		DUCKDB_V2_ERROR lookup = DUCKDB_V2_ERROR_API;
		auto recorder = new Recorder();
		recorder->fail_init = true;
		recorder->destroyed = &destroyed;
		recorder->destructor_conn = conn;
		recorder->destructor_lookup = &lookup;
		REQUIRE(RunWithDeadline([&]() { return RegisterRecorder(conn, recorder); }) != DUCKDB_V2_ERROR_NONE);
		REQUIRE(destroyed);
		REQUIRE(lookup == DUCKDB_V2_ERROR_NONE);
	}

	SECTION("a destructor that uses the connection on removal") {
		bool destroyed = false;
		DUCKDB_V2_ERROR lookup = DUCKDB_V2_ERROR_API;
		auto recorder = new Recorder();
		recorder->destroyed = &destroyed;
		recorder->destructor_conn = conn;
		recorder->destructor_lookup = &lookup;
		REQUIRE(RegisterRecorder(conn, recorder) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(RunWithDeadline([&]() {
			        return duckdb_v2_connection_remove_state(conn, key, std::strlen(key), nullptr);
		        }) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(destroyed);
		REQUIRE(lookup == DUCKDB_V2_ERROR_NONE);
	}
}

TEST_CASE("V2 connection state: options that look into the catalog need a transaction in a callback",
          "[capi_v2][state]") {
	// declared in front of the fixture, the state of the connection points at it
	OptionWrites writes;
	EnvFixture fx;
	// an instance of this interface starts without a database
	ExecSQL(fx.conn, "ATTACH ':memory:' AS mem");
	ExecSQL(fx.conn, "USE mem");
	const char *key = "v2_test.option_writes";
	REQUIRE(duckdb_v2_connection_get_or_create_state(fx.conn, key, std::strlen(key), InitOptionWrites, &writes, nullptr,
	                                                 nullptr) == DUCKDB_V2_ERROR_NONE);
	writes.lines.clear();

	// The transaction of a statement has ended when its commit and query end callbacks run, and no other one can be
	// started there. schema, search_path and default_collation look into the catalog, so they are refused with an
	// error that says so. An option that needs no catalog is written, and so are an empty search path and the
	// binary collation, for which nothing is looked up
	ExecSQL(fx.conn, "SELECT 42");
	auto expected = WithoutTransaction("commit");
	for (auto &line : WithoutTransaction("query end")) {
		expected.push_back(line);
	}
	REQUIRE(writes.lines == expected);

	// inside an explicit transaction the query end callback has that transaction
	writes.lines.clear();
	ExecSQL(fx.conn, "BEGIN");
	REQUIRE(writes.lines == WithTransaction("query end"));

	// the rollback callback and the query end callback behind it have none again
	writes.lines.clear();
	ExecSQL(fx.conn, "ROLLBACK");
	expected = WithoutTransaction("rollback");
	for (auto &line : WithoutTransaction("query end")) {
		expected.push_back(line);
	}
	REQUIRE(writes.lines == expected);

	REQUIRE(duckdb_v2_connection_remove_state(fx.conn, key, std::strlen(key), nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(RunSql(fx.conn, "SELECT 42") == DUCKDB_V2_ERROR_NONE);
}

} // namespace test_capi_v2
