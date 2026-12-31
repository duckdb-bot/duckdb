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

def test_dump_foreign_keys(shell, random_filepath):
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE z(id INTEGER PRIMARY KEY, parent INTEGER REFERENCES z(id));")
        .statement("CREATE TABLE c(id INTEGER PRIMARY KEY, z_id INTEGER REFERENCES z(id));")
        .statement("CREATE TABLE b(c_id INTEGER REFERENCES c(id), z_id INTEGER REFERENCES z(id));")
        .statement("CREATE TABLE a(i INTEGER);")
        .statement("CREATE TABLE d(i INTEGER);")
        .statement("INSERT INTO z VALUES (1, NULL);")
        .statement("INSERT INTO c VALUES (2, 1);")
        .statement("INSERT INTO b VALUES (2, 1);")
        .statement("ALTER TABLE z ADD COLUMN s VARCHAR;")
        .statement(f'.output "{random_filepath.as_posix()}"')
        .statement(".dump")
        .statement(".output")
        .statement(".open :memory:")
        .statement(f'.read "{random_filepath.as_posix()}"')
        .statement(".mode list")
        .statement("SELECT z.id, c.id, b.c_id FROM z, c, b;")
    )
    result = test.run()
    result.check_stdout("1|2|2")
    tables = [line[13] for line in random_filepath.read_text().splitlines() if line.startswith("CREATE TABLE")]
    assert tables == ["a", "d", "z", "c", "b"]

def test_dump_foreign_keys_with_macros(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE SCHEMA s;")
        .statement("CREATE MACRO s.positive(x) AS x > 0;")
        .statement("SET search_path = 'main,s';")
        .statement("CREATE TABLE z(id INTEGER PRIMARY KEY CHECK (positive(id)));")
        .statement("CREATE TABLE a(id INTEGER REFERENCES z(id));")
        .statement("SET search_path = 'main';")
        .statement("CREATE MACRO contains(a, b) AS false;")
        .statement('CREATE MACRO "~~"(a, b) AS false;')
        .statement(".dump")
    )
    result = test.run()
    tables = [line[13] for line in result.stdout.splitlines() if line.startswith("CREATE TABLE")]
    assert tables == ["z", "a"]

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

def test_dump_same_table_name(shell):
    test = (
        ShellTest(shell)
        .statement("ATTACH ':memory:' AS zz;")
        .statement("USE zz;")
        .statement("CREATE SCHEMA s1;")
        .statement("CREATE SCHEMA s1.nested;")
        .statement("CREATE SCHEMA s1.nested.deep;")
        .statement("CREATE SCHEMA s2;")
        .statement("CREATE TABLE tbl AS SELECT 1 AS a;")
        .statement("CREATE TABLE s1.tbl AS SELECT 2 AS b;")
        .statement("CREATE TABLE s1.nested.deep.tbl AS SELECT 3 AS c;")
        .statement("CREATE TABLE s2.tbl AS SELECT 4 AS d, 'x' AS e;")
        .statement("CREATE TEMP TABLE tbl AS SELECT 5 AS f;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout([
        "CREATE TABLE s1.nested.deep.tbl(c INTEGER);;",
        "INSERT INTO s1.nested.deep.tbl VALUES(3);",
        "CREATE TABLE tbl(a INTEGER);;",
        "INSERT INTO main.tbl VALUES(1);",
        "CREATE TABLE s1.tbl(b INTEGER);;",
        "INSERT INTO s1.tbl VALUES(2);",
        "CREATE TABLE s2.tbl(d INTEGER, e VARCHAR);;",
        "INSERT INTO s2.tbl VALUES(4,'x');",
        "CREATE TEMP TABLE tbl(f INTEGER);;",
        "INSERT INTO main.tbl VALUES(5);",
        "COMMIT;",
    ])

def test_dump_attached_database(shell):
    test = (
        ShellTest(shell)
        .statement("ATTACH ':memory:' AS other;")
        .statement("CREATE SCHEMA other.s1;")
        .statement("CREATE TABLE tbl AS SELECT 1 AS a;")
        .statement("CREATE TABLE other.s1.tbl AS SELECT 2 AS b;")
        .statement("CREATE TABLE other.s1.tbl2 AS SELECT 3 AS c;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout([
        "CREATE TABLE tbl(a INTEGER);;",
        "INSERT INTO main.tbl VALUES(1);",
        "CREATE TABLE s1.tbl(b INTEGER);;",
        "INSERT INTO s1.tbl VALUES(2);",
        "CREATE TABLE s1.tbl2(c INTEGER);;",
        "INSERT INTO s1.tbl2 VALUES(3);",
        "COMMIT;",
    ])

def test_dump_load_same_table_name(shell, random_filepath):
    test = (
        ShellTest(shell)
        .statement("CREATE SCHEMA s1;")
        .statement("CREATE TABLE tbl AS SELECT 1 AS a;")
        .statement("CREATE TABLE s1.tbl AS SELECT 2 AS a;")
        .statement("CREATE TEMP TABLE tbl AS SELECT 3 AS a;")
        .statement(f'.output "{random_filepath.as_posix()}"')
        .statement(".dump")
        .statement(".output")
        .statement(".open :memory:")
        .statement(f'.read "{random_filepath.as_posix()}"')
        .statement(".mode csv")
        .statement("SELECT * FROM memory.main.tbl, memory.s1.tbl, temp.main.tbl;")
    )
    result = test.run()
    result.check_stdout("1,2,3")

def test_dump_table_order(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE sqlite_sequence(i INTEGER);")
        .statement("CREATE TABLE a_b(i INTEGER);")
        .statement("CREATE TABLE ab(i INTEGER);")
        .statement('CREATE TABLE "á"(i INTEGER);')
        .statement('CREATE TABLE "×"(i INTEGER);')
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout([
        "CREATE TABLE ab(i INTEGER);;",
        "CREATE TABLE a_b(i INTEGER);;",
        'CREATE TABLE "×"(i INTEGER);;',
        'CREATE TABLE "á"(i INTEGER);;',
        "CREATE TABLE sqlite_sequence(i INTEGER);;",
        "COMMIT;",
    ])
