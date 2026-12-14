#include <NetworkManager.hpp>
#include <PanelMetrics.hpp>
#include <PartitionSurvey.hpp>
#ifdef NSPM_HEAP_DIAG
#include <HeapDiag.hpp>
#endif
#include <PanelRestart.hpp>
#include <ConfigManager.hpp>
#include <ConfigStore.hpp>
#include <LvglRenderer.hpp>
#include <LvglScreenshot.hpp>
#include <LvglUi.hpp>
#include <MqttManager.hpp>
#include <NSPM_ConfigManager.hpp>
#include <Nextion.hpp>
#include <NextionTerminal.hpp>
#include <NSPM_version.hpp>
#include <WebManager.hpp>
#if defined(BOARD_CUSTOM)
#include <VoiceCapture.hpp>
#include <ScreenRecorder.hpp>
#include <VoiceRecorder.hpp>
#endif
#include <WiFiManager.hpp>
#include <WifiLimits.hpp>
#include <cctype>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <JsonParse.hpp>
#include <nlohmann/json.hpp>
#include <optional>
#include <generated/web_assets.hpp>

// How long /screenshot waits for the GUI task: one refresh of what is due, then one full render. On a
// panel that is well under a second. Under QEMU the display link runs at ~8 KB/s, so whatever is
// still due may take many seconds to send first.
#ifdef NSPM_QEMU
static constexpr uint32_t SCREENSHOT_TIMEOUT_MS = 60000;
#else
static constexpr uint32_t SCREENSHOT_TIMEOUT_MS = 2000;
#endif

namespace {
// A chunked response, with small writes (the PNG framing) gathered into one chunk.
class HttpSink : public LvglScreenshot::Sink {
public:
  explicit HttpSink(httpd_req_t *req) : _req(req) {
    this->_buffer = static_cast<uint8_t *>(heap_caps_malloc(BUFFER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    this->_ok = this->_buffer != nullptr;
  }
  ~HttpSink() { heap_caps_free(this->_buffer); }

  bool write(const void *data, size_t size) override {
    if (this->_ok && this->_used + size > BUFFER_SIZE) {
      this->flush();
    }
    if (this->_ok && size <= BUFFER_SIZE) {
      memcpy(this->_buffer + this->_used, data, size);
      this->_used += size;
    } else if (this->_ok) {
      this->_ok = this->send(data, size);
    }
    this->sent += size;
    return this->_ok;
  }

  // Send what is gathered, then end the response. False if any of it failed.
  bool finish() {
    this->flush();
    return this->send(NULL, 0) && this->_ok;
  }

  size_t sent = 0;
  // Time spent sending, so that the log can tell encoding from the network.
  int64_t send_us = 0;

private:
  static constexpr size_t BUFFER_SIZE = 1024;
  void flush() {
    if (this->_ok && this->_used > 0) {
      this->_ok = this->send(this->_buffer, this->_used);
    }
    this->_used = 0;
  }
  bool send(const void *data, size_t size) {
    int64_t start = esp_timer_get_time();
    bool ok = httpd_resp_send_chunk(this->_req, static_cast<const char *>(data), size) == ESP_OK;
    this->send_us += esp_timer_get_time() - start;
    return ok;
  }
  httpd_req_t *_req;
  uint8_t *_buffer = nullptr;
  size_t _used = 0;
  bool _ok = false;
};
} // namespace

void WebManager::start() {
  if (WebManager::_server == NULL) {
    WebManager::_config = HTTPD_DEFAULT_CONFIG();
    WebManager::_config.server_port = WebManager::HTTP_PORT;
    WebManager::_config.max_uri_handlers = 19; // 13 registered (/screenshot, /metrics and /flash_head.bin included; 13 on custom_pcb, +2 for /rec/*, +1 for /screencast, +2 with NSPM_HEAP_DIAG = 18), with room to spare
#if defined(BOARD_CUSTOM)
    // /rec/<token>.wav is a wildcard pattern; the exact URIs match as before.
    WebManager::_config.uri_match_fn = httpd_uri_match_wildcard;
#endif
    // The default 4 KB overflowed while /screenshot ran ROM tdefl under the PNG framing and a
    // chunked send, and 8 KB left only 412 bytes unused on a panel (PNG). See the
    // "Screenshot ..." log line for what is left unused.
    WebManager::_config.stack_size = 12288;
    // The stock config keeps an idle client connection open forever: the 5 s timeouts only cover
    // reading/sending a request. When Wi-Fi drops while a client (e.g. a periodic scraper) has a
    // connection open, its FIN never arrives and the session holds an lwIP socket indefinitely.
    // With CONFIG_LWIP_MAX_SOCKETS=10 a few such sessions exhaust the pool, after which MQTT
    // reconnects, OTA downloads and accept() itself fail with ENFILE.
    // TCP keepalive closes dead sessions after ~30 s idle; capping sessions at 4 (plus the 3 the
    // server uses internally) leaves sockets free for MQTT and HTTP clients, and LRU purge drops
    // the oldest session instead of refusing new clients when the cap is reached.
#if defined(BOARD_CUSTOM)
    // The server has ONE task: a client that stops reading a recording's download (or a request that stops
    // arriving) holds every other request, /metrics included, for as long as one send()/recv() may block, which
    // is these timeouts (the default is 5 s). 3 s: lwIP's first retransmission is at 1.5 s and the second at 3 s,
    // so a lost tail segment on a healthy link recovers inside it and a peer that has really gone is dropped
    // after at most 3 s of waiting; the voice download as a whole is also capped (DOWNLOAD_BUDGET_MS), because
    // a peer that takes a few bytes per timeout never trips a per-call timeout. Other boards keep the default.
    WebManager::_config.send_wait_timeout = 3;
    WebManager::_config.recv_wait_timeout = 3;
#endif
#if defined(BOARD_CUSTOM)
    // 5, not 4: a screencast holds one for as long as it runs, and /metrics and /screenshot must still get one.
    // 5 + the server's 3 internal = 8 of CONFIG_LWIP_MAX_SOCKETS (12 on this board), leaving MQTT and the
    // HTTP clients (album art, updates) their own.
    WebManager::_config.max_open_sockets = 5;
#else
    WebManager::_config.max_open_sockets = 4;
#endif
    WebManager::_config.lru_purge_enable = true;
    WebManager::_config.keep_alive_enable = true;
    WebManager::_config.keep_alive_idle = 15;
    WebManager::_config.keep_alive_interval = 5;
    WebManager::_config.keep_alive_count = 3;
    PanelMetrics::init();

    if (httpd_start(&WebManager::_server, &WebManager::_config) == ESP_OK) {
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_index);                  // Register index view
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_save_config);            // Register URI for saving config data
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_factory_reset);          // Register URI to factory reset device
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_reboot);                 // Register URI to reboot
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_config_data);            // Register URI for config data
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_status_data);            // Register URI for status data
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_get_available_networks); // Register URI for getting list of available networks
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_static_css);             // Register static CSS uri
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_handle_generate_204);    // Handle /generate_204 for Android captive portal popup
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_handle_generate204);     // Handle /generate204 for Android captive portal popup
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_screenshot);             // The LVGL screen as an image
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_metrics);                // Prometheus scrape endpoint
#if CONFIG_BOOTLOADER_OFFSET_IN_FLASH == 0x1000
      // The bootloader and the partition table, for the fleet survey. Only where the bootloader sits at 0x1000.
      static httpd_uri_t uri_flash_head = {.uri = "/flash_head.bin", .method = HTTP_GET, .handler = PartitionSurvey::handle_flash_head, .user_ctx = NULL};
      httpd_register_uri_handler(WebManager::_server, &uri_flash_head);
#endif
#if defined(BOARD_CUSTOM)
#if defined(NSPM_VOICE_TEST_ENDPOINT)
      httpd_register_uri_handler(WebManager::_server, &WebManager::_uri_rec_test_wav); // Listening tests: microphone audio, raw or processed
#endif
      // The voice recorder's recordings, after /rec/test.wav when it is built in (the first match wins).
      // The screen as multipart MJPEG. The handler hands the request to the recorder's own task, so this one
      // stays free for /metrics and the rest while a client streams.
      static httpd_uri_t uri_screencast = {.uri = "/screencast", .method = HTTP_GET, .handler = ScreenRecorder::handle_request, .user_ctx = NULL};
      httpd_register_uri_handler(WebManager::_server, &uri_screencast);
      static httpd_uri_t uri_rec_get = {.uri = "/rec/*", .method = HTTP_GET, .handler = VoiceRecorder::serve, .user_ctx = NULL};
      static httpd_uri_t uri_rec_head = {.uri = "/rec/*", .method = HTTP_HEAD, .handler = VoiceRecorder::serve, .user_ctx = NULL};
      httpd_register_uri_handler(WebManager::_server, &uri_rec_get);
      httpd_register_uri_handler(WebManager::_server, &uri_rec_head);
#endif
      // Captive-portal probes from Apple (/hotspot-detect.html, /library/test/success.html), Windows
      // (/connecttest.txt, /ncsi.txt) and others all land here, so they need no handler slots of their own.
      httpd_register_err_handler(WebManager::_server, HTTPD_404_NOT_FOUND, &WebManager::_handle_not_found);
#ifdef NSPM_HEAP_DIAG
      HeapDiag::register_uris(WebManager::_server); // 2 more, 14 in all (16 on custom_pcb)
#endif
    } else {
      ESP_LOGE("Web", "Failed to start web server!");
    }
  }
}

esp_err_t WebManager::_handle_uri_index(httpd_req_t *req) {
  return WebManager::_send_embedded_gzip(req, "text/html", web_assets::INDEX_HTML_GZ, web_assets::INDEX_HTML_GZ_LEN);
}

esp_err_t WebManager::_handle_uri_config_data(httpd_req_t *req) {
  nlohmann::json json;
  json["version"] = NSPM_VERSION;
  json["log_level"] = static_cast<int>(ConfigManager::log_level);
  json["serial_log"] = static_cast<int>(ConfigManager::serial_log);
  json["wifi_hostname"] = ConfigManager::wifi_hostname.c_str();
  json["wifi_ssid"] = ConfigManager::wifi_ssid.c_str();
  json["wifi_psk_set"] = !ConfigManager::wifi_psk.empty();
  json["mqtt_server"] = ConfigManager::mqtt_server.c_str();
  json["mqtt_port"] = ConfigManager::mqtt_port;
  json["mqtt_username"] = ConfigManager::mqtt_username.c_str();
  json["mqtt_psk_set"] = !ConfigManager::mqtt_password.empty();
#if defined(BOARD_CUSTOM)
  json["board"] = "custom_pcb";
  json["display"] = "dsi";
#else
  json["board"] = "original_sonoff";
  const char *display = "unknown";
  switch (LvglUi::display_mode()) {
  case LvglUi::DisplayMode::LVGL:
    display = "nextion_terminal";
    break;
  case LvglUi::DisplayMode::NEXTION:
    display = "nextion_legacy";
    break;
  case LvglUi::DisplayMode::TERMINAL_IDLE:
    display = "nextion_unknown";
    break;
  case LvglUi::DisplayMode::UNKNOWN:
    break;
  }
  json["display"] = display;
  // The Nextion settings only mean something with a Nextion display.
  json["use_latest_nextion_upload_protocol"] = ConfigManager::use_latest_nextion_upload_protocol;
  json["nextion_upload_baudrate"] = ConfigManager::nextion_upload_baudrate;
  json["communication_baud_rate"] = ConfigManager::communication_baud_rate;
  json["operating_baud_rate"] = ConfigManager::operating_baud_rate;
  json["link_baud"] = LvglUi::display_mode() == LvglUi::DisplayMode::LVGL ? NextionTerminal::STREAM_BAUD : Nextion::get_link_baud();
  // Kept for one release, for a page cached in a tab from before link_baud.
  json["nextion_link_baud"] = Nextion::get_link_baud();
#endif

  if (httpd_resp_set_type(req, "application/json") != ESP_OK) {
    ESP_LOGE("Web", "Failed to set content type for response!");
  }

  std::string json_string = dump_json(json);
  httpd_resp_send_chunk(req, json_string.c_str(), json_string.length());
  httpd_resp_send_chunk(req, NULL, 0);

  return ESP_OK;
}

// The setup page's form posts ~300 bytes, and under 1.5 KB with every text field at its longest and percent-encoded.
// The cap keeps a bogus Content-Length from allocating more than the internal heap can give (which aborts).
static constexpr size_t SAVE_CONFIG_MAX_BODY = 4096;
// httpd_req_recv() timeouts (recv_wait_timeout each) to sit out before giving up on the body.
static constexpr int SAVE_CONFIG_RECV_RETRIES = 2;

esp_err_t WebManager::_handle_uri_save_config(httpd_req_t *req) {
  if (req->content_len > SAVE_CONFIG_MAX_BODY) {
    ESP_LOGW("WebManager", "Refusing a %u byte save_config post (the most is %u).", (unsigned)req->content_len, (unsigned)SAVE_CONFIG_MAX_BODY);
    httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Form too large");
    return ESP_FAIL; // Close the socket rather than read the body.
  }

  std::vector<char> data(req->content_len + 1);
  size_t received = 0;
  int timeouts = 0;
  while (received < req->content_len) {
    int ret = httpd_req_recv(req, data.data() + received, req->content_len - received);
    if (ret == HTTPD_SOCK_ERR_TIMEOUT && timeouts++ < SAVE_CONFIG_RECV_RETRIES) {
      continue;
    }
    if (ret <= 0) {
      ESP_LOGW("WebManager", "Failed to read the save_config post after %u of %u bytes (%d).", (unsigned)received, (unsigned)req->content_len, ret);
      if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
        httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, NULL);
      }
      return ESP_FAIL;
    }
    received += ret;
  }
  data[received] = '\0';

  // Decode form data into result unordered map
  std::unordered_map<std::string, std::string> result;
  if (WebManager::_decode_form_data(data.data(), &result) != ESP_OK) {
    ESP_LOGW("WebManager", "Failed to decode a save_config post (bad %%-encoding). Nothing saved.");
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Could not decode the form");
  }

  // The setup page always sends these. Without them this is not its form (an empty post, say), and saving would
  // replace config.json with whatever the panel runs on, which is the defaults if config.json could not be read.
  for (const char *field : {"wifi_hostname", "wifi_ssid", "mqtt_server", "mqtt_port"}) {
    if (result.find(field) == result.end()) {
      ESP_LOGW("WebManager", "Ignoring a save_config post without '%s'. Nothing saved.", field);
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing a required field");
    }
  }
  int mqtt_port = atoi(result["mqtt_port"].c_str());
  if (mqtt_port < 1 || mqtt_port > 65535) {
    ESP_LOGW("WebManager", "Ignoring a save_config post with mqtt_port '%s'. Nothing saved.", result["mqtt_port"].c_str());
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid MQTT port");
  }

  // The new values, read here so that the change below, under the config lock, only compares and assigns.
  // A field that is not in the form keeps its current value.
  std::string wifi_hostname = result["wifi_hostname"];
  std::string wifi_ssid = result["wifi_ssid"];
  std::string mqtt_server = result["mqtt_server"];
  std::optional<esp_log_level_t> log_level;
  std::optional<ConfigManager::SerialLogMode> serial_log;
  std::optional<std::string> wifi_psk;
  std::optional<std::string> mqtt_username;
  std::optional<std::string> mqtt_password;
  std::optional<bool> use_latest_nextion_upload_protocol;
  std::optional<uint32_t> nextion_upload_baudrate;
  std::optional<uint32_t> communication_baud_rate;
  std::optional<uint32_t> operating_baud_rate;

  if (result.find("log_level") != result.end()) {
    log_level = static_cast<esp_log_level_t>(atoi(result["log_level"].c_str()));
  } else {
    ESP_LOGE("WebManager", "Could not find field name 'log_level' while saving config from web post request!");
  }

  // Missing when the form that posted this is from an older page. Keep the current value then.
  if (result.find("serial_log") != result.end()) {
    int value = atoi(result["serial_log"].c_str());
    if (value >= 0 && value <= static_cast<int>(ConfigManager::SerialLogMode::NEVER)) {
      serial_log = static_cast<ConfigManager::SerialLogMode>(value);
    } else {
      ESP_LOGW("WebManager", "Ignoring invalid serial_log value '%s' from web post request.", result["serial_log"].c_str());
    }
  } else {
    ESP_LOGD("WebManager", "No 'serial_log' field in web post request, keeping current setting.");
  }

  if (result.find("clear_wifi_password") != result.end()) {
    wifi_psk = "";
  } else if (result.find("wifi_psk") != result.end()) {
    if (!result["wifi_psk"].empty()) {
      wifi_psk = result["wifi_psk"];
    }
  } else {
    ESP_LOGE("WebManager", "Could not find field name 'wifi_psk' while saving config from web post request!");
  }

  // What the driver cannot take would leave the panel without Wi-Fi after the reboot: the SSID is in the form
  // every time, the password only when it changes (blank keeps the stored one, which was checked when it was saved).
  {
    WifiLimits::Check check = WifiLimits::check_credentials(wifi_ssid, wifi_psk.value_or(""));
    if (check != WifiLimits::Check::OK) {
      ESP_LOGW("WebManager", "Ignoring a save_config post with unusable Wi-Fi settings (%s). Nothing saved.", WifiLimits::message(check));
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, WifiLimits::message(check));
    }
  }

  if (result.find("mqtt_username") != result.end()) {
    mqtt_username = result["mqtt_username"];
  } else {
    ESP_LOGE("WebManager", "Could not find field name 'mqtt_username' while saving config from web post request!");
  }

  if (result.find("clear_mqtt_password") != result.end()) {
    mqtt_password = "";
  } else if (result.find("mqtt_psk") != result.end()) {
    if (!result["mqtt_psk"].empty()) {
      mqtt_password = result["mqtt_psk"];
    }
  } else {
    ESP_LOGE("WebManager", "Could not find field name 'mqtt_psk' while saving config from web post request!");
  }

#if !defined(BOARD_CUSTOM)
  // A page for this display may not show these fields; a missing one keeps its stored value.
  if (result.find("upload_protocol") != result.end()) {
    use_latest_nextion_upload_protocol = result["upload_protocol"].compare("latest") == 0;
  } else {
    ESP_LOGD("WebManager", "No 'upload_protocol' field in web post request, keeping current setting.");
  }

  if (result.find("upload_baud_rate") != result.end()) {
    nextion_upload_baudrate = atoi(result["upload_baud_rate"].c_str());
  } else {
    ESP_LOGD("WebManager", "No 'upload_baud_rate' field in web post request, keeping current setting.");
  }

  if (result.find("communication_baud_rate") != result.end()) {
    communication_baud_rate = atoi(result["communication_baud_rate"].c_str());
  } else {
    ESP_LOGD("WebManager", "No 'communication_baud_rate' field in web post request, keeping current setting.");
  }

  if (result.find("operating_baud_rate") != result.end()) {
    operating_baud_rate = atoi(result["operating_baud_rate"].c_str());
  } else {
    ESP_LOGD("WebManager", "No 'operating_baud_rate' field in web post request, keeping current setting.");
  }
#endif

  // Assign what differs, under the config lock (the manager renames the panel from the MQTT task). Saved only if
  // something changed, and then even if config.json could not be read at boot: this is the user's own save.
  // Every field but the log level is read only at boot, so changing any of them reboots the panel.
  bool changed = false;
  bool needs_restart = false;
  bool log_level_changed = false;
  esp_err_t saved = ConfigManager::change(
      CONFIG_SAVE_BY_WEB_UI,
      [&]() {
        auto set = [&changed, &needs_restart](auto &field, const auto &value) {
          if (!(field == value)) {
            field = value;
            changed = true;
            needs_restart = true;
          }
        };
        auto set_if = [&set](auto &field, const auto &value) {
          if (value.has_value()) {
            set(field, *value);
          }
        };
        if (log_level.has_value() && ConfigManager::log_level != *log_level) {
          ConfigManager::log_level = *log_level;
          changed = true;
          log_level_changed = true;
        }
        set(ConfigManager::wifi_hostname, wifi_hostname);
        set(ConfigManager::wifi_ssid, wifi_ssid);
        set(ConfigManager::mqtt_server, mqtt_server);
        set(ConfigManager::mqtt_port, static_cast<uint16_t>(mqtt_port));
        set_if(ConfigManager::serial_log, serial_log);
        set_if(ConfigManager::wifi_psk, wifi_psk);
        set_if(ConfigManager::mqtt_username, mqtt_username);
        set_if(ConfigManager::mqtt_password, mqtt_password);
#if !defined(BOARD_CUSTOM)
        set_if(ConfigManager::use_latest_nextion_upload_protocol, use_latest_nextion_upload_protocol);
        set_if(ConfigManager::nextion_upload_baudrate, nextion_upload_baudrate);
        set_if(ConfigManager::communication_baud_rate, communication_baud_rate);
        set_if(ConfigManager::operating_baud_rate, operating_baud_rate);
#endif
        return changed;
      },
      true);

  if (saved != ESP_OK) {
    // Rebooting now would lose the new values (or, if the save was refused, start on the defaults).
    ESP_LOGE("WebManager", "Could not save the config from the web UI (%s). Not rebooting.", esp_err_to_name(saved));
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save the config, try again");
  }

  httpd_resp_set_status(req, "302 Found");  // Set the status code
  httpd_resp_set_hdr(req, "Location", "/"); // Set the Location header
  httpd_resp_send(req, NULL, 0);            // Send the response

  if (!changed) {
    ESP_LOGI("WebManager", "Config from the web UI is unchanged. Not saving or rebooting.");
    return ESP_OK;
  }
  if (needs_restart) {
    PanelRestart::restart();
    return ESP_OK;
  }
  if (log_level_changed) {
    // One level for every tag (CONFIG_LOG_TAG_LEVEL_IMPL_NONE), as ConfigManager::load_config() sets it at boot.
    // Logged before the change, so the line shows if the old level was WARN or more.
    ESP_LOGW("WebManager", "Log level from the web UI: %d. Applied without a reboot.", static_cast<int>(*log_level));
    esp_log_level_set("*", *log_level);
  }
  return ESP_OK;
}

esp_err_t WebManager::_handle_uri_reboot(httpd_req_t *req) {
  ESP_LOGI("WebManager", "Reboot requested from web interface.");

  httpd_resp_set_status(req, "302 Found");  // Set the status code
  httpd_resp_set_hdr(req, "Location", "/"); // Set the Location header
  httpd_resp_send(req, NULL, 0);            // Send the response

  vTaskDelay(pdMS_TO_TICKS(250));
  PanelRestart::restart();
  return ESP_OK;
}

esp_err_t WebManager::_handle_uri_factory_reset(httpd_req_t *req) {
  ESP_LOGI("WebManager", "Factory reset requested from web interface.");

  httpd_resp_set_status(req, "302 Found");  // Answer before the reset, as /reboot does
  httpd_resp_set_hdr(req, "Location", "/"); // Set the Location header
  httpd_resp_send(req, NULL, 0);            // Send the response

  vTaskDelay(pdMS_TO_TICKS(250));

  ConfigManager::create_default();
  ConfigStore::discard_fallback(); // v2: the copy in the main nvs would bring the old credentials back. Nothing on v1.
  ConfigManager::save_config(CONFIG_SAVE_BY_WEB_UI, true);
  PanelRestart::restart();
  return ESP_OK;
}

esp_err_t WebManager::_decode_form_data(char *source, std::unordered_map<std::string, std::string> *dest) {
  // Decode URL form data, example data:
  // wifi_hostname=NSPMPanel-FA5734&log_level=2&wifi_ssid=%C3%A5%C3%A4%C3%B6%21%22%23%C2%A4%25%26%2F%28%29%3D%3F%60%3B%3A_&wifi_psk=password&mqtt_server=10.2.0.4&mqtt_port=1883&mqtt_username=&mqtt_psk=&upload_protocol=latest&upload_buad_rate=115200

  std::string field;         // Currently reading field name
  std::string data;          // Currently reading field data
  bool reading_field = true; // Are we reading field name or data? True for field name

  while (*source) {
    if (*source == '=') {
      reading_field = !reading_field;
      source++;
    } else if (*source == '&') {
      // We've now read a whole field, this is the split between two fields
      reading_field = true; // Reset, the next field name is to be read
      (*dest)[field] = data;
      field.clear();
      data.clear();
      source++;
    } else if (*source == '%') { // We are reading base64 (ie. URI encoded) data
      // Two hex digits must follow. Without this check a '%' near the end skipped past the terminator.
      if (!isxdigit((unsigned char)source[1]) || !isxdigit((unsigned char)source[2])) {
        return ESP_ERR_INVALID_ARG;
      }
      int value;
      sscanf(source + 1, "%2X", &value); // Read the hex string from the source
      if (reading_field) {
        field.push_back((char)value);
      } else {
        data.push_back((char)value);
      }
      source += 3; // Move pas current hex string
    } else if (*source == '+') {
      if (reading_field) {
        field.push_back(' ');
      } else {
        data.push_back(' ');
      }
      source++;
    } else {
      if (reading_field) {
        field.push_back(*source++);
      } else {
        data.push_back(*source++);
      }
    }
  }
  // The last field doesn't contain an &-sign to separate it from other fields, therefore we add it manually here.
  (*dest)[field] = data;
  field.clear();
  data.clear();

  return ESP_OK;
}

esp_err_t WebManager::_handle_uri_status_data(httpd_req_t *req) {
  nlohmann::json json;
  if (json == NULL) {
    ESP_LOGE("WebManager", "Failed to create JSON-object when handling request for status data!");
    return ESP_ERR_NO_MEM;
  }

  wifi_mode_t current_wifi_mode;
  if (esp_wifi_get_mode(&current_wifi_mode) == ESP_OK) {
    if (current_wifi_mode == wifi_mode_t::WIFI_MODE_STA) {
      if (WiFiManager::connected()) {
        json["wifi_status"] = "Connected";
      } else {
        json["wifi_status"] = "Disconnected";
      }
    } else if (current_wifi_mode == wifi_mode_t::WIFI_MODE_AP) {
      json["wifi_status"] = "Access Point";
    } else if (current_wifi_mode == wifi_mode_t::WIFI_MODE_APSTA) {
      json["wifi_status"] = "Access Point/Station";
    } else {
      json["wifi_status"] = "Unknown WiFi mode!";
    }
  } else {
    json["wifi_status"] = "Failed to get mode!";
  }

  // Which interface carries the panel, and its address (the Wi-Fi station's address when only Wi-Fi is up).
  NetworkManager::Interface active = NetworkManager::active_interface();
  json["network_interface"] = active == NetworkManager::Interface::ETHERNET ? "ethernet" : (active == NetworkManager::Interface::WIFI ? "wifi" : "none");
  json["network_status"] = active == NetworkManager::Interface::NONE ? "Disconnected" : (active == NetworkManager::Interface::ETHERNET ? "Connected (Ethernet)" : "Connected (Wi-Fi)");
  json["ip_address"] = NetworkManager::ip_string();
  json["ethernet_link"] = NetworkManager::ethernet_link_up();

  if (MqttManager::connected()) {
    json["mqtt_status"] = "Connected";
  } else {
    json["mqtt_status"] = "Disconnected";
  }

  std::string manager_address = NSPM_ConfigManager::get_manager_address();
  if (MqttManager::connected()) {
    if (manager_address.empty()) {
      json["nspanelmanager_status"] = "Searching";
    } else {
      uint16_t manager_port = NSPM_ConfigManager::get_manager_port();
      std::string ret_string = "Accepted by ";
      ret_string.append(manager_address);
      ret_string.append(":");
      ret_string.append(std::to_string(manager_port));
      json["nspanelmanager_status"] = ret_string.c_str();
    }
  } else {
    json["nspanelmanager_status"] = "Disconnected";
  }

  if (httpd_resp_set_type(req, "application/json") != ESP_OK) {
    ESP_LOGE("Web", "Failed to set content type for response!");
  }

  std::string json_string = dump_json(json);
  httpd_resp_send_chunk(req, json_string.c_str(), json_string.length());
  httpd_resp_send_chunk(req, NULL, 0);

  return ESP_OK;
}

static bool send_metrics_chunk(void *req, const char *data, size_t length) {
  return httpd_resp_send_chunk(static_cast<httpd_req_t *>(req), data, length) == ESP_OK;
}

esp_err_t WebManager::_handle_uri_metrics(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/plain; version=0.0.4; charset=utf-8");
  esp_err_t result = PanelMetrics::write(send_metrics_chunk, req);
  if (result == ESP_ERR_TIMEOUT) {
    // Nothing has been sent yet, so the status can still be set.
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_send(req, NULL, 0);
  }
  if (result != ESP_OK) {
    return ESP_FAIL; // The client went away mid-response: have the server close the socket.
  }
  return httpd_resp_send_chunk(req, NULL, 0);
}

esp_err_t WebManager::_handle_uri_main_css(httpd_req_t *req) {
  return WebManager::_send_embedded_gzip(req, "text/css", web_assets::MAIN_CSS_GZ, web_assets::MAIN_CSS_GZ_LEN);
}

esp_err_t WebManager::_handle_uri_generate_204(httpd_req_t *req) {
  ESP_LOGI("WebManager", "Responding to /generate_204 request.");
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  return httpd_resp_send(req, NULL, 0); // empty body, sets Content-Length: 0
}

esp_err_t WebManager::_handle_not_found(httpd_req_t *req, httpd_err_code_t err) {
  if (!WiFiManager::ap_active()) {
    // Normal (station) mode: keep the stock 404.
    return httpd_resp_send_err(req, err, nullptr);
  }
  // Setup AP: DNS points every name at us, so whatever an OS probes for to detect a captive portal
  // (Apple's CNA asks for /hotspot-detect.html and expects the exact "Success" page) ends up here.
  // Anything but the expected answer makes the client open the setup page.
  ESP_LOGI("WebManager", "Captive portal redirect for %s", req->uri);
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  return httpd_resp_send(req, NULL, 0);
}

esp_err_t WebManager::_send_embedded_gzip(httpd_req_t *req, const char *content_type, const uint8_t *data, size_t length) {
  if (httpd_resp_set_type(req, content_type) != ESP_OK) {
    ESP_LOGE("Web", "Failed to set content type for response!");
  }
  // The bytes are sent as stored and the browser decompresses them, so the panel needs no zlib.
  if (httpd_resp_set_hdr(req, "Content-Encoding", "gzip") != ESP_OK) {
    ESP_LOGE("Web", "Failed to set content encoding for response!");
  }
  return httpd_resp_send(req, reinterpret_cast<const char *>(data), length);
}

esp_err_t WebManager::_handle_uri_get_available_networks(httpd_req_t *req) {
  nlohmann::json json = nlohmann::json::array();

  // Get list of available networks
  std::vector<wifi_ap_record_t> networks = WiFiManager::search_available_networks();
  for (int i = 0; i < networks.size(); i++) {
    // Skip networks without names
    if (strlen((const char *)networks[i].ssid) == 0) {
      continue;
    }

    nlohmann::json network_item = nlohmann::json();

    network_item["ssid"] = (const char *)networks[i].ssid;
    network_item["security"] = static_cast<int>(networks[i].authmode);
    network_item["rssi"] = networks[i].rssi;
    json.push_back(network_item);
  }

  if (httpd_resp_set_type(req, "application/json") != ESP_OK) {
    ESP_LOGE("Web", "Failed to set content type for response!");
  }

  std::string json_string = dump_json(json);
  httpd_resp_send_chunk(req, json_string.c_str(), json_string.length());
  httpd_resp_send_chunk(req, NULL, 0);

  return ESP_OK;
}

esp_err_t WebManager::_handle_uri_screenshot(httpd_req_t *req) {
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  if (!LvglUi::active()) {
    // No LVGL UI (legacy TFT, or no display answered): the ESP32 has no framebuffer to read back.
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "No screenshot: the LVGL UI is not running on this panel. "
                                   "Screenshots need the nspanel-terminal TFT; install it with Update GUI.\n");
  }

  char query[64];
  char format[8] = "png";
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char value[sizeof(format)];
    if (httpd_query_key_value(query, "format", value, sizeof(value)) == ESP_OK) {
      strcpy(format, value);
    }
  }
  bool png = strcmp(format, "png") == 0, bmp = strcmp(format, "bmp") == 0, raw = strcmp(format, "raw") == 0;
  if (!png && !bmp && !raw) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "format must be png, bmp or raw.\n");
  }

  int64_t start = esp_timer_get_time();
  std::shared_ptr<const LvglRenderer::Screenshot> shot;
  esp_err_t captured = LvglRenderer::capture(SCREENSHOT_TIMEOUT_MS, &shot);
  if (captured != ESP_OK) {
    const char *why = captured == ESP_ERR_NOT_FINISHED ? "another screenshot is under way"
                      : captured == ESP_ERR_NO_MEM     ? "no memory for it"
                      : captured == ESP_ERR_TIMEOUT    ? "the UI did not get to it in time"
                                                       : "the UI is busy";
    ESP_LOGW("WebManager", "No screenshot: %s.", why);
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_hdr(req, "Retry-After", "1");
    httpd_resp_set_type(req, "text/plain");
    std::string text = std::string("No screenshot: ") + why + ".\n";
    return httpd_resp_sendstr(req, text.c_str());
  }
  int64_t captured_at = esp_timer_get_time();

  // Header values must stay valid until the response is sent.
  char width[8], height[8], capture_ms[12], disposition[80];
  snprintf(width, sizeof(width), "%u", shot->width);
  snprintf(height, sizeof(height), "%u", shot->height);
  snprintf(capture_ms, sizeof(capture_ms), "%lu", (unsigned long)shot->capture_ms);
  std::string name;
  for (char c : ConfigManager::wifi_hostname) {
    if (isalnum((unsigned char)c) || c == '-' || c == '_') {
      name.push_back(c);
    }
  }
  snprintf(disposition, sizeof(disposition), "inline; filename=\"%.40s.%s\"", name.empty() ? "nspanel" : name.c_str(), format);
  httpd_resp_set_type(req, png ? "image/png" : bmp ? "image/bmp" : "application/octet-stream");
  httpd_resp_set_hdr(req, "Content-Disposition", disposition);
  httpd_resp_set_hdr(req, "X-Width", width);
  httpd_resp_set_hdr(req, "X-Height", height);
  httpd_resp_set_hdr(req, "X-Display-Streaming", shot->in_sync ? "1" : "0");
  httpd_resp_set_hdr(req, "X-Capture-Ms", capture_ms);

  bool sent;
  size_t bytes;
  int64_t send_us;
  if (raw) {
    httpd_resp_set_hdr(req, "X-Pixel-Format", "RGB565LE");
    bytes = (size_t)shot->width * shot->height * 2;
    sent = httpd_resp_send(req, reinterpret_cast<const char *>(shot->pixels), bytes) == ESP_OK;
    send_us = esp_timer_get_time() - captured_at;
  } else {
    HttpSink sink(req);
    bool written = png ? LvglScreenshot::write_png(shot->pixels, shot->width, shot->height, sink)
                       : LvglScreenshot::write_bmp(shot->pixels, shot->width, shot->height, sink);
    sent = sink.finish() && written;
    bytes = sink.sent;
    send_us = sink.send_us;
  }
  int64_t end = esp_timer_get_time();
  ESP_LOGI("WebManager", "Screenshot %s %ux%u, %u bytes%s: capture %lu ms (GUI task %lu ms), encode %lu ms, send %lu ms. Stack: %u bytes never used.",
           format, shot->width, shot->height, (unsigned)bytes, sent ? "" : " (send failed)", (unsigned long)((captured_at - start) / 1000),
           (unsigned long)shot->capture_ms, (unsigned long)((end - captured_at - send_us) / 1000), (unsigned long)(send_us / 1000),
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
  return sent ? ESP_OK : ESP_FAIL;
}

#if defined(BOARD_CUSTOM) && defined(NSPM_VOICE_TEST_ENDPOINT)
// The microphones' audio, raw or through any of the processing stages, to listen to and to tune by
// (docs/CUSTOM_PCB.md). Not built by default (the recorder's /rec/<token>.wav is how recordings leave the
// panel); kept, not deleted, so the next tuning round needs only -DNSPM_VOICE_TEST_ENDPOINT.
static void put_le(uint8_t *at, uint32_t value, int bytes) {
  for (int i = 0; i < bytes; i++) {
    at[i] = (value >> (8 * i)) & 0xFF;
  }
}

// GET /rec/test.wav?mode=raw|ns|bf|bf_ns|stages|voice|cmp&secs=5&gain=30&ns=1&hpf=0&angle=90&spacing=60&ch=all|1|2|ref
//                  &mic=1|2|avg&makeup=12&agc=1&target=-20&maxgain=24&gate=12
//                  &presence=5&presencehz=2800&lowmid=-3&lowmidhz=400&ratio=4&thresh=-30&compmakeup=5
// voice and cmp (all) default to the production settings (VoiceCapture::voice_options()): gain 36, hpf 150 (hpf=1 still means 100).
esp_err_t WebManager::_handle_uri_rec_test_wav(httpd_req_t *req) {
  static constexpr int MAX_SECONDS = 30;
  static constexpr size_t WAV_HEADER = 44;
  static constexpr int DEFAULT_HPF_HZ = 100; // what hpf=1 means
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  char query[192], value[16];
  int seconds = 5;
  VoiceCapture::Options options;
  const char *mode = "raw";
  int channel = -1; // raw only: -1 all three, or one of them
  bool bad = false;
  VoiceCapture::VoiceMic mic = VoiceCapture::VOICE_AVG;
  bool mic_given = false;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "mode", value, sizeof(value)) == ESP_OK) {
      // Each maps to its Output bits. "cmp" (and "all") is one recording of 4 channels: MIC1, NS(MIC1), the voice
      // chain on MIC1, the voice chain on mic= (avg). "stages" is the old four: MIC1, NS(MIC1), BF, NS(BF).
      // The voice modes start from the production options; the knobs below override them.
      static constexpr struct {
        const char *name;
        uint8_t outputs;
        bool production;
      } MODES[] = {{"raw", VoiceCapture::MODE_RAW, false},
                   {"ns", VoiceCapture::MODE_NS, false},
                   {"bf", VoiceCapture::MODE_BF, false},
                   {"bf_ns", VoiceCapture::MODE_BF_NS, false},
                   {"stages", VoiceCapture::MODE_STAGES, false},
                   {"voice", VoiceCapture::MODE_VOICE, true},
                   {"cmp", VoiceCapture::MODE_COMPARE, true},
                   {"all", VoiceCapture::MODE_COMPARE, true}};
      bool known = false;
      for (const auto &entry : MODES) {
        if (strcmp(value, entry.name) == 0) {
          mode = entry.name;
          options = entry.production ? VoiceCapture::voice_options() : VoiceCapture::Options();
          options.outputs = entry.outputs;
          known = true;
        }
      }
      bad |= !known;
    }
    if (httpd_query_key_value(query, "secs", value, sizeof(value)) == ESP_OK) {
      seconds = atoi(value);
      bad |= seconds < 1 || seconds > MAX_SECONDS;
    }
    if (httpd_query_key_value(query, "gain", value, sizeof(value)) == ESP_OK) {
      options.gain_db = atoi(value);
      bad |= options.gain_db < 0 || options.gain_db > 37;
    }
    if (httpd_query_key_value(query, "ns", value, sizeof(value)) == ESP_OK) {
      options.ns_level = atoi(value);
      bad |= options.ns_level < 0 || options.ns_level > 2;
    }
    if (httpd_query_key_value(query, "hpf", value, sizeof(value)) == ESP_OK) {
      // 0 off, 1 the default cutoff, or a cutoff in Hz.
      const int hpf = atoi(value);
      options.hpf_hz = hpf == 1 ? DEFAULT_HPF_HZ : hpf;
      bad |= options.hpf_hz != 0 && (options.hpf_hz < 20 || options.hpf_hz > 2000);
    }
    if (httpd_query_key_value(query, "angle", value, sizeof(value)) == ESP_OK) {
      options.bf_angle_deg = atof(value);
      bad |= options.bf_angle_deg < 0.0f || options.bf_angle_deg > 360.0f;
    }
    if (httpd_query_key_value(query, "spacing", value, sizeof(value)) == ESP_OK) {
      options.mic_spacing_mm = atof(value);
      bad |= options.mic_spacing_mm < 5.0f || options.mic_spacing_mm > 500.0f;
    }
    if (httpd_query_key_value(query, "mic", value, sizeof(value)) == ESP_OK) {
      mic = strcmp(value, "1") == 0     ? VoiceCapture::VOICE_MIC1
            : strcmp(value, "2") == 0   ? VoiceCapture::VOICE_MIC2
            : strcmp(value, "avg") == 0 ? VoiceCapture::VOICE_AVG
                                        : VoiceCapture::VoiceMic(255);
      mic_given = true;
      bad |= mic > VoiceCapture::VOICE_AVG;
    }
    if (httpd_query_key_value(query, "makeup", value, sizeof(value)) == ESP_OK) {
      options.makeup_db = atof(value);
      bad |= options.makeup_db < -20.0f || options.makeup_db > 40.0f;
    }
    if (httpd_query_key_value(query, "agc", value, sizeof(value)) == ESP_OK) {
      options.agc = atoi(value) != 0;
    }
    if (httpd_query_key_value(query, "target", value, sizeof(value)) == ESP_OK) {
      options.agc_target_dbfs = atof(value);
      bad |= options.agc_target_dbfs < -40.0f || options.agc_target_dbfs > -3.0f;
    }
    if (httpd_query_key_value(query, "maxgain", value, sizeof(value)) == ESP_OK) {
      options.agc_max_gain_db = atof(value);
      bad |= options.agc_max_gain_db < 0.0f || options.agc_max_gain_db > 40.0f;
    }
    if (httpd_query_key_value(query, "gate", value, sizeof(value)) == ESP_OK) {
      options.gate_depth_db = atof(value);
      bad |= options.gate_depth_db < 0.0f || options.gate_depth_db > 40.0f;
    }
    // The EQ and the compressor; VoiceCapture::record() checks their ranges.
    if (httpd_query_key_value(query, "presence", value, sizeof(value)) == ESP_OK) {
      options.eq_presence_db = atof(value);
    }
    if (httpd_query_key_value(query, "presencehz", value, sizeof(value)) == ESP_OK) {
      options.eq_presence_hz = atof(value);
    }
    if (httpd_query_key_value(query, "lowmid", value, sizeof(value)) == ESP_OK) {
      options.eq_lowmid_db = atof(value);
    }
    if (httpd_query_key_value(query, "lowmidhz", value, sizeof(value)) == ESP_OK) {
      options.eq_lowmid_hz = atof(value);
    }
    if (httpd_query_key_value(query, "ratio", value, sizeof(value)) == ESP_OK) {
      options.comp_ratio = atof(value);
    }
    if (httpd_query_key_value(query, "thresh", value, sizeof(value)) == ESP_OK) {
      options.comp_threshold_dbfs = atof(value);
    }
    if (httpd_query_key_value(query, "compmakeup", value, sizeof(value)) == ESP_OK) {
      options.comp_makeup_db = atof(value);
    }
    if (httpd_query_key_value(query, "ch", value, sizeof(value)) == ESP_OK) {
      channel = strcmp(value, "1") == 0     ? VoiceCapture::OUT_MIC1
                : strcmp(value, "2") == 0   ? VoiceCapture::OUT_MIC2
                : strcmp(value, "ref") == 0 ? VoiceCapture::OUT_REF
                : strcmp(value, "all") == 0 ? -1
                                            : -2;
      bad |= channel == -2 || (channel > 0 && options.outputs != VoiceCapture::MODE_RAW);
    }
  }
  if (bad) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "mode raw, ns, bf, bf_ns, stages, voice or cmp; secs 1-30; gain 0-37 (dB); ns 0-2; hpf 0, 1 or 20-2000 (Hz); "
                                   "angle 0-360 (deg); spacing 5-500 (mm); ch all, 1, 2 or ref (mode raw only); mic 1, 2 or avg (voice, cmp); "
                                   "makeup -20 to 40 (dB); agc 0 or 1; target -40 to -3 (dBFS); maxgain 0-40 (dB); gate 0-40 (dB); presence, lowmid -12 to 12 (dB); presencehz 500-7000, lowmidhz "
                                   "100-2000 (Hz); ratio 1-20 (1 off); thresh -50 to 0 (dBFS); compmakeup 0-20 (dB).\n");
  }
  if (channel > 0) {
    options.outputs = channel;
  }
  // voice: the chain on mic= (avg). cmp: the chain on MIC1 against the chain on mic= (avg), the same audio.
  options.voice_mic = options.outputs == VoiceCapture::MODE_COMPARE ? VoiceCapture::VOICE_MIC1 : mic;
  options.voice_mic_b = mic;
  (void)mic_given;

  // The recording, with room for the WAV header in front.
  const size_t frames = (size_t)seconds * VoiceCapture::SAMPLE_RATE;
  const int channels = VoiceCapture::channels(options.outputs);
  uint8_t *wav = static_cast<uint8_t *>(heap_caps_malloc(WAV_HEADER + frames * channels * sizeof(int16_t), MALLOC_CAP_SPIRAM));
  if (wav == nullptr) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "No memory for the recording.\n");
  }
  int16_t *samples = reinterpret_cast<int16_t *>(wav + WAV_HEADER);
  // Blocks this (the web server's) task for the recording; the I2S reads and the processing run on VoiceCapture's.
  esp_err_t err = VoiceCapture::record(samples, frames, options);
  if (err != ESP_OK) {
    heap_caps_free(wav);
    ESP_LOGW("WebManager", "No recording: %s.", esp_err_to_name(err));
    httpd_resp_set_status(req, err == ESP_ERR_INVALID_STATE ? "503 Service Unavailable" : "500 Internal Server Error");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, err == ESP_ERR_INVALID_STATE ? "Another recording is under way.\n" : "Recording failed: see the log.\n");
  }

  const uint32_t data_size = frames * channels * sizeof(int16_t);
  memcpy(wav, "RIFF", 4);
  put_le(wav + 4, 36 + data_size, 4);
  memcpy(wav + 8, "WAVEfmt ", 8);
  put_le(wav + 16, 16, 4); // fmt chunk size
  put_le(wav + 20, 1, 2); // PCM
  put_le(wav + 22, channels, 2);
  put_le(wav + 24, VoiceCapture::SAMPLE_RATE, 4);
  put_le(wav + 28, VoiceCapture::SAMPLE_RATE * channels * sizeof(int16_t), 4); // byte rate
  put_le(wav + 32, channels * sizeof(int16_t), 2); // block align
  put_le(wav + 34, 16, 2); // bits per sample
  memcpy(wav + 36, "data", 4);
  put_le(wav + 40, data_size, 4);

  httpd_resp_set_type(req, "audio/wav");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"test.wav\"");
  // One send, so the response has a Content-Length.
  err = httpd_resp_send(req, reinterpret_cast<const char *>(wav), WAV_HEADER + data_size);
  heap_caps_free(wav);
  ESP_LOGI("WebManager", "Recording sent: mode %s, %d s, %d channel(s), %lu bytes%s.", mode, seconds, channels, (unsigned long)(WAV_HEADER + data_size),
           err == ESP_OK ? "" : " (send failed)");
  return err;
}
#endif
