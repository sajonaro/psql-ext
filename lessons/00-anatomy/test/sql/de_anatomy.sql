-- pg_regress runs this file with psql and diffs the output against
-- test/expected/de_anatomy.out. Every assertion returns a boolean named `ok`.

CREATE EXTENSION de_anatomy VERSION '1.0';

-- The 1.0 surface.
SELECT de_anatomy_hello() = 'hello from C' AS ok;

-- 1.1 does not exist yet at version 1.0.
SELECT extversion AS ok FROM pg_extension WHERE extname = 'de_anatomy';

-- Upgrade scripts are how an installed extension moves forward in place.
ALTER EXTENSION de_anatomy UPDATE TO '1.1';
SELECT extversion AS ok FROM pg_extension WHERE extname = 'de_anatomy';

-- The function added by the upgrade script is now available.
SELECT de_anatomy_version() = '1.1' AS ok;

-- Objects created by an extension are owned by it: this is what makes
-- DROP EXTENSION able to clean up completely.
SELECT count(*) = 2 AS ok
FROM pg_depend d
JOIN pg_extension e ON e.oid = d.refobjid
WHERE e.extname = 'de_anatomy' AND d.deptype = 'e';

DROP EXTENSION de_anatomy;
SELECT count(*) = 0 AS ok FROM pg_extension WHERE extname = 'de_anatomy';

-- A fresh install goes straight to default_version by running de_anatomy--1.1.sql,
-- never touching the 1.0 script or the upgrade script. That is a different code
-- path from the upgrade above, so it gets its own assertion -- an install script
-- that nothing exercises is an install script that silently rots.
CREATE EXTENSION de_anatomy;
SELECT extversion AS ok FROM pg_extension WHERE extname = 'de_anatomy';
SELECT de_anatomy_hello() = 'hello from C' AND de_anatomy_version() = '1.1' AS ok;

DROP EXTENSION de_anatomy;
