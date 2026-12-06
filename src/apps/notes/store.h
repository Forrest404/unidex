#pragma once
#include <Arduino.h>
#include <vector>

// Notes on the SD card, one set of files per note in /notes, named by its id (YYYYMMDD-HHMMSS):
//   <id>.wav   the recording (kept)
//   <id>.md    the finished note; a .wav without one is still waiting to be transcribed
//              (a recording where nothing was heard also gets one, titled "Heard nothing", so it is kept)
//   <id>.gh    the note is on GitHub (holds the path in the repo)
struct NoteInfo {
  String id, title;
  bool text, pushed;  // has its .md / is on GitHub
};

bool storeReady();                                   // the card is readable (mounts it on first use)
String storeNewId();                                 // a fresh id from the clock (or a counter if it isn't set)
bool storeValidId(const String &id);                 // letters, digits and '-' only: safe to put in a path
bool storeSaveWav(const String &id, const int16_t *samples, size_t count);
String storeWavPath(const String &id);
bool storeSaveNote(const String &id, const String &markdown);
String storeReadNote(const String &id);              // "" if missing
bool storeMarkPushed(const String &id, const String &path);  // false if the card couldn't take it
void storeDelete(const String &id);
void storeUnsend(const String &id);  // drops the .md and .gh only: the recording waits to be sent again
std::vector<NoteInfo> storeList();                   // newest first
String storeTitleOf(const String &markdown);         // the front matter title
String storeSummaryOf(const String &id);             // its one-line summary ("> [!summary] ..."), "" if none

// A 44-byte WAV header for 16 kHz 16-bit mono with `dataBytes` of samples.
void storeWavHeader(uint8_t *out, uint32_t dataBytes);
