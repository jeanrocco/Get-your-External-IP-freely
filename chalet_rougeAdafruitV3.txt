/*
 * Raspberry Pi Pico W - Dual-Core Always-On Adafruit IO Status Monitor
 *
 * Architecture:
 *   - Core 0: Wi-Fi, NTP Time Sync & Verification, MQTT ("chalet-rouge"), HTTP WAN IP
 *   - Core 1: Independent Hardware Watchdog Supervisor & Non-Blocking Status LED
 *
 * Setup:
 *   Place "secrets.h" in the same folder as this sketch and fill in your
 *   Wi-Fi and Adafruit IO credentials.
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>
#include "Adafruit_MQTT.h"
#include "Adafruit_MQTT_Client.h"
#include "secrets.h"

// ============================================================================
// 1. SERVER & TIMEZONE CONFIGURATION
// ============================================================================

#define AIO_SERVER      "io.adafruit.com"
#define AIO_SERVERPORT  1883

// POSIX Timezone String (Eastern Time with automatic EST/EDT switching)
#define POSIX_TZ        "EST5EDT,M3.2.0,M11.1.0"

// Inter-core FIFO commands sent from Core 0 -> Core 1
enum CoreMsg : uint32_t {
  MSG_HEARTBEAT          = 1, // Core 0 is alive and looping normally
  MSG_LED_BOOT_WAIT      = 2, // Fast blink (250ms): 10s USB power stabilization
  MSG_LED_CONNECTING     = 3, // Medium blink (500ms): Connecting Wi-Fi / MQTT
  MSG_LED_ONLINE_UNSYNC  = 4, // Slow pulse (1000ms): Connected, waiting for NTP sync
  MSG_LED_ONLINE_SYNCED  = 5, // Solid ON: Connected AND NTP time verified
  MSG_LED_BUSY_HTTP      = 6, // Rapid flutter (80ms): Fetching external IP
  MSG_LED_OFFLINE        = 7  // LED OFF: Disconnected
};

// ============================================================================
// 2. MQTT CLIENT & SINGLE-FEED SETUP (Core 0 Only)
// ============================================================================

WiFiClient mqttWiFiClient;
Adafruit_MQTT_Client mqtt(&mqttWiFiClient, AIO_SERVER, AIO_SERVERPORT, AIO_USERNAME, AIO_KEY);

Adafruit_MQTT_Subscribe statusSub = Adafruit_MQTT_Subscribe(&mqtt, AIO_USERNAME "/feeds/chalet-rouge");
Adafruit_MQTT_Publish statusPub   = Adafruit_MQTT_Publish(&mqtt, AIO_USERNAME "/feeds/chalet-rouge");

unsigned long lastPingTime = 0;
const unsigned long PING_INTERVAL = 30000;

// NTP Time Sync state & retry timer
bool timeSynced = false;
unsigned long lastNtpRetryTime = 0;
const unsigned long NTP_RETRY_INTERVAL = 30000;

// Helper to notify Core 1 without ever blocking Core 0
void notifyCore1(CoreMsg msg) {
  rp2040.fifo.push_nb(static_cast<uint32_t>(msg));
}

// Function Prototypes
void ensureConnections();
void checkAndSyncTime();
void sendPicoStatus();
String getExternalIP();
String getFormattedUptime();
String getFormattedDateTime();

// ============================================================================
// 3. CORE 0 SETUP (Wi-Fi, NTP Time Sync, and MQTT Initialization)
// ============================================================================

void setup() {
  Serial.begin(115200);

  unsigned long startWait = millis();
  while (!Serial && (millis() - startWait < 3000)) {
    delay(10);
  }

  // Startup Power Stabilization Delay (10 Seconds)
  notifyCore1(MSG_LED_BOOT_WAIT);
  Serial.print("Waiting 10s for host USB power to stabilize");
  for (int i = 0; i < 40; i++) {
    notifyCore1(MSG_HEARTBEAT);
    delay(250);
    if (i % 4 == 0) {
      Serial.print(".");
    }
  }
  Serial.println("\nPower stabilized. Starting Wi-Fi...");

  // Initialize Wi-Fi in Station mode
  notifyCore1(MSG_LED_CONNECTING);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WLAN_SSID, WLAN_PASS);

  Serial.print("Connecting to Wi-Fi");
  unsigned long wifiStartAttempt = millis();
  const unsigned long WIFI_BOOT_TIMEOUT_MS = 15000;

  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - wifiStartAttempt >= WIFI_BOOT_TIMEOUT_MS) {
      Serial.println("\nWi-Fi connection timed out after 15s! Rebooting...");
      Serial.flush();
      delay(100);
      rp2040.reboot();
    }
    notifyCore1(MSG_HEARTBEAT);
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWi-Fi Connected!");

  WiFi.noLowPowerMode();

  // Configure NTP time servers and apply POSIX local timezone rules
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  setenv("TZ", POSIX_TZ, 1);
  tzset();

  // Wait up to 15 seconds for NTP to return a valid post-2023 timestamp (> 1700000000)
  Serial.print("Syncing NTP time");
  time_t now = time(nullptr);
  unsigned long startAttemptTime = millis();
  const unsigned long NTP_TIMEOUT_MS = 15000;

  while (now < 1700000000) {
    if (millis() - startAttemptTime >= NTP_TIMEOUT_MS) {
      break;
    }
    notifyCore1(MSG_HEARTBEAT);
    delay(500);
    Serial.print(".");
    now = time(nullptr);
  }

  if (now >= 1700000000) {
    timeSynced = true;
    notifyCore1(MSG_LED_ONLINE_SYNCED);
    Serial.println("\nTime synced: " + getFormattedDateTime());
  } else {
    timeSynced = false;
    lastNtpRetryTime = millis();
    notifyCore1(MSG_LED_ONLINE_UNSYNC);
    Serial.println("\nNTP sync timed out! Will retry in loop().");
  }

  // Register MQTT Last Will & Testament (LWT) and feed subscription
  mqtt.will(AIO_USERNAME "/feeds/chalet-rouge", "PICO IS DOWN / NOT RESPONDING", 1, 1);
  mqtt.subscribe(&statusSub);
}

// ============================================================================
// 4. CORE 0 MAIN LOOP (Networking & Time Verification)
// ============================================================================

void loop() {
  // Send heartbeat to Core 1 so it knows Core 0 is running cleanly
  notifyCore1(MSG_HEARTBEAT);

  // Verify Wi-Fi and MQTT links are active
  ensureConnections();

  // Verify system clock is synced; re-trigger NTP in background if needed
  checkAndSyncTime();

  // Listen up to 250ms for incoming MQTT messages
  Adafruit_MQTT_Subscribe *subscription;
  while ((subscription = mqtt.readSubscription(250))) {
    notifyCore1(MSG_HEARTBEAT);

    if (subscription == &statusSub) {
      String message = (char *)statusSub.lastread;
      Serial.print("Feed update received: ");
      Serial.println(message);

      if (message == "GET_STATUS") {
        sendPicoStatus();
      }
    }
  }

  // Periodic MQTT Keep-Alive Ping every 30 seconds
  if (millis() - lastPingTime >= PING_INTERVAL) {
    lastPingTime = millis();
    if (!mqtt.ping()) {
      Serial.println("MQTT ping failed! Reconnecting...");
      mqtt.disconnect();
    }
  }
}

// ============================================================================
// 5. CORE 1 SETUP & LOOP (Hardware Watchdog Supervisor & Status LED)
// ============================================================================

CoreMsg currentLedMode = MSG_LED_OFFLINE;
unsigned long lastCore0Heartbeat = 0;
unsigned long lastLedToggle = 0;
bool ledState = false;

void setup1() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);

  // Core 1 owns the 8-second hardware watchdog timer
  rp2040.wdt_begin(8000);
  lastCore0Heartbeat = millis();
}

void loop1() {
  // 1. Drain all pending FIFO messages from Core 0
  while (rp2040.fifo.available() > 0) {
    uint32_t rawMsg = rp2040.fifo.pop();
    if (rawMsg == MSG_HEARTBEAT) {
      lastCore0Heartbeat = millis();
    } else {
      currentLedMode = static_cast<CoreMsg>(rawMsg);
    }
  }

  // 2. Dual-Core Watchdog Supervision:
  // Only feed the watchdog if Core 0 checked in within the last 6 seconds.
  if (millis() - lastCore0Heartbeat < 6000) {
    rp2040.wdt_reset();
  }

  // 3. Non-Blocking Status LED Controller
  unsigned long now = millis();
  switch (currentLedMode) {
    case MSG_LED_BOOT_WAIT: // Fast 250ms blink
      if (now - lastLedToggle >= 250) {
        lastLedToggle = now;
        ledState = !ledState;
        digitalWrite(LED_BUILTIN, ledState);
      }
      break;

    case MSG_LED_CONNECTING: // Medium 500ms blink
      if (now - lastLedToggle >= 500) {
        lastLedToggle = now;
        ledState = !ledState;
        digitalWrite(LED_BUILTIN, ledState);
      }
      break;

    case MSG_LED_ONLINE_UNSYNC: // Slow 1000ms pulse (Online, waiting on NTP clock)
      if (now - lastLedToggle >= 1000) {
        lastLedToggle = now;
        ledState = !ledState;
        digitalWrite(LED_BUILTIN, ledState);
      }
      break;

    case MSG_LED_BUSY_HTTP: // Rapid 80ms flutter during external IP lookup
      if (now - lastLedToggle >= 80) {
        lastLedToggle = now;
        ledState = !ledState;
        digitalWrite(LED_BUILTIN, ledState);
      }
      break;

    case MSG_LED_ONLINE_SYNCED: // Solid ON (Online & Time Synced)
      digitalWrite(LED_BUILTIN, HIGH);
      break;

    case MSG_LED_OFFLINE:
    default:
      digitalWrite(LED_BUILTIN, LOW);
      break;
  }
}

// ============================================================================
// 6. CONNECTION WATCHDOG & TIME SYNC RECOVERY (Core 0)
// ============================================================================

void checkAndSyncTime() {
  if (!timeSynced) {
    time_t now = time(nullptr);
    if (now >= 1700000000) {
      timeSynced = true;
      Serial.println("NTP time successfully synced in background: " + getFormattedDateTime());
      if (WiFi.status() == WL_CONNECTED && mqtt.connected()) {
        notifyCore1(MSG_LED_ONLINE_SYNCED);
      }
      return;
    }

    if (WiFi.status() == WL_CONNECTED && (millis() - lastNtpRetryTime >= NTP_RETRY_INTERVAL)) {
      lastNtpRetryTime = millis();
      Serial.println("Time not set yet. Re-triggering NTP sync...");
      configTime(0, 0, "pool.ntp.org", "time.nist.gov");
      setenv("TZ", POSIX_TZ, 1);
      tzset();
    }
  }
}

void ensureConnections() {
  // Layer 1: Check and restore physical Wi-Fi connection first
  if (WiFi.status() != WL_CONNECTED) {
    notifyCore1(MSG_LED_CONNECTING);
    Serial.println("Wi-Fi lost! Reconnecting...");
    WiFi.disconnect();
    WiFi.begin(WLAN_SSID, WLAN_PASS);

    unsigned long wifiStart = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - wifiStart < 15000)) {
      notifyCore1(MSG_HEARTBEAT);
      delay(500);
      Serial.print(".");
    }

    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("\nWi-Fi restored!");
      WiFi.noLowPowerMode();
      notifyCore1(timeSynced ? MSG_LED_ONLINE_SYNCED : MSG_LED_ONLINE_UNSYNC);
    } else {
      notifyCore1(MSG_LED_OFFLINE);
      return;
    }
  }

  // Layer 2: Check and restore Adafruit IO MQTT session
  if (!mqtt.connected()) {
    notifyCore1(MSG_LED_CONNECTING);
    Serial.print("Connecting to Adafruit IO MQTT... ");
    int8_t ret;
    uint8_t retries = 0;

    while ((ret = mqtt.connect()) != 0) {
      notifyCore1(MSG_HEARTBEAT);
      Serial.println(mqtt.connectErrorString(ret));
      mqtt.disconnect();

      for (int i = 0; i < 6; i++) {
        notifyCore1(MSG_HEARTBEAT);
        delay(500);
      }

      retries++;
      if (retries >= 3) {
        notifyCore1(MSG_LED_OFFLINE);
        return;
      }
    }
    Serial.println("Connected!");

    if (!timeSynced && time(nullptr) >= 1700000000) {
      timeSynced = true;
    }

    notifyCore1(timeSynced ? MSG_LED_ONLINE_SYNCED : MSG_LED_ONLINE_UNSYNC);

    String timeLabel = timeSynced ? getFormattedDateTime() : "Time Unsynced";
    String onlineMsg = "ONLINE (" + timeLabel + ")";
    statusPub.publish(onlineMsg.c_str());
  }
}

// ============================================================================
// 7. TELEMETRY COLLECTION & HELPER FUNCTIONS (Core 0)
// ============================================================================

void sendPicoStatus() {
  Serial.println("Gathering status metrics...");
  notifyCore1(MSG_LED_BUSY_HTTP);

  String internalIP = WiFi.localIP().toString();
  String externalIP = getExternalIP();
  notifyCore1(MSG_HEARTBEAT);

  // Re-verify clock one last time before building the report
  if (!timeSynced && time(nullptr) >= 1700000000) {
    timeSynced = true;
  }

  String uptimeStr = getFormattedUptime();
  String dateTime  = timeSynced ? getFormattedDateTime() : "Not Synced (Waiting for NTP)";

  String statusReport = "Date/Time: " + dateTime + "\n" +
                        "Uptime: " + uptimeStr + "\n" +
                        "Local IP: " + internalIP + "\n" +
                        "External IP: " + externalIP;

  Serial.println("--- Publishing Status ---");
  Serial.println(statusReport);

  if (statusPub.publish(statusReport.c_str())) {
    Serial.println("Status published to dashboard!");
  } else {
    Serial.println("Failed to publish status.");
  }

  notifyCore1(timeSynced ? MSG_LED_ONLINE_SYNCED : MSG_LED_ONLINE_UNSYNC);
}

String getExternalIP() {
  WiFiClient httpClient;
  HTTPClient http;
  http.setTimeout(5000);
  String extIP = "Unavailable";

  if (http.begin(httpClient, "http://api.ipify.org")) {
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
      extIP = http.getString();
      extIP.trim();
    }
    http.end();
  }
  return extIP;
}

String getFormattedUptime() {
  unsigned long totalSeconds = millis() / 1000;
  unsigned long days    = totalSeconds / 86400;
  unsigned long hours   = (totalSeconds % 86400) / 3600;
  unsigned long minutes = (totalSeconds % 3600) / 60;
  unsigned long seconds = totalSeconds % 60;

  char buf[32];
  snprintf(buf, sizeof(buf), "%lud %02luh %02lum %02lus", days, hours, minutes, seconds);
  return String(buf);
}

String getFormattedDateTime() {
  time_t now = time(nullptr);
  struct tm *timeinfo = localtime(&now);

  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", timeinfo);
  return String(buf);
}
