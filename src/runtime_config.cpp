// Copyright 2026 Daniel W
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0

#include "runtime_config.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "absl/flags/commandlineflag.h"
#include "absl/flags/reflection.h"
#include "absl/log/log.h"
#include "absl/status/status.h"

#include "unifi_camera_config.hpp"  // for internal::json_get

namespace runtime_config {

const std::vector<Entry>& Schema() {
  static const std::vector<Entry> kEntries = {
    // ---- Detection ----
    {"detect", Type::Bool,
     "Run NanoDet-M as a fallback when the camera supplies no ONVIF bbox.",
     "Detection"},
    {"detect_override", Type::Bool,
     "Always run NanoDet-M, ignoring the ONVIF bbox.  Implies --detect.",
     "Detection"},
    {"coalesce_window_sec", Type::Int,
     "Merge consecutive detections from the same camera within N seconds. "
     "Set to 0 to disable.",
     "Detection"},
    {"max_events_per_hour", Type::Int,
     "Per-camera detection rate limit per hour.  Set to 0 for unlimited.",
     "Detection"},
    {"pre_buffer_sec", Type::Int,
     "Seconds of padding added before a detection's start time, so the "
     "recorded clip begins slightly before the camera first saw the "
     "subject.  Raise it if clips feel like they start mid-action.",
     "Detection"},
    {"post_buffer_sec", Type::Int,
     "Seconds of padding added after a detection's end time.  Raise it if "
     "clips cut off before the subject has left frame.",
     "Detection"},
    {"trigger_automations", Type::Bool,
     "Trigger Protect alarms for detections onvif-recorder records.  With "
     "Protect's Global Alarm Manager each detection is handed to UniFi OS, "
     "which applies the alarm's cameras, schedule, cooldown and recipients "
     "and runs all of its actions (notifications, webhooks, sirens, "
     "lights).  With the Local Alarm Manager onvif-recorder evaluates "
     "Protect's automations itself, as before.  Turn off to keep recording "
     "events without triggering alarms.  Alarms for Protect's own "
     "detections (e.g. a UniFi doorbell) are unaffected.  Default on.",
     "Detection"},
    {"notify_via_uos", Type::Bool,
     "Deprecated, no effect.  Kept so existing settings load; the alarm "
     "path now follows Protect's Alarm Manager setting.",
     "Detection"},
    {"drop_unclassified_motion", Type::Bool,
     "Drop generic motion events with no ONVIF class that NanoDet-M cannot "
     "classify, instead of recording them as default_object_type.  Camera AI "
     "events (Person/Vehicle/Pet), per-camera overrides, line crossings and "
     "field rules are unaffected.  Cuts false-positive clutter from "
     "AI cameras (e.g. Reolink) that also emit noisy basic-motion events.  "
     "Recommended on Protect 7.1+, which records basic motion for "
     "third-party cameras itself.  default_object_type=motion does the "
     "same.",
     "Detection"},
    {"momentary_event_sec", Type::Int,
     "Synthetic duration for momentary ONVIF events -- topics that fire "
     "once and never report an end, of which IVS line crossing is the "
     "usual case.  Such an event is recorded as "
     "(start - pre_buffer) .. (start + this + post_buffer) and closed "
     "immediately.  Raise it if line-crossing clips are too short to "
     "review.",
     "Detection"},
    {"coalesce_history", Type::Bool,
     "On startup, merge already-recorded events older than coalesce_window.",
     "Detection"},
    {"coalesce_history_days", Type::Int,
     "How far back to scan during the startup coalesce pass.",
     "Detection"},
    {"default_object_type", Type::String,
     "Object type recorded for events that arrive without a class, such as "
     "generic motion that NanoDet-M cannot classify: person (default; "
     "human also works), vehicle, animal, package or motion.  motion "
     "records no smart detection for unclassified generic motion and "
     "leaves it to Protect's own motion events, as drop_unclassified_motion "
     "does.  Protect creates those only while motion detection is on for "
     "the camera in Protect, and creates none for third-party cameras "
     "before 7.1; otherwise motion leaves that motion unrecorded.",
     "Detection"},
    {"camera_object_types", Type::String,
     "Per-camera type overrides as comma-separated ip=type pairs, e.g. "
     "192.168.1.108=person,192.168.1.109=vehicle.  Applies to every event "
     "from that camera, camera AI events included.  Types: person (or "
     "human), vehicle, animal, package.",
     "Detection"},
    {"disabled_object_types", Type::String,
     "Object types never recorded for third-party cameras, comma-separated "
     "(person or human, vehicle, animal, package), e.g. package.",
     "Detection"},
    {"camera_disabled_object_types", Type::String,
     "Per-camera disabled types as comma-separated ip=types pairs, types "
     "separated by |, e.g. 192.168.1.108=package|animal.  Replaces the "
     "global list for that camera; ip= with no types re-enables all.",
     "Detection"},
    {"camera_coalesce_window_sec", Type::String,
     "Per-camera coalesce-window overrides as comma-separated ip=sec pairs, "
     "e.g. 192.168.1.108=120,192.168.1.109=60.  Bumping the window for a "
     "noisy camera reduces duplicate events when its onboard tracker "
     "briefly loses sight and re-fires (issue #29).",
     "Detection"},

    {"excluded_cameras", Type::String,
     "Comma-separated MAC addresses of cameras onvif-recorder should "
     "ignore entirely (no ONVIF subscription, no motion polling).  Use "
     "the Enabled tickbox on the Camera Health card above to manage "
     "this.  Useful when another integration (e.g. a UniFi AI Port) is "
     "already producing detection events for the same physical camera.  "
     "Excluding a third-party camera also lets Protect's AI Port pairing "
     "list it, which is needed only when patch_ai_port_pairing is off or "
     "does not apply to this Protect version; cameras already paired with "
     "an AI Port are skipped automatically.",
     "Detection"},

    // ---- First-party cameras ----
    {"first_party_cameras", Type::String,
     "Comma-separated camera IDs to enable smart-detect for.  Use the "
     "tickbox list above to manage this.",
     "First-party cameras"},
    {"first_party_camera_models", Type::String,
     "Comma-separated model substrings to match (e.g. G3 Instant,G4 Bullet).",
     "First-party cameras"},
    {"poll_interval_sec", Type::Int,
     "Seconds between motion-event poll cycles for first-party cameras.",
     "First-party cameras"},
    {"first_party_always_smart_detect", Type::Bool,
     "Write a smartDetectZone event for EVERY motion event from an opted-in "
     "first-party camera, even when NanoDet-M doesn't find a security-relevant "
     "subject.  Lets the Protect UI's smart-detect filter surface every motion "
     "instead of silently dropping the ones the on-device AI doesn't recognise.  "
     "Default on.  Disable to revert to the older skip-on-no-detection behaviour.",
     "First-party cameras"},
    {"first_party_fallback_class", Type::String,
     "smartDetectType used when --first_party_always_smart_detect=true and "
     "NanoDet-M couldn't classify the motion event.  Default 'person'.  "
     "Other accepted values: 'vehicle', 'animal', 'package'.",
     "First-party cameras"},
    {"motion_video_sample_secs", Type::Int,
     "When > 0, motion_poller samples N seconds of video frames (1s apart) "
     "from /api/cameras/<id>/snapshot?ts=<ms> starting at the real "
     "motion-start moment, runs NanoDet-M on each, and uses the highest-"
     "confidence security-relevant class.  A baseline frame at (start - 5s) "
     "is subtracted so persistent scene objects (e.g. a parked car) do not "
     "trigger on their own appearance.  N is capped at min(this value, "
     "event length in seconds).  Set to 0 to disable and use only Protect's "
     "stored cropped thumbnail.",
     "First-party cameras"},
    {"camera_video_sample_secs", Type::String,
     "Per-camera overrides for motion_video_sample_secs as comma-separated "
     "camera_id=secs pairs (camera IDs are 24-char hex from the cameras "
     "table).  Useful when one camera benefits from more samples while "
     "others can stay at the global default.",
     "First-party cameras"},
    {"motion_backfill_days", Type::Int,
     "On startup, retry NanoDet-M classification on motion events from the "
     "last N days that didn't produce a smartDetectZone (e.g. because of "
     "older code paths that lost detections to Protect's 640x360 snapshot "
     "endpoint).  Events with an existing overlapping smartDetectZone are "
     "skipped automatically; alarm notifications are suppressed for events "
     "older than 60 seconds.  Default 7.  Set to 0 to disable.",
     "First-party cameras"},

    // ---- Cameras ----
    {"rtsp_audio", Type::String,
     "Set to 'enable' or 'disable' to flip RTSP audio on every "
     "audio-capable camera at startup.  Empty leaves the existing setting "
     "alone.",
     "Cameras"},
    {"camera_snapshot_urls", Type::String,
     "Per-camera snapshot-path overrides as comma-separated ip=path pairs, "
     "e.g. 192.168.1.107=/cgi-bin/snapshot.cgi.  Useful when the "
     "ONVIF-advertised snapshotUrl is wrong (common on Dahua, issue #32).",
     "Cameras"},
    {"thumbnail_hook_url", Type::String,
     "URL that receives each recorded detection's full-frame JPEG and "
     "may answer with a better thumbnail (200 + JPEG).  Empty disables.",
     "Cameras"},
    {"thumbnail_hook_timeout_sec", Type::Int,
     "Seconds to wait for thumbnail_hook_url before using the built-in "
     "thumbnail.",
     "Cameras"},
    {"patch_onvif_addressing", Type::Bool,
     "Make Protect's own ONVIF client (Protect 7.1+) send the "
     "WS-Addressing To and Action headers with its event requests, as "
     "onvif-recorder does.  Cameras that require them (e.g. Reolink) "
     "otherwise reject those requests, so Protect gets no native motion "
     "events from them.  Protect loads the change when it starts, so "
     "changing this setting restarts Protect about five minutes later "
     "(not with --auto_heal_protect=false in the service flags).  "
     "Default on.",
     "Cameras"},
    {"patch_ai_port_pairing", Type::Bool,
     "Make Protect's AI Port pairing dialog (Protect 7.4) list cameras "
     "whatever their face or licence-plate detection, so it lists the "
     "third-party cameras onvif-recorder marks as licence-plate capable; "
     "UniFi cameras with their own face or licence-plate detection are "
     "listed too, and while an AI Port has no cameras paired, Protect's "
     "camera panel suggests pairing them as well.  The change is in "
     "Protect's web code on the console, so "
     "pair and unpair AI Port cameras at the console's own address "
     "(https://<console>/protect/), not through unifi.ui.com.  Use the AI "
     "Port card above to manage this.  Default on.",
     "Cameras"},
    {"camera_snapshot_via_protect", Type::String,
     "Comma-separated list of camera IPs whose thumbnails should be "
     "fetched via Protect's own snapshot API instead of a direct HTTP "
     "GET against the camera.  Recommended for cameras with strict "
     "concurrent-HTTP-session limits (many Amcrest / Dahua firmwares) "
     "that sporadically 5xx while RTSP is streaming.",
     "Cameras"},
    {"camera_snapshot_insecure_tls", Type::String,
     "Comma-separated camera IPs whose HTTPS snapshot fetches skip TLS "
     "certificate verification.  Needed for cameras that serve their "
     "snapshot endpoint with a self-signed certificate, which fails "
     "verification before the request is sent.  Use the Skip TLS verify "
     "tickboxes on the Camera Health card above to manage this.  Only "
     "the thumbnail snapshot request is affected.",
     "Cameras"},
    {"protect_event_proxy_cameras", Type::String,
     "Comma-separated MAC addresses of third-party cameras whose motion "
     "events Protect gets through onvif-recorder instead of subscribing to "
     "the camera itself, so the camera has a single event subscriber.  Use "
     "the Share with Protect tickboxes on the Camera Health card above to "
     "manage this.  Meant for cameras that allow only one event subscriber "
     "(some PTZ cameras), where Protect and onvif-recorder otherwise keep "
     "taking that one slot from each other and both miss events.  Turning "
     "on the first camera, or off the last one, restarts Protect about "
     "five minutes later (not with --auto_heal_protect=false in the "
     "service flags).  Whenever onvif-recorder isn't running, Protect goes "
     "back to the camera by itself.  Empty turns sharing off.",
     "Cameras"},

    // ---- MSR forwarding ----
    {"msr_url", Type::String,
     "Base URL of the local MSR gRPC service.  Default works on Dream "
     "Routers / NVRs out of the box; set to empty string to disable MSR "
     "thumbnail forwarding (third-party thumbnails will be stored in the "
     "DB only).",
     "MSR forwarding"},
    {"backfill_apply", Type::Bool,
     "When true, the startup MSR-thumbnail backfill writes changes.  Set "
     "to false for a dry-run that logs what would be migrated without "
     "touching MSR or the events table.",
     "MSR forwarding"},

    // ---- NTP server ----
    {"ntp_server", Type::Bool,
     "Serve NTP on the local network so third-party cameras can keep their "
     "clocks in sync with the router.  Cameras that check ONVIF "
     "WS-Security timestamps against their own clock reject requests once "
     "it drifts, which shows up as ter:NotAuthorized or HTTP 401 answers; "
     "point the camera's NTP server at this device's address.  On by "
     "default.",
     "NTP server"},
    {"ntp_bind", Type::String,
     "Address and UDP port the NTP server listens on, as address:port "
     "(for example 0.0.0.0:123).  An empty address means all interfaces "
     "and port 0 picks a free port.  Only used when the NTP server is on.",
     "NTP server"},

    // ---- Logging ----
    {"verbose", Type::Bool,
     "Verbose log level (INFO and above).  Disabled by default writes only "
     "errors, plus event-sharing warnings.",
     "Logging"},

    // ---- Auto-recovery (events from on-device backups) ----
    {"auto_recover_events", Type::Bool,
     "On startup, restore events + detectionLabels + labels from Protect's "
     "most recent on-device DB backup if the events table looks wiped "
     "(oldest event much newer than oldest recording).  Gated by "
     "Protect >= 7.1.0.  Disable if you don't want startup to touch the "
     "DB beyond the cluster's own initialisation.",
     "Auto-recovery"},
    {"auto_recover_threshold_hours", Type::Int,
     "Threshold for --auto_recover_events.  Recovery fires only when the "
     "gap exceeds this many hours.  Default 24h.",
     "Auto-recovery"},

    // ---- Auto-update / recovery ----
    {"autoupdate_enabled", Type::Bool,
     "Whether the device should auto-recover the package after a firmware "
     "wipe.  Default on.  When off, post-firmware-upgrade boots will still "
     "restore /etc/onvif-recorder/* from the config backup but won't "
     "re-run apt install.  Note: if /usr/bin/onvif-recorder is missing "
     "entirely (firmware wipe scenario), the recovery layer overrides this "
     "and reinstalls anyway -- a missing binary is recovery, not auto-update.",
     "Auto-update"},

    // ---- Profiling ----
    {"cpu_profile_hz", Type::Int,
     "Frequency (Hz) at which the CPU profiler samples thread call "
     "stacks.  0 disables sampling (default).  10–100 is a useful "
     "range; output appears at /api/cpuz under the admin URL.",
     "Profiling"},
  };
  return kEntries;
}

namespace {

// Escape @p s for embedding inside a JSON string literal.
std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  for (char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += c;
        }
    }
  }
  return out;
}

std::string trim(const std::string& s) {
  const size_t b = s.find_first_not_of(" \t");
  if (b == std::string::npos) return {};
  return s.substr(b, s.find_last_not_of(" \t") - b + 1);
}

std::string read_file(const std::string& path) {
  std::ifstream f(path);
  if (!f.is_open()) return {};
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

}  // namespace

int LoadFromFile(const std::string& path) {
  const std::string content = read_file(path);
  if (content.empty()) return 0;

  int applied = 0;
  for (const auto& e : Schema()) {
    const std::string raw = unifi::internal::json_get(content, e.name);
    if (raw.empty()) continue;  // not set, or explicitly empty
    auto* flag = absl::FindCommandLineFlag(e.name);
    if (flag == nullptr) {
      LOG(WARNING) << "[config] unknown flag: " << e.name;
      continue;
    }
    std::string err;
    if (!flag->ParseFrom(raw, &err)) {
      LOG(WARNING) << "[config] " << e.name << "=" << raw
                   << " rejected: " << err;
      continue;
    }
    LOG(INFO) << "[config] override " << e.name << "=" << raw;
    ++applied;
  }
  return applied;
}

std::map<std::string, std::string> ReadFromFile(const std::string& path) {
  std::map<std::string, std::string> out;
  const std::string content = read_file(path);
  for (const auto& e : Schema()) {
    out[e.name] = content.empty()
        ? std::string()
        : unifi::internal::json_get(content, e.name);
  }
  return out;
}

absl::Status WriteToFile(const std::string& path,
                         const std::map<std::string, std::string>& values) {
  std::string out = "{\n";
  bool first = true;
  for (const auto& e : Schema()) {
    if (!first) out += ",\n";
    first = false;
    auto it = values.find(e.name);
    const std::string v = (it != values.end()) ? it->second : std::string();
    out += "  \"";
    out += e.name;
    out += "\": \"";
    out += json_escape(v);
    out += "\"";
  }
  out += "\n}\n";

  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp);
    if (!f.is_open())
      return absl::InternalError("cannot open " + tmp + " for write");
    f << out;
    if (!f.good())
      return absl::InternalError("write failed for " + tmp);
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0)
    return absl::InternalError("rename " + tmp + " -> " + path + " failed");
  return absl::OkStatus();
}

std::string NormalizeObjectType(const std::string& type) {
  std::string t = trim(type);
  for (char& c : t)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return t == "human" ? "person" : t;
}

absl::Status ValidateObjectType(const std::string& type, bool allow_motion) {
  const std::string t = NormalizeObjectType(type);
  if (t == "person" || t == "vehicle" || t == "animal" || t == "package")
    return absl::OkStatus();
  if (t == "motion" && allow_motion) return absl::OkStatus();
  std::string msg = "unknown object type \"" + type + "\"; valid values: "
                    "person, vehicle, animal, package";
  msg += allow_motion ? ", motion"
                      : " (motion applies to default_object_type only)";
  return absl::InvalidArgumentError(msg);
}

absl::Status ValidateValue(const std::string& name, const std::string& value) {
  if (value.empty()) return absl::OkStatus();
  if (name == "default_object_type")
    return ValidateObjectType(value, /*allow_motion=*/true);
  if (name == "ntp_bind") {
    const size_t colon = value.rfind(':');
    if (colon == std::string::npos || colon + 1 >= value.size())
      return absl::InvalidArgumentError(
          "\"address:port\" expected, e.g. 0.0.0.0:123");
    const std::string port = value.substr(colon + 1);
    char* end = nullptr;
    const unsigned long parsed =  // NOLINT(runtime/int)
        std::strtoul(port.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || parsed > 65535)
      return absl::InvalidArgumentError("port must be 0-65535");
    return absl::OkStatus();
  }
  if (name != "camera_object_types") return absl::OkStatus();
  size_t pos = 0;
  while (pos <= value.size()) {
    size_t comma = value.find(',', pos);
    if (comma == std::string::npos) comma = value.size();
    const std::string pair = trim(value.substr(pos, comma - pos));
    pos = comma + 1;
    if (pair.empty()) continue;
    const size_t eq = pair.find('=');
    if (eq == std::string::npos || eq == 0)
      return absl::InvalidArgumentError("\"" + pair +
                                        "\" is not an ip=type pair");
    const std::string type = pair.substr(eq + 1);
    if (trim(type).empty()) continue;  // ip= sets no override
    absl::Status s = ValidateObjectType(type, /*allow_motion=*/false);
    if (!s.ok())
      return absl::InvalidArgumentError(pair.substr(0, eq) + ": " +
                                        std::string(s.message()));
  }
  return absl::OkStatus();
}

void ForEachIpValue(
    const std::string& list,
    const std::function<void(const std::string&, const std::string&)>& fn) {
  size_t pos = 0;
  while (pos < list.size()) {
    size_t comma = list.find(',', pos);
    if (comma == std::string::npos) comma = list.size();
    const std::string pair = list.substr(pos, comma - pos);
    pos = comma + 1;
    const size_t eq = pair.find('=');
    if (eq == std::string::npos) continue;
    const std::string ip = trim(pair.substr(0, eq));
    if (ip.empty()) continue;
    fn(ip, trim(pair.substr(eq + 1)));
  }
}

}  // namespace runtime_config
