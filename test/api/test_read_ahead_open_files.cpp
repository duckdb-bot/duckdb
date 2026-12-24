#include "catch.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

class OpenAheadFileSystem;

//! Counts its file as open from its creation to its destruction
class CountedOpenFile {
public:
	CountedOpenFile(OpenAheadFileSystem &fs, string path_p);
	~CountedOpenFile();
	CountedOpenFile(const CountedOpenFile &) = delete;
	CountedOpenFile &operator=(const CountedOpenFile &) = delete;

private:
	OpenAheadFileSystem &counting_fs;
	const string path;
};

//! Keeps its file counted as open until its inner handle is closed
class CountedFileHandle : public FileHandle {
public:
	//! Takes its owners by reference so that a constructor that throws leaves them, and their order, to the caller
	CountedFileHandle(BaseFileSystem &fs, unique_ptr<CountedOpenFile> &&open_file_p, unique_ptr<FileHandle> &&inner_p)
	    : FileHandle(fs, inner_p->path, inner_p->flags), inner(std::move(inner_p)), open_file(std::move(open_file_p)) {
	}
	~CountedFileHandle() override {
		CountedFileHandle::Close();
	}

	void Close() override {
		inner->Close();
		open_file.reset();
	}

	unique_ptr<FileHandle> inner;

private:
	unique_ptr<CountedOpenFile> open_file;
};

//! Serves read-ahead-count://<path> from a local directory, and records the most files counted as open at once
class OpenAheadFileSystem : public BaseFileSystem {
public:
	OpenAheadFileSystem() : local_prefix(TestCreatePath("read_ahead_count_")) {
	}

	static const string &Prefix() {
		static const string prefix = "read-ahead-count://";
		return prefix;
	}

	string MapPath(const string &path) const {
		if (!StringUtil::StartsWith(path, Prefix())) {
			return path;
		}
		return local_prefix + path.substr(Prefix().size());
	}

	string GetName() const override {
		return "OpenAheadFileSystem";
	}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, Prefix());
	}

	bool IsLocalFileSystem() const override {
		return true;
	}

	bool CanSeek() override {
		return true;
	}

	bool FileExists(Context &context, const string &path) override {
		return local_fs.FileExists(context, MapPath(path));
	}

	vector<OpenFileInfo> Glob(Context &context, const string &path) override {
		vector<OpenFileInfo> result;
		if (local_fs.FileExists(context, MapPath(path))) {
			result.emplace_back(path);
		}
		return result;
	}

	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		auto local_path = MapPath(path);
		// counted before the open starts, so the count is never below the number of open files
		auto open_file = make_uniq<CountedOpenFile>(*this, local_path);
		auto inner = local_fs.OpenFile(context, local_path, flags);
		if (!inner) {
			return nullptr;
		}
		return make_uniq<CountedFileHandle>(*this, std::move(open_file), std::move(inner));
	}

	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		local_fs.Read(Inner(handle), buffer, nr_bytes, location);
	}
	int64_t Read(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		return local_fs.Read(Inner(handle), buffer, nr_bytes);
	}
	int64_t GetFileSize(FileHandle &handle) override {
		return local_fs.GetFileSize(Inner(handle));
	}
	timestamp_t GetLastModifiedTime(FileHandle &handle) override {
		return local_fs.GetLastModifiedTime(Inner(handle));
	}
	string GetVersionTag(FileHandle &handle) override {
		return local_fs.GetVersionTag(Inner(handle));
	}
	FileType GetFileType(FileHandle &handle) override {
		return local_fs.GetFileType(Inner(handle));
	}
	FileMetadata Stats(FileHandle &handle) override {
		return local_fs.Stats(Inner(handle));
	}
	void Seek(FileHandle &handle, idx_t location) override {
		local_fs.Seek(Inner(handle), location);
	}
	idx_t SeekPosition(FileHandle &handle) override {
		return local_fs.SeekPosition(Inner(handle));
	}
	bool OnDiskFile(FileHandle &handle) override {
		return local_fs.OnDiskFile(Inner(handle));
	}

	void AddOpenFile(const string &path) {
		lock_guard<mutex> guard(lock);
		open_handles[path]++;
		max_open_files = MaxValue<idx_t>(max_open_files, open_handles.size());
	}
	void RemoveOpenFile(const string &path) {
		lock_guard<mutex> guard(lock);
		if (--open_handles[path] == 0) {
			open_handles.erase(path);
		}
	}
	idx_t MaxOpenFiles() {
		lock_guard<mutex> guard(lock);
		return max_open_files;
	}

private:
	static FileHandle &Inner(FileHandle &handle) {
		return *handle.Cast<CountedFileHandle>().inner;
	}

	LocalFileSystem local_fs;
	const string local_prefix;
	mutex lock;
	unordered_map<string, idx_t> open_handles;
	idx_t max_open_files = 0;
};

CountedOpenFile::CountedOpenFile(OpenAheadFileSystem &fs, string path_p) : counting_fs(fs), path(std::move(path_p)) {
	counting_fs.AddOpenFile(path);
}

CountedOpenFile::~CountedOpenFile() {
	counting_fs.RemoveOpenFile(path);
}

} // namespace

//! Scans many one-row files with a small window and checks the most files open at once
static void CheckFilesOpenAheadOfScan(bool cache_files) {
#ifdef DUCKDB_NO_THREADS
	SKIP_TEST("read-ahead opens files on the async pool");
	return;
#else
	DuckDB db(nullptr);
	Connection con(db);
	auto fs = make_uniq<OpenAheadFileSystem>();
	auto dir = fs->MapPath(OpenAheadFileSystem::Prefix() + "files");
	REQUIRE_NO_FAIL(con.Query("SET partitioned_write_max_open_files = 100"));
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT range AS i, range AS p FROM range(1000)) TO '" + dir +
	                          "' (FORMAT parquet, PARTITION_BY p)"));
	string file_list;
	for (auto &file : TestLocalFileSystem().GlobFiles(dir + "/*/*.parquet")) {
		auto path = OpenAheadFileSystem::Prefix() + "files" + file.path.substr(dir.size());
		file_list += (file_list.empty() ? "'" : ", '") + path + "'";
	}
	auto &counting_fs = *fs;
	VirtualFileSystem::Get(*con.context).RegisterSubSystem(std::move(fs));

	// many scan threads produce jobs for a small window
	const idx_t threads = 32;
	const idx_t async_threads = 4;
	REQUIRE_NO_FAIL(con.Query("SET threads = " + to_string(threads)));
	REQUIRE_NO_FAIL(con.Query("SET async_threads = " + to_string(async_threads)));
	if (cache_files) {
		// a job whose data is in the file cache is queued without a read task
		REQUIRE_NO_FAIL(con.Query("SET cache_local_files = true"));
	}
	auto result = con.Query("SELECT count(*), sum(i) FROM read_parquet([" + file_list + "])");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {1000}));
	REQUIRE(CHECK_COLUMN(result, 1, {499500}));
	// the open window, two files per scan thread and the file the bind opened
	const idx_t open_window = 2 * async_threads;
	REQUIRE(counting_fs.MaxOpenFiles() <= open_window + 2 * threads + 1);
#endif
}

TEST_CASE("Read-ahead keeps the files open ahead of a scan within its window", "[api]") {
	CheckFilesOpenAheadOfScan(false);
}

TEST_CASE("Read-ahead keeps the files open ahead of a scan of cached files within its window", "[api]") {
	CheckFilesOpenAheadOfScan(true);
}
