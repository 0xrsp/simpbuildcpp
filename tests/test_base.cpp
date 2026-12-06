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
    // Drive root "K:\" must keep its trailing separator so it never matches words like "check:".
    CHECK(replaced("check: ok", "K:\\", "<root>", "check: ok"));
    CHECK(replaced("check: K:\\ ok", "K:\\", "<root>", "check: <root> ok"));
}

TEST(test_path_normalize_security, "base: path_normalize UNC escape and deep paths") {
    // UNC: ".." must never escape \\server\share.
    CHECKF(strcmp(norm("\\\\srv\\share\\a\\..\\..\\..\\x"), "\\\\srv\\share\\x") == 0, "%s",
           norm("\\\\srv\\share\\a\\..\\..\\..\\x"));
    CHECKF(strcmp(norm("\\\\srv\\share\\..\\.."), "\\\\srv\\share\\") == 0, "%s", norm("\\\\srv\\share\\..\\.."));
    CHECKF(strcmp(norm("//srv/share/../../secret"), "\\\\srv\\share\\secret") == 0, "%s",
           norm("//srv/share/../../secret"));

    // Deep >512-segment path: resolves all segments without truncation or overflow.
    char deep[4096];
    strcpy_s(deep, "C:\\");
    for (u32 i = 0; i < 600; i++) strcat_s(deep, "a\\");
    for (u32 i = 0; i < 599; i++) strcat_s(deep, "..\\");
    strcat_s(deep, "end");
    path_normalize(deep);
    CHECKF(strcmp(deep, "C:\\a\\end") == 0, "%s", deep);

    strcpy_s(deep, "C:\\");
    for (u32 i = 0; i < 600; i++) strcat_s(deep, "a\\");
    path_normalize(deep);
    CHECKF(strlen(deep) == 3 + 600 * 2 - 1, "len=%zu", strlen(deep));
}

TEST(test_path_safety_helpers, "base: path_is_device, path_is_reserved_name, path_has_ctrl") {
    CHECK(path_is_device("\\\\.\\PhysicalDrive0"));
    CHECK(path_is_device("\\\\?\\C:\\a"));
    CHECK(path_is_device("\\??\\C:\\a"));
    CHECK(path_is_device("//./NUL"));
    CHECK(path_is_device("//?/C:/a"));
    CHECK(!path_is_device("C:\\a"));
    CHECK(!path_is_device("\\\\srv\\share\\a"));
    CHECK(!path_is_device(""));
    CHECK(!path_is_device(nullptr));

    CHECK(path_is_reserved_name("CON"));
    CHECK(path_is_reserved_name("con"));
    CHECK(path_is_reserved_name("NUL"));
    CHECK(path_is_reserved_name("nul.obj"));
    CHECK(path_is_reserved_name("PRN.txt"));
    CHECK(path_is_reserved_name("AUX .h"));
    CHECK(path_is_reserved_name("COM1"));
    CHECK(path_is_reserved_name("com9.cpp"));
    CHECK(path_is_reserved_name("LPT1"));
    CHECK(path_is_reserved_name("lpt9.exe"));
    CHECK(!path_is_reserved_name("COM0"));
    CHECK(!path_is_reserved_name("LPT0"));
    CHECK(!path_is_reserved_name("CONSOLE"));
    CHECK(!path_is_reserved_name("null.obj"));
    CHECK(!path_is_reserved_name(""));
    CHECK(!path_is_reserved_name(nullptr));

    CHECK(path_has_reserved_component("C:\\dir\\NUL.obj"));
    CHECK(path_has_reserved_component("src/con/a.cpp"));
    CHECK(path_has_reserved_component("K:\\a\\COM3 .txt\\b"));
    CHECK(!path_has_reserved_component("C:\\dir\\null.obj"));
    CHECK(!path_has_reserved_component("K:\\src\\a.cpp"));

    CHECK(path_has_ctrl("a\nb"));
    CHECK(path_has_ctrl("a\rb"));
    CHECK(path_has_ctrl("a\x01" "b"));
    CHECK(path_has_ctrl("a\x7f" "b"));
    CHECK(!path_has_ctrl("C:\\dir\\a b.cpp"));
    CHECK(!path_has_ctrl(""));
    CHECK(!path_has_ctrl(nullptr));
}

TEST(test_has_time_macro, "base: C/C++ token-aware __DATE__ / __TIME__ / __TIMESTAMP__ scan") {
    auto has_tm = [](const char* s) { return has_time_macro(s, (u32)strlen(s)); };

    // Real macro tokens.
    CHECK(has_tm("const char* d = __DATE__;"));
    CHECK(has_tm("const char* t = __TIME__;"));
    CHECK(has_tm("const char* ts = __TIMESTAMP__;"));
    CHECK(has_tm("__DATE__"));
    CHECK(has_tm("#define STAMP __TIME__\n"));
    CHECK(has_tm("const char* d = __DA\\\nTE__;"));
    CHECK(has_tm("const char* d = __DA\\\r\nTE__;"));
    CHECK(has_tm("int x = 1'000'000; const char* d = __DATE__;"));
    CHECK(has_tm("int x = 0xFF'AA; const char* t = __TIME__;"));
    CHECK(has_tm("char q = '\"'; const char* d = __DATE__;"));
    CHECK(has_tm("#define PASTE __ ## DATE__\n"));

    // False-positive cases: comments, strings, raw strings, and longer identifiers (e.g. TinyCC / apihash.h).
    CHECK(!has_tm("// obfusheader.h 2.0: salt of a __TIME__ digit sum\nint ok = 1;\n"));
    CHECK(!has_tm("// spliced line comment \\\n   still comment __DATE__\nint ok = 1;\n"));
    CHECK(!has_tm("/* block __DATE__ __TIME__ __TIMESTAMP__ */ int ok = 1;"));
    CHECK(!has_tm("const char* s = \"__DATE__ __TIME__ __TIMESTAMP__\";"));
    CHECK(!has_tm("const char* s = \"escaped \\\" __DATE__\";"));
    CHECK(!has_tm("const char* r = R\"delim(__DATE__ \"__TIME__\" __TIMESTAMP__)delim\";"));
    CHECK(!has_tm("enum { TOK___DATE__, TOK___TIME__, MY___TIMESTAMP___X };"));
    CHECK(!has_tm("DEF(TOK___DATE__, \"__DATE__\")"));
    CHECK(!has_tm("int plain_code = 42;"));
    CHECK(!has_tm(""));
}
