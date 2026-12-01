"""The overview's media, all-covers and climate rows (ROOM_PAGES_PLAN.md, F4).

The panel derives the rows from the room's tile states: the playing or paused media player whose playback state
changed most recently (else the first), the covers as one, and the first thermostat. The overview logs the rows
once per change ("OverviewPage: Rows: ..."), which
the tests read; the taps are the US layout's (see shared_behaviour.py).
"""

import time

from nspm_qemu.fake_manager import TileKind, media_tile
from nspm_qemu.proto import nspanel as pb
from shared_behaviour import awake, lvgl_only, lvgl_us_only, settle  # noqa: F401

Cmd = pb.NSPanelMQTTManagerCommand
pytestmark = [lvgl_only, lvgl_us_only]

MEDIA_ROW, MEDIA_PLAY, MEDIA_NEXT = (80, 257), (232, 257), (284, 257)
COVERS_OPEN, COVERS_STOP, COVERS_CLOSE = (180, 317), (232, 317), (284, 317)
CLIMATE_ROW, CLIMATE_DOWN, CLIMATE_UP = (80, 375), (232, 375), (284, 375)  # No mode icon beside them when the thermostat has none

ROWS = r"OverviewPage: Rows: .*"


def wait_for_rows(rig, pattern, since=0, timeout=30):
    """Waits for the overview to draw rows matching `pattern` (a regex searched in the rest of the log line)."""
    return rig.panel.wait_for_log(ROWS + pattern, since=since, timeout=timeout)


def command(rig, field, since):
    return rig.manager.wait_for_command(lambda c: c.WhichOneof("CommandData") == field, since=since, timeout=30)


def test_the_rows_show_the_offices_media_covers_and_climate(awake):
    wait_for_rows(awake, r"media Office Sonos \[ - \] not playing, covers 2 mixed, climate Office Heat \[71° > 68°\]")
    settle(awake.nextion)
    awake.nextion.screenshot("rows")


def test_the_media_row_follows_the_most_recently_changed_player(awake):
    rig = awake
    room = rig.manager.rooms[1]
    wait_for_rows(rig, r"media Office Sonos \[ - \] not playing")

    # A second player, already playing: the row switches to it.
    mark = rig.panel.mark()
    room.tiles.insert(4, media_tile(102, "Office Speaker", "PLAYING", "Harvest Moon", "Neil Young"))
    rig.manager.publish_layout(1)
    wait_for_rows(rig, r"media Office Speaker \[Harvest Moon - Neil Young\] playing", since=mark)

    # The first player starts too: the most recent change is shown.
    mark = rig.panel.mark()
    rig.manager.set_tile_state(1, TileKind.MEDIA_PLAYER, 101, state=pb_state("PLAYING"), media_title="Yellow", media_artist="Coldplay")
    wait_for_rows(rig, r"media Office Sonos \[Yellow - Coldplay\] playing", since=mark)

    # It pauses: it stays on the row, though the other is still playing.
    mark = rig.panel.mark()
    rig.manager.set_tile_state(1, TileKind.MEDIA_PLAYER, 101, state=pb_state("PAUSED"))
    wait_for_rows(rig, r"media Office Sonos \[Yellow - Coldplay\] not playing", since=mark)

    # The other pauses later: the most recent change is shown.
    mark = rig.panel.mark()
    rig.manager.set_tile_state(1, TileKind.MEDIA_PLAYER, 102, state=pb_state("PAUSED"))
    wait_for_rows(rig, r"media Office Speaker \[Harvest Moon - Neil Young\] not playing", since=mark)

    # It goes idle: back to the one still paused.
    mark = rig.panel.mark()
    rig.manager.set_tile_state(1, TileKind.MEDIA_PLAYER, 102, state=pb_state("IDLE"))
    wait_for_rows(rig, r"media Office Sonos \[Yellow - Coldplay\] not playing", since=mark)
    assert not rig.nextion.terminal.faults


def pb_state(name):
    from nspm_qemu.proto import entity
    return getattr(entity.NSPanelEntityState.MediaPlayer, name)


def test_play_pause_and_next_send_the_media_player_command(awake):
    rig = awake
    wait_for_rows(rig, r"media Office Sonos \[ - \] not playing")
    settle(rig.nextion)
    mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*MEDIA_PLAY)
    play = command(rig, "media_player_command", mark).media_player_command
    assert (play.media_player_id, play.playback_action) == (101, Cmd.MediaPlayerCommand.PLAY)

    log = rig.panel.mark()
    rig.manager.set_tile_state(1, TileKind.MEDIA_PLAYER, 101, state=pb_state("PLAYING"), media_title="Yellow", media_artist="Coldplay")
    wait_for_rows(rig, r"media Office Sonos \[Yellow - Coldplay\] playing", since=log)
    settle(rig.nextion)
    mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*MEDIA_PLAY)
    pause = command(rig, "media_player_command", mark).media_player_command
    assert (pause.media_player_id, pause.playback_action) == (101, Cmd.MediaPlayerCommand.PAUSE)

    mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*MEDIA_NEXT)
    nxt = command(rig, "media_player_command", mark).media_player_command
    assert (nxt.media_player_id, nxt.playback_action) == (101, Cmd.MediaPlayerCommand.NEXT_TRACK)


def test_tapping_the_media_row_opens_the_players_page_and_sends_nothing(awake):
    rig = awake
    wait_for_rows(rig, r"media Office Sonos")
    settle(rig.nextion)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*MEDIA_ROW)
    rig.panel.wait_for_log(r"MediaPlayerPage: Media player 101 'Office Sonos'", since=log, timeout=30)
    settle(rig.nextion)
    rig.nextion.screenshot("media-detail")
    assert rig.manager.tile_taps(since=mark) == []
    assert not [c for c in rig.manager.commands[mark:] if c.WhichOneof("CommandData") == "media_player_command"]


def test_the_covers_row_shows_open_closed_and_mixed(awake):
    rig = awake
    wait_for_rows(rig, r"covers 2 mixed")  # one closed, one open
    for state, text in (("OPEN", "open"), ("CLOSED", "closed"), ("OPENING", "opening")):
        mark = rig.panel.mark()
        for cover_id in (101, 102):
            rig.manager.set_tile_state(1, TileKind.COVER, cover_id, state=cover_state(state))
        wait_for_rows(rig, r"covers 2 " + text, since=mark)
        settle(rig.nextion)
        rig.nextion.screenshot("covers-" + text)
    assert not rig.nextion.terminal.faults


def cover_state(name):
    from nspm_qemu.proto import entity
    return getattr(entity.NSPanelEntityState.Cover, name)


def test_the_covers_buttons_send_the_room_covers_command(awake):
    rig = awake
    wait_for_rows(rig, r"covers 2 mixed")
    settle(rig.nextion)
    for xy, action in ((COVERS_OPEN, Cmd.CoverCommand.OPEN), (COVERS_STOP, Cmd.CoverCommand.STOP), (COVERS_CLOSE, Cmd.CoverCommand.CLOSE)):
        mark = rig.manager.command_mark()
        rig.nextion.tap_screen(*xy)
        cmd = command(rig, "room_covers_command", mark).room_covers_command
        assert (cmd.room_id, cmd.action) == (1, action)
        # One command per tap, and no per-cover commands from the panel
        time.sleep(0.5)
        assert len([c for c in rig.manager.commands[mark:] if c.WhichOneof("CommandData") == "room_covers_command"]) == 1


def test_the_climate_buttons_step_the_setpoint(awake):
    rig = awake
    wait_for_rows(rig, r"climate Office Heat \[71° > 68°\]")
    settle(rig.nextion)
    mark = rig.manager.command_mark()
    log = rig.panel.mark()
    rig.nextion.tap_screen(*CLIMATE_UP)
    up = command(rig, "thermostat_temperature_command", mark).thermostat_temperature_command
    assert (up.thermostat_id, up.temperature) == (101, 69.0)
    wait_for_rows(rig, r"climate Office Heat \[71° > 69°\]", since=log)  # shown before the state says so

    # The state catches up; then down twice, the second from the first's result.
    log = rig.panel.mark()
    rig.manager.set_tile_state(1, TileKind.THERMOSTAT, 101, set_temperature=69.0)
    settle(rig.nextion)
    mark = rig.manager.command_mark()
    rig.nextion.tap_screen(*CLIMATE_DOWN)
    down = command(rig, "thermostat_temperature_command", mark).thermostat_temperature_command
    assert down.temperature == 68.0
    rig.nextion.tap_screen(*CLIMATE_DOWN)
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        temps = [c.thermostat_temperature_command.temperature for c in rig.manager.commands[mark:] if c.WhichOneof("CommandData") == "thermostat_temperature_command"]
        if len(temps) >= 2:
            break
        time.sleep(0.25)
    assert temps[:2] == [68.0, 67.0]


def test_tapping_the_climate_row_opens_the_thermostat_page_and_sends_nothing(awake):
    rig = awake
    wait_for_rows(rig, r"climate Office Heat")
    settle(rig.nextion)
    mark, log = rig.manager.command_mark(), rig.panel.mark()
    rig.nextion.tap_screen(*CLIMATE_ROW)
    rig.panel.wait_for_log(r"EntityPage: Updating displayed value", since=log, timeout=30)
    settle(rig.nextion)
    rig.nextion.screenshot("thermostat-detail")
    assert rig.manager.tile_taps(since=mark) == []
    assert not [c for c in rig.manager.commands[mark:] if c.WhichOneof("CommandData") == "thermostat_temperature_command"]


def test_a_room_without_these_tiles_has_no_rows(rig):
    from nspm_qemu.fake_manager import light_tile, scene_tile
    rig.manager.rooms[1].tiles = [light_tile(101, "Desk lamp"), scene_tile(101, "Dinner")]
    rig.boot()
    mark = rig.panel.mark()
    rig.nextion.wake()
    wait_for_rows(rig, r"media -.*, covers 0 -, climate -", since=mark, timeout=60)


def test_a_room_with_only_media_covers_and_climate_opens_on_the_overview(rig):
    from nspm_qemu.fake_manager import cover_tile, thermostat_tile
    room = rig.manager.rooms[1]
    room.num_ceiling_lights = room.num_table_lights = 0
    room.tiles = [media_tile(201, "Office Sonos"), cover_tile(301, "Blind"), thermostat_tile(401, "Office Heat")]
    rig.boot()
    mark = rig.panel.mark()
    rig.nextion.wake()
    wait_for_rows(rig, r"media Office Sonos .*, covers 1 .*, climate Office Heat", since=mark, timeout=60)
