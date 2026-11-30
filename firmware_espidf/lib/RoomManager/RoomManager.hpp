#pragma once
#include "RoomLayout.hpp"
#include "RoomManager_event.hpp"
#include <MqttSubscriptions.hpp>
#include <MutexWrapper.hpp>
#include <atomic>
#include <esp_timer.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <esp_event.h>
#include <list>
#include <memory>
#include <protobuf_nspanel.pb-c.h>

class RoomManager {
public:
  /**
   * Load and initialize RoomManager.
   */
  static void init();

  /**
   * @brief Get the home page status
   * @param status: Reference to where to save NSPanelRoomStatus to
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t get_home_page_status(std::shared_ptr<NSPanelRoomStatus> *status);

  /**
   * @brief Get the home page status for all rooms
   * @param status: Reference to where to save NSPanelRoomStatus to
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t get_home_page_status_all_rooms(std::shared_ptr<NSPanelRoomStatus> *status);

  /**
   * @brief Get a room status pointer to a __unpacked protobuf
   * @param status: Reference to where to save NSPanelRoomStatus to
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t get_home_page_status_mutable(std::shared_ptr<NSPanelRoomStatus> *status);

  /**
   * @brief Get a room status pointer to a __unpacked protobuf for status for all rooms
   * @param status: Reference to where to save NSPanelRoomStatus to
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t get_home_page_status_mutable_all_rooms(std::shared_ptr<NSPanelRoomStatus> *status);

  /**
   * @brief Go to the specified room
   * @param room_id: The ID of the room to go to.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_room_id(uint32_t room_id);

  /**
   * @brief Navigate to the previous room in order
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_previous_room();

  /**
   * @brief Navigate to the next room in order
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_next_room();

  struct RoomName {
    uint32_t id;
    std::string name; // Empty while not yet known
  };

  /**
   * @brief The rooms this panel may show, in the config's order, with the names seen so far. A room's
   * name only arrives with its state, so call request_room_names() to learn the rest.
   */
  static std::vector<RoomName> room_names();

  /**
   * @brief If any allowed room's name is unknown, learn them all: subscribe for a few seconds to
   * every room's state topic (a wildcard; the states are retained), keep the names, unsubscribe.
   * Posts ROOM_NAMES_UPDATED when done. The current room's own subscription is untouched. Any task.
   */
  static void request_room_names();

  /**
   * @brief The current room's layout (its tiles, in order), or nullptr until it has arrived for the room
   * shown now: it is dropped when the room changes, so a layout of another room is never returned. Any task.
   */
  static std::shared_ptr<const RoomLayout> get_layout();

  /**
   * @brief The layout and the states of tile page `page`'s tiles as of one moment: states[i] belongs to
   * layout->tiles[page * layout->tiles_per_page() + i]. Only that page's states are copied. layout is nullptr
   * (and states empty) when there is none; states is empty when the page is past the layout's end. Any task.
   */
  static void get_tile_page(int page, std::shared_ptr<const RoomLayout> *layout, std::vector<RoomTileState> *states);

  /**
   * @brief The layout and, for the overview's rows, the states of its media player tiles, its first thermostat and its
   * cover tiles as of one moment: states[i] belongs to layout->tiles[i], and every other tile's state is left
   * default (not copied). layout is nullptr (and states empty) when there is none. Any task.
   */
  static void get_row_states(std::shared_ptr<const RoomLayout> *layout, std::vector<RoomTileState> *states);

  /**
   * @brief The state of layout tile `index`; false if the room has no such tile (any more). Any task.
   */
  static bool get_tile_state(size_t index, RoomTileState *state);

  /**
   * @brief As get_tile_state(), but only if `layout` is still the room's layout and tile `index` is of `kind`, checked
   * under the same lock as the read; false otherwise. Any task.
   */
  static bool get_tile_state(const std::shared_ptr<const RoomLayout> &layout, size_t index, RoomTileKind kind, RoomTileState *state);

  /**
   * @brief Which tiles are on screen: the room's tile topics are held in this range first, then the rest
   * in order (Q1: the visible page's state fills in first). Applies to the next hold, so call it before the
   * room's layout arrives; count 0 when no tiles are shown. Any task.
   */
  static void set_visible_tiles(int first, int count);

  /**
   * @brief Hold again any tile topic whose subscription failed (the layout's, or a reconcile's, next chance). Any task.
   */
  static void retry_holds();

  /**
   * @brief Whether an event could not be posted (the queue stayed full) since the last call, and clears it: a page
   * that missed it may be stale and should look at everything again. Any task.
   */
  static bool take_dropped_events() { return RoomManager::_events_dropped.exchange(false); }

  /**
   * @brief Navigate to the default room
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_default_room();

  /**
   * @brief Return the ID of the currently displayed room.
   * @return ID of currently displayed room.
   */
  static uint32_t get_current_room_id();

  /**
   * @brief Will replace current room status with the one provided
   * @param status: The new room status to be replaced into the list of rooms.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t replace_home_page_status(std::shared_ptr<NSPanelRoomStatus> status);

  /**
   * @brief Will replace room status object respresenting all rooms status with the one provided
   * @param status: The new room status to be replaced into the list of rooms.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t replace_home_page_status_all_rooms(std::shared_ptr<NSPanelRoomStatus> status);

  /**
   * @brief Get an NSPanelRoomEntitiesPage status object for the currently selected room that contains all entities to be displayed and their values
   * @param status: Reference to where to save NSPanelRoomEntitiesPage to
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t get_current_room_entities_page_status(std::shared_ptr<NSPanelRoomEntitiesPage> *status);

  /**
   * @brief Go to the specified entities page
   * @param room_id: The ID of the page to go to.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_entities_page_id(uint32_t page_id);

  /**
   * @brief Go to the first entities page for the currently selected room.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t go_to_first_entities_page();

  /**
   * @brief Navigate to the previous entities page in order and if needed, change to previous room with an entity page defined.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_previous_entities_page();

  /**
   * @brief Navigate to the next entities page in order and if needed, change to next room with an entity page defined.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_next_entities_page();

  /**
   * @brief Go to the first scenes page for the currently selected room.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t go_to_first_scenes_page();

  /**
   * @brief Navigate to the previous scenes page in order and if needed, change to previous room with an entity page defined.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_previous_scenes_page();

  /**
   * @brief Navigate to the next scenes page in order and if needed, change to next room with an entity page defined.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_next_scenes_page();

  /**
   * @brief Go to the first global scenes page.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED
   */
  static esp_err_t go_to_first_global_scenes_page();

  /**
   * @brief Navigate to the previous global scenes page in order and if needed wrap around to end.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_previous_global_scenes_page();

  /**
   * @brief Navigate to the next scenes page in order and if needed, wrap around to beginning.
   * @return ESP_OK if operation was successful, otherwise ESP_ERR_NOT_FINISHED or ESP_ERR_NOT_FOUND
   */
  static esp_err_t go_to_next_global_scenes_page();

  /**
   * @brief Register event handler for events.
   * @param event_id: The event id to subscribe to.
   * @param event_handler: The event handler callback to register
   * @param event_handler_arg: Any argument to the event handler.
   */
  static esp_err_t register_handler(int32_t event_id, esp_event_handler_t event_handler, void *event_handler_arg);

  /**
   * @brief The loop ROOMMANAGER_EVENTs are posted on, for PageHandlers::add_to().
   */
  static esp_event_loop_handle_t event_loop() { return RoomManager::_local_event_loop; }

  /**
   * @brief Unregister event handler for events.
   * @param event_id: The event id to unsubscribe from.
   * @param event_handler: The event handler callback to register
   */
  static esp_err_t unregister_handler(int32_t event_id, esp_event_handler_t event_handler);

private:
  // Remember a room's name; posts ROOM_NAMES_UPDATED if it changed (and `notify`).
  static void _note_room_name(int32_t room_id, const char *name, bool notify);
  static void _room_names_scan_done(void *arg);
  // Room id -> name, for every room whose state has been seen.
  static inline std::map<int32_t, std::string> _room_names;
  static inline std::mutex _room_names_mutex;
  // The wildcard topic while a scan runs, else empty.
  static inline MutexWrapped<std::string> _room_names_scan_topic;
  static inline mqtt::Subscription _room_names_subscription;
  static inline esp_timer_handle_t _room_names_scan_timer = NULL;

  // The mqtt::Subscription callbacks, on mqtt_dispatch. context is the room or entities page id the
  // hold was taken for; a state for any other than the current one is from a hold since replaced.
  static void _handle_room_state(const mqtt::Message &message, void *context);
  static void _handle_all_rooms_state(const mqtt::Message &message, void *context);
  static void _handle_entities_page_state(const mqtt::Message &message, void *context);
  static void _handle_room_names_scan(const mqtt::Message &message, void *context);
  static void _handle_room_layout(const mqtt::Message &message, void *context);
  static void _handle_tile_state(const mqtt::Message &message, void *context);

  // A new room is shown: forget the last room's layout and tile states, release its tile holds (they linger,
  // so coming back is quick) and start timing the new room's state. Any task.
  static void _enter_room(uint32_t room_id); // Does not post ROOM_LAYOUT_UPDATED: go_to_room_id() does, once it has let go of _navigation_mutex
  // Hold the topics of `layout`'s tiles (the visible page's first), unless they are the ones already held.
  static void _hold_tiles(const std::shared_ptr<const RoomLayout> &layout);
  // The room's time from hold to last tile state, once, when the last one arrives: the line to log (after
  // unlocking), or "". Caller holds _tiles_mutex.
  static std::string _entry_progress_locked();
  static void _post_event(roommanager_event_t event, int32_t index);

  /**
   * @brief Handle events triggered from other places.
   */
  static void _event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

  /**
   * @brief Hold @param topic as STATE in @param subscription, releasing whatever it held before, and
   * store the topic in @param current_topic. Taking the new hold first keeps a topic held again
   * subscribed, and its new holder gets the cached state at once.
   * @param only_if_moved: Do nothing if current_topic already is topic (a config reload).
   * @return True if the hold was replaced.
   */
  static bool _hold(MutexWrapped<std::string> *current_topic, mqtt::Subscription *subscription, std::string topic,
                    mqtt::Callback callback, uint32_t id, bool only_if_moved);

  /**
   * Function used when shared_ptr goes out of scope. Used to delete the underlying object
   * using the nspanel_room_status__free_unpacked function
   */
  static void _nspanel_room_status_shared_ptr_deleter(NSPanelRoomStatus *status);

  /**
   * Function used when shared_ptr goes out of scope. Used to delete the underlying object
   * using the nspanel_room_entities_page__free_unpacked function
   */
  static void _nspanel_room_entities_page_shared_ptr_deleter(NSPanelRoomEntitiesPage *status);

  // Vars:
  // The holds on the topics below. _subscriptions_mutex serialises replacing them, from any task.
  static inline std::atomic<bool> _events_dropped = false;
  static inline std::mutex _subscriptions_mutex;
  // Serialises go_to_room_id(), which changes the room id and the room's holds together. Taken before the others.
  static inline std::mutex _navigation_mutex;
  static inline mqtt::Subscription _home_page_subscription;
  static inline mqtt::Subscription _all_rooms_subscription;
  static inline mqtt::Subscription _entities_page_subscription;
  // The current room's layout topic, and its tiles' state topics (under _subscriptions_mutex), in the order held.
  static inline MutexWrapped<std::string> _current_layout_topic;
  static inline mqtt::Subscription _layout_subscription;
  static inline std::vector<mqtt::Subscription> _tile_subscriptions;
  static inline std::vector<std::string> _held_tile_topics;
  // Which tile indexes are on screen (set_visible_tiles()); read when holding.
  static inline std::atomic<int> _visible_first = 0;
  static inline std::atomic<int> _visible_count = 0;

  // The current room's layout and what its tiles' topics said. Written on mqtt_dispatch and by _enter_room(),
  // read from any task; _tiles_mutex guards all of it and is never held with _subscriptions_mutex or while
  // posting an event.
  static inline std::mutex _tiles_mutex;
  static inline std::shared_ptr<const RoomLayout> _layout;
  static inline std::vector<RoomTileState> _tile_states; // Parallel to _layout->tiles
  static inline int64_t _room_entered_us = 0;
  static inline bool _entry_logged = true;

  // Status of home page for currently selected room
  static inline std::shared_ptr<NSPanelRoomStatus> _home_page = nullptr;

  // The MQTT topic to receive the NSPanelRoomStatus protobuf object from.
  static inline MutexWrapped<std::string> _current_home_page_status_topic;

  // The currently selected room ID
  static inline std::atomic<uint32_t> _current_room_id;

  // The MQTT topic for the "All roms" mode state topic.
  static inline MutexWrapped<std::string> _all_rooms_state_topic;

  // Status of home page for all rooms
  static inline std::shared_ptr<NSPanelRoomStatus> _home_page_all_rooms = nullptr;

  // Mutex to only allow one task at the time to access the status of the home page
  static inline SemaphoreHandle_t _home_page_mutex;

  // Current entities page that is showing
  static inline std::shared_ptr<NSPanelRoomEntitiesPage> _entities_page;

  // The MQTT topic to receive EntitiesPage protobuf object from.
  static inline MutexWrapped<std::string> _current_entities_page_status_topic;

  // The currently selected entity page ID
  static inline std::atomic<uint32_t> _current_entities_page_id;

  // Mutex to allow only one task at the time to access the current entities page shared_ptr
  static inline SemaphoreHandle_t _entities_page_mutex;

  // Task handle to task that loads all rooms via MQTT
  static inline TaskHandle_t _load_all_rooms_task_handle;

  // Arguments used to initialize the local event loop for RoomManager events
  static inline esp_event_loop_args_t _local_event_loop_args;

  // Event loop used for RoomManager events
  static inline esp_event_loop_handle_t _local_event_loop = NULL;
};