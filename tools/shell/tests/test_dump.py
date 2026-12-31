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

@pytest.mark.parametrize("dump_command", [".dump", ".dump --newlines"])
def test_dump_schema_line_breaks_reload(shell, tmp_path, dump_command):
    # the texts in a default, a check, an enum label, an index, a generated column and a view come back when the dump
    # is read, also behind a name with quotes and characters of two bytes
    dump_file = (tmp_path / 'dump.sql').as_posix()
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE defaults(id INTEGER, s VARCHAR DEFAULT E'a\\r\\nb', t VARCHAR DEFAULT E'c\\n\\x03d', "
                   "u VARCHAR DEFAULT E'e\\nf', w VARCHAR DEFAULT E'g\\rh''\\\\');")
        .statement("CREATE TABLE checked(c VARCHAR CHECK (c != E'x\\r\\ny'));")
        .statement("CREATE TABLE labels(e ENUM(E'p\\r\\nq', 'r'));")
        .statement("CREATE TABLE indexed(s VARCHAR);")
        .statement("CREATE INDEX indexed_expression ON indexed((s || E'\\r\\n'));")
        .statement("CREATE VIEW line_break_view AS SELECT E'a\\r\\nb' AS s, E'it''s\\\\\\r\\n' AS t;")
        .statement("CREATE TABLE \"näm'é\"(\"cöl\"\"umn\" VARCHAR DEFAULT E'a\\r\\nb', empty VARCHAR DEFAULT '', "
                   "quoted VARCHAR DEFAULT E'''\\r\\n''', generated VARCHAR GENERATED ALWAYS AS (empty || E'\\r\\n'));")
        .statement(f'.output "{dump_file}"')
        .statement(dump_command)
        .statement(".output")
        .statement("DROP VIEW line_break_view;")
        .statement("DROP TABLE defaults; DROP TABLE checked; DROP TABLE labels; DROP TABLE indexed;")
        .statement("DROP TABLE \"näm'é\";")
        .statement(f'.read "{dump_file}"')
        .statement(".mode list")
        .statement("INSERT INTO defaults(id) VALUES (1);")
        .statement("SELECT hex(encode(s)), hex(encode(t)), hex(encode(u)), hex(encode(w)) FROM defaults;")
        .statement("SELECT hex(encode(s)), hex(encode(t)) FROM line_break_view;")
        .statement("INSERT INTO labels VALUES (E'p\\r\\nq');")
        .statement("SELECT 'label', hex(encode(e::VARCHAR)) FROM labels;")
        .statement("SELECT 'check', contains(constraint_text, chr(13) || chr(10)) FROM duckdb_constraints() "
                   "WHERE table_name = 'checked' AND constraint_type = 'CHECK';")
        .statement("SELECT 'index', contains(sql, chr(13) || chr(10)) FROM duckdb_indexes() "
                   "WHERE index_name = 'indexed_expression';")
        .statement("INSERT INTO \"näm'é\"(empty) VALUES (DEFAULT);")
        .statement("SELECT 'names', hex(encode(\"cöl\"\"umn\")), hex(encode(empty)), hex(encode(quoted)), "
                   "hex(encode(generated)) FROM \"näm'é\";")
    )
    result = test.run()
    result.check_stdout("610D0A62|630A0364|650A66|670D68275C")
    result.check_stdout("610D0A62|697427735C0D0A")
    result.check_stdout("label|700D0A71")
    result.check_stdout("check|true")
    result.check_stdout("index|true")
    result.check_stdout("names|610D0A62||270D0A27|0D0A")

def test_dump_schema_line_breaks(shell):
    # only a text that the shell would not read back as it is becomes an escape string
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE defaults(s VARCHAR DEFAULT E'a\\r\\nb''\\\\', t VARCHAR DEFAULT E'c\\n\\x03d', "
                   "u VARCHAR DEFAULT E'e\\nf', w VARCHAR DEFAULT E'g\\rh''\\\\', x VARCHAR DEFAULT E'\\x03i\\n');")
        .statement("CREATE VIEW line_break_view AS SELECT E'a\\r\\nb' AS s, 'plain' AS t;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout("s VARCHAR DEFAULT(E'a\\r\\nb''\\\\'), t VARCHAR DEFAULT(E'c\\n\x03d'), "
                        "u VARCHAR DEFAULT('e\nf'), w VARCHAR DEFAULT('g\rh''\\'), x VARCHAR DEFAULT('\x03i\n'));")
    result.check_stdout("CREATE VIEW line_break_view AS SELECT E'a\\r\\nb' AS s, 'plain' AS t;")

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
