/*
   Pandora.cpp
   Copyright (C) 2021-2022 Matteo Piacentini
   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.
   You should have received a copy of the GNU General Public License
   along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <WiFi.h>
#include <DHT.h>
#include <PubSubClient.h>
#include <time.h>
#include <ArduinoJson.h> // Make sure you have version 7.x installed

// --- Pin Definitions ---
#define SLEEP_DURATION_SEC  1800
#define DHT_PIN             27
#define SOIL_PIN            35
#define LIGHT_PIN           34
#define PUMP_PIN            32
#define WATER_SWITCH_PIN    33
#define RED_PIN             18
#define GREEN_PIN           19
#define BLUE_PIN            21

// --- Network & Servers ---
const char* ssid = "YOUR_SSID";
const char* password = "YOUR_PASSWORD";
const char* mqtt_server = "broker.emqx.io";
const char* ntp_server = "pool.ntp.org";
const char* ntp_tz = "CET-1CEST,M3.5.0,M10.5.0/3"; // Timezone for Italy

// --- RTC MEMORY: Default Rules & State ---
// Survives Deep Sleep
struct PlantRules {
  int soilMoistureThreshold;
  int pumpDurationMs;
  int lightThreshold;
  int lightStartHour;
  int lightEndHour;
  int r, g, b;
};

RTC_DATA_ATTR PlantRules currentRules = {
  0, 0, 0, 0, 0, 0, 0, 0 // Default: do nothing
};

RTC_DATA_ATTR time_t lastWateringTime = 0;
RTC_DATA_ATTR bool isTimeSynced = false; // Tracks if we already synced NTP

// --- Objects & Globals ---
DHT dht(DHT_PIN, DHT22);
WiFiClient espClient;
PubSubClient mqttClient(espClient);
bool ledsRequired = false;

// --- JSON Configuration Callback (ArduinoJson v7) ---
void configCallback(char* topic, byte* payload, unsigned int length) {
  Serial.println("New configuration received from the server!");
  
  // ArduinoJson v7 automatically manages memory
  JsonDocument doc; 
  DeserializationError error = deserializeJson(doc, payload, length);

  if (!error) {
    currentRules.soilMoistureThreshold = doc["soilThreshold"] | currentRules.soilMoistureThreshold;
    currentRules.pumpDurationMs        = doc["pumpDuration"] | currentRules.pumpDurationMs;
    currentRules.lightThreshold        = doc["lightThreshold"] | currentRules.lightThreshold;
    currentRules.lightStartHour        = doc["startHour"] | currentRules.lightStartHour;
    currentRules.lightEndHour          = doc["endHour"] | currentRules.lightEndHour;
    currentRules.r                     = doc["r"] | currentRules.r;
    currentRules.g                     = doc["g"] | currentRules.g;
    currentRules.b                     = doc["b"] | currentRules.b;
    
    Serial.println("Rules successfully updated and saved to RTC.");
  } else {
    Serial.print("JSON parsing error: ");
    Serial.println(error.c_str());
  }
}

// --- Rule Execution Engine ---
void applyRules(int soilValue, int lightValue, int currentHour, bool hasWater) {
  // 1. Irrigation Logic
  if (hasWater && currentRules.pumpDurationMs > 0 && soilValue > currentRules.soilMoistureThreshold) {
    time_t now; 
    time(&now);
    // Water only if at least 1 hour has passed since last time
    if (lastWateringTime == 0 || difftime(now, lastWateringTime) > 3600) {
      Serial.println("Action: Soil threshold exceeded. Activating pump.");
      digitalWrite(PUMP_PIN, HIGH);
      delay(currentRules.pumpDurationMs);
      digitalWrite(PUMP_PIN, LOW);
      lastWateringTime = now;
    }
  }

  // 2. Lighting Logic
  if (currentRules.lightThreshold > 0 && lightValue < currentRules.lightThreshold) {
    if (currentHour >= currentRules.lightStartHour && currentHour < currentRules.lightEndHour) {
      analogWrite(RED_PIN, currentRules.r);
      analogWrite(GREEN_PIN, currentRules.g);
      analogWrite(BLUE_PIN, currentRules.b);
      ledsRequired = true;
      Serial.println("Action: Light threshold exceeded within active hours. LEDs ON.");
      return;
    }
  }
  
  // Default: LEDs off
  analogWrite(RED_PIN, 0); 
  analogWrite(GREEN_PIN, 0); 
  analogWrite(BLUE_PIN, 0);
  ledsRequired = false;
}

// --- WiFi & MQTT Connection Helper ---
bool connectNetwork() {
  Serial.print("Connecting to WiFi...");
  WiFi.begin(ssid, password);
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) { 
    delay(500); 
    attempts++; 
  }
  
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println(" OK");
    mqttClient.setServer(mqtt_server, 1883);
    mqttClient.setCallback(configCallback);
    if (mqttClient.connect("Pandora_AI_Node")) {
      mqttClient.subscribe("pandora/config");
      return true;
    }
  }
  Serial.println(" FAILED");
  return false;
}

void setup() {
  Serial.begin(115200);
  pinMode(PUMP_PIN, OUTPUT);
  pinMode(WATER_SWITCH_PIN, INPUT_PULLUP);
  dht.begin();

  // 1. FAST SENSOR READING (ADC Noise Filter)
  int soilValue = 0;
  for (int i = 0; i < 10; i++) {
    soilValue += analogRead(SOIL_PIN);
    delay(10);
  }
  soilValue /= 10; // Averaged value

  int lightValue = analogRead(LIGHT_PIN);
  bool hasWater = (digitalRead(WATER_SWITCH_PIN) == HIGH);
  float temp = dht.readTemperature();

  // 2. TIME MANAGEMENT (Without WiFi if already synced)
  // Ensure the internal RTC uses the correct timezone
  setenv("TZ", ntp_tz, 1);
  tzset();
  
  time_t now;
  struct tm timeinfo;
  time(&now);
  localtime_r(&now, &timeinfo);

  // If year is < 2024 (124 years since 1900), the internal RTC lost the time
  if (timeinfo.tm_year < 124) {
    isTimeSynced = false;
  }

  // 3. APPLY RULES IMMEDIATELY (Zero latency action)
  // If time is not synced, we assume hour 12 (noon) as a fallback to avoid blocking
  int currentHour = isTimeSynced ? timeinfo.tm_hour : 12;
  applyRules(soilValue, lightValue, currentHour, hasWater);

  // 4. NETWORK & DATA SYNC (Post-Action)
  if (connectNetwork()) {
    
    // Sync time only if necessary (saves seconds of WiFi active time)
    if (!isTimeSynced) {
      Serial.println("Syncing time via NTP...");
      configTzTime(ntp_tz, ntp_server);
      if (getLocalTime(&timeinfo, 5000)) {
        isTimeSynced = true; // Mark as synced for future sleep cycles
      }
    }

    // Give MQTT time to receive the Retained configuration message
    unsigned long t = millis();
    while(millis() - t < 1500) {
      mqttClient.loop(); 
      delay(10);
    }

    // Publish data to the server
    JsonDocument payloadDoc;
    payloadDoc["temp"] = temp;
    payloadDoc["soil"] = soilValue;
    payloadDoc["light"] = lightValue;
    
    String payloadString;
    serializeJson(payloadDoc, payloadString);
    mqttClient.publish("pandora/sensors", payloadString.c_str());
  }

  // Ensure WiFi is completely off before sleeping
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  // 5. SMART SLEEP
  esp_sleep_enable_timer_wakeup(SLEEP_DURATION_SEC * 1000000ULL);
  
  if (ledsRequired) {
    Serial.println("System: Light Sleep (LEDs active)");
    Serial.flush();
    esp_light_sleep_start();
    ESP.restart(); // Clean reboot
  } else {
    Serial.println("System: Deep Sleep (Max saving)");
    Serial.flush();
    esp_deep_sleep_start();
  }
}

void loop() {}