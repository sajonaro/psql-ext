CREATE EXTENSION de_normkey;

-- The motivating case: whitespace, case, accents and punctuation all removed.
SELECT de_normkey('  Café  Ltd. ') = 'cafe ltd' AS ok;

-- Two spellings that should join now collapse to the same key.
SELECT de_normkey('Café Ltd.') = de_normkey('CAFE LTD') AS ok;

-- Accent folding across the Latin-1 range.
SELECT de_normkey('ÀÉÎÕÜ') = 'aeiou' AS ok;
SELECT de_normkey('Straße') = 'strasse' AS ok;
SELECT de_normkey('Ærø') = 'aero' AS ok;

-- Digits survive; they are part of real keys.
SELECT de_normkey('Order #12-345') = 'order 12 345' AS ok;

-- Runs of separators collapse to a single space, and edges are trimmed.
SELECT de_normkey('   a   ---   b   ') = 'a b' AS ok;

-- Degenerate inputs.
SELECT de_normkey('') = '' AS ok;
SELECT de_normkey('...') = '' AS ok;

-- STRICT means the server never even calls us for NULL.
SELECT de_normkey(NULL) IS NULL AS ok;

-- Characters outside Latin-1 are not mangled, and they are SEPARATORS, exactly
-- like punctuation -- not deletions. Next to a space the two rules agree, so
-- that case alone cannot tell them apart; the second assertion is the one with
-- teeth, because 'abcd' is what a dropping implementation would return.
SELECT de_normkey('日本 ok') = 'ok' AS ok;
SELECT de_normkey('ab' || chr(20013) || 'cd') = 'ab cd' AS ok;

-- Same rule for the two non-letters inside the Latin-1 letter range.
SELECT de_normkey('a' || chr(215) || 'b') = 'a b' AS ok;

-- IMMUTABLE is a promise to the planner; verify we declared it.
SELECT provolatile = 'i' AND proparallel = 's' AS ok
FROM pg_proc WHERE proname = 'de_normkey';

DROP EXTENSION de_normkey;
