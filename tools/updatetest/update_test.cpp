// Checks the update rules on a computer (no board needed):
//   c++ -std=c++17 -O2 -I src/core tools/updatetest/update_test.cpp -o /tmp/update_test && /tmp/update_test
#include <cstdio>
#include "update_logic.h"

using namespace update;
static int failures;

static void check(bool ok, const char *what) {
  printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  failures += !ok;
}

int main() {
  check(newer("v1.15", "v1.14.1"), "a later release is newer");
  check(newer("v1.15", "v1.14.1-45-gabc1234"), "newer than a build after the last release");
  check(newer("v1.14.1", "v1.14"), "a fix release is newer");
  check(newer("v1.10", "v1.9"), "numbers, not letters: 10 beats 9");
  check(newer("v2.0", "v1.99.9"), "a new major is newer");
  check(!newer("v1.15", "v1.15"), "the same isn't");
  check(!newer("v1.15.0", "v1.15"), "1.15.0 is 1.15");
  check(!newer("v1.14.1", "v1.14.1-45-gabc1234"), "not the release a build came after");
  check(!newer("v1.14", "v1.15"), "never older");
  check(!newer("v1.15", "v1.15-test"), "nor the same release's test build");
  check(newer("v1.15", "v1.14.1-45-gabc1234-dirty-test"), "a test build behind is offered it");
  check(!newer("v1.16-3-gabc1234", "v1.15"), "only releases are offered");
  check(!newer("v1.16", "dev") && !newer("v1.16", "abc1234"), "a build with no version is left alone");
  check(!newer("", "v1.15") && !newer("1.16", "v1.15") && !newer("v1", "v0.9") && !newer("v1.x", "v1.0") &&
            !newer("v1.2.3.4", "v1.0") && !newer("v999999999999.0", "v1.0") && !newer(nullptr, "v1.0"),
        "junk is never newer");

  const uint32_t now = 1800000000;
  check(checkDue(now, 0, 0), "never looked: due");
  check(!checkDue(now, now - 3600, now - 3600), "an hour after an answer: not due");
  check(checkDue(now, now - CHECK_EVERY_S, now - CHECK_EVERY_S), "a day after: due");
  check(!checkDue(now, 0, now - 3600), "an hour after a failed try: wait");
  check(checkDue(now, 0, now - RETRY_AFTER_S), "a few hours after it: try again");
  check(checkDue(now, now + 9999999, now + 9999999), "clock set back: due");

  const char *sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  check(fileOk(1800000, sha), "a usual file");
  check(!fileOk(0, sha) && !fileOk(MAX_SIZE + 1, sha), "too small or too big for the slot");
  check(!fileOk(1800000, "") && !fileOk(1800000, "abc") && !fileOk(1800000, nullptr), "no hash");
  check(!fileOk(1800000, "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef"), "upper case");

  check(powerOk(80, false) && powerOk(30, false), "enough battery");
  check(!powerOk(29, false) && !powerOk(0, false), "too little");
  check(powerOk(5, true) && powerOk(-1, false), "on USB, or no battery");

  printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures != 0;
}
