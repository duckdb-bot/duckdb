CREATE TABLE alias_calls (i INTEGER, j INTEGER);
INSERT INTO alias_calls VALUES (1, 2), (NULL, NULL);
SELECT alias(i) AS a, alias(j), alias(i + j) AS b, upper(alias(j + 1)) AS c FROM alias_calls;
