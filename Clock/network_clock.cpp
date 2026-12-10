#include "network_clock.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_netif_sntp.h>
#include <lvgl.h>
#include <time.h>

#include "bsp_lvgl_port.h"

namespace {
constexpr uint32_t dayMs = 24UL * 60 * 60 * 1000;
constexpr uint32_t syncTimeoutMs = 30000;
constexpr uint32_t setupTimeoutMs = 5 * 60 * 1000;
constexpr int moscowOffsetSeconds = 3 * 60 * 60;

struct Credentials {
  char ssid[33];
  char password[65];
};

enum class State { Idle, Setup, Connecting, WaitingForTime };
State state = State::Idle;
Credentials saved{};
Credentials candidate{};
bool testingCredentials = false;
bool submitted = false;
uint32_t startedAt = 0;
uint32_t lastAttempt = 0;
pcf85063a_dev_t *clockDevice = nullptr;
WebServer portal(80);
lv_obj_t *notice = nullptr;
uint32_t noticeSince = 0;
uint32_t noticeDuration = 0;

const char setupForm[] PROGMEM = R"HTML(<!doctype html><html lang="ru"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1"><title>Wi-Fi часов</title>
<style>body{font:18px system-ui;max-width:28rem;margin:10vh auto;padding:1rem}label,input,button{display:block;width:100%;box-sizing:border-box}input,button{font:inherit;padding:.6rem;margin:.4rem 0 1rem}</style>
<h1>Wi-Fi часов</h1><p>Введите данные домашней сети 2,4 ГГц.</p>
<form method="post" action="/save"><label>Название сети<input name="ssid" maxlength="32" required autocapitalize="off" spellcheck="false"></label>
<label>Пароль<input type="password" name="password" maxlength="64"></label>
<button>Подключить часы</button></form></html>)HTML";

void showNotice(const char *text, uint32_t duration) {
  bsp_lvgl_lock(0);
  if (!notice) {
    notice = lv_label_create(lv_layer_top());
    lv_obj_set_style_bg_color(notice, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(notice, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(notice, lv_color_white(), 0);
    lv_obj_set_style_text_font(notice, &lv_font_montserrat_18, 0);
    lv_obj_set_style_pad_all(notice, 12, 0);
  }
  lv_label_set_text(notice, text);
  lv_obj_center(notice);
  bsp_lvgl_unlock();
  noticeSince = millis();
  noticeDuration = duration;
}

void stopNetwork() {
  if (state == State::WaitingForTime) esp_netif_sntp_deinit();
  if (state == State::Setup) portal.stop();
  WiFi.mode(WIFI_OFF);
  state = State::Idle;
  submitted = false;
  testingCredentials = false;
  candidate = {};
}

void finish(const char *message) {
  stopNetwork();
  Serial.println(message);
  showNotice(message, 6000);
}

void startAttempt(const Credentials &network) {
  lastAttempt = startedAt = millis();
  state = State::Connecting;
  WiFi.setAutoReconnect(false);
  WiFi.begin(network.ssid, network.password);
}

void receiveCredentials() {
  const String ssid = portal.arg("ssid");
  const String password = portal.arg("password");
  if (ssid.isEmpty() || ssid.length() >= sizeof(candidate.ssid) ||
      password.length() >= sizeof(candidate.password)) {
    portal.send(400, "text/plain; charset=utf-8", "Проверьте длину названия сети и пароля.");
    return;
  }
  ssid.toCharArray(candidate.ssid, sizeof(candidate.ssid));
  password.toCharArray(candidate.password, sizeof(candidate.password));
  portal.send(200, "text/plain; charset=utf-8", "Часы подключаются. Результат появится на экране часов.");
  submitted = true;
}

bool storeCandidate() {
  Preferences prefs;
  if (!prefs.begin("meterclock", false) ||
      prefs.putBytes("network", &candidate, sizeof(candidate)) != sizeof(candidate)) return false;
  saved = candidate;
  return true;
}

bool writeLocalTime() {
  const time_t local = time(nullptr) + moscowOffsetSeconds;
  struct tm t{};
  if (!gmtime_r(&local, &t)) return false;
  int year = t.tm_year + 1900;
  if (!clockDevice || year < YEAR_OFFSET || year > YEAR_OFFSET + 99) return false;
  pcf85063a_datetime_t rtc{};
  rtc.year = year;
  rtc.month = t.tm_mon + 1;
  rtc.day = t.tm_mday;
  rtc.dotw = t.tm_wday;
  rtc.hour = t.tm_hour;
  rtc.min = t.tm_min;
  rtc.sec = t.tm_sec;
  return pcf85063a_set_time_date(clockDevice, rtc) == ESP_OK;
}
}  // namespace

void networkClockOpenSetup() {
  stopNetwork();
  char apName[24], apPassword[16], instructions[160];
  snprintf(apName, sizeof(apName), "MeterClock-%04X", (unsigned)(ESP.getEfuseMac() & 0xFFFF));
  if (!WiFi.mode(WIFI_AP)) {
    finish("Wi-Fi setup failed. Hold KEY to retry.");
    return;
  }
  snprintf(apPassword, sizeof(apPassword), "%08lu", (unsigned long)(esp_random() % 100000000));
  if (!WiFi.softAP(apName, apPassword)) {
    finish("Wi-Fi setup failed. Hold KEY to retry.");
    return;
  }
  portal.begin();
  state = State::Setup;
  startedAt = millis();
  snprintf(instructions, sizeof(instructions), "Wi-Fi setup (5 min)\n\nNetwork: %s\nPassword: %s\nOpen http://%s",
           apName, apPassword, WiFi.softAPIP().toString().c_str());
  showNotice(instructions, setupTimeoutMs);
}

void networkClockBegin(pcf85063a_dev_t *rtc) {
  clockDevice = rtc;
  WiFi.persistent(false);
  Preferences prefs;
  if (prefs.begin("meterclock", true) && prefs.getBytesLength("network") == sizeof(saved)) {
    prefs.getBytes("network", &saved, sizeof(saved));
    saved.ssid[sizeof(saved.ssid) - 1] = '\0';
    saved.password[sizeof(saved.password) - 1] = '\0';
  }
  portal.on("/", HTTP_GET, [] { portal.send_P(200, "text/html; charset=utf-8", setupForm); });
  portal.on("/save", HTTP_POST, receiveCredentials);
  if (saved.ssid[0]) startAttempt(saved);
  else networkClockOpenSetup();
}

void networkClockPoll() {
  uint32_t now = millis();
  if (notice && now - noticeSince >= noticeDuration) {
    bsp_lvgl_lock(0);
    lv_obj_del(notice);
    notice = nullptr;
    bsp_lvgl_unlock();
  }
  switch (state) {
    case State::Idle:
      if (saved.ssid[0] && now - lastAttempt >= dayMs) startAttempt(saved);
      break;
    case State::Setup:
      portal.handleClient();
      if (submitted) {
        portal.stop();
        WiFi.mode(WIFI_OFF);
        submitted = false;
        testingCredentials = true;
        showNotice("Connecting to Wi-Fi...", syncTimeoutMs);
        startAttempt(candidate);
      } else if (now - startedAt >= setupTimeoutMs) {
        finish("Setup closed. Hold KEY to reopen.");
      }
      break;
    case State::Connecting:
      if (now - startedAt >= syncTimeoutMs) {
        finish("Wi-Fi unavailable. Hold KEY for setup.");
      } else if (WiFi.status() == WL_CONNECTED) {
        if (testingCredentials && !storeCandidate()) {
          finish("Could not save Wi-Fi settings.");
          break;
        }
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
            2, ESP_SNTP_SERVER_LIST("pool.ntp.org", "time.cloudflare.com"));
        if (esp_netif_sntp_init(&config) == ESP_OK) state = State::WaitingForTime;
        else finish("Could not start time sync.");
      }
      break;
    case State::WaitingForTime:
      if (esp_netif_sntp_sync_wait(0) == ESP_OK) {
        finish(writeLocalTime() ? "Time synced (Moscow)" : "RTC write failed");
      } else if (now - startedAt >= syncTimeoutMs) {
        finish("NTP timed out. Clock runs offline.");
      }
      break;
  }
}
