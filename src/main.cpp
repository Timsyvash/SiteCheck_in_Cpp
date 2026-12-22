// SiteCheck — перевірка стану серверів на ESP8266, повністю керована через ntfy.

#include <ESP8266WiFi.h>
#include <time.h>

#include "common.h"

// ------------------------------------------------------------- глобальні -----
Host hosts[MAX_HOSTS];
uint8_t hostCount = 0;
bool hostsDirty = false;
uint32_t lastCmdTime = 0;
char lastCmdId[24] = "";
int lastDigestDay = -1;

static uint32_t lastCheckMs = 0;
static uint32_t lastPollMs = 0;
static uint32_t lastRetryMs = 0;
static uint32_t s_rebootAtMs = 0;
static bool s_rebootSaved = false;
static bool timeSynced = false;
static String s_lastIp;

static void waitMillisNonBlocking(uint32_t ms, bool tickWeb = false)
{
  uint32_t start = millis();
  while ((uint32_t)(millis() - start) < ms)
  {
    if (tickWeb)
      webconfigTick();
    yield();
  }
}

// -------------------------------------------------------------- допоміжні ----
const char *stateName(uint8_t state)
{
  switch (state)
  {
  case STATE_UP:
    return "up";
  case STATE_DOWN:
    return "down";
  default:
    return "unknown";
  }
}

const char *typeName(uint8_t type)
{
  switch (type)
  {
  case TYPE_HTTP:
    return "http";
  case TYPE_PING:
    return "ping";
  default:
    return "https";
  }
}

bool timeIsValid()
{
  return time(nullptr) > 1600000000UL;
}

void serviceDelay(uint32_t ms)
{
  uint32_t start = millis();
  do
  {
    webconfigTick();
    yield();
  } while ((uint32_t)(millis() - start) < ms);
}

String settingsUrl()
{
  String u = F("http://");
  u += webconfigIp();
  if (g_settings.hostname.length())
  {
    u += F(" (http://");
    u += g_settings.hostname;
    u += F(".local)");
  }
  return u;
}

void sanitizeText(String &s)
{
  s.trim();
  String out;
  out.reserve(s.length());
  for (size_t i = 0; i < s.length(); i++)
  {
    char c = s[i];
    if (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t')
      continue;
    if ((uint8_t)c < 0x20 || (uint8_t)c > 0x7E)
      continue;
    out += c;
  }
  out.trim();
  s = out;
}

// ----------------------------------------------------------------- wifi ----
static bool wifiConnect()
{
  if (WiFi.status() == WL_CONNECTED)
    return true;

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.hostname(g_settings.hostname);
  WiFi.begin(g_settings.wifiSsid.c_str(), g_settings.wifiPass.c_str());

  Serial.printf("[wifi] connecting to \"%s\"", g_settings.wifiSsid.c_str());
  uint32_t start = millis();
  uint32_t lastDot = start;
  while (WiFi.status() != WL_CONNECTED &&
         (uint32_t)(millis() - start) < WIFI_CONNECT_MS)
  {
    uint32_t nowMs = millis();
    if ((uint32_t)(nowMs - lastDot) >= 250UL)
    {
      lastDot = nowMs;
      Serial.print('.');
    }
    yield();
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.print(F("[wifi] connected, ip="));
    Serial.println(WiFi.localIP());
    return true;
  }
  Serial.println(F("[wifi] connect failed"));
  return false;
}

static void startApFallback()
{
  Serial.println(F("[wifi] falling back to setup AP, still retrying in background"));
  WiFi.mode(WIFI_AP_STA);
  webconfigBeginAP();
  lastRetryMs = millis();
}

static bool bootButtonPressed()
{
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
  Serial.println(F("[sys] press FLASH now to open the setup portal"));
  uint32_t start = millis();
  while ((uint32_t)(millis() - start) < BOOT_WINDOW_MS)
  {
    if (digitalRead(BOOT_BUTTON_PIN) == LOW)
      return true;
    yield();
  }
  return false;
}

// ------------------------------------------------------------------ ntp ----
static void ntpSync()
{
  configTime(g_settings.tz.c_str(), NTP_SERVER_1, NTP_SERVER_2);

  Serial.print(F("[ntp] syncing"));
  uint32_t start = millis();
  uint32_t lastDot = start;
  while (!timeIsValid() && (uint32_t)(millis() - start) < 15000UL)
  {
    uint32_t nowMs = millis();
    if ((uint32_t)(nowMs - lastDot) >= 250UL)
    {
      lastDot = nowMs;
      Serial.print('.');
    }
    webconfigTick();
    yield();
  }
  Serial.println();

  if (timeIsValid())
  {
    timeSynced = true;
    time_t now = time(nullptr);
    Serial.print(F("[ntp] "));
    Serial.print(ctime(&now));

    if (lastCmdTime == 0)
    {
      lastCmdTime = (uint32_t)now;
      stateSave();
    }
  }
  else
  {
    Serial.println(F("[ntp] no time yet"));
  }
}

// ------------------------------------------------------- задачі за розкладом --
static void runTimedJobs()
{
  if (!timeIsValid())
    return;

  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);

  if (lt.tm_hour == g_settings.digestHour &&
      lt.tm_min >= g_settings.digestMinute && lastDigestDay != lt.tm_yday)
  {
    lastDigestDay = lt.tm_yday;
    stateSave();
    sendDigest();
    hostsSave();
  }

  if (s_rebootAtMs == 0 &&
      lt.tm_hour == g_settings.rebootHour &&
      lt.tm_min == g_settings.rebootMinute &&
      millis() > (15UL * 60UL * 1000UL))
  {
    Serial.println(F("[sys] scheduled reboot"));
    hostsSaveIfDirty();
    stateSave();
    s_rebootSaved = true;
    s_rebootAtMs = millis() + 200UL;
  }
}

// ---------------------------------------------------------------- setup ----
void setup()
{
  Serial.begin(SERIAL_BAUD);
  waitMillisNonBlocking(200UL, false);

  Serial.println();
  Serial.println(F("\n[sys] SiteCheck v" SITECHECK_VERSION " starting"));
  Serial.print(F("[sys] reset reason: "));
  Serial.println(ESP.getResetReason());

  storageBegin();
  settingsLoad();
  stateLoad();
  hostsLoad();
  Serial.printf("[sys] %u host(s) loaded\n", hostCount);

  bool forced = g_settings.provisioned && bootButtonPressed();
  if (forced)
    Serial.println(F("[sys] FLASH pressed — forcing setup portal"));

  if (!g_settings.provisioned || forced)
  {
    webconfigRunSetupPortal();
  }

  if (wifiConnect())
  {
    webconfigBeginSTA();
  }
  else
  {
    startApFallback();
  }

  ntpSync();

  if (WiFi.status() == WL_CONNECTED && webconfigIsAP())
  {
    Serial.print(F("[wifi] connected during startup, ip="));
    Serial.println(WiFi.localIP());
    webconfigStopAP();
    WiFi.mode(WIFI_STA);
    webconfigBeginSTA();
  }

  s_lastIp = webconfigIp();

#if NOTIFY_ON_BOOT
  if (WiFi.status() == WL_CONNECTED)
  {
    String msg = F("SiteCheck booted, ");
    msg += hostCount;
    msg += F(" host(s) monitored (reset: ");
    msg += ESP.getResetReason();
    msg += F(")\nSettings: ");
    msg += settingsUrl();
    msg += F("\nFirmware: v" SITECHECK_VERSION);
    ntfyPublish(msg, "SiteCheck booted", "arrows_counterclockwise", 2);
  }
#endif

  lastCheckMs = millis() - (checkIntervalMs() - FIRST_CHECK_DELAY_MS);
  lastPollMs = millis();
}

// ----------------------------------------------------------------- loop ----
void loop()
{
  webconfigTick();

  if (s_rebootAtMs != 0)
  {
    if (!s_rebootSaved)
    {
      hostsSaveIfDirty();
      stateSave();
      s_rebootSaved = true;
    }
    if ((int32_t)(millis() - s_rebootAtMs) >= 0)
    {
      ESP.restart();
    }
    yield();
    return;
  }

  if (WiFi.status() != WL_CONNECTED)
  {
    if (!webconfigIsAP())
      startApFallback();
    if ((uint32_t)(millis() - lastRetryMs) >= WIFI_RETRY_MS)
    {
      lastRetryMs = millis();
      Serial.println(F("[wifi] retrying"));
      WiFi.begin(g_settings.wifiSsid.c_str(), g_settings.wifiPass.c_str());
    }
    yield();
    return;
  }

  if (webconfigIsAP())
  {
    Serial.print(F("[wifi] reconnected, ip="));
    Serial.println(WiFi.localIP());
    webconfigStopAP();
    WiFi.mode(WIFI_STA);
    webconfigBeginSTA();
  }

  if (!timeSynced)
    ntpSync();

  String ip = webconfigIp();
  if (ip != s_lastIp && ip != "0.0.0.0")
  {
    Serial.printf("[wifi] address changed %s -> %s\n", s_lastIp.c_str(),
                  ip.c_str());
    s_lastIp = ip;
    webconfigBeginSTA();
    String msg = F("Back online\nSettings: ");
    msg += settingsUrl();
    ntfyPublish(msg, "SiteCheck online", "satellite", 2);
  }

  if ((uint32_t)(millis() - lastPollMs) >= pollIntervalMs())
  {
    lastPollMs = millis();
    ntfyPollCommands();
  }
  else if (checkPassActive())
  {
    checkTick();
  }
  else if ((uint32_t)(millis() - lastCheckMs) >= checkIntervalMs())
  {
    lastCheckMs = millis();
    checkStartPass();
  }
  else
  {
    runTimedJobs();
    serviceDelay(5);
  }
}