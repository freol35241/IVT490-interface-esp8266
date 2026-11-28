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
#ifndef DIAGNOSTICS_PUBLISH_INTERVAL
#define DIAGNOSTICS_PUBLISH_INTERVAL 60000 // milliseconds
#endif


reactesp::ReactESP app;

AsyncMqttClient mqttClient;

// True from the moment the subscriptions are queued after a connect until the
// next disconnect. Nothing is published outside it, so a state burst can never
// start on a connection that is still being set up or already gone (#29).
bool mqtt_ready = false;

// Topic prefix, built once. MQTT_BASE_TOPIC is a String in config.h; copying
// it here keeps config.h unchanged.
char base_topic[96];

// Connection bookkeeping
uint32_t last_mqtt_attempt = 0;
uint32_t last_connected = 0;
uint32_t mqtt_connects = 0;
uint32_t publish_failures = 0; // publishes the client refused: queue full or low heap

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
    publish_failures++;
    LOG_ERROR("Publish refused (queue full or low heap): ", topic);
    return false;
  }
  return true;
}

void subscribe(const char *suffix)
{
  char topic[160];
  snprintf(topic, sizeof(topic), "%s%s", base_topic, suffix);
  mqttClient.subscribe(topic, 0);
}

void onMqttConnect(bool sessionPresent)
{
  LOG_INFO("Connected to MQTT.");
  subscribe("/controller/set/feed_temperature_target");
  subscribe("/controller/set/indoor_temperature_target");
  subscribe("/controller/set/indoor_temperature_actual");
  subscribe("/controller/set/outdoor_temperature_offset");
  subscribe("/controller/set/operating_mode");
  mqtt_connects++;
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

bool topic_ends_with(const char *topic, const char *suffix)
{
  size_t topic_len = strlen(topic);
  size_t suffix_len = strlen(suffix);
  return topic_len >= suffix_len && strcmp(topic + topic_len - suffix_len, suffix) == 0;
}

// Parse a whole payload as a number. False for an empty payload, trailing
// garbage, or (for floats) NaN/inf. atof()/atol() returned 0 for all of those,
// so 0 used to be rejected as a parse failure, and a real 0 with it (issue
// #37): an outdoor_temperature_offset of 0 was dropped and the previous offset
// stayed until it expired.
bool parse_float(const char *text, float &out)
{
  char *end;
  float value = strtof(text, &end);
  if (end == text) // nothing converted; checked before the skip below moves `end`
    return false;
  while (isspace((unsigned char)*end))
    end++;
  if (*end != '\0' || !isfinite(value))
    return false;
  out = value;
  return true;
}

bool parse_long(const char *text, long &out)
{
  char *end;
  long value = strtol(text, &end, 10);
  if (end == text) // nothing converted; checked before the skip below moves `end`
    return false;
  while (isspace((unsigned char)*end))
    end++;
  if (*end != '\0')
    return false;
  out = value;
  return true;
}

void onMqttMessage(char *topic, char *payload_bytes, AsyncMqttClientMessageProperties properties, size_t len, size_t index, size_t total)
{
  LOG_INFO("MQTT message received on topic: ", topic);
  LOG_DEBUG("  len: ", len);

  // AsyncMqttClient's payload is not NUL-terminated, and a long one arrives
  // in pieces (index/total). Every value handled here is a short number;
  // anything that does not fit in one piece of 31 bytes is not one, and is
  // rejected rather than parsed from its start.
  char payload[32];
  if (index != 0 || len != total || len >= sizeof(payload))
  {
    LOG_ERROR("Payload too long, ignored on topic: ", topic);
    return;
  }
  memcpy(payload, payload_bytes, len);
  payload[len] = '\0';

  float value;
  if (topic_ends_with(topic, "/controller/set/operating_mode"))
  {
    long mode;
    if (!parse_long(payload, mode))
    {
      LOG_ERROR("Failed to parse payload as an int");
      return;
    }
    if (mode > 3 || mode < 1)
    {
      LOG_ERROR("Could not cast to an OperatingMode:", mode);
      return;
    }
    controller.set_operating_mode(static_cast<OperatingMode>(mode));
  }
  else if (!parse_float(payload, value))
  {
    LOG_ERROR("Failed to parse payload as a float on topic: ", topic);
  }
  else if (topic_ends_with(topic, "/controller/set/feed_temperature_target"))
  {
    controller.set_feed_temperature_target(value);
  }
  else if (topic_ends_with(topic, "/controller/set/outdoor_temperature_offset"))
  {
    controller.set_outdoor_temperature_offset(value);
  }
  else if (topic_ends_with(topic, "/controller/set/indoor_temperature_target"))
  {
    controller.set_indoor_temperature_target(value);
  }
  else if (topic_ends_with(topic, "/controller/set/indoor_temperature_actual"))
  {
    controller.set_indoor_temperature(value);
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

// The whole-document blob for each object. Static so it is not a fresh heap
// allocation every publish interval; it must hold the largest blob, the
// /ivt490/state document.
#ifndef STATE_JSON_BUFFER_SIZE
#define STATE_JSON_BUFFER_SIZE 2048
#endif
char json_buffer[STATE_JSON_BUFFER_SIZE];
uint32_t oversize_skips = 0;

// One document for both state publishes, which run one after the other.
// Static for the same reason: it replaces a 4096- and a 1024-byte heap
// allocation every GENERAL_STATE_PUBLISH_INTERVAL. Sized from the members
// the serializers write, with headroom; a fill that overflows is skipped and
// counted in oversize_skips rather than published short.
constexpr size_t STATE_DOC_CAPACITY =
    2 * JSON_OBJECT_SIZE(IVT490::State::STATE_DOC_SLOTS > Controller::STATE_DOC_SLOTS
                             ? IVT490::State::STATE_DOC_SLOTS
                             : Controller::STATE_DOC_SLOTS);
StaticJsonDocument<STATE_DOC_CAPACITY> state_doc;
size_t state_doc_peak = 0; // largest memoryUsage() seen

// Publish `root` as one JSON blob on `topic`, then each leaf on its own
// subtopic, recursing into nested objects (which also get their own blob).
// The topic tree and the payload text are unchanged from the String-based
// version: serializeJson() of a number or bool gives the same text as
// JsonVariant::as<String>() did.
//
// `topic` is a buffer of `capacity` bytes; subtopics are appended in place
// and the original length restored afterwards, so no String is built.
// Returns false at the first publish that was not queued; the rest of the
// burst is then skipped until the next interval.
bool publish_json_object(char *topic, size_t capacity, const JsonObject root)
{
  // Publish the whole state as a single JSON blob
  if (measureJson(root) < sizeof(json_buffer))
  {
    serializeJson(root, json_buffer, sizeof(json_buffer));
    LOG_DEBUG(json_buffer);
    if (!mqtt_publish(topic, json_buffer))
    {
      return false;
    }
  }
  else
  {
    oversize_skips++;
    LOG_ERROR("Skipping JSON blob larger than its buffer on topic: ", topic);
  }

  // Publish on individual topics
  size_t topic_len = strlen(topic);
  char value_text[32];
  for (auto pair : root)
  {
    const char *key = pair.key().c_str();
    auto value = pair.value();

    int written = snprintf(topic + topic_len, capacity - topic_len, "/%s", key);
    if (written < 0 || (size_t)written >= capacity - topic_len)
    {
      topic[topic_len] = '\0';
      LOG_ERROR("Subtopic too long, skipped: ", key);
      continue;
    }

    bool ok;
    if (value.is<JsonObject>())
    {
      ok = publish_json_object(topic, capacity, value.as<JsonObject>());
    }
    else
    {
      serializeJson(value, value_text, sizeof(value_text));
      LOG_DEBUG(key, value_text);
      ok = mqtt_publish(topic, value_text);
    }

    topic[topic_len] = '\0';
    if (!ok)
    {
      return false;
    }
  }
  return true;
}

bool publish_state_doc(char *topic, size_t capacity)
{
  state_doc_peak = max(state_doc_peak, state_doc.memoryUsage());
  if (state_doc.overflowed())
  {
    oversize_skips++;
    LOG_ERROR("State document overflowed, skipped: ", topic);
    return true; // nothing was refused; the next document can still go
  }
  return publish_json_object(topic, capacity, state_doc.as<JsonObject>());
}

// One IVT490 sentence. The read BLOCKS until the newline, or until 1 s
// without a byte, as readStringUntil() did before this buffer replaced its
// String: the loop is held while a sentence arrives (~0.2 s at 9600 baud),
// and a sentence cut short by lost bytes ends at the timeout as a fragment,
// which parse_serial refuses. It is never kept to be glued to the next
// sentence, 60 s later.
#ifndef SERIAL_LINE_BUFFER_SIZE
#define SERIAL_LINE_BUFFER_SIZE 512
#endif
char serial_line[SERIAL_LINE_BUFFER_SIZE];
uint32_t serial_overflows = 0;
// Sentences parse_serial refused: too few fields (a fragment ended by the
// read's timeout), or more than 37. The previous state stands.
uint32_t serial_rejects = 0;
// Times SoftwareSerial reported bytes dropped for want of buffer: what
// destroyed sentences before its buffers were sized for one. Expect 0.
uint32_t serial_rx_overflows = 0;

// Board health, on its own subtree so nothing that reads ivt490/state or
// controller/state sees it. The topics are the ones the PubSubClient firmware
// published, plus serial_rx_overflows.
void publish_diagnostics()
{
  if (!mqtt_ready)
  {
    return;
  }

  char topic[160];
  char value[48];
  struct
  {
    const char *name;
    uint32_t value;
  } numbers[] = {
      {"free_heap", ESP.getFreeHeap()},
      {"max_free_block", ESP.getMaxFreeBlockSize()},
      {"heap_fragmentation", ESP.getHeapFragmentation()},
      {"uptime_s", millis() / 1000},
      {"mqtt_connects", mqtt_connects},
      {"publish_failures", publish_failures},
      {"oversize_skips", oversize_skips},
      {"serial_overflows", serial_overflows},
      {"serial_rejects", serial_rejects},
      {"serial_rx_overflows", serial_rx_overflows},
      {"state_doc_peak", state_doc_peak},
  };
  for (auto &n : numbers)
  {
    snprintf(topic, sizeof(topic), "%s/diagnostics/%s", base_topic, n.name);
    snprintf(value, sizeof(value), "%lu", (unsigned long)n.value);
    if (!mqtt_publish(topic, value))
    {
      return;
    }
  }

  snprintf(topic, sizeof(topic), "%s/diagnostics/wifi_rssi", base_topic);
  snprintf(value, sizeof(value), "%d", WiFi.RSSI());
  mqtt_publish(topic, value);

  snprintf(topic, sizeof(topic), "%s/diagnostics/reset_reason", base_topic);
  strlcpy(value, ESP.getResetReason().c_str(), sizeof(value));
  mqtt_publish(topic, value);
}

void setup()
{
  Serial.begin(115200);

  strlcpy(base_topic, String(MQTT_BASE_TOPIC).c_str(), sizeof(base_topic));

  // Disable vacation mode on boot
  pinMode(IVT490_EXT_IN_RELAY_PIN, OUTPUT);
  digitalWrite(IVT490_EXT_IN_RELAY_PIN, LOW);

  // IVT490 serial connection
  // Baud rate = 9600
  // IVT490 should output every 60th second
  // Buffers for a whole sentence (205 bytes, ~1,040 edges) arriving while the
  // loop is busy. EspSoftwareSerial's defaults hold 64 bytes, decoded from
  // the edges only when the loop reads, and drop the rest silently: a loop
  // busy for more than ~67 ms while a sentence arrived lost its tail. The
  // state publish (serializing, and DEBUG logging at 115200 baud) keeps it
  // busy far longer. Costs ~6.4 kB of heap.
  ivtSerial.begin(9600, SWSERIAL_8N1, IVT490_SERIAL_RX, -1, false, 256, 1536);
  ivtSerial.setTimeout(1000); // the sentence read's silence limit; Stream's default, stated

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

  // Board diagnostics
  app.onRepeat(DIAGNOSTICS_PUBLISH_INTERVAL, publish_diagnostics);

  // Serial listener to IVT490
  app.onAvailable(ivtSerial, []()
                  {
                    size_t n = ivtSerial.readBytesUntil('\n', serial_line, sizeof(serial_line) - 1);
                    serial_line[n] = '\0';
                    if (ivtSerial.overflow()) // reads and clears the flag
                    {
                      serial_rx_overflows++;
                      LOG_ERROR("SoftwareSerial dropped bytes: its buffer was full");
                    }
                    if (n == sizeof(serial_line) - 1)
                    {
                      // Filled without a newline: not a sentence. The rest of
                      // the line is read, and refused, as the next one.
                      serial_overflows++;
                      LOG_ERROR("Serial line from IVT490 longer than its buffer, dropped");
                      return;
                    }
                    const char *raw = serial_line;
                    LOG_INFO("Received serial data from IVT490:", raw);

                    LOG_INFO("Publishing raw output to MQTT broker...");
                    char raw_topic[160];
                    snprintf(raw_topic, sizeof(raw_topic), "%s/ivt490/raw", base_topic);
                    mqtt_publish(raw_topic, raw);

                    if (parse_serial(raw, app_state.ivt490.serial) < 0)
                    {
                      serial_rejects++;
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
                                      char topic[160];

                                      // IVT490 state
                                      app_state.ivt490.serialize(state_doc);
                                      snprintf(topic, sizeof(topic), "%s/ivt490/state", base_topic);
                                      if (!publish_state_doc(topic, sizeof(topic)))
                                      {
                                        return;
                                      }

                                      // Controller state
                                      controller.serialize(state_doc);
                                      snprintf(topic, sizeof(topic), "%s/controller/state", base_topic);
                                      publish_state_doc(topic, sizeof(topic));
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
