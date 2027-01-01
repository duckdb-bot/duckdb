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

@pytest.mark.parametrize("statements, views", [
    (
        [
            "CREATE VIEW z AS SELECT 42 AS i, 1 AS j;",
            'CREATE VIEW "My View" AS FROM z;',
            'CREATE VIEW h AS SELECT (SELECT max(i) FROM "MY VIEW") AS i, 1 AS j;',
            "CREATE VIEW g AS WITH cte AS (FROM h) FROM cte;",
            "CREATE VIEW f AS SELECT 42 AS i, 1 AS j UNION FROM g;",
            "CREATE VIEW e AS SELECT i, j FROM range(1) JOIN f ON true;",
            "CREATE VIEW d AS FROM (PIVOT e ON j IN (1) USING sum(i));",
            "CREATE VIEW c AS FROM d;",
            "CREATE VIEW i AS SELECT 1 AS i;",
            "CREATE OR REPLACE VIEW c AS FROM d, i;",
            'CREATE VIEW b AS SELECT "1" AS result FROM c;',
        ],
        ["i", "z", '"My View"', "h", "g", "f", "e", "d", "c", "b"],
    ),
    (
        [
            "CREATE SCHEMA mart;",
            "CREATE SCHEMA raw;",
            "CREATE SCHEMA stage;",
            "CREATE TABLE mart.a AS SELECT 1 AS i;",
            "CREATE TABLE raw.b AS SELECT 42 AS i;",
            "CREATE TABLE stage.c AS SELECT 1 AS i;",
            "CREATE VIEW raw.orders AS FROM raw.b;",
            "CREATE VIEW stage.orders AS FROM raw.orders;",
            "CREATE VIEW mart.orders AS FROM stage.orders;",
            "CREATE VIEW orders AS FROM mart.orders;",
        ],
        ["raw.orders", "stage.orders", "mart.orders", "orders"],
    ),
    (
        # the names of CTEs are also the names of views
        [
            "CREATE VIEW stg_orders AS WITH orders AS (SELECT 42 AS i), customers AS (FROM orders) FROM customers;",
            "CREATE VIEW orders AS FROM stg_orders;",
            "CREATE VIEW customers AS WITH RECURSIVE report AS (FROM orders UNION ALL FROM report WHERE false) FROM report;",
            "CREATE VIEW all_orders AS WITH ids AS (FROM customers), customers AS (FROM ids) FROM (FROM customers);",
            "CREATE VIEW all_ids AS WITH RECURSIVE all_orders AS (FROM all_orders UNION ALL FROM all_orders WHERE false) FROM all_orders;",
            "CREATE VIEW report AS FROM all_ids;",
        ],
        ["stg_orders", "orders", "customers", "all_orders", "all_ids", "report"],
    ),
    (
        # the name of a table in the schema of a view is also the name of another view
        [
            "CREATE SCHEMA stage;",
            "CREATE TABLE stage.orders AS SELECT 42 AS i;",
            "USE stage;",
            "CREATE VIEW a AS FROM orders;",
            "USE main;",
            "CREATE VIEW orders AS FROM stage.a;",
        ],
        ["stage.a", "orders"],
    ),
    (
        # a view in another database names the database of the view that it reads
        [
            "CREATE VIEW v AS SELECT 42 AS i;",
            "ATTACH ':memory:' AS archive;",
            "CREATE VIEW archive.w AS FROM memory.v;",
        ],
        ["v", "w"],
    ),
    (
        # a CTE that nothing reads does not need its tables
        [
            "CREATE VIEW z AS WITH unused AS (FROM a) SELECT 42 AS i;",
            "CREATE VIEW a AS FROM z;",
        ],
        ["z", "a"],
    ),
    (
        # the recurring table of a CTE has the name of a view in a schema
        [
            "CREATE SCHEMA recurring;",
            "CREATE TABLE recurring.t(i INTEGER);",
            "CREATE VIEW recurring.z AS SELECT 42 AS i;",
            "CREATE VIEW a AS WITH RECURSIVE z(i) USING KEY (i) AS (SELECT 1 UNION SELECT i FROM recurring.z WHERE false) FROM z;",
            "CREATE VIEW b AS WITH RECURSIVE z AS (SELECT 1 AS i), r(i) AS (SELECT 42 UNION ALL SELECT i FROM recurring.z WHERE false) FROM r;",
        ],
        ["a", "recurring.z", "b"],
    ),
    (
        # a temporary view has the name of a table
        [
            "CREATE TABLE orders AS SELECT 1 AS i;",
            "CREATE VIEW stg_orders AS SELECT i FROM orders;",
            "CREATE TEMP VIEW orders AS SELECT 42 AS j;",
            "CREATE TEMP VIEW customers AS SELECT j FROM orders;",
            "CREATE TEMP VIEW all_customers AS SELECT j FROM temp.main.customers;",
            "CREATE VIEW report AS SELECT j FROM all_customers;",
        ],
        ["stg_orders", "orders", "customers", "all_customers", "report"],
    ),
    (
        # a temporary view has the name of a table in another database
        [
            "ATTACH ':memory:' AS archive;",
            "CREATE TABLE archive.orders(i INTEGER);",
            "CREATE VIEW archive.a AS FROM orders;",
            "CREATE VIEW archive.b AS FROM query('FROM a');",
            "CREATE TEMP VIEW orders AS SELECT 42 AS i;",
        ],
        ["a", "b", "orders"],
    ),
])
def test_dump_view_order(shell, random_filepath, statements, views):
    test = ShellTest(shell)
    for statement in statements:
        test.statement(statement)
    test = (
        test
        .statement(f'.output "{random_filepath.as_posix()}"')
        .statement(".dump")
        .statement(".output")
        .statement(".open :memory:")
        .statement(f'.read "{random_filepath.as_posix()}"')
        .statement(".mode list")
        .statement(f"FROM {views[-1]};")
    )
    result = test.run()
    result.check_stdout("42")
    dump = random_filepath.read_text().splitlines()
    created = [line.split(" AS ")[0].split(" VIEW ")[1] for line in dump if line.startswith(("CREATE VIEW", "CREATE TEMP VIEW"))]
    assert created == views

def test_dump_view_order_in_nested_schema(shell):
    test = (
        ShellTest(shell)
        .statement("CREATE SCHEMA s;")
        .statement("CREATE SCHEMA s.nested;")
        .statement("USE s.nested;")
        .statement("CREATE VIEW z AS SELECT 42 AS i;")
        .statement("CREATE VIEW a AS FROM z;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout([
        "CREATE VIEW s.nested.z AS SELECT 42 AS i;;",
        "CREATE VIEW s.nested.a AS SELECT * FROM z;;",
    ])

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
