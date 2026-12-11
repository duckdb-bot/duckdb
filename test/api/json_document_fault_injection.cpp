#include "duckdb/common/json_document.hpp"

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <sys/prctl.h>
#include <unistd.h>

// This executable replaces the global operator new, which the libraries then use as well, and wraps the allocation
// functions of C at link time, which reaches the JSON code that is built into it.

//! Which of the next calls of operator new fails, 1 for the next one and 0 for none
static size_t fail_new_at = 0;
//! Whether buffers of yyjson are counted
static bool track_buffers = false;
//! The number of buffers of yyjson that are not released
static int64_t buffer_balance = 0;

extern "C" {
void *__real_malloc(size_t size);
void *__real_realloc(void *pointer, size_t size);
void __real_free(void *pointer);

void *__wrap_malloc(size_t size) {
	auto result = __real_malloc(size);
	if (track_buffers && result) {
		buffer_balance++;
	}
	return result;
}

void *__wrap_realloc(void *pointer, size_t size) {
	auto result = __real_realloc(pointer, size);
	if (track_buffers && !pointer && result) {
		buffer_balance++;
	}
	return result;
}

void __wrap_free(void *pointer) {
	if (track_buffers && pointer) {
		buffer_balance--;
	}
	__real_free(pointer);
}
}

void *operator new(std::size_t size) {
	if (fail_new_at > 0 && --fail_new_at == 0) {
		throw std::bad_alloc();
	}
	auto result = __real_malloc(size == 0 ? 1 : size);
	if (!result) {
		throw std::bad_alloc();
	}
	return result;
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
	try {
		return operator new(size);
	} catch (const std::bad_alloc &) {
		return nullptr;
	}
}

void operator delete(void *pointer) noexcept {
	__real_free(pointer);
}

void operator delete(void *pointer, std::size_t) noexcept {
	__real_free(pointer);
}

void operator delete(void *pointer, const std::nothrow_t &) noexcept {
	__real_free(pointer);
}

using namespace duckdb;

static void Check(bool condition, const char *message) {
	if (!condition) {
		std::fprintf(stderr, "JSON document fault injection: %s\n", message);
		std::abort();
	}
}

//! Fails each call of operator new that the function makes, one per run, until the function succeeds
template <class FUNC>
static void CheckEveryAllocation(FUNC function, const char *leak_message) {
	size_t failures = 0;
	while (true) {
		bool failed = false;
		buffer_balance = 0;
		track_buffers = true;
		fail_new_at = failures + 1;
		try {
			function();
		} catch (const std::bad_alloc &) {
			failed = true;
		}
		fail_new_at = 0;
		track_buffers = false;
		Check(buffer_balance == 0, leak_message);
		if (!failed) {
			break;
		}
		failures++;
	}
	Check(failures > 0, "the function makes no call of operator new that can fail");
}

int main(int argc, char **argv) {
	Check(argc == 1 || argc == 2, "expected an optional parent process ID");
	if (argc == 2) {
		Check(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0, "parent-death signal registration");
		// The test process may have exited before signal registration.
		if (std::to_string(getppid()) != argv[1]) {
			return 1;
		}
	}
	// longer than a string keeps inline
	const std::string json = "{\"key\":\"a value that does not fit into a small string\"}";

	CheckEveryAllocation(
	    [&]() {
		    JSONParseError error;
		    auto document = JSONDocument::TryParse(json.c_str(), json.size(), error);
		    Check(document && !error.has_error, "the document parses");
	    },
	    "JSONDocument::TryParse leaves the parsed document behind");

	JSONParseError error;
	auto document = JSONDocument::TryParse(json.c_str(), json.size(), error);
	Check(document && !error.has_error, "the document parses");
	CheckEveryAllocation([&]() { Check(document->ToString() == json, "the document is written as it was read"); },
	                     "JSONDocument::ToString leaves the written text behind");
	CheckEveryAllocation(
	    [&]() { Check(document->GetRoot().ToString() == json, "the value is written as it was read"); },
	    "JSONValue::ToString leaves the written text behind");

	JSONWriter writer;
	writer.SetRoot(writer.CreateCopy(document->GetRoot()));
	CheckEveryAllocation([&]() { Check(writer.ToString() == json, "the copy is written as it was read"); },
	                     "JSONWriter::ToString leaves the written text behind");
	std::puts("JSON document allocation-failure checks passed");
}
