// ntfy — публікація звітів та опитування команд по HTTP/HTTPS.

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <ArduinoJson.h>
#include <memory>

#include "common.h"

static bool ntfyUsesTls()
{
    return g_settings.ntfyBase.startsWith("https://");
}

static WiFiClient *ntfyNewClient()
{
    if (ntfyUsesTls())
    {
        WiFiClientSecure *sec = new WiFiClientSecure();
        sec->setInsecure();
        return sec;
    }
    return new WiFiClient();
}

static bool publishOnce(const String &body, const char *title,
                        const char *tags, int priority)
{
    std::unique_ptr<WiFiClient> client(ntfyNewClient());
    HTTPClient http;

    String url = g_settings.ntfyBase + "/" + g_settings.ntfyTopic;
    if (!http.begin(*client, url))
    {
        Serial.println(F("[ntfy] begin() failed"));
        return false;
    }

    String tagList = (tags && tags[0]) ? String(tags) + "," + NTFY_DEVICE_TAG
                                       : String(NTFY_DEVICE_TAG);

    http.setTimeout(NTFY_TIMEOUT_MS);
    http.setReuse(false);
    http.setUserAgent(F("SiteCheck-ESP8266"));
    http.addHeader(F("Content-Type"), F("text/plain; charset=utf-8"));
    if (title && title[0])
        http.addHeader(F("Title"), title);
    http.addHeader(F("Tags"), tagList);
    if (priority > 0)
        http.addHeader(F("Priority"), String(priority));
    if (g_settings.ntfyToken.length())
    {
        http.addHeader(F("Authorization"), String(F("Bearer ")) + g_settings.ntfyToken);
    }

    int code = http.POST((uint8_t *)body.c_str(), body.length());
    http.end();

    if (code != HTTP_CODE_OK)
    {
        Serial.printf("[ntfy] publish failed, code=%d\n", code);
        return false;
    }
    return true;
}

bool ntfyPublish(const String &body, const char *title, const char *tags,
                 int priority)
{
    if (WiFi.status() != WL_CONNECTED)
        return false;

    if (publishOnce(body, title, tags, priority))
        return true;

    serviceDelay(1000);
    return publishOnce(body, title, tags, priority);
}

static int fetchCommands(const String &since, PendingCmd *out, uint8_t &count,
                         char *cursorId, uint32_t &cursorTime)
{
    std::unique_ptr<WiFiClient> client(ntfyNewClient());
    HTTPClient http;

    String url = g_settings.ntfyBase + "/" + g_settings.ntfyTopic +
                 "/json?poll=1&since=" + since;
    if (!http.begin(*client, url))
        return -1;

    http.setTimeout(NTFY_TIMEOUT_MS);
    http.setReuse(false);
    http.setUserAgent(F("SiteCheck-ESP8266"));
    if (g_settings.ntfyToken.length())
    {
        http.addHeader(F("Authorization"), String(F("Bearer ")) + g_settings.ntfyToken);
    }

    int code = http.GET();
    if (code != HTTP_CODE_OK)
    {
        http.end();
        return code;
    }

    WiFiClient *stream = http.getStreamPtr();
    if (!stream)
    {
        http.end();
        return code;
    }
    stream->setTimeout(2000);

    uint32_t start = millis();
    while ((http.connected() || stream->available()) &&
           (uint32_t)(millis() - start) < NTFY_TIMEOUT_MS &&
           count < MAX_PENDING_CMDS)
    {
        if (!stream->available())
        {
            uint32_t waitStart = millis();
            while (!stream->available() &&
                   (uint32_t)(millis() - waitStart) < 10UL)
            {
                yield();
            }
            continue;
        }

        String line = stream->readStringUntil('\n');
        line.trim();
        yield();
        if (line.length() < 2)
            continue;

#if ARDUINOJSON_VERSION_MAJOR >= 7
        JsonDocument doc;
#else
        DynamicJsonDocument doc(1024);
#endif
        if (deserializeJson(doc, line))
            continue;

        const char *event = doc["event"] | "";
        if (strcmp(event, "message") != 0)
            continue;

        const char *id = doc["id"] | "";
        uint32_t ts = doc["time"] | 0UL;
        const char *msg = doc["message"] | "";
        if (!id[0])
            continue;

        strlcpy(cursorId, id, 24);
        cursorTime = ts;

        if (!msg[0])
            continue;

        bool own = false;
        JsonArrayConst msgTags = doc["tags"];
        for (JsonVariantConst t : msgTags)
        {
            const char *s = t.as<const char *>();
            if (s && strcmp(s, NTFY_DEVICE_TAG) == 0)
            {
                own = true;
                break;
            }
        }
        if (own)
            continue;

        if (ts < lastCmdTime)
            continue;
        if (lastCmdId[0] && !strcmp(id, lastCmdId))
            continue;

        out[count].body = msg;
        out[count].time = ts;
        strlcpy(out[count].id, id, sizeof(out[count].id));
        count++;
    }

    http.end();
    return code;
}

void ntfyPollCommands()
{
    if (WiFi.status() != WL_CONNECTED)
        return;

    PendingCmd pending[MAX_PENDING_CMDS];
    uint8_t count = 0;
    int code = -1;
    char cursorId[24] = "";
    uint32_t cursorTime = 0;
    uint32_t started = millis();

    if (lastCmdId[0])
    {
        code = fetchCommands(lastCmdId, pending, count, cursorId, cursorTime);
    }
    if (code != HTTP_CODE_OK)
    {
        count = 0;
        cursorId[0] = '\0';
        String since = lastCmdTime
                           ? String(lastCmdTime)
                           : String(g_settings.pollIntervalSec / 60UL + 1UL) + "m";
        code = fetchCommands(since, pending, count, cursorId, cursorTime);
    }

    if (code != HTTP_CODE_OK)
    {
        Serial.printf("[ntfy] poll failed, code=%d (%lums)\n", code,
                      (unsigned long)(millis() - started));
        return;
    }

    Serial.printf("[ntfy] poll ok in %lums, %u cmd, heap=%u\n",
                  (unsigned long)(millis() - started), count, ESP.getFreeHeap());
    if (count)
    {
        Serial.printf("[ntfy] %u command(s) received\n", count);

        for (uint8_t i = 0; i < count; i++)
        {
            handleCommand(pending[i].body, pending[i].time);
            if (pending[i].time > lastCmdTime)
                lastCmdTime = pending[i].time;
            strlcpy(lastCmdId, pending[i].id, sizeof(lastCmdId));
            stateSave();
            yield();

            if (cmdRestartPending())
            {
                Serial.println(F("[sys] factory reset — restarting into setup"));
                hostsSaveIfDirty();
                uint32_t rstStart = millis();
                while ((uint32_t)(millis() - rstStart) < 500UL)
                {
                    yield();
                }
                ESP.restart();
            }
        }
    }

    if (cursorId[0] && strcmp(cursorId, lastCmdId) != 0)
    {
        strlcpy(lastCmdId, cursorId, sizeof(lastCmdId));
        if (cursorTime > lastCmdTime)
            lastCmdTime = cursorTime;
        stateSave();
    }
}