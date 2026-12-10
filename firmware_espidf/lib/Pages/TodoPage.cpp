#include <ConfigManager.hpp>
#include <InterfaceManager.hpp>
#include <LvglRenderer.hpp>
#include <LvglText.hpp>
#include <LvglUi.hpp>
#include <MqttManager.hpp>
#include <NSPM_ConfigManager.hpp>
#include <PanelMetrics.hpp>
#include <PsramProtobuf.hpp>
#include <RoomPages.hpp>
#include <TodoPage.hpp>
#include <TodoView.hpp>
#include <algorithm>
#include <esp_log.h>
#include <protobuf_nspanel.pb-c.h>
#include <protobuf_nspanel_entity.pb-c.h>

// Defined here, not `static inline` in the header: see check_static_init.py.
std::mutex TodoPage::_mutex;
std::string TodoPage::_name;
std::vector<TodoPage::Item> TodoPage::_items;
std::vector<TodoPage::Pending> TodoPage::_pending;
std::vector<TodoPage::Row> TodoPage::_rows;
std::mutex TodoPage::_subscription_mutex;
mqtt::Subscription TodoPage::_subscription;

static const char *TAG = "TodoPage";

void TodoPage::show(const std::string &state_topic, int32_t todo_id) {
  if (!LvglUi::active()) {
    return;
  }
  esp_log_level_set(TAG, ConfigManager::log_level);
  ESP_LOGI(TAG, "Showing to-do list %d.", (int)todo_id);
  InterfaceManager::begin_page(TodoPage::unshow);
  TodoView::on_action = [](TodoView::Action action, int32_t value) {
    LvglUi::defer([action, value]() { TodoPage::_action((int)action, value); });
  };
  {
    std::lock_guard<std::mutex> lock(TodoPage::_mutex);
    TodoPage::_name.clear(); // The state brings the list's name
    TodoPage::_todo_id = todo_id;
    TodoPage::_have_state = false;
    TodoPage::_available = true;
    TodoPage::_open_count = 0;
    TodoPage::_items.clear();
    TodoPage::_pending.clear();
    TodoPage::_rows.clear();
  }
  TodoPage::_page = 0;
  TodoPage::_render();

  // Last: a cached state is delivered at once, on mqtt_dispatch. The new hold is taken before the old one goes.
  std::lock_guard<std::mutex> lock(TodoPage::_subscription_mutex);
  const uint32_t generation = ++TodoPage::_generation;
  TodoPage::_subscription = mqtt::subscribe(state_topic, mqtt::Kind::STATE, &TodoPage::_handle_state,
                                            reinterpret_cast<void *>(static_cast<uintptr_t>(generation)), PanelMetrics::HANDLER_ENTITY_PAGE);
  if (!TodoPage::_subscription.active()) [[unlikely]] {
    ESP_LOGE(TAG, "Failed to subscribe to %s.", state_topic.c_str());
  }
}

void TodoPage::unshow() {
  {
    std::lock_guard<std::mutex> lock(TodoPage::_subscription_mutex);
    ++TodoPage::_generation;
    TodoPage::_subscription.reset();
  }
  if (TodoPage::_timer != NULL) {
    esp_timer_stop(TodoPage::_timer);
  }
}

void TodoPage::_handle_state(const mqtt::Message &message, void *context) {
  // mqtt_dispatch. A callback from a hold released since carries an older generation.
  const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
  if (message.payload.empty() || generation != TodoPage::_generation.load()) {
    return;
  }
  NSPanelEntityState *state = nspanel_entity_state__unpack(psram_protobuf_allocator(), message.payload.size(), message.payload.data());
  if (state == NULL) {
    ESP_LOGE(TAG, "Received a state that is not a protobuf.");
    return;
  }
  if (state->entity_case == NSPANEL_ENTITY_STATE__ENTITY_TODO) {
    const NSPanelEntityState__Todo *todo = state->todo;
    std::vector<Item> items;
    items.reserve(todo->n_items);
    for (size_t i = 0; i < todo->n_items; i++) {
      const NSPanelEntityState__Todo__Item *item = todo->items[i];
      if (item != NULL && item->uid != NULL) {
        items.push_back({item->uid, item->summary != NULL ? item->summary : "", (bool)item->completed});
      }
    }
    {
      std::lock_guard<std::mutex> lock(TodoPage::_mutex);
      if (todo->name != NULL && todo->name[0] != 0) {
        TodoPage::_name = todo->name;
      }
      TodoPage::_have_state = true;
      TodoPage::_available = todo->available;
      TodoPage::_open_count = todo->open_count;
      // A pending tick is done once the item has the value asked for (or is gone).
      std::erase_if(TodoPage::_pending, [&items](const Pending &pending) {
        auto it = std::find_if(items.begin(), items.end(), [&pending](const Item &item) { return item.uid == pending.uid; });
        return it == items.end() || it->completed == pending.completed;
      });
      TodoPage::_items = std::move(items);
    }
    LvglUi::defer([generation]() {
      if (generation == TodoPage::_generation.load()) {
        TodoPage::_render();
      }
    });
  } else {
    ESP_LOGW(TAG, "State is not a to-do list's: dropped.");
  }
  nspanel_entity_state__free_unpacked(state, psram_protobuf_allocator());
}

void TodoPage::_render() {
  // LvglUi's task.
  std::string name;
  std::string empty_text;
  bool available;
  int open_count;
  std::vector<Row> rows; // Open first (stable: HA's order kept), then completed
  int64_t next_expiry = 0;
  {
    std::lock_guard<std::mutex> lock(TodoPage::_mutex);
    const int64_t now = esp_timer_get_time();
    std::erase_if(TodoPage::_pending, [now](const Pending &pending) { return pending.until_us <= now; }); // Reverts to the last state
    name = TodoPage::_name;
    available = TodoPage::_available;
    open_count = TodoPage::_open_count;
    for (bool completed : {false, true}) {
      for (const Item &item : TodoPage::_items) {
        if (item.completed != completed) {
          continue;
        }
        Row row{item.uid, item.summary, item.completed, false};
        for (const Pending &pending : TodoPage::_pending) {
          if (pending.uid == item.uid) {
            row.completed = pending.completed;
            row.pending = true;
            break;
          }
        }
        rows.push_back(std::move(row));
      }
    }
    for (const Pending &pending : TodoPage::_pending) {
      next_expiry = next_expiry == 0 ? pending.until_us : std::min(next_expiry, pending.until_us);
    }
    TodoPage::_rows = rows;
    empty_text = TodoPage::_have_state ? "Nothing to do" : "Loading";
  }
  if (next_expiry != 0) {
    TodoPage::_arm_timer(next_expiry);
  }
  // The GUI task does the paging: only it knows the layout (rows_per_page), and a rebuild draws again with this.
  LvglUi::show(LvglUi::View::TODO, TodoView::build, [name, available, open_count, rows, empty_text]() {
    const int per_page = TodoView::rows_per_page(LvglRenderer::landscape());
    const int total = (int)rows.size();
    const int pages = std::max(1, (total + per_page - 1) / per_page);
    const int page = std::clamp(TodoPage::_page.load(), 0, pages - 1);
    TodoPage::_page = page;
    TodoPage::_rows_per_page = per_page;
    TodoState view;
    view.name = LvglText::utf8(name);
    view.available = available;
    view.open_count = open_count;
    view.page = page;
    view.page_count = pages;
    view.empty_text = empty_text;
    view.count = std::max(0, std::min(per_page, total - page * per_page));
    for (int i = 0; i < view.count; i++) {
      const Row &row = rows[page * per_page + i];
      view.rows[i].uid = row.uid;
      view.rows[i].summary = LvglText::utf8(row.summary);
      view.rows[i].completed = row.completed;
      view.rows[i].pending = row.pending;
    }
    std::string line;
    for (int i = 0; i < view.count; i++) {
      line += std::string(i > 0 ? "; " : "") + (view.rows[i].completed ? "[x]" : "[ ]") + (view.rows[i].pending ? "* " : " ") + view.rows[i].summary;
    }
    ESP_LOGI(TAG, "Drawing '%s' (%d left%s) page %d/%d: %s", view.name.c_str(), open_count, available ? "" : ", unavailable", page + 1, pages, line.c_str());
    TodoView::show(view);
  });
}

void TodoPage::_arm_timer(int64_t until_us) {
  if (TodoPage::_timer == NULL) {
    esp_timer_create_args_t args = {};
    args.callback = TodoPage::_timer_fired;
    args.name = "todo_pending";
    if (esp_timer_create(&args, &TodoPage::_timer) != ESP_OK) {
      return;
    }
  }
  esp_timer_stop(TodoPage::_timer);
  esp_timer_start_once(TodoPage::_timer, std::max<int64_t>(until_us - esp_timer_get_time(), 1000) + 1000);
}

void TodoPage::_timer_fired(void *arg) {
  // esp_timer's task: a hand-over only.
  LvglUi::defer([]() {
    if (InterfaceManager::is_current_page(TodoPage::unshow)) {
      TodoPage::_render();
    }
  });
}

void TodoPage::_action(int action, int32_t value) {
  if (!InterfaceManager::is_current_page(TodoPage::unshow)) {
    return; // Left the page before the action got here.
  }
  switch ((TodoView::Action)action) {
  case TodoView::Action::BACK:
    RoomPages::show_remembered(); // The room page it was opened from
    return;
  case TodoView::Action::ITEM:
    TodoPage::_tap_row(value);
    return;
  case TodoView::Action::PREV_PAGE:
    TodoPage::_page = std::max(0, TodoPage::_page.load() - 1);
    TodoPage::_render();
    return;
  case TodoView::Action::NEXT_PAGE:
    TodoPage::_page = TodoPage::_page.load() + 1; // Clamped by the draw
    TodoPage::_render();
    return;
  }
}

void TodoPage::_tap_row(int row) {
  std::string uid;
  bool completed;
  int32_t todo_id;
  {
    std::lock_guard<std::mutex> lock(TodoPage::_mutex);
    const int index = TodoPage::_page * TodoPage::_rows_per_page + row;
    if (row < 0 || index < 0 || index >= (int)TodoPage::_rows.size()) {
      return;
    }
    const Row &shown = TodoPage::_rows[index];
    uid = shown.uid;
    completed = !shown.completed; // The new value, whatever was last asked for
    todo_id = TodoPage::_todo_id;
    std::erase_if(TodoPage::_pending, [&uid](const Pending &pending) { return pending.uid == uid; });
    TodoPage::_pending.push_back({uid, completed, esp_timer_get_time() + PENDING_TIMEOUT_US});
  }
  ESP_LOGD(TAG, "Item %s: %s.", uid.c_str(), completed ? "tick" : "reopen");
  TodoPage::_send_item(todo_id, uid, completed);
  TodoPage::_render();
}

void TodoPage::_send_item(int32_t todo_id, const std::string &uid, bool completed) {
  NSPanelMQTTManagerCommand__TodoItemCommand item = NSPANEL_MQTTMANAGER_COMMAND__TODO_ITEM_COMMAND__INIT;
  item.todo_id = todo_id;
  item.uid = const_cast<char *>(uid.c_str());
  item.completed = completed;
  NSPanelMQTTManagerCommand command = NSPANEL_MQTTMANAGER_COMMAND__INIT;
  command.command_data_case = NSPANEL_MQTTMANAGER_COMMAND__COMMAND_DATA_TODO_ITEM_COMMAND;
  command.todo_item_command = &item;
  command.nspanel_id = NSPM_ConfigManager::get_nspanel_id();

  const size_t packed_length = nspanel_mqttmanager_command__get_packed_size(&command);
  std::vector<uint8_t> buffer(packed_length);
  if (nspanel_mqttmanager_command__pack(&command, buffer.data()) != packed_length) [[unlikely]] {
    ESP_LOGE(TAG, "Failed to pack the to-do command.");
    return;
  }
  if (!MqttManager::publish_async(NSPM_ConfigManager::get_manager_command_topic(), buffer.data(), packed_length, false, 0, 2000)) {
    ESP_LOGE(TAG, "Failed to send the to-do command.");
  }
}
