# Run the shell with a heap that is exhausted part-way: every malloc fails once a byte budget is spent. Startup, the
# query and the clean-up afterwards then throw std::bad_alloc; the shell must report it, not abort.

import os
import re
import shutil
import subprocess
import sys

import pytest

from conftest import ShellTest

pytestmark = pytest.mark.skipif(
    not sys.platform.startswith("linux"), reason="the malloc shim is preloaded with LD_PRELOAD"
)

# LD_PRELOAD shim: after FAILMALLOC_AFTER bytes have been requested through the malloc family, every request fails.
# With FAILMALLOC_MAIN_THREAD_FROM=N, every request the main thread makes from its N-th one on fails while the other
# threads keep allocating, and with FAILMALLOC_MAIN_THREAD_FROM_SYNC=K that count starts at the main thread's K-th sync
# of a file. FAILMALLOC_MAIN_THREAD_COUNT=M limits this to M requests, and the ones after them succeed again.
# FAILMALLOC_REPORT prints the main thread's request count when it first creates a thread, and at exit the bytes
# requested and the main thread's syncs.
SHIM_SOURCE = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static void *(*real_malloc)(size_t);
static void *(*real_calloc)(size_t, size_t);
static void *(*real_realloc)(void *, size_t);
static int (*real_posix_memalign)(void **, size_t, size_t);
static void *(*real_aligned_alloc)(size_t, size_t);
static void *(*real_memalign)(size_t, size_t);
static int (*real_pthread_create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
static int (*real_fdatasync)(int);
static atomic_size_t total;
static size_t limit = (size_t)-1;
static pid_t main_thread;
static int track_main_thread;
static atomic_size_t main_thread_calls;
static size_t main_thread_from = (size_t)-1;
static size_t main_thread_count = (size_t)-1;
static atomic_size_t main_thread_syncs;
static size_t main_thread_from_sync;
static atomic_int reported_first_thread;
/* dlsym may allocate while the real functions are still unresolved: serve those requests from a static buffer */
static char boot[65536];
static size_t boot_used;
static int initializing;

static void init(void) {
	if (real_malloc) {
		return;
	}
	initializing = 1;
	real_malloc = dlsym(RTLD_NEXT, "malloc");
	real_calloc = dlsym(RTLD_NEXT, "calloc");
	real_realloc = dlsym(RTLD_NEXT, "realloc");
	real_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
	real_aligned_alloc = dlsym(RTLD_NEXT, "aligned_alloc");
	real_memalign = dlsym(RTLD_NEXT, "memalign");
	real_pthread_create = dlsym(RTLD_NEXT, "pthread_create");
	real_fdatasync = dlsym(RTLD_NEXT, "fdatasync");
	const char *env = getenv("FAILMALLOC_AFTER");
	if (env) {
		limit = strtoull(env, NULL, 10);
	}
	/* the first request comes from the main thread, before any other thread exists */
	main_thread = getpid();
	env = getenv("FAILMALLOC_MAIN_THREAD_FROM");
	if (env) {
		main_thread_from = strtoull(env, NULL, 10);
	}
	track_main_thread = env != NULL || getenv("FAILMALLOC_REPORT") != NULL;
	env = getenv("FAILMALLOC_MAIN_THREAD_COUNT");
	if (env) {
		main_thread_count = strtoull(env, NULL, 10);
	}
	env = getenv("FAILMALLOC_MAIN_THREAD_FROM_SYNC");
	if (env) {
		main_thread_from_sync = strtoull(env, NULL, 10);
	}
	initializing = 0;
}

static int on_main_thread(void) {
	return (pid_t)syscall(SYS_gettid) == main_thread;
}

static void *boot_alloc(size_t n) {
	void *p = boot + boot_used;
	boot_used += (n + 15) & ~(size_t)15;
	return boot_used <= sizeof(boot) ? p : NULL;
}

static int over(size_t n) {
	size_t t = atomic_fetch_add(&total, n) + n;
	if (t > limit) {
		errno = ENOMEM;
		return 1;
	}
	if (track_main_thread && on_main_thread()) {
		size_t c = atomic_fetch_add(&main_thread_calls, 1) + 1;
		if (c >= main_thread_from && c - main_thread_from < main_thread_count &&
		    atomic_load(&main_thread_syncs) >= main_thread_from_sync) {
			errno = ENOMEM;
			return 1;
		}
	}
	return 0;
}

void *malloc(size_t n) {
	if (initializing) {
		return boot_alloc(n);
	}
	init();
	return over(n) ? NULL : real_malloc(n);
}

void *calloc(size_t a, size_t b) {
	if (initializing) {
		void *p = boot_alloc(a * b);
		if (p) {
			memset(p, 0, a * b);
		}
		return p;
	}
	init();
	return over(a * b) ? NULL : real_calloc(a, b);
}

void *realloc(void *p, size_t n) {
	init();
	return over(n) ? NULL : real_realloc(p, n);
}

int posix_memalign(void **r, size_t al, size_t n) {
	init();
	return over(n) ? ENOMEM : real_posix_memalign(r, al, n);
}

void *aligned_alloc(size_t al, size_t n) {
	init();
	return over(n) ? NULL : real_aligned_alloc(al, n);
}

void *memalign(size_t al, size_t n) {
	init();
	return over(n) ? NULL : real_memalign(al, n);
}

/* with FAILMALLOC_REPORT set, print the main thread's request count the first time it creates a thread */
int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*f)(void *), void *arg) {
	init();
	if (track_main_thread && getenv("FAILMALLOC_REPORT") && on_main_thread() &&
	    !atomic_exchange(&reported_first_thread, 1)) {
		char buf[64];
		int n = snprintf(buf, sizeof(buf), "failmalloc_first_thread=%zu\n", (size_t)atomic_load(&main_thread_calls));
		write(2, buf, (size_t)n);
	}
	return real_pthread_create(t, a, f, arg);
}

/* the main thread's request count starts again at its FAILMALLOC_MAIN_THREAD_FROM_SYNC-th sync of a file */
int fdatasync(int fd) {
	init();
	if (track_main_thread && on_main_thread() &&
	    atomic_fetch_add(&main_thread_syncs, 1) + 1 == main_thread_from_sync) {
		atomic_store(&main_thread_calls, 0);
	}
	return real_fdatasync(fd);
}

/* with FAILMALLOC_REPORT set, print the bytes requested through the shim and the main thread's syncs at exit */
__attribute__((destructor)) static void report(void) {
	if (getenv("FAILMALLOC_REPORT")) {
		char buf[128];
		int n = snprintf(buf, sizeof(buf), "failmalloc_total_bytes=%zu\nfailmalloc_main_thread_syncs=%zu\n",
		                 (size_t)atomic_load(&total), (size_t)atomic_load(&main_thread_syncs));
		write(2, buf, (size_t)n);
	}
}
"""

STARTUP_SQL = "SELECT 42"
# a write to a file database commits through the write ahead log, on the main thread, and the database does not
# checkpoint at exit, so the budgets below end in the commit or earlier
WAL_COMMIT_SQL = (
    "SET threads = 1;\nPRAGMA disable_checkpoint_on_shutdown;\n"
    "CREATE TABLE t AS SELECT range AS i FROM range(1000);\nSELECT 42;"
)
# more rows than a row group holds are a bulk append, whose commit first writes the rows to the database file and
# syncs it, then appends them to the table and writes the write ahead log
BULK_COMMIT_SQL = (
    "SET threads = 1;\nPRAGMA disable_checkpoint_on_shutdown;\n"
    "CREATE TABLE t AS SELECT range AS i FROM range(200000);\nSELECT 42;"
)
# one commit of a bulk append and of a smaller append, whose rows it writes to the write ahead log
TWO_TABLES_COMMIT_SQL = (
    "SET threads = 1;\nPRAGMA disable_checkpoint_on_shutdown;\n"
    "CREATE TABLE bulk (i BIGINT);\nCREATE TABLE small (i BIGINT);\nBEGIN;\n"
    "INSERT INTO bulk SELECT range FROM range(200000);\nINSERT INTO small SELECT range FROM range(20000);\n"
    "COMMIT;\nSELECT 42;\n"
)
# the rows of that commit and the rows of the commit after it
COUNT_ROWS_SQL = (
    ".mode csv\n.headers off\n"
    "SELECT count(*) FILTER (i >= 0), count(*) FILTER (i < 0) FROM (FROM bulk UNION ALL FROM small);\n"
)
# needs far more memory than startup, so every budget below exhausts the heap inside the query
LARGE_SQL = "SELECT " + ",".join(["1"] * 200000)


def run_with_malloc_budget(
    shell,
    shim,
    sql,
    budget=None,
    report=False,
    database=":memory:",
    main_thread_from=None,
    main_thread_from_sync=None,
    main_thread_count=None,
):
    env = dict(os.environ)
    # agent-mode variables of the runner must not switch the shell under test into agent mode
    for key in ShellTest.AGENT_ENVIRONMENT_VARIABLES:
        env.pop(key, None)
    env["LD_PRELOAD"] = shim
    env.pop("FAILMALLOC_AFTER", None)
    env.pop("FAILMALLOC_REPORT", None)
    env.pop("FAILMALLOC_MAIN_THREAD_FROM", None)
    env.pop("FAILMALLOC_MAIN_THREAD_FROM_SYNC", None)
    env.pop("FAILMALLOC_MAIN_THREAD_COUNT", None)
    if budget is not None:
        env["FAILMALLOC_AFTER"] = str(budget)
    if main_thread_from is not None:
        env["FAILMALLOC_MAIN_THREAD_FROM"] = str(main_thread_from)
    if main_thread_from_sync is not None:
        env["FAILMALLOC_MAIN_THREAD_FROM_SYNC"] = str(main_thread_from_sync)
    if main_thread_count is not None:
        env["FAILMALLOC_MAIN_THREAD_COUNT"] = str(main_thread_count)
    if report:
        env["FAILMALLOC_REPORT"] = "1"
    # the SQL goes through stdin: the large query does not fit in an argument
    return subprocess.run(
        [shell, "--batch", "--no-init", database],
        input=sql.encode(),
        capture_output=True,
        env=env,
        timeout=300,
    )


@pytest.fixture(scope="module")
def malloc_shim(tmp_path_factory):
    compiler = os.environ.get("CC")
    if not compiler or not shutil.which(compiler):
        compiler = next((c for c in ("cc", "gcc", "clang") if shutil.which(c)), None)
    if not compiler:
        pytest.skip("no C compiler to build the malloc shim")
    directory = tmp_path_factory.mktemp("failmalloc")
    source = directory / "failmalloc.c"
    source.write_text(SHIM_SOURCE)
    shim = directory / "failmalloc.so"
    build = subprocess.run(
        [compiler, "-shared", "-fPIC", "-O2", "-o", str(shim), str(source), "-ldl"],
        capture_output=True,
        text=True,
    )
    if build.returncode != 0:
        pytest.skip("cannot build the malloc shim: " + build.stderr)
    return str(shim)


# a complete run with the report on, the tests skip when the shim intercepts nothing under a sanitizer runtime
def report_run(request, malloc_shim, sql=STARTUP_SQL, database=":memory:"):
    shell = request.config.getoption("--shell-binary")
    if not shell:
        raise ValueError("Please provide a shell binary path to the tester, using '--shell-binary <path_to_cli>'")
    result = run_with_malloc_budget(shell, malloc_shim, sql, report=True, database=database)
    assert result.returncode == 0, result.stderr
    assert b"42" in result.stdout, result.stdout
    match = re.search(rb"failmalloc_total_bytes=(\d+)", result.stderr)
    if not match or int(match.group(1)) == 0:
        pytest.skip("the malloc shim does not intercept the allocations of this shell binary")
    return result, int(match.group(1))


# the bytes a plain `SELECT 42` run requests through the shim, so the budgets below scale with the build
@pytest.fixture(scope="module")
def startup_bytes(request, malloc_shim):
    _, total_bytes = report_run(request, malloc_shim)
    return total_bytes


# the requests the main thread makes before it starts the first worker thread: the failures below begin around there
@pytest.fixture(scope="module")
def first_thread_calls(request, malloc_shim):
    result, _ = report_run(request, malloc_shim)
    match = re.search(rb"failmalloc_first_thread=(\d+)", result.stderr)
    if not match:
        pytest.skip("this shell binary starts no worker thread")
    return int(match.group(1))


def check_out_of_memory_exit(result):
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert b"Out of Memory" in result.stderr, result.stderr
    assert b"terminate called" not in result.stderr, result.stderr


# the heap runs out during startup, the query, the output or the clean-up
@pytest.mark.parametrize("fraction", [0.1, 0.25, 0.5, 0.75, 0.9, 0.95])
def test_malloc_failure_startup(shell, malloc_shim, startup_bytes, fraction):
    result = run_with_malloc_budget(shell, malloc_shim, STARTUP_SQL, budget=int(startup_bytes * fraction))
    check_out_of_memory_exit(result)


# the heap runs out after the connection exists, while a large query is parsed, bound or executed
@pytest.mark.parametrize("factor", [1.05, 1.25, 1.5, 2.0, 3.0])
def test_malloc_failure_large_query(shell, malloc_shim, startup_bytes, factor):
    result = run_with_malloc_budget(shell, malloc_shim, LARGE_SQL, budget=int(startup_bytes * factor))
    check_out_of_memory_exit(result)


# the heap runs out while the result is rendered or the shell shuts down: whether the query still completes depends
# on the exact budget, but the shell must never abort
@pytest.mark.parametrize("fraction", [0.96, 0.97, 0.98, 0.99])
def test_malloc_failure_tail(shell, malloc_shim, startup_bytes, fraction):
    result = run_with_malloc_budget(shell, malloc_shim, STARTUP_SQL, budget=int(startup_bytes * fraction))
    assert result.returncode in (0, 1), (result.returncode, result.stderr)
    assert b"terminate called" not in result.stderr, result.stderr
    if result.returncode == 1:
        assert b"Out of Memory" in result.stderr, result.stderr


# the bytes a run that writes a file database and commits it through the write ahead log requests through the shim
@pytest.fixture(scope="module")
def wal_commit_bytes(request, malloc_shim, tmp_path_factory):
    database = str(tmp_path_factory.mktemp("failmalloc_wal") / "report.db")
    _, total_bytes = report_run(request, malloc_shim, WAL_COMMIT_SQL, database)
    return total_bytes


# the heap runs out after startup, while the table is built or while it is written to the write ahead log and
# committed, and the shell must report the error rather than abort. The budgets are placed in the lower part of the
# span between the startup bytes and the complete run, since the share of startup differs between machines and the
# upper part reaches the rollback of the failed commit and the shutdown, which have failures of their own
@pytest.mark.parametrize("fraction", [0.2, 0.3, 0.4, 0.5, 0.6])
def test_malloc_failure_wal_commit(shell, malloc_shim, startup_bytes, wal_commit_bytes, tmp_path, fraction):
    database = str(tmp_path / "failmalloc.db")
    budget = startup_bytes + int((wal_commit_bytes - startup_bytes) * fraction)
    result = run_with_malloc_budget(shell, malloc_shim, WAL_COMMIT_SQL, budget=budget, database=database)
    assert result.returncode in (0, 1), (result.returncode, result.stderr)
    assert b"terminate called" not in result.stderr, result.stderr
    if result.returncode == 1:
        assert b"Out of Memory" in result.stderr, result.stderr


# the number of the main thread's sync that ends the flush of a bulk append at commit, which is the one before its
# last, the sync of the write ahead log
def find_flush_sync(request, malloc_shim, sql, database):
    result, _ = report_run(request, malloc_shim, sql, database)
    syncs = re.search(rb"failmalloc_main_thread_syncs=(\d+)", result.stderr)
    if not syncs or int(syncs.group(1)) < 2:
        pytest.skip("this shell binary does not sync the database file and the write ahead log with fdatasync")
    return int(syncs.group(1)) - 1


@pytest.fixture(scope="module")
def bulk_commit_flush_sync(request, malloc_shim, tmp_path_factory):
    database = str(tmp_path_factory.mktemp("failmalloc_bulk") / "report.db")
    return find_flush_sync(request, malloc_shim, BULK_COMMIT_SQL, database)


@pytest.fixture(scope="module")
def two_tables_commit_flush_sync(request, malloc_shim, tmp_path_factory):
    database = str(tmp_path_factory.mktemp("failmalloc_two_tables") / "report.db")
    return find_flush_sync(request, malloc_shim, TWO_TABLES_COMMIT_SQL, database)


# the heap runs out for the main thread once the commit of a bulk append has synced the rows it wrote to the database
# file, from the first request after that sync to the fortieth. There the commit appends the rows to the table and
# starts to write the write ahead log, in steps that cannot throw, and the shell must report the error, not abort
@pytest.mark.parametrize("offset", range(1, 41))
def test_malloc_failure_bulk_commit(shell, malloc_shim, bulk_commit_flush_sync, tmp_path, offset):
    database = str(tmp_path / "failmalloc.db")
    result = run_with_malloc_budget(
        shell,
        malloc_shim,
        BULK_COMMIT_SQL,
        database=database,
        main_thread_from=offset,
        main_thread_from_sync=bulk_commit_flush_sync,
    )
    check_out_of_memory_exit(result)


# the heap runs out for the main thread only for a moment of the commit, around the end of the append to the tables or
# while the rows are written to the write ahead log. The commit fails, and neither the next commit nor a checkpoint may
# make any of its rows durable. The next commit succeeds unless the rollback failed and invalidated the database
@pytest.mark.parametrize("checkpoint", ["", "CHECKPOINT;\n"], ids=["next_commit", "checkpoint"])
@pytest.mark.parametrize(
    "count,offset",
    [(4, offset) for offset in range(110, 191, 5)] + [(12, offset) for offset in range(150, 301, 25)],
)
def test_malloc_failure_failed_commit(
    shell, malloc_shim, two_tables_commit_flush_sync, tmp_path, count, offset, checkpoint
):
    database = str(tmp_path / "failmalloc.db")
    result = run_with_malloc_budget(
        shell,
        malloc_shim,
        TWO_TABLES_COMMIT_SQL + "INSERT INTO bulk VALUES (-1);\n" + checkpoint,
        database=database,
        main_thread_from=offset,
        main_thread_from_sync=two_tables_commit_flush_sync,
        main_thread_count=count,
    )
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert b"Allocation failure" in result.stderr, result.stderr
    expected_rows = b"0,0" if b"invalidated" in result.stderr else b"0,1"
    reopened = run_with_malloc_budget(shell, malloc_shim, COUNT_ROWS_SQL, database=database)
    assert reopened.stdout.strip() == expected_rows, (reopened.stdout, reopened.stderr, result.stderr)


# the heap runs out for the main thread while the scheduler launches its worker threads, from the allocation that
# precedes the first thread to the ones after it: the scheduler must keep every thread it started, not abort
@pytest.mark.parametrize("offset", range(61))
def test_malloc_failure_thread_launch(shell, malloc_shim, first_thread_calls, offset):
    result = run_with_malloc_budget(shell, malloc_shim, STARTUP_SQL, main_thread_from=first_thread_calls + offset)
    check_out_of_memory_exit(result)


# the heap runs out for the main thread in the requests before it launches the first worker thread, where the database
# attaches its first database and commits that. The commit first builds the error that its steps report when memory
# runs out, and when that fails the shell must report it as well, not abort
@pytest.mark.parametrize("offset", range(1, 31))
def test_malloc_failure_startup_commit(shell, malloc_shim, first_thread_calls, offset):
    if first_thread_calls <= offset:
        pytest.skip("the malloc shim counts too few requests of this shell binary before its first thread")
    result = run_with_malloc_budget(shell, malloc_shim, STARTUP_SQL, main_thread_from=first_thread_calls - offset)
    check_out_of_memory_exit(result)
