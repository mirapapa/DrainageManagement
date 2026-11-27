#include "common.h"

LiquidCrystal_I2C lcd(0x27, 16, 2);

#define ECHO_PIN 16 // attach pin D2 Arduino to pin Echo of JSN-SR04T
#define TRIG_PIN 17 // attach pin D3 Arduino to pin Trig of JSN-SR04T

// 有効な距離の範囲(mm)。範囲外・エコーなしは中央値から除く
// JSN-SR04T の最短距離はおよそ 200〜250mm(個体差あり)。設置時に実機で確認して調整する
#define MIN_VALID_MM 200.0f
#define MAX_VALID_MM 5000.0f
// pulseIn のタイムアウト(µs)。30ms ≒ 往復 5.1m。エコーなしでも 30ms で戻る
#define ECHO_TIMEOUT_US 30000UL
// 集計の窓(ms)
#define WINDOW_MS 60000UL
#define MAX_SAMPLES 64

float validSamples[MAX_SAMPLES]; // 窓の中の有効な距離(mm)
int validCount = 0;              // 有効なサンプル数
int totalCount = 0;              // 測定した回数(無効を含む)

// WiFiアイコンのドット絵定義
byte wifiImg[8] = {
    B00000,
    B00000,
    B01110,
    B10001,
    B00100,
    B01010,
    B00000,
    B00100};

// 読み込み中（ぐるぐる）アニメーション用
const char loader[] = {'|', '/', '-', '\\'};
int loaderIdx = 0;

void ultrasonicSensor_setup()
{
  pinMode(TRIG_PIN, OUTPUT); // Sets the TRIG_PIN as an OUTPUT
  pinMode(ECHO_PIN, INPUT);  // Sets the ECHO_PIN as an INPUT

  lcd.init();
  lcd.backlight();
  // WiFiアイコンを 0番 に登録
  lcd.createChar(0, wifiImg);
  lcd.setCursor(0, 0);
  lcd.print("SYSTEM STARTING");
  vTaskDelay(pdMS_TO_TICKS(1000));
}

void ultrasonicSensor_Task(void *pvParameters)
{
  logprintln("ultrasonicSensor_Task START!!");

  // Task WDTに登録
  watchdog_subscribe_task("ULTRASONICSENSOR_TASK");

  // --- WiFi接続完了まで待機してIPを表示するセクション ---
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("WiFi Connecting");

  int retryCount = 0;
  while (WiFi.status() != WL_CONNECTED && retryCount < 20)
  { // 最大10秒待機
    vTaskDelay(pdMS_TO_TICKS(500));
    lcd.setCursor(15, 0);
    lcd.print(loader[loaderIdx]);
    loaderIdx = (loaderIdx + 1) % 4;
    retryCount++;

    // WDTリセット
    watchdog_reset();
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WiFi CONNECTED!");
    lcd.setCursor(0, 1);
    lcd.print(WiFi.localIP());       // IPアドレスを表示
    vTaskDelay(pdMS_TO_TICKS(5000)); // 5秒間表示をキープ
  }
  else
  {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WiFi TIMEOUT");
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
  lcd.clear();

  unsigned long windowStart = millis();

  while (true)
  {
    // WDTリセット（ループの最初で実行）
    watchdog_reset();

    // 1. 距離計測(無効なら負の値)
    float distance = measureDistance();
    bool valid = (distance >= MIN_VALID_MM && distance <= MAX_VALID_MM);
    totalCount++;
    if (valid && validCount < MAX_SAMPLES)
    {
      validSamples[validCount++] = distance;
    }

    // --- 1段目: 距離表示(mm・小数1桁。無効は ---) ---
    lcd.setCursor(0, 0);
    char line1[17];
    if (valid)
    {
      snprintf(line1, sizeof(line1), "DIST:%7.1fmm ", distance);
    }
    else
    {
      snprintf(line1, sizeof(line1), "DIST:    ---mm ");
    }
    lcd.print(line1);

    // 右上(15列目)にWiFiアイコンを表示（接続時のみ）
    lcd.setCursor(15, 0);
    if (WiFi.status() == WL_CONNECTED)
    {
      lcd.write(0); // 登録したWiFiアイコン
    }
    else
    {
      lcd.print("!"); // 切断時はビックリマーク
    }

    // --- 2段目: 送信状態(状態 最後に成功した時刻 未送信数) ---
    SendInfo info = getSendInfo();
    const char *st = info.status == SEND_OK            ? "OK"
                     : info.status == SEND_NET_ERR     ? "ERR"
                     : info.status == SEND_RATE_LIMIT  ? "429"
                     : info.status == SEND_BAD_REQUEST ? "400"
                     : info.status == SEND_AUTH_ERR    ? "401"
                                                       : "WAIT";
    char okTime[6] = "--:--";
    if (info.lastOk != 0)
    {
      time_t j = info.lastOk + 9 * 3600; // JST
      struct tm tm;
      gmtime_r(&j, &tm);
      snprintf(okTime, sizeof(okTime), "%02d:%02d", tm.tm_hour, tm.tm_min);
    }
    char line2[20];
    snprintf(line2, sizeof(line2), "%-4s %s B%-3u    ", st, okTime, (unsigned)info.buffered);
    lcd.setCursor(0, 1);
    lcd.print(String(line2).substring(0, 16));

    // --- 60秒に1回、中央値・最小・最大を計算してキューに入れる(送信は送信タスクが行う) ---
    if (millis() - windowStart >= WINDOW_MS)
    {
      windowStart = millis();

      DrainSample s;
      s.at = time(NULL);
      s.samples = (uint8_t)validCount;
      s.median = s.minv = s.maxv = 0;
      if (validCount > 0)
      {
        std::sort(validSamples, validSamples + validCount);
        s.minv = validSamples[0];
        s.maxv = validSamples[validCount - 1];
        s.median = (validCount % 2 == 1)
                       ? validSamples[validCount / 2]
                       : (validSamples[validCount / 2 - 1] + validSamples[validCount / 2]) / 2.0f;
      }

      if (!isTimeValid())
      {
        // NTP が合うまでは時刻を付けられないので送らない
        logprintln("[SS] NTP未同期のため破棄: valid=" + String(validCount) + "/" + String(totalCount));
      }
      else
      {
        logprintln("[SS] median=" + String(s.median, 1) + "mm min=" + String(s.minv, 1) + " max=" + String(s.maxv, 1) +
                   " valid=" + String(validCount) + "/" + String(totalCount));
        // 待たずに入れる(満杯なら捨てる。測定と LCD は止めない)
        if (xQueueSend(sampleQueue, &s, 0) != pdTRUE)
        {
          logprintln("[SS] キュー満杯のため破棄");
        }
      }

      validCount = 0;
      totalCount = 0;
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }

  vTaskDelete(NULL);
}

// 距離(mm)を返す。エコーなしは -1
float measureDistance()
{
  // Clears the TRIG_PIN condition
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  // Sets the TRIG_PIN HIGH (ACTIVE) for 10 microseconds
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);
  // エコーの時間(µs)。タイムアウトすると 0
  unsigned long duration = pulseIn(ECHO_PIN, HIGH, ECHO_TIMEOUT_US);
  if (duration == 0)
  {
    return -1.0f;
  }
  // 音速 343m/s = 0.343mm/µs、往復なので 2 で割る(温度補正はしない)
  return duration * 0.343f / 2.0f;
}
