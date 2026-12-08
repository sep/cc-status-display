#pragma once

// ============================================================================
// MQTT remote link — third ingress for the NDJSON wire protocol
// (FIRMWARE.md §8, "Remote link over MQTT (v1.5)").
//
// The ESP32 dials out to the provisioned broker over TLS (server verified
// against the instance CA stored in NVS, nothing else) and subscribes to
// csb/<device>/h2d/+. Each distinct topic suffix is a bridge, the MQTT
// analogue of an SSH channel: lines from csb/<device>/h2d/<bridge> go to
// the firmware's line handler with an opaque MqttBridgeRef*, and replies
// go back on csb/<device>/d2h/<bridge>. A retained presence message (and
// a broker-held last-will) tells bridges when this device (re)booted.
//
// Configuration comes from NVS (remote_link.h); nothing is compiled in.
// mqtt_link_apply_config() re-reads NVS and restarts what needs it.
//
// Threading: esp-mqtt delivers events on its own task; the line handler
// runs synchronously there, so calling mqtt_link_write() from inside the
// handler is safe (esp_mqtt_client_publish is thread-safe regardless).
// ============================================================================

#include <stddef.h>

struct MqttBridgeRef;  // opaque; valid only for the duration of the handler call

using MqttLineHandler = void (*)(const char *line, size_t len, MqttBridgeRef *reply_to);

enum class MqttLinkState { Off, WaitingWifi, Connecting, Connected, Down };

// Initialise the link task. Does nothing visible until NVS says enabled.
// No-op (logs once) when CONFIG_CC_MQTT_LINK=n. Call after
// ssh_tunnel_start(), which owns the shared Wi-Fi station.
void mqtt_link_start(MqttLineHandler handler);

// Re-read NVS and apply: (re)start or stop the client. Safe from any task.
void mqtt_link_apply_config();

// Publish a reply to the bridge a line arrived from. Only valid with the
// reply_to of a live handler call (same task).
bool mqtt_link_write(MqttBridgeRef *to, const char *buf, size_t n);

bool mqtt_link_is_connected();
MqttLinkState mqtt_link_state();
int mqtt_link_client_count();

const char *mqtt_state_name(MqttLinkState s);

// Full `mqtt_status` reply line (with '\n'); returns length or 0.
int mqtt_link_json_status(char *out, size_t cap);
// `"mqtt":{"state":…,"clients":N},` fragment for pong (trailing comma
// included); returns length or 0.
int mqtt_link_json_summary(char *out, size_t cap);
