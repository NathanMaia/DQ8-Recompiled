// redactWith on hand-written paths, with the names given explicitly so the
// results do not depend on the machine the test runs on. UTF-8 accents are
// written as \x escapes to keep this file plain ASCII.

#include "diag/redact.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using dq8::diag::redact;
using dq8::diag::redactWith;

int g_failures = 0;

void expectText(const char *name, const std::string &actual, const char *expected) {
    if (actual != expected) {
        std::printf("FAIL: %s\n  got:      %s\n  expected: %s\n", name, actual.c_str(), expected);
        ++g_failures;
    }
}

void expectTrue(const char *name, bool ok) {
    if (!ok) {
        std::printf("FAIL: %s\n", name);
        ++g_failures;
    }
}

// Sets a variable for this process only. Returns false when the system refuses.
bool setEnvironment(const char *name, const char *value) {
#if defined(_WIN32)
    return _putenv_s(name, value) == 0;
#else
    return setenv(name, value, 1) == 0;
#endif
}

// Must run before any other redact() call in this process: redact() reads the
// names from the environment at its first call and keeps them.
void environmentNamesAndCache() {
    expectTrue("set USERPROFILE", setEnvironment("USERPROFILE", "C:\\Profiles\\ana.perfil"));
    expectTrue("set HOME", setEnvironment("HOME", "/srv/people/bia/"));
    expectTrue("set USERNAME", setEnvironment("USERNAME", "carlos"));
    expectTrue("set USER", setEnvironment("USER", "d"));

    // Last component of USERPROFILE and of HOME, then USERNAME and USER.
    const std::vector<std::string> names = dq8::diag::redact_detail::environmentNames();
    const std::vector<std::string> expectedNames = {"ana.perfil", "bia", "carlos", "d"};
    if (names != expectedNames) {
        std::printf("FAIL: environment names\n");
        for (const std::string &name : names) {
            std::printf("  got: [%s]\n", name.c_str());
        }
        ++g_failures;
    }

    // The first redact() call of the process reads the names set above.
    expectText("redact with environment names", redact("D:\\g\\ana.perfil\\bia\\carlos\\d"),
               "D:\\g\\<user>\\<user>\\<user>\\d");

    // Later changes to the variables do not reach redact(): carlos is still
    // redacted and zed is not, because the names were kept at the first call.
    expectTrue("set USERNAME again", setEnvironment("USERNAME", "zed"));
    expectText("names are kept after the first call", redact("D:\\g\\carlos\\zed"),
               "D:\\g\\<user>\\zed");

    // Names match without case on Windows, and exactly elsewhere.
    const char *caseExpected = dq8::diag::redact_detail::kNamesIgnoreCase
                                   ? "D:\\g\\<user>\\<user>\\<user>\\d"
                                   : "D:\\g\\ANA.PERFIL\\Bia\\CARLOS\\d";
    expectText("environment names ignore case only on Windows",
               redact("D:\\g\\ANA.PERFIL\\Bia\\CARLOS\\d"), caseExpected);
}

}  // namespace

int main() {
    environmentNamesAndCache();

    const std::vector<std::string> joao = {"joao"};
    const std::vector<std::string> none = {};

    // The folder after Users, with backslashes.
    expectText("windows profile folder", redactWith("C:\\Users\\joao\\x", none, true),
               "C:\\Users\\<user>\\x");

    // Runs of separators count as one: Users is still the previous component.
    expectText("double separators", redactWith("C:\\\\Users\\\\joao\\\\x", none, true),
               "C:\\\\Users\\\\<user>\\\\x");

    // home is the folder after it on Linux.
    expectText("linux home folder", redactWith("/home/joao/x", none, true), "/home/<user>/x");

    // A name with a space and an accent, found by name only.
    const std::string accentName = "Jo\xC3\xA3o Silva";
    expectText("name with space and accent by name",
               redactWith("D:\\Jogos\\Jo\xC3\xA3o Silva\\x", {accentName}, true),
               "D:\\Jogos\\<user>\\x");

    // The same name after Users, found by the folder rule.
    expectText("name with space and accent after Users",
               redactWith("C:\\Users\\Jo\xC3\xA3o Silva\\x", none, true),
               "C:\\Users\\<user>\\x");

    // A name outside a Users folder is found by name only.
    expectText("name only, outside Users", redactWith("D:\\Jogos\\joao\\x", joao, true),
               "D:\\Jogos\\<user>\\x");

    // Names match without case on Windows, and exactly elsewhere.
    expectText("names ignore case", redactWith("c:\\games\\JOAO\\x", joao, true),
               "c:\\games\\<user>\\x");
    expectText("names keep case when not ignoring it", redactWith("c:\\games\\JOAO\\x", joao, false),
               "c:\\games\\JOAO\\x");
    expectText("users folder ignores case", redactWith("c:\\users\\joao\\x", none, true),
               "c:\\users\\<user>\\x");
    expectText("users folder keeps case when not ignoring it",
               redactWith("c:\\users\\joao\\x", none, false), "c:\\users\\joao\\x");

    // Only whole components match, so a longer name is left alone.
    expectText("partial component unchanged", redactWith("D:\\Jogos\\joao_save\\x", joao, true),
               "D:\\Jogos\\joao_save\\x");

    // A name shorter than two bytes is ignored.
    expectText("short name ignored", redactWith("D:\\Games\\a\\x", {"a"}, true),
               "D:\\Games\\a\\x");

    // Text without a path is copied unchanged, even with the name in it.
    expectText("text without path unchanged",
               redactWith("perf: fps avg 29.9 min 27.4 (10.0 s, 299 frames)", joao, true),
               "perf: fps avg 29.9 min 27.4 (10.0 s, 299 frames)");
    expectText("name inside a sentence unchanged", redactWith("hello joao, fps 29.9", joao, true),
               "hello joao, fps 29.9");

    // A terminator ends the Users component, so the next one is not the folder.
    expectText("colon ends the Users component", redactWith("Users:joao", none, true),
               "Users:joao");

    if (g_failures == 0) {
        std::printf("redact: all checks passed\n");
        return 0;
    }
    std::printf("redact: %d check(s) failed\n", g_failures);
    return 1;
}
