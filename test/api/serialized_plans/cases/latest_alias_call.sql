CREATE TABLE alias_calls (i INTEGER, j INTEGER);
INSERT INTO alias_calls VALUES (1, 2), (NULL, NULL);
SELECT v, w, x FROM (SELECT alias(i) AS a, alias(j), cast_to_type(param := alias(i), type := ''::VARCHAR) FROM alias_calls) q(v, w, x) WHERE v = 'a';
