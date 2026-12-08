// ============================================================================
// MQTT remote link — see mqtt_link.h for the design summary.
//
// Lifecycle (one small manager task + esp-mqtt's own task):
//
//   wait for config ─▶ wait for Wi-Fi (shared station, ssh_tunnel.cpp)
//     ─▶ build esp-mqtt client (TLS against the stored CA, last-will set)
//     ─▶ esp-mqtt runs: CONNECTED → subscribe h2d/+, publish presence;
//        DATA → line handler; drops are retried by esp-mqtt itself
//     ─▶ on reconfigure (cfg generation bump): stop, destroy, start over.
//
// esp_mqtt_client_stop must not be called from the event task, which is
// why teardown lives on the manager task.
// ============================================================================

#include "mqtt_link.h"
#include "remote_link.h"
#include "sdkconfig.h"
#include "ssh_tunnel.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstring>

static const char *TAG = "mqtt-link";

const char *mqtt_state_name(MqttLinkState s) {
  switch (s) {
  case MqttLinkState::Off:
    return "off";
  case MqttLinkState::WaitingWifi:
    return "waiting_wifi";
  case MqttLinkState::Connecting:
    return "connecting";
  case MqttLinkState::Connected:
    return "connected";
  case MqttLinkState::Down:
    return "down";
  }
  return "?";
}

#ifdef CONFIG_CC_MQTT_LINK

#include <mqtt_client.h>

// ----------------------------------------------------------------------------
// Runtime state
// ----------------------------------------------------------------------------

static volatile MqttLinkState s_state = MqttLinkState::Off;
static volatile uint32_t s_cfg_gen = 0;  // bumped by mqtt_link_apply_config()
static char s_last_error[96] = {0};
static MqttLineHandler s_handler = nullptr;

static esp_mqtt_client_handle_t s_client = nullptr;
static MqttLinkConfig s_cfg;            // config the live client runs
static char s_ca[MQTT_CA_PEM_MAX + 1];  // must outlive the client
static char s_boot_id[9] = {0};         // random per boot
static char s_sub_topic[64];            // csb/<device>/h2d/+
static char s_presence_topic[64];       // csb/<device>/presence
static char s_will_msg[64];

static void set_error(const char *msg) {
  strncpy(s_last_error, msg ? msg : "", sizeof(s_last_error) - 1);
  s_last_error[sizeof(s_last_error) - 1] = '\0';
}

// ----------------------------------------------------------------------------
// Bridge bookkeeping — one entry per topic suffix seen recently, so status
// and pong can report how many bridges are talking. Purely informational;
// an evicted bridge's lines still work (replies name the topic directly).
// ----------------------------------------------------------------------------

static constexpr int MAX_BRIDGES = 4;
static constexpr int64_t BRIDGE_AGE_US = 10LL * 60 * 1000 * 1000;
static constexpr size_t BRIDGE_ID_MAX = 65;   // MQTT username (FIRMWARE.md v1.5)
static constexpr size_t MQTT_LINE_MAX = 512;  // mirrors the SSH ingress

struct MqttBridgeRef {
  char id[BRIDGE_ID_MAX];
  int64_t last_seen_us;
};

static MqttBridgeRef s_bridges[MAX_BRIDGES];

static MqttBridgeRef *bridge_touch(const char *id) {
  const int64_t now = esp_timer_get_time();
  MqttBridgeRef *oldest = &s_bridges[0];
  for (auto &b : s_bridges) {
    if (b.id[0] && strcmp(b.id, id) == 0) {
      b.last_seen_us = now;
      return &b;
    }
    if (b.last_seen_us < oldest->last_seen_us) oldest = &b;
  }
  for (auto &b : s_bridges) {
    if (!b.id[0]) {
      oldest = &b;
      break;
    }
  }
  strncpy(oldest->id, id, sizeof(oldest->id) - 1);
  oldest->id[sizeof(oldest->id) - 1] = '\0';
  oldest->last_seen_us = now;
  return oldest;
}

int mqtt_link_client_count() {
  const int64_t now = esp_timer_get_time();
  int n = 0;
  for (auto &b : s_bridges) {
    if (b.id[0] && now - b.last_seen_us < BRIDGE_AGE_US) n++;
  }
  return n;
}

// ----------------------------------------------------------------------------
// esp-mqtt events
// ----------------------------------------------------------------------------

static void publish_presence() {
  char msg[96];
  const int n =
      snprintf(msg, sizeof(msg),
               "{\"type\":\"presence\",\"online\":true,\"boot_id\":\"%s\",\"uptime_ms\":%lld}",
               s_boot_id, static_cast<long long>(esp_timer_get_time() / 1000));
  if (n > 0 && n < static_cast<int>(sizeof(msg)))
    esp_mqtt_client_publish(s_client, s_presence_topic, msg, n, 1, 1 /* retain */);
}

static void on_mqtt_event(void *, esp_event_base_t, int32_t event_id, void *event_data) {
  auto *event = static_cast<esp_mqtt_event_handle_t>(event_data);
  switch (static_cast<esp_mqtt_event_id_t>(event_id)) {
  case MQTT_EVENT_CONNECTED: {
    s_state = MqttLinkState::Connected;
    set_error("");
    esp_mqtt_client_subscribe(s_client, s_sub_topic, 1);
    publish_presence();
    ESP_LOGI(TAG, "connected to %s:%u; subscribed %s", s_cfg.host, s_cfg.port, s_sub_topic);
    ESP_LOGI(TAG, "heap after connect: free=%u", (unsigned)esp_get_free_heap_size());
    break;
  }
  case MQTT_EVENT_DISCONNECTED:
    if (s_state == MqttLinkState::Connected) ESP_LOGW(TAG, "disconnected; esp-mqtt will retry");
    s_state = MqttLinkState::Down;
    break;
  case MQTT_EVENT_DATA: {
    // Our lines are <= 512 bytes and the rx buffer is 4 KB, so a
    // fragmented message is foreign traffic; drop it.
    if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
      ESP_LOGW(TAG, "oversized message on %.*s dropped (%d bytes)", event->topic_len, event->topic,
               event->total_data_len);
      break;
    }
    // Topic: csb/<device>/h2d/<bridge> — take the suffix after the last '/'.
    const char *topic_end = event->topic + event->topic_len;
    const char *suffix = topic_end;
    while (suffix > event->topic && suffix[-1] != '/')
      suffix--;
    const size_t suffix_len = static_cast<size_t>(topic_end - suffix);
    if (suffix_len == 0 || suffix_len >= BRIDGE_ID_MAX) break;
    char id[BRIDGE_ID_MAX];
    memcpy(id, suffix, suffix_len);
    id[suffix_len] = '\0';

    char line[MQTT_LINE_MAX];
    size_t len = static_cast<size_t>(event->data_len);
    if (len >= sizeof(line)) break;  // over-long line: drop, like the other ingresses
    memcpy(line, event->data, len);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      len--;
    line[len] = '\0';
    if (len > 0 && s_handler) s_handler(line, len, bridge_touch(id));
    break;
  }
  case MQTT_EVENT_ERROR: {
    const auto *err = event->error_handle;
    if (err && err->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
      char msg[sizeof(s_last_error)];
      snprintf(msg, sizeof(msg), "transport: esp-tls 0x%x, sock errno %d",
               err->esp_tls_last_esp_err, err->esp_transport_sock_errno);
      set_error(msg);
    } else if (err && err->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
      char msg[sizeof(s_last_error)];
      snprintf(msg, sizeof(msg), "broker refused connect (0x%x): check user/pass",
               err->connect_return_code);
      set_error(msg);
    } else {
      set_error("mqtt error");
    }
    ESP_LOGW(TAG, "error: %s", s_last_error);
    break;
  }
  default:
    break;
  }
}

// ----------------------------------------------------------------------------
// Manager task — owns client start/stop so reconfigures never run on the
// esp-mqtt event task.
// ----------------------------------------------------------------------------

static bool client_up(const MqttLinkConfig &cfg) {
  s_cfg = cfg;
  snprintf(s_sub_topic, sizeof(s_sub_topic), "csb/%s/h2d/+", cfg.device);
  snprintf(s_presence_topic, sizeof(s_presence_topic), "csb/%s/presence", cfg.device);
  snprintf(s_will_msg, sizeof(s_will_msg), "{\"type\":\"presence\",\"online\":false}");

  char uri[300];
  snprintf(uri, sizeof(uri), "mqtts://%s:%u", cfg.host, cfg.port);

  esp_mqtt_client_config_t mc = {};
  mc.broker.address.uri = uri;
  mc.broker.verification.certificate = s_ca;  // the instance CA, nothing else
  mc.credentials.username = s_cfg.user;
  mc.credentials.client_id = s_cfg.user;
  mc.credentials.authentication.password = s_cfg.pass;
  mc.session.last_will.topic = s_presence_topic;
  mc.session.last_will.msg = s_will_msg;
  mc.session.last_will.qos = 1;
  mc.session.last_will.retain = true;
  mc.session.keepalive = 20;
  mc.network.reconnect_timeout_ms = CONFIG_CC_MQTT_RECONNECT_MS;
  mc.buffer.size = 4096;  // fits the 2 KB pong with margin
  mc.task.stack_size = CONFIG_CC_MQTT_TASK_STACK;

  s_client = esp_mqtt_client_init(&mc);
  if (!s_client) {
    ESP_LOGE(TAG, "client init failed");
    set_error("client init failed");
    return false;
  }
  esp_mqtt_client_register_event(s_client, static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID),
                                 on_mqtt_event, nullptr);
  s_state = MqttLinkState::Connecting;
  if (esp_mqtt_client_start(s_client) != ESP_OK) {
    ESP_LOGE(TAG, "client start failed");
    set_error("client start failed");
    esp_mqtt_client_destroy(s_client);
    s_client = nullptr;
    return false;
  }
  return true;
}

static void client_down() {
  if (!s_client) return;
  esp_mqtt_client_stop(s_client);
  esp_mqtt_client_destroy(s_client);
  s_client = nullptr;
  memset(s_bridges, 0, sizeof(s_bridges));
}

static void mqtt_task(void *) {
  for (;;) {
    const uint32_t gen = s_cfg_gen;
    MqttLinkConfig cfg;
    remote_link_load_mqtt(cfg);
    RemoteLinkConfig rl;
    remote_link_load(rl);
    const size_t ca_len = remote_link_mqtt_ca(s_ca, sizeof(s_ca));
    const bool ready = cfg.enabled && cfg.complete() && ca_len > 0 && rl.wifi_complete();

    if (!ready) {
      s_state = MqttLinkState::Off;
      if (cfg.enabled)
        ESP_LOGW(TAG, "link enabled but incomplete (%s%s%s) — waiting for provisioning",
                 rl.wifi_complete() ? "" : "no wifi; ", cfg.complete() ? "" : "no mqtt settings; ",
                 ca_len > 0 ? "" : "no ca");
      while (gen == s_cfg_gen)
        vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    s_state = MqttLinkState::WaitingWifi;
    EventGroupHandle_t eg = tunnel_wifi_events();
    while (gen == s_cfg_gen && (!eg || !(xEventGroupWaitBits(eg, TUNNEL_WIFI_CONNECTED_BIT, pdFALSE,
                                                             pdTRUE, pdMS_TO_TICKS(1000)) &
                                         TUNNEL_WIFI_CONNECTED_BIT))) {
      // waiting; the SSH module owns the station and logs its own progress
    }
    if (gen != s_cfg_gen) continue;

    ESP_LOGI(TAG, "starting client: %s@%s:%u device %s", cfg.user, cfg.host, cfg.port, cfg.device);
    if (client_up(cfg)) {
      // esp-mqtt reconnects on its own; only a reconfigure tears it down.
      while (gen == s_cfg_gen)
        vTaskDelay(pdMS_TO_TICKS(500));
      ESP_LOGI(TAG, "reconfigured; restarting link");
      client_down();
    } else {
      s_state = MqttLinkState::Down;
      while (gen == s_cfg_gen)
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
  }
}

// ----------------------------------------------------------------------------
// Public API
// ----------------------------------------------------------------------------

void mqtt_link_start(MqttLineHandler handler) {
  s_handler = handler;
  snprintf(s_boot_id, sizeof(s_boot_id), "%08lx", static_cast<unsigned long>(esp_random()));

  MqttLinkConfig cfg;
  remote_link_load_mqtt(cfg);
  ESP_LOGI(TAG, "mqtt link: %s%s (boot_id %s)", cfg.enabled ? "enabled" : "disabled",
           cfg.enabled && !(cfg.complete() && remote_link_has_mqtt_ca())
               ? " (incomplete — provision over USB)"
               : "",
           s_boot_id);

  if (xTaskCreate(mqtt_task, "mqtt_link", 4096, nullptr, 4, nullptr) != pdPASS) {
    ESP_LOGE(TAG, "failed to create mqtt manager task");
  }
}

void mqtt_link_apply_config() {
  s_cfg_gen = s_cfg_gen + 1;  // the manager task notices and restarts
}

bool mqtt_link_write(MqttBridgeRef *to, const char *buf, size_t n) {
  if (!to || !to->id[0] || !s_client || s_state != MqttLinkState::Connected) return false;
  char topic[128];
  const int tn = snprintf(topic, sizeof(topic), "csb/%s/d2h/%s", s_cfg.device, to->id);
  if (tn <= 0 || tn >= static_cast<int>(sizeof(topic))) return false;
  return esp_mqtt_client_publish(s_client, topic, buf, static_cast<int>(n), 1, 0) >= 0;
}

bool mqtt_link_is_connected() {
  return s_state == MqttLinkState::Connected;
}
MqttLinkState mqtt_link_state() {
  return s_state;
}

int mqtt_link_json_status(char *out, size_t cap) {
  MqttLinkConfig cfg;
  remote_link_load_mqtt(cfg);
  TunnelStatus w;
  ssh_tunnel_status(w);  // Wi-Fi half is shared with the SSH link
  char host[520], user[140], dev[80], err[220], ssid[80];
  json_escape(cfg.host, host, sizeof(host));
  json_escape(cfg.user, user, sizeof(user));
  json_escape(cfg.device, dev, sizeof(dev));
  json_escape(s_last_error, err, sizeof(err));
  RemoteLinkConfig rl;
  remote_link_load(rl);
  json_escape(rl.ssid, ssid, sizeof(ssid));
  const bool provisioned = cfg.complete() && remote_link_has_mqtt_ca() && rl.wifi_complete();
  const int n = snprintf(
      out, cap,
      "{\"type\":\"mqtt_status\","
      "\"enabled\":%s,\"provisioned\":%s,"
      "\"wifi\":{\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"mac\":\"%s\"},"
      "\"mqtt\":{\"state\":\"%s\",\"host\":\"%s\",\"port\":%u,\"user\":\"%s\",\"device\":\"%s\","
      "\"has_ca\":%s,\"clients\":%d,\"last_error\":%s%s%s},"
      "\"uptime_ms\":%lld}\n",
      cfg.enabled ? "true" : "false", provisioned ? "true" : "false", tunnel_wifi_name(w.wifi),
      ssid, w.ip, w.rssi, w.mac, mqtt_state_name(s_state), host, cfg.port, user, dev,
      remote_link_has_mqtt_ca() ? "true" : "false", mqtt_link_client_count(),
      s_last_error[0] ? "\"" : "null", err, s_last_error[0] ? "\"" : "",
      static_cast<long long>(esp_timer_get_time() / 1000));
  return (n > 0 && static_cast<size_t>(n) < cap) ? n : 0;
}

int mqtt_link_json_summary(char *out, size_t cap) {
  const int n = snprintf(out, cap, "\"mqtt\":{\"state\":\"%s\",\"clients\":%d},",
                         mqtt_state_name(s_state), mqtt_link_client_count());
  return (n > 0 && static_cast<size_t>(n) < cap) ? n : 0;
}

#else  // !CONFIG_CC_MQTT_LINK — every entry point is a no-op

void mqtt_link_start(MqttLineHandler) {
  ESP_LOGI(TAG, "mqtt link not compiled in (CONFIG_CC_MQTT_LINK=n)");
}
void mqtt_link_apply_config() {}
bool mqtt_link_write(MqttBridgeRef *, const char *, size_t) {
  return false;
}
bool mqtt_link_is_connected() {
  return false;
}
MqttLinkState mqtt_link_state() {
  return MqttLinkState::Off;
}
int mqtt_link_client_count() {
  return 0;
}
int mqtt_link_json_status(char *, size_t) {
  return 0;
}
int mqtt_link_json_summary(char *, size_t) {
  return 0;
}

#endif  // CONFIG_CC_MQTT_LINK
