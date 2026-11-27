#ifndef COMMON_H
#define COMMON_H

#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoOTA.h>
#include "esp_sntp.h"
#include <ArduinoOTA.h>
#include "esp_ota_ops.h"
#include <LiquidCrystal_I2C.h>
#include <ESPmDNS.h>

#define SYSTEM_NAME "排液管理システム"
#define SYSTEM_VERSION "2.0.0"

#if !defined(DEVICE_URL) || !defined(DEVICE_TOKEN)
#error "Define DEVICE_URL and DEVICE_TOKEN in private_settings.ini (see private_settings.ini.example)"
#endif

// 1分ぶんの測定結果(センサのタスク → 送信のタスク)
// samples == 0 は「有効なサンプルなし」(サーバへは距離を null で送る)
typedef struct
{
    time_t at;       // 窓の終わりの時刻(UTC epoch)
    float median;    // mm
    float minv;      // mm
    float maxv;      // mm
    uint8_t samples; // 有効サンプル数
} DrainSample;

// 送信状態(LCD 表示用)
typedef enum
{
    SEND_WAIT = 0,    // まだ成功も失敗もない
    SEND_OK,          // 最後の送信が成功
    SEND_NET_ERR,     // 切断・タイムアウト・5xx(再送待ち)
    SEND_RATE_LIMIT,  // 429
    SEND_BAD_REQUEST, // 400 など(バッファを捨てた)
    SEND_AUTH_ERR     // 401(送信を止めた)
} SendStatus;

typedef struct
{
    SendStatus status;
    time_t lastOk;      // 最後に成功した時刻(0 = なし)
    uint16_t buffered;  // 未送信の件数
} SendInfo;

// 再起動記録の構造体
typedef struct
{
    time_t timestamp;     // 再起動時刻
    uint8_t rebootReason; // 再起動理由（esp_reset_reason_t）
    char message[64];     // メッセージ
} RebootRecord;

// リングバッファ形式の再起動ログ
typedef struct
{
    RebootRecord records[10];  // 最大10件
    uint8_t writeIndex;        // 次に書き込む位置
    uint8_t recordCount;       // 現在の記録数
    uint32_t totalRebootCount; // 総再起動回数
} RebootLog;

// --- 全ての自作関数のプロトタイプ宣言 ---

// ログ関連
void logServer_task(void *pvParameters);
void logprintln(String log);
void logprintln(String log, bool historyFlg);
void logServersetup();
uint nextnum(uint num);
uint prevnum(uint num);
String getHistoryData();
String getSystemTimeStr();

// ネットワーク関連
void ntp_setup();
int wifisetup();
void wificheck();
void mdnssetup();
void timeavailable(struct timeval *t);
bool isTimeValid();
bool isWiFiReallyConnected();

// OTA関連
void ota_setup();
void verifyFirmware();
void ota_handle();

// Watchdog関連
void watchdog_setup();
void watchdog_subscribe_task(const char *taskName);
void watchdog_reset();
void watchdog_unsubscribe_task(const char *taskName);

// 再起動ログ関連
void rebootLog_setup();
void loadRebootLog();
void saveRebootLog();
void addRebootRecord(esp_reset_reason_t reason, const char *message);
String getRebootLogJson();
String getRebootLogHtml();
void clearRebootLog();
String getRebootReasonString(esp_reset_reason_t reason);
esp_reset_reason_t getCurrentRebootReason();

// セマフォ関連
void takeSemaphore(SemaphoreHandle_t xSemaphore);
void giveSemaphore(SemaphoreHandle_t xSemaphore);

// 超音波センサ関連
void ultrasonicSensor_setup();
float measureDistance();
void ultrasonicSensor_Task(void *pvParameters);

// 送信関連(送信専用タスクが唯一の送信者)
void sender_Task(void *pvParameters);
SendInfo getSendInfo();
extern QueueHandle_t sampleQueue;

// --- 全ての外部変数の宣言 ---
extern bool firstTimeNtpFlg;
extern RebootLog rebootLog;

#endif // COMMON_H