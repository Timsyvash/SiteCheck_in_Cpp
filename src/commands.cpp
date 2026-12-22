// commands.ino — протокол ADD / REMOVE / STATUS, який зчитується з топіка команд.
//
//   <пароль> ADD|Name1|target1;Name2|target2;...
//   <пароль> REMOVE|Name1;Name2;...
//   <пароль> STATUS
//   <пароль> FACTORYRESET
//
// Пароль звіряється без урахування регістру, щоб автозаміна на телефоні
// не заблокувала доступ, а повідомлення без нього ігнорується мовчки. ADD,
// REMOVE і FACTORYRESET ЗАВЖДИ вимагають пароль: на конфігу, створеному до
// появи пароля, STATUS усе ще працює без нього, але змінювати нічого не можна —
// топіки ntfy.sh публічні, тому відкритий топік залишається лише для читання.

#include "common.h"

// --------------------------------------------------------------- допоміжні ---
static bool isIPv4(const String &s)
{
    int octets = 0, value = 0, digits = 0;
    for (size_t i = 0; i <= s.length(); i++)
    {
        char c = (i < s.length()) ? s[i] : '.';
        if (c >= '0' && c <= '9')
        {
            if (++digits > 3)
                return false;
            value = value * 10 + (c - '0');
            if (value > 255)
                return false;
        }
        else if (c == '.')
        {
            if (digits == 0)
                return false;
            octets++;
            value = 0;
            digits = 0;
        }
        else
        {
            return false;
        }
    }
    return octets == 4;
}

int findHost(const char *name)
{
    for (uint8_t i = 0; i < hostCount; i++)
    {
        if (strcasecmp(hosts[i].name, name) == 0)
            return i;
    }
    return -1;
}

// Застосовує правила розбору цілей із plan.md.
bool parseTarget(const String &input, uint8_t &type, char *out, size_t outLen)
{
    String t = input;
    t.trim();
    if (t.length() == 0)
        return false;

    if (isIPv4(t))
    {
        type = TYPE_PING;
    }
    else if (t.startsWith("http://"))
    {
        type = TYPE_HTTP;
    }
    else if (t.startsWith("https://"))
    {
        type = TYPE_HTTPS;
    }
    else
    {
        if (t.indexOf('.') < 0 && t != "localhost")
            return false; // не хост
        type = TYPE_HTTPS;
        t = "https://" + t;
    }

    if (t.length() >= outLen)
        return false;
    strlcpy(out, t.c_str(), outLen);
    return true;
}

static void appendList(String &dst, const String &item)
{
    if (dst.length())
        dst += F(", ");
    dst += item;
}

static bool s_restartPending = false;

bool cmdRestartPending() { return s_restartPending; }

// ------------------------------------------------------------------- ADD ---
static void cmdAdd(const String &args, String &reply)
{
    String added, exists, full, bad;
    int start = 0;
    bool changed = false;

    while (start <= (int)args.length())
    {
        int sep = args.indexOf(';', start);
        String entry = (sep < 0) ? args.substring(start) : args.substring(start, sep);
        start = (sep < 0) ? args.length() + 1 : sep + 1;

        entry.trim();
        if (entry.length() == 0)
            continue;

        int pipe = entry.indexOf('|');
        if (pipe < 0)
        {
            appendList(bad, entry);
            continue;
        }

        String name = entry.substring(0, pipe);
        String target = entry.substring(pipe + 1);
        sanitizeText(name);
        sanitizeText(target);

        if (name.length() == 0 || target.length() == 0)
        {
            appendList(bad, entry);
            continue;
        }
        if (name.length() >= HOST_NAME_LEN)
            name = name.substring(0, HOST_NAME_LEN - 1);

        if (findHost(name.c_str()) >= 0)
        {
            appendList(exists, name);
            continue;
        }
        if (hostCount >= MAX_HOSTS)
        {
            appendList(full, name);
            continue;
        }

        Host &h = hosts[hostCount];
        memset(&h, 0, sizeof(h));
        if (!parseTarget(target, h.type, h.target, sizeof(h.target)))
        {
            appendList(bad, name + "|" + target);
            continue;
        }
        strlcpy(h.name, name.c_str(), sizeof(h.name));
        h.state = STATE_UNKNOWN; // перша перевірка вирішує, без сповіщення про unknown
        h.lastChange = (uint32_t)time(nullptr);
        hostCount++;
        changed = true;

        appendList(added, name + " (" + h.target + ")");
    }

    if (changed)
    {
        hostsDirty = true;
        hostsSave();
    }

    if (added.length())
        reply += "Added: " + added + "\n";
    if (exists.length())
        reply += "Already present: " + exists + "\n";
    if (full.length())
        reply += "Skipped, " + String(MAX_HOSTS) +
                 "-host limit reached: " + full + "\n";
    if (bad.length())
        reply += "Could not parse: " + bad + "\n";
    if (reply.length() == 0)
        reply = F("ADD: nothing to do\n");
    reply += String(hostCount) + "/" + String(MAX_HOSTS) + " hosts";
}

// ---------------------------------------------------------------- REMOVE ---
static void cmdRemove(const String &args, String &reply)
{
    String removed, unknown;
    int start = 0;
    bool changed = false;

    while (start <= (int)args.length())
    {
        int sep = args.indexOf(';', start);
        String name = (sep < 0) ? args.substring(start) : args.substring(start, sep);
        start = (sep < 0) ? args.length() + 1 : sep + 1;

        sanitizeText(name);
        if (name.length() == 0)
            continue;

        int idx = findHost(name.c_str());
        if (idx < 0)
        {
            appendList(unknown, name);
            continue;
        }

        appendList(removed, hosts[idx].name);
        for (uint8_t i = idx; i + 1 < hostCount; i++)
            hosts[i] = hosts[i + 1];
        hostCount--;
        changed = true;
    }

    if (changed)
    {
        hostsDirty = true;
        hostsSave();
    }

    if (removed.length())
        reply += "Removed: " + removed + "\n";
    if (unknown.length())
        reply += "Unknown name: " + unknown + "\n";
    if (reply.length() == 0)
        reply = F("REMOVE: nothing to do\n");
    reply += String(hostCount) + "/" + String(MAX_HOSTS) + " hosts";
}

// ------------------------------------------------------------- диспетчер --
void handleCommand(const String &body, uint32_t msgTime)
{
    (void)msgTime;

    String msg = body;
    msg.trim();
    if (msg.length() == 0)
        return;

    // --- перевірка пароля --------------------------------------------------
    String secret = g_settings.cmdSecret;
    secret.trim();
    if (secret.length())
    {
        int sp = 0;
        while (sp < (int)msg.length() && msg[sp] != ' ' && msg[sp] != '\t')
            sp++;
        if (!msg.substring(0, sp).equalsIgnoreCase(secret))
        {
            // Текст не логується: невдала спроба не має потрапляти з паролем у serial-лог.
            Serial.println(F("[cmd] ignored: missing or wrong passphrase"));
            return;
        }
        msg = msg.substring(sp);
        msg.trim();
        if (msg.length() == 0)
            return;
    }

    // Команда закінчується на першому '|' АБО першому пробілі — що раніше,
    // щоб працювали і "ADD|Name|target", і природніше "ADD Name|target".
    // Розбір лише по '|' сприймав би "ADD FileServer | 1.2.3.4" як команду
    // "ADD FileServer" і відхиляв би весь рядок.
    int cut = -1;
    for (unsigned int i = 0; i < msg.length(); i++)
    {
        char c = msg[i];
        if (c == '|' || c == ' ' || c == '\t')
        {
            cut = (int)i;
            break;
        }
    }

    String verb = (cut < 0) ? msg : msg.substring(0, cut);
    String args = (cut < 0) ? String("") : msg.substring(cut + 1);
    verb.trim();
    verb.toUpperCase();

    // Якщо команду відділив пробіл, далі може йти '|' — зберігаємо підтримку
    // "ADD | Name | target", яка вже використовується.
    args.trim();
    if (args.startsWith("|"))
        args = args.substring(1);

    Serial.printf("[cmd] %s\n", msg.c_str());

    String reply;
    if (!secret.length() && (verb == "ADD" || verb == "REMOVE" || verb == "DEL" ||
                             verb == "DELETE" || verb == "FACTORYRESET"))
    {
        reply = F("Set a command passphrase on the settings page before changing "
                  "hosts or using FACTORYRESET.\nSettings: ");
        reply += settingsUrl();
        ntfyPublish(reply, "Passphrase required", "lock", 3);
    }
    else if (verb == "ADD")
    {
        cmdAdd(args, reply);
        ntfyPublish(reply, "ADD", "heavy_plus_sign", 2);
    }
    else if (verb == "REMOVE" || verb == "DEL" || verb == "DELETE")
    {
        cmdRemove(args, reply);
        ntfyPublish(reply, "REMOVE", "heavy_minus_sign", 2);
    }
    else if (verb == "STATUS")
    {
        // Адреса налаштувань додається сюди, щоб її завжди можна було дістати з
        // телефону без serial-консолі чи останнього повідомлення про завантаження.
        String rep = buildStatusReport();
        rep += F("\n");
        rep += settingsUrl();
        ntfyPublish(rep, "Status", "clipboard", 2);
    }
    else if (verb == "FACTORYRESET")
    {
        // Конфіг в ОЗП не чіпається, тому відповідь нижче ще встигне піти в
        // топік. Викликаючий код перезапустить пристрій після збереження курсора.
        settingsErase();
        s_restartPending = true;
        reply = F("Settings cleared (monitored hosts kept). Rebooting into setup "
                  "mode — join the \"");
        reply += webconfigApSsid();
        reply += F("\" Wi-Fi to reconfigure.");
        ntfyPublish(reply, "Factory reset", "warning", 4);
    }
    else
    {
        reply = "Unknown command: " + verb +
                "\nExpected ADD|Name|target;... , REMOVE|Name;... , STATUS or "
                "FACTORYRESET";
        ntfyPublish(reply, "Bad command", "warning", 3);
    }
}