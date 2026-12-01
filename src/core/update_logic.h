#pragma once
#include <stdint.h>
#include <string.h>

// Updates over WiFi: which version is newer, when to look again, and whether a manifest and the battery will do. No
// Arduino in it (tools/updatetest checks it on a computer).
namespace update {

const uint32_t CHECK_EVERY_S = 24 * 3600, RETRY_AFTER_S = 4 * 3600, ASK_AGAIN_S = 20 * 3600;
const uint32_t MIN_SIZE = 100 * 1024, MAX_SIZE = 0x330000;  // an app slot (default_8MB.csv)
const int MIN_BATTERY = 30;                                 // % needed to install without USB power

// "v1.14.1" -> 1, 14, 1. False unless it starts with v<number>.<number>[.<number>]. `clean`: nothing follows, so
// it's a release itself and not a build after one ("v1.14.1-3-gabc1234", "v1.15-dirty", "v1.15-test").
inline bool parse(const char *s, int v[3], bool &clean) {
  v[0] = v[1] = v[2] = 0;
  clean = false;
  if (!s || *s++ != 'v') return false;
  int part = 0;
  for (;;) {
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
      v[part] = v[part] * 10 + (*s++ - '0');
      if (v[part] > 100000) return false;
    }
    if (*s != '.' || part == 2) break;
    s++, part++;
  }
  if (part == 0 || (*s && *s != '-')) return false;
  clean = !*s;
  return true;
}

// True if `offered` is a release with higher numbers than the release `running` is, or was built after. The same or
// an older one never is, nor is anything when either name can't be read.
inline bool newer(const char *offered, const char *running) {
  int a[3], b[3];
  bool releaseA, releaseB;
  if (!parse(offered, a, releaseA) || !releaseA || !parse(running, b, releaseB)) return false;
  for (int i = 0; i < 3; i++)
    if (a[i] != b[i]) return a[i] > b[i];
  return false;
}

// Whether `wait` seconds have passed since `then` (0: never). A clock set back past `then` counts as passed.
inline bool passed(uint32_t now, uint32_t then, uint32_t wait) { return !then || now < then || now - then >= wait; }

// Whether to look for an update: a day after the last answer, and a few hours after a try that got none.
inline bool checkDue(uint32_t now, uint32_t lastOk, uint32_t lastTry) {
  return passed(now, lastOk, CHECK_EVERY_S) && passed(now, lastTry, RETRY_AFTER_S);
}

// A manifest worth believing: a size that fits an app slot and a sha256 in lower-case hex.
inline bool fileOk(uint32_t size, const char *sha256) {
  if (size < MIN_SIZE || size > MAX_SIZE || !sha256 || strlen(sha256) != 64) return false;
  for (int i = 0; i < 64; i++)
    if (!((sha256[i] >= '0' && sha256[i] <= '9') || (sha256[i] >= 'a' && sha256[i] <= 'f'))) return false;
  return true;
}

// Enough battery to install: on USB power, with no battery fitted (pct -1), or at MIN_BATTERY % or more.
inline bool powerOk(int pct, bool charging) { return charging || pct < 0 || pct >= MIN_BATTERY; }

}  // namespace update
