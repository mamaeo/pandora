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
#include <ArduinoJson.h> // Ensure you are using ArduinoJson v7+

// --- Hardware Pin Definitions ---
#define DHT_PIN             27
#define SOIL_PIN            35
#define LIGHT_PIN           34
#define PUMP_PIN            32
#define WATER_SWITCH_PIN    33
#define RED_PIN             18
#define GREEN_PIN           19
#define BLUE_PIN            21

// --- Network & MQTT Settings ---
const char* ssid = "YOUR_SSID";
const char* password = "YOUR_PASSWORD";
const char* mqtt_server = "broker.emqx.io";
const char* ntp_server = "pool.ntp.org";
const char* ntp_tz = "CET-1CEST,M3.5.0,M10.5.0/3"; 

// Unique MQTT Topics (Must match the Python Brain)
const char* mqtt_topic_config = "pandora/v1/config/XYZ123";
const char* mqtt_topic_sensors = "pandora/v1/sensors/XYZ123";
const char* mqtt_client_id = "Pandora_AI_Node_XYZ123";

// --- Rule Engine Structure ---
struct Rule {
  char sensor;    // 'S' = Soil, 'T' = Temp, 'L' = Light, 'H' = Hour, 'W' = Water Level
  char op;        // '<' (less), '>' (greater), '=' (equal)
  float threshold;
  char action;    // 'P' = Pump, 'R' = Red LED, 'G' = Green LED, 'B' = Blue LED, 'Z' = Sleep
  int actionArg;  // Duration (ms/sec) or intensity (0-255)
};

// --- RTC MEMORY (Persists through Deep Sleep) ---
#define MAX_RULES 15
RTC_DATA_ATTR Rule programmedRules[MAX_RULES];
RTC_DATA_ATTR int ruleCount = 0;
RTC_DATA_ATTR int currentSleepDuration = 0; // Default sleep mode (0 = Always-on)
RTC_DATA_ATTR time_t lastWateringTime = 0;
RTC_DATA_ATTR bool isTimeSynced = false;

// --- Global Objects & Variables ---
DHT dht(DHT_PIN, DHT11);
WiFiClient espClient;
PubSubClient mqttClient(espClient);
bool ledsRequired = false;
unsigned long lastLogicUpdate = 0;
unsigned long lastReconnectAttempt = 0;

// --- MQTT Configuration Callback ---
void configCallback(char* topic, byte* payload, unsigned int length) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, payload, length);

  if (!error && doc.containsKey("rules")) {
    JsonArray rulesArray = doc["rules"].as<JsonArray>();
    ruleCount = 0; // Reset existing rules to load new ones

    for (JsonObject rule : rulesArray) {
      if (ruleCount >= MAX_RULES) break; // Prevent memory overflow

      String sensorStr = rule["if"].as<String>();
      String opStr = rule["is"].as<String>();
      String actionStr = rule["do"].as<String>();
      
      if (sensorStr == "soil") programmedRules[ruleCount].sensor = 'S';
      else if (sensorStr == "temp") programmedRules[ruleCount].sensor = 'T';
      else if (sensorStr == "light") programmedRules[ruleCount].sensor = 'L';
      else if (sensorStr == "hour") programmedRules[ruleCount].sensor = 'H';
      else if (sensorStr == "water") programmedRules[ruleCount].sensor = 'W';
      
      programmedRules[ruleCount].op = opStr[0];
      programmedRules[ruleCount].threshold = rule["val"].as<float>();
      
      if (actionStr == "pump") programmedRules[ruleCount].action = 'P';
      else if (actionStr == "sleep") programmedRules[ruleCount].action = 'Z';
      else if (actionStr == "led_red") programmedRules[ruleCount].action = 'R';
      else if (actionStr == "led_green") programmedRules[ruleCount].action = 'G';
      else if (actionStr == "led_blue") programmedRules[ruleCount].action = 'B';
      
      programmedRules[ruleCount].actionArg = rule["arg"].as<int>();
      ruleCount++;
    }
    Serial.printf("[MQTT] Rule Engine: Successfully loaded %d custom instructions.\n", ruleCount);
  } else {
    Serial.println("[MQTT] Rule Engine: Failed to parse rules or no rules found.");
  }
}

// --- Logic Implementation (Rule Engine) ---
void executeRuleEngine(float currentTemp, int currentSoil, int currentLight, int currentHour, bool hasWater) {
  Serial.println("[LOGIC] Evaluating Rules...");
  
  // Reset outputs to default state before evaluating
  analogWrite(RED_PIN, 0);
  analogWrite(GREEN_PIN, 0);
  analogWrite(BLUE_PIN, 0);
  ledsRequired = false;
  
  for (int i = 0; i < ruleCount; i++) {
    Rule r = programmedRules[i];
    float sensorValue = 0;
    
    if (r.sensor == 'S') sensorValue = currentSoil;
    else if (r.sensor == 'T') sensorValue = currentTemp;
    else if (r.sensor == 'L') sensorValue = currentLight;
    else if (r.sensor == 'H') sensorValue = currentHour;
    else if (r.sensor == 'W') sensorValue = hasWater ? 1.0 : 0.0;
    
    bool conditionMet = false;
    if (r.op == '<' && sensorValue < r.threshold) conditionMet = true;
    else if (r.op == '>' && sensorValue > r.threshold) conditionMet = true;
    else if (r.op == '=' && sensorValue == r.threshold) conditionMet = true;
    
    if (conditionMet) {
      Serial.printf("  -> Rule #%d triggered! Action: %c, Arg: %d\n", i, r.action, r.actionArg);
      
      switch (r.action) {
        case 'P': // Pump
          if (hasWater) {
            time_t now; time(&now);
            if (lastWateringTime == 0 || difftime(now, lastWateringTime) > 3600) {
              Serial.println("     [*] Watering the plant.");
              digitalWrite(PUMP_PIN, HIGH);
              delay(r.actionArg);
              digitalWrite(PUMP_PIN, LOW);
              lastWateringTime = now;
            }
          } else {
            Serial.println("     [!] Pump action ignored: Water tank is empty.");
          }
          break;
          
        case 'R': // Red LED
          analogWrite(RED_PIN, r.actionArg); ledsRequired = true; break;
        case 'G': // Green LED
          analogWrite(GREEN_PIN, r.actionArg); ledsRequired = true; break;
        case 'B': // Blue LED
          analogWrite(BLUE_PIN, r.actionArg); ledsRequired = true; break;
        case 'Z': // Sleep Duration Update
          currentSleepDuration = r.actionArg; break;
      }
    }
  }
}

// --- Main System Cycle ---
void runPlantSystem() {
  int soilValue = 0;
  for (int i = 0; i < 10; i++) { soilValue += analogRead(SOIL_PIN); delay(5); }
  soilValue /= 10;
  
  int lightValue = analogRead(LIGHT_PIN);
  float temp = dht.readTemperature();
  float humidity = dht.readHumidity();
  bool hasWater = (digitalRead(WATER_SWITCH_PIN) == HIGH);

  time_t now; struct tm timeinfo; time(&now); localtime_r(&now, &timeinfo);
  int currentHour = (timeinfo.tm_year > 120) ? timeinfo.tm_hour : 12;

  executeRuleEngine(temp, soilValue, lightValue, currentHour, hasWater);

  if (mqttClient.connected()) {
    JsonDocument status;
    status["temp"] = temp;
    status["soil"] = soilValue;
    status["light"] = lightValue;
    status["water_tank"] = hasWater;
    status["mode"] = (currentSleepDuration == 0) ? "always_on" : "sleep_scheduled";
    status["humidity"] = humidity;
    
    String output;
    serializeJson(status, output);
    mqttClient.publish(mqtt_topic_sensors, output.c_str());
    Serial.println("[MQTT] Telemetry published.");
  }
}

// --- Reconnection Manager for Loop ---
void ensureConnection() {
  // Check WiFi Connection
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[NETWORK] WiFi lost. Attempting to reconnect...");
    WiFi.disconnect(true);
    WiFi.begin(ssid, password);
    
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 10) {
      delay(500);
      Serial.print(".");
      attempts++;
    }
    
    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("\n[NETWORK] WiFi Reconnected!");
    } else {
      Serial.println("\n[NETWORK] WiFi Reconnection Failed.");
      return; // Stop here if no WiFi, MQTT can't connect anyway
    }
  }

  // Check MQTT Connection
  if (WiFi.status() == WL_CONNECTED && !mqttClient.connected()) {
    Serial.print("[NETWORK] MQTT disconnected. Reconnecting...");
    if (mqttClient.connect(mqtt_client_id)) {
      Serial.println(" SUCCESS!");
      mqttClient.subscribe(mqtt_topic_config); // Re-subscribe after dropping
    } else {
      Serial.print(" FAILED, rc=");
      Serial.println(mqttClient.state());
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PUMP_PIN, OUTPUT);
  pinMode(WATER_SWITCH_PIN, INPUT_PULLUP);
  dht.begin();

  setenv("TZ", ntp_tz, 1);
  tzset();

  Serial.println("\n===========================");
  Serial.println("[System Boot / Wake Up]");
  Serial.println("===========================");

  // Zero-Latency action execution based on saved rules
  runPlantSystem();

  // =========================================================
  // BLOCK 1: WIFI CONNECTION
  // =========================================================
  Serial.print("\n[BLOCK 1] Connecting to WiFi (");
  Serial.print(ssid);
  Serial.println(")");
  
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true); 
  delay(500);
  WiFi.begin(ssid, password);
  
  int wifi_attempts = 0;
  while (WiFi.status() != WL_CONNECTED && wifi_attempts < 20) { 
    delay(500); 
    Serial.print("."); 
    wifi_attempts++;
  }

  // =========================================================
  // BLOCK 2: MQTT CONNECTION
  // =========================================================
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[BLOCK 1] SUCCESS! IP: " + WiFi.localIP().toString());
    
    Serial.print("\n[BLOCK 2] Connecting to MQTT Broker (");
    Serial.print(mqtt_server);
    Serial.println(")...");
    
    mqttClient.setServer(mqtt_server, 1883);
    mqttClient.setCallback(configCallback);
    
    int mqtt_attempts = 0;
    while (!mqttClient.connected() && mqtt_attempts < 3) {
      Serial.print("  -> Attempt ");
      Serial.print(mqtt_attempts + 1);
      Serial.print("... ");
      
      if (mqttClient.connect(mqtt_client_id)) {
        Serial.println("CONNECTED!");
        mqttClient.subscribe(mqtt_topic_config);
      } else {
        Serial.print("FAILED. Error Code (rc) = ");
        Serial.println(mqttClient.state());
        delay(2000);
      }
      mqtt_attempts++;
    }

    // --- POST-CONNECTION ACTIONS ---
    if (mqttClient.connected()) {
      Serial.println("\n[SYSTEM] Fully connected to WiFi and MQTT.");
      
      if (!isTimeSynced) {
        configTzTime(ntp_tz, ntp_server);
        isTimeSynced = true;
      }
      
      unsigned long waitStart = millis();
      while(millis() - waitStart < 2000) { mqttClient.loop(); delay(10); }
      
      runPlantSystem();
    } else {
      Serial.println("\n[ERROR] Block 2 Failed. Could not reach MQTT Broker.");
    }

  } else {
    Serial.println("\n[ERROR] Block 1 Failed. WiFi Timeout. Check SSID or Password.");
  }

  // =========================================================
  // BLOCK 3: SLEEP MANAGEMENT
  // =========================================================
  if (currentSleepDuration > 0) {
    Serial.printf("\n[SLEEP] Entering Sleep Mode for %d seconds.\n", currentSleepDuration);
    mqttClient.loop();
    delay(500); 
    WiFi.disconnect(true);
    
    esp_sleep_enable_timer_wakeup((uint64_t)currentSleepDuration * 1000000ULL);
    
    if (ledsRequired) {
      Serial.println("  -> Light Sleep (LEDs active)");
      Serial.flush();
      esp_light_sleep_start();
      ESP.restart(); 
    } else {
      Serial.println("  -> Deep Sleep (Max saving)");
      Serial.flush();
      esp_deep_sleep_start();
    }
  }

  Serial.println("\n[SLEEP] Set to 0. Entering Always-on loop.");
}

void loop() {
  // 1. Maintain Connection (WiFi & MQTT)
  // We check every 5 seconds to avoid spamming the router if it goes offline
  if (millis() - lastReconnectAttempt > 5000) {
    if (WiFi.status() != WL_CONNECTED || !mqttClient.connected()) {
      ensureConnection();
    }
    lastReconnectAttempt = millis();
  }
  
  // Keep the MQTT client listening for incoming messages
  if (mqttClient.connected()) {
    mqttClient.loop();
  }

  // 2. Periodic Logic Execution (Every 30 seconds)
  if (millis() - lastLogicUpdate > 30000) {
    runPlantSystem();
    lastLogicUpdate = millis();
    
    // If a new rule received via MQTT demands sleep, transition immediately
    if (currentSleepDuration > 0) {
      Serial.println("\n[SYSTEM] Sleep duration updated via rules. Transitioning to Sleep mode...");
      delay(500);
      ESP.restart(); // Reboot to naturally fall into the Sleep Block in setup()
    }
  }
}