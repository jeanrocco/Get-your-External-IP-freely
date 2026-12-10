/*
 * Raspberry Pi Pico W - Always-On Adafruit IO Status Monitor
 * 
 * Description:
 *   Maintains a persistent 24/7 Wi-Fi and MQTT connection to Adafruit IO using
 *   a single shared feed ("pico-status"). When a dashboard Momentary Button sends
 *   "GET_STATUS", the Pico W replies with its current local date/time, system
 *   uptime, local LAN IP, and public WAN IP.
 * 
 * Key Features:
 *   - Single-feed architecture (one feed powers both the trigger button & text block)
 *   - Hardware Watchdog Timer (8-second timeout auto-reboots if the MCU ever freezes)
 *   - CYW43439 Wi-Fi power-save disabled (WiFi.noLowPowerMode) to prevent idle drops
 *   - Dual-layer connection recovery (auto-restores Wi-Fi first, then MQTT)
 *   - POSIX NTP Timezone sync with automatic Daylight Saving Time (EST/EDT)
 *   - MQTT Birth ("ONLINE") and Last Will & Testament ("PICO IS DOWN / NOT RESPONDING")
 * 
 * Required Libraries:
 *   - Arduino-Pico Core by Earle F. Philhower, III (for Raspberry Pi Pico W)
 *   - Adafruit MQTT Library (install via Arduino Library Manager)
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>
#include "Adafruit_MQTT.h"
#include "Adafruit_MQTT_Client.h"
//#include "secrets_example.h"
//
// ============================================================================
// 1. USER CONFIGURATION (Replace placeholders with your own credentials)
// ============================================================================

// Wi-Fi Network Credentials (2.4 GHz network required for Pico W)
#define WLAN_SSID       "YOUR_WIFI_SSID"
#define WLAN_PASS       "YOUR_WIFI_PASSWORD"

// Adafruit IO Broker & Account Credentials (found under "My Key" on io.adafruit.com)
#define AIO_SERVER      "io.adafruit.com"
#define AIO_SERVERPORT  1883
#define AIO_USERNAME    "YOUR_AIO_USERNAME"
#define AIO_KEY         "YOUR_AIO_KEY"

// POSIX Timezone String (Default: Eastern Time with automatic EST/EDT switching)
// Examples:
//   Eastern Time:  "EST5EDT,M3.2.0,M11.1.0"
//   Central Time:  "CST6CDT,M3.2.0,M11.1.0"
//   Pacific Time:  "PST8PDT,M3.2.0,M11.1.0"
//   UTC / GMT:     "UTC0"
#define POSIX_TZ        "EST5EDT,M3.2.0,M11.1.0"

// ============================================================================
// 2. MQTT CLIENT & SINGLE-FEED SETUP
// ============================================================================

// Dedicated TCP client for MQTT (kept separate from HTTP requests so external IP
// lookups never disrupt the active MQTT socket)
WiFiClient mqttWiFiClient;
Adafruit_MQTT_Client mqtt(&mqttWiFiClient, AIO_SERVER, AIO_SERVERPORT, AIO_USERNAME, AIO_KEY);

// Single-Feed Setup: Both the dashboard button and text display block link to "pico-status".
// statusSub listens for button presses; statusPub overwrites the feed with the status report.
Adafruit_MQTT_Subscribe statusSub = Adafruit_MQTT_Subscribe(&mqtt, AIO_USERNAME "/feeds/pico-status");
Adafruit_MQTT_Publish statusPub   = Adafruit_MQTT_Publish(&mqtt, AIO_USERNAME "/feeds/pico-status");

// Keep-alive heartbeat timer: Pings the broker every 30 seconds to prevent routers
// or NAT firewalls from silently closing the idle TCP connection.
unsigned long lastPingTime = 0;
const unsigned long PING_INTERVAL = 30000;

// Function Prototypes
void ensureConnections();
void sendPicoStatus();
String getExternalIP();
String getFormattedUptime();
String getFormattedDateTime();

// ============================================================================
// 3. SETUP (Runs once on boot or watchdog reset)
// ============================================================================

void setup() {
  Serial.begin(115200);
  
  // Wait up to 3 seconds for a USB Serial Monitor to open, without blocking
  // headless operation when powered from a wall adapter.
  unsigned long startWait = millis();
  while (!Serial && (millis() - startWait < 3000)) {
    delay(10);
  }

  // Onboard LED acts as a visual connection indicator:
  //   Blinking = Connecting to Wi-Fi
  //   Solid ON = Connected and ready
  //   OFF      = Disconnected / Reconnecting
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);

  // Arm the hardware watchdog timer with an 8-second (8000ms) countdown.
  // Every blocking loop must call rp2040.wdt_reset() before 8 seconds elapse,
  // otherwise the hardware automatically resets the microcontroller.
  rp2040.wdt_begin(8000);
  Serial.println("Hardware Watchdog armed (8s).");

  // Initialize Wi-Fi in Station (client) mode
  WiFi.mode(WIFI_STA);
  WiFi.begin(WLAN_SSID, WLAN_PASS);

  Serial.print("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    rp2040.wdt_reset(); // Keep watchdog fed while waiting for router association
    delay(500);
    Serial.print(".");
    digitalWrite(LED_BUILTIN, !digitalRead(LED_BUILTIN)); // Blink LED during connection
  }
  Serial.println("\nWi-Fi Connected!");
  
  // Critical for Pico W reliability: Disables CYW43439 Wi-Fi chip sleep states so
  // incoming MQTT packets and pings are never missed.
  WiFi.noLowPowerMode();
  digitalWrite(LED_BUILTIN, HIGH);

  // Configure NTP time servers and apply POSIX local timezone rules
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  setenv("TZ", POSIX_TZ, 1);
  tzset();

  // Wait until NTP returns a valid post-2023 Unix epoch timestamp (> 1700000000)
  Serial.print("Syncing NTP time");
  time_t now = time(nullptr);
  while (now < 1700000000) {
    rp2040.wdt_reset();
    delay(500);
    Serial.print(".");
    now = time(nullptr);
  }
  Serial.println("\nTime synced!");

  // Register MQTT Last Will & Testament (LWT):
  // If the Pico loses power or drops off Wi-Fi without disconnecting cleanly,
  // Adafruit IO automatically publishes this alert message to the feed.
  mqtt.will(AIO_USERNAME "/feeds/pico-status", "PICO IS DOWN / NOT RESPONDING", 1, 1);

  // Register subscription to listen for dashboard button presses
  mqtt.subscribe(&statusSub);
}

// ============================================================================
// 4. MAIN LOOP (Runs continuously)
// ============================================================================

void loop() {
  // Reset the 8-second hardware watchdog at the start of every cycle
  rp2040.wdt_reset();

  // Verify Wi-Fi and MQTT links are active; reconnect automatically if either dropped
  ensureConnections();

  // Listen up to 250ms for incoming MQTT messages on subscribed feeds.
  // Returns immediately if a packet arrives, keeping the loop responsive.
  Adafruit_MQTT_Subscribe *subscription;
  while ((subscription = mqtt.readSubscription(250))) {
    rp2040.wdt_reset();

    if (subscription == &statusSub) {
      // Cast the raw byte buffer from lastread into an Arduino String
      String message = (char *)statusSub.lastread;
      Serial.print("Feed update received: ");
      Serial.println(message);

      // Single-Feed Echo Filter:
      // Because the Pico both subscribes and publishes to "pico-status", it will
      // hear its own published status reports echoed back from the broker.
      // Checking strictly for "GET_STATUS" ensures it only responds to button clicks
      // and never triggers an infinite loop.
      if (message == "GET_STATUS") {
        sendPicoStatus();
      }
    }
  }

  // Periodic MQTT Keep-Alive Ping:
  // Sends a lightweight PINGREQ packet every 30 seconds. If the broker fails to
  // reply with PINGRESP, the local socket is stale and must be closed/rebuilt.
  if (millis() - lastPingTime >= PING_INTERVAL) {
    lastPingTime = millis();
    if (!mqtt.ping()) {
      Serial.println("MQTT ping failed! Reconnecting...");
      mqtt.disconnect();
    }
  }
}

// ============================================================================
// 5. CONNECTION WATCHDOG & RECOVERY
// ============================================================================

void ensureConnections() {
  // Layer 1: Check and restore physical Wi-Fi connection first
  if (WiFi.status() != WL_CONNECTED) {
    digitalWrite(LED_BUILTIN, LOW);
    Serial.println("Wi-Fi lost! Reconnecting...");
    WiFi.disconnect();
    WiFi.begin(WLAN_SSID, WLAN_PASS);

    unsigned long wifiStart = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - wifiStart < 15000)) {
      rp2040.wdt_reset(); // Keep hardware watchdog alive during 15s reconnect window
      delay(500);
      Serial.print(".");
      digitalWrite(LED_BUILTIN, !digitalRead(LED_BUILTIN));
    }

    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("\nWi-Fi restored!");
      WiFi.noLowPowerMode(); // Re-apply no-sleep mode after radio reset
      digitalWrite(LED_BUILTIN, HIGH);
    } else {
      // Exit early so loop() can feed the hardware watchdog and retry cleanly
      return;
    }
  }

  // Layer 2: Check and restore Adafruit IO MQTT session
  if (!mqtt.connected()) {
    Serial.print("Connecting to Adafruit IO MQTT... ");
    int8_t ret;
    uint8_t retries = 0;

    while ((ret = mqtt.connect()) != 0) {
      rp2040.wdt_reset();
      Serial.println(mqtt.connectErrorString(ret));
      mqtt.disconnect(); // Flush stale TCP socket state before retrying

      // Break the 3-second retry delay into 500ms increments so the 8s watchdog never trips
      for (int i = 0; i < 6; i++) {
        rp2040.wdt_reset();
        delay(500);
      }

      retries++;
      if (retries >= 3) {
        return; // Return to loop() to re-verify underlying Wi-Fi health
      }
    }
    Serial.println("Connected!");

    // Publish an immediate "Birth Message" upon connecting so the dashboard text block
    // clears any previous offline alert and confirms the exact connection time.
    String onlineMsg = "ONLINE (" + getFormattedDateTime() + ")";
    statusPub.publish(onlineMsg.c_str());
  }
}

// ============================================================================
// 6. TELEMETRY COLLECTION & HELPER FUNCTIONS
// ============================================================================

void sendPicoStatus() {
  Serial.println("Gathering status metrics...");
  rp2040.wdt_reset();

  // Gather network, uptime, and clock data
  String internalIP = WiFi.localIP().toString();
  String externalIP = getExternalIP();
  rp2040.wdt_reset(); // Reset watchdog right after external HTTP request finishes

  String uptimeStr  = getFormattedUptime();
  String dateTime   = getFormattedDateTime();

  // Assemble the multi-line status payload
  String statusReport = "Date/Time: " + dateTime + "\n" +
                        "Uptime: " + uptimeStr + "\n" +
                        "Local IP: " + internalIP + "\n" +
                        "External IP: " + externalIP;

  Serial.println("--- Publishing Status ---");
  Serial.println(statusReport);

  // Convert String to C-style char array (.c_str()) and publish to Adafruit IO
  if (statusPub.publish(statusReport.c_str())) {
    Serial.println("Status published to dashboard!");
  } else {
    Serial.println("Failed to publish status.");
  }
}

// Queries api.ipify.org over plain HTTP using a temporary WiFiClient socket
// so the primary mqttWiFiClient remains completely undisturbed.
String getExternalIP() {
  WiFiClient httpClient;
  HTTPClient http;
  http.setTimeout(5000); // 5-second max timeout stays safely below the 8s watchdog
  String extIP = "Unavailable";

  if (http.begin(httpClient, "http://api.ipify.org")) {
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
      extIP = http.getString();
      extIP.trim(); // Strip any trailing whitespace or newline characters
    }
    http.end(); // Free socket resources immediately
  }
  return extIP;
}

// Converts system milliseconds since boot into "Xd XXh XXm XXs" format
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

// Formats the NTP-synced local system clock as "YYYY-MM-DD HH:MM:SS" (24-hour)
String getFormattedDateTime() {
  time_t now = time(nullptr);
  struct tm *timeinfo = localtime(&now);

  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", timeinfo);
  return String(buf);
}
