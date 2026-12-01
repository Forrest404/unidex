#pragma once
#include "input.h"

void launcherBegin(bool woke);  // cold boot: splash + home; wake: nothing (the screen holds)
void launcherHandle(Event e);
void launcherPoll();  // call every loop: live home line and clock, app ticks, toasts, a badge arriving over USB
void launcherShowWelcome();  // the first-start screens (the buttons, the website), as on a new device
void launcherToast(const char *text);
// Puts an app on screen over whatever is there (a reminder falling due), as it is (no onEnter: its state says what to
// show). When it returns Exit, the screen it covered comes back.
struct App;
void launcherInterrupt(const App *app);
void launcherOpen(const App *app);  // opens an app as if chosen on the home screen (the agent's "open Games")
bool launcherShowing(const App *app);  // it's the app on screen now
const char *launcherToastText();       // the message showing now, or "" (for the test tools)  // a short message on the next redraw, gone after a few seconds
void launcherInstallUpdate();          // the Updating screen, then a restart into it (or a toast saying why not)
void systemRestart(const char *why);   // "Restarting" screen (with why, if any), then a fresh boot
const char *launcherScreenName();      // "Home", "No card", "Welcome" or the open app's name (for the test tools)
const char *launcherSelectedName();    // the app highlighted on the home screen
