#pragma once
#include <ConfigSaveCaller.hpp>
#include <Metrics.hpp>
#include <esp_err.h>

// Every metric the panel serves at GET /metrics. Each is defined, and described for the scrape, in
// PanelMetrics.cpp's registry, which is the list to read for names, labels and units.
//
// Metric names carry the nspanel_ prefix. There are no panel or MAC labels: Prometheus adds those
// from the manager's service discovery. RSSI is not here either; the manager exports it from the
// status report.
namespace PanelMetrics {

// nspanel_mqtt_subscribe_latency_seconds{cause, stage}, see MqttManager::_log_subscribe_latency().
enum SubscribeCause { CAUSE_SUBSCRIBE,
                      CAUSE_RECONNECT,
                      CAUSE_COUNT };
enum SubscribeStage { STAGE_TOTAL,
                      STAGE_QUEUED,
                      STAGE_SUBACK,
                      STAGE_DATA,
                      STAGE_COUNT };
extern LatencyHistogram subscribe_latency[CAUSE_COUNT][STAGE_COUNT];

extern Counter mqtt_connects;
extern Counter mqtt_disconnects;
// nspanel_mqtt_disconnects_by_reason_total{reason}: every MQTT_EVENT_DISCONNECTED (so failed connect attempts too,
// and the same total as nspanel_mqtt_disconnects_total), by mqtt::DisconnectReason (MqttDisconnectLog.hpp), the
// reason label being disconnect_reason_name(). nspanel_mqtt_last_connection_seconds: how long the last connection
// that came up lasted before it dropped. Both recorded in MqttManager.cpp's record_disconnect().
constexpr size_t MQTT_DISCONNECT_REASON_COUNT = 8;
extern Counter mqtt_disconnects_by_reason[MQTT_DISCONNECT_REASON_COUNT];
extern Gauge mqtt_last_connection_seconds;
extern FastHistogram publish_duration;
extern Counter publish_failures_error;
extern Counter publish_failures_disconnected;
// nspanel_mqtt_publish_async_wait_seconds: MqttManager::publish_async(), from queued to the publish returning. The drop
// counts and the queue high-water mark are in mqtt::OutboundStats.
extern LatencyHistogram publish_async_wait;

// custom_log_vprintf() in main.cpp.
extern FastHistogram log_call_duration;
extern FastHistogram log_serial_write_duration;
extern Counter log_lines_dropped;
extern Gauge log_queue_high_water;

// nspanel_button_events_dropped_total: a button press/release the ButtonManager queue had no room for.
extern Counter button_events_dropped;

// nspanel_heap_alloc_failures_total{pool}, nspanel_heap_alloc_failure_last_size_bytes and
// nspanel_boot_after_alloc_failure: see AllocFailMonitor.hpp.
enum AllocFailurePool { POOL_INTERNAL,
                        POOL_PSRAM,
                        POOL_OTHER,
                        POOL_COUNT };
extern Counter heap_alloc_failures[POOL_COUNT];
extern Gauge heap_alloc_failure_last_size;
extern Gauge boot_after_alloc_failure;

// nspanel_esp_timer_callback_duration_seconds{callback}: time spent in our own esp_timer callbacks,
// which all run one after another on the esp_timer task (see TimedEspTimer.hpp).
enum EspTimerCallback { TIMER_STATUS_UPDATE,
                        TIMER_BUZZER_STEP,
                        TIMER_BUTTON, // ButtonManager's iot_button callbacks (they only queue an event).
                        TIMER_SPECIAL_MODE,
                        TIMER_SPECIAL_MODE_TIMEOUT,
                        TIMER_ALLOC_FAIL_REPORT,
                        TIMER_COUNT };
extern FastHistogram esp_timer_callback_duration[TIMER_COUNT];

// nspanel_mqtt_handler_duration_seconds{handler}: how long each consumer holds a task per call.
// handler="mqtt_manager" is MqttManager's own event handler (the only one on esp-mqtt's loop), timed
// per event on the MQTT client task, as are connection listeners (MqttManager::add_connection_listener()).
// Every other handler is a mqtt::subscribe() callback id, timed per delivered message on mqtt_dispatch.
enum MqttHandler { HANDLER_MQTT_MANAGER,
                   HANDLER_NSPM_CONFIG_MANAGER,
                   HANDLER_ROOM_MANAGER,
                   HANDLER_INTERFACE_MANAGER,
                   HANDLER_BUTTON_MANAGER,
                   HANDLER_UPDATE_MANAGER,
                   HANDLER_BUZZER_MANAGER,
                   HANDLER_PANEL_CLOCK,
                   HANDLER_SCREENSAVER_PAGE,
                   HANDLER_ENTITY_PAGE,
                   HANDLER_COUNT };
extern FastHistogram mqtt_handler_duration[HANDLER_COUNT];
// nspanel_mqtt_handler_stack_peak_bytes{handler}: the most stack mqtt_dispatch had used, in bytes, when
// a callback of this handler pushed it to a new peak. 0 when the handler never did. Only the handler
// that set each new peak is credited, so a deep handler running after a deeper one stays at its old value.
extern Gauge mqtt_handler_stack_peak[HANDLER_COUNT];

// nspanel_nextion_window_wait_seconds{class}: time each write to the display waited for room in
// its buffer, recorded by NextionWindow::wait_for_room(). Bulk writes are album art fills.
enum NextionWriteClass { NEXTION_WRITE_NORMAL,
                         NEXTION_WRITE_BULK,
                         NEXTION_WRITE_COUNT };
extern FastHistogram nextion_window_wait[NEXTION_WRITE_COUNT];

// nspanel_wifi_disconnects_total{reason}: WIFI_EVENT_STA_DISCONNECTED by reason, bucketed by
// wifi_disconnect_reason() in WiFiManager.cpp.
enum WifiDisconnectReason { WIFI_DISCONNECT_BEACON_TIMEOUT,
                            WIFI_DISCONNECT_NO_AP_FOUND,
                            WIFI_DISCONNECT_AUTH_FAIL,
                            WIFI_DISCONNECT_ASSOC_FAIL,
                            WIFI_DISCONNECT_AP_DISASSOC,
                            WIFI_DISCONNECT_CONNECTION_FAIL,
                            WIFI_DISCONNECT_OTHER,
                            WIFI_DISCONNECT_COUNT };
extern Counter wifi_disconnects[WIFI_DISCONNECT_COUNT];

// nspanel_wifi_ap_changes_total{reason}: times WiFiManager left an access point by its own decision.
enum WifiApChangeReason { WIFI_AP_CHANGE_STALLED, // Joined, but the gateway did not answer through it.
                          WIFI_AP_CHANGE_ROAMED,  // Another one was much stronger.
                          WIFI_AP_CHANGE_COUNT };
extern Counter wifi_ap_changes[WIFI_AP_CHANGE_COUNT];

// nspanel_eth_link_downs_total: Ethernet link losses, counted by EthernetManager. nspanel_network_interface: the
// interface carrying the panel's traffic, from NetworkManager::active_interface(): 0 none, 1 Wi-Fi, 2 Ethernet.
extern Counter eth_link_downs;

// Wi-Fi power save, recorded by WiFiManager::_apply_power_save() (under its _power_save_mutex):
// nspanel_wifi_power_save_mode (0 none, 1 modem sleep; absent until a mode has been applied, and
// after a failed esp_wifi_set_ps()), nspanel_wifi_power_save_seconds_total{mode} and
// nspanel_wifi_power_save_set_failures_total.
void wifi_power_save_applied(bool low_latency);
void wifi_power_save_failed();

// config.json on LittleFS, recorded by ConfigManager. nspanel_config_saves_total{caller, outcome}: every
// save_config() and change() call by what asked for it (ConfigSaveCaller) and what it did (written,
// skipped as unchanged, refused because config.json could not be read at boot, lock timeout, or a
// failed open/write/close). nspanel_config_write_duration_seconds:
// fopen() to fclose() of each write attempted. nspanel_config_written_bytes_total: bytes written (wear).
// nspanel_config_file_bytes: the size of the last successful write. nspanel_config_load_state: what
// the boot load found: 0 loaded, 1 missing, 2 unreadable.
enum ConfigSaveOutcome { CONFIG_SAVE_WRITTEN,
                         CONFIG_SAVE_UNCHANGED,
                         CONFIG_SAVE_REFUSED_UNREADABLE,
                         CONFIG_SAVE_LOCK_TIMEOUT,
                         CONFIG_SAVE_FAILED,
                         CONFIG_SAVE_OUTCOME_COUNT };
extern Counter config_saves[CONFIG_SAVE_CALLER_COUNT][CONFIG_SAVE_OUTCOME_COUNT];
extern LatencyHistogram config_write_duration;
extern Counter config_written_bytes;
extern Gauge config_file_bytes;
extern Gauge config_load_state;

// The wall clock, recorded by PanelClock. nspanel_clock_source: what last set it, 0 not set since boot, 1 SNTP,
// 2 the manager (only while SNTP has not synced recently). nspanel_clock_sets_total{source}: every time each one set
// it: SNTP about once per CONFIG_LWIP_SNTP_UPDATE_DELAY, the manager once per epoch message it was used for.
enum ClockSource { CLOCK_SOURCE_SNTP,
                   CLOCK_SOURCE_MANAGER,
                   CLOCK_SOURCE_COUNT };
extern Gauge clock_source;
extern Counter clock_sets[CLOCK_SOURCE_COUNT];

// The last firmware update this panel made, recorded by UpdateManager. A successful update reboots
// the panel, so UpdateManager keeps the numbers in NVS and hands them over again at boot.
// nspanel_firmware_update_last_phase_milliseconds{phase}, in the order they run: erase (the inactive
// slot, before connecting), connect (open the download, read the headers), transfer (download and flash
// writes), finish (image verification, boot partition switch). nspanel_firmware_update_last_image_bytes:
// the image's size. Both are absent until the panel has timed an update.
enum FirmwareUpdatePhase { FIRMWARE_PHASE_CONNECT,
                           FIRMWARE_PHASE_ERASE,
                           FIRMWARE_PHASE_TRANSFER,
                           FIRMWARE_PHASE_FINISH,
                           FIRMWARE_PHASE_COUNT };
void firmware_update_timed(const uint32_t phase_ms[FIRMWARE_PHASE_COUNT], uint32_t image_bytes);

#if defined(BOARD_CUSTOM)
// The voice recorder (lib/VoiceRecorder, docs/VOICE_RECORDER.md section 8).
// nspanel_voice_recordings_total{outcome}: how each recording ended.
enum VoiceOutcome { VOICE_SENT,
                    VOICE_CANCELLED,
                    VOICE_TOO_SHORT,
                    VOICE_CAPTURE_FAILED,
                    VOICE_BUSY,
                    VOICE_OUTCOME_COUNT };
extern Counter voice_recordings[VOICE_OUTCOME_COUNT];
extern Counter voice_limit;             // nspanel_voice_recordings_limit_total: recordings that hit MAX_FRAMES
extern Counter voice_recorded_ms;       // nspanel_voice_recorded_seconds_total (kept as milliseconds)
extern Counter voice_announce_failures; // nspanel_voice_announce_failures_total
// nspanel_voice_http_requests_total{status}: serve() responses.
enum VoiceHttp { VOICE_HTTP_200,
                 VOICE_HTTP_206,
                 VOICE_HTTP_404,
                 VOICE_HTTP_410,
                 VOICE_HTTP_416,
                 VOICE_HTTP_COUNT };
extern Counter voice_http_requests[VOICE_HTTP_COUNT];
extern Counter voice_http_bytes;     // nspanel_voice_http_bytes_total
extern Counter voice_http_aborted;   // nspanel_voice_http_aborted_total: downloads that did not finish (client gone, stalled, too slow)
extern Counter voice_sink_overruns;  // nspanel_voice_sink_overruns_total

// The screen recorder (lib/ScreenRecorder, docs/CUSTOM_PCB.md "Screen recording"), GET /screencast.
// nspanel_screencast_frames_total{result}: encoded (the JPEG engine produced one), sent (to the client),
// skipped (shown but not encoded: the frame-rate cap, or a newer frame came first), torn (the display
// moved on before the encoder had read the whole frame, so it was dropped), dropped (encoded, then lost to
// a lagging client) and failed (the encoder returned an error or overflowed its output slot).
enum ScreencastResult { SCREENCAST_ENCODED,
                        SCREENCAST_SENT,
                        SCREENCAST_SKIPPED,
                        SCREENCAST_TORN,
                        SCREENCAST_DROPPED,
                        SCREENCAST_FAILED,
                        SCREENCAST_RESULT_COUNT };
extern Counter screencast_frames[SCREENCAST_RESULT_COUNT];
extern FastHistogram screencast_encode_duration; // nspanel_screencast_encode_duration_seconds: one hardware JPEG encode
extern FastHistogram screencast_swap_wait;       // nspanel_screencast_swap_wait_seconds: how long show() waited for the encoder to let go of a buffer (bounded at 30 ms)
extern Counter screencast_bytes;                 // nspanel_screencast_bytes_total: JPEG bytes sent
extern Counter screencast_send_stalls;           // nspanel_screencast_send_stalls_total: sends that took over 200 ms
extern Gauge screencast_active;                  // nspanel_screencast_active: 1 while a client is streaming
#endif

/**
 * Create the lock that serialises scrapes. Call once, before the web server starts.
 */
void init();

/**
 * Write every panel metric to @param sink in Prometheus text format (see Metrics::write_text()).
 * Never blocks on anything but another scrape: it only reads atomics and heap statistics.
 * @return ESP_OK, ESP_ERR_TIMEOUT if another scrape held the lock for too long, or ESP_FAIL if the
 *         sink gave up.
 */
esp_err_t write(Metrics::Sink sink, void *ctx);

} // namespace PanelMetrics
