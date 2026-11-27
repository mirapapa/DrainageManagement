// 送信専用タスク。サーバ(profarm-server)への HTTPS POST は、このタスクだけが行う。
//  - センサのタスクが入れたキューを読み、RAM のリングバッファ(60分ぶん)に積む
//  - 切断中の値は残し、復旧後に、正しい時刻のままバッチで送る(1回500件まで)
//  - 接続・応答のタイムアウトを明示。送信タスクも Task WDT に入れる
//  - TLS は証明書バンドルで検証する(setInsecure は使わない)
//  - トークン・URL は、ログ(LCD・TCP 4444・シリアル)に出さない
#include "common.h"
#include <ArduinoJson.h>

// フレームワークに含まれる証明書バンドル(Arduino-ESP32 2.x の標準の使い方)
extern const uint8_t x509_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");

#define RING_SIZE 60          // 60分ぶん(1分に1件)
#define MAX_BATCH 500         // 1回の POST の上限(サーバの上限)
#define CONNECT_TIMEOUT_MS 5000
#define HANDSHAKE_TIMEOUT_S 8
#define RESPONSE_TIMEOUT_MS 8000
#define HEARTBEAT_INTERVAL_MS 60000UL
#define BACKOFF_MIN_MS 5000UL
#define BACKOFF_MAX_MS 300000UL
#define RETRY_AFTER_DEFAULT_S 60
#define RETRY_AFTER_MAX_S 300

// --- リングバッファ(このタスクだけが触る) ---
static DrainSample ring[RING_SIZE];
static size_t ringHead = 0;
static size_t ringCount = 0;

static void ringPush(const DrainSample &s)
{
    if (ringCount == RING_SIZE)
    {
        // 満杯なら一番古いものを捨てる
        ringHead = (ringHead + 1) % RING_SIZE;
        ringCount--;
        logprintln("[SEND] バッファ満杯: 最古の1件を破棄");
    }
    ring[(ringHead + ringCount) % RING_SIZE] = s;
    ringCount++;
}

static const DrainSample &ringAt(size_t i) { return ring[(ringHead + i) % RING_SIZE]; }

static void ringPop(size_t n)
{
    if (n > ringCount)
        n = ringCount;
    ringHead = (ringHead + n) % RING_SIZE;
    ringCount -= n;
}

// --- LCD 用の送信状態(書くのはこのタスクだけ。32bit の読み書きは分割されない) ---
static volatile SendStatus gStatus = SEND_WAIT;
static volatile time_t gLastOk = 0;
static volatile uint16_t gBuffered = 0;

SendInfo getSendInfo()
{
    SendInfo i;
    i.status = gStatus;
    i.lastOk = gLastOk;
    i.buffered = gBuffered;
    return i;
}

// --- 状態 ---
static bool authFailed = false;      // 401 になったら送信を止める
static bool firmwareVerified = false; // 最初の 200 で OTA のロールバックを取り消す
static uint32_t backoffMs = 0;
static uint32_t nextAttemptMs = 0;
static uint32_t nextHeartbeatMs = 0;

static bool reached(uint32_t now, uint32_t target) { return (int32_t)(now - target) >= 0; }

// UTC epoch → "2026-11-28T10:01:00+09:00"(JST 固定。TZ の設定に依存しない)
static String isoJst(time_t t)
{
    time_t j = t + 9 * 3600;
    struct tm tm;
    gmtime_r(&j, &tm);
    char b[32];
    snprintf(b, sizeof(b), "%04d-%02d-%02dT%02d:%02d:%02d+09:00",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return String(b);
}

static const char *resetReasonShort()
{
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON:
        return "POWERON";
    case ESP_RST_SW:
        return "SW";
    case ESP_RST_PANIC:
        return "PANIC";
    case ESP_RST_INT_WDT:
        return "INT_WDT";
    case ESP_RST_TASK_WDT:
        return "TASK_WDT";
    case ESP_RST_WDT:
        return "WDT";
    case ESP_RST_DEEPSLEEP:
        return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:
        return "BROWNOUT";
    default:
        return "UNKNOWN";
    }
}

static String buildMeasurementsJson(size_t n)
{
    JsonDocument doc;
    JsonArray arr = doc["samples"].to<JsonArray>();
    for (size_t i = 0; i < n; i++)
    {
        const DrainSample &s = ringAt(i);
        JsonObject o = arr.add<JsonObject>();
        o["at"] = isoJst(s.at);
        JsonObject v = o["values"].to<JsonObject>();
        if (s.samples > 0)
        {
            v["DRN_DistanceMm"] = roundf(s.median * 10.0f) / 10.0f;
            v["DRN_DistanceMmMin"] = roundf(s.minv * 10.0f) / 10.0f;
            v["DRN_DistanceMmMax"] = roundf(s.maxv * 10.0f) / 10.0f;
        }
        else
        {
            // 有効なエコーがなく測れなかった(0 とは区別される)
            v["DRN_DistanceMm"] = nullptr;
            v["DRN_DistanceMmMin"] = nullptr;
            v["DRN_DistanceMmMax"] = nullptr;
        }
        v["DRN_Samples"] = s.samples;
    }
    String body;
    serializeJson(doc, body);
    return body;
}

static String buildHeartbeatJson()
{
    JsonDocument doc;
    doc["at"] = isoJst(time(NULL));
    JsonObject d = doc["device"].to<JsonObject>();
    d["version"] = SYSTEM_VERSION;
    d["uptime_s"] = (uint32_t)(millis() / 1000);
    d["rssi"] = WiFi.RSSI();
    d["reset_reason"] = resetReasonShort();
    d["buffered"] = (uint32_t)ringCount;
    d["free_heap"] = (uint32_t)ESP.getFreeHeap();
    String body;
    serializeJson(doc, body);
    return body;
}

// POST する。戻り値は HTTP ステータス、または負の値(接続・タイムアウトなどの失敗)。
static int postJson(const char *path, const String &body, String &resp, uint32_t &retryAfterS)
{
    static const String base = []()
    {
        String u = String(DEVICE_URL);
        while (u.endsWith("/"))
            u.remove(u.length() - 1);
        return u;
    }();
    String url = base + path;

    WiFiClient plain;
    WiFiClientSecure secure;
    HTTPClient http;

    bool ok;
    if (url.startsWith("https://"))
    {
        secure.setCACertBundle(x509_crt_bundle_start); // 検証する
        secure.setHandshakeTimeout(HANDSHAKE_TIMEOUT_S);
        secure.setTimeout(RESPONSE_TIMEOUT_MS / 1000);
        ok = http.begin(secure, url);
    }
    else
    {
        // 開発用(LAN 内の http)。本番は https
        ok = http.begin(plain, url);
    }
    if (!ok)
    {
        return HTTPC_ERROR_CONNECTION_REFUSED;
    }

    http.setConnectTimeout(CONNECT_TIMEOUT_MS);
    http.setTimeout(RESPONSE_TIMEOUT_MS);
    http.setReuse(false);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
    const char *keys[] = {"Retry-After"};
    http.collectHeaders(keys, 1);

    int code = http.POST(body);
    retryAfterS = RETRY_AFTER_DEFAULT_S;
    if (code > 0)
    {
        resp = http.getString();
        String ra = http.header("Retry-After");
        if (ra.length() > 0)
        {
            long v = ra.toInt();
            if (v >= 1)
                retryAfterS = (uint32_t)min(v, (long)RETRY_AFTER_MAX_S);
        }
    }
    else
    {
        logprintln("[SEND] 通信失敗: " + http.errorToString(code));
    }
    http.end();
    return code;
}

static void onFirstSuccess()
{
    if (!firmwareVerified)
    {
        firmwareVerified = true;
        // 新版が WiFi・NTP・測定・サーバ送信まで動いたので、OTA のロールバックを取り消す
        verifyFirmware();
    }
}

// 結果を状態に反映する。isMeasure のときだけバッファ(n 件)を触り、LCD の状態を更新する
static void handleResult(int code, uint32_t retryAfterS, bool isMeasure, size_t n, const String &resp)
{
    uint32_t now = millis();
    const char *what = isMeasure ? "measurements" : "heartbeat";

    if (code == 200)
    {
        backoffMs = 0;
        nextAttemptMs = now;
        if (isMeasure)
        {
            ringPop(n);
            gStatus = SEND_OK;
            gLastOk = time(NULL);

            JsonDocument doc;
            if (deserializeJson(doc, resp) == DeserializationError::Ok)
            {
                int rejected = doc["rejected"].size();
                logprintln("[SEND] 200 " + String(what) + " n=" + String(n) + " accepted=" + String(doc["accepted"] | 0) +
                           " duplicated=" + String(doc["duplicated"] | 0) + " rejected=" + String(rejected) +
                           " server_time=" + String(doc["server_time"] | "?"));
                for (int i = 0; i < rejected && i < 5; i++)
                {
                    logprintln("[SEND]   rejected: " + String(doc["rejected"][i]["at"] | "?") + " " +
                               String(doc["rejected"][i]["reason"] | "?"));
                }
            }
            else
            {
                logprintln("[SEND] 200 " + String(what) + " n=" + String(n));
            }
        }
        onFirstSuccess();
    }
    else if (code == 429)
    {
        nextAttemptMs = now + retryAfterS * 1000UL;
        if (isMeasure)
            gStatus = SEND_RATE_LIMIT;
        logprintln("[SEND] 429 " + String(what) + " Retry-After=" + String(retryAfterS) + "s");
    }
    else if (code == 401)
    {
        // トークンが無効。再送しない(設定を直して書き込み直すまで直らない)
        authFailed = true;
        gStatus = SEND_AUTH_ERR;
        logprintln("[SEND] 401 トークンが無効です。送信を停止します(測定と LCD は続けます)");
    }
    else if (code >= 400 && code < 500)
    {
        // 400 など。同じ内容を送り続けない
        if (isMeasure)
        {
            ringPop(n);
            gStatus = SEND_BAD_REQUEST;
        }
        logprintln("[SEND] " + String(code) + " " + String(what) + " が拒否されました" + (isMeasure ? "(" + String(n) + "件を破棄)" : ""));
    }
    else
    {
        // 5xx・タイムアウト・接続失敗: バッファに残し、バックオフして再送
        backoffMs = (backoffMs == 0) ? BACKOFF_MIN_MS : min((uint32_t)(backoffMs * 2), (uint32_t)BACKOFF_MAX_MS);
        nextAttemptMs = now + backoffMs;
        if (isMeasure)
            gStatus = SEND_NET_ERR;
        logprintln("[SEND] 失敗 code=" + String(code) + " " + String(what) + " → " + String(backoffMs / 1000) + "秒後に再送");
    }
}

void sender_Task(void *pvParameters)
{
    logprintln("sender_Task START!!");
    watchdog_subscribe_task("SENDER_TASK");

    nextAttemptMs = millis();
    nextHeartbeatMs = millis();

    while (true)
    {
        watchdog_reset();

        // 1. キューを空にして、リングバッファに積む
        DrainSample s;
        while (xQueueReceive(sampleQueue, &s, 0) == pdTRUE)
        {
            ringPush(s);
        }
        gBuffered = (uint16_t)ringCount;

        if (authFailed)
        {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        bool online = (WiFi.status() == WL_CONNECTED) && isTimeValid();
        if (!online)
        {
            if (gStatus != SEND_WAIT)
                gStatus = SEND_NET_ERR;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // 2. 測定値の送信(バッファに残っていれば、復旧後もここでまとめて送る)
        if (ringCount > 0 && reached(millis(), nextAttemptMs))
        {
            size_t n = min(ringCount, (size_t)MAX_BATCH);
            String body = buildMeasurementsJson(n);
            String resp;
            uint32_t retryAfterS = 0;
            int code = postJson("/device/v1/measurements", body, resp, retryAfterS);
            watchdog_reset();
            handleResult(code, retryAfterS, true, n, resp);
            gBuffered = (uint16_t)ringCount;
        }

        // 3. ハートビート(60秒ごと。測定の送信が失敗してバックオフ中は送らない)
        if (!authFailed && reached(millis(), nextHeartbeatMs) && reached(millis(), nextAttemptMs))
        {
            nextHeartbeatMs = millis() + HEARTBEAT_INTERVAL_MS;
            String body = buildHeartbeatJson();
            String resp;
            uint32_t retryAfterS = 0;
            int code = postJson("/device/v1/heartbeat", body, resp, retryAfterS);
            watchdog_reset();
            handleResult(code, retryAfterS, false, 0, resp);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
