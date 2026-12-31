# fmt: off

import pytest
from conftest import ShellTest

NAMES_AND_VALUES_QUERY = r'''
SELECT hex(encode(table_schema)), hex(encode(table_name)), hex(encode(column_name)),
       (FROM query(E'FROM "line\r\n""break"""')), (FROM query(E'FROM "view\r\nname"')), (FROM nul)
FROM information_schema.columns ORDER BY ALL
'''


@pytest.mark.parametrize("load", [".read", "-f", "stdin"])
def test_dump_names(shell, tmp_path, load):
    dump = tmp_path / "dump.sql"
    result = (
        ShellTest(shell, ["-list", "-noheader"])
        .statement("""CREATE SCHEMA E'sch\\r\\nema'""")
        .statement("""SET schema = E'sch\\r\\nema'""")
        .statement("""CREATE TABLE t(i INTEGER)""")
        .statement("""SET schema = 'main'""")
        .statement("""CREATE TABLE E'line\\r\\n"break"' AS SELECT 1 AS i""")
        .statement("""CREATE TABLE plain(i INTEGER)""")
        .statement("""ALTER TABLE plain RENAME i TO E'\\r\\ncol\\r\\r\\n;umn\\r\\n'""")
        .statement("""CREATE VIEW E'view\\r\\nname' AS SELECT 42 AS answer""")
        .statement("""CREATE TABLE nul AS PIVOT (SELECT 'a' || chr(0) || 'b' AS k, 7 AS v) ON k USING sum(v)""")
        .statement("""CREATE TABLE interrupt(i INTEGER)""")
        .statement("""ALTER TABLE interrupt RENAME i TO E'a\\n\\x03b'""")
        .statement(NAMES_AND_VALUES_QUERY)
        .statement(f".output '{dump.as_posix()}'")
        .statement(".dump")
        .run()
    )
    assert result.stderr == ""
    names_and_values = result.stdout
    assert "|6C696E650D0A22627265616B22|69|1|42|7" in names_and_values

    test = ShellTest(shell, ["-list", "-noheader"])
    if load == ".read":
        result = test.statement(f".read '{dump.as_posix()}'").statement(NAMES_AND_VALUES_QUERY).run()
    elif load == "-f":
        result = test.add_argument("-f", dump.as_posix(), "-c", NAMES_AND_VALUES_QUERY).run()
    else:
        result = test.run_raw(dump.read_bytes() + NAMES_AND_VALUES_QUERY.encode() + b";")
    assert result.stderr == ""
    assert result.stdout == names_and_values


# a line break inside of a literal is still read as a line feed
def test_windows_line_breaks(shell):
    lines = [
        'CREATE TABLE "a""',
        'b"( -- a comment with a "',
        '  `c',
        '` VARCHAR',
        ');',
        'INSERT INTO "a""',
        'b" VALUES (\'d"',
        'e\'), ($$f"',
        'g$$);',
        'INSERT INTO "a""',
        'b" SELECT \'h',
        'i\' AS "j',
        'k";',
        'SELECT hex(encode(table_name)), hex(encode(column_name)), hex(encode("c',
        '")) FROM "a""',
        'b", duckdb_columns() WHERE NOT internal',
    ]
    result = ShellTest(shell, ["-list", "-noheader"]).run_raw("\r\n".join(lines))
    assert result.stderr == ""
    assert result.stdout.split("\n") == [f"61220D0A62|630D0A|{text}" for text in ["64220A65", "66220A67", "680A69"]]


# the parser reads Unicode spaces as spaces
@pytest.mark.parametrize("space", ["\u00a0", "\u3000"], ids=["two bytes", "three bytes"])
def test_unicode_spaces(shell, space):
    lines = [
        f'SELECT hex(encode({space}$$"',
        "x$$));",
        f"SELECT hex(encode({space}E'\\'\"",
        "y'));",
        f"SELECT hex(encode(alias(COLUMNS(*)))) FROM (SELECT{space}E'\\'' AS \"a",
        'b");',
    ]
    result = ShellTest(shell, ["-list", "-noheader"]).run_raw("\r\n".join(lines).encode())
    assert result.stderr == ""
    assert result.stdout == "220A78\n27220A79\n610D0A62"


@pytest.mark.parametrize("text", ["a\0b", "\0\0", "x" * 500 + "\0" + "y" * 5000, "a\0\n\0b", "a\n\x03b"],
                         ids=["nul", "nuls", "long line", "two lines", "byte 3"])
def test_control_bytes(shell, text):
    query = f"SELECT hex(encode('{text}'))"
    result = ShellTest(shell, ["-list", "-noheader"]).run_raw(f"{query};\n.print next\n{query}")
    assert result.stderr == ""
    expected = text.encode().hex().upper()
    assert result.stdout == f"{expected}\nnext\n{expected}"


def test_change_read_line_version(shell):
    text = "x" * 500
    lines = [".read_line_version fallback", f"SELECT '{text}'", "|| 'end';", "SELECT 'next';"]
    result = ShellTest(shell, ["-interactive", "-list", "-noheader"]).run_raw("\n".join(lines))
    assert result.stderr == ""
    assert f"{text}end\n" in result.stdout
    assert "next\n" in result.stdout
