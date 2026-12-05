"""Recovery after the broker connection drops, as on a flaky network."""

import re
import time

from shared_behaviour import awake, lvgl_only, lvgl_us_only, tap_lights, wake_to_home  # noqa: F401 (awake: a fixture)

# NSPM_ConfigManager::_task_send_register_request re-sends until accepted, this often.
REGISTER_REQUEST_PERIOD = 5


def test_last_will_marks_panel_offline(awake):
    home = awake
    mark = home.broker.mark()

    home.broker.drop_client(home.panel.client_id)

    will = home.broker.wait_for_message("nspanel/%s/status" % home.mac, lambda m: b"offline" in m.payload,
                                        since=mark, timeout=10)
    assert will.retain  # MqttManager sets last_will.retain


def test_reregisters_after_rename_and_reconnect(awake):
    """A panel renamed in the manager must still complete registration after a reconnect.

    The manager sends register_accept on nspanel/<friendly_name>/command and on
    nspanel/<mac>/command. The panel adopts the manager's name as its hostname,
    and its register_request carries the new name, but it still listens on the old
    name's topic. It must take the accept from the MAC topic, which a rename can't
    change.
    """
    home = awake
    client = home.panel.client_id
    home.manager.config.name = "Renamed Panel"
    home.manager.publish_config()
    home.panel.wait_for_log(r"Updating internal WiFi hostname to match manager provided friendly name")

    reg_mark = home.manager.registration_mark()
    log_mark = home.panel.mark()
    home.broker.drop_client(client)

    request = home.manager.wait_for_registration(since=reg_mark, timeout=120)
    assert request["friendly_name"] == "Renamed Panel"
    home.panel.wait_for_log(r"Received register_accept from manager", since=log_mark, timeout=30)

    # Accepted, so the panel stops asking.
    settled = home.manager.registration_mark()
    home.panel.wait_for_log(r"Subscribed to '%s'" % re.escape(home.manager.config_topic()), since=log_mark, timeout=30)
    time.sleep(2 * REGISTER_REQUEST_PERIOD + 1)  # long enough for two more, if it were still sending
    assert home.manager.registration_mark() - settled <= 1, "panel kept sending register_request after being accepted"


@lvgl_us_only
@lvgl_only
def test_resubscribes_and_reregisters_after_connection_drop_on_lvgl(awake):
    home = awake
    client = home.panel.client_id
    before = set(home.broker.subscriptions(client))
    assert home.manager.config_topic() in before

    reg_mark = home.manager.registration_mark()
    events = home.broker.event_mark()
    log_mark = home.panel.mark()
    assert home.broker.drop_client(client) == 1

    home.broker.wait_for_event("connect", client, since=events, timeout=120)
    home.manager.wait_for_registration(since=reg_mark, timeout=60)
    home.panel.wait_until(lambda: before <= set(home.broker.subscriptions(client)), timeout=60,
                          what="all subscriptions restored (missing: %s)" % (before - set(home.broker.subscriptions(client))))

    # Losing the broker means losing the manager, so the panel shows "Lost connection to manager."
    # and, once the manager is back, its screensaver: the page the firmware logs as shown again.
    home.panel.wait_for_log(r"ScreensaverPage: Showing screensaver page", since=log_mark, timeout=60)
    assert not home.nextion.terminal.faults

    # Still usable afterwards: the display is up again, a tap wakes it, and the next one reaches the manager.
    wake_to_home(home)
    assert tap_lights(home).selected_room == 1


def test_reconnects_within_a_few_seconds_after_a_drop(awake):
    """The IP stays up after a drop, so only esp-mqtt's reconnect_timeout_ms (3 s; was 10 s) gates the retry.

    The task checks at half that interval, so the retry lands 3-4.5 s after the abort. 7 s leaves room for a slow
    CI runner but fails at the old 10-15 s.
    """
    home = awake
    client = home.panel.client_id
    events = home.broker.event_mark()
    assert home.broker.drop_client(client) == 1
    start = time.monotonic()

    home.broker.wait_for_event("connect", client, since=events, timeout=30)
    elapsed = time.monotonic() - start
    print("reconnect after drop: %.1f s" % elapsed)
    assert elapsed < 7, "reconnected %.1f s after the drop; reconnect_timeout_ms should make it 3-4.5 s" % elapsed


ONLINE_SHOWN = r"Manager became online and valid config exists"
OFFLINE_SHOWN = r"Manager is offline\. Showing"


@lvgl_only
def test_manager_status_flapping_ends_on_the_screensaver(awake):
    """The manager's status flips offline and online again faster than the UI follows.

    MANAGER_STATE_CHANGE carries no state: it is posted from NSPM_ConfigManager's own task, coalesced, and its
    handler reads the current state. However the flips are merged, the last one handled must be "online", so the
    panel ends on its screensaver rather than stuck on "Lost connection to manager."
    """
    home = awake
    mark = home.panel.mark()

    # Each status is published only once the panel has taken the previous one, or the subscription core would
    # merge them into the last value and the panel would see no change at all.
    for _ in range(2):
        flip = home.panel.mark()
        home.manager.publish_online(False)
        home.panel.wait_for_log(r"NSPM_ConfigManager: Manager is offline!", since=flip, timeout=30)
        flip = home.panel.mark()
        home.manager.publish_online(True)
        home.panel.wait_for_log(r"NSPM_ConfigManager: Manager is online!", since=flip, timeout=30)

    home.panel.wait_for_log(ONLINE_SHOWN, since=mark, timeout=30)
    time.sleep(2)  # room for one more, late MANAGER_STATE_CHANGE, if anything were still pending
    shown = home.panel.log_lines("%s|%s" % (ONLINE_SHOWN, OFFLINE_SHOWN), since=mark)
    assert re.search(ONLINE_SHOWN, shown[-1]), "last manager state handled was offline:\n%s" % "\n".join(shown)
    assert not home.panel.log_lines(r"No task to post MANAGER_STATE_CHANGE")

    # Usable afterwards: a tap wakes the screensaver to the home page.
    wake_to_home(home)
