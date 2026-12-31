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

def test_dump_union_variant(shell, tmp_path):
    dump_file = (tmp_path / 'dump.sql').as_posix()
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE s(id INTEGER, u UNION(num INTEGER, str VARCHAR), n UNION(a INTEGER, b INTEGER), "
                   "v VARIANT);")
        .statement("INSERT INTO s VALUES (1, 42, union_value(b := 7), 5::VARIANT);")
        .statement("INSERT INTO s VALUES (2, 'duck', union_value(a := 7), DATE '2020-01-01'::VARIANT);")
        .statement("INSERT INTO s VALUES (3, '42', NULL, '5'::VARIANT), (4, NULL, NULL, NULL);")
        .statement("INSERT INTO s VALUES (5, union_value(num := NULL), NULL, 5::SMALLINT::VARIANT);")
        .statement(f".output {dump_file}")
        .statement(".dump")
        .statement(".output")
        .statement("DROP TABLE s;")
        .statement(f".read {dump_file}")
        .statement(".mode list")
        .statement(".nullvalue NULL")
        .statement("SELECT id, u, union_tag(u), n, union_tag(n), v, variant_typeof(v) FROM s ORDER BY id;")
    )
    result = test.run()
    result.check_stdout([
        "1|42|num|7|b|5|INT32",
        "2|duck|str|7|a|2020-01-01|DATE",
        "3|42|str|NULL|NULL|5|VARCHAR",
        "4|NULL|NULL|NULL|NULL|NULL|VARIANT_NULL",
        "5|NULL|num|NULL|NULL|5|INT16",
    ])

def test_dump_nested_union_variant(shell, tmp_path):
    dump_file = (tmp_path / 'dump.sql').as_posix()
    union_type = "UNION(num INTEGER, str VARCHAR)"
    test = (
        ShellTest(shell)
        .statement(f"CREATE TABLE s(id INTEGER, lu {union_type}[], su STRUCT(u {union_type}, k INTEGER));")
        .statement(f"ALTER TABLE s ADD COLUMN mu MAP(VARCHAR, {union_type});")
        .statement("ALTER TABLE s ADD COLUMN lv VARIANT[];")
        .statement("ALTER TABLE s ADD COLUMN v VARIANT;")
        .statement("INSERT INTO s VALUES (1, [union_value(num := 1), union_value(str := 'x'), NULL], "
                   "{'u': union_value(num := 2), 'k': 5}, MAP {'k': union_value(num := 3)}, "
                   "[1::VARIANT, 'x'::VARIANT], {'a': 1, 'b': [DATE '2020-01-01']}::VARIANT);")
        .statement("INSERT INTO s VALUES (2, [], {'u': NULL, 'k': NULL}, MAP {}, [], [1, 2]::VARIANT);")
        .statement("INSERT INTO s VALUES (3, NULL, NULL, NULL, NULL, NULL);")
        .statement(f".output {dump_file}")
        .statement(".dump")
        .statement(".output")
        .statement("DROP TABLE s;")
        .statement(f".read {dump_file}")
        .statement(".mode list")
        .statement(".nullvalue NULL")
        .statement("SELECT id, lu, [union_tag(x) FOR x IN lu], union_tag(su.u), su.k, "
                   "[union_tag(x) FOR x IN map_values(mu)] FROM s ORDER BY id;")
        .statement("SELECT id, lv, [variant_typeof(x) FOR x IN lv], v, variant_typeof(v), variant_typeof(v.a), "
                   "variant_typeof(v.b[1]) FROM s ORDER BY id;")
    )
    result = test.run()
    result.check_stdout([
        "1|[1, x, NULL]|[num, str, NULL]|num|5|[num]",
        "2|[]|[]|NULL|NULL|[]",
        "3|NULL|NULL|NULL|NULL|NULL",
    ])
    result.check_stdout([
        "1|[1, x]|[INT32, VARCHAR]|{'a': 1, 'b': [2020-01-01]}|OBJECT(a, b)|INT32|DATE",
        "2|[]|[]|[1, 2]|ARRAY(2)|VARIANT_NULL|VARIANT_NULL",
        "3|NULL|NULL|NULL|VARIANT_NULL|VARIANT_NULL|VARIANT_NULL",
    ])

@pytest.mark.parametrize("dump_command, escaped", [
    (".dump", True),
    (".dump --newlines", False),
])
def test_dump_union_text(shell, tmp_path, dump_command, escaped):
    # a text inside a union is written as a text column is
    dump_file = (tmp_path / 'dump.sql').as_posix()
    text = "concat('it''s', chr(10), 'two')"
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE s(id INTEGER, u UNION(num INTEGER, str VARCHAR), t VARCHAR, "
                   "st STRUCT(u UNION(num INTEGER, str VARCHAR), t VARCHAR));")
        .statement(f"INSERT INTO s VALUES (1, {text}, {text}, {{'u': 1, 't': {text}}});")
        .statement(f".output {dump_file}")
        .statement(dump_command)
        .statement(".output")
        .statement("DROP TABLE s;")
        .statement(f".read {dump_file}")
        .statement(".mode list")
        .statement(f"SELECT id, union_tag(u), u.str = {text}, t = u.str, st.t = u.str, union_tag(st.u) FROM s;")
        .statement("SELECT (length(content) - length(replace(content, 'chr(10)', ''))) // 7 AS escaped_texts "
                   f"FROM read_text('{dump_file}');")
    )
    result = test.run()
    result.check_stdout("1|str|true|true|true|num")
    # the texts of the union and of the struct are escaped as the text of the column is
    result.check_stdout(["escaped_texts", "3" if escaped else "0"])

def test_dump_union_text_with_null_byte(shell, tmp_path):
    dump_file = (tmp_path / 'dump.sql').as_posix()
    text = "concat('a', chr(0), 'b', chr(13))"
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE s(id INTEGER, lu UNION(num INTEGER, str VARCHAR)[]);")
        .statement(f"INSERT INTO s VALUES (1, [union_value(str := {text})]);")
        .statement(f".output {dump_file}")
        .statement(".dump")
        .statement(".output")
        .statement("DROP TABLE s;")
        .statement(f".read {dump_file}")
        .statement(".mode list")
        .statement(f"SELECT id, union_tag(lu[1]), lu[1].str = {text}, length(lu[1].str) FROM s;")
    )
    result = test.run()
    result.check_stdout("1|str|true|4")

def test_dump_variant_text_with_null_byte(shell, tmp_path):
    dump_file = (tmp_path / 'dump.sql').as_posix()
    text = "concat('a', chr(0), 'b''c')"
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE s(id INTEGER, v VARIANT);")
        .statement(f"INSERT INTO s VALUES (1, {text}::VARIANT), (2, {{'k': {text}}}::VARIANT), (3, chr(0)::VARIANT);")
        .statement(f".output {dump_file}")
        .statement(".dump")
        .statement(".output")
        .statement("DROP TABLE s;")
        .statement(f".read {dump_file}")
        .statement(".mode list")
        .statement(".nullvalue NULL")
        .statement(f"SELECT id, variant_typeof(v), v::VARCHAR = {text}, v.k::VARCHAR = {text}, v::VARCHAR = chr(0) "
                   "FROM s ORDER BY id;")
    )
    result = test.run()
    result.check_stdout([
        "1|VARCHAR|true|NULL|false",
        "2|OBJECT(k)|false|true|false",
        "3|VARCHAR|false|NULL|true",
    ])

def test_dump_variant_key_with_null_byte(shell):
    # the key of an object cannot be written, so the dump says so and does not end with a commit
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE s AS SELECT '{\"a\\u0000b\": 1}'::JSON::VARIANT AS v;")
        .statement(".dump")
    )
    result = test.run()
    result.check_stderr("A name with a NUL byte cannot be written as SQL")
    assert "ROLLBACK; -- due to errors" in result.stdout
    assert "INSERT INTO" not in result.stdout

def test_mode_insert_union_search_path(shell, tmp_path):
    # macros of the loading session with the names of the functions in the SQL do not change the values
    insert_file = (tmp_path / 'insert.sql').as_posix()
    union_type = "UNION(s VARCHAR, n INTEGER)"
    text = "system.main.concat('a', system.main.chr(0), 'b')"
    test = (
        ShellTest(shell)
        .statement(f"CREATE TABLE source(id INTEGER, u {union_type}, l {union_type}[], st STRUCT(u {union_type}));")
        .statement(f"ALTER TABLE source ADD COLUMN m MAP(VARCHAR, {union_type});")
        .statement("ALTER TABLE source ADD COLUMN v VARIANT;")
        .statement("INSERT INTO source VALUES (1, union_value(s := 'hello'), [union_value(s := 'hello')], "
                   f"{{'u': union_value(s := 'hello')}}, MAP {{'k': union_value(s := 'hello')}}, {text}::VARIANT);")
        .statement("CREATE TABLE target AS SELECT * FROM source WHERE false;")
        .statement("CREATE SCHEMA custom;")
        .statement("CREATE MACRO custom.union_value(s) AS 'changed';")
        .statement("CREATE MACRO custom.list_value(x) AS system.main.list_value('changed');")
        .statement("CREATE MACRO custom.struct_pack(u) AS system.main.struct_pack(u := 'changed');")
        .statement("CREATE MACRO custom.map(k, v) AS system.main.map(['k'], ['changed']);")
        .statement("CREATE MACRO custom.concat(a, b, c) AS 'changed';")
        .statement("CREATE MACRO custom.chr(a) AS 'changed';")
        .statement(".headers off")
        .statement(".mode insert target")
        .statement(f".output {insert_file}")
        .statement("SELECT * FROM source;")
        .statement(".output")
        .statement(".mode list")
        .statement("SET search_path = 'custom,main';")
        .statement(f".read {insert_file}")
        .statement(f"SELECT id, u.s, l[1].s, st.u.s, m['k'].s, v::VARCHAR = {text} FROM target;")
    )
    result = test.run()
    result.check_stdout("1|hello|hello|hello|hello|true")

def test_mode_insert_union_type_with_null_byte(shell):
    # the type of the union cannot be written, so the query fails and no statement is printed
    test = (
        ShellTest(shell)
        .statement("CREATE TYPE mood AS ENUM (SELECT concat('a', chr(0), 'b'));")
        .statement("CREATE TABLE source(u UNION(s VARCHAR, e mood));")
        .statement("INSERT INTO source VALUES (union_value(s := 'hello'));")
        .statement(".mode insert target")
        .statement("SELECT * FROM source;")
    )
    result = test.run()
    result.check_stderr("A name with a NUL byte cannot be written as SQL")
    assert "INSERT INTO" not in result.stdout

def test_dump_union_enum_label_with_quoted_null_bytes(shell):
    # a label with NUL bytes between double quotes cannot be written either, so the dump does not end with a commit
    label = "concat('\"', chr(0), '0', chr(0), '\"')"
    test = (
        ShellTest(shell)
        .statement(f"CREATE TYPE mood AS ENUM (SELECT {label});")
        .statement("CREATE TABLE s(u UNION(str VARCHAR, e mood));")
        .statement(f"INSERT INTO s VALUES (union_value(e := {label}::mood));")
        .statement(".dump")
    )
    result = test.run()
    result.check_stderr("A name with a NUL byte cannot be written as SQL")
    assert "ROLLBACK; -- due to errors" in result.stdout
    assert "INSERT INTO" not in result.stdout

@pytest.mark.parametrize("identifier_case", ["lowercase", "uppercase"])
def test_dump_variant_keys_identifier_case(shell, tmp_path, identifier_case):
    # the keys of an object are data, so a session that folds the case of names loads them as they are
    dump_file = (tmp_path / 'dump.sql').as_posix()
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE s(v VARIANT, l STRUCT(u UNION(num INTEGER, str VARCHAR))[]);")
        .statement("INSERT INTO s VALUES ({'Camel': 7, 'lower': [{'UPPER': DATE '2020-01-01'}]}::VARIANT, "
                   "[{'u': union_value(str := 'x')}]);")
        .statement(f".output {dump_file}")
        .statement(".dump")
        .statement(".output")
        .statement("DROP TABLE s;")
        .statement(f"SET preserve_identifier_case = '{identifier_case}';")
        .statement(f".read {dump_file}")
        .statement("RESET preserve_identifier_case;")
        .statement(".mode list")
        # the tag is a name of the table, which the session folds
        .statement("SELECT v::VARCHAR, variant_typeof(v), variant_typeof(v.lower[1].\"UPPER\"), "
                   "lower(union_tag(l[1].u)::VARCHAR), l[1].u.str FROM s;")
    )
    result = test.run()
    result.check_stdout("{'Camel': 7, 'lower': [{'UPPER': 2020-01-01}]}|OBJECT(Camel, lower)|DATE|str|x")

@pytest.mark.parametrize("identifier_case", ["lowercase", "uppercase"])
def test_mode_insert_union_type_names_identifier_case(shell, tmp_path, identifier_case):
    # the names in the type of a value are written with quotes, so a column of another type gets the value as it is
    insert_file = (tmp_path / 'insert.sql').as_posix()
    test = (
        ShellTest(shell)
        .statement('CREATE TABLE s(u UNION(pt STRUCT("Camel" INTEGER), pts STRUCT("UPPER" INTEGER)[], str VARCHAR));')
        .statement("INSERT INTO s VALUES (union_value(pt := {'Camel': 1})), (union_value(pts := [{'UPPER': 2}]));")
        .statement("CREATE TABLE t(u VARIANT);")
        .statement(".mode insert t")
        .statement(f".output {insert_file}")
        .statement("SELECT u FROM s;")
        .statement(".output")
        .statement(f"SET preserve_identifier_case = '{identifier_case}';")
        .statement(f".read {insert_file}")
        .statement("RESET preserve_identifier_case;")
        .statement(".mode list")
        .statement("SELECT u::VARCHAR, variant_typeof(u) FROM t;")
    )
    result = test.run()
    result.check_stdout("{'Camel': 1}|OBJECT(Camel)")
    result.check_stdout("[{'UPPER': 2}]|ARRAY(1)")

def test_dump_nested_without_union(shell):
    # a list or struct without a union or variant is written as text
    test = (
        ShellTest(shell)
        .statement("CREATE TABLE s(l INTEGER[], st STRUCT(a INTEGER, b VARCHAR));")
        .statement("INSERT INTO s VALUES ([1, 2], {'a': 1, 'b': 'x'});")
        .statement(".dump")
    )
    result = test.run()
    result.check_stdout("INSERT INTO main.s VALUES('[1, 2]','{''a'': 1, ''b'': x}');")

def test_mode_insert_union_variant(shell):
    test = (
        ShellTest(shell)
        .statement(".mode insert tbl")
        .statement("SELECT union_value(num := 42)::UNION(num INTEGER, str VARCHAR) AS u, 5::VARIANT AS v, "
                   "NULL::VARIANT AS n;")
    )
    result = test.run()
    result.check_stdout('INSERT INTO tbl(u,v,n) VALUES(CAST("system".main.union_value("num" := 42) AS UNION(')
    result.check_stdout("AS VARIANT),NULL);")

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
