#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/secret/secret_storage.hpp"
#include "test_helpers.hpp"

#include <sys/stat.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace duckdb;

#ifndef _WIN32
static void assert_correct_permission(string file) {
	struct stat st;
	auto res = lstat(file.c_str(), &st);
	REQUIRE(res == 0);

	// Only permissions should be User Read+Write
	REQUIRE(st.st_mode & (S_IRUSR | S_IWUSR));
	// The rest should be 0
	REQUIRE(!(st.st_mode & (S_IXUSR | S_IRWXG | S_IRWXO)));
}

TEST_CASE("Test file permissions on linux/macos", "[secret][.]") {
	DuckDB db(nullptr);
	Connection con(db);

	if (!db.ExtensionIsLoaded("httpfs")) {
		return;
	}

	// Set custom secret path to prevent interference with other tests
	REQUIRE_NO_FAIL(con.Query("set allow_persistent_secrets=true;"));
	auto secret_dir = TestCreatePath("test_persistent_secret_permissions");
	REQUIRE_NO_FAIL(con.Query("set secret_directory='" + secret_dir + "'"));

	REQUIRE_NO_FAIL(con.Query("CREATE PERSISTENT SECRET oh_so_secret (TYPE S3)"));

	assert_correct_permission(secret_dir + "/" + "oh_so_secret.duckdb_secret");
}

static void assert_duckdb_will_reject_persistent_secret() {
	DuckDB db(nullptr);
	Connection con(db);

	// Set custom secret path to prevent interference with other tests
	REQUIRE_NO_FAIL(con.Query("set allow_persistent_secrets=true;"));
	auto secret_dir = TestCreatePath("test_persistent_secret_permissions");
	REQUIRE_NO_FAIL(con.Query("set secret_directory='" + secret_dir + "'"));

	auto res = con.Query("FROM duckdb_secrets()");
	REQUIRE(res->HasError());
	REQUIRE(StringUtil::Contains(res->GetError(),
	                             "has incorrect permissions! Please set correct permissions or remove file"));
}

TEST_CASE("Test that DuckDB rejects secrets with incorrect permissions on linux/macos", "[secret][.]") {
	DuckDB db(nullptr);
	Connection con(db);

	if (!db.ExtensionIsLoaded("httpfs")) {
		return;
	}

	// Set custom secret path to prevent interference with other tests
	REQUIRE_NO_FAIL(con.Query("set allow_persistent_secrets=true;"));
	auto secret_dir = TestCreatePath("test_persistent_secret_permissions");
	REQUIRE_NO_FAIL(con.Query("set secret_directory='" + secret_dir + "'"));

	REQUIRE_NO_FAIL(con.Query("CREATE PERSISTENT SECRET also_very_secret (TYPE S3)"));

	string secret_path = secret_dir + "/" + "also_very_secret.duckdb_secret";

	mode_t incorrect_permissions[] {S_IRUSR | S_IWUSR | S_IRGRP,  // user rw + group read
	                                S_IRUSR | S_IWUSR | S_IWGRP,  // user rw + group write
	                                S_IRUSR | S_IWUSR | S_IXGRP,  // user rw + group execute
	                                S_IRUSR | S_IWUSR | S_IROTH,  // user rw + other read
	                                S_IRUSR | S_IWUSR | S_IWOTH,  // user rw + other write
	                                S_IRUSR | S_IWUSR | S_IXOTH}; // user rw + other execute

	// Now confirm that for all possible incorrect permissions, we throw
	for (auto perm : incorrect_permissions) {
		chmod(secret_path.c_str(), perm);
		assert_duckdb_will_reject_persistent_secret();
	}

	// Setting back to correct permission should allow us to read it again
	chmod(secret_path.c_str(), S_IRUSR | S_IWUSR);

	// Should be gud now
	DuckDB db2(nullptr);
	Connection con2(db2);
	REQUIRE_NO_FAIL(con2.Query("set allow_persistent_secrets=true;"));
	REQUIRE_NO_FAIL(con2.Query("set secret_directory='" + secret_dir + "'"));
	REQUIRE_NO_FAIL(con2.Query("FROM duckdb_secrets()"));
}
TEST_CASE("A persistent secret in a directory that cannot be searched is reported and is read once it can be",
          "[secret]") {
	if (geteuid() == 0) {
		// directory permissions do not hold the superuser back
		return;
	}
	auto secret_dir = TestCreatePath("pending_secret_directory_permission");
	// a run that was cut short can have left the directory closed
	chmod(secret_dir.c_str(), S_IRWXU);
	{
		DuckDB writer(nullptr);
		Connection writer_con(writer);
		REQUIRE_NO_FAIL(writer_con.Query("SET secret_directory='" + secret_dir + "'"));
		REQUIRE_NO_FAIL(
		    writer_con.Query("CREATE OR REPLACE PERSISTENT SECRET hidden (TYPE http, SCOPE 'http://hidden')"));
	}
	auto secret_file = secret_dir + "/hidden.duckdb_secret";

	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET secret_directory='" + secret_dir + "'"));
	// this starts the secret manager, which lists the file without reading it
	REQUIRE_NO_FAIL(con.Query("CREATE SECRET in_memory (TYPE http, SCOPE 'http://in_memory')"));

	REQUIRE(chmod(secret_dir.c_str(), 0) == 0);
	if (access(secret_file.c_str(), F_OK) == 0) {
		// this file system does not enforce the permissions of the directory
		REQUIRE(chmod(secret_dir.c_str(), S_IRWXU) == 0);
		return;
	}
	auto denied = con.Query("SELECT name FROM duckdb_secrets() ORDER BY name");
	REQUIRE(chmod(secret_dir.c_str(), S_IRWXU) == 0);
	REQUIRE(denied->HasError());
	REQUIRE(StringUtil::Contains(denied->GetError(), "hidden.duckdb_secret"));

	// the file is still there, so the secret is read now
	auto result = con.Query("SELECT name FROM duckdb_secrets() ORDER BY name");
	REQUIRE(CHECK_COLUMN(result, 0, {"hidden", "in_memory"}));
	REQUIRE_NO_FAIL(con.Query("DROP PERSISTENT SECRET hidden"));
}

#endif
