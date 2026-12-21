# Flags reference

The recorder reads its configuration from three places, in this order:

1. **Command-line flags** in `ExecStart` (or `ONVIF_RECORDER_FLAGS` in
   `/etc/default/onvif-recorder` / `/etc/default/onvif-recorder.local`).
2. **Config file overrides** at `/etc/onvif-recorder/config.json`.
   Non-empty values here override the command-line flag.  This is what
   the [admin UI](https://_router_/onvif/admin/) writes when you click
   **Save & restart**.
3. Built-in defaults if neither of the above is set.

`--rollback` is the only flag that is *never* overridden by the config
file (it is a one-shot CLI action; the config UI doesn't expose it).

To set a flag from the shell instead of the admin UI, the recommended
path on a packaged install is to edit `/etc/default/onvif-recorder.local`
(it is not a conffile so dpkg can never clobber it across upgrades):

```bash
echo 'ONVIF_RECORDER_FLAGS="--verbose --detect_override"' \
    > /etc/default/onvif-recorder.local
systemctl restart onvif-recorder
```

## Detection object types

The recorder maps ONVIF camera events to four UniFi Protect smart-detection types:

| Type | How it is produced |
|------|--------------------|
| `person` | FieldDetector "Human", HumanShapeDetect, Reolink PeopleDetect, or any generic motion event when `--default_object_type=person` (the factory default) |
| `vehicle` | FieldDetector "Vehicle", VehicleDetect, Reolink VehicleDetect, or generic motion when `--default_object_type=vehicle` |
| `animal` | Generic motion when `--default_object_type=animal`, or any camera whose events are overridden via `--camera_object_types` |
| `package` | Generic motion when `--default_object_type=package`, or any camera whose events are overridden via `--camera_object_types` |

**Generic motion events** (CellMotionDetector, VideoSource/MotionAlarm) carry no
object class. By default the recorder uses `--default_object_type` for these.
When NanoDet-M is enabled (the default), the detected COCO class overrides the
default type — so a snapshot containing a car is stored as `vehicle` even though
the camera reported only "motion". Line crossings and field (intrusion) rules
that arrive without a class are treated the same way. Per-camera
`--camera_object_types` overrides always take priority over NanoDet-M.

**`--default_object_type=motion`** records no smart detection for generic motion
that NanoDet-M cannot classify, and leaves it to Protect's own motion events.
It is the same as `--drop_unclassified_motion=true`: motion NanoDet-M classifies
is still recorded with its class, and camera AI events, line crossings and
per-camera overrides are unaffected. A line crossing or field rule that carries
no class is still recorded, with NanoDet-M's class or as `person`. Protect 7.1 and later creates motion events for
third-party cameras itself while motion detection is on for the camera in
Protect; with it off, or on older Protect, this setting leaves unclassified
motion from those cameras unrecorded.

AI-specific events (Human/Vehicle detections from FieldDetector, HumanShapeDetect,
etc.) are never affected by `--default_object_type` or NanoDet-M class inference.

**Per-camera overrides** (`--camera_object_types`) replace the detection type for
every event from the named camera, including AI events. This is useful for
wildlife cameras or entrance monitors where you always want a specific type
regardless of what the camera reports. Because an override applies to every
event, `motion` is not a valid override.

Types are matched ignoring case. An unknown type is logged as a warning at
start-up and recorded as `person`; the admin page refuses to save one.

| Flag | Default | Description |
|------|---------|-------------|
| `--default_object_type` | `person` | Object type written for generic motion events that carry no object class. Valid values: `person` (or `human`), `vehicle`, `animal`, `package`, `motion` (no smart detection for motion NanoDet-M cannot classify; see above). |
| `--camera_object_types` | _(disabled)_ | Comma-separated `ip=type` overrides applied to all events from each named camera, e.g. `192.168.1.108=animal,192.168.1.109=package`. Valid types: `person` (or `human`), `vehicle`, `animal`, `package`. |

**Example — wildlife camera on `.108` and package camera on `.109`:**
```bash
ExecStart=/usr/bin/onvif-recorder \
  --camera_object_types=192.168.1.108=animal,192.168.1.109=package
```

**Disabling classes.** `--disabled_object_types` drops every detection of the
listed types, after camera classification, per-camera overrides and NanoDet-M
have settled the type. `--camera_disabled_object_types` replaces the global
list for one camera; separate its types with `|` (quote the value in a shell),
and use `ip=` with nothing after it to re-enable every type on that camera.
Disabling the type that `--default_object_type` or `--camera_object_types`
assigns mutes generic motion from those cameras. Both settings are also
editable from the admin page.

| Flag | Default | Description |
|------|---------|-------------|
| `--disabled_object_types` | _(empty)_ | Comma-separated types never recorded, e.g. `package` or `package,animal`. |
| `--camera_disabled_object_types` | _(empty)_ | Per-camera `ip=types` pairs, types separated by `\|`, e.g. `192.168.1.108=package\|animal`. Replaces the global list for that camera. |

```bash
ExecStart=/usr/bin/onvif-recorder \
  --disabled_object_types=package \
  '--camera_disabled_object_types=192.168.1.108=package|animal'
```

---

## Security alarms

The recorder integrates with the UniFi Protect automation system so that ONVIF
camera detections can trigger automations (sound, push notification, webhook,
unlock door, light, PTZ preset) configured in **Protect → Alarms**.

**How it works:**

1. At startup the recorder live-patches the Protect UI so third-party cameras
   appear in the alarm creation scope picker.
2. The recorder follows Protect's Alarm Manager setting
   (`nvrs.featureFlags.useExternalAlarmManager` in the Protect database). It
   reads the setting at start-up and again at the first detection once the last
   read is a minute old, so a console moved from Local to Global is followed
   within about a minute of the next detection. The mode, and each change, is
   logged as an info line (log viewer, or the journal with `--verbose`). If
   neither the database nor the UniFi OS alarm list can be read at start-up, no
   alarms are triggered until one of them answers (checked every 10 s while
   detections arrive).
3. **Global Alarm Manager** (alarms kept by UniFi OS): the recorder reads the
   alarm list from UniFi OS at start-up and at the first detection once the last
   read is a minute old (a failed read keeps the last good list). A detection
   never waits for another camera's read. For each new detection it sends
   UniFi OS one event per alarm with a matching Person, Vehicle, Animal or
   Package trigger, as Protect does for its own cameras. UniFi OS then applies
   the alarm's cameras, schedule, cooldown, pause and recipients, runs all of its
   actions (notifications, webhooks, sirens, lights), and records the alarm's
   history. Which alarms matched, and how their actions went, is logged only in
   `/data/unifi-core/logs/uos-agent.log` on the console (`Processed alarm
   events ... matched=N`, `Alarm executed successfully alarm_id=...`). Alarms
   whose object trigger also needs another trigger within a time window, or a
   count of detections, are not triggered by the recorder; each is named once in
   a warning. An alarm limited to camera zones or buttons is still sent, with a
   one-time warning, but UniFi OS may not match it, as the recorder's detections
   carry no zone. The event is sent with the Protect camera id (`sourceEvent`)
   when the camera is known, and with only the event id otherwise.
4. **Local Alarm Manager** (alarms kept by Protect): the recorder refreshes the
   automations from the Protect API every five minutes, triggers matching
   automations via the local Protect API (port 7080), records history in
   `automationsHistory` so hits appear in the Protect UI, and respects each
   automation's cameras (included or excluded), schedule and "ignore repeated"
   cooldown. Notifications go to the alarm's recipients on the channels (push,
   email) and schedules set in the alarm. "When away" schedules are left to
   Protect, which checks them when it sends. An alarm with no notification
   action, or whose recipients all have notifications off or are outside their
   schedule, sends nothing but still records the hit in its history. Outside
   the alarm's own schedule the alarm does not fire at all: no history entry,
   and its "ignore repeated" cooldown does not start.

**Setup:**

1. In Protect, create a new alarm under **Protect → Alarms → New alarm**.
2. Set the scope to include your ONVIF cameras and choose the trigger types you
   want (person, vehicle, animal, and/or package).
3. Choose one or more actions: sound, push notification, webhook, etc.
4. Your ONVIF cameras will fire the alarm on matching detections.

| Flag | Default | Description |
|------|---------|-------------|
| `--protect_url` | `http://localhost:7080` | Base URL for the local Protect API (camera checks, snapshots, and Local Alarm Manager automations; the Global Alarm Manager path talks to UniFi OS on 127.0.0.1:11010 instead). Only change this if running off-device. |
| `--protect_user_id` | _(auto-discovered)_ | Protect user ID for API auth. Auto-discovered from the unifi-core DB and cached to `/var/lib/onvif-recorder/protect-user-id`. Pass explicitly to override. |
| `--patch_alarm_picker` | `true` | Live-patch the Protect UI so third-party cameras appear in the alarm creation picker. `false` stops onvif-recorder patching Protect files, including `--patch_onvif_addressing` and `--patch_ai_port_pairing`; patches already applied stay until Protect is updated or `--rollback` runs. |

---

## NanoDet-M object detection

NanoDet-M is enabled by default for thumbnail subject cropping and object
classification. Model files are **downloaded automatically** on first startup if
not present in `--model_dir`.

> **Performance (Dream Router — 4 x Cortex-A55 cores):**
> NanoDet-M takes ~158 ms per inference on one core (ARM64 NEON build).
> At 1 detection/minute this is 0.26% of 1 core = **0.065% of total CPU**.
> Even at 5 detections/minute across multiple cameras you are well under 0.5%
> of total device CPU.

| Flag | Default | Description |
|------|---------|-------------|
| `--model_dir` | `/usr/share/onvif-recorder/models` | Directory for NanoDet-M model files. Shipped inside the .deb. |
| `--detect` | `true` | Run NanoDet-M as fallback when the camera provides no ONVIF bounding box. |
| `--detect_override` | `false` | Always run NanoDet-M, ignoring any ONVIF bounding box. Implies `--detect`. |

**Thumbnail crop priority:**
1. `--detect_override` set: always use NanoDet-M
2. Camera provides an ONVIF bounding box: crop to that box
3. `--detect` set and no ONVIF box: run NanoDet-M, fall back to full image
4. `--nodetect`: full uncropped image when no ONVIF box

To disable NanoDet-M entirely, pass `--nodetect`.

---

## First-party camera support

The recorder can add smart detection to **first-party UniFi cameras that lack
native AI** (e.g. UVC G3 Instant). These cameras already generate `motion` events
in Protect with thumbnails — the recorder polls for those events, runs NanoDet-M
on the existing thumbnail, and inserts smart detection records when a person,
vehicle, or animal is found.

**How it works:**

1. On startup the recorder auto-discovers all adopted first-party cameras where
   `featureFlags.hasSmartDetect` is null or false.
2. A background thread polls the `events` table for completed `motion` events
   from those cameras.
3. For each motion event, the recorder fetches the thumbnail Protect already
   stored, runs NanoDet-M, and — if a relevant subject is detected — inserts
   a `smartDetectZone` event with all associated records (thumbnail, smart
   detect object, smart detect raw, alarm notification).

**Optional: enable the Protect UI smart detection panel** for specific cameras
by ticking them in the admin UI's *First-party cameras* card, or passing their
database IDs via `--first_party_cameras`.  This updates
`featureFlags.smartDetectTypes` and `smartDetectZones` in the cameras table so
the Protect UI shows smart detections for those cameras.  Without this, the
detection events are still recorded and alarms still fire — you just won't see
them in the smart detection timeline filter.

To find your camera IDs from the shell:

```sql
psql -h /run/postgresql -p 5433 -U postgres unifi-protect -c "
SELECT id, name, type
FROM cameras
WHERE \"isThirdPartyCamera\" = false AND \"isAdopted\" = true
ORDER BY name;
"
```

The `type` column holds the model string (e.g. `UVC G3 Instant`,
`UVC G4 Doorbell Pro`).  The cameras table has no `model` column.

| Flag | Default | Description |
|------|---------|-------------|
| `--first_party_cameras` | _(disabled)_ | Comma-separated camera IDs to enable smart detection flags for. Only needed for the Protect smart detection UI. |
| `--first_party_camera_models` | _(disabled)_ | Comma-separated model substrings to match (e.g. `G3 Instant,G4 Bullet`).  Merged with `--first_party_cameras`. |
| `--poll_interval_sec` | `10` | Seconds between motion-event poll cycles. |

**Example — enable G3 Instant smart detection with UI support:**
```bash
ExecStart=/usr/bin/onvif-recorder --detect_override \
  --first_party_cameras=6713fe0a01583d03e400051c,6713fa9e023c3d03e4000451
```

---

## Change log and rollback

The recorder can log every cameras-table modification it makes to a JSON Lines
file and undo those changes on demand.

| Flag | Default | Description |
|------|---------|-------------|
| `--change_log` | _(disabled)_ | Path for the cameras-table change log (JSON Lines). |
| `--rollback` | _(disabled)_ | Undo cameras-table changes and **exit**. Values: `third_party`, `first_party`, `all`.  Always taken from the command line; never read from `config.json`. |

When `--rollback` is set, the recorder reads the change log (if it exists),
applies the original values back to the database, and exits. If no change log
file exists and the scope includes third-party cameras, the recorder performs a
best-effort reset.

**Example — enable change logging:**
```bash
ExecStart=/usr/bin/onvif-recorder \
  --change_log=/var/lib/onvif-recorder/cam_changes.jsonl
```

**Example — rollback all changes and exit:**
```bash
/usr/bin/onvif-recorder --rollback=all \
  --change_log=/var/lib/onvif-recorder/cam_changes.jsonl
```

---

## Other flags

| Flag | Default | Description |
|------|---------|-------------|
| `--db_conn` | `host=/run/postgresql port=5433 dbname=unifi-protect user=postgres` | libpq connection string for the Protect database. |
| `--db_host` | _(empty = Unix socket)_ | Override PostgreSQL host for camera config loading. |
| `--ubv_dir` | _(auto-detected)_ | Directory for per-camera UBV thumbnail files. Auto-detected on Dream Routers (`/srv/unifi-protect/video`). |
| `--rtsp_audio` | _(disabled)_ | Set RTSP audio in the Protect database: `enable` or `disable`. |
| `--pre_buffer_sec` | `2` | Seconds before the first detection to mark as clip start. |
| `--post_buffer_sec` | `2` | Seconds after the last detection to mark as clip end. |
| `--coalesce_window_sec` | `30` | Merge consecutive detections within this window into one event. `0` to disable. |
| `--trigger_automations` | `true` | Trigger Protect alarms for detections onvif-recorder records. With Protect's Global Alarm Manager each detection is handed to UniFi OS, which applies the alarm's cameras, schedule, cooldown and recipients and runs all of its actions (notifications, webhooks, sirens, lights); `/data/unifi-core/logs/uos-agent.log` shows which alarms matched. With the Local Alarm Manager onvif-recorder evaluates Protect's automations itself, as before. Set to `false` to keep recording events without triggering alarms. Alarms for Protect's own detections (e.g. a UniFi doorbell) are unaffected. See [Security alarms](#security-alarms). |
| `--notify_via_uos` | `true` | Deprecated, no effect. Kept so existing configurations load; the alarm path follows Protect's Alarm Manager setting. |
| `--drop_unclassified_motion` | `false` | Drop generic motion events (CellMotionDetector / MotionAlarm) that carry no ONVIF object class and that NanoDet-M cannot classify, instead of recording them as `--default_object_type`. Real camera AI events (Person / Vehicle / Pet), `--camera_object_types` overrides, line crossings and field rules are unaffected. Cuts false-positive clutter from AI cameras (e.g. Reolink) that also emit noisy basic-motion events. Recommended on Protect 7.1+, which creates basic motion events for third-party cameras itself; with it off, unclassified motion appears twice (Protect's motion event plus a `person` smart detection). `--default_object_type=motion` does the same. |
| `--patch_onvif_addressing` | `true` | Make Protect's own ONVIF client (Protect 7.1+) send the WS-Addressing `To` and `Action` headers with its PullMessages, Renew and Unsubscribe requests, as onvif-recorder does. Cameras that require them, such as Reolink, otherwise reject Protect's event requests, so Protect gets no native motion events from them (on 7.2+ it shows their motion detection as misconfigured). `false` removes the change again. Needs `--patch_alarm_picker`. Protect reads service.js only when it starts, so whenever onvif-recorder changes service.js while Protect is running (on install, after a Protect or UniFi OS update, or when this setting changes) Protect is restarted about five minutes later. With `--auto_heal_protect=false`, restart it yourself. |
| `--patch_ai_port_pairing` | `true` | Make Protect's AI Port pairing dialog (Protect 7.4) list cameras whatever their face or licence-plate detection. onvif-recorder marks the third-party cameras it manages as licence-plate capable so their detections panel shows, and the stock dialog hides every such camera; UniFi cameras with their own face or licence-plate detection are listed too, and while an AI Port has no cameras paired, Protect's camera panel suggests pairing them as well. The change is in Protect's web code on the console, so pair and unpair AI Port cameras at the console's own address (`https://<console-address>/protect/`): unifi.ui.com loads Protect's web code from Ubiquiti's servers, unpatched. No Protect restart is needed; reload Protect in the browser. `false` removes the change again. Needs `--patch_alarm_picker`. Usually set on the admin page's **AI Port** card, which also shows the paired cameras, each AI Port's capacity in use and cameras Protect unpaired by itself. Whatever this setting, when a camera onvif-recorder serves is paired with an AI Port, or a paired third-party camera is unpaired, onvif-recorder restarts itself within about a minute to hand it over (exit status 75, so systemd starts it again). See [Pairing cameras with a UniFi AI Port](README.md#pairing-cameras-with-a-unifi-ai-port). |
| `--local_patches` | `/data/onvif-recorder/local-patches.json` | JSON file with your own find/replace patches to Protect's `service.js`: an array of `{"name", "file": "service.js", "original", "replacement"}` objects. onvif-recorder applies them after its own patches each time it patches Protect, so they survive Protect and UniFi OS updates. An entry is applied only where its `original` text occurs exactly once, and removing an entry undoes it. A missing file holds no patches. Each entry stands alone: an invalid one (bad JSON, a missing or unknown key, a `file` other than `service.js`) is skipped and the others still apply. Only the first 100 entries and the first 1 MiB are used, and where broken JSON hides where an entry ends, the rest of the file is ignored; the entries before that still apply. Read at start-up, so restart onvif-recorder after editing it. Each entry not applied and each problem with the file is logged as an error (`[ui_patch] local patch`) when it first appears or changes, not again on every patch pass; outcomes and errors are shown on the admin page's Status card and in `/api/status`. Needs `--patch_alarm_picker`. Empty disables. See [Keeping your own Protect patches](README.md#keeping-your-own-protect-patches). |
| `--auto_heal_protect` | `true` | Restart Protect services automatically when: Protect's Postgres stops answering for over 60 s (restarts msp, msr and unifi-protect); MSR keeps failing for over 60 s (restarts msr); Protect still holds stale camera featureFlags 60 s after onvif-recorder wrote them (restarts unifi-protect); Protect started before onvif-recorder last patched service.js (restarts unifi-protect); or Protect has not started recording a third-party camera it would now record, such as an Events-only camera whose motion detection became available only after Protect started, on two checks a minute apart while another camera records (restarts unifi-protect, after re-applying the camera's smart detection setting so it stays recordable; once a day per camera until Protect records it again). At most one restart per 5 min, none in the first 5 min after start, and 4 per 24 h. Each restart is logged at ERROR and shown on the admin page's Recent errors card. |
| `--protect_event_proxy_cameras` | _(empty = off)_ | Comma-separated MAC addresses of third-party cameras whose ONVIF events Protect (7.1+) gets through onvif-recorder instead of subscribing to the camera itself, so the camera has one event subscriber. Meant for cameras that accept only one subscriber, on which Protect logs `ter:BlockedThreadUpperLimit` and shows motion detection as misconfigured. Case and `:` or `-` separators are ignored. Usually set with the **Share with Protect** tickboxes on the admin page's Camera health card. Needs `--patch_alarm_picker`, and onvif-recorder must be able to subscribe to the camera. Protect is restarted about five minutes after the first camera is added or the last one removed (with `--auto_heal_protect=false`, restart it yourself). Only the event subscription is shared; Protect's other requests still go to the camera, and Protect subscribes to the camera directly when onvif-recorder is not running or does not answer. See [Sharing a camera's events with Protect](README.md#sharing-a-cameras-events-with-protect). |
| `--max_events_per_hour` | `10` | Maximum new events per camera per hour. `0` for unlimited. |
| `--coalesce_history` | `true` | On startup, merge consecutive historical detections within `--coalesce_window_sec`. |
| `--coalesce_history_days` | `30` | Days to look back for history coalescing. |
| `--verbose` | `false` | Enable INFO-level logging (lifecycle, events, renewals). Without it only errors are logged, plus event-sharing warnings (lines starting `[event_proxy]`). Each line reaches the journal with its severity, so `journalctl -u onvif-recorder -p warning` lists only warnings and errors. |
| `--event_log` | _(disabled)_ | Path for parsed-event JSON Lines log. |
| `--raw_log` | _(disabled)_ | Path for raw SOAP exchange JSON Lines log (large). |
| `--admin_port` | `7891` | Port for the local admin HTTP server (loopback only). |
| `--ntp_server` | `true` | Serve NTPv4 on the local network so third-party cameras can keep their clocks in sync; cameras that check ONVIF WS-Security timestamps against their own clock reject requests once it drifts. Point the camera's NTP server at this device. `false` disables the server. |
| `--ntp_bind` | `0.0.0.0:123` | Address and UDP port for the NTP server, as `address:port`. An empty address means all interfaces; port 0 picks a free port. Only used while `--ntp_server` is on. |
| `--log_port` | `7890` | Port for the local log-viewer HTTP server (loopback only). |
| `--state_dir` | `/var/lib/onvif-recorder` | Directory for persistent runtime state (cached user IDs, etc). |
| `--channel_file` | `/etc/onvif-recorder/channel` | Path to the apt channel file (`stable` / `rc` / `early-access`). |
| `--msr_url` | `http://127.0.0.1:7700` | URL of the local MSR gRPC service that stores thumbnails as native UBV.  Empty disables MSR forwarding. |
| `--thumbnail_hook_url` | _(empty = off)_ | URL to `POST` each recorded detection's full-frame JPEG to, once per new event (after `--drop_unclassified_motion`). Headers: `X-Camera-Ip`, `X-Camera-Mac`, `X-Object-Type`, `X-Event-Id`, `X-Event-Ts-Ms`. A `200` answer with a decodable JPEG body (up to 4 MB) becomes the event thumbnail; any other answer, an error or a timeout falls back to the built-in thumbnail. Only `http` and `https` URLs are used. Full camera frames leave the console, unencrypted over plain `http`. The URL's query string is redacted in diagnostic dumps. |
| `--thumbnail_hook_timeout_sec` | `5` | Maximum seconds (1–30) to wait for `--thumbnail_hook_url`. Only that camera's worker thread waits, but the event and any alarm it triggers are written that much later. |
