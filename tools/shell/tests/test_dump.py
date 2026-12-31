# fmt: off

import pytest
import subprocess
import sys
from typing import List
from conftest import ShellTest
import os
from pathlib import Path

def test_dump_create(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE a (i INTEGER);")
        .statement(".changes off")
        .statement("INSERT INTO a VALUES (42);")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout('CREATE TABLE a(i INTEGER)')
    result.check_stdout('COMMIT')

@pytest.mark.parametrize("pattern", [
    "a",
    "a%"
])
def test_dump_specific(shell, pattern):
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE a (i INTEGER);")
        .statement(".changes off")
        .statement("INSERT INTO a VALUES (42);")
        .statement(f".dump {pattern}")
    )
    result = test.run()
    result.check_stdout('CREATE TABLE a(i INTEGER)')

# Original comment: more types, tables and views
def test_dump_mixed(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE a (d DATE, k FLOAT, t TIMESTAMP);")
        .statement("CREATE TABLE b (c INTEGER);")
        .statement(".changes off")
        .statement("INSERT INTO a VALUES (DATE '1992-01-01', 0.3, NOW());")
        .statement("INSERT INTO b SELECT * FROM range(0,10);")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout('CREATE TABLE a(d DATE, k FLOAT, t TIMESTAMP);')

def test_dump_blobs(shell):
    test = (
        ShellTest(shell)
        .statement("create table test(t VARCHAR, b BLOB);")
        .statement(".changes off")
        .statement("insert into test values('literal blob', '\\x07\\x08\\x09');")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout("'\\x07\\x08\\x09'")

def test_dump_newline(shell):
    test = (
        ShellTest(shell)
        .statement("create table newline_data as select concat(chr(10), '\n') s;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout("concat")
    result.check_stdout("chr(10)")

@pytest.mark.parametrize("dump_command", [".dump", ".dump --newlines"])
def test_dump_line_breaks_reload(shell, tmp_path, dump_command):
    # a text that the shell does not read back as it is comes back when the dump is read, with and without the option
    dump_file = (tmp_path / 'dump.sql').as_posix()
    texts = [
        "'a' || chr(13) || chr(10) || 'b'",
        "'a' || chr(13) || 'b'",
        "'a' || chr(10) || 'b'",
        "'a' || chr(13)",
        "chr(13) || chr(10)",
        "'a' || chr(0) || 'b'",
        "'a' || chr(13) || chr(13) || chr(10) || chr(10) || chr(13)",
        "'it''s' || chr(10) || 'ok'",
        "chr(10) || chr(13) || chr(10)",
        "'a' || chr(10) || chr(3) || 'b'",
        "'plain'",
    ]
    rows = ", ".join(f"({i}, {text})" for i, text in enumerate(texts))
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE line_breaks(id INTEGER, s VARCHAR);")
        .statement(f"INSERT INTO line_breaks VALUES {rows};")
        .statement("CREATE TABLE stored AS SELECT id, hex(encode(s)) AS h FROM line_breaks;")
        .statement(f'.output "{dump_file}"')
        .statement(f"{dump_command} line_breaks")
        .statement(".output")
        .statement("DROP TABLE line_breaks;")
        .statement(f'.read "{dump_file}"')
        .statement(".mode list")
        .statement("SELECT count(*), count(*) FILTER (hex(encode(s)) = h) "
                   "FROM stored LEFT JOIN line_breaks USING (id);")
    )
    result = test.run()
    result.check_stdout("11|11")

def test_dump_line_breaks(shell):
    # without the option every line break is written with chr()
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE line_breaks AS SELECT 'a' || chr(13) || chr(10) || 'b' || chr(13) || 'c' AS s;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout("VALUES(concat('a', chr(13), '', chr(10), 'b', chr(13), 'c'));")

def test_dump_newlines_option(shell):
    # the option keeps the line breaks of a text that is read back as it is, and writes the other texts as without it
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE line_breaks(id INTEGER, s VARCHAR);")
        .statement("INSERT INTO line_breaks VALUES (1, 'd' || chr(10) || 'e''f'), (2, 'g' || chr(13) || 'h'), "
                   "(3, 'a' || chr(13) || chr(10) || 'b'), (4, 'c' || chr(10) || chr(0)), "
                   "(5, 'i' || chr(10) || chr(3)), (6, 'j' || chr(3) || chr(10) || 'k');")
        .statement(".dump --newlines")
    )
    result = test.run()
    result.check_stdout("VALUES(1,'d\ne''f');")
    assert "VALUES(2,'g\rh');" in result.stdout
    result.check_stdout("VALUES(3,concat('a', chr(13), '', chr(10), 'b'));")
    result.check_stdout("VALUES(4,concat('c', chr(10), '', chr(0), ''));")
    result.check_stdout("VALUES(5,concat('i', chr(10), '\x03'));")
    result.check_stdout("VALUES(6,'j\x03\nk');")

def test_dump_indexes(shell):
    test = (
        ShellTest(shell)
        .statement("create table integer(i int);")
        .statement("create index i_index on integer(i);")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout("CREATE INDEX i_index")

def test_dump_views(shell):
    test = (
        ShellTest(shell)
        .statement("create table integer(i int);")
        .statement("create view v1 as select * from integer;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout("CREATE VIEW v1")

def test_dump_schema_qualified(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE SCHEMA other;")
        .statement("CREATE TABLE other.t_in_other(a INT);")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout('CREATE SCHEMA IF NOT EXISTS other;')
    result.check_stdout('CREATE TABLE other.t_in_other(a INTEGER);')
    result.check_stdout('COMMIT')

def test_dump_schema_with_data(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE SCHEMA test_schema;")
        .statement("CREATE TABLE test_schema.tbl(x INT, y VARCHAR);")
        .statement(".changes off")
        .statement("INSERT INTO test_schema.tbl VALUES (1, 'hello'), (2, 'world');")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout('CREATE SCHEMA IF NOT EXISTS test_schema;')
    result.check_stdout('CREATE TABLE test_schema.tbl(x INTEGER, y VARCHAR);')
    result.check_stdout("INSERT INTO test_schema.tbl VALUES(1,'hello');")
    result.check_stdout('COMMIT')

def test_dump_multiple_schemas(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE SCHEMA s1;")
        .statement("CREATE SCHEMA s2;")
        .statement("CREATE TABLE s1.t1(a INT);")
        .statement("CREATE TABLE s2.t2(b INT);")
        .statement(".changes off")
        .statement("INSERT INTO s1.t1 VALUES (10);")
        .statement("INSERT INTO s2.t2 VALUES (20);")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout('CREATE SCHEMA IF NOT EXISTS s1;')
    result.check_stdout('CREATE SCHEMA IF NOT EXISTS s2;')
    result.check_stdout('INSERT INTO s1.t1 VALUES(10);')
    result.check_stdout('INSERT INTO s2.t2 VALUES(20);')

def test_dump_quoted_schema(shell):
    test = (
        ShellTest(shell)
        .statement('CREATE SCHEMA "my-schema";')
        .statement('CREATE TABLE "my-schema"."my-table"(a INT);')
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout('CREATE SCHEMA IF NOT EXISTS "my-schema";')
    result.check_stdout('CREATE TABLE "my-schema"."my-table"(a INTEGER);')

def test_dump_if_not_exists(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE SCHEMA other;")
        .statement("CREATE TABLE IF NOT EXISTS other.tbl(x INT);")
        .statement(".changes off")
        .statement("INSERT INTO other.tbl VALUES (42);")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout('CREATE SCHEMA IF NOT EXISTS other;')
    result.check_stdout('INSERT INTO other.tbl VALUES(42);')
    result.check_stdout('COMMIT')
