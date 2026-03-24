#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <ArduinoJson.h>
#include <WiFiManager.h>
#include <time.h>

#include <FS.h>      // SPIFFS
#include <ctype.h>   // isdigit

#include "params.h"  // gitlabHost/gitlabToken/gitlabUsername (extern char[]), wmApName, wmApPass, deviceName

// =====================================================
// 1) Typen zuerst (C++ Reihenfolge!)
// =====================================================
enum class MrError : uint8_t {
  None,
  Wifi,
  Http,
  Header      // X-Total fehlt/ungültig
};

struct MrResult {
  int count = 0;
  MrError error = MrError::None;

  int httpCode = 0;            // nur sinnvoll bei Http-Fehlern

  bool ok() const { return error == MrError::None; }
};

// Prototypen
MrResult getMRCount(const String& query);
void     printMrError(const MrResult& r);
MrResult getReviewCountFiltered();

// =====================================================
// 2) GitLab Runtime-Variablen (aus SPIFFS/Portal befüllt)
// =====================================================
char gitlabHost[GITLAB_HOST_MAX]     = GITLAB_HOST_DEFAULT;
char gitlabToken[GITLAB_TOKEN_MAX]   = GITLAB_TOKEN_DEFAULT;
char gitlabUsername[GITLAB_USER_MAX] = GITLAB_USER_DEFAULT;

static const char* GITLAB_CFG_PATH = "/gitlab.json";
bool spiffsOk = false;

static void safeCopy(char* dst, size_t dstSize, const char* src) {
  if (!dst || dstSize == 0) return;
  if (!src) src = "";
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

static bool ensureSPIFFS() {
  if (spiffsOk) return true;
  spiffsOk = SPIFFS.begin();
  if (!spiffsOk) {
    Serial.println("WARN: SPIFFS.begin() fehlgeschlagen (GitLab-Config nicht persistent).");
  }
  return spiffsOk;
}

static bool loadGitlabConfig() {
  if (!ensureSPIFFS()) return false;
  if (!SPIFFS.exists(GITLAB_CFG_PATH)) return false;

  File f = SPIFFS.open(GITLAB_CFG_PATH, "r");
  if (!f) return false;

  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return false;

  const char* host = doc["gitlabHost"];
  const char* tok  = doc["gitlabToken"];
  const char* user = doc["gitlabUsername"];

  if (host) safeCopy(gitlabHost, sizeof(gitlabHost), host);
  if (tok)  safeCopy(gitlabToken, sizeof(gitlabToken), tok);
  if (user) safeCopy(gitlabUsername, sizeof(gitlabUsername), user);

  return true;
}

static bool saveGitlabConfig() {
  if (!ensureSPIFFS()) return false;

  File f = SPIFFS.open(GITLAB_CFG_PATH, "w");
  if (!f) return false;

  StaticJsonDocument<512> doc;
  doc["gitlabHost"]     = gitlabHost;
  doc["gitlabToken"]    = gitlabToken;
  doc["gitlabUsername"] = gitlabUsername;

  bool ok = (serializeJson(doc, f) > 0);
  f.close();
  return ok;
}

static void deleteGitlabConfig() {
  if (!ensureSPIFFS()) return;
  if (SPIFFS.exists(GITLAB_CFG_PATH)) {
    SPIFFS.remove(GITLAB_CFG_PATH);
  }
}

// =====================================================
// 3) WiFiManager Custom Params Flag
// =====================================================
bool shouldSaveGitlabConfig = false;
void saveConfigCallback() { shouldSaveGitlabConfig = true; }

// --- Hardware: LEDs ---
#define LED_RED    D5  // Fehler / Disconnected
#define LED_BLUE   D6  // Merge Requests
#define LED_GREEN  D7  // Review Requests

// --- Button (Long-Press Reset) ---
#define BTN_PIN D1                // GPIO5 (boot-sicher)
const unsigned long LONG_PRESS_MS = 3000;

unsigned long btnDownSince = 0;
bool longPressFired = false;

// --- Timing ---
unsigned long lastCheckMR = 0;
const unsigned long intervalMR = 60000; // Abfrage alle 60s

int assignedMRs = 0;
int reviewMRs   = 0;

// --- Rot-LED Status (für Activity-Blink, Endzustand muss erhalten bleiben) ---
bool ledRedState = false;

void setRed(bool on) {
  ledRedState = on;
  digitalWrite(LED_RED, on ? HIGH : LOW);
}

// Activity-Blink mit >= 2 AUS-Phasen, Endzustand bleibt erhalten.
void activityBlinkRed(unsigned long onMs = 60, unsigned long offMs = 80) {
  bool s = ledRedState;

  if (!s) {
    digitalWrite(LED_RED, HIGH); delay(onMs);
    digitalWrite(LED_RED, LOW);  delay(offMs);
    digitalWrite(LED_RED, HIGH); delay(onMs);
    digitalWrite(LED_RED, LOW);  delay(offMs);
  } else {
    digitalWrite(LED_RED, LOW);  delay(offMs);
    digitalWrite(LED_RED, HIGH); delay(onMs);
    digitalWrite(LED_RED, LOW);  delay(offMs);
    digitalWrite(LED_RED, HIGH); delay(onMs);
  }

  digitalWrite(LED_RED, s ? HIGH : LOW);
}

// Boot-Diagnose: blinkt eine LED x-mal
void blinkLED(uint8_t ledPin, uint8_t times, unsigned long delayTime = 250) {
  for (uint8_t i = 0; i < times; i++) {
    digitalWrite(ledPin, HIGH);
    delay(delayTime);
    digitalWrite(ledPin, LOW);
    delay(delayTime);
  }
}

// --- Feature-Fallback: approved_by_ids Filter ggf. nicht verfügbar ---
bool supportsApprovedByFilter = true;

// Review-Count: nur MRs anzeigen, die noch KEINE approvals haben (egal wer approved hat)
MrResult getReviewCountFiltered() {
  String base = "reviewer_username=" + String(gitlabUsername);

  if (!supportsApprovedByFilter) {
    return getMRCount(base);
  }

  MrResult r = getMRCount(base + "&approved_by_ids=None");
  if (r.ok()) return r;

  if (r.error == MrError::Http && (r.httpCode == 400 || r.httpCode == 403 || r.httpCode == 404)) {
    supportsApprovedByFilter = false;
    Serial.println("Hinweis: approved_by_ids Filter nicht verfügbar -> Fallback ohne Filter.");
    return getMRCount(base);
  }

  return r;
}

// --- Button ---
void setupButton() {
  pinMode(BTN_PIN, INPUT_PULLUP); // Button nach GND, gedrückt = LOW
}

void handleButtonLongPressReset() {
  bool pressed = (digitalRead(BTN_PIN) == LOW);
  unsigned long now = millis();

  if (pressed) {
    if (btnDownSince == 0) btnDownSince = now;

    if (!longPressFired && (now - btnDownSince >= LONG_PRESS_MS)) {
      longPressFired = true;

      Serial.println("Long-Press erkannt: WLAN + GitLab-Config reset + reboot");

      // Ack (statisch)
      digitalWrite(LED_RED, HIGH);
      delay(2000);

      // GitLab-Config löschen
      deleteGitlabConfig();

      // WLAN-Daten löschen
      WiFiManager wm;
      wm.resetSettings();

      delay(200);
      ESP.restart();
    }
  } else {
    btnDownSince = 0;
    longPressFired = false;
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.printf("\n\nSketchname: %s\nBuild: %s\t\tIDE: %d.%d.%d\n%s\n\n",
                (__FILE__), (__TIMESTAMP__),
                ARDUINO / 10000,
                ARDUINO % 10000 / 100,
                ARDUINO % 100 / 10 ? ARDUINO % 100 : ARDUINO % 10,
                ESP.getFullVersion().c_str());

  pinMode(LED_RED, OUTPUT);
  pinMode(LED_BLUE, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);

  setRed(false);
  digitalWrite(LED_BLUE, LOW);
  digitalWrite(LED_GREEN, LOW);

  setupButton();

  // LED Test
  Serial.println("LED Test: alle LEDs gemeinsam für 2 Sekunden an");
  digitalWrite(LED_RED, HIGH);
  digitalWrite(LED_BLUE, HIGH);
  digitalWrite(LED_GREEN, HIGH);
  delay(2000);

  Serial.println("LED Test: blink");
  blinkLED(LED_RED, 3);   delay(1000);
  blinkLED(LED_BLUE, 3);  delay(1000);
  blinkLED(LED_GREEN, 3); delay(1000);

  Serial.println("LED Test abgeschlossen, Start normaler Ablauf");

  // GitLab-Config aus SPIFFS laden (falls vorhanden)
  if (loadGitlabConfig()) {
    Serial.println("GitLab config aus SPIFFS geladen.");
  } else {
    Serial.println("Keine GitLab config in SPIFFS (nutze Defaults aus params.h).");
  }

  // WLAN via WiFiManager
  WiFi.mode(WIFI_STA);
  WiFi.hostname(deviceName);

  WiFiManager wm;
  wm.setSaveConfigCallback(saveConfigCallback);

  // Custom Params (müssen während autoConnect in Scope bleiben => static)
  static WiFiManagerParameter pHost("gl_host", "GitLab Host", gitlabHost, GITLAB_HOST_MAX);
  static WiFiManagerParameter pUser("gl_user", "GitLab Username", gitlabUsername, GITLAB_USER_MAX);
  static WiFiManagerParameter pTok(
    "gl_tok",
    "GitLab Token",
    gitlabToken,
    GITLAB_TOKEN_MAX,
    " type=\"password\" autocomplete=\"new-password\""
  );

  wm.addParameter(&pHost);
  wm.addParameter(&pUser);
  wm.addParameter(&pTok);

  wm.autoConnect(wmApName, wmApPass);

  // Werte aus Portal übernehmen – aber leere Felder NICHT übernehmen
  const char* newHost = pHost.getValue();
  const char* newUser = pUser.getValue();
  const char* newTok  = pTok.getValue();

  bool hostProvided = (newHost && strlen(newHost) > 0);
  bool userProvided = (newUser && strlen(newUser) > 0);
  bool tokProvided  = (newTok  && strlen(newTok)  > 0);

  if (hostProvided) safeCopy(gitlabHost, sizeof(gitlabHost), newHost);
  else Serial.println("Hinweis: GitLab Host leer gelassen -> behalte bisherigen Wert.");

  if (userProvided) safeCopy(gitlabUsername, sizeof(gitlabUsername), newUser);
  else Serial.println("Hinweis: GitLab Username leer gelassen -> behalte bisherigen Wert.");

  if (tokProvided)  safeCopy(gitlabToken, sizeof(gitlabToken), newTok);
  else Serial.println("Hinweis: GitLab Token leer gelassen -> behalte bisherigen Wert.");

  // Nur speichern, wenn vollständig
  if (shouldSaveGitlabConfig) {
    if (strlen(gitlabHost) == 0 || strlen(gitlabToken) == 0 || strlen(gitlabUsername) == 0) {
      Serial.println("WARN: GitLab Config unvollständig (Host/Token/User) -> NICHT gespeichert.");
    } else {
      if (saveGitlabConfig()) Serial.println("GitLab config gespeichert.");
      else Serial.println("WARN: GitLab config konnte nicht gespeichert werden.");
    }
  }

  // Zeit
  configTzTime("CET-1CEST,M3.5.0/2,M10.5.0/3",
               "pool.ntp.org",
               "time.nist.gov");

  struct tm timeinfo;
  while (!getLocalTime(&timeinfo)) {
    delay(200);
    handleButtonLongPressReset();
  }

  Serial.println("WiFi connected");
  Serial.print("IP: "); Serial.println(WiFi.localIP());
  Serial.print("Hostname: "); Serial.println(deviceName);

  // Direkt beim Start einmal abfragen
  lastCheckMR = millis() - intervalMR;
}

void loop() {
  handleButtonLongPressReset();

  unsigned long now = millis();

  if ((unsigned long)(now - lastCheckMR) >= intervalMR) {
    lastCheckMR = now;

    // "Ich hole Daten"-Hinweis (auch im Fehlerzustand erkennbar)
    activityBlinkRed(500, 600);

    MrResult assignee = getMRCount("assignee_username=" + String(gitlabUsername));
    MrResult reviewer = getReviewCountFiltered(); // <-- nur "unapproved"

    // latched pro Zyklus: Rot an, wenn irgendein Fehler in diesem Check auftritt
    bool anyError = (!assignee.ok() || !reviewer.ok());
    setRed(anyError);

    // Counts/LEDs nur aktualisieren, wenn ok
    if (assignee.ok()) assignedMRs = assignee.count;
    if (reviewer.ok()) reviewMRs   = reviewer.count;

    digitalWrite(LED_BLUE,  assignedMRs > 0 ? HIGH : LOW);
    digitalWrite(LED_GREEN, reviewMRs   > 0 ? HIGH : LOW);

    // Serial Status
    struct tm timeinfo;
    if (getLocalTime(&timeinfo)) {
      char buf[20];
      strftime(buf, sizeof(buf), "%d.%m.%Y %H:%M", &timeinfo);

      Serial.println("-------------------------------");
      Serial.println(buf);
      Serial.printf("Merge Requests:  %d (%s)\n", assignedMRs, assignee.ok() ? "ok" : "ERR");
      Serial.printf("Review Requests (unapproved): %d (%s)\n", reviewMRs, reviewer.ok() ? "ok" : "ERR");

      if (!assignee.ok()) {
        Serial.print("Assignee error: ");
        printMrError(assignee);
      }
      if (!reviewer.ok()) {
        Serial.print("Reviewer error: ");
        printMrError(reviewer);
      }
      // Serial.println("-------------------------------");
    }
  }
}

// =====================================================
// Zählung über Header X-Total (serienreif)
// =====================================================
static bool isAllDigits(const String& s) {
  if (s.length() == 0) return false;
  for (size_t i = 0; i < s.length(); i++) {
    if (!isdigit((unsigned char)s[i])) return false;
  }
  return true;
}

MrResult getMRCount(const String& query) {
  MrResult r;

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi lost, attempting reconnect...");
    WiFi.reconnect();
    unsigned long t = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t < 10000) {
      delay(200);
    }
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("Reconnect failed.");
      r.error = MrError::Wifi;
      return r;
    }
    Serial.println("Reconnected.");
  }

  BearSSL::WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;

  // per_page=1 -> minimaler Body, Count kommt aus X-Total
  String url = String(gitlabHost)
             + "/api/v4/merge_requests"
               "?scope=all"
               "&state=opened"
               "&per_page=1&"
             + query;

  if (!http.begin(client, url)) {
    r.error = MrError::Http;
    r.httpCode = -1;
    return r;
  }

  // X-Total einsammeln (muss vor GET passieren)
  const char* headerKeys[] = { "X-Total" };
  http.collectHeaders(headerKeys, 1);

  http.addHeader("PRIVATE-TOKEN", gitlabToken);

  int httpCode = http.GET();
  r.httpCode = httpCode;

  if (httpCode != HTTP_CODE_OK) {
    r.error = MrError::Http;
    http.end();
    return r;
  }

  String total = http.header("X-Total");
  http.end();

  if (!isAllDigits(total)) {
    r.error = MrError::Header;
    return r;
  }

  r.count = total.toInt();
  r.error = MrError::None;
  return r;
}

void printMrError(const MrResult& r) {
  switch (r.error) {
    case MrError::Wifi:
      Serial.println("WiFi disconnected");
      break;
    case MrError::Http:
      Serial.printf("HTTP error code: %d\n", r.httpCode);
      break;
    case MrError::Header:
      Serial.println("Missing/invalid X-Total header");
      break;
    default:
      Serial.println("None");
      break;
  }
}
