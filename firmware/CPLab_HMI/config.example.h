// Copy this file to config.h (same folder) and fill in your values.
// config.h is ignored by Git. Values below are placeholders / suggested defaults:
// check them against the config.h you flashed on the lab Tab5.
#pragma once

// ===== Network (secret: never commit config.h) =====
#define WIFI_SSID    "your-wifi"
#define WIFI_PASS    "your-password"
#define BROKER_HOST  "192.168.0.10"   // laptop running Mosquitto
#define BROKER_PORT  1883
#define MQTT_USER    ""               // empty = anonymous
#define MQTT_PASS    ""
#define TOPIC_ROOT   "cplab"

#define LINE_NAME    "CP Lab 400"     // shown in the header

// ===== HMI =====
#define WIP_MAX_DEFAULT        3
