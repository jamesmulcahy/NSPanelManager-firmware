#pragma once

#include <MqttSubscriptions.hpp>
#include <atomic>
#include <cstdint>
#include <esp_timer.h>
#include <mutex>
#include <string>
#include <vector>

/*
 * A to-do list's page (TodoView; TODO_CONTRACT.md section 5): the items of one NSPanelEntityState.todo, open
 * ones first, paged. A tap on a row ticks or reopens the item: the manager is sent a todo_item_command and the
 * row shows the new value, dimmed, until a state arrives in which the item has it (or 5 s pass).
 *
 * Opened from a to-do tile (TilesPage) and left with the view's back arrow, which returns to the room page it
 * came from. It follows the tile's state topic only while it is shown.
 *
 * Threads: show() and the actions run on LvglUi's task; the state arrives on mqtt_dispatch and is handed on to
 * LvglUi's task; the views are drawn on the GUI task, which also does the paging (it alone knows how many rows
 * fit the layout).
 */
class TodoPage {
public:
  /**
   * Show the list whose state is on `state_topic`. LvglUi's task.
   */
  static void show(const std::string &state_topic, int32_t todo_id);
  static void unshow();

private:
  struct Item {
    std::string uid;
    std::string summary;
    bool completed = false; // As the manager last said
  };
  struct Pending {
    std::string uid;
    bool completed;   // The value asked for
    int64_t until_us; // When it is given up on
  };
  struct Row {
    std::string uid;
    std::string summary;
    bool completed;   // As shown: the pending value if there is one
    bool pending;
  };

  static void _handle_state(const mqtt::Message &message, void *context);
  static void _render();                          // LvglUi's task
  static void _action(int action, int32_t value); // LvglUi's task
  static void _tap_row(int row);
  static void _send_item(int32_t todo_id, const std::string &uid, bool completed);
  static void _arm_timer(int64_t until_us);
  static void _timer_fired(void *arg);

  static inline std::mutex _mutex; // _name .. _rows
  static inline std::string _name;
  static inline bool _have_state = false;
  static inline bool _available = true;
  static inline int _open_count = 0;
  static inline std::vector<Item> _items; // HA's order
  static inline std::vector<Pending> _pending;
  static inline std::vector<Row> _rows;   // What was drawn last, in order: a row tap means the row at this index
  static inline int32_t _todo_id = 0;

  static inline std::atomic<int> _page = 0;          // The page wanted; the GUI task clamps it to what exists
  static inline std::atomic<int> _rows_per_page = 1; // What the GUI task last drew with
  static inline std::atomic<uint32_t> _generation = 0;
  static inline std::mutex _subscription_mutex;
  static inline mqtt::Subscription _subscription;
  static inline esp_timer_handle_t _timer = NULL;

  static constexpr int64_t PENDING_TIMEOUT_US = 5 * 1000 * 1000;
};
