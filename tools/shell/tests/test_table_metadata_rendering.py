# fmt: off

import pytest
import re
import subprocess
import sys
from typing import List
from conftest import ShellTest
import os
from pathlib import Path


def test_many_tables(shell):
    test = (
        ShellTest(shell)
        .statement('''
CREATE TABLE customer(c_custkey BIGINT NOT NULL, c_name VARCHAR NOT NULL, c_address VARCHAR NOT NULL, c_nationkey INTEGER NOT NULL, c_phone VARCHAR NOT NULL, c_acctbal DECIMAL(15,2) NOT NULL, c_mktsegment VARCHAR NOT NULL, c_comment VARCHAR NOT NULL);
CREATE TABLE lineitem(l_orderkey BIGINT NOT NULL, l_partkey BIGINT NOT NULL, l_suppkey BIGINT NOT NULL, l_linenumber BIGINT NOT NULL, l_quantity DECIMAL(15,2) NOT NULL, l_extendedprice DECIMAL(15,2) NOT NULL, l_discount DECIMAL(15,2) NOT NULL, l_tax DECIMAL(15,2) NOT NULL, l_returnflag VARCHAR NOT NULL, l_linestatus VARCHAR NOT NULL, l_shipdate DATE NOT NULL, l_commitdate DATE NOT NULL, l_receiptdate DATE NOT NULL, l_shipinstruct VARCHAR NOT NULL, l_shipmode VARCHAR NOT NULL, l_comment VARCHAR NOT NULL);
CREATE TABLE nation(n_nationkey INTEGER NOT NULL, n_name VARCHAR NOT NULL, n_regionkey INTEGER NOT NULL, n_comment VARCHAR NOT NULL);
CREATE TABLE orders(o_orderkey BIGINT NOT NULL, o_custkey BIGINT NOT NULL, o_orderstatus VARCHAR NOT NULL, o_totalprice DECIMAL(15,2) NOT NULL, o_orderdate DATE NOT NULL, o_orderpriority VARCHAR NOT NULL, o_clerk VARCHAR NOT NULL, o_shippriority INTEGER NOT NULL, o_comment VARCHAR NOT NULL);
CREATE TABLE part(p_partkey BIGINT NOT NULL, p_name VARCHAR NOT NULL, p_mfgr VARCHAR NOT NULL, p_brand VARCHAR NOT NULL, p_type VARCHAR NOT NULL, p_size INTEGER NOT NULL, p_container VARCHAR NOT NULL, p_retailprice DECIMAL(15,2) NOT NULL, p_comment VARCHAR NOT NULL);
CREATE TABLE partsupp(ps_partkey BIGINT NOT NULL, ps_suppkey BIGINT NOT NULL, ps_availqty BIGINT NOT NULL, ps_supplycost DECIMAL(15,2) NOT NULL, ps_comment VARCHAR NOT NULL);
CREATE TABLE region(r_regionkey INTEGER NOT NULL, r_name VARCHAR NOT NULL, r_comment VARCHAR NOT NULL);
CREATE TABLE supplier(s_suppkey BIGINT NOT NULL, s_name VARCHAR NOT NULL, s_address VARCHAR NOT NULL, s_nationkey INTEGER NOT NULL, s_phone VARCHAR NOT NULL, s_acctbal DECIMAL(15,2) NOT NULL, s_comment VARCHAR NOT NULL);''')
        .statement('.tables')
        .statement('describe lineitem')
        .statement('show tables')
    )

    result = test.run()
    result.check_stdout("decimal")
    result.check_stdout("not null")

def test_long_table_name(shell):
    test = (
        ShellTest(shell)
        .statement(".maxwidth 80")
        .statement(f'create table "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"(i int);')
        .statement('.tables')
    )

    result = test.run()
    result.check_stdout("…")

def test_long_column_name(shell):
    test = (
        ShellTest(shell)
        .statement(".maxwidth 80")
        .statement(f'describe select 42 as "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz";')
    )

    result = test.run()
    result.check_stdout("…")

def test_long_type_name(shell):
    test = (
        ShellTest(shell)
        .statement(".maxwidth 80")
        .statement('describe select {"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz": 42} as a;')
    )

    result = test.run()
    result.check_stdout("…")

def test_long_type_and_column_name(shell):
    test = (
        ShellTest(shell)
        .statement(".maxwidth 80")
        .statement('describe select {"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz": 42} as "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz";')
    )

    result = test.run()
    result.check_stdout("…")

def test_table_rendering_db(shell):
    test = (
        ShellTest(shell)
        .statement('create schema s1')
        .statement("attach ':memory:' as mydb")
        .statement('create schema mydb.s2')
        .statement('create table s1.my_tbl(i integer)')
        .statement('create table mydb.s2.other_tbl(i integer)')
        .statement('.tables')
    )

    result = test.run()
    result.check_stdout("s1")
    result.check_stdout("mydb")
    result.check_stdout("s2")
    result.check_stdout("other_tbl")

@pytest.mark.parametrize(
    "column_type, column_count, name_length",
    [("integer", 41, 46), ("integer", 41, 48), ("integer not null", 21, 49)],
)
def test_split_table_with_long_name(shell, column_type, column_count, name_length):
    table_name = "t" * name_length
    columns = ", ".join(f"c{i} {column_type}" for i in range(1, column_count + 1))
    test = (
        ShellTest(shell)
        .statement(".maxwidth 120")
        .statement(f"create table {table_name}({columns});")
        .statement(f"describe {table_name}")
    )

    result = test.run()
    result.check_stdout(f"c{column_count}")
    lines = re.sub(r'\x1b\[[0-9;]*m', '', result.stdout).splitlines()
    assert {len(line) for line in lines} == {name_length + 4}

def test_search_path_influences_table_name(shell):
    test = (
        ShellTest(shell)
        .statement("attach ':memory:' as mydb")
        .statement('create schema mydb.s2')
        .statement('create table mydb.s2.other_tbl(i integer)')
        .statement('use mydb.s2')
        .statement('.tables')
    )

    result = test.run()
    result.check_not_exist("mydb.s2")


def test_split_table_shares_display_column(shell):
    def columns(count):
        return ", ".join(f"c{i} integer" for i in range(1, count + 1))

    test = (
        ShellTest(shell)
        .statement(".maxwidth 120")
        .statement(f"create table orders({columns(18)});")
        .statement(f"create table readings({columns(21)});")
        .statement("create table units(name varchar);")
        .statement('.tables')
    )

    result = test.run()
    result.check_stdout("units")
    lines = re.sub(r'\x1b\[[0-9;]*m', '', result.stdout).splitlines()
    box_lines = [line for line in lines if line.startswith(("┌", "│", "└"))]
    assert len({len(line) for line in box_lines}) == 1

def test_qualified_show_tables(shell):
    test = (
        ShellTest(shell)
        .statement("create table t1 as from range(10)")
        .statement('show tables from memory.main')
    )

    result = test.run()
    result.check_stdout("t1")

def test_widened_display_column_counts_for_max_width(shell):
    def columns(count):
        return ", ".join(f"c{i} integer" for i in range(1, count + 1))

    test = (
        ShellTest(shell)
        .statement(".maxwidth 80")
        .statement(f"create table orders({columns(18)});")
        .statement(f"create table readings({columns(10)});")
        .statement(f"create table samples({columns(10)});")
        .statement("create table units(unit_of_measurement_abbreviation varchar);")
        .statement("create table zones(zone_of_the_measurement_stations varchar);")
        .statement("create table tiny(i integer);")
        .statement('.tables')
    )

    result = test.run()
    result.check_stdout("zones")
    plain = re.sub(r'\x1b\[[0-9;]*m', '', result.stdout)
    lines = plain.splitlines()
    box_width = max(len(line) for line in lines if line.startswith(("┌", "│", "└")))
    header_width = max(len(line.strip()) + 2 for line in lines if not line.startswith(("┌", "│", "└")))
    assert header_width == box_width
    assert box_width <= 80
    for table_name in ["orders", "readings", "samples", "units", "zones", "tiny"]:
        assert len(re.findall(rf"\b{table_name}\b", plain)) == 1

def test_table_is_displayed_once(shell):
    wide_columns = ", ".join(f"a_column_with_a_long_name_{i:02d} integer" for i in range(1, 19))
    wider_columns = ", ".join(f"another_column_with_a_much_longer_name_{i} integer" for i in range(1, 3))
    test = (
        ShellTest(shell)
        .statement(".maxwidth 80")
        .statement(f"create table orders({wide_columns});")
        .statement(f"create table settings({wider_columns});")
        .statement("create table units(c1 integer);")
        .statement('.tables')
    )

    result = test.run()
    result.check_stdout("settings")
    plain = re.sub(r'\x1b\[[0-9;]*m', '', result.stdout)
    for table_name in ["orders", "settings", "units"]:
        assert len(re.findall(rf"\b{table_name}\b", plain)) == 1

def test_tables_rendering_large_database(shell):
    test = (
        ShellTest(shell)
        .statement("attach ':memory:' as thisisanenormousdatabasenamethatmightoverflowthetablerenderingmechanism;")
        .statement("create table thisisanenormousdatabasenamethatmightoverflowthetablerenderingmechanism.tbl(i int);")
        .statement('.tables')
    )

    result = test.run()
    result.check_stdout("thisisanenormousdatabasenamethatmightoverflowthetablerenderingmechanism")
