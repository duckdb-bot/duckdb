#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "utf8proc.hpp"

using namespace duckdb;

namespace {

string Lowercase(const string &name) {
	string result(LowerLength(name.c_str(), name.size()), '\0');
	LowerCase(name.c_str(), name.size(), &result[0]);
	return result;
}

//! Names that are equal in uppercase, such as 'σ', 'ς' and 'Σ', are one name
string Uppercase(const string &name) {
	string result;
	auto data = const_data_ptr_cast(name.c_str());
	auto size = NumericCast<utf8proc_ssize_t>(name.size());
	for (utf8proc_ssize_t position = 0; position < size;) {
		utf8proc_int32_t codepoint;
		position += utf8proc_iterate(data + position, size - position, &codepoint);
		utf8proc_uint8_t encoded[4];
		auto length = utf8proc_encode_char(utf8proc_toupper(codepoint), encoded);
		result.append(char_ptr_cast(encoded), NumericCast<idx_t>(length));
	}
	return result;
}

string Map(const string &name, utf8proc_option_t options) {
	utf8proc_uint8_t *mapped = nullptr;
	auto length =
	    utf8proc_map(const_data_ptr_cast(name.c_str()), NumericCast<utf8proc_ssize_t>(name.size()), &mapped, options);
	if (length < 0) {
		throw InternalException("Failed to map \"%s\"", name);
	}
	string result(char_ptr_cast(mapped), NumericCast<idx_t>(length));
	free(mapped);
	return result;
}

//! Names that are equal once normalized and folded, such as 'Straße' and 'STRASSE', are one name. Characters such as
//! the zero width joiner are ignored.
string Fold(const string &name) {
	auto normalized = Map(name, utf8proc_option_t(UTF8PROC_STABLE | UTF8PROC_COMPOSE));
	return Map(normalized, utf8proc_option_t(UTF8PROC_CASEFOLD | UTF8PROC_IGNORE));
}

enum class CaseMode {
	PRESERVE,
	LOWERCASE,
	FOLD,
	NO_IDENTITY,
	STATS_THROW,
	STATS_REFUSED,
	STATS_INTERRUPTED,
	NO_UPPERCASE_IDENTITY
};

//! A file system under "casetest://" that ignores case, by uppercasing names (and keeping or lowercasing them) or by
//! folding them, or that tells case apart but reports no directory identities. Its operations run one at a time.
class CaseTestFileSystem : public BaseFileSystem {
public:
	CaseTestFileSystem(string root_p, CaseMode mode_p)
	    : root(std::move(root_p)), mode(mode_p), local(make_uniq<LocalFileSystem>()) {
	}

	string GetName() const override {
		return "CaseTestFileSystem";
	}
	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, PREFIX);
	}
	bool IsManuallySet() override {
		return true;
	}
	string PathSeparator(const string &) override {
		return "/";
	}
	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		lock_guard<mutex> guard(lock);
		return local->OpenFile(context, Resolve(context, path), flags);
	}
	bool FileExists(Context &context, const string &path) override {
		lock_guard<mutex> guard(lock);
		return local->FileExists(context, Resolve(context, path));
	}
	bool IsPipe(Context &, const string &) override {
		return false;
	}
	bool DirectoryExists(Context &context, const string &path) override {
		lock_guard<mutex> guard(lock);
		return local->DirectoryExists(context, Resolve(context, path));
	}
	bool CreateDirectoryExtended(Context &context, const string &path, const CreateDirectoryOptions &options) override {
		lock_guard<mutex> guard(lock);
		return local->CreateDirectoryExtended(context, Resolve(context, path), options);
	}
	bool RemoveDirectoryExtended(Context &context, const string &path, const RemoveDirectoryOptions &options) override {
		lock_guard<mutex> guard(lock);
		return local->RemoveDirectoryExtended(context, Resolve(context, path), options);
	}
	bool ListFiles(Context &context, const string &path,
	               const std::function<void(const string &, bool)> &callback) override {
		lock_guard<mutex> guard(lock);
		return local->ListFiles(context, Resolve(context, path), callback);
	}
	optional<FileMetadata> GetStatsIfExists(Context &context, const OpenFileInfo &file) override {
		lock_guard<mutex> guard(lock);
		if (mode == CaseMode::STATS_THROW) {
			throw IOException("Cannot get the stats of \"%s\"", file.path);
		}
		if (mode == CaseMode::STATS_REFUSED) {
			throw PermissionException("Not allowed to get the stats of \"%s\"", file.path);
		}
		if (mode == CaseMode::STATS_INTERRUPTED) {
			throw InterruptException();
		}
		auto metadata = local->GetStatsIfExists(context, OpenFileInfo(Resolve(context, file.path)));
		auto uppercase = file.path.find('A') != string::npos;
		if (metadata && (mode == CaseMode::NO_IDENTITY || (mode == CaseMode::NO_UPPERCASE_IDENTITY && uppercase))) {
			metadata->device_id = optional_idx();
			metadata->file_id = optional_idx();
		}
		return metadata;
	}
	void MoveFile(Context &context, const string &source, const string &target) override {
		lock_guard<mutex> guard(lock);
		local->MoveFile(context, Resolve(context, source), Resolve(context, target));
	}
	void RemoveFile(Context &context, const string &path) override {
		lock_guard<mutex> guard(lock);
		local->RemoveFile(context, Resolve(context, path));
	}
	bool TryRemoveFile(Context &context, const string &path) override {
		lock_guard<mutex> guard(lock);
		return local->TryRemoveFile(context, Resolve(context, path));
	}

	static constexpr const char *PREFIX = "casetest://";

private:
	//! The local path of a name, matched to an existing entry regardless of case if the file system ignores case
	string Resolve(Context &context, const string &path) {
		auto result = root;
		for (auto &component : StringUtil::Split(path.substr(string(PREFIX).size()), "/")) {
			auto name = mode == CaseMode::LOWERCASE ? Lowercase(component) : component;
			if (mode == CaseMode::PRESERVE || mode == CaseMode::LOWERCASE) {
				local->ListFiles(context, result, [&](const string &entry, bool) {
					if (Uppercase(entry) == Uppercase(component)) {
						name = entry;
					}
				});
			} else if (mode == CaseMode::FOLD) {
				local->ListFiles(context, result, [&](const string &entry, bool) {
					if (Fold(entry) == Fold(component)) {
						name = entry;
					}
				});
			}
			result = local->JoinPath(result, name);
		}
		return result;
	}

private:
	mutex lock;
	string root;
	CaseMode mode;
	unique_ptr<BaseFileSystem> local;
};

void RegisterCaseTestFileSystem(Connection &con, const string &root, CaseMode mode) {
	VirtualFileSystem::Get(*con.context).RegisterSubSystem(make_uniq<CaseTestFileSystem>(root, mode));
}

void RequireCaseCollision(Connection &con, const string &query) {
	INFO(query);
	auto result = con.Query(query);
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "differ only in case"));
}

} // namespace

TEST_CASE("COPY with PARTITION_BY refuses partitions that a file system ignoring case puts in one directory",
          "[copy][api]") {
	for (auto mode : {CaseMode::PRESERVE, CaseMode::LOWERCASE, CaseMode::FOLD}) {
		INFO("mode " << static_cast<int>(mode));
		auto root = TestCreatePath("copy_partition_case");
		TestDeleteDirectory(root);
		TestCreateDirectory(root);
		DuckDB db(nullptr);
		Connection con(db);
		RegisterCaseTestFileSystem(con, root, mode);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT * FROM (VALUES ('a', 1, 1), ('A', 2, 1), ('b', 3, 2), "
		                          "('B', 4, 3)) v(k, x, j)"));

		// the partitions 'a' and 'A' would write the same file
		duckdb::vector<string> collisions {
		    "COPY t TO 'casetest://out' (FORMAT parquet, PARTITION_BY (k))",
		    "COPY t TO 'casetest://out' (FORMAT csv, PARTITION_BY (k))",
		    "COPY t TO 'casetest://out' (FORMAT parquet, PARTITION_BY (j, k))",
		    // letters beyond ASCII in a PARTITION_PATH
		    "COPY (SELECT * FROM (VALUES ('\xC3\xA4', 1), ('\xC3\x84', 2)) v(k, x)) TO 'casetest://out' (FORMAT "
		    "parquet, PARTITION_BY (k), PARTITION_PATH k)",
		    "COPY (SELECT * FROM (VALUES ('\xCF\x83', 1), ('\xCF\x82', 2)) v(k, x)) TO 'casetest://out' (FORMAT "
		    "parquet, PARTITION_BY (k), PARTITION_PATH k)"};
		auto partition_path_copy = [](const string &values) {
			return "COPY (SELECT * FROM (VALUES " + values +
			       ") v(k, x)) TO 'casetest://out' (FORMAT parquet, PARTITION_BY (k), PARTITION_PATH k)";
		};
		if (mode == CaseMode::FOLD) {
			// equal when folded, but not when uppercased letter by letter
			collisions.push_back(partition_path_copy("('Stra\xC3\x9F"
			                                         "e', 1), ('STRASSE', 2)"));
			// equal once normalized, with a mark that folding changes before the marks are put in order
			collisions.push_back(partition_path_copy("('\xCE\xB1\xCD\x85\xCC\x93', 1), ('\xE1\xBE\x80', 2)"));
			// equal without a zero width joiner
			collisions.push_back(partition_path_copy("('a', 1), ('a\xE2\x80\x8D', 2)"));
		} else {
			// equal when uppercased, but not when folded
			collisions.push_back(partition_path_copy("('\xC4\xB1', 1), ('I', 2)"));
			collisions.push_back(partition_path_copy("('\xC4\xB1\xCC\x81', 1), ('I\xCC\x81', 2)"));
			collisions.push_back(
			    partition_path_copy("('\xCE\xB1\xCD\x85\xCC\x81', 1), ('\xCE\x91\xCE\x99\xCC\x81', 2)"));
		}
		for (auto &query : collisions) {
			RequireCaseCollision(con, query);
			// the failed COPY leaves no files behind
			auto result = con.Query("SELECT count(*) FROM glob('" + root + "/**')");
			REQUIRE(CHECK_COLUMN(result, 0, {0}));
			TestDeleteDirectory(root);
			TestCreateDirectory(root);
		}

		// a directory of one of the partitions exists already
		TestCreateDirectory(root + "/out");
		TestCreateDirectory(root + "/out/k=a");
		RequireCaseCollision(con, "COPY t TO 'casetest://out' (FORMAT parquet, PARTITION_BY (k), OVERWRITE_OR_IGNORE)");
		TestDeleteDirectory(root);
		TestCreateDirectory(root);
#ifndef DUCKDB_NO_THREADS
		// partition directories created by several threads
		REQUIRE_NO_FAIL(con.Query("SET threads = 8"));
		RequireCaseCollision(con, "COPY (SELECT CASE WHEN i % 2 = 0 THEN 'a' ELSE 'A' END AS k, i FROM range(200000) "
		                          "t(i)) TO 'casetest://out' (FORMAT parquet, PARTITION_BY (k))");
		TestDeleteDirectory(root);
		TestCreateDirectory(root);
#endif

		// 'b' and 'B' under different parents, and partitions that differ in more than case
		duckdb::vector<std::pair<string, int64_t>> copies {
		    {"COPY (FROM t WHERE x > 2) TO 'casetest://out' (FORMAT parquet, PARTITION_BY (j, k))", 7},
		    {"COPY (FROM t WHERE x IN (1, 3)) TO 'casetest://out' (FORMAT parquet, PARTITION_BY (k))", 4}};
		for (auto &copy : copies) {
			INFO(copy.first);
			REQUIRE_NO_FAIL(con.Query(copy.first));
			auto result = con.Query("SELECT count(*), sum(x) FROM read_parquet('" + root + "/out/**/*.parquet')");
			REQUIRE(CHECK_COLUMN(result, 0, {2}));
			REQUIRE(CHECK_COLUMN(result, 1, {copy.second}));
			TestDeleteDirectory(root);
			TestCreateDirectory(root);
		}
		TestDeleteDirectory(root);
	}
}

TEST_CASE("COPY with PARTITION_BY on the local file system writes partitions that differ only in case unless it "
          "ignores case",
          "[copy][api]") {
	auto root = TestCreatePath("copy_partition_case_local");
	TestDeleteDirectory(root);
	TestCreateDirectory(root);
	auto &fs = TestLocalFileSystem();
	fs.CreateDirectory(fs.JoinPath(root, "probe"));
	bool ignores_case = fs.DirectoryExists(fs.JoinPath(root, "PROBE"));

	DuckDB db(nullptr);
	Connection con(db);
	auto out = fs.JoinPath(root, "out");
	auto copy =
	    "COPY (SELECT * FROM (VALUES ('a', 1), ('A', 2)) v(k, x)) TO '" + out + "' (FORMAT parquet, PARTITION_BY (k))";
	if (ignores_case) {
		RequireCaseCollision(con, copy);
	} else {
		REQUIRE_NO_FAIL(con.Query(copy));
		auto result =
		    con.Query("SELECT k, x FROM read_parquet('" + out + "/**/*.parquet', hive_partitioning = true) ORDER BY x");
		REQUIRE(CHECK_COLUMN(result, 0, {"a", "A"}));
		REQUIRE(CHECK_COLUMN(result, 1, {1, 2}));
		// both directories exist already
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT * FROM (VALUES ('a', 3), ('A', 4)) v(k, x)) TO '" + out +
		                          "' (FORMAT parquet, PARTITION_BY (k), OVERWRITE_OR_IGNORE)"));
		result =
		    con.Query("SELECT k, x FROM read_parquet('" + out + "/**/*.parquet', hive_partitioning = true) ORDER BY x");
		REQUIRE(CHECK_COLUMN(result, 0, {"a", "A"}));
		REQUIRE(CHECK_COLUMN(result, 1, {3, 4}));
	}
	TestDeleteDirectory(root);
}

TEST_CASE("COPY with PARTITION_BY writes partitions that differ only in case where directories have no identity",
          "[copy][api]") {
	auto root = TestCreatePath("copy_partition_case_no_identity");
	TestDeleteDirectory(root);
	TestCreateDirectory(root);
	TestCreateDirectory(root + "/out");
	TestCreateDirectory(root + "/out/k=a");
	TestCreateDirectory(root + "/out/k=A");
	auto &fs = TestLocalFileSystem();
	auto copy = "COPY (SELECT * FROM (VALUES ('a', 1), ('A', 2)) v(k, x)) TO 'casetest://out' (FORMAT parquet, "
	            "PARTITION_BY (k), OVERWRITE_OR_IGNORE)";
	if (!fs.DirectoryExists(root + "/out/K=A")) {
		for (auto mode :
		     {CaseMode::NO_IDENTITY, CaseMode::STATS_THROW, CaseMode::STATS_REFUSED, CaseMode::NO_UPPERCASE_IDENTITY}) {
			INFO("mode " << static_cast<int>(mode));
			DuckDB db(nullptr);
			Connection con(db);
			RegisterCaseTestFileSystem(con, root, mode);
			REQUIRE_NO_FAIL(con.Query(copy));
			auto result = con.Query("SELECT k, x FROM read_parquet('" + root +
			                        "/out/**/*.parquet', hive_partitioning = true) ORDER BY x");
			REQUIRE(CHECK_COLUMN(result, 0, {"a", "A"}));
			REQUIRE(CHECK_COLUMN(result, 1, {1, 2}));
			// the next mode finds the directories without files
			for (auto &directory : {root + "/out/k=a", root + "/out/k=A"}) {
				TestDeleteDirectory(directory);
				TestCreateDirectory(directory);
			}
		}
	}
	// an interrupt still ends the COPY
	DuckDB db(nullptr);
	Connection con(db);
	RegisterCaseTestFileSystem(con, root, CaseMode::STATS_INTERRUPTED);
	auto result = con.Query(copy);
	REQUIRE(result->HasError());
	REQUIRE(result->GetErrorType() == ExceptionType::INTERRUPT);
	TestDeleteDirectory(root);
}
