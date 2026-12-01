#include "update.h"
#include <time.h>
#include "battery.h"
#include "storage.h"
#include "update_logic.h"
#include <unidex_version.h>

static const char *const HOST = "tools.unidex.shop";
static const char *const K_DAILY = "upd_daily", *const K_OK = "upd_ok", *const K_TRY = "upd_try",
                         *const K_VER = "upd_ver", *const K_SIZE = "upd_size", *const K_SHA = "upd_sha",
                         *const K_LATER = "upd_later", *const K_TO = "upd_to", *const K_BETA = "upd_beta";

static uint32_t now() {
  const time_t t = time(nullptr);
  return t > 1704067200 ? (uint32_t)t : 0;  // 0 while the clock isn't set
}

// This firmware's version without the test build's "-test", as the website's manifests name it.
static String running() {
  String v = UNIDEX_VERSION;
  if (v.endsWith("-test")) v.remove(v.length() - 5);
  return v;
}

static bool beta() { return storageGetInt(K_BETA, 0); }
static bool worthOffering(const String &v) {
  return v.length() && (beta() ? v != running() : update::newer(v.c_str(), running().c_str()));
}

bool updateDaily() { return storageGetInt(K_DAILY, 1); }
void updateSetDaily(bool on) { storagePutInt(K_DAILY, on); }
uint32_t updateLastChecked() { return storageGetInt(K_OK, 0); }

String updateOffered() {
  const String v = storageGetString(K_VER);
  return worthOffering(v) ? v : String();
}

bool updateAsk() {
  const int pct = batteryPercent();
  return updateOffered().length() && update::passed(now(), storageGetInt(K_LATER, 0), update::ASK_AGAIN_S) &&
         update::powerOk(pct, batteryCharging());
}

void updateLater() { storagePutInt(K_LATER, now()); }

const char *updateJustDone() {
  static char text[40];
  const String to = storageGetString(K_TO);
  if (!to.length()) return nullptr;
  storageRemoveKey(K_TO);
  if (running() == to) snprintf(text, sizeof text, "Updated to %s", to.c_str());
  else snprintf(text, sizeof text, "Update didn't start");  // the bootloader went back to this one
  return text;
}

#if UNIDEX_EMU  // the browser has no WiFi and no flash to write

void updateConfirm() {}
bool updateDue() { return false; }
const char *updateCheck() { return "Not in the demo"; }
const char *updateInstall(void (*)(int)) { return "Not in the demo"; }
#if UNIDEX_DEV
void updateSetBeta(bool on) { storagePutInt(K_BETA, on); }
const char *updateInstallFile(const char *, void (*)(int)) { return "Not in the demo"; }
const char *updateInstallSelf() { return "Not in the demo"; }
void updateCrashNext(bool) {}
const char *updateSlot() { return "emulator"; }
#endif

#else

#include <ArduinoJson.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>
#include "credentials.h"
#include "net.h"
#include "power.h"

#if MBEDTLS_VERSION_MAJOR < 3  // the core's mbedtls 2.x names the calls that return a result with _ret
#define mbedtls_sha256_starts mbedtls_sha256_starts_ret
#define mbedtls_sha256_update mbedtls_sha256_update_ret
#define mbedtls_sha256_finish mbedtls_sha256_finish_ret
#endif

// The core marks new firmware good as soon as it starts (initArduino). Wait until setup() has finished instead: a
// firmware that crashes or hangs before then is undone by the bootloader at the next start.
extern "C" bool verifyRollbackLater() { return true; }

void updateConfirm() {
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
      state != ESP_OTA_IMG_PENDING_VERIFY)
    return;
#if UNIDEX_DEV
  if (storageGetInt("upd_crash", 0)) {  // X UPDATE CRASHNEXT: a new firmware that dies before it's kept
    storageRemoveKey("upd_crash");
    abort();
  }
#endif
  esp_ota_mark_app_valid_cancel_rollback();
}

static const char *dir() { return beta() ? "/firmware/beta" : "/firmware"; }

bool updateDue() {
  const uint32_t t = now();
  return updateDaily() && t && credWifiAny() && !batteryTooLow() &&
         update::checkDue(t, storageGetInt(K_OK, 0), storageGetInt(K_TRY, 0));
}

const char *updateCheck() {
  storagePutInt(K_TRY, now());
  String json, location;
  const int code = netHttpsGet(HOST, (String(dir()) + "/update.json").c_str(), [&](const uint8_t *p, size_t n) {
    if (json.length() + n > 4096) return false;
    for (size_t i = 0; i < n; i++) json += (char)p[i];
    return true;
  }, location);
  if (code < 0) return "Couldn't reach the website";
  if (code != 200) return "Update info not found";
  JsonDocument doc;
  if (deserializeJson(doc, json)) return "Update info unreadable";
  const char *version = doc["version"] | "", *sha = doc["sha256"] | "";
  const uint32_t size = doc["size"] | 0;
  if (!update::fileOk(size, sha)) return "Update info unreadable";
  if (storageGetString(K_VER) != version) storageRemoveKey(K_LATER);  // a new one: ask again
  storagePutString(K_VER, version);
  storagePutInt(K_SIZE, size);
  storagePutString(K_SHA, sha);
  storagePutInt(K_OK, now());
  return nullptr;
}

// Writes the new firmware into the spare slot as it arrives, hashing it, and switches to it only if it's whole.
struct Writer {
  mbedtls_sha256_context sha;
  uint32_t size, got = 0;
  void (*progress)(int);
  int shown = -1;
  bool failed = false;
  Writer(uint32_t size, void (*progress)(int)) : size(size), progress(progress) {
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
  }
  ~Writer() { mbedtls_sha256_free(&sha); }
  bool begin() { return Update.begin(size); }
  bool write(const uint8_t *p, size_t n) {
    if (failed || got + n > size || Update.write((uint8_t *)p, n) != n) return !(failed = true);
    mbedtls_sha256_update(&sha, p, n);
    got += n;
    const int pct = got * 100ull / size;
    if (pct / 5 != shown / 5 && progress) progress(pct);  // every 5%: an e-paper refresh takes a while
    shown = pct;
    powerActivity();
    return true;
  }
  // nullptr when it's whole and right and set to start next time.
  const char *finish(const String &wantSha) {
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    char hex[65];
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
    if (failed || got != size) return Update.abort(), "Download cut off";
    if (wantSha != hex) return Update.abort(), "Download damaged";
    if (!Update.end()) return "Couldn't save it";  // also checks the image itself
    return nullptr;
  }
};

const char *updateInstall(void (*progress)(int)) {
  const String version = updateOffered(), sha = storageGetString(K_SHA);
  const uint32_t size = storageGetInt(K_SIZE, 0);
  if (!version.length()) return "No update waiting";
  if (!update::powerOk(batteryPercent(), batteryCharging())) return "Charge it first";
  if (netClaimed()) return "WiFi busy: try soon";
  netClaim(true);
  const char *why = netConnect();
  if (!why) why = updateCheck();  // the newest answer: the file may have changed since
  if (!why && (updateOffered() != version || storageGetString(K_SHA) != sha)) why = "Changed: try again";
  Writer w(size, progress);
  if (!why && !w.begin()) why = "No room for it";
  if (!why) {
    if (progress) progress(0);
    String location;
    const int code = netHttpsGet(HOST, (String(dir()) + "/firmware.bin").c_str(),
                                 [&](const uint8_t *p, size_t n) { return w.write(p, n); }, location);
    if (code != 200) {
      Update.abort();
      why = code < 0 ? "Download cut off" : "Download not found";
    } else {
      why = w.finish(sha);
    }
  }
  netOff();
  netClaim(false);
  if (!why) storagePutString(K_TO, version.c_str());
  return why;
}

#if UNIDEX_DEV
const char *updateSlot() { return esp_ota_get_running_partition()->label; }

void updateCrashNext(bool on) { storagePutInt("upd_crash", on); }

// The writer's hash so far, as hex (for installs with nothing to check against: their own is taken).
static void ownHash(Writer &w, char hex[65]) {
  mbedtls_sha256_context copy;
  mbedtls_sha256_init(&copy);
  mbedtls_sha256_clone(&copy, &w.sha);
  uint8_t digest[32];
  mbedtls_sha256_finish(&copy, digest);
  mbedtls_sha256_free(&copy);
  for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
}

// This firmware, read back from its own slot, through the same writer into the other one.
const char *updateInstallSelf() {
  const esp_partition_t *from = esp_ota_get_running_partition();
  const uint32_t size = ESP.getSketchSize();
  Writer w(size, nullptr);
  if (!w.begin()) return "No room for it";
  uint8_t buf[4096];
  for (uint32_t at = 0; at < size;) {
    const uint32_t n = min<uint32_t>(sizeof buf, size - at);
    if (esp_partition_read(from, at, buf, n) != ESP_OK) return Update.abort(), "Couldn't read it";
    w.write(buf, n);
    at += n;
  }
  char hex[65];
  ownHash(w, hex);
  return w.finish(hex);
}

void updateSetBeta(bool on) {
  storagePutInt(K_BETA, on);
  storageRemoveKey(K_OK);  // look again at once
  storageRemoveKey(K_TRY);
}

// A firmware file on the card (with no hash to check against: its own is taken), through the same writer.
const char *updateInstallFile(const char *path, void (*progress)(int)) {
  fs::File f = storageOpen(path);
  if (!f) return "No such file";
  Writer w(f.size(), progress);
  if (!w.begin()) return "No room for it";
  uint8_t buf[4096];
  for (int n; (n = f.read(buf, sizeof buf)) > 0;) w.write(buf, n);
  f.close();
  char hex[65];
  ownHash(w, hex);
  return w.finish(hex);
}
#endif

#endif
