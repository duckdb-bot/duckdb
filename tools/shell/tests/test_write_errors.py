# fmt: off

import os
import subprocess

import pytest
from conftest import ShellTest

NO_SPACE = "No space left on device"

pytestmark = pytest.mark.skipif(not os.path.exists("/dev/full"), reason="needs a device that has no space")


def run_shell(shell, arguments, **options):
    env = ShellTest(shell).get_environment()
    command = [shell, "-batch", "-no-init", *arguments]
    return subprocess.run(command, text=True, env=env, timeout=60, **{"stderr": subprocess.PIPE, **options})


@pytest.mark.parametrize("arguments", [
    ["-c", "SELECT 42"],
    ["-csv", "-c", "FROM range(100000)"],
    ["-c", "SELECT 42", "-c", "!true"],
    ["-c", "SELECT 42", "-c", ".output /dev/null", "-c", "!true"],
    ["-agent", "-c", "SELECT 42"],
    ["-c", ".help"],
    ["-c", "CREATE TABLE t(i INTEGER)", "-c", ".dump"],
    ["-version"],
    ["-help"],
])
def test_stdout_without_space(shell, arguments):
    with open("/dev/full", "w") as full:
        result = run_shell(shell, arguments, stdout=full)
    assert result.returncode == 1
    assert f'Error: cannot write to "stdout": {NO_SPACE}\n' in result.stderr
    assert result.stderr.count("cannot write") == 1


@pytest.mark.parametrize("query", ["SELECT 42", "FROM range(100000)"])
def test_stdout_without_space_before_output_file(shell, tmp_path, query):
    output = tmp_path / "output.csv"
    arguments = ["-csv", "-c", query, "-c", f".output {output.as_posix()}", "-c", "SELECT 'written'"]
    with open("/dev/full", "w") as full:
        result = run_shell(shell, arguments, stdout=full)
    assert result.returncode == 1
    assert result.stderr.startswith(f'Error: cannot write to "stdout": {NO_SPACE}\n')
    assert result.stderr.count("cannot write") == 1
    assert "written" in output.read_text()


def test_no_output_without_space(shell):
    with open("/dev/full", "w") as full:
        result = run_shell(shell, ["-c", "CREATE TABLE t(i INTEGER)"], stdout=full)
    assert result.returncode == 0
    assert result.stderr == ""


@pytest.mark.parametrize("command", [".output", ".once"])
def test_output_file_without_space(shell, command):
    test = (
        ShellTest(shell)
        .statement(f"{command} /dev/full")
        .statement("SELECT 'lost'")
        .statement(".output")
        .statement("SELECT 'written'")
    )
    result = test.run()
    assert result.status_code == 1
    result.check_stderr(f'Error: cannot write to "/dev/full": {NO_SPACE}')
    assert result.stderr.count("cannot write") == 1
    assert "written" in result.stdout


def test_output_file_without_space_at_exit(shell):
    result = run_shell(shell, ["-c", ".output /dev/full", "-c", "SELECT 'lost'"], stdout=subprocess.PIPE)
    assert result.returncode == 1
    assert result.stderr.startswith(f'Error: cannot write to "/dev/full": {NO_SPACE}\n')


@pytest.mark.parametrize("command", [".output", ".once"])
def test_bail_without_space(shell, command):
    test = (
        ShellTest(shell, ["-bail"])
        .statement(f"{command} /dev/full")
        .statement("SELECT 'lost'")
        .statement(".shell echo next command")
    )
    result = test.run()
    assert result.status_code == 1
    assert result.stdout == ""


def test_changes_without_space(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE t(i INTEGER)")
        .statement(".changes on")
        .statement(".output /dev/full")
        .statement("INSERT INTO t VALUES (42)")
    )
    result = test.run()
    assert result.status_code == 1
    result.check_stderr(NO_SPACE)


def test_output_order(shell):
    # the shell writes the text that stdout holds after the command that reads the output has ended
    arguments = ["-csv", "-noheader", "-c", "SELECT 'stdout'", "-c", ".output '|cat > /dev/null; echo command'"]
    result = run_shell(shell, arguments, stdout=subprocess.PIPE)
    assert result.returncode == 0
    assert result.stderr == ""
    assert result.stdout == "command\nstdout\n"


def test_file_without_space(shell, tmp_path):
    # a file stops at the first error, and the commands behind it do not run
    script = tmp_path / "script.sql"
    script.write_text(".once /dev/full\nSELECT 'lost';\nSELECT 'second';\n")
    result = run_shell(shell, ["-f", script.as_posix(), "-c", "SELECT 'third'"], stdout=subprocess.PIPE)
    assert result.returncode == 1
    assert result.stdout == ""


def test_error_before_read(shell, tmp_path):
    # an earlier error does not stop a file
    script = tmp_path / "script.sql"
    script.write_text("SELECT 'first';\nSELECT 'second';\n")
    test = (
        ShellTest(shell)
        .statement(".once /dev/full")
        .statement("SELECT 'lost'")
        .statement(f".read {script.as_posix()}")
    )
    result = test.run()
    assert result.status_code == 1
    assert "second" in result.stdout


def test_stderr_without_space(shell, tmp_path):
    # the message about the lost text is lost too, but it is no result
    script = tmp_path / "script.sql"
    script.write_text(".output\nSELECT 'written';\n")
    commands = f".output stderr\nSELECT 'lost';\n.read {script.as_posix()}\n"
    with open("/dev/full", "w") as full:
        result = run_shell(shell, [], input=commands, stdout=subprocess.PIPE, stderr=full)
    assert result.returncode == 1
    assert "written" in result.stdout


@pytest.fixture
def closed_pipe():
    read_end, write_end = os.pipe()
    os.close(read_end)
    yield write_end
    os.close(write_end)


def test_closed_pipe(shell, closed_pipe):
    # Python ignores the signal of a closed pipe, and so does the shell without restore_signals
    result = run_shell(shell, ["-c", "SELECT 42"], stdout=closed_pipe, restore_signals=False)
    assert result.returncode == 0
    assert result.stderr == ""


def test_closed_pipe_before_output_file(shell, tmp_path, closed_pipe):
    # the signal of a closed pipe does not end the shell when the output goes to a file
    output = tmp_path / "output.csv"
    arguments = ["-csv", "-c", "SELECT 42", "-c", f".output {output.as_posix()}", "-c", "SELECT 'written'"]
    result = run_shell(shell, arguments, stdout=closed_pipe)
    assert result.returncode == 0
    assert result.stderr == ""
    assert "written" in output.read_text()
