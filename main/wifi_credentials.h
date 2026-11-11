#pragma once

// Copy wifi_credentials.example.h to wifi_credentials.local.h for local Wi-Fi settings.
#if __has_include("wifi_credentials.local.h")
#include "wifi_credentials.local.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif
