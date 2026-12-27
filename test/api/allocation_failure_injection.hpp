#pragma once

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <sys/prctl.h>
#include <unistd.h>

// For the one source file of a fault injection executable. It replaces the global operator new of the process, which
// the library then uses as well, so that an allocation of a library function can be made to fail without a hook in
// the library.

//! Which of the next allocations of this thread fails, 1 for the next one and 0 for none
static thread_local size_t fail_new_at = 0;
//! The number of allocations of this thread
static thread_local size_t new_calls = 0;
//! The number of allocations that were made to fail, on any thread
static std::atomic<size_t> failures {0};
//! Called when an allocation is made to fail, before it throws
static void (*on_failed_allocation)() = nullptr;

void *operator new(std::size_t size) {
	new_calls++;
	if (fail_new_at > 0 && --fail_new_at == 0) {
		failures++;
		if (on_failed_allocation) {
			on_failed_allocation();
		}
		throw std::bad_alloc();
	}
	auto result = std::malloc(size == 0 ? 1 : size);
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

// These are not inlined: GCC warns that std::free does not match operator new where it inlines only the operator delete
__attribute__((noinline)) void operator delete(void *pointer) noexcept {
	std::free(pointer);
}

__attribute__((noinline)) void operator delete(void *pointer, std::size_t) noexcept {
	std::free(pointer);
}

__attribute__((noinline)) void operator delete(void *pointer, const std::nothrow_t &) noexcept {
	std::free(pointer);
}

static void Check(bool condition, const char *message) {
	if (!condition) {
		std::fprintf(stderr, "Allocation failure injection: %s\n", message);
		std::abort();
	}
}

//! Ties the executable to the test that started it, whose process ID is the optional argument
//! Returns false when that process is gone already
static bool FollowParentProcess(int argc, char **argv) {
	Check(argc == 1 || argc == 2, "expected an optional parent process ID");
	if (argc == 2) {
		Check(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0, "parent-death signal registration");
		// The test process may have exited before signal registration.
		if (std::to_string(getppid()) != argv[1]) {
			return false;
		}
	}
	return true;
}
