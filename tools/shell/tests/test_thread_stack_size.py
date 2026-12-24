import os
import shutil
import subprocess
import sys

import pytest

from conftest import ShellTest

# Whether a probe thread overflows into a neighbouring mapping depends on the address space layout of the run.
RUNS = 10

# Sizes of glibc's optional static TLS surplus (512 by default), part of the static TLS atop a created thread's stack.
STATIC_TLS_SURPLUS_SIZES = range(512, 4608, 512)
RUNS_PER_STATIC_TLS_SURPLUS = 3

# LD_PRELOAD shim with which every thread has another 32 KiB of its stack in use when its function starts.
SHIM_SOURCE = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>

struct thread_start {
	void *(*function)(void *);
	void *argument;
};

static void *start_lower(void *data) {
	struct thread_start start = *(struct thread_start *)data;
	free(data);
	volatile char used[32768];
	for (size_t i = 0; i < sizeof(used); i++) {
		used[i] = 1;
	}
	void *result = start.function(start.argument);
	used[0] = 0;
	return result;
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*function)(void *), void *argument) {
	int (*create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *) = dlsym(RTLD_NEXT, "pthread_create");
	struct thread_start *start = malloc(sizeof(*start));
	start->function = function;
	start->argument = argument;
	return create(thread, attributes, start_lower, start);
}
"""


def run_with_stack_size(shell, stack_size, wrapper=(), environment=None):
    env = dict(os.environ)
    # agent-mode variables of the runner must not switch the shell under test into agent mode
    for key in ShellTest.AGENT_ENVIRONMENT_VARIABLES:
        env.pop(key, None)
    env.update(environment or {})
    result = subprocess.run(
        [*wrapper, shell, "--batch", "--no-init", "--thread-stack-size", stack_size, "-csv", "-c", "SELECT 42"],
        capture_output=True,
        text=True,
        env=env,
        timeout=300,
    )
    if "--thread-stack-size is only supported" in result.stderr:
        pytest.skip("the shell does not support --thread-stack-size on this platform")
    return result


def check_shell_started(result):
    assert result.returncode == 0, f"exit code {result.returncode}\n{result.stdout}\n{result.stderr}"
    assert "42" in result.stdout


@pytest.fixture(scope="module")
def thread_start_shim(tmp_path_factory):
    compiler = next((c for c in (os.environ.get("CC"), "cc", "gcc", "clang") if c and shutil.which(c)), None)
    if compiler is None:
        pytest.skip("no C compiler to build the thread start shim")
    directory = tmp_path_factory.mktemp("thread_start")
    source = directory / "thread_start.c"
    source.write_text(SHIM_SOURCE)
    shim = directory / "thread_start.so"
    build = subprocess.run(
        [compiler, "-shared", "-fPIC", "-O2", "-o", str(shim), str(source), "-ldl"], capture_output=True, text=True
    )
    if build.returncode != 0:
        pytest.skip("cannot build the thread start shim: " + build.stderr)
    return str(shim)


# glibc may give a new thread with a 2 MiB stack the cached 8 MiB stack of a finished one.
@pytest.mark.parametrize("stack_size", ["131072", "2097152", "8388608"])
def test_thread_stack_size_starts_the_shell(shell, stack_size):
    """Sizing the stacks measures what a thread needs before it runs, which must not crash the shell."""
    for _ in range(RUNS):
        check_shell_started(run_with_stack_size(shell, stack_size))


@pytest.mark.parametrize("static_tls_surplus", STATIC_TLS_SURPLUS_SIZES)
def test_thread_stack_size_starts_the_shell_across_static_tls_sizes(shell, static_tls_surplus):
    """The static TLS is part of what a thread needs, its size is sampled here every 512 bytes over 4 KiB."""
    tunables = {"GLIBC_TUNABLES": f"glibc.rtld.optional_static_tls={static_tls_surplus}"}
    for _ in range(RUNS_PER_STATIC_TLS_SURPLUS):
        check_shell_started(run_with_stack_size(shell, "131072", environment=tunables))


def test_thread_stack_size_leaves_room_for_code_that_runs_first(shell, thread_start_shim):
    """A sanitizer runtime needs stack of its own when a thread starts, more than glibc's smallest stack may leave."""
    # a shared AddressSanitizer runtime refuses to start behind the shim unless its order check is off
    environment = {"LD_PRELOAD": thread_start_shim, "ASAN_OPTIONS": "verify_asan_link_order=0"}
    check_shell_started(run_with_stack_size(shell, "131072", environment=environment))


def test_thread_stack_size_reports_an_unusable_default_stack(shell):
    """A default stack size too large to probe is reported as an error, not a crash."""
    prlimit = shutil.which("prlimit")
    if prlimit is None or sys.maxsize <= 2**32:
        pytest.skip("needs prlimit and 64 bit sizes")
    # glibc rounds the limit up to the page size, so the value stays aligned on 4, 16 and 64 KiB pages
    huge = str(2**64 - 65536)
    result = run_with_stack_size(shell, "131072", wrapper=(prlimit, f"--stack={huge}:{huge}", "--"))
    if "ASan cannot proceed" in result.stderr:
        pytest.skip("AddressSanitizer cannot start with this stack limit")
    assert result.returncode == 1, f"exit code {result.returncode}\n{result.stdout}\n{result.stderr}"
    assert f"Failed to map a {huge} byte probe stack" in result.stderr
