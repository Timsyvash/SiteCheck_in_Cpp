// common.h — спільні типи, глобальні змінні та прототипи для кожної вкладки .ino.
#pragma once

#include <Arduino.h>
#include <time.h>

#include "config.h"

#define HOST_NAME_LEN 24 // включно з завершальним NUL
#define HOST_TARGET_LEN 96

enum HostState : uint8_t
{
    STATE_UNKNOWN = 0,
    STATE_UP = 1,
    STATE_DOWN = 2,
};

enum HostType : uint8_t
{
    TYPE_HTTPS = 0,
    TYPE_HTTP = 1,
    TYPE_PING = 2,
};

struct Host
{
    char name[HOST_NAME_LEN];
    char target[HOST_TARGET_LEN];
    uint8_t type;        // HostType
    uint8_t state;       // HostState
    uint32_t lastChange; // unix-час останньої зміни стану
};

// ------------------------------------------------------------ налаштування -----
// Усе користувацьке, що вводиться у веб-інтерфейсі та зберігається у /config.json.
// `provisioned` — індикатор: false означає відсутність придатного конфігу, тож пристрій
// піднімає точку доступу для налаштування замість моніторингу.
struct Settings
{
    String wifiSsid;
    String wifiPass;
    String hostname;
    String ntfyBase;
    String ntfyTopic;
    String ntfyToken;
    // Префікс, з якого має починатися кожна команда ntfy. Обов'язковий для ADD / REMOVE /
    // FACTORYRESET; коли порожній (конфіг до появи пароля), команди лише для читання
    // продовжують працювати без обмежень.
    String cmdSecret;
    // Логін для сторінки налаштувань. Навмисно відокремлений від cmdSecret: той
    // проходить через топік ntfy і не повинен також відкривати конфігурацію.
    String adminPass;
    String tz;
    uint16_t checkIntervalMin;
    uint16_t pollIntervalSec;
    uint8_t digestHour;
    uint8_t digestMinute;
    uint8_t rebootHour;
    uint8_t rebootMinute;
    bool provisioned;
};

extern Settings g_settings;

// Ім'я користувача в парі з Settings::adminPass на сторінці налаштувань.
#define ADMIN_USER "admin"

void settingsLoad();
bool settingsSave();
void settingsClear();
// Видаляє /config.json, але залишає g_settings в ОЗП, щоб відповідь на FACTORYRESET
// ще могла піти в топік до перезапуску. Хости та стан опитування зберігаються.
void settingsErase();

inline uint32_t checkIntervalMs()
{
    return (uint32_t)g_settings.checkIntervalMin * 60UL * 1000UL;
}
inline uint32_t pollIntervalMs()
{
    return (uint32_t)g_settings.pollIntervalSec * 1000UL;
}

// ----------------------------------------------------------- веб-конфігурація -----
// Портал налаштування: без логіна, бо доступний лише коли ще нічого захищати
// (неналаштований пристрій) або при фізичному доступі (кнопка FLASH під час завантаження).
void webconfigRunSetupPortal(); // блокує до збереження конфігу (перезавантажує)
void webconfigBeginSTA();       // сервер налаштувань на локальній IP
void webconfigBeginAP();        // SoftAP + captive portal, неблокуючий
void webconfigStopAP();         // вимкнути AP після відновлення STA
void webconfigTick();           // викликати з loop()
bool webconfigIsAP();
String webconfigIp();
String webconfigApSsid();

// Команди, буферизовані під час опитування, виконуються після закриття сокета.
// Знаходяться тут, бо збирач Arduino піднімає прототипи функцій над тілом кожного .ino.
#define MAX_PENDING_CMDS 8

struct PendingCmd
{
    String body;
    uint32_t time;
    char id[24];
};

// ------------------------------------------------------------- глобальні -----
extern Host hosts[MAX_HOSTS];
extern uint8_t hostCount;
extern bool hostsDirty;      // список у пам'яті відрізняється від hosts.json
extern uint32_t lastCmdTime; // unix-час останньої обробленої команди
extern char lastCmdId[24];   // ID повідомлення ntfy останньої обробленої команди
extern int lastDigestDay;    // tm_yday, за який востаннє надсилався дайджест

// ------------------------------------------------------------- сховище -----
void storageBegin();
bool hostsLoad();
bool hostsSave();
void hostsSaveIfDirty();
bool stateLoad();
bool stateSave();

// ---------------------------------------------------------------- ntfy -----
bool ntfyPublish(const String &body, const char *title, const char *tags,
                 int priority);
void ntfyPollCommands();

// ------------------------------------------------------------ команди -----
void handleCommand(const String &body, uint32_t msgTime);
// Істина після того, як FACTORYRESET стер конфіг. Цикл опитування спочатку зберігає
// курсор — щоб команда не повторилася — а потім перезапускає у режим налаштування.
bool cmdRestartPending();
int findHost(const char *name);
bool parseTarget(const String &input, uint8_t &type, char *out, size_t outLen);

// -------------------------------------------------------------- перевірки -----
// Прохід кооперативний: один хост за виклик checkTick(), щоб веб-сервер
// обслуговувався між хостами, а не зависав на весь прохід.
void checkStartPass();
bool checkTick();
bool checkPassActive();
uint8_t checkHost(const Host &h);

// -------------------------------------------------------------- звіти -----
String buildStatusReport();
void sendDigest();

// --------------------------------------------------------------- утиліти -----
// delay(), який не дає веб-серверу підвисати. Безпечно викликати лише коли немає
// відкритого сокета ntfy/check — див. примітку в serviceDelay().
void serviceDelay(uint32_t ms);
String settingsUrl();
const char *stateName(uint8_t state);
const char *typeName(uint8_t type);
bool timeIsValid();
void sanitizeText(String &s);