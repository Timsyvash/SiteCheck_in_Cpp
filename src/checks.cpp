// checks.ino — цикл перевірок кожні 30 хвилин.
//
// Жорстке правило стабільності ESP8266: хости перевіряються суворо послідовно,
// і кожен сокет (особливо TLS) повністю закривається перед переходом до наступного хоста.

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <memory>

#if USE_PING
#include <ESPping.h>
#endif

#include "common.h"

// ------------------------------------------------------------ http/https ---
static uint8_t checkWeb(const Host &h)
{
    std::unique_ptr<WiFiClient> client;
    if (h.type == TYPE_HTTPS)
    {
        WiFiClientSecure *sec = new WiFiClientSecure();
        sec->setInsecure(); // без перевірки сертифіката — за задумом
        client.reset(sec);
    }
    else
    {
        client.reset(new WiFiClient());
    }
    client->setTimeout(HTTP_TIMEOUT_MS);

    // Спочатку HEAD; деякі сервери відхиляють його, тому у разі невдачі повтор через GET.
    for (uint8_t attempt = 0; attempt < 2; attempt++)
    {
        HTTPClient http;
        if (!http.begin(*client, h.target))
        {
            Serial.printf("[check] %s: bad url\n", h.name);
            return STATE_DOWN;
        }

        http.setTimeout(HTTP_TIMEOUT_MS);
        http.setReuse(false);
        http.setUserAgent(F("SiteCheck-ESP8266"));
        // 3xx вважається доступним станом, тож редиректи фіксуються, а не переходять далі.
        http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

        int code = (attempt == 0) ? http.sendRequest("HEAD") : http.GET();
        http.end();

        Serial.printf("[check] %s %s -> %d\n", attempt == 0 ? "HEAD" : "GET",
                      h.target, code);

        if (code >= 200 && code < 400)
            return STATE_UP;
        if (code >= 400)
        {
            // Реальна HTTP-помилка: один повтор через GET, після чого — DOWN.
            // Заміна в checkWeb() (checks_2.cpp) — не блокує loop() / webconfigTick()
            if (attempt == 0)
            {
                uint32_t waitStart = millis();
                while ((uint32_t)(millis() - waitStart) < 200UL)
                {
                    webconfigTick();
                    yield();
                }
                continue;
            }

            return STATE_DOWN;
        }
        // code <= 0 — помилка з'єднання/TLS; повтор через GET рідко допомагає, але
        // дешевий і рятує для серверів, які скидають HEAD без відповіді.
        // Заміна в checkWeb() (checks_2.cpp) — не блокує loop() / webconfigTick()
        if (attempt == 0)
        {
            uint32_t waitStart = millis();
            while ((uint32_t)(millis() - waitStart) < 200UL)
            {
                webconfigTick();
                yield();
            }
            continue;
        }

        return STATE_DOWN;
    }
    return STATE_DOWN;
}

// ------------------------------------------------------------------ ping ---
static uint8_t checkPing(const Host &h)
{
#if USE_PING
    IPAddress ip;
    if (!ip.fromString(h.target))
    {
        Serial.printf("[check] %s: bad ip\n", h.name);
        return STATE_DOWN;
    }
    bool ok = Ping.ping(ip, PING_COUNT);
    Serial.printf("[check] PING %s -> %s\n", h.target, ok ? "ok" : "fail");
    return ok ? STATE_UP : STATE_DOWN;
#else
    Serial.printf("[check] PING %s skipped (USE_PING=0)\n", h.target);
    return STATE_UNKNOWN;
#endif
}

uint8_t checkHost(const Host &h)
{
    return (h.type == TYPE_PING) ? checkPing(h) : checkWeb(h);
}

// ------------------------------------------------------------- прохід ----
// Раніше прохід був одним блокуючим циклом for, який заморожував веб-інтерфейс на весь
// час — до ~8 хвилин для 30 повільних хостів. Тепер він кооперативний: кожен
// checkTick() обробляє один хост і повертається, щоб loop() міг обслуговувати
// веб-сервер між хостами. Сокет усе одно один у момент часу; клієнт кожного хоста
// створюється й знищується в межах свого тіку.

static bool passActive = false;
static uint8_t passIndex = 0;
static bool passChanged = false;

bool checkPassActive() { return passActive; }

void checkStartPass()
{
    if (hostCount == 0)
    {
        Serial.println(F("[check] no hosts configured"));
        return;
    }
    passActive = true;
    passIndex = 0;
    passChanged = false;
    Serial.printf("[check] starting pass, heap=%u\n", ESP.getFreeHeap());
}

static void passFinish()
{
    passActive = false;
    Serial.printf("[check] pass done, heap=%u\n", ESP.getFreeHeap());
    if (passChanged)
    {
        hostsDirty = true;
        hostsSave(); // зберігати лише при змінах стану
    }
}

bool checkTick()
{
    if (!passActive)
        return false;

    // REMOVE, що прийшов посеред проходу, зменшує список, тому межа
    // перевіряється на кожному тіку, а не кешується.
    if (passIndex >= hostCount)
    {
        passFinish();
        return false;
    }

    Host &h = hosts[passIndex++];
    uint8_t result = checkHost(h);
    yield();

    if (result != STATE_UNKNOWN && result != h.state)
    {
        uint8_t previous = h.state;
        h.state = result;
        h.lastChange = (uint32_t)time(nullptr);
        passChanged = true;

        String body = String(h.name) + " (" + h.target + ") is " +
                      (result == STATE_UP ? "UP" : "DOWN");

        if (previous == STATE_UNKNOWN)
        {
            // Перший результат після завантаження або ADD: повідомляємо лише про збій.
            if (result == STATE_DOWN)
            {
                ntfyPublish(body, (String("DOWN: ") + h.name).c_str(),
                            "rotating_light", 4);
            }
        }
        else if (result == STATE_DOWN)
        {
            ntfyPublish(body, (String("DOWN: ") + h.name).c_str(),
                        "rotating_light", 4);
        }
        else
        {
            ntfyPublish(body, (String("Recovered: ") + h.name).c_str(),
                        "white_check_mark", 3);
        }
    }
    // Без змін: мовчимо.

    // Тут безпечно крутити веб-сервер: клієнт цього хоста вже знищено після
    // виходу з checkHost(), тож відкритих сокетів немає.
    serviceDelay(INTER_CHECK_DELAY_MS);

    if (passIndex >= hostCount)
        passFinish();
    return passActive;
}