#pragma once
#include <Arduino.h>

// Updates over WiFi. A release's firmware is published at tools.unidex.shop/firmware/ (.github/workflows/site.yml),
// with update.json giving its version, size and sha256. Once a day the device looks (in the background, jobs.cpp's
// worker); a newer release is offered on the home screen and in Settings, and installs into the spare app slot.
// The bootloader goes back to the old slot by itself if the new firmware restarts before updateConfirm().

void updateConfirm();      // end of setup(): this firmware started, keep it
bool updateDue();          // a background look is due: on, WiFi saved, the clock set, a day since the last one
const char *updateCheck(); // with WiFi up: reads update.json (nullptr when it could, else why not)
String updateOffered();    // the newer version waiting to be installed ("" if none)
bool updateAsk();          // offer it on the home screen now (not asked to wait, enough battery)
void updateLater();        // "later": asked again tomorrow
// Connects, downloads, checks and switches to the new firmware, calling progress(0..100) as it goes. Returns why it
// didn't (the old one stays), or nullptr: then restart.
const char *updateInstall(void (*progress)(int pct));
const char *updateJustDone();  // once after a restart into an update: "Updated to v1.15" (or that it didn't start)
bool updateDaily();
void updateSetDaily(bool on);
uint32_t updateLastChecked();  // UTC of the last answer, 0 if none
#if UNIDEX_DEV
void updateSetBeta(bool on);   // test build: follow firmware/beta/ and offer any version but this one
const char *updateInstallFile(const char *path, void (*progress)(int pct));  // the same writer, from the SD card
const char *updateInstallSelf();      // this firmware into the other slot, through the same writer
void updateCrashNext(bool on);        // the next start of a new firmware crashes before it's kept (rollback test)
const char *updateSlot();             // the app slot running now ("app0", "app1")
#endif
