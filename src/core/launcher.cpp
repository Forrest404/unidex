#include "launcher.h"
#include <Arduino.h>
#include "battery.h"
#include "clock.h"
#include "display.h"
#include "power.h"
#include "storage.h"
#include "update.h"
#include "usbsync.h"
#include "theme.h"
#include "logo.h"
#include "net.h"
#include "../apps/apps.h"
#include "../apps/agent/agent.h"
#include "../apps/notes/job.h"
#include "../apps/notes/phone.h"
#include "net.h"
#include <qrcode.h>

static const int HOME = -1, NO_CARD = -2, WELCOME = -3;
RTC_DATA_ATTR static int current = HOME;  // open app, HOME, NO_CARD or WELCOME
RTC_DATA_ATTR static uint8_t welcomePage; // WELCOME: 0 the buttons, 1 getting an OpenAI key, 2 setting it up on a phone
RTC_DATA_ATTR static int noCardFor;       // the app that couldn't open
RTC_DATA_ATTR static int selected;        // highlighted app on the home screen
static const int NOWHERE = -99;
RTC_DATA_ATTR static int interruptedFrom = NOWHERE;  // launcherInterrupt: where to go back to
static bool quietWake;  // woken by the reminder timer: back to sleep unless something falls due
static bool updatePrompt;    // the home screen shows "Update available"
static uint32_t updateLookAt;  // millis of the last look at whether to offer (or check for) one; 0 = look now
static bool interrupted;  // launcherInterrupt showed something since the last poll

// current is an index in APPS, or AGENT: the agent's screens, a hidden app (not on the carousel).
static const int AGENT = APP_COUNT;
static const App *open() { return current == AGENT ? &agentApp : APPS[current]; }

// --- toast: one short message over the screen, cleared after a few seconds ---

static const uint32_t TOAST_MS = 2500;
static char toastText[40];
static uint32_t toastAt;

void launcherToast(const char *text) {
  strlcpy(toastText, text, sizeof toastText);
  toastAt = millis();
}

const char *launcherToastText() { return toastText; }

static void drawToastIfAny() {
  if (*toastText) drawToast(toastText);
}

// --- home ---

static const int16_t ICON_Y = CONTENT_TOP + 2, NAME_BASE = 127, LINE_BASE = 146, DOTS_Y = 157;

// Small lightning bolt, 7 px wide and 12 tall, with its top-left corner at (x, y).
static void drawBolt(int16_t x, int16_t y) {
  display.fillTriangle(x + 4, y, x, y + 7, x + 4, y + 7, BLACK);
  display.fillTriangle(x + 3, y + 5, x + 7, y + 5, x + 3, y + 12, BLACK);
}

// The WiFi mark, 17 px wide and 9 tall, with its bottom middle (the dot) at (cx, cy): shown while the radio is on.
static void drawWifi(int16_t cx, int16_t cy) {
  for (int16_t r : {8, 7, 4, 3}) display.drawCircleHelper(cx, cy, r, 0x3, BLACK);  // two arcs, 2 px thick
  display.fillCircle(cx, cy, 1, BLACK);
}

// Top right of the home header: "14:32  87%", with a bolt before it on USB power.
// Either text part is left out when it isn't known.
static int shownMinute = -1;  // the minute the home clock shows, -1 = none
static char shownLine[40];    // the selected app's status line as last drawn
static bool shownWifi;        // the WiFi mark is on screen

// The home header: the time on the left, the battery (and a bolt while charging) on the right.
static void drawStatus() {
  char text[16] = "";
  shownMinute = -1;
  if (clockValid()) {
    const struct tm now = clockLocal();
    snprintf(text, sizeof text, "%02d:%02d", now.tm_hour, now.tm_min);
    shownMinute = now.tm_min;
  }
  drawHeader(text);
  *text = 0;
  const int pct = batteryPercent();
  if (pct >= 0) snprintf(text, sizeof text, "%d%%", pct);
  uint16_t w = 0;
  if (*text) {
    display.setFont(FONT_SMALL);
    w = textWidth(text);
    drawRight(text, 16);
  }
  int16_t left = display.width() - MARGIN - w - (w ? 5 : 0);  // where the next mark ends, going left
  if (batteryCharging()) {
    left -= 7;
    drawBolt(left, 5);
    left -= 5;
  }
  shownWifi = netRadioOn();  // (only while WiFi is on: a note sending, a sync, the agent, an app online)
  if (shownWifi) drawWifi(left - 9, 15);
}

static void appStatus(const App *a, char *out, size_t len) {
  *out = 0;
  if (a->status) a->status(out, len);
}

// Home is a carousel: one app at a time, its icon at double size, its name, a live line, a dot per app.
static void drawHome() {
  drawStatus();
  const App *a = APPS[selected];
  drawIcon(a->icon, (display.width() - 2 * ICON_SIZE) / 2, ICON_Y, BLACK, 2);
  display.setFont(FONT_MEDIUM);
  drawCenteredLine(a->name, NAME_BASE);
  appStatus(a, shownLine, sizeof shownLine);
  if (*shownLine) {
    display.setFont(FONT_SMALL);
    drawCenteredLine(fitText(shownLine, display.width() - 2 * MARGIN).c_str(), LINE_BASE);
  }
  drawPageDots(APP_COUNT, selected, DOTS_Y);
  drawHints("next", "open", agentReady() ? "agent" : "");  // (hold B: ask the agent, once the keys are in)
  if (updatePrompt) {  // A installs, B asks again tomorrow
    const String v = updateOffered();
    drawSheet("Update available", v.c_str(), "Takes about 2 min");
    display.fillRect(0, HINTS_TOP, display.width(), display.height() - HINTS_TOP, WHITE);  // home's hints go
    drawHints("update", "later", "");
  }
  drawToastIfAny();
}

// --- updates over WiFi (src/core/update.h) ---

static String installing;  // the version on the Updating screen
static int installPct;

static void drawInstalling() {
  drawHeader("Updating");
  display.setFont(FONT_MEDIUM);
  drawCentered(installing.c_str(), 72);
  drawProgress(102, installPct);
  display.setFont(FONT_SMALL);
  drawCentered(installPct < 0 ? "Connecting..." : "Downloading...", 128);
  drawCentered("Keep it on", 148);
  drawHints("", "", "");
}

static void installProgress(int pct) {
  installPct = pct;
  displayTick(drawInstalling);
}

void launcherInstallUpdate() {
  installing = updateOffered();
  installPct = -1;
  displayShow(drawInstalling, false);
  const char *why = updateInstall(installProgress);
  powerActivity();  // it took a while: no sleep straight away
  if (!why) systemRestart("to finish updating");
  launcherToast(why);
}

static void drawSplash() {
  // The logo (src/core/logo.h, from tools/make_logo.py): the mascot above the word, centred as one block.
  const int16_t gap = 8, top = (display.height() - (LOGO_HEAD_H + gap + LOGO_TEXT_H)) / 2;
  display.drawBitmap((display.width() - LOGO_HEAD_W) / 2, top, LOGO_HEAD, LOGO_HEAD_W, LOGO_HEAD_H, BLACK);
  display.drawBitmap((display.width() - LOGO_TEXT_W) / 2, top + LOGO_HEAD_H + gap, LOGO_TEXT, LOGO_TEXT_W, LOGO_TEXT_H,
                     BLACK);
}

// --- welcome: the first start of a new (or factory reset) device ---
// A goes on (next, done) and B goes back a page.

static const char *const SITE = "tools.unidex.shop";
static const char *const KEY_URL = "https://platform.openai.com/api-keys";
static bool welcomeSkipAsk;           // hold A asked "Skip setup?"
static const char *welcomeWhy = "";  // page 2 without the hotspot: why it didn't start

// A QR code (version 3: 29x29 modules, up to 53 characters), centred, `scale` px a module, its top at y.
static void drawQr(const char *text, int scale, int16_t y) {
  QRCode qr;
  uint8_t modules[qrcode_getBufferSize(3)];
  if (qrcode_initText(&qr, modules, 3, ECC_LOW, text) != 0) return;
  const int16_t x0 = (display.width() - qr.size * scale) / 2;
  for (uint8_t r = 0; r < qr.size; r++)
    for (uint8_t c = 0; c < qr.size; c++)
      if (qrcode_getModule(&qr, c, r)) display.fillRect(x0 + c * scale, y + r * scale, scale, scale, BLACK);
}

static void drawWelcomeButtons() {
  drawHeader("Welcome");
  display.setFont(FONT_MEDIUM);
  drawCentered("Two buttons", 52);
  display.setFont(FONT_SMALL);
  static const char *const ROWS[][2] = {{"A", "next"}, {"B", "choose"}, {"hold A", "back, home"}, {"hold B", "extras"}};
  for (int i = 0; i < 4; i++) {
    const int16_t y = 80 + i * 20;
    display.setCursor(MARGIN + 8, y);
    display.print(ROWS[i][0]);
    display.setCursor(84, y);
    display.print(ROWS[i][1]);
  }
  drawHints("next", "", "");
}

// Page 1: make an OpenAI key first, while the phone is still online (on the hotspot it won't be), and copy it.
static void drawWelcomeKey() {
  drawHeader("Get an OpenAI key");
  drawQr(KEY_URL, 3, CONTENT_TOP + 6);
  display.setFont(FONT_SMALL);
  drawCenteredLine("Make a key, copy it", 134);
  display.setFont(FONT_TINY);
  drawCenteredLine("Have one already? Press A", 152);
  drawHints("next", "back", "");
}

// Page 2: the device's own WiFi, where a phone pastes the key and picks the WiFi (or a computer, at the website).
static void drawWelcomeSite() {
  if (phoneOn()) {
    phoneDraw("Set it up", SITE);
    drawHints("done", "back", "");
    return;
  }
  drawHeader("Set it up");
  if (*welcomeWhy) {  // it didn't start (the emulator, say): set it up later instead
    drawEmpty("Can't set up here", welcomeWhy, "Later: Settings, hold B");
    drawHints("start", "back", "");
  } else if (batteryTooLow()) {  // A tries again, once it's plugged in
    drawEmpty("Battery low", "Plug it in, then", "press A");
    drawHints("retry", "back", "");
  } else {  // no phone for a few minutes: it went off
    drawEmpty("Its WiFi went off", "A turns it on again");
    drawHints("on", "back", "");
  }
}

static void drawWelcome() {
  if (welcomePage == 0) drawWelcomeButtons();
  else if (welcomePage == 1) drawWelcomeKey();
  else drawWelcomeSite();
  if (welcomeSkipAsk) {
    drawSheet("Skip setup?", "Set it up later:", "Settings, hold B");
    display.fillRect(0, HINTS_TOP, display.width(), display.height() - HINTS_TOP, WHITE);  // the page's hints go
    drawHints("skip", "back", "");
  }
}

void launcherShowWelcome() {
  if (current >= 0) open()->onExit();
  current = WELCOME;
  welcomePage = 0;
  welcomeSkipAsk = false;
  storagePutInt("welcome_due", 1);  // until it's finished: a restart on the way brings it back
  displayShow(drawWelcome, true);
}

// "Set it up": the phone portal, if the battery allows.
static void welcomeSetUp() {
  welcomePage = 2;
  const char *why = batteryTooLow() ? nullptr : phoneStart(PhoneTab::Welcome);
  welcomeWhy = why ? why : "";
}

static void goHome();

// The first screens are done (B, skipped, or Done on the phone). WiFi or keys set up on a phone: Settings checks
// them first, over the home screen.
static void welcomeDone() {
  phoneStop();
  welcomeSkipAsk = false;
  storagePutInt("welcomed", 1);
  storageRemoveKey("welcome_due");
  if (!phoneChanged()) return goHome();
  current = HOME;  // where the checks' Exit goes back to
  settingsShowChecks();
  launcherInterrupt(&settingsApp);
}

static bool firstStart() {
  if (storageGetInt("welcome_due", 0)) return true;  // started and not finished
  // A device that has used a card already (every one before this screen existed) has "sd_copied" set.
  return !storageGetInt("welcomed", 0) && !storageGetInt("sd_copied", 0);
}

// --- restart ---

static const char *restartWhy = "";

static void drawRestarting() {
  display.setFont(FONT_LARGE);
  drawCentered("Restarting", 88);
  display.setFont(FONT_SMALL);
  if (*restartWhy) drawCentered(restartWhy, 118);
  drawCentered("let go of the buttons", *restartWhy ? 140 : 124);
}

void systemRestart(const char *why) {
  restartWhy = why;
  displayShow(drawRestarting, false);
  // Wait for release: BOOT (GPIO0) is the download-mode strapping pin, so don't restart with it held.
  while (inputAnyDown()) {
    inputPoll();
    powerAlive();
    delay(10);
  }
  ESP.restart();
}

void launcherBegin(bool woke) {
  quietWake = powerTimerWake();
  if (woke) return;  // the screen still shows where you were; the wake press redraws (with the time)
  const bool first = firstStart();
  current = HOME;  // a fresh boot (power-on, flash or restart) always starts at home
  displayShow(drawSplash, true);
  delay(1200);
  if (first) {
    launcherShowWelcome();
    return;
  }
  if (const char *done = updateJustDone()) launcherToast(done);
  displayShow(drawHome, false);
}

// --- opening apps ---

static void drawNoCard() {
  drawHeader(APPS[noCardFor]->name);
  drawEmpty("No SD card", "Put in a FAT32 card,", "then press B");
  drawHints("", "retry", "");
  drawToastIfAny();
}

static void drawApp() {
  open()->draw();
  drawToastIfAny();
}

static void showApp(Redraw r) {
  if (r == Redraw::Full || r == Redraw::Partial) displayShow(drawApp, r == Redraw::Full);
  else if (r == Redraw::Tick) displayTick(drawApp);
}

static void goHome() {
  current = HOME;
  updateLookAt = 0;  // back home: offer an update if there is one
  displayShow(drawHome, true);
}

static void openApp(int i) {
  if (APPS[i]->needsCard && !storageCardMount()) {  // missing, unreadable or not FAT32
    noCardFor = i;
    current = NO_CARD;
    displayShow(drawNoCard, true);
    return;
  }
  current = i;
  open()->onEnter();
  displayShow(drawApp, true);
}

void launcherInterrupt(const App *app) {
  int i = 0;
  while (i < APP_COUNT && APPS[i] != app) i++;
  if (app == &agentApp) i = AGENT;
  else if (i == APP_COUNT) return;
  if (current == WELCOME) return;  // a new device's first screens come first
  if (current != i && interruptedFrom == NOWHERE) interruptedFrom = current;  // the app there isn't left: no onExit
  current = i;
  interrupted = true;
  displayShow(drawApp, true);
}

bool launcherShowing(const App *app) { return current >= 0 && open() == app; }

void launcherOpen(const App *app) {
  for (int i = 0; i < APP_COUNT; i++) {
    if (APPS[i] != app) continue;
    if (current >= 0) open()->onExit();
    if (interruptedFrom >= 0 && interruptedFrom != current) {  // the app it covered is left too
      const int was = current;
      current = interruptedFrom;
      open()->onExit();
      current = was;
    }
    interruptedFrom = NOWHERE;  // its Exit goes home, as if chosen there
    openApp(i);
    return;
  }
}

// After an interruption's Exit: where it came from, as it was.
static void goBack() {
  const int to = interruptedFrom;
  interruptedFrom = NOWHERE;
  if (to == HOME) {
    goHome();
  } else if (to == NO_CARD) {
    current = NO_CARD;
    displayShow(drawNoCard, true);
  } else {
    current = to;
    displayShow(drawApp, true);
  }
}

void launcherHandle(Event e) {
  if (e == Event::Reset) systemRestart("");
  *toastText = 0;  // any press clears a message
  if (current == WELCOME) {
    phoneActivity();  // a press keeps the hotspot up
    if (welcomeSkipAsk) {  // "Skip setup?": A (or hold A again, home) skips, anything else keeps going
      welcomeSkipAsk = false;
      if (e == Event::AShort || e == Event::ALong) welcomeDone();
      else displayShow(drawWelcome, false);
      return;
    }
    if (e == Event::ALong) {
      welcomeSkipAsk = true;
    } else if (e == Event::AShort && welcomePage == 2) {
      if (phoneOn() || *welcomeWhy) return welcomeDone();  // done (or, where it can't start, start anyway)
      welcomeSetUp();                                      // plugged in now, or it went off: try again
    } else if (e == Event::AShort && welcomePage == 1) {
      welcomeSetUp();
    } else if (e == Event::AShort) {
      welcomePage = 1;
    } else if (e == Event::BShort && welcomePage > 0) {  // back (the first page has none)
      if (welcomePage == 2) phoneStop();
      welcomePage--;
    } else {
      return;
    }
    displayShow(drawWelcome, false);
    return;
  }
  if (current == NO_CARD) {
    if (e == Event::ALong) goHome();
    if (e == Event::BShort) {
      if (storageCardMount()) {
        openApp(noCardFor);
        return;
      }
      launcherToast("Still no card");
      displayShow(drawNoCard, false);
    }
    return;
  }
  if (current == HOME && updatePrompt) {  // "Update available": A installs, B later
    if (e != Event::AShort && e != Event::BShort) return;
    updatePrompt = false;
    if (e == Event::AShort) launcherInstallUpdate();  // restarts when it worked
    else updateLater();
    displayShow(drawHome, true);
    return;
  }
  if (current == HOME) {
    if (e == Event::AShort || e == Event::ALong) {
      selected = (selected + (e == Event::AShort ? 1 : APP_COUNT - 1)) % APP_COUNT;
      displayShow(drawHome, false);
    } else if (e == Event::BShort) {
      openApp(selected);
    } else if (e == Event::BLong && agentReady()) {
      agentListen();  // records while B is still held, then shows the answer (or opens what was asked for)
    }
    return;
  }
  Redraw r;
  if (e == Event::ALong) r = open()->onBack ? open()->onBack() : Redraw::Exit;
  else r = open()->onButton(e);
  if (r == Redraw::Exit) {
    open()->onExit();
    if (interruptedFrom != NOWHERE) goBack();
    else goHome();
  } else {
    showApp(r);
  }
}

const char *launcherScreenName() {
  return current == HOME ? "Home" : current == NO_CARD ? "No card" : current == WELCOME ? "Welcome" : open()->name;
}

const char *launcherSelectedName() { return APPS[selected]->name; }

void launcherPoll() {
  bool changed = false;
  for (int i = 0; i < APP_COUNT; i++)
    if (APPS[i]->background && APPS[i]->background()) changed = true;
  if (quietWake) {  // the apps have had a look: if nothing came up, straight back to sleep, the screen untouched
    quietWake = false;
    if (!interrupted && !changed) {
      powerSleepSoon();
      return;
    }
  }
  interrupted = false;
  const bool toastOver = *toastText && millis() - toastAt >= TOAST_MS;
  if (toastOver) *toastText = 0;
  if (changed && current >= 0) {
    showApp(Redraw::Partial);
    return;
  }
  if (current == HOME) {
    // Live clock and status line while awake: redraw when what's on screen goes out of date. Asleep, the
    // clock chip keeps counting silently and the time catches up on the next press (no wake-ups).
    char line[sizeof shownLine];
    appStatus(APPS[selected], line, sizeof line);
    const bool minuteChanged = clockValid() && clockLocal().tm_min != shownMinute;
    if (changed || toastOver || minuteChanged || netRadioOn() != shownWifi || strcmp(line, shownLine) != 0)
      displayTick(drawHome);
    // An update: offered if one is known (at most once a minute: it reads settings), else looked for once a day in
    // the background, and offered as soon as that finds one.
    if (!updatePrompt && (!updateLookAt || millis() - updateLookAt >= 60000)) {
      updateLookAt = millis() | 1;
      if (updateAsk()) updatePrompt = true;
      else if (!netClaimed() && updateDue()) jobStartUpdateCheck();
      if (updatePrompt) displayShow(drawHome, false);
    }
    if (!updatePrompt && jobUpdateFound() && updateAsk()) {
      updatePrompt = true;
      displayShow(drawHome, false);
    }
  } else if (current == NO_CARD) {
    if (changed || toastOver) displayTick(drawNoCard);
  } else if (current == WELCOME) {
    if (phoneOn()) {  // "Set it up" with the hotspot on: answer the phone
      const Redraw r = phoneTick();
      if (!phoneOn() && phoneDone()) welcomeDone();  // Done on the phone
      else if (r != Redraw::None) displayShow(drawWelcome, r == Redraw::Full);
    }
  } else {
    const Redraw r = open()->tick ? open()->tick() : Redraw::None;
    if (r != Redraw::None) showApp(r);
    else if (toastOver) displayTick(drawApp);
  }
  char name[32];
  if (!usbSyncTakeNewBadge(name, sizeof name)) return;
  storagePutString("badge", name);  // the Badge app opens on the saved badge
  if (current >= 0) open()->onExit();
  for (int i = 0; i < APP_COUNT; i++)
    if (APPS[i] == &badgeApp) current = i;
  open()->onEnter();
  displayShow(drawApp, true);
}
