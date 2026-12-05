#include "sb/base.h"
#include "zc/test.h"
#include <string.h>

using namespace sb;

TEST(test_digest_hex_roundtrip, "base: digest hex round trip") {
    Digest d = digest_of("abc", 3);
    char hex[65];
    digest_hex(d, hex);
    CHECKF(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0, "%s", hex);
    Digest e;
    CHECK(digest_parse(hex, &e));
    CHECK(digest_eq(d, e));
    CHECK(!digest_parse("zz", &e));
}

TEST(test_hasher_str_prefix, "base: hasher strings are length-prefixed") {
    Hasher a, b;
    hasher_begin(&a);
    hasher_str(&a, "ab");
    hasher_str(&a, "c");
    hasher_begin(&b);
    hasher_str(&b, "a");
    hasher_str(&b, "bc");
    CHECK(!digest_eq(hasher_end(&a), hasher_end(&b)));
}

TEST(test_path_under, "base: path_under") {
    u32 off = 0;
    CHECK(path_under("K:\\src\\a\\x.h", "k:/src/a", &off) && off == 9);
    CHECK(path_under("K:\\src\\a", "K:\\src\\a\\", &off) && off == 8);
    CHECK(!path_under("K:\\src\\ab\\x.h", "K:\\src\\a", nullptr));
    CHECK(!path_under("K:\\sr", "K:\\src", nullptr));
}

static const char* norm(const char* in) {
    static char buf[256];
    strcpy_s(buf, in);
    path_normalize(buf);
    return buf;
}

TEST(test_path_normalize, "base: path_normalize") {
    CHECKF(strcmp(norm("k:/a//b/./c/../d/"), "K:\\a\\b\\d") == 0, "%s", norm("k:/a//b/./c/../d/"));
    CHECKF(strcmp(norm("C:\\..\\x"), "C:\\x") == 0, "%s", norm("C:\\..\\x"));
    CHECKF(strcmp(norm("C:\\"), "C:\\") == 0, "%s", norm("C:\\"));
    CHECKF(strcmp(norm("..\\..\\src\\a.cpp"), "..\\..\\src\\a.cpp") == 0, "%s", norm("..\\..\\src\\a.cpp"));
    CHECKF(strcmp(norm("a\\..\\..\\b"), "..\\b") == 0, "%s", norm("a\\..\\..\\b"));
    CHECKF(strcmp(norm("\\\\srv\\share\\x"), "\\\\srv\\share\\x") == 0, "%s", norm("\\\\srv\\share\\x"));
    CHECKF(strcmp(norm("./"), ".") == 0, "%s", norm("./"));
}

static bool replaced(const char* text, const char* from, const char* to, const char* want) {
    Vec<char> out = {};
    text_replace_path(&out, text, (u32)strlen(text), from, to);
    bool ok = out.data && strcmp(out.data, want) == 0;
    if (!ok) check_failed(__FILE__, __LINE__, "got '%s' want '%s'", out.data ? out.data : "(null)", want);
    vec_free(&out);
    return ok;
}

TEST(test_text_replace_path, "base: text_replace_path") {
    CHECK(replaced("K:\\w\\src\\a.cpp(3): warning", "K:\\w", "<root>", "<root>\\src\\a.cpp(3): warning"));
    CHECK(replaced("k:/w/src/a.cpp k:\\wx\\b", "K:\\w", "<root>", "<root>/src/a.cpp k:\\wx\\b"));
    CHECK(replaced("x: C:\\Program\\ Files\\a.h \\\n", "C:\\Program Files", "<root>", "x: <root>\\a.h \\\n"));
    CHECK(replaced("<root>\\a.h <root>", "<root>", "K:\\w", "K:\\w\\a.h K:\\w"));
    CHECK(replaced("", "K:\\w", "<root>", ""));
}
