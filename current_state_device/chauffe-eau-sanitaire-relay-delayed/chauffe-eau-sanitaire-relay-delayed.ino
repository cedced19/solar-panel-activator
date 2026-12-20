#include <Arduino.h>

#include <ESP8266WiFi.h>

#include <ESP8266HTTPClient.h>

#include <WiFiClient.h>
#include <ArduinoJson.h>
#include <EEPROM.h>
#include <ESP8266mDNS.h>
#include <ArduinoOTA.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include "config.h"

#ifndef OTA_PASSWORD
#error "Add #define OTA_PASSWORD \"...\" to config.h: it protects uploads over WiFi"
#endif
const uint16_t OTA_PORT = 8266; // Arduino IDE default
// Upload page at http://<board>/update, with UPDATE_USER and OTA_PASSWORD
const char* UPDATE_USER = "admin";
ESP8266WebServer webServer(80);
ESP8266HTTPUpdateServer httpUpdater(true); // true: log the upload on Serial

int PSM = 05; // D1
int ZC = 04; // D2  
int relayPin = 12; // D6 (14 corresponding to D5 on some devices) 
volatile int dimming = 128;  // Dimming level (0-128)  0 = ON, 128 = OFF. Read by the interrupts

// Relay levels on this board, same as chauffe-eau-sanitaire.ino: HIGH closes the relay
const uint8_t RELAY_OPEN = LOW;    // heater off
const uint8_t RELAY_CLOSED = HIGH; // heater on

unsigned long relay_transition_time = 0;
bool relay_transitioning = false;
int target_dimming = 128;
uint8_t relay_target_state = RELAY_OPEN;


void IRAM_ATTR zero_crosss_int(void);
void IRAM_ATTR triac_timer_int(void);

// WiFi Parameters
const char* ssid = SSID;
const char* password = PASSWORD;
// Name shown in the router's DHCP list, and reachable as chauffe-eau-sanitaire.local (mDNS).
// Letters, digits and '-' only, at most 24 characters.
const char* HOSTNAME = "chauffe-eau-sanitaire";

// Timers. Always compare as millis() - timer > delay: this stays right
// when millis() rolls over to 0 (every ~49.7 days).
unsigned long timer = 0;
unsigned long timer_prevent_failure = 0;
unsigned long timer_temperature = 0;
unsigned long timer_wifi = 0;

unsigned long timer_failure = 0;

unsigned long time_limit = 1000;

// Server discovery
const uint16_t SERVER_PORT = 8889;
const char* DEVICE_PATH = "/api/device/id/1b9d8";
const int MAX_FAILURES = 5; // consecutive failures before scanning the network
IPAddress serverIP(192, 168, 0, 87); // default, used when no address is saved in flash
bool server_found = true;
int failures = 0;
int scan_host = 1;

// Server address saved in flash (emulated EEPROM)
const uint32_t SAVED_MAGIC = 0x534F4C31; // tells a saved address from blank flash
struct SavedServer {
  uint32_t magic;
  uint8_t ip[4];
};

// T law
// which analog pin to connect
#define THERMISTORPIN A0         
// resistance at 25 degrees C
#define THERMISTORNOMINAL 10000      
// temp. for nominal resistance (almost always 25 C)
#define TEMPERATURENOMINAL 25   
// The beta coefficient of the thermistor (usually 3000-4000)
#define BCOEFFICIENT 3950
// the value of the 'other' resistor
#define SERIESRESISTOR 10000    
// Plausible temperatures (degrees C). Outside this range the thermistor is
// disconnected or shorted (both read -273.15) and the value is not sent.
#define TEMPERATURE_MIN -50
#define TEMPERATURE_MAX 150

void initWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.hostname(HOSTNAME); // before begin(): the DHCP request carries the name
  WiFi.begin(ssid, password);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);

  while (WiFi.status() != WL_CONNECTED) {
    Serial.printf("[WIFI] Connecting...\n");
    digitalWrite(LED_BUILTIN, LOW);
    delay(1000);
  }
  digitalWrite(LED_BUILTIN, HIGH); // LED off: connected
  Serial.printf("[WIFI] Connected as %s, IP %s\n", WiFi.hostname().c_str(), WiFi.localIP().toString().c_str());
  timer_wifi = millis();
}

void setup() {

  Serial.begin(115200);
  pinMode(LED_BUILTIN, OUTPUT); // on-board LED, lit while connecting to the WiFi (LOW = on)
  loadServerIP();
  initWiFi();
  // Started once: it restarts by itself when the WiFi reconnects
  if (MDNS.begin(HOSTNAME)) {
    Serial.printf("[MDNS] Reachable as %s.local\n", HOSTNAME);
  } else {
    Serial.print("[MDNS] Start failed\n");
  }
  setupOTA();
  
  
  dimming = 128;
  pinMode(PSM, OUTPUT);// Set AC Load pin as output
  // timer1 fires the triac (triac_timer_int), one shot each time a delay is written
  timer1_isr_init();
  timer1_attachInterrupt(triac_timer_int);
  timer1_enable(TIM_DIV16, TIM_EDGE, TIM_SINGLE);
  attachInterrupt(digitalPinToInterrupt(ZC), zero_crosss_int, RISING);  // Choose the zero cross interrupt

  pinMode(relayPin, OUTPUT);
  digitalWrite(relayPin, RELAY_OPEN);
}

// Triac firing without waiting inside an interrupt: the zero crossing starts
// timer1, which fires the triac once the off part of the half-cycle is over,
// then ends the gate pulse 100 us later.
const uint32_t TIMER1_TICKS_PER_US = 5; // timer1 runs at 80 MHz / 16 (TIM_DIV16)
const uint32_t GATE_PULSE_US = 100;     // triac gate pulse
enum TriacStep : uint8_t { TRIAC_IDLE, TRIAC_WAITING, TRIAC_PULSE };
volatile TriacStep triac_step = TRIAC_IDLE;

// the interrupt function must take no parameters and return nothing
void zero_crosss_int()  // function to be fired at the zero crossing to dim the light
{
  // Firing angle calculation : 1 full 50Hz wave =1/50=20ms 
  // Every zerocrossing thus: (50Hz)-> 10ms (1/2 Cycle) For 60Hz => 8.33ms (10.000/120)
  // 10ms=10000us
  // (10000us - 10us) / 128 = 75 (Approx) For 60Hz =>65
  digitalWrite(PSM, LOW); // a gate pulse never runs into the next half-cycle
  int level = dimming;
  if (level >= 128) {
    triac_step = TRIAC_IDLE; // off: the triac is not fired at all
    return;
  }
  triac_step = TRIAC_WAITING;
  timer1_write(75 * level * TIMER1_TICKS_PER_US); // Off cycle. For 60Hz =>65
}

// Fired by timer1: first fires the triac, then ends the gate pulse.
// Any other call only ends the pulse, so a late timer or a switch-off
// since the zero crossing never fires the triac.
void triac_timer_int()
{
  if (triac_step == TRIAC_WAITING && dimming < 128) {
    digitalWrite(PSM, HIGH);   // triac firing
    triac_step = TRIAC_PULSE;
    timer1_write(GATE_PULSE_US * TIMER1_TICKS_PER_US);
  } else {
    digitalWrite(PSM, LOW);    // triac Off
    triac_step = TRIAC_IDLE;
  }
}

// Uploads over WiFi, two ways, both protected by OTA_PASSWORD (config.h):
// - Arduino IDE: the board appears under Tools > Port. The PC firewall must
//   let the board connect back to it.
// - Browser: http://<board>/update, user UPDATE_USER, then send the .bin made
//   by Sketch > Export compiled Binary. Works through any PC firewall.
void setupOTA() {
  // Both ways call this once the password is checked, before writing anything.
  // loop() stops while the new sketch is written: switch the heater off first
  Update.onStart([]() {
    Serial.print("[UPDATE] Upload starting: switching off\n");
    safeDeactivate();
    while (relay_transitioning) {
      handleRelayTransition();
      delay(10);
    }
  });

  ArduinoOTA.setPort(OTA_PORT);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onEnd([]() {
    Serial.print("[OTA] Upload done: restarting\n");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("[OTA] Upload failed (error %u), carrying on\n", (unsigned)error);
  });
  ArduinoOTA.begin(false);            // mDNS is already started, with HOSTNAME
  MDNS.enableArduino(OTA_PORT, true); // announce it to the IDE, password required

  httpUpdater.setup(&webServer, "/update", UPDATE_USER, OTA_PASSWORD);
  webServer.begin();
  MDNS.addService("http", "tcp", 80);
}

// Load the last discovered address, keep the default if there is none
void loadServerIP() {
  SavedServer saved;
  EEPROM.begin(sizeof(SavedServer));
  EEPROM.get(0, saved);
  if (saved.magic == SAVED_MAGIC) {
    serverIP = IPAddress(saved.ip[0], saved.ip[1], saved.ip[2], saved.ip[3]);
  }
  Serial.printf("[FLASH] Server address: %s\n", serverIP.toString().c_str());
}

// Only called after a scan, when the heater is off.
// The flash is not rewritten if the address is unchanged.
void saveServerIP() {
  SavedServer saved;
  saved.magic = SAVED_MAGIC;
  for (int i = 0; i < 4; i++) {
    saved.ip[i] = serverIP[i];
  }
  EEPROM.put(0, saved);
  if (!EEPROM.commit()) {
    Serial.print("[FLASH] Saving the server address failed\n");
  }
}

String serverUrl(IPAddress ip, const char* endpoint) {
  return "http://" + ip.toString() + ":" + String(SERVER_PORT) + DEVICE_PATH + endpoint;
}

// Check that the host answers the device endpoint with the expected JSON
bool isServer(IPAddress ip) {
  WiFiClient probe;
  probe.setTimeout(150); // skip unused addresses quickly
  if (!probe.connect(ip, SERVER_PORT)) {
    return false;
  }
  probe.stop();

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(1000); // port is open: allow time to answer
  if (!http.begin(client, serverUrl(ip, "/advanced/"))) {
    return false;
  }
  bool ok = false;
  if (http.GET() == 200) {
    StaticJsonDocument<200> root;
    DeserializationError error = deserializeJson(root, http.getString());
    ok = !error && root.containsKey("alpha") && root.containsKey("time_limit");
  }
  http.end();
  return ok;
}

// Test one address per call so that loop() keeps handling the relay.
// Assumes a /24 network (255.255.255.0).
void scanStep() {
  IPAddress ip = WiFi.localIP();
  ip[3] = scan_host;
  if (scan_host == 1) {
    Serial.print("[SCAN] Scanning the network for the server\n");
  }
  scan_host = scan_host >= 254 ? 1 : scan_host + 1;

  if (ip != WiFi.localIP() && isServer(ip)) {
    serverIP = ip;
    server_found = true;
    failures = 0;
    scan_host = 1;
    Serial.printf("[SCAN] Server found at %s\n", ip.toString().c_str());
    saveServerIP();
  }
}

// Turn off and, after too many consecutive failures, start scanning
void handleUpdateFailure() {
  Serial.print("[DECISION] Desactivating\n");
  safeDeactivate();
  timer_failure = millis();
  failures++;
  if (failures >= MAX_FAILURES) {
    server_found = false;
  }
}

void update() {
    WiFiClient client;
    HTTPClient http;
    Serial.print("[HTTP] begin...\n");
    if(http.begin(client, serverUrl(serverIP, "/advanced/"))) {
      int httpCode = http.GET();                                                   
      if (httpCode == 200 || httpCode == 304) {
        Serial.printf("[HTTP] GET... code: %d\n", httpCode);
        // Parsing
        StaticJsonDocument<200> root;
        
        DeserializationError error = deserializeJson(root, http.getString());

        // Test if parsing succeeds.
        if (error) {
          Serial.print("[JSON PARSER] deserializeJson() failed: ");
          Serial.println(error.f_str());
          handleUpdateFailure();
          return;
        }
        timer = millis();
        failures = 0;
        time_limit = root["time_limit"];
        int new_dimming = root["alpha"]; 
        if (new_dimming < 3 && new_dimming != 128) {
          new_dimming = 3;
        }
        
        // Handle state transitions with relay protection
        if (new_dimming == 128) {
          // Turning OFF
          Serial.print("[DECISION] Desactivating\n");
          safeDeactivate();
        } else {
          // Turning ON or changing brightness
          Serial.print("[DECISION] Activating\n");
          safeActivate(new_dimming);
        }
        Serial.print("[DECISION] Alpha = ");
        Serial.print(new_dimming);
        Serial.print("\n");

      } else {
        Serial.printf("[HTTP] GET... failed, error: %s\n", http.errorToString(httpCode).c_str());
        handleUpdateFailure();
      }
      http.end();
    } else {
      Serial.printf("[HTTP] Unable to connect\n");
      handleUpdateFailure();
    }
}

// Safe deactivation: dimmer to 0 first, then relay off.
// Safe to call repeatedly: a pending opening is left to finish.
void safeDeactivate() {
  if (relay_transitioning && relay_target_state == RELAY_OPEN) {
    return; // already opening: let the 100 ms wait finish
  }
  if (dimming != 128) {
    // First reduce dimming to minimum
    dimming = 128;
    target_dimming = 128;
    
    // Start transition timer for relay
    relay_transitioning = true;
    relay_transition_time = millis();
    relay_target_state = RELAY_OPEN;
    
    Serial.print("[RELAY PROTECTION] Dimmer set to 0, waiting before opening relay\n");
  } else {
    // Already off, just ensure relay is open
    digitalWrite(relayPin, RELAY_OPEN);
    relay_transitioning = false;
  }
}

// Safe activation: relay on first, then ramp up dimmer
void safeActivate(int new_dimming) {
  target_dimming = new_dimming;
  
  if (digitalRead(relayPin) == RELAY_OPEN) {
    // Relay is currently open, need to close it first
    Serial.print("[RELAY PROTECTION] Closing relay first\n");
    

    // Keep dimming at safe level until relay settles
    dimming = 128; // Minimum safe value

    digitalWrite(relayPin, RELAY_CLOSED);
    
    // Start transition timer for dimmer
    relay_transitioning = true;
    relay_transition_time = millis();
    relay_target_state = RELAY_CLOSED;
    

  } else {
    // Relay already closed, safe to change dimming directly
    dimming = new_dimming;
    relay_transitioning = false;
  }
}

void handleRelayTransition() {
  if (relay_transitioning) {
    unsigned long elapsed = millis() - relay_transition_time;
    
    // Wait 100ms for relay contacts to settle
    if (elapsed >= 100) {
      if (relay_target_state == RELAY_OPEN) {
        // Complete deactivation sequence
        digitalWrite(relayPin, RELAY_OPEN);
        Serial.print("[RELAY PROTECTION] Relay opened safely\n");
      } else {
        // Complete activation sequence
        dimming = target_dimming;
        Serial.print("[RELAY PROTECTION] Dimmer ramped up safely to ");
        Serial.print(dimming);
        Serial.print("\n");
      }
      relay_transitioning = false;
    }
  }
}


void getTemperature() {
  char params[100];
  char temperatureString[16]; // room for any value in the plausible range
  WiFiClient clientTemp;
  HTTPClient httpTemp;

  float measure;
  float temperature;

  timer_temperature = millis(); // next reading in 2 min, also after an invalid one

  measure = analogRead(THERMISTORPIN);

  //Serial.print("measure analog reading "); 
  //Serial.println(measure);
  
  // convert the value to resistance
  measure = 1023 / measure - 1;
  measure = SERIESRESISTOR / measure;
  //Serial.print("Thermistor resistance "); 
  //Serial.println(measure);
  
  float steinhart;
  steinhart = measure / THERMISTORNOMINAL;     // (R/Ro)
  steinhart = log(steinhart);                  // ln(R/Ro)
  steinhart /= BCOEFFICIENT;                   // 1/B * ln(R/Ro)
  steinhart += 1.0 / (TEMPERATURENOMINAL + 273.15); // + (1/To)
  steinhart = 1.0 / steinhart;                 // Invert

  temperature = steinhart - 273.15;  // Temperature in degree celsius
  Serial.print("Temperature = ");
  Serial.print(temperature);
  Serial.println(" degree celsius");
  if (isnan(temperature) || temperature < TEMPERATURE_MIN || temperature > TEMPERATURE_MAX) {
    Serial.print("[TEMPERATURE] Out of range, not sent: thermistor disconnected or shorted?\n");
    return;
  }
  dtostrf(temperature, 4, 2, temperatureString);
  snprintf(params, 100, "var=%s", temperatureString);
  httpTemp.begin(clientTemp, serverUrl(serverIP, "/control-variable/")); // specifie the address
  httpTemp.addHeader("Content-Type", "application/x-www-form-urlencoded");
  httpTemp.POST(params);    
  httpTemp.end();
}

void loop() {
  MDNS.update(); // answers the .local name queries
  ArduinoOTA.handle(); // uploads from the Arduino IDE
  webServer.handleClient(); // upload page
  handleRelayTransition();
  // wait for WiFi connection
  if ((WiFi.status() == WL_CONNECTED)) {
    if (!server_found) {
      scanStep();
    } else {
      // Update alpha (wait at least 1s after a failure, and for the relay to finish switching)
      if(!relay_transitioning && millis() - timer > time_limit && millis() - timer_failure > 1000) {
        update();
      }
      // Update temperature
      if(millis() - timer_temperature > 120000) { // each 2min = 120000ms
        getTemperature();
      }
    }
  } else {
    // WiFi lost: the server cannot be asked, so switch off
    if (dimming != 128) {
      Serial.print("[WIFI] Connection lost: switching off\n");
    }
    safeDeactivate();
    // check WiFi Status and disconnect if necessary.
    // Waits for the relay to open: initWiFi() blocks until connected.
    if (!relay_transitioning && millis() - timer_wifi > 300000) { // each 5min if it fails
      Serial.println("[WIFI] Reconnecting to WiFi...");
      WiFi.disconnect();
      initWiFi();
    }
  }
  // stop each hour to prevent failure
  if(millis() - timer_prevent_failure > 3600000) {
    Serial.print("[DECISION] Hourly stop\n");
    safeDeactivate();
    timer_prevent_failure = millis();
  }
}
