/*
 * Lesson 01 -- scalar functions in C.
 *
 * de_normkey(text) -> text
 *
 * Data engineering problem: the same entity arrives spelled several ways.
 * "Café Ltd." from one system, "CAFE LTD" from another. Joining them needs a
 * normalized key. Doing that in SQL means a stack of lower(), translate() and
 * regexp_replace() calls, each materializing an intermediate string. In C it is
 * one pass over the bytes with a single output buffer.
 */
#include "postgres.h"
#include "fmgr.h"

#include "lib/stringinfo.h"   /* StringInfoData: a growable output buffer */
#include "mb/pg_wchar.h"      /* pg_mblen(): how many bytes is this character? */
#include "utils/builtins.h"   /* cstring_to_text_with_len() */
/*
 * varatt.h holds the varlena accessor macros -- VARDATA_ANY, VARSIZE_ANY_EXHDR
 * and friends. Up to PostgreSQL 15 these arrived for free via postgres.h; PG 16
 * split them into their own header, so from PG 16 onward you must include it
 * explicitly. Leaving it out gives you "implicit declaration of VARDATA_ANY"
 * and a pointer silently initialized from an int -- which would crash at run
 * time rather than at compile time on a less strict toolchain.
 */
#include "varatt.h"

PG_MODULE_MAGIC;

/*
 * Fold table for the UTF-8 two-byte sequences 0xC3 0x80 .. 0xC3 0xBF, which is
 * the Latin-1 Supplement block -- the accented letters that show up in European
 * company and person names. Index is (second byte - 0x80).
 *
 * A NULL entry means "this codepoint is not a letter, treat it as a separator
 * exactly like punctuation": 0xC3 0x97 is MULTIPLICATION SIGN and 0xC3 0xB7 is
 * DIVISION SIGN, which sit inside the letter range purely for historical
 * reasons. de_normkey('a<multiplication sign>b') is therefore 'a b'.
 *
 * Note some entries are two characters: Æ folds to "ae", ß to "ss". This is why
 * the table holds strings rather than chars, and why the output can be longer
 * than you would guess from the input.
 */
static const char *const latin1_fold[64] = {
    /* 0x80  À Á Â Ã Ä Å Æ Ç */ "a", "a", "a", "a", "a", "a", "ae", "c",
    /* 0x88  È É Ê Ë Ì Í Î Ï */ "e", "e", "e", "e", "i", "i", "i",  "i",
    /* 0x90  Ð Ñ Ò Ó Ô Õ Ö × */ "d", "n", "o", "o", "o", "o", "o",  NULL,
    /* 0x98  Ø Ù Ú Û Ü Ý Þ ß */ "o", "u", "u", "u", "u", "y", "th", "ss",
    /* 0xA0  à á â ã ä å æ ç */ "a", "a", "a", "a", "a", "a", "ae", "c",
    /* 0xA8  è é ê ë ì í î ï */ "e", "e", "e", "e", "i", "i", "i",  "i",
    /* 0xB0  ð ñ ò ó ô õ ö ÷ */ "d", "n", "o", "o", "o", "o", "o",  NULL,
    /* 0xB8  ø ù ú û ü ý þ ÿ */ "o", "u", "u", "u", "u", "y", "th", "y"
};

/*
 * Deliberately not using <ctype.h> isalnum()/tolower(). Those depend on the
 * process locale, so the same input could normalize differently depending on
 * how the server was started -- which would break the IMMUTABLE promise we made
 * in SQL, and with it any expression index built on this function.
 */
static inline bool
is_ascii_alnum(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static inline char
ascii_lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (char) (c - 'A' + 'a') : (char) c;
}

PG_FUNCTION_INFO_V1(de_normkey);

Datum
de_normkey(PG_FUNCTION_ARGS)
{
    /*
     * PG_GETARG_TEXT_PP gets the argument as a "packed" varlena pointer: it
     * detoasts the value if it was compressed or stored out of line, and it
     * accepts the 1-byte-header short form that PostgreSQL uses for small
     * strings. Use the _PP form with VARDATA_ANY/VARSIZE_ANY_EXHDR; the older
     * _P form forces a copy into the 4-byte-header form for no benefit here.
     *
     * Because the SQL declaration is STRICT, the server returns NULL without
     * calling us when the argument is NULL. That is why there is no
     * PG_ARGISNULL check -- adding one here would be dead code.
     */
    text       *arg = PG_GETARG_TEXT_PP(0);

    /* A text value is NOT NUL-terminated. You get a pointer and a length. */
    const char *p   = VARDATA_ANY(arg);
    const char *end = p + VARSIZE_ANY_EXHDR(arg);

    StringInfoData out;
    bool        pending_sep = false;  /* saw a separator; emit one space if more output follows */

    /*
     * initStringInfo palloc's from the CurrentMemoryContext. For a scalar
     * function called per row, that is the per-tuple context, which the
     * executor resets after each row. We never pfree: the reset reclaims
     * everything at once, and that bulk reset is far cheaper than tracking
     * individual frees. This is the single most important idea in the
     * PostgreSQL C API.
     */
    initStringInfo(&out);

    while (p < end)
    {
        unsigned char c = (unsigned char) *p;
        const char   *emit = NULL;
        char          one[2];

        if (c == 0xC3 && p + 1 < end)
        {
            /* Latin-1 Supplement: two UTF-8 bytes, folded via the table. */
            unsigned char lo = (unsigned char) p[1];

            if (lo >= 0x80 && lo <= 0xBF)
                emit = latin1_fold[lo - 0x80];
            p += 2;
        }
        else if (c < 0x80)
        {
            /* Plain ASCII: keep letters and digits, drop everything else. */
            if (is_ascii_alnum(c))
            {
                one[0] = ascii_lower(c);
                one[1] = '\0';
                emit = one;
            }
            p += 1;
        }
        else
        {
            /*
             * Some other multibyte character: outside Latin-1, so we have no
             * fold for it. It emits nothing, which -- as for punctuation and
             * every other non-alphanumeric here -- makes it a SEPARATOR, not a
             * deletion: de_normkey('ab<CJK>cd') is 'ab cd', not 'abcd'.
             *
             * pg_mblen consults the database encoding to find the character's
             * length, so we skip the whole character rather than walking into
             * the middle of it and emitting garbage. Advancing by 1 byte here
             * would be a real bug.
             */
            p += pg_mblen(p);
        }

        if (emit != NULL)
        {
            /*
             * Only emit a separating space if we have already produced output.
             * This collapses runs of separators and trims both ends without a
             * second pass over the buffer.
             */
            if (pending_sep && out.len > 0)
                appendStringInfoChar(&out, ' ');
            pending_sep = false;
            appendStringInfoString(&out, emit);
        }
        else
            pending_sep = true;
    }

    /*
     * Build the result varlena from the buffer. Using the _with_len form
     * matters: the buffer may legitimately contain no NUL and we already know
     * the exact length.
     */
    PG_RETURN_TEXT_P(cstring_to_text_with_len(out.data, out.len));
}
