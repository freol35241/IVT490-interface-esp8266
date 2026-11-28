#include "config.h"

#include <ArduinoOTA.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <Ticker.h>
#include <ReactESP.h>
#include <AsyncMqttClient.h>
#include <SoftwareSerial.h>
#include <ArduinoJson.h>
#include <DebugLog.h>

#include "IVT490.h"
#include "Controller.h"

// Firmware updates. Both paths below write a new image, and both take this
// password; there is deliberately no way to build without one.
//
// ArduinoOTA (espota) has the board connect BACK to the uploading host, which
// a firewall between the board's network and the host's blocks. The HTTP
// update server is host-initiated, so it works wherever the board's port 80
// is reachable:
//   curl -u "admin:$OTA_PASSWORD" -F "firmware=@.pio/build/d1_mini_lite/firmware.bin" \
//        http://<board>/update
#ifndef OTA_PASSWORD
#error "Define OTA_PASSWORD in config.h: it guards both update paths"
#endif
#ifndef OTA_USERNAME
#define OTA_USERNAME "admin"
#endif

// Connection settings. Each can be overridden in config.h.
#ifndef MQTT_RECONNECT_INTERVAL
#define MQTT_RECONNECT_INTERVAL 5000 // milliseconds between connection attempts
#endif
// Restart if Wi-Fi or MQTT has been down this long. Checked from loop() with
// millis(), so it does not depend on the ReactESP scheduler.
#ifndef CONNECTIVITY_WATCHDOG_TIMEOUT
#define CONNECTIVITY_WATCHDOG_TIMEOUT (5UL * 60 * 1000) // milliseconds
#endif
// The daily restart, checked from loop() as well.
#ifndef DAILY_RESTART_INTERVAL
#define DAILY_RESTART_INTERVAL (24UL * 3600 * 1000) // milliseconds
#endif


reactesp::ReactESP app;

AsyncMqttClient mqttClient;

// True from the moment the subscriptions are queued after a connect until the
// next disconnect. Nothing is published outside it, so a state burst can never
// start on a connection that is still being set up or already gone (#29).
bool mqtt_ready = false;

// Connection bookkeeping
uint32_t last_mqtt_attempt = 0;
uint32_t last_connected = 0;

ESP8266WebServer httpServer(80);
ESP8266HTTPUpdateServer httpUpdater;

WiFiEventHandler wifiConnectHandler;
WiFiEventHandler wifiDisconnectHandler;
Ticker wifiReconnectTimer;

// IVT490 serial connection
SoftwareSerial ivtSerial(IVT490_SERIAL_RX);
bool IVT490_serial_connection_is_initialized = false;

// Global state
struct AppState {
  IVT490::State ivt490;
} app_state;

// Thermistor readers
IVT490::ThermistorReader GT2_reader(IVT490_ADC_CS, 0, IVT490_ADC_CH0_R0);
IVT490::ThermistorReader GT3_2_reader(IVT490_ADC_CS, 1, IVT490_ADC_CH1_R0);

// Thermistor emulators
IVT490::ThermistorEmulator GT2_emulator(IVT490_DIGIPOT_GT2_CS, IVT490_DIGIPOT_GT2_RESOLUTION, IVT490_DIGIPOT_GT2_MAX_RESISTANCE);
IVT490::ThermistorEmulator GT3_2_emulator(IVT490_DIGIPOT_GT32_CS, IVT490_DIGIPOT_GT32_RESOLUTION, IVT490_DIGIPOT_GT32_MAX_RESISTANCE);

// Controller
Controller controller(GENERAL_CONTROL_VALUES_VALIDITY, IVT490_HEATING_CURVE_SLOPE);

void connectToWifi()
{
  LOG_INFO("Connecting to Wi-Fi...");
  WiFi.begin(WIFI_SSID, WIFI_PW);
}

void onWifiConnect(const WiFiEventStationModeGotIP &event)
{
  LOG_INFO("Connected to Wi-Fi.");
  last_mqtt_attempt = 0; // connect to MQTT at the next loop() rather than waiting
}

void onWifiDisconnect(const WiFiEventStationModeDisconnected &event)
{
  LOG_INFO("Disconnected from Wi-Fi.");
  wifiReconnectTimer.once(2, connectToWifi);
}

// Publish one message, or report that it was not queued. AsyncMqttClient
// refuses a publish (returns 0) when not connected, when its send queue is
// full or when heap is short; the caller stops its burst there instead of
// pushing the rest into a full queue (#29).
bool mqtt_publish(const char *topic, const char *payload)
{
  if (!mqtt_ready)
  {
    return false;
  }
  if (mqttClient.publish(topic, 0, false, payload) == 0)
  {
    LOG_ERROR("Publish refused (queue full or low heap): ", topic);
    return false;
  }
  return true;
}

void onMqttConnect(bool sessionPresent)
{
  LOG_INFO("Connected to MQTT.");
  mqttClient.subscribe((MQTT_BASE_TOPIC + "/controller/set/feed_temperature_target").c_str(), 0);
  mqttClient.subscribe((MQTT_BASE_TOPIC + "/controller/set/indoor_temperature_target").c_str(), 0);
  mqttClient.subscribe((MQTT_BASE_TOPIC + "/controller/set/indoor_temperature_actual").c_str(), 0);
  mqttClient.subscribe((MQTT_BASE_TOPIC + "/controller/set/outdoor_temperature_offset").c_str(), 0);
  mqttClient.subscribe((MQTT_BASE_TOPIC + "/controller/set/operating_mode").c_str(), 0);
  mqtt_ready = true;
}

// loop() reconnects (maintain_connectivity), not this callback.
void onMqttDisconnect(AsyncMqttClientDisconnectReason reason)
{
  mqtt_ready = false;
  LOG_INFO("Disconnected from MQTT.");
}

void onMqttSubscribe(uint16_t packetId, uint8_t qos)
{
  LOG_INFO("Subscribe acknowledged.");
  LOG_DEBUG("  packetId: ", packetId);
  LOG_DEBUG("  qos: ", qos);
}

void onMqttMessage(char *topic, char *payload, AsyncMqttClientMessageProperties properties, size_t len, size_t index, size_t total)
{
  LOG_INFO("MQTT message received on topic: ", topic);
  LOG_DEBUG("  qos: ", properties.qos);
  LOG_DEBUG("  dup: ", properties.dup);
  LOG_DEBUG("  retain: ", properties.retain);
  LOG_DEBUG("  len: ", len);
  LOG_DEBUG("  index: ", index);
  LOG_DEBUG("  total: ", total);

  if (String(topic).endsWith("/controller/set/feed_temperature_target"))
  {
    auto value = String(payload).toFloat();

    if (value == 0)
    {
      LOG_ERROR("Failed to parse payload as a float");
      return;
    }

    controller.set_feed_temperature_target(value);
  }
  else if (String(topic).endsWith("/controller/set/outdoor_temperature_offset"))
  {
    auto value = String(payload).toFloat();

    if (value == 0)
    {
      LOG_ERROR("Failed to parse payload as a float");
      return;
    }

    controller.set_outdoor_temperature_offset(value);
  }
  else if (String(topic).endsWith("/controller/set/indoor_temperature_target"))
  {
    auto value = String(payload).toFloat();

    if (value == 0)
    {
      LOG_ERROR("Failed to parse payload as a float");
      return;
    }

    controller.set_indoor_temperature_target(value);
  }
  else if (String(topic).endsWith("/controller/set/indoor_temperature_actual"))
  {
    auto value = String(payload).toFloat();

    if (value == 0)
    {
      LOG_ERROR("Failed to parse payload as a float");
      return;
    }

    controller.set_indoor_temperature(value);
  }
  else if (String(topic).endsWith("/controller/set/operating_mode"))
  {
    auto value = String(payload).toInt();

    if (value == 0)
    {
      LOG_ERROR("Failed to parse payload as a int");
      return;
    }
    else if (value > 3 || value < 1){
      LOG_ERROR("Could not cast to an OperatingMode:", value);
      return;
    }

    controller.set_operating_mode(static_cast<OperatingMode>(value));
  }
  else
  {
    LOG_ERROR("Received MQTT message on topic which we do not know how to handle:", topic);
  }
}

void onMqttPublish(uint16_t packetId)
{
  LOG_INFO("Publish acknowledged.");
  LOG_ERROR("  packetId: ", packetId);
}

// Returns false at the first publish that was not queued; the rest of the
// burst is then skipped until the next interval.
bool publish_json_object(String &topic, const JsonObject root)
{
  // Publish the whole state as a single JSON blob
  String json;
  serializeJson(root, json);

  LOG_DEBUG(json);

  if (!mqtt_publish(topic.c_str(), json.c_str()))
  {
    return false;
  }

  // Publish on individual topics
  for (auto pair : root)
  {
    auto key = pair.key().c_str();
    auto value = pair.value();
    LOG_DEBUG(key, value.as<String>());

    auto subtopic = (topic + String("/") + key);

    if (value.is<JsonObject>()){
      if (!publish_json_object(subtopic, value))
      {
        return false;
      }
      continue;
    }

    if (!mqtt_publish(subtopic.c_str(), value.as<String>().c_str()))
    {
      return false;
    }
  }
  return true;
}

void setup()
{
  Serial.begin(115200);

  // Disable vacation mode on boot
  pinMode(IVT490_EXT_IN_RELAY_PIN, OUTPUT);
  digitalWrite(IVT490_EXT_IN_RELAY_PIN, LOW);

  // IVT490 serial connection
  // Baud rate = 9600
  // IVT490 should output every 60th second
  ivtSerial.begin(9600);

  // Attach wifi handlers
  wifiConnectHandler = WiFi.onStationModeGotIP(onWifiConnect);
  wifiDisconnectHandler = WiFi.onStationModeDisconnected(onWifiDisconnect);

  // MQTT handlers
  mqttClient.onConnect(onMqttConnect);
  mqttClient.onDisconnect(onMqttDisconnect);
  mqttClient.onSubscribe(onMqttSubscribe);
  mqttClient.onMessage(onMqttMessage);
  mqttClient.onPublish(onMqttPublish);

  // Set connection details
  mqttClient.setServer(MQTT_HOST, MQTT_PORT);

  mqttClient.setCredentials(MQTT_USER, MQTT_PW);

  // Connect to wifi; loop() connects to the broker once Wi-Fi is up
  connectToWifi();

  // Configure controller
  controller.set_indoor_temperature_target(20.0);
  controller.set_indoor_temperature_weight(IVT490_INDOOR_TEMPERATURE_FEEDBACK_CONTROL_WEIGHT);
  controller.set_summer_temperature_limit(IVT490_SUMMER_TEMPERATURE_LIMIT);

  // Read ADCs continuously
  app.onRepeat(IVT490_ADC_SAMPLING_INTERVAL, []()
               {
                // Read into app_state
                 GT2_reader.read(app_state.ivt490.GT2);
                 GT3_2_reader.read(app_state.ivt490.GT3_2);
                });


  // Run control code
  app.onRepeat(IVT490_CONTROL_INTERVAL, []()
               {
                 LOG_DEBUG("Running control code...");

                 auto control_values = controller.get_control_values(app_state.ivt490);

                 // Control feed temperature
                 GT2_emulator.set_target_value(control_values.GT2);

                 // Make sure EXT_IN relay is in correct position
                 digitalWrite(IVT490_EXT_IN_RELAY_PIN, control_values.enable_vacation_mode);

                 // Control boiler (GT3_2 emulator)
                  GT3_2_emulator.set_target_value(control_values.GT3_2);
 });

  // Serial listener to IVT490
  app.onAvailable(ivtSerial, []()
                  {
                    auto raw = ivtSerial.readStringUntil('\n');
                    LOG_INFO("Received serial data from IVT490:", raw);

                    LOG_INFO("Publishing raw output to MQTT broker...");
                    mqtt_publish((MQTT_BASE_TOPIC + String("/ivt490/raw")).c_str(), raw.c_str());

                    if (parse_serial(raw, app_state.ivt490.serial) < 0)
                    {
                      LOG_ERROR("Failed parsing serial message from IVT490!");
                      return;
                    }

                    LOG_INFO("Successfully parsed serial message from IVT490.");

                    if (!IVT490_serial_connection_is_initialized){
                      IVT490_serial_connection_is_initialized = true;
                      LOG_INFO("Serial connection to IVT490 initialized correctly, enabling state publishing");
                      app.onRepeat(GENERAL_STATE_PUBLISH_INTERVAL, []
                                  {
                                      if (!mqtt_ready)
                                      {
                                        return;
                                      }

                                      LOG_INFO("Publishing to MQTT broker...");

                                      // IVT490 state
                                      auto doc = app_state.ivt490.serialize();
                                      auto topic = MQTT_BASE_TOPIC + String("/ivt490/state");
                                      auto object = doc.as<JsonObject>();
                                      if (!publish_json_object(topic, object))
                                      {
                                        return;
                                      }

                                      doc.clear();

                                      // Controller state
                                      doc = controller.serialize();
                                      topic = MQTT_BASE_TOPIC + String("/controller/state");
                                      object = doc.as<JsonObject>();
                                      publish_json_object(topic, object);
                                      });
                    }

                    LOG_INFO("Adjusting thermistor emulator corrections");
                    GT2_emulator.adjust_correction(app_state.ivt490.serial.GT2);
                    GT3_2_emulator.adjust_correction(app_state.ivt490.serial.GT3_2); });

  // Configure OTA
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.begin();
  httpUpdater.setup(&httpServer, "/update", OTA_USERNAME, OTA_PASSWORD);
  httpServer.begin();
  app.onTick([]()
             {
               ArduinoOTA.handle();
               httpServer.handleClient(); });

  LOG_INFO("Setup complete, waiting for serial connection to IVT490 to initialize...");
}

// The MQTT connection and both restarts live here rather than in ReactESP
// callbacks or Tickers. On 2026-10-31 the board dropped off the network for
// 17.7 h and its scheduled daily restart (an onDelay) never fired; these
// checks need nothing but loop() running and millis(). connect() returns at
// once and does nothing while a connection is already being set up.
void maintain_connectivity()
{
  uint32_t now = millis();

  if (WiFi.isConnected() && !mqttClient.connected() &&
      (last_mqtt_attempt == 0 || now - last_mqtt_attempt >= MQTT_RECONNECT_INTERVAL))
  {
    last_mqtt_attempt = now;
    LOG_INFO("Connecting to MQTT...");
    mqttClient.connect();
  }

  if (WiFi.isConnected() && mqttClient.connected())
  {
    last_connected = now;
  }
  else if (now - last_connected >= CONNECTIVITY_WATCHDOG_TIMEOUT)
  {
    LOG_ERROR("Wi-Fi or MQTT down beyond the watchdog timeout, restarting");
    ESP.restart();
  }

  // Reset once a day to avoid mysterious fails...
  if (now >= DAILY_RESTART_INTERVAL)
  {
    ESP.restart();
  }
}

void loop()
{
  maintain_connectivity();
  app.tick();
}
