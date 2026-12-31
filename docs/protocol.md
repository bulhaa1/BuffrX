# BuffrX engine protocol

This is the public command surface of the engine in this checkout. Its source of
truth is `src/engine/protocol_commands.h`; `test_protocol_sync` checks that the
command names here and the registry agree. Request arguments and response fields
are implemented in `src/engine/commands.cpp`. Update the registry, this reference
and affected clients together when changing the protocol.

## Transport

The Windows engine serves local clients over the named pipe `\\.\pipe\buffrx`.
Each frame is a four-byte little-endian payload length followed by UTF-8 JSON.
The native ImGui interface sends the same requests directly to the protocol handler.
The experimental Linux port adapts the transport; see its branch's implementation.

- Request: `{"id":1,"cmd":"status.get","args":{}}`
- Success: `{"id":1,"ok":true,"data":{}}`
- Failure: `{"id":1,"ok":false,"error":"explanation"}`
- Event: `{"event":"event.name","data":{}}`

Responses echo the request id. Events have no id. Send `hello` to discover the
build's `capabilities`; clients should check this list before using a command. `hello` also carries
`max_audio_tracks`: the audio tracks a file can hold, `6` on Windows and `16` on Linux. Where this file says track
`6` as an upper limit, four app routes or one `place: "own"` app, Linux has `16`, fourteen and eleven.
Engine JSON field names use snake_case. Keep calls off the window thread and obey
the engine lock policy; a lock-free command still has its own synchronization rules.

## Commands

The second column records whether the registry requires the engine lock. This
describes internal dispatch, not a locking responsibility delegated to pipe clients.
Some commands modify config, record media, delete files or access the network; inspect
their handlers and use isolated test state rather than invoking the list blindly.

| Command | Engine lock required |
| --- | --- |
| `hello` | Yes |
| `status.get` | Yes |
| `config.get` | Yes |
| `config.set` | Yes |
| `config.reset` | Yes |
| `sources.displays` | Yes |
| `sources.windows` | Yes |
| `sources.games` | Yes |
| `capture.set` | Yes |
| `buffer.start` | Yes |
| `buffer.stop` | Yes |
| `buffer.save` | Yes |
| `recording.start` | Yes |
| `recording.stop` | Yes |
| `screenshot.take` | Yes |
| `clips.list` | No |
| `recordings.list` | No |
| `clips.rename` | Yes |
| `clips.delete` | Yes |
| `clips.trash` | No |
| `clips.reveal` | No |
| `clips.open` | No |
| `clips.thumbnail` | No |
| `clips.frames` | No |
| `screenshots.list` | No |
| `screenshots.reveal` | No |
| `screenshots.rename` | Yes |
| `screenshots.trash` | No |
| `hotkeys.get` | Yes |
| `hotkeys.set` | Yes |
| `devices.list` | Yes |
| `audio.get` | Yes |
| `audio.set` | Yes |
| `audio.sessions` | No |
| `profiles.list` | Yes |
| `profiles.add` | Yes |
| `profiles.remove` | Yes |
| `profiles.apply` | Yes |
| `profiles.save` | Yes |
| `editor.open` | No |
| `app.open_folder` | Yes |
| `app.open_url` | No |
| `update.check` | No |
| `update.notes` | No |
| `update.install` | No |
| `engine.restart` | Yes |
| `storage.usage` | Yes |
| `sessions.list` | Yes |
| `session.get` | Yes |
| `markers.add` | Yes |
| `markers.remove` | Yes |
| `markers.list` | Yes |
| `clips.export_range` | No |
| `sessions.prune` | Yes |
| `game.state` | Yes |
| `game.choices` | Yes |
| `game.choose` | Yes |
| `game.remembered.set` | Yes |
| `game.window_capture` | Yes |
| `game.exclusions` | Yes |
| `game.hook_off` | Yes |
| `game.hook_crash_clear` | Yes |
| `timeline.get` | No |
| `timeline.pin` | No |
| `timeline.unpin` | No |
| `timeline.save` | No |
| `timeline.erase` | No |
| `timeline.thumbs` | No |
| `timeline.loudness` | No |
| `timeline.poster` | No |
| `timeline.preview` | No |
| `timeline.open` | No |
| `timeline.edit` | No |
| `timeline.edit_source` | No |
| `encoder.properties` | Yes |
| `diagnostics.report` | No |
| `diagnostics.selftest` | No |
| `logs.tail` | No |
| `logs.detail` | No |
| `logs.bundle` | No |
| `encoder.set` | Yes |
| `ui.show` | Yes |
| `ui.share` | Yes |
| `ui.favorite` | Yes |
| `ui.favorites` | No |
| `ui.capture` | No |
| `ui.input` | No |
| `ui.frame_stats` | No |
| `profiles.update` | Yes |
| `clips.copy` | No |
| `clips.copy_image` | No |
| `app.pick_folder` | No |
| `app.pick_file` | No |
| `sounds.import` | No |
| `sounds.clear` | No |
| `sounds.choose` | No |
| `sounds.open` | No |
| `sounds.preview` | No |
| `library.notify` | No |
| `import.scan` | No |
| `import.choose` | No |
| `import.start` | No |
| `import.cancel` | No |
| `import.get` | No |
| `hotkeys.suspend` | Yes |
| `hotkeys.press` | Yes |
| `hotkeys.capture` | Yes |
| `pad.navigate` | Yes |
| `pad.watch` | Yes |
| `share.prepare` | No |
| `share.get` | No |
| `share.copy` | No |
| `share.site` | No |
| `share.discord` | No |
| `share.cancel` | No |
| `share.webhook.get` | No |
| `share.webhook.set` | No |
| `share.webhook.clear` | No |
| `link.share` | No |
| `link.copy` | No |
| `link.stop` | No |
| `link.list` | No |
| `link.open` | No |
| `link.answer` | No |
| `link.cancel` | No |

`clips.trash` and `screenshots.trash` take `{file}`, or `{files: [...]}` to move several and answer `{trashed: [...], failed: N}`. A file that is open in another app is counted in `failed` and stays.

`hotkeys.press` takes `{ "action": "<name>" }`, one of the hotkey actions or `quit`, and runs it as if its key was pressed. `at` (optional) is when, in milliseconds of the system's steady clock: a press that follows the last one sooner than the keyboard's repeat delay is the same key held down, and does nothing. `buffrx --save`, `--quick`, `--screenshot`, `--record`, `--panel`, `--timeline`, `--marker`, `--notification` and `--quit` send it to the running engine.

`engine.restart` queues a clean process restart and returns `{ "accepted": true }` when queued. The connection temporarily closes; clients should reconnect. The replay ring is cleared. Restart is refused while a recording, Timeline write, or save is active, or while another restart is in progress. The worker rechecks safety and refuses if work has started or an editor is connected or launching; a queued request can therefore still be declined with a notification.

Display recovery can independently request a clean successor when the current graphics device cannot serve the selected display. It waits for protected work, saves, recordings and the editor; a Timeline write may end at a session boundary. The ring is cleared and clients reconnect. This recovery remains bounded across successors; choosing a display explicitly starts a new recovery episode.

### Configuration, profiles and dynamic range

`config.get` returns the stored configuration; `config.set` accepts `{patch:{...}}` or a bare object of fields. `config.reset` and `profiles.apply`/`profiles.update` go through the same partial-patch path, so one request is applied as a unit: if any validation, recording guard or engine refusal fails, no field from that request is stored or applied. A change that applied but could not be written to the settings file still answers with the new config: it is written again every ten seconds and once more at exit, and a card says it is not saved. A manual recording refuses changes that rebuild the encoder or switch Performance mode with the existing stop-first error. `config.reset` cannot bypass that guard.

`notifications` is the master switch. With it enabled, `hide_notification_cards` (default `false`) hides transient cards including warnings. Sounds still follow `notification_sound` and `notify_sound_while_recording`. The independent switches `notify_saves`, `notify_game`, `notify_marker` and `notify_session` default to true. Turning off save notices also silences save sounds. A completed session with saves opens directly to its summary. These preferences apply across profiles.

`language` is the interface's language: `"auto"` (the default: the system's own, or English when BuffrX does not have it) or an id from `locales/languages.json`, such as `"pt-BR"`. Everything on the pipe stays English: errors, notices and names. A client translates what it shows (`locales/README.md`).

`notification_seconds` sets card lifetime in seconds (1–30, default 5). Expanding or reviewing a card pauses expiry. The `expand_notification` action in `hotkeys.set` uses `hotkey_expand` (Alt+C) or `hotkey_expand_pad` (`Pad:LB+VIEW`). Config version 16 moves the old Alt+6 default to Alt+C when free; config version 17 moves the shipped pad defaults to non-gaming `VIEW`-prefixed chords (`Pad:RB+VIEW` save, `Pad:LB+VIEW` expand notification, `Pad:VIEW+RS` screenshot, `Pad:VIEW+MENU` record, `Pad:Y+VIEW` panel, `Pad:X+VIEW` timeline, `Pad:VIEW+LS` marker) when still on the old defaults or unbound and conflict-free. Custom and cleared shortcuts remain unchanged. A keyboard chord already assigned to another action is rejected. Alt+X remains the default for `toggle_ui`.

`hotkeys.set` accepts an action and a chord. Set `input` to `"controller"` for its controller binding. An empty chord clears only that input. Changes through `hotkeys.set`, `config.set` and `config.reset` apply without restarting BuffrX. A single `config.set` patch can swap shortcuts between actions. While the recorder holds `hotkeys.suspend`, Windows shortcuts stay paused. Resuming registers the latest bindings. After registration, `hotkeys.get` reports unavailable shortcuts in `problems` and controller conflicts in `pad_problems`. BuffrX retries keys held by another application.

`clips.trash` and `screenshots.trash` accept either `{file}` (one library path) or `{files:[...]}` (batch move to Recycle Bin in one shell operation, returning `{trashed:[...], failed:N}`).

Profiles in `profiles.json` carry `{name?, patch}`: up to four named slots. `profiles.add` accepts optional `{name, patch}` (defaulting `patch` to the current config); `profiles.update` accepts `{index, name?, patch?}`.

`game_layer` is a boolean configuration field, default `false` (Linux only): installs or removes the game layer's Vulkan manifest, OpenGL preload and `buffrx-game` launcher under the user's data and bin folders.

`sound_set`, `sound_event_set`, `sound_custom` and `sound_volume` choose notification sounds. `sound_set` is one of `wood` (default), `air`, `air_classic`, `glass`, `pulse` or `tick`, or `custom`: the person's own mix, which the next two fields hold; an unknown or empty value reads as `wood`. `sound_volume` is a percentage from 0 (silent) to 200, 100 by default. `sound_event_set` is an object mapping a sound event key to a set id; entries with an unknown event key or a set id that is not one of the six sets exactly are dropped on read. `sound_custom` is an object mapping a sound event key (`saved`, `quick`, `shot`, `started`, `stopped`, `alert`) to a file name in `<data root>\sounds\`; entries with an unknown key or a file name that is not a plain `.wav` leaf (empty, over 120 bytes, containing a path separator, `..`, or a forbidden character) are dropped on read. With a built-in `sound_set` a notice plays that set and the mix is kept unused. With `custom` it plays the event's file when set, then its pick, then `wood`. A version 15 file with picks or files becomes `custom` with every empty pick filled from its old set. All are machine-wide and are never carried by game profiles; `config.reset` returns them to the defaults.

`sounds.open {path}` decodes a file (at most 64 MiB, its first 10 minutes) and returns `{seconds, envelope}`, the envelope as 120 floats. `sounds.import {event, path, start?, seconds?}` decodes one audio file (at most 64 MiB; WAV, MP3, OGG, OPUS, FLAC, M4A or AAC), takes the piece from `start` with a length of `seconds` (0.2 to 3) or the start of the file without them, trims leading silence, cuts to 3 s with fades, normalises to the built-in loudness, stores it as `<event>-<stem>-<6 hex>.wav` in `<data root>\sounds\`, sets `sound_custom[event]`, switches `sound_set` to `custom` (a first mix starts as the set in use) and returns the full config JSON. `sounds.choose {event, set}` puts a built-in set's sound on one event of the mix in the same way, in place of its file. `sounds.clear {event}` removes the event's custom file and returns the full config JSON. All reject an unknown event with `Unknown sound event.`. `sounds.preview {event, set?, play?, volume?, path?, start?, seconds?}` plays the piece of `path` when given, else the set's synthesized sound for `event` when `set` is a known set id, otherwise what a notice would play (`set: "custom"` asks for the mix), regardless of notification switches. `play` defaults to true; when false it plays nothing and only measures the sound. `volume` (0 to 200) stands in for `sound_volume`. It returns `{seconds, envelope}`: `seconds` from the played WAV's data size and format, and `envelope` as 32 floats in 0..1 giving the WAV's peak shape across equal spans, normalised to its loudest peak (all zeros for silence).

`app.pick_file {title, start, kind?}` opens the system picker; `kind` is `program` (default, `*.exe`) or `sound` (WAV, MP3, OGG, OPUS, FLAC, M4A or AAC), and returns `{path}` (`""` when cancelled).

`import.scan` looks for other clip apps' videos in the background and returns the state at once; `import.changed` carries each new state: `{state, scan, apps, total, done, total_bytes, done_bytes, room, file, file_progress, added, already, busy, failed, games, problems, left, error?}`, with `state` one of `idle`, `scanning`, `ready`, `importing` or `done`. `scan` numbers the search, `games` is what came in as `{name, videos}`, `problems` the videos that did not as `{name, reason}` (at most 100), and `left` how many a retry would take. Each app is `{id, name, also, chosen, folders, groups}` (`also` names other apps that save to the same folder) and each group (one game) `{key, name, videos, bytes, space, already}`, where `videos` counts the new ones and `space` is what they take on the clips drive (0 for the ones that are linked). `import.choose {app}` opens the engine's own folder picker for that app, or for a row of its own with `folder`; a client cannot name a folder. `import.start {scan, groups}` takes the games with those keys; keys from an older `scan` are refused. `import.start {retry: true}` takes what the last import left behind. Originals are never changed: a file on the clips drive gets a second name (a hard link), one on another drive a copy, and FLV and TS are put into an MP4 without encoding again.

`dynamic_range` is the requested output range: one exact string, `"sdr"`, `"auto"` or `"hdr"`. Missing in an older file means `"sdr"`. A persisted unknown or wrong-typed value reads as `"sdr"`, but a live `config.set`, `profiles.apply` or `profiles.update` with any other string, or with a non-string value (number, boolean, null, object or array), is rejected before any stored configuration or profile changes. Error text: `dynamic_range must be one of sdr, auto or hdr.` Profiles carry `dynamic_range`; an older profile without it keeps the current choice. Changing it requests a full video pipeline replan rather than an encoder hot swap. While a manual recording runs the recording guard refuses it; while the buffer or Timeline is live the change is applied like any other video replan (a resolution change works the same way): the replay buffer restarts, so footage from before the change is not kept, and the Timeline ends its session and starts a new one in the new range, so no session mixes color ranges. When `"hdr"` cannot be honoured at start-up or wake (for example the codec is H.264, or the GPU has no 10-bit HEVC/AV1 encoder), the engine records in SDR as a layer, logs `HDR is unavailable: <reason>. Recording in SDR.`, and leaves the stored `dynamic_range` as `"hdr"`; an explicit `config.set` of `dynamic_range` tries HDR again. `profiles.update` checks the known recording guard before writing and restores the profile file if the active-profile apply is refused; if that restoration write fails, the error reports the restoration failure instead of claiming a clean rollback. `profiles.apply` leaves the active profile and config unchanged on refusal. `status.hdr` reports what is really recorded: `effective` is `"hdr"` only when the canvas and the encoder were both verified as 10-bit PQ, and `reason` says why it is SDR otherwise. `"auto"` records HDR when Windows HDR is on for the monitor being captured and SDR otherwise; a change restarts the buffer like any video replan. Explicit `"hdr"` also follows the captured screen: while Windows HDR is off on that screen it records SDR with state `"deferred"` and that reason, and switches to HDR when Windows HDR is turned on; an unreadable screen reading keeps trying HDR.

`status.get` carries `hdr`, the engine's real output range (an older engine has no `hdr` object):

- `requested`: the configured `dynamic_range`: `"sdr"`, `"auto"` or `"hdr"`.
- `effective`: `"hdr"` only when the canvas and encoder were both verified 10-bit PQ, otherwise `"sdr"`.
- `state`: HDR policy state: `"allowed"`, `"deferred"` or `"refused"`.
- `reason`: why HDR was deferred or refused, or empty.
- `pending`: true while `"auto"` has no reading of the captured screen yet and records SDR; false otherwise.
- `display_supported`: whether any connected display supports Windows advanced colour (HDR); true when unknown. False hides the Dynamic range choices.
- `source`: Windows HDR reading of the captured screen: `"unknown"`, `"sdr"` or `"hdr"`.
- `codec`: actual codec of the active encoder, or empty before one starts.
- `encoder`: active encoder id, or empty before one starts.
- `profile`: active encoder profile, or empty before one starts.
- `pixel_format`: actual video pixel format (`"p010"` for HDR), or `"unknown"`.
- `colorspace`: actual video colorspace (`"rec709"`, `"rec2100_pq"`, ...), or `"unknown"`.
- `range`: actual video range (`"partial"` or `"full"`), or `"unknown"`.

### Encoder fallback and updates

`status.encoder_control.fallback` is the rung of the encoder fallback in use: `0` is the encoder that was asked for, `1` its system-memory variant, `2` H.264 on the same card, `3` the processor. `config.set` with `encoder_speed_step: 0` forgets the rung and tries the chosen encoder again at once.

The encoder report's `hardware.h264_locked` is present only while the recorded picture is wider than a hardware H.264 encoder can take; its text is the reason to show. The saved codec is not changed.

`update.check {force: true}` also wakes a download that is waiting for its next try. It never starts a second download.

### Audio routes, sessions and devices

Manual application routes obey one target rule: `audiodg.exe` (exact executable basename, case-insensitive), known virtual mixers (Voicemeeter, SteelSeries Sonar, Wave Link, MIXLINE, NVIDIA Broadcast, FxSound and their versioned names) and BuffrX's own playback processes are never captured as apps. The same rule is used by automatic grouping, manual routing, the manual app pickers, `audio.sessions`, status and worker creation.

- `audio.sessions` omits blocked process targets before the UI sees them, and the native manual app pickers filter their candidate programs with the same rule. `sources.windows` keeps its full window list because it also feeds video-capture target selection. `devices.list` never applies this process rule to output device names or IDs: a virtual output such as a Sonar Media endpoint, or an endpoint whose display label resembles `audiodg.exe`, remains selectable. `devices.list {refresh?:true}` invalidates the engine's audio-device cache before listing outputs and inputs. It also returns `default_output_id` and `default_input_id`, the endpoint IDs Windows has as the default now, so a client can name what "Default" is.
- `audio.set`/`config.set` refuse a newly added blocked app identity without changing the configuration. In legacy mode (`mixer_enabled: false`) saved blocked routes stay in the configuration and in `status.audio.slots` at their existing slot number and track so they can be seen, adjusted or removed; replacing or removing one, editing its volume or mute, and unrelated config edits are allowed. In universal mode they stay in `audio_sources` disabled with `legacy_blocked: true` (and in `source_states` with `state: "off"`), omitted from `status.audio.slots`, the connected count and the health facts. Output-device capture remains strictly opt-in: no request here changes the configured capture mode or turns on endpoint capture.
- `status.audio.slots` has two shapes selected by `mixer_enabled`. Every slot keeps its existing fields (`game`, `covered`, `track`, `exe`, `title`, `volume`, `muted`, `state`, `allocated`) and adds `inactive` (boolean) and `inactive_reason` (string, empty for an active route). In legacy mode it describes the effective legacy `audio_apps` selection: `track` is `3 + i`, `state` is one of `inactive`, `off`, `covered`, `failed`, `connected`, `waiting`, and a blocked saved route has `inactive: true`, a reason naming the Windows audio component or virtual mixer and the output-device alternative, and `state: "inactive"`; it is omitted from the connected count and health facts, so it cannot cause an `all_unavailable` failure or hide a missing-game warning. Legacy `status.audio.recorded` is false in desktop mode and while Performance mode's own mix runs. In universal mode `slots` lists only the effective enabled manual `app`/`game` sources in `audio_sources` order, each matched by its stable `id` to the host's `source_states` entry: `track` is that entry's actual track (track 0 is valid for mix-only or shared output; tracks 2–6 are isolated), and the state reflects the machine state (`connected` for `recording`/`ready`/`muted`, `failed` for `failed`, `waiting` for `waiting` or missing, `inactive` for `off`/`inactive` or a blocked target), never matched warning text. Universal `status.audio.recorded` stays true even when Auto coexists with manual routes and under Performance mode, because the universal selection continues to record. Eligible apps still report their real connected and failed states.

#### Universal audio source mixer

`config.get`, `audio.get` and `audio.set` carry `mixer_enabled` (boolean) and `audio_sources` (array). When `mixer_enabled` is false, the legacy `audio_capture_mode`, `audio_apps` and automatic capture preferences remain in force and the saved `audio_sources` list is kept intact. When `mixer_enabled` is true, the enabled `audio_sources` select what records: manual device, app and game routes can run alongside an enabled `auto` source, whose automatic lanes continue to follow the Windows audio session watcher. The legacy audio fields and hotkeys stay available as the fallback. First-run configurations and version-14 migration enable the mixer with only the sources the old configuration actually captured enabled; previously saved app routes stay in the list disabled.

Each `audio_sources` item is an object:

- `id` (string): stable source identifier used by `status.audio.source_states`.
- `kind` (string): `"output"`, `"input"`, `"app"`, `"game"` or `"auto"`.
- `device_id` (string): exact endpoint ID for an output or input device source.
- `exe` and `window` (strings): program and window identity for an app or game source.
- `name` (string): display name.
- `enabled` (boolean, default `true`) and `muted` (boolean, default `false`).
- `volume` (number, default `1`).
- `threshold_db` (integer, default `-60`): threshold in dB; `-60` turns it off.
- `track` (integer, default `-1`): `-1` automatic, `0` mix only, or an explicit track `2` through `6` (`max_audio_tracks`).
- `device_track` (integer, default `0`): group mixer input and named output devices can use their shared track (`0`) or take track `4`, `5` or `6` (up to `max_audio_tracks`). This is independent of the legacy `track` field. Each slot has one device assignment at most.
- gain_db (integer -12..20, default 0, input sources only): the microphone boost in dB, applied before the volume. Omitted when 0. The first input's value is also mic_gain_db.
- mono (boolean, default false, input sources only): plays a one-sided microphone on both channels. Omitted when false. The first input's value is also mic_mono.
- `legacy_blocked` (boolean, optional): `true` only on a saved blocked legacy program route that stays disabled; it must already exist in the saved configuration with the same `id`, `kind` and normalized executable. A patch may keep, edit or remove such an inert entry but cannot add a blocked target or retarget an existing entry by supplying this flag.

The selection has at most 12 device sources (`output` and `input` together), at most four active (enabled) `app`/`game` routes and at most one `auto` source. Live patches also require unique ids, one source per device and direction, one entry per routed program, a safe process target, and finite control values; a `legacy_blocked` entry must match a saved disabled blocked route as above. Disabled sources and inactive app routes stay in the list instead of being silently dropped: the plan leaves an unfitted route inactive and reports the reason as a warning. Explicit tracks `2`–`6` are reserved first, active automatic lanes keep fixed bus tracks `3`–`6`, and compatible automatic sources of the same kind (devices together, app/game/auto isolated routes together) may share a track when no free track remains, with a grouped warning; an isolated route never shares a device track. An explicit track already occupied by another route leaves the later route inactive with a warning. Overlapping selections (a duplicated endpoint, a route covered by another source, or an incompatible track conflict) report an informational warning on the affected source. When any output device is enabled, app, game and automatic routes are isolated-only: they keep their own stems and are excluded from the track 1 mix (the mix assumes the output endpoint already carries that sound; it does not claim every program is audible on that endpoint, and a program routed elsewhere is not covered). A mix-only app or game route (`track: 0`) is left inactive with a warning while an output device is enabled. Warnings are informational: they never hide a `failed` state or override an active route's machine state. `config.set` and `audio.set` validate `audio_sources` before mutating configuration, including a nested `audio.audio_sources` field; an invalid array rejects the whole request without storing any field from it.

`status.audio.source_states` (and `audio.get`'s `source_states`) is an array with one object per selected source. Every object has exactly these keys: `id` (string), `level_db` (number, live level in dB), `state` (string: `off`, `muted`, `failed`, `waiting`, `recording` or `ready`), `warning` (string, empty when there is none; carries overlap, shared-track or inactive-route reasons), `problem` (string, empty when there is none; only the faults the person must act on, such as a missing or duplicate device or a failed capture, each also present in `warning`) and `track` (integer, the isolated track `2`–`6`, or `0` for mix-only/shared output; track 0 is a valid actual track). Disabled and inactive (`off`/`inactive`) routes do not count as connected capture or raise a missing-app failure; inactive routes are identified by machine state, not by warning text. A real `failed` route stays failed even when an informational warning is present, and a muted output (`state: "muted"`) is not proof that it carries game or application sound: only a live unmuted output (`recording` or `ready`) covers the whole mix for health facts. Automatic lanes and manual app/game sources are both reflected in the connected count and audio health facts while the Auto source is enabled. Performance mode preserves the enabled universal source selection, its capture mode and its audio track count; it never widens an isolated selection to a broader capture.

**Group layout (config version 15).** A source of kind `desktop` (one at most, it cannot be removed) is the Desktop group: every program with a Windows audio session is captured once, by process tree, on fixed tracks. Track 1 is the mix, track 2 the microphones, track 3 the Desktop group, track 4 the running game (moved out automatically), track 5 the one program the person moved out, and track 6 a hidden backup copy (a process loopback of everything except one process tree, plus the microphones; that tree is BuffrX's own, or the excluded program's when exactly one excluded program is running as a tree of its own, and BuffrX's own sound then mutes the copy). Version-15 migration turns the old default `output` source, `game` and `auto` sources into the one `desktop` source and keeps every `input`; on Windows before 10 2004 the group falls back to the default output's capture. Each `audio_app_prefs` entry (keyed by lower-case executable, or `windows-sounds`) may carry `place` (`"own"` for track 5, `"desktop"` to keep a game in the group, empty for the default), `pinned` (listed while closed) and `excluded` (never recorded). A patch that leaves two programs with `place: "own"` is rejected with an error naming the one to move back. On Linux up to eleven programs can be `own`: in the order of their keys they take track 5 (unless a device holds it), then tracks 7 to 16, and only the tracks in use are built. `status.audio.auto` then has `group: true`; each lane's `apps[]` adds `key`, `capturable` (false when the program cannot have a track of its own), `note` (why, empty otherwise) and `game` (the running game); `removed` lists the excluded programs with an audio session (`key`, `exe`, `name`, `state`); and `spare` is `{state: "ready"|"waiting"|"failed", error}`. In `source_states` the `desktop` source is available while the app pipeline is on (`ready`, or `recording` while capturing), even with no program playing; it is `failed` only when no lane is connected and one failed. Its `level_db` is silence: the interface reads the programs' session peaks from `audio.sessions`.

At save the engine decides from the sound it heard but recorded nowhere. When nothing was missed, track 6 is dropped and the clip has five audio tracks. When something was missed and nothing forbids it, the backup copy becomes track 1 and track 6 is dropped. When something was forbidden elsewhere in a replay save or manual recording, the copy stands in only for the moments something was missed, never over a forbidden one; a Timeline save judges each 5 s chunk. A program whose capture is ready but silent while it is heard for a second or more counts as missed. These forbid it: a removed or muted program was heard, an audio router was heard, BuffrX's own player was heard, or the backup copy was down for part of the span. In that case the engine sends the notice "Some sound wasn't recorded" with the program names. The clip's `.buffrx-audio.json` then describes track 1 as role `mix` with sources `[..., "spare"]`. A layout whose mix holds `spare` is still complete, and the editor plays it as recorded until a level changes. Manual recordings are remuxed the same way after they stop. Timeline chunk sidecars carry `leaks` (`kind`, `name`, `start_ms`, `end_ms`, in milliseconds from the start of the file), and a Timeline save decides per range from them. The backup copy of a Timeline chunk, or of a manual recording whose remux failed, is overwritten with silence when a removed or muted program was heard during it; after a crash, the backup copy of a recovered chunk is always silenced.

Migration keeps named output endpoints as device sources with their saved volume, mute and enabled state. Only an enabled Auto source or the enabled Windows default output activates the Desktop group during migration.

An enabled device with a dedicated track feeds track 1 and its selected track. A device on track 4 or 5 sends the displaced app through Desktop according to Desktop's settings. The app's saved placement returns when the device releases the slot. Using track 6 disables the backup copy and retains track 6 in saved files. Disabling a device releases its slot until it is enabled again. These changes are blocked during a manual recording.

### Game hook and capture method

For RGB10A2 game textures, the OBS hook supplies the pixel format without the game's transfer function.
BuffrX assumes Rec. 2100 PQ when Windows HDR is active on the game's display and sRGB when it is off.
A missing display reading keeps the live interpretation. A new hook defaults to sRGB until a reading arrives.
This applies before conversion to the requested recording range, including SDR. It does not change 8-bit or
linear scRGB textures. For a game that uses 10-bit SDR on an HDR display, use window capture or add the game
to Never inject so Windows handles the game's colour space.

`config.get` returns `game_inclusions` and `config.set` can replace it with an array of executable names. An empty array clears it. Games only accepts a visible window belonging to a listed executable even if it is windowed. Names are matched exactly without case or an `.exe` suffix. Built-in and user exclusions still take precedence. The automatic game-and-display mode still uses its fullscreen detection rules.

`game.choices` lists visible windows that Games only can accept while the buffer is waiting. `game.choose {window_id}` revalidates the selected window, remembers its executable and label, and starts the buffer on that target. `game.window_capture` switches an eligible game that is waiting for hook frames to window capture for the current capture session.

BuffrX remembers a game after it holds the foreground through the detection settle time, whether or not the buffer is running. `game.remembered.set {exe, forget?}` adds one executable to the remembered list and returns the updated configuration. With `forget: true`, it removes that executable and prevents automatic re-adding. Adding the executable by name or choosing it in the game picker clears that preference.

`game.hook_off {games:[exe,...]}` writes the per-game "never inject" list (`config.hook_off_games`). A listed game is
still detected as a game, but starts on window capture and the `game_capture` source is never created for it. It is
not an exclusion: it does not stop game detection. The preselected anti-cheat games (`builtin_hook_off` in
`game_watch.cpp`) are hooked like any other game, except the one marked blocked (VALORANT): its names in
`config.hook_allowed_games` (writable through `config.set`) allow it. Blocking another one adds its names to
`hook_off_games`, which always wins. Exclusive fullscreen is a runtime fact tracked with the source, not
a UI flag: an allowed exclusive game hooks as OBS does, but when a real block (opt-out, bad files, elevation, crash
policy or a hook miss) leaves no fallback that can really capture it, no hook source is built and the UI tells the
person to set Borderless Windowed. With no game chosen, a broad any-fullscreen source is refused when an opt-out list
exists, because libobs would pick the game itself and could select an opted-out game behind those decisions.

A pinned `window` source stays selected if its window is missing at startup or closes. Capture can resume
on the selected executable's window when it returns. The configured display source is used only when the
capture mode calls for it. A malformed saved window ID or one that resolves to BuffrX itself is rejected.

`status.get` includes `capture.recovery` with `generation`, `target_revision`, `requested_method`,
`attempted_method`, `current_ready`, `cursor_enabled`, `retries`, `pending`, `exhausted`, and `message`. For display
methods, 0 means an Auto request, 1 DXGI, and 2 WGC; an attempted value of 0 does not identify the
backend Auto resolved to. `cursor_enabled` is cached from the installed source's OBS settings. `current_ready`
checks the current source's dimensions; it is not a pixel-content or continuous-frame guarantee. The existing
`capture_ready` field remains available for older clients and may include a source retiring during a swap.

An unavailable display/window source gets at most two source-only recovery attempts after a five-second grace.
Auto display recovery tries supported WGC, then reachable DXGI (or one more WGC recreation when DXGI cannot
reach the target). Explicit methods stay explicit. Window recovery stays on the same configured window;
hidden, minimized or missing targets wait without consuming attempts. The retry budget survives source
recreation, rearms after thirty seconds of stable readiness, and resets on a changed target/method/topology
or a deliberate retry. Stopped, idle, locked, sleeping and driver-backoff states suppress recovery. No pixel
sampling, content classification or new polling thread is involved. A necessary device-process restart is
separate, bounded, and waits for the existing recording/save safeguards.

`status.get` carries the method actually delivering the picture, not the mode that was asked for:

- `stats.capture_method`: `hook`, `window` or `display` from the source really delivering; `pending` when a live source
  has no frame yet; `none` when no source is held. During a swap the old source's method is reported until the new one
  delivers. `window` also while the standing window (`stats.backdrop`) carries a game the hook has no frame for.
  `stats.capture_ready` is true only when some source delivers.
- `stats.fallback_reason`: empty when the hook is in use; otherwise why it is not (unverified or missing hook files,
  a game opted out with `game.hook_off`, an earlier hook that delivered no frame, or the Borderless Windowed notice).
- `stats.hook_state`: one explicit state for the hook path: `idle`, `injecting`, `hooked`, `no_frame`,
  `window_fallback`, `display_fallback`, `disabled_by_user`, `disabled_by_crash`, `blocked_by_signature` or
  `blocked_other` (needs administrator, a hook miss with no working fallback, a broad target with opt-outs, or an
  exclusive game left with no fallback). It is `idle` whenever the target is not a game. `window_fallback` is also the state
  while a standby's standing window delivers (below).
- `stats.backdrop`: the standing window, a window capture of the same game made under the game source (gap-free fallback).
  `shown` while the game has no frame, and for three seconds after it delivers again; `hidden` while the game delivers;
  `none` when there is none (no game chosen, an exclusive-fullscreen game, or window capture without WGC).
- `stats.hook_standby`: `off` outside standby. After 20 s without a hook frame, a delivering standing window keeps
  the picture and the game source stays `paused` for that game session. BuffrX keeps the replay output running through
  the handoff. While capturing the same game, source rebuilds start directly on its window.
  `game.hook_miss.active` is true during standby.
- `game.hook_miss`: `{exe, anticheat, exclusive, reason, active}`. `anticheat` is only a hint from file and folder names
  beside the game; it never claims what an anti-cheat did. `active` is true after a hook miss, which is when the native
  card offers "Never inject this game".
- `game.hook_off_games`: the current list.
- `game.hook_crashed`: exe names the crash breaker remembered (R2). It is engine-owned memory in `hook_memory.json`,
  not a setting: a listed game starts on window capture until someone uses the Undo. It has no expiry.
- `game.hook_skipped`: exe names the hook is skipped for after two failed attempts. It lasts seven days, or until
  "Try again" (`game.hook_crash_clear`) or a BuffrX update.

`game.state` replies `{observed, auto_game_capture, capturing_game, active_game, exclusions}`. `observed` is `{exe, title, fullscreen, exclusive}` for the foreground window as last sampled: at most once a second while the buffer is off, and on every tick while it runs. Like `exe` and `title`, its values stay while no foreground window can be read. `fullscreen` is true for a window that fills its monitor; for the foreground window that fills a display mode smaller than its monitor; for one that covers at least half its monitor under Direct3D full screen; and for a plain window of at least 640x480 at its monitor's origin (within 2 px) under Direct3D full screen or in a changed display mode. A maximised window with its caption is never fullscreen. `exclusive` is true only for a fullscreen foreground window: under Direct3D full screen, or, when the window does not fill its monitor, in a changed display mode.

`timeline.get` also replies `chunks_revision`. Sent back as `have_revision`, an unchanged list is left out and
`chunks_unchanged: true` is replied instead of `chunks`.

`game.hook_crash_clear {exe:"game.exe"}` is that Undo, and the "Try again" of a skipped game. It removes that game's
remembered crash or failed attempts from `hook_memory.json`, lets
the next capture of that game be watched again and replies `{"cleared":true}`, or `{"cleared":false}` when the name
was not remembered. An empty or missing `exe` is an error. No other crash is touched.

`--hook-report [exe]` prints one redacted JSON document: the hook DLLs (shared, staged and module copies), the helper
and offset EXEs, and the Vulkan JSON manifests, each with its role, version, SHA-256, certificate thumbprint, publisher,
signature and verdict; one `active` row naming the bytes win-capture would really inject after OBS replaces an older
shared copy; Vulkan layer registration; engine elevation; the installed OBS Studio version; the GPU adapters; and, for
an optional exe, the anti-cheat hint beside it. A manifest is not a signed PE: its `signature` is `n/a` and `parsed`
reports the JSON separately. Publisher and thumbprint come from WinTrust's verified primary signer, not from an
arbitrary embedded certificate. Paths and the machine name are redacted case-insensitively in both slash spellings and
JSON escapes, so the document stays valid JSON. It does not start libobs, write files or use the network. A missing
shared hook on a clean PC is normal: OBS writes its own copy from the staged file; this validator never writes there.

### Logs

- `diagnostics.selftest {copy}`: runs `buffrx-engine --compat-selftest` as a separate process. It encodes 10 s of a
  test picture at the configured or display size with each video encoder, decodes it back, tests the CUDA, D3D11VA and
  software decoders per codec, makes a preview copy, and writes `BuffrX self-test report.json` in the data folder.
  `copy` puts that file on the clipboard. Replies `{file, passed, verdict, copied?}`; `verdict` is one line for a person.
  While it runs, the event `diagnostics.progress {percent}` (0 to 99) follows the steps. A desktop card says when it ends.
  Nothing is sent and the report holds no paths.
- `logs.tail {level, since, lines}`: the engine log's lines at `level` and above (`debug` to `error`, default `note`) from
  `since` on (a prefix of a log time, `"2026-11-15 18:00"`), the last `lines` of them (default 200, at most 2000), from the log
  of `area` (`engine` default, `timeline`, `media`, `share` or `ui`). Replies
  `{text, run, detail_seconds_left}`. Private prefixes are already replaced.
- `logs.detail {minutes}`: info lines also go to the log file for that long (at most 720), then it turns itself off. `0` ends it.
- `logs.bundle {copy}`: one text file in the data folder (`BuffrX debug bundle.txt`) with the machine (processor, memory,
  free space, screens, sound device formats), the live state and settings without game, window or program names, the last
  self-test, the compatibility report, three days of warnings and errors and the log tails; `copy` puts it on the clipboard.
  Replies `{file, bytes, copied?}`. Nothing is sent.

### Media export

`dynamic_range`: `"keep"` (default) or `"sdr"`. With an HDR source, `keep` writes a 10-bit HEVC/AV1 file with the source's HDR tags and metadata; it becomes a tone-mapped SDR file when `sdr` is asked, when a colour grade is applied, when SDR and HDR parts are joined, when H.264 is forced, or when no 10-bit encoder opens. SDR sources are unaffected. Shrink for Discord always asks `sdr`.

An editor export is a JSON job passed to `--media-export <job.json>` (and the same fields inside each `inputs[]` entry of a sequence join). Alongside crop, grade, speed and segments, `volumes` is an array indexed by zero-based audio track: `1` leaves a track unchanged, `0` silences it, missing entries are `1`, and `mix_only` ignores volume edits. Editor solo/listen-alone is preview-only and is never written into an export job or output file.

## Working with the protocol

Use `tools/engine-ask.ps1` for a single request on Windows. Test new behavior with
the native regression harness and the affected UI/client. A successful logic test
does not prove capture, device or driver behavior; use the platform's development
guide for the relevant full-app checks.
