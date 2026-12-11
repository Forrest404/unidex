#include "cloud.h"
#include <ArduinoJson.h>
#include <mbedtls/base64.h>
#include "../../core/credentials.h"
#include "../../core/clock.h"
#include "../../core/devtools.h"
#include "languages.h"
#include "../timetable/callink.h"
#include "phone.h"

static const char *OPENAI = "api.openai.com", *ELEVENLABS = "api.elevenlabs.io", *ANTHROPIC = "api.anthropic.com",
                  *GITHUB = "api.github.com";
static const char *DEFAULT_OPENAI_MODEL = "gpt-4o-mini", *DEFAULT_ANTHROPIC_MODEL = "claude-haiku-4-5";
static const char *WHISPER_MODEL = "whisper-1", *SCRIBE_MODEL = "scribe_v2";
static const size_t MAX_TRANSCRIPT = 6000;  // characters sent to the cleanup model

// The cleanup instructions, from forrest-notes (the AI cleanup it added to its voice notes).
static const char *CLEANUP_PROMPT =
  "You clean up and label a raw voice-note transcript. Reply with ONLY a JSON object, "
  "no prose, no code fences. Schema: {"
  "\"title\": string (EXACTLY ONE word: the single main topic of the note, a noun in Title Case, no spaces), "
  "\"summary\": string (1 sentence overview), "
  "\"cleaned\": string (the note rewritten as clear, coherent, succinct markdown in the "
  "speaker's own voice, first person if the original is. Remove filler words, false "
  "starts, stutters and repetition; fix grammar and punctuation; keep ALL substantive "
  "details, names, numbers, dates and intent; do NOT add anything that was not said. Use "
  "short paragraphs, and markdown bullet points only when the note is naturally a list. "
  "No headings.), "
  "\"topics\": array of 0-6 strings (proper-noun topics or people mentioned, Title Case, "
  "no # or brackets), "
  "\"event\": object or null. Set it ONLY if the note describes a specific plan, "
  "appointment or thing to attend with a date/time (e.g. 'going to Soho House tomorrow', "
  "'dentist next Friday at 3'). Shape: {\"title\": short string, "
  "\"start\": local datetime 'YYYY-MM-DDTHH:MM', \"end\": same format or empty, "
  "\"allDay\": boolean}. Resolve relative dates ('today','tomorrow','next Friday') against "
  "the current local date/time given below. If only a day is mentioned with no clock time, "
  "set allDay true and use 00:00. If a start time is given but no end, leave end empty. "
  "If there is no dated plan, set event to null}. If the transcript is empty or "
  "unintelligible return {\"title\":\"\",\"summary\":\"\",\"cleaned\":\"\",\"topics\":[],\"event\":null}. "
  "Language: write the title, summary, cleaned note and topics in the language the transcript is in, never "
  "translated into English (unless the transcript is in English).";

// A short reason from an HTTP status, for the screen.
static const char *failure(int status, const char *service, const String &body) {
  static char reason[40];
  if (status < 0) snprintf(reason, sizeof reason, "%s: no connection", service);
  // Out of credit: OpenAI says so with 429 ("insufficient_quota"), ElevenLabs with 401 ("quota_exceeded").
  else if ((status == 429 || status == 401) && body.indexOf("quota") >= 0)
    snprintf(reason, sizeof reason, "%s: no credit", service);
  else if (status == 401 || status == 403) snprintf(reason, sizeof reason, "%s: bad key", service);
  else if (status == 429) snprintf(reason, sizeof reason, "%s: busy, try later", service);
  else snprintf(reason, sizeof reason, "%s: error %d", service, status);
#if DEBUG
  Serial.printf("%s %d: %.300s\n", service, status, body.c_str());
#endif
  return reason;
}

// ElevenLabs says why in the body ({"detail":{"status":"invalid_api_key"}}), and that goes on the screen, as its
// statuses don't follow the usual codes: a 401 can be a wrong key, a key without the needed permission, no credit
// left, or a free account its abuse check has flagged (another free account on the same network, or a VPN).
// Anything else keeps its code ("error 400 ..."), so the sync can tell a refused recording from a problem that
// would stop every note (job.cpp's aboutThisNote) and carry on with the others.
static const char *elevenFailure(int status, const char *service, const String &body) {
  JsonDocument doc;
  String why;
  if (status > 0 && !deserializeJson(doc, body)) why = doc["detail"]["status"] | "";
  if (!why.length()) return failure(status, service, body);
  static char reason[48];
  if (why.startsWith("invalid_api_key")) snprintf(reason, sizeof reason, "%s: bad key", service);
  else if (why == "quota_exceeded") snprintf(reason, sizeof reason, "%s: no credit", service);
  else if (why == "missing_permissions") snprintf(reason, sizeof reason, "%s: key lacks permission", service);
  else if (why == "detected_unusual_activity") snprintf(reason, sizeof reason, "%s: free plan blocked", service);
  else {
    why.replace('_', ' ');
    snprintf(reason, sizeof reason, "%s: error %d %s", service, status, why.c_str());
  }
#if DEBUG
  Serial.printf("%s %d: %.300s\n", service, status, body.c_str());
#endif
  return reason;
}

static bool useScribe() { return credGet("transcribe") == "elevenlabs"; }

const char *cloudTranscribeKey() { return useScribe() ? "elevenlabs_key" : "openai_key"; }

const char *cloudTranscribeMissing() {
  if (credHas(cloudTranscribeKey())) return nullptr;
  return "Add a key: Settings";  // (OpenAI's, or ElevenLabs' if that writes notes down)
}

struct FormField {
  const char *name, *value;
};

// Posts the WAV as a multipart form: the text fields, then the audio as "file" (note.wav). `headers` is the
// service's own (auth) lines; the content type is added. Returns the HTTP status, with the reply in `body`.
static int postAudio(const char *host, const char *path, const String &headers, const FormField *fields, int nFields,
                     const NetPart *audio, int nParts, String &body, size_t maxBody = 65536) {
  static const char *BOUNDARY = "unidexnote7MA4YWxkTrZu0gW";
  String pre;
  for (int i = 0; i < nFields; i++)
    pre += String("--") + BOUNDARY + "\r\nContent-Disposition: form-data; name=\"" + fields[i].name + "\"\r\n\r\n" +
           fields[i].value + "\r\n";
  pre += String("--") + BOUNDARY +
         "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"note.wav\"\r\n"
         "Content-Type: audio/wav\r\n\r\n";
  const String post = String("\r\n--") + BOUNDARY + "--\r\n";
  std::vector<NetPart> parts;
  parts.push_back(NetPart::text(pre));
  for (int i = 0; i < nParts; i++) parts.push_back(audio[i]);
  parts.push_back(NetPart::text(post));
  return netHttps(host, "POST", path, headers + "Content-Type: multipart/form-data; boundary=" + BOUNDARY + "\r\n",
                  parts.data(), parts.size(), body, maxBody);
}

// OpenAI Whisper.
static const char *transcribeWhisper(const NetPart *audio, int nParts, String &text) {
  const String key = credGet("openai_key");
  if (!key.length()) return "no OpenAI key";
  const String lang = credGet("note_lang");  // "" = Auto: Whisper works it out
  FormField fields[] = {{"model", WHISPER_MODEL}, {"response_format", "verbose_json"}, {"language", lang.c_str()}};
  String body;
  const int status = postAudio(OPENAI, "/v1/audio/transcriptions", "Authorization: Bearer " + key + "\r\n", fields,
                               lang.length() ? 3 : 2, audio, nParts, body);
  if (status != 200) return failure(status, "Whisper", body);
  JsonDocument filter, doc;
  filter["text"] = true;
  filter["segments"][0]["no_speech_prob"] = true;
  filter["segments"][0]["avg_logprob"] = true;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return "Whisper: bad reply";
  // On silence or noise Whisper can make up words ("Thank you for watching"). Its own signs: every segment
  // likely holds no speech and it's unsure of the words. Then there's nothing to keep.
  bool speech = doc["segments"].isNull();  // no segment details: trust the text
  for (JsonVariant s : doc["segments"].as<JsonArray>())
    if (!((s["no_speech_prob"] | 0.0) > 0.6 && (s["avg_logprob"] | 0.0) < -1.0)) speech = true;
  text = speech ? (doc["text"] | "") : "";
  return nullptr;
}

// ElevenLabs Scribe (https://elevenlabs.io/docs/api-reference/speech-to-text/convert). Its free plan covers
// about half an hour of audio a month, so it's the no-cost option.
static const char *transcribeScribe(const NetPart *audio, int nParts, String &text) {
  const String key = credGet("elevenlabs_key");
  if (!key.length()) return "no ElevenLabs key";
  // No "(laughs)" tags in the text, and no per-word timings: the reply is the text alone (or nearly: the word
  // list, if it still comes, is ~100 bytes a word, so a 3-minute note needs room for ~100 KB).
  const String lang = credGet("note_lang");  // "" = Auto
  const FormField fields[] = {{"model_id", SCRIBE_MODEL},
                              {"tag_audio_events", "false"},
                              {"timestamps_granularity", "none"},
                              {"language_code", lang.c_str()}};
  String body;
  const int status = postAudio(ELEVENLABS, "/v1/speech-to-text", "xi-api-key: " + key + "\r\n", fields,
                               lang.length() ? 4 : 3, audio, nParts, body, 262144);
  if (status != 200) return elevenFailure(status, "Scribe", body);
  JsonDocument filter, doc;
  filter["text"] = true;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return "Scribe: bad reply";
  text = doc["text"] | "";
  return nullptr;
}

const char *cloudTranscribe(const NetPart *audio, int nParts, String &text) {
  if (devFakeCloud()) {  // test build: no upload, no cost
    delay(1500);
    if (devFailNote()) return "Whisper: error 400";
    text = devEmptyHeard() ? "" : "This is a test note from the unidex test tools.";
    return nullptr;
  }
  const char *err = useScribe() ? transcribeScribe(audio, nParts, text) : transcribeWhisper(audio, nParts, text);
  if (err) return err;
  text.trim();
  return nullptr;
}

static String firstWords(const String &s, int words) {
  String out;
  int n = 0;
  for (size_t i = 0; i < s.length() && n < words; i++) {
    const char c = s[i];
    if (isalnum((unsigned char)c) || c == '\'' || c == '-') out += c;
    else if (out.length() && !out.endsWith(" ") && ++n < words) out += ' ';
  }
  out.trim();
  return out;
}

// Reads the model's JSON (tolerating text around it) into the note.
static bool readCleanup(const String &reply, NoteText &note) {
  const int from = reply.indexOf('{'), to = reply.lastIndexOf('}');
  if (from < 0 || to <= from) return false;
  JsonDocument doc;
  if (deserializeJson(doc, reply.substring(from, to + 1))) return false;
  note.title = doc["title"] | "";
  note.summary = doc["summary"] | "";
  note.body = doc["cleaned"] | "";
  note.topics.clear();
  for (JsonVariant t : doc["topics"].as<JsonArray>()) {
    String s = t.as<String>();
    s.trim();
    if (s.length()) note.topics.push_back(s);
  }
  JsonObject ev = doc["event"].as<JsonObject>();
  if (!ev.isNull()) {
    note.eventTitle = ev["title"] | "";
    note.eventStart = ev["start"] | "";
    note.eventEnd = ev["end"] | "";
    note.eventAllDay = ev["allDay"] | false;
  }
  return true;
}

// One request to the chat model: Claude or OpenAI, with the cleanup model setting when that provider is the one the
// cleanup uses (else its default). The model's text in `reply`; nullptr, or a reason for the screen.
static const char *askModel(bool claude, const char *system, const String &user, int maxTokens, String &reply) {
  const String key = credGet(claude ? "anthropic_key" : "openai_key");
  if (!key.length()) return claude ? "no Anthropic key" : "no OpenAI key";
  String model = credGet("cleanup") == (claude ? "anthropic" : "openai") ? credGet("cleanup_model") : String();
  if (model.startsWith("sk-")) model = "";  // a key saved in the model box would be sent as the model: 404 every time
  if (!model.length()) model = claude ? DEFAULT_ANTHROPIC_MODEL : DEFAULT_OPENAI_MODEL;
  JsonDocument req;
  req["model"] = model;
  req["temperature"] = 0;
  String headers;
  if (claude) {
    req["max_tokens"] = maxTokens;
    req["system"] = system;
    JsonObject m = req["messages"].add<JsonObject>();
    m["role"] = "user";
    m["content"] = user;
    headers = "x-api-key: " + key + "\r\nanthropic-version: 2023-06-01\r\nContent-Type: application/json\r\n";
  } else {
    req["response_format"]["type"] = "json_object";
    JsonObject s = req["messages"].add<JsonObject>();
    s["role"] = "system";
    s["content"] = system;
    JsonObject m = req["messages"].add<JsonObject>();
    m["role"] = "user";
    m["content"] = user;
    headers = "Authorization: Bearer " + key + "\r\nContent-Type: application/json\r\n";
  }
  String payload, body;
  serializeJson(req, payload);
  const NetPart part = NetPart::text(payload);
  const char *service = claude ? "Claude" : "OpenAI";
  const int status = netHttps(claude ? ANTHROPIC : OPENAI, "POST", claude ? "/v1/messages" : "/v1/chat/completions",
                              headers, &part, 1, body);
  if (status == 404) return claude ? "Claude: unknown model" : "OpenAI: unknown model";  // the model setting
  if (status != 200) return failure(status, service, body);
  JsonDocument doc;
  if (deserializeJson(doc, body)) return claude ? "Claude: bad reply" : "OpenAI: bad reply";
  reply = claude ? (doc["content"][0]["text"] | "") : (doc["choices"][0]["message"]["content"] | "");
  return nullptr;
}

const char *cloudCleanup(NoteText &note, const String &nowLocal) {
  const String provider = credGet("cleanup");
  note.title = firstWords(note.transcript, 4);  // the fallback, kept if cleanup is off or fails
  if (devFakeCloud()) {  // test build: a canned result
    delay(1000);
    note.title = "Test";
    note.summary = "A test note.";
    return nullptr;
  }
  if (provider == "off" || !note.transcript.length()) return nullptr;
  const bool claude = provider == "anthropic";

  const int lang = languages::find(credGet("note_lang").c_str());
  const String said = lang > 0 ? String("The note is in ") + languages::LIST[lang].name + ": write the title, summary "
                                   "and note in " + languages::LIST[lang].name + ".\n"
                                 : String();
  const String user = said + "Current local date/time: " + nowLocal + "\n\nTranscript:\n" +
                      note.transcript.substring(0, MAX_TRANSCRIPT);
  String reply;
  if (const char *err = askModel(claude, CLEANUP_PROMPT, user, 4096, reply)) return err;
  const String fallback = note.title;
  if (!readCleanup(reply, note)) {
    note.title = fallback;
    return claude ? "Claude: bad reply" : "OpenAI: bad reply";
  }
  if (!note.title.length()) note.title = fallback;
  return nullptr;
}

const char *cloudAgent(const char *system, const String &message, String &reply) {
  const bool claude = credHas("anthropic_key");  // Claude if its key is saved, else OpenAI
  return askModel(claude, system, message.substring(0, 3000), 600, reply);
}

static String yamlText(const String &s) {  // inside double quotes
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    const char c = s[i];
    if (c == '"' || c == '\\') out += '\\';
    if (c != '\n' && c != '\r') out += c;
  }
  return out;
}

static String linkSafe(const String &s) {  // characters Obsidian links and tags can't hold
  String out;
  for (size_t i = 0; i < s.length(); i++)
    if (!strchr("[]#^|\\\"\n\r", s[i])) out += s[i];
  out.trim();
  return out;
}

String noteMarkdown(const NoteText &note, const String &id, const String &createdUtc) {
  String md = "---\ntitle: \"" + yamlText(note.title) + "\"\n";
  if (note.title.length()) md += "aliases: [\"" + yamlText(note.title) + "\"]\n";
  if (createdUtc.length()) md += "date: " + createdUtc + "\n";
  md += "uid: " + id + "\nsource: unidex\ntags: [\"Note\"";
  for (const String &t : note.topics) {
    String tag = linkSafe(t);
    tag.replace(" ", "-");
    if (tag.length()) md += ", \"" + yamlText(tag) + "\"";
  }
  md += "]\n";
  if (note.eventTitle.length() && note.eventStart.length()) {
    md += "event_title: \"" + yamlText(note.eventTitle) + "\"\nevent_start: " + note.eventStart + "\n";
    if (note.eventEnd.length()) md += "event_end: " + note.eventEnd + "\n";
    md += String("event_allday: ") + (note.eventAllDay ? "true" : "false") + "\n";
  }
  md += "---\n\n";
  if (note.summary.length()) md += "> [!summary] " + note.summary + "\n\n";

  String body = note.body.length() ? note.body : note.transcript;
  if (body.startsWith("---")) body = "\n" + body;  // would read as front matter
  md += body;
  if (!body.endsWith("\n")) md += "\n";
  if (note.body.length() && note.transcript.length()) {  // keep what was actually said
    String raw = note.transcript;
    raw.replace("\r", "");
    raw.replace("\n", "\n> ");
    md += "\n> [!quote]- Original transcript\n> " + raw + "\n";
  }
  String links;
  for (const String &t : note.topics) {
    const String l = linkSafe(t);
    if (l.length()) links += (links.length() ? " · " : "") + String("[[") + l + "]]";
  }
  if (links.length()) md += "\n---\nTopics: " + links + "\n";
  return md;
}

static String urlPath(const String &s) {  // percent-encodes a repo path, keeping the slashes
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    const uint8_t c = s[i];
    if (isalnum(c) || strchr("/-_.~", c)) out += (char)c;
    else {
      char hex[4];
      snprintf(hex, sizeof hex, "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

static String githubHeaders() {
  return "Authorization: Bearer " + credGet("gh_token") +
         "\r\nAccept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\nUser-Agent: unidex\r\n";
}

const char *cloudPush(const String &name, const String &markdown, String &path) {
  if (devFakeCloud() || devNoPush()) {  // test build: nothing goes to GitHub
    delay(800);
    path = "test/" + name + ".md";
    return nullptr;
  }
  const String repo = credGet("gh_repo"), token = credGet("gh_token");
  if (!repo.length() || !token.length()) return "GitHub not set up";
  String dir = credGet("gh_dir");
  while (dir.endsWith("/")) dir.remove(dir.length() - 1);
  const String base = "/repos/" + repo + "/contents/" + (dir.length() ? urlPath(dir) + "/" : "");

  // A free file name: the title, then "Title 2" ... "Title 9" (never overwrite another note).
  String body, file;
  for (int n = 1; n <= 9 && !file.length(); n++) {
    const String candidate = n == 1 ? name : name + " " + n;
    // On the branch notes are pushed to: another branch can hold a file of the same name.
    const String branch = credGet("gh_branch");
    const String ref = branch.length() ? "?ref=" + urlPath(branch) : String();
    const int status = netHttps(GITHUB, "GET", (base + urlPath(candidate) + ".md" + ref).c_str(), githubHeaders(),
                                nullptr, 0, body, 2048);
    if (status == 404) file = candidate;
    else if (status != 200) return failure(status, "GitHub", body);
  }
  if (!file.length()) return "GitHub: name taken";

  size_t len = 0;
  mbedtls_base64_encode(nullptr, 0, &len, (const uint8_t *)markdown.c_str(), markdown.length());
  std::vector<uint8_t> b64(len + 1);
  mbedtls_base64_encode(b64.data(), b64.size(), &len, (const uint8_t *)markdown.c_str(), markdown.length());
  b64[len] = 0;
  JsonDocument req;
  req["message"] = "Voice note: " + file;
  req["content"] = (const char *)b64.data();
  req["branch"] = credGet("gh_branch");
  String payload;
  serializeJson(req, payload);
  const NetPart part = NetPart::text(payload);
  const int status = netHttps(GITHUB, "PUT", (base + urlPath(file) + ".md").c_str(),
                              githubHeaders() + "Content-Type: application/json\r\n", &part, 1, body, 4096);
  if (status == 404) return "GitHub: repo not found";
  if (status != 200 && status != 201) return failure(status, "GitHub", body);
  path = (dir.length() ? dir + "/" : "") + file + ".md";
  return nullptr;
}

const char *cloudTest(const char *what, String &detail) {
  if (netClaimed()) return phoneOn() ? "busy: the phone hotspot is on" : "busy: a note is sending";
  if (const char *err = netConnect()) return err;
  if (devFakeCloud()) return nullptr;  // test build: nothing is asked, so every check passes
  String body;
  const char *err = nullptr;
  int status = 0;
  if (strcmp(what, "wifi") == 0) {
    // connected is enough
  } else if (strcmp(what, "openai") == 0) {
    const String key = credGet("openai_key");
    if (!key.length()) err = "no OpenAI key";
    else if ((status = netHttps(OPENAI, "GET", "/v1/models", "Authorization: Bearer " + key + "\r\n", nullptr, 0,
                                body, 1024)) != 200)
      err = failure(status, "OpenAI", body);
  } else if (strcmp(what, "elevenlabs") == 0) {
    const String key = credGet("elevenlabs_key");
    if (!key.length()) err = "no ElevenLabs key";
    else if ((status = netHttps(ELEVENLABS, "GET", "/v1/user/subscription", "xi-api-key: " + key + "\r\n", nullptr, 0,
                                body, 2048)) != 200)
      err = elevenFailure(status, "ElevenLabs", body);
  } else if (strcmp(what, "anthropic") == 0) {
    const String key = credGet("anthropic_key");
    if (!key.length()) err = "no Anthropic key";
    else if ((status = netHttps(ANTHROPIC, "GET", "/v1/models",
                                "x-api-key: " + key + "\r\nanthropic-version: 2023-06-01\r\n", nullptr, 0, body,
                                1024)) != 200)
      err = failure(status, "Claude", body);
  } else if (strcmp(what, "github") == 0) {
    const String repo = credGet("gh_repo");
    if (!repo.length() || !credHas("gh_token")) err = "GitHub not set up";
    else if ((status = netHttps(GITHUB, "GET", ("/repos/" + repo).c_str(), githubHeaders(), nullptr, 0, body,
                                1024)) == 404)
      err = "GitHub: repo not found";
    else if (status != 200)
      err = failure(status, "GitHub", body);
  } else if (strcmp(what, "calendar") == 0) {
    int events = 0;
    if (!credHas("cal_url")) err = "no calendar link";
    else if (clockValid() || !(err = clockSyncOnline())) err = calendarCheck(events);
    if (!err) detail = String(events) + (events == 1 ? " event" : " events") + " this week";
  } else {
    err = "unknown test";
  }
  netOff();
  return err;
}
