#pragma once
#include <stdint.h>

constexpr char wifiSsid[] = "YOUR_WIFI_NAME";
constexpr char wifiPassword[] = "YOUR_WIFI_PASSWORD";
constexpr char baseUrl[] = "http://192.0.2.10:8000";
constexpr char manifestUrl[] = "http://192.0.2.10:8000/manifest.json";

constexpr bool useStaticIp = false;
constexpr uint8_t staticIp[4] = {192, 0, 2, 50};
constexpr uint8_t staticGateway[4] = {192, 0, 2, 1};
constexpr uint8_t staticSubnet[4] = {255, 255, 255, 0};

constexpr uint8_t staticDns[4] = {223, 5, 5, 5};
constexpr char tzInfo[] = "CST-8";
constexpr char ntpServer1[] = "ntp.aliyun.com";
constexpr char ntpServer2[] = "cn.pool.ntp.org";

constexpr bool weatherEnabled = true;
constexpr double weatherLat = 39.9042;  
constexpr double weatherLon = 116.4074;  