// Copyright 2026 Daniel W
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "detection_recorder.hpp"

#include <curl/curl.h>
#include <libpq-fe.h>
#include <stddef.h>   // jpeglib.h needs size_t
#include <stdio.h>    // jpeglib.h needs FILE
#include <sys/stat.h>
#include <jpeglib.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "contention_profiler.hpp"
#include "event_enricher.hpp"
#include "pg_util.hpp"
#include "protect_version.hpp"
#include "util.hpp"
#include "alarm_notifier.hpp"
#include "jpeg_crop.hpp"
#include "msr_client.hpp"
#include "object_detect.hpp"
#include "protect_user_id_provider.hpp"
#include "ubv_thumbnail.hpp"

namespace onvif {

// ============================================================
// Event classifier (file-local)
// ============================================================
namespace {

struct Detection {
  std::string type;          // "human", "vehicle", or fallback type
  bool        started;       // true = detection began, false = detection ended
  std::string time;          // ISO-8601 UTC event_time from the OnvifEvent
  bool        from_fallback{false};  // true for generic motion (no ONVIF class)
  // True for ONVIF topics that fire once with no matching "ended"
  // notification (line crossing being the canonical case).  on_event()
  // gives these a synthetic duration and closes them immediately rather
  // than leaving a row with end IS NULL for the stale-event purge to
  // delete five minutes later.
  bool        momentary{false};
  // True for camera analytics rules (field / line rules).  A rule trip is
  // never dropped as unclassified motion, even when it carries no class.
  bool        analytic_rule{false};
  // Licence-plate text attached to the event by a camera or proxy that
  // reads plates.  Kept only when the detection ends up being a vehicle.
  std::string plate;
  // Optional plate metadata carried next to PlateNumber.  Country is kept
  // as sent; confidence is normalised to Protect's 0..100 plate scale,
  // with -1 meaning "not supplied".
  std::string plate_country;
  int         plate_confidence{-1};
};

// Topics that are valid ONVIF but carry no detection we can act on --
// device telemetry, I/O pin state, and scene-change/tamper signals.
// Listed explicitly so the unhandled-topic warning stays a signal about
// missing *detection* support rather than firing on every camera's
// routine housekeeping.  Monitoring/OperatingTime/LastClockSynchronization
// in particular sends PropertyOperation="Changed" on a timer, so without
// this it would warn on virtually every camera.
bool is_known_non_detection_topic(const std::string& topic) {
  static const char* kPrefixes[] = {
    "tns1:Monitoring/",            // ProcessorUsage, OperatingTime/*
    "tns1:Device/Trigger/",        // DigitalInput, Relay
    "tns1:VideoSource/GlobalSceneChange/",  // tamper / camera moved
    "tns1:VideoSource/ImageTooBlurry",
    "tns1:VideoSource/ImageTooDark",
    "tns1:VideoSource/ImageTooBright",
    "tns1:VideoSource/SignalLoss",
    "tns1:VideoSource/ImagingService/",
    "tns1:Media/",
    "tns1:RecordingConfig/",
    "tns1:PTZController/",
  };
  for (const char* p : kPrefixes) {
    if (topic.rfind(p, 0) == 0) return true;
  }
  // Some firmware emits a bare "tns1:Device" with a single "device"
  // field as a keepalive.  Not a detection, and not worth a warning.
  return topic == "tns1:Device";
}

// Map an ONVIF tt:ClassType token to our internal detection type.
// Returns empty when the value is absent or something we don't model.
//
// ClassTypes is the ONVIF-standard object class and is far more
// trustworthy than a vendor's Rule name -- the analytics engine that
// tracked the object put it there.  Observed values in the field:
// Human, Vehicle, Animal.
//
// The spec also allows Face and LicensePlate.  Protect has no filter
// for either, so each maps to the class of the thing it is attached
// to: a face means a person is there, a license plate means a vehicle
// is there.
std::string class_from_class_types(const OnvifEvent& ev) {
  auto it = ev.data.find("ClassTypes");
  if (it == ev.data.end() || it->second.empty()) return {};
  const std::string& v = it->second;
  if (v == "Vehicle" || v == "LicensePlate") return "vehicle";
  if (v == "Animal")                         return "animal";
  if (v == "Human"   || v == "Face")         return "human";
  return {};
}

// Axis Object Analytics scenario events (issue #78), for example
//   tnsaxis:CameraApplicationPlatform/ObjectAnalytics/Device1Scenario1
//   tnsaxis:CameraApplicationPlatform/ObjectAnalytics/Device1ScenarioANY
// Alarm scenarios (object in area, line crossing, time in area) carry
// active (1/0), classTypes and objectId.  Counting scenarios share the
// prefix but carry totals and no "active"; they are not detections.
constexpr char kAxisObjectAnalyticsPrefix[] = "tnsaxis:CameraApplicationPlatform/ObjectAnalytics/";

bool is_axis_object_analytics_topic(const std::string& topic) {
  return topic.rfind(kAxisObjectAnalyticsPrefix, 0) == 0;
}

// Map Axis classTypes to our internal type.  Axis sends lower-case class
// names ("human"), unlike ONVIF's "Human", and may name a vehicle by its
// subtype.  The value may list several classes; the first one we model
// wins.  Returns empty when there is none.
std::string class_from_axis_class_types(const OnvifEvent& ev) {
  auto it = ev.data.find("classTypes");
  if (it == ev.data.end()) return {};
  const std::string& v = it->second;
  size_t i = 0;
  while (i < v.size()) {
    size_t j = v.find_first_of(", ;:", i);
    if (j == std::string::npos) j = v.size();
    std::string t = v.substr(i, j - i);
    for (char& c : t)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t == "human" || t == "face" || t == "humanface") return "human";
    if (t == "vehicle" || t == "car" || t == "truck" || t == "bus" ||
        t == "van" || t == "suv" || t == "pickup" || t == "trailer" ||
        t == "bike" || t == "bicycle" || t == "motorcycle" ||
        t == "motorbike" || t == "othervehicle" || t == "licenseplate")
      return "vehicle";
    if (t == "animal") return "animal";
    i = j + 1;
  }
  return {};
}

// Axis objectId is camera-controlled; cap it before it becomes a map key.
constexpr size_t kMaxAxisObjectIdLen = 64;

std::string axis_object_id_from_event(const OnvifEvent& ev) {
  auto it = ev.data.find("objectId");
  if (it == ev.data.end() || it->second.empty()) return {};
  std::string id = it->second;
  if (id.size() > kMaxAxisObjectIdLen) id.resize(kMaxAxisObjectIdLen);
  return id;
}

// Reolink doorbells publish their button press on this topic.
constexpr char kVisitorTopic[] = "tns1:RuleEngine/MyRuleDetector/Visitor";

// The State-shaped AI topics.  Every one of these carries a single
// data["State"] = "true"|"false" and maps to a fixed object type, so they
// differ only in two strings -- previously eight near-identical five-line
// blocks in classify(), plus a second copy of the same topic list in
// on_event() for the ai_capable_cameras_ set.  Editing one list and not
// the other silently double-counts cell motion on that camera, and no
// test would catch it.  One table now drives both.
struct StateTopic {
  const char* topic;
  const char* type;   // internal token: "human" / "vehicle" / "animal" / "package"
};
constexpr StateTopic kStateTopics[] = {
  {"tns1:UserAlarm/IVA/HumanShapeDetect",          "human"},
  {"tns1:VehicleAlarm/IVB/VehicleDetect",          "vehicle"},
  {"tns1:RuleEngine/MyRuleDetector/PeopleDetect",  "human"},
  {"tns1:RuleEngine/MyRuleDetector/VehicleDetect", "vehicle"},
  // A face implies a person; Protect has no face class to filter on.
  {"tns1:RuleEngine/MyRuleDetector/FaceDetect",    "human"},
  // Reolink calls this "pet"; Protect's equivalent class is "animal".
  {"tns1:RuleEngine/MyRuleDetector/DogCatDetect",  "animal"},
  // Doorbell "someone is at the door".
  {"tns1:RuleEngine/MyRuleDetector/Visitor",       "human"},
  {"tns1:RuleEngine/MyRuleDetector/Package",       "package"},
};

// Topics that prove a camera does its own object classification.  Once we
// see one, that camera's basic CellMotionDetector traffic is suppressed to
// avoid double-counting (and PTZ-patrol false positives).  Axis counting
// scenarios carry no "active" and are not alarms, so a camera configured
// only for counts keeps its basic motion events.
bool is_ai_capable_topic(const OnvifEvent& ev) {
  // The doorbell button is not object classification: a doorbell whose
  // own AI detection is off still sends it, and must keep its motion.
  if (ev.topic == kVisitorTopic) return false;
  for (const auto& st : kStateTopics)
    if (ev.topic == st.topic) return true;
  return ev.topic == "tns1:RuleEngine/FieldDetector/ObjectsInside" ||
         ev.topic == "tns1:RuleEngine/LineDetector/Crossed" ||
         (is_axis_object_analytics_topic(ev.topic) &&
          ev.data.count("active") > 0);
}

// The two spellings of basic cell motion.  The second is a firmware bug
// seen in the field: the camera leaks the tt: schema prefix into the topic
// path and drops the trailing /Motion.  Payload is identical (IsMotion).
bool is_cell_motion_topic(const std::string& topic) {
  return topic == "tns1:RuleEngine/CellMotionDetector/Motion" ||
         topic == "tns1:RuleEngine/tt:CellMotionDetector";
}

std::optional<Detection> classify(const OnvifEvent& ev,
                                   const std::string& fallback_type) {
  // --- Camera 108 style: FieldDetector ObjectsInside ---
  if (ev.topic == "tns1:RuleEngine/FieldDetector/ObjectsInside") {
    auto rule_it   = ev.source.find("Rule");
    auto inside_it = ev.data.find("IsInside");
    if (rule_it == ev.source.end() || inside_it == ev.data.end())
      return {};

    // Prefer the ONVIF-standard ClassTypes when the camera sends it --
    // it comes from the analytics engine that tracked the object.  Only
    // fall back to reading the vendor Rule name when it is absent.
    //
    // Hikvision sends the rule name in the Rule field (e.g.
    // "MyFieldDetector1") -- the camera's AcuSense classifier has
    // already filtered to human/vehicle implicitly, so fall back to the
    // default object type and let NanoDet-M refine the class on the
    // snapshot (from_fallback=true).
    std::string type = class_from_class_types(ev);
    if (type.empty()) {
      if      (rule_it->second == "Human")   type = "human";
      else if (rule_it->second == "Vehicle") type = "vehicle";
    }
    const bool fell_back = type.empty();
    if (fell_back) type = fallback_type;

    return Detection{type, inside_it->second == "true", ev.event_time,
                     /*from_fallback=*/fell_back, /*momentary=*/false,
                     /*analytic_rule=*/true, /*plate=*/{}};
  }

  // --- Axis Object Analytics alarm scenarios (issue #78) ---
  // Stateful: active=1 while the scenario is triggered, 0 when it clears.
  // The class comes from classTypes; without one the default type is used
  // and NanoDet-M may refine it (from_fallback=true).  on_event() makes a
  // scenario's end close every type that scenario opened.
  if (is_axis_object_analytics_topic(ev.topic)) {
    auto it = ev.data.find("active");
    if (it == ev.data.end()) return {};   // counting scenario: no state
    bool active;
    if (it->second == "1" || it->second == "true") {
      active = true;
    } else if (it->second == "0" || it->second == "false") {
      active = false;
    } else {
      return {};
    }
    const std::string cls = class_from_axis_class_types(ev);
    return Detection{cls.empty() ? fallback_type : cls, active, ev.event_time,
                     /*from_fallback=*/cls.empty(), /*momentary=*/false,
                     /*analytic_rule=*/true, /*plate=*/{}};
  }

  // --- State-shaped AI topics (see kStateTopics) ---
  for (const auto& st : kStateTopics) {
    if (ev.topic != st.topic) continue;
    auto it = ev.data.find("State");
    if (it == ev.data.end()) return {};
    return Detection{st.type, it->second == "true", ev.event_time, false,
                     false, false, {}};
  }

  // --- IVS line crossing (Dahua and compatibles) ---
  // Momentary: the camera reports the instant an object crossed the line
  // and never sends a matching "ended" notification, so there is no
  // State/IsInside boolean to read.  ONVIF only guarantees ObjectId here;
  // no object class is carried, so this behaves like generic motion --
  // fallback_type unless NanoDet-M can refine it from the snapshot
  // (from_fallback=true).  on_event() applies the synthetic duration.
  if (ev.topic == "tns1:RuleEngine/LineDetector/Crossed") {
    // Stateful topics can safely act on PropertyOperation="Initialized"
    // because it carries a real current State/IsInside value.  A
    // momentary topic has no state to replay -- an Initialized crossing
    // is the camera echoing its subscription set, not something that
    // just happened -- so acting on it would invent an event on every
    // reconnect.
    if (ev.property_op == "Initialized") return {};
    // Field captures show this topic carrying ClassTypes (Human /
    // Vehicle / Animal) alongside ObjectId, so we usually get a real
    // class straight from the camera.  Only when it's missing do we
    // fall back and let NanoDet-M infer from the snapshot.
    const std::string cls = class_from_class_types(ev);
    return Detection{cls.empty() ? fallback_type : cls,
                     /*started=*/true, ev.event_time,
                     /*from_fallback=*/cls.empty(), /*momentary=*/true,
                     /*analytic_rule=*/true, /*plate=*/{}};
  }

  // --- Generic CellMotionDetector/Motion (Amcrest, Lorex, Dahua, etc.) ---
  // Basic pixel-change motion; no object class from ONVIF.  Uses fallback_type
  // unless NanoDet-M (--detect / --detect_override) infers a class from the
  // snapshot — marked from_fallback=true so on_event() can apply that override.
  // The second spelling is a firmware bug seen in the field: the camera
  // leaks the tt: schema prefix into the topic path and truncates the
  // trailing /Motion, emitting "tns1:RuleEngine/tt:CellMotionDetector".
  // The payload is identical (IsMotion), so treat it as the same topic
  // rather than making the user chase a malformed string.
  if (is_cell_motion_topic(ev.topic)) {
    auto it = ev.data.find("IsMotion");
    if (it == ev.data.end()) return {};
    return Detection{fallback_type, it->second == "true", ev.event_time, true,
                     false, false, {}};
  }

  // --- VideoSource/MotionAlarm fallback ---
  // Fires on most cameras alongside CellMotionDetector.  Used only for
  // cameras that have neither CellMotionDetector nor AI events (suppression
  // is handled in on_event()).  Also marked from_fallback=true for NCNN
  // type inference.
  if (ev.topic == "tns1:VideoSource/MotionAlarm") {
    auto it = ev.data.find("State");
    if (it == ev.data.end()) return {};
    return Detection{fallback_type, it->second == "true", ev.event_time, true,
                     false, false, {}};
  }

  return {};
}

}  // anonymous namespace

std::string snapshot_url_with_path(const std::string& advertised_url,
                                   const std::string& camera_key,
                                   const std::string& path) {
  const std::string p = (path.empty() || path[0] == '/') ? path : "/" + path;
  const size_t scheme_end = advertised_url.find("://");
  if (scheme_end != std::string::npos) {
    const size_t path_start = advertised_url.find('/', scheme_end + 3);
    return advertised_url.substr(0, path_start) + p;
  }
  return "http://" + util::host_without_port(camera_key) + p;
}

// ============================================================
// Detection type helpers (file-local)
// ============================================================
namespace {

// Per-camera settings are keyed by whatever the user typed.  The camera key
// carries the ONVIF port when it is not 80 (Reolink: 8000) while the admin
// UI and most users name the bare host, so fall back to that.
template <typename Container>
typename Container::const_iterator find_camera_setting(
    const Container& c, const std::string& camera_key) {
  auto it = c.find(camera_key);
  if (it != c.end()) return it;
  const std::string host = util::host_without_port(camera_key);
  return host == camera_key ? c.end() : c.find(host);
}

// Normalise a user-facing or internal type name: the recorder uses
// "human" internally while settings and Protect use "person".  Case and
// surrounding spaces are ignored.
std::string canonical_object_type(std::string t) {
  t.erase(0, t.find_first_not_of(" \t"));
  t.erase(t.find_last_not_of(" \t") + 1);
  for (char& c : t) c = static_cast<char>(std::tolower(
      static_cast<unsigned char>(c)));
  return t == "human" ? "person" : t;
}

// default_object_type value that records no smart detection for generic
// motion with no class, leaving it to Protect's own motion events.
constexpr char kMotionObjectType[] = "motion";

bool looks_like_jpeg(const std::vector<unsigned char>& b) {
  return b.size() >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF;
}

std::string printable_prefix(const std::vector<unsigned char>& b, size_t n) {
  std::string out;
  for (size_t i = 0; i < b.size() && i < n; ++i)
    out.push_back(b[i] >= 0x20 && b[i] < 0x7F ? static_cast<char>(b[i]) : '.');
  return out;
}

// Map our internal detection type to the Ubiquiti smartDetect object type.
static const char* sdo_type(const std::string& det_type) {
  if (det_type == "vehicle") return "vehicle";
  if (det_type == "animal")  return "animal";
  if (det_type == "package") return "package";
  return "person";  // "human" -> "person"
}

// Build the smartDetectTypes JSON array from our detection type.  A
// vehicle detection carrying a plate reports both classes, the way
// Protect's own licence-plate events do; the plate filter, the event
// badge and protect:objects.licensePlate alarm triggers all match on
// the licensePlate entry.
static std::string smart_detect_types_json(const std::string& det_type,
                                            const std::string& plate = {}) {
  if (det_type == "vehicle" && !plate.empty())
    return "[\"vehicle\",\"licensePlate\"]";
  if (det_type == "vehicle") return "[\"vehicle\"]";
  if (det_type == "animal")  return "[\"animal\"]";
  if (det_type == "package") return "[\"package\"]";
  return "[\"person\"]";
}

// Build the smartDetectObjects.attributes JSON for one object.  A
// non-zero confidence and a non-empty zone array mirror Protect's native
// writes: the iOS app dereferences attributes.zone[0] without a length
// check, so zone:[] crashes it on every recent event for third-party
// cameras.  A licence-plate object puts the plate text in matchedName
// (what the event shows and Find Anything searches) and is marked as
// read by the camera's own reader.  Its confidence comes from the reader
// when the camera supplied one (Protect filters plates on
// attributes.confidence); plateCountry keeps an optional country code
// next to it.
static std::string sdo_attributes_json(const std::string& obj_type,
                                       const std::string& plate,
                                       const std::string& plate_country = {},
                                       int plate_confidence = -1) {
  int confidence = 100;
  if (obj_type == "licensePlate" && plate_confidence >= 0)
    confidence = plate_confidence;
  std::string out = std::string("{")
      + "\"associatedFaceTrackerID\":null,"
      + "\"blurness\":null,";
  if (!plate.empty()) out += "\"capturedByAiKey\":true,";
  out += std::string("\"color\":null,")
      + "\"confidence\":" + std::to_string(confidence) + ","
      + "\"faceEmbed\":null,"
      + "\"faceLandmarks\":null,"
      + "\"faceMask\":null,"
      + "\"facePose\":null,"
      + "\"faceVerifyStatus\":null,"
      + "\"line\":null,"
      + "\"matchedId\":null,"
      + "\"matchedName\":" + (plate.empty() ? std::string("null")
                                           : util::json_str(plate)) + ",";
  if (!plate.empty() && !plate_country.empty())
    out += "\"plateCountry\":" + util::json_str(plate_country) + ",";
  out += std::string("\"namesTopK\":null,")
      + "\"objectType\":" + util::json_str(obj_type) + ","
      + "\"personEmbedFromCamera\":null,"
      + "\"qualityScore\":null,"
      + "\"topKCandidate\":null,"
      + "\"trackerId\":1,"
      + "\"vehicleType\":null,"
      + "\"zone\":[1]"
      + "}";
  return out;
}

// Trim @p value, drop control characters and keep only well-formed UTF-8
// up to @p max_chars code points: PostgreSQL rejects an invalid byte
// sequence, and that INSERT failing would leave the event without its
// objects.  Empty when nothing usable is left.
static std::string sanitize_utf8_text(const std::string& value, int max_chars) {
  auto not_space = [](char c) {
    return c != ' ' && c != '\t' && c != '\r' && c != '\n';
  };
  // Trim first: a fixed-width integration can pad the value with more
  // spaces than the cap allows, and those must not count as characters.
  std::string in = value;
  in.erase(in.begin(), std::find_if(in.begin(), in.end(), not_space));
  in.erase(std::find_if(in.rbegin(), in.rend(), not_space).base(), in.end());
  std::string out;
  int chars = 0;
  for (std::size_t i = 0; i < in.size() && chars < max_chars;) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    std::size_t len = 0;
    uint32_t cp = 0;
    if (c < 0x80) {
      len = 1;
      cp = c;
    } else if ((c & 0xE0) == 0xC0) {
      len = 2;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      cp = c & 0x07;
    } else {
      ++i;  // stray continuation or invalid lead byte
      continue;
    }
    if (i + len > in.size()) break;
    bool ok = true;
    for (std::size_t k = 1; k < len; ++k) {
      const unsigned char cc = static_cast<unsigned char>(in[i + k]);
      if ((cc & 0xC0) != 0x80) {
        ok = false;
        break;
      }
      cp = (cp << 6) | (cc & 0x3F);
    }
    const bool overlong = (len == 2 && cp < 0x80) ||
                          (len == 3 && cp < 0x800) ||
                          (len == 4 && cp < 0x10000);
    if (!ok || overlong || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF) || cp < 0x20 || cp == 0x7f) {
      ++i;  // drop one byte and resynchronise
      continue;
    }
    out.append(in, i, len);
    i += len;
    ++chars;
  }
  return out;
}

// Plate text carried by a vehicle event as a tt:SimpleItem (cameras and
// plate-reading proxies put it in tt:Data as PlateNumber).
static std::string plate_from_event(const OnvifEvent& ev) {
  auto it = ev.data.find("PlateNumber");
  if (it == ev.data.end()) return {};
  return sanitize_utf8_text(it->second, /*max_chars=*/24);
}

// Optional country carried next to PlateNumber as a tt:SimpleItem.
static std::string plate_country_from_event(const OnvifEvent& ev) {
  auto it = ev.data.find("Country");
  if (it == ev.data.end()) return {};
  return sanitize_utf8_text(it->second, /*max_chars=*/24);
}

// Optional plate-reader confidence carried next to PlateNumber.  Accepts a
// 0..1 fraction ("0.93") or a percentage ("93", "93%"), and returns -1 when
// the item is absent or unparseable.
static int plate_confidence_from_event(const OnvifEvent& ev) {
  auto it = ev.data.find("Confidence");
  if (it == ev.data.end()) return -1;
  auto not_space = [](char c) {
    return c != ' ' && c != '\t' && c != '\r' && c != '\n';
  };
  std::string s = it->second;
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  bool percent = false;
  if (!s.empty() && s.back() == '%') {
    percent = true;
    s.pop_back();
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  }
  if (s.empty()) return -1;
  char* end = nullptr;
  errno = 0;
  const double value = std::strtod(s.c_str(), &end);
  if (end == s.c_str() || errno == ERANGE || !std::isfinite(value) ||
      value < 0) {
    return -1;
  }
  while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
  if (*end != '\0') return -1;
  // A bare 1 (or 1.0) is treated as a fraction, i.e. 100%; a camera that
  // reports integer percentages can send "1%" for one percent.
  const double scaled = (!percent && value <= 1.0) ? value * 100.0 : value;
  // Clamp before lround: a camera-supplied value far outside the scale
  // would overflow the integer conversion, whose result is unspecified.
  if (scaled >= 100.0) return 100;
  if (scaled <= 0.0) return 0;
  const int64_t rounded = static_cast<int64_t>(std::lround(scaled));
  return static_cast<int>(rounded);
}

}  // anonymous namespace

// ============================================================
// Snapshot fetch helpers (file-local)
// ============================================================
namespace {

static size_t curl_write_cb(void* data, size_t size, size_t nmemb, void* userp) {
  auto* buf = static_cast<std::vector<unsigned char>*>(userp);
  const size_t total = size * nmemb;
  const auto*  bytes = static_cast<unsigned char*>(data);
  buf->insert(buf->end(), bytes, bytes + total);
  return total;
}

// Single HTTP GET attempt with optional Basic/Digest auth.  Returns
// empty on any non-200 or transport error, and records the response
// code, or 0 when the request never got an answer.  Called by
// fetch_snapshot() which layers an anonymous-fallback retry on top.
static std::vector<unsigned char> fetch_snapshot_once(
    const std::string& url,
    const std::string& user,
    const std::string& password,
    bool insecure_tls,
    long* http_code) {  // NOLINT(runtime/int)
  *http_code = 0;
  std::vector<unsigned char> buf;
  CURL* curl = curl_easy_init();
  if (!curl) return buf;

  // An authenticated fetch gets 15 seconds: the camera has to challenge
  // for Digest and then encode a fresh JPEG, and a busy camera can need
  // just over ten seconds (seen on a Dahua on the dev router).  A dead
  // camera still fails fast on the 3-second connect timeout.
  const long timeout_sec = user.empty() ? 5L : 15L;  // NOLINT(runtime/int)
  curl_easy_setopt(curl, CURLOPT_URL,            url.c_str());
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT,        timeout_sec);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);  // NOLINT(runtime/int)
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL,       1L);
  // Cameras with a self-signed certificate fail verification before any
  // request is sent.  Opted-in cameras skip it for this request only.
  if (insecure_tls) {
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
  }
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,  curl_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA,      &buf);

  if (!user.empty()) {
    std::string userpwd = user + ":" + password;
    curl_easy_setopt(curl, CURLOPT_USERPWD,  userpwd.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH,  // NOLINT(runtime/int)
                     static_cast<long>(CURLAUTH_DIGEST | CURLAUTH_BASIC));  // NOLINT(runtime/int)
  }

  CURLcode rc = curl_easy_perform(curl);
  // A response code survives a transfer that failed after the status line
  // (a camera that answers 401 and then drops the connection), so query it
  // even when the transfer did not finish; that case still deserves the
  // anonymous retry that rescues corrupt stored credentials (#34).
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, http_code);
  if (rc == CURLE_OK) {
    if (*http_code != 200) {
      LOG(WARNING) << "[snapshot] HTTP " << *http_code << " from " << url
                   << (user.empty() ? " (anon)" : " (auth)");
      buf.clear();
    }
  } else {
    LOG(WARNING) << "[snapshot] curl error: " << curl_easy_strerror(rc)
                 << " for " << url;
    buf.clear();
  }

  curl_easy_cleanup(curl);
  return buf;
}

// Single HTTP GET against Protect's /api/... with an X-UserId header
// derived from @p user_id.  Populates @p http_code with the response
// code (0 on transport error).  Returns the response body or empty on
// any failure.
static std::vector<unsigned char> fetch_via_protect_once(
    const std::string& url,
    const std::string& user_id,
    long* http_code) {  // NOLINT(runtime/int)
  *http_code = 0;
  std::string buf;
  CURL* curl = curl_easy_init();
  if (!curl) return {};
  struct curl_slist* hdrs = nullptr;
  const std::string user_hdr = "X-UserId: " + user_id;
  hdrs = curl_slist_append(hdrs, user_hdr.c_str());
  hdrs = curl_slist_append(hdrs, "X-Source: unifi-os");
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);  // NOLINT(runtime/int)
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);  // NOLINT(runtime/int)
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
      +[](char* p, size_t s, size_t n, void* ud) -> size_t {
        static_cast<std::string*>(ud)->append(p, s * n);
        return s * n;
      });
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
  const CURLcode rc = curl_easy_perform(curl);
  if (rc == CURLE_OK)
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, http_code);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK) {
    LOG(WARNING) << "[snapshot] via-protect curl error: "
                 << curl_easy_strerror(rc) << " for " << url;
    return {};
  }
  return *http_code == 200
             ? std::vector<unsigned char>(buf.begin(), buf.end())
             : std::vector<unsigned char>{};
}

// GET Protect's /api/cameras/<id>/snapshot?ts=<ms> with X-UserId auth.
// Returns bytes on 200 or empty on failure.  On 401 asks the provider
// to re-discover the user_id and retries once -- matches
// motion_poller::fetch_camera_snapshot_at_ts.
static std::vector<unsigned char> fetch_via_protect(
    const std::string& base_url,
    onvif::ProtectUserIdProvider* provider,
    const std::string& cam_uuid,
    uint64_t ts_ms) {
  if (base_url.empty() || !provider || cam_uuid.empty()) return {};
  const std::string user_id = provider->current();
  if (user_id.empty()) return {};
  const std::string url = base_url + "/api/cameras/" + cam_uuid +
                          "/snapshot?ts=" + std::to_string(ts_ms);
  long http_code = 0;  // NOLINT(runtime/int)
  auto body = fetch_via_protect_once(url, user_id, &http_code);
  if (!body.empty()) return body;
  if (http_code == 401 && provider->try_refresh()) {
    LOG(INFO) << "[snapshot] via-protect 401; retrying after user_id refresh";
    body = fetch_via_protect_once(url, provider->current(), &http_code);
    if (!body.empty()) return body;
  }
  if (http_code != 0) {
    LOG(WARNING) << "[snapshot] via-protect HTTP " << http_code
                 << " from " << url;
  }
  return body;
}

// Fetch a camera snapshot with credentials, falling back to an
// unauthenticated GET when the camera answers with an HTTP status.
// Common on cameras whose HTTP snapshot endpoint accepts anonymous
// requests even though ONVIF requires WSSE, and rescues installs where
// Protect stored corrupt credentials (field-observed on issue #34:
// literal single-space username + password stored in
// cameras.thirdPartyCameraInfo).  A request that never got an answer
// (timeout, refused connection) is not retried: dropping the login
// cannot fix a network-level failure, and the camera is usually just
// slow, so a second wait only delays the event.
static std::vector<unsigned char> fetch_snapshot(const std::string& url,
                                                  const std::string& user,
                                                  const std::string& password,
                                                  bool insecure_tls) {
  long http_code = 0;  // NOLINT(runtime/int)
  std::vector<unsigned char> buf =
      fetch_snapshot_once(url, user, password, insecure_tls, &http_code);
  if (buf.empty() && !user.empty() && http_code != 0) {
    LOG(INFO) << "[snapshot] auth fetch of " << url
              << " failed; retrying anonymously";
    long anon_code = 0;  // NOLINT(runtime/int)
    buf = fetch_snapshot_once(url, "", "", insecure_tls, &anon_code);
    if (!buf.empty()) {
      LOG(INFO) << "[snapshot] anonymous fetch of " << url << " succeeded";
    }
  } else if (buf.empty() && !user.empty()) {
    LOG(INFO) << "[snapshot] auth fetch of " << url
              << " got no answer; not retrying anonymously";
  }
  return buf;
}

// Largest thumbnail-hook response accepted; anything bigger is aborted.
static constexpr size_t kMaxHookResponseBytes = 4 * 1024 * 1024;

static size_t hook_write_cb(void* data, size_t size, size_t nmemb,
                            void* userp) {
  auto* buf = static_cast<std::vector<unsigned char>*>(userp);
  const size_t n = size * nmemb;
  if (buf->size() + n > kMaxHookResponseBytes) return 0;  // abort transfer
  const auto* p = static_cast<const unsigned char*>(data);
  buf->insert(buf->end(), p, p + n);
  return n;
}

static bool jpeg_read_dimensions(const std::vector<unsigned char>& jpeg,
                                 int* w, int* h);

// POST @p jpeg to the external thumbnail hook and return the JPEG it
// answers with, or empty on any failure (timeout, non-200, not a JPEG).
// Context travels as X-* headers so the hook can tell cameras apart.
static std::vector<unsigned char> call_thumbnail_hook(
    const std::string& url, const std::vector<unsigned char>& jpeg,
    const std::string& camera_ip, const std::string& camera_mac,
    const std::string& object_type, const std::string& event_id,
    uint64_t ts_ms, int timeout_ms) {
  std::vector<unsigned char> out;
  CURL* curl = curl_easy_init();
  if (!curl) return out;
  struct curl_slist* hdrs = nullptr;
  const std::string h_ip   = "X-Camera-Ip: " + camera_ip;
  const std::string h_mac  = "X-Camera-Mac: " + camera_mac;
  const std::string h_type = "X-Object-Type: " + object_type;
  const std::string h_ev   = "X-Event-Id: " + event_id;
  const std::string h_ts   = "X-Event-Ts-Ms: " + std::to_string(ts_ms);
  hdrs = curl_slist_append(hdrs, "Content-Type: image/jpeg");
  hdrs = curl_slist_append(hdrs, "Expect:");
  hdrs = curl_slist_append(hdrs, h_ip.c_str());
  hdrs = curl_slist_append(hdrs, h_mac.c_str());
  hdrs = curl_slist_append(hdrs, h_type.c_str());
  hdrs = curl_slist_append(hdrs, h_ev.c_str());
  hdrs = curl_slist_append(hdrs, h_ts.c_str());
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, jpeg.data());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                   static_cast<curl_off_t>(jpeg.size()));
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                   static_cast<long>(timeout_ms));  // NOLINT(runtime/int)
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500  // 7.85.0
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                   static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));  // NOLINT(runtime/int)
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                   static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));  // NOLINT(runtime/int)
#endif
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, hook_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
  const CURLcode rc = curl_easy_perform(curl);
  long http_code = 0;  // NOLINT(runtime/int)
  if (rc == CURLE_OK)
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK) {
    LOG(WARNING) << '[' << camera_ip << "] thumbnail hook error: "
                 << (rc == CURLE_WRITE_ERROR
                         ? "response larger than 4 MB"
                         : curl_easy_strerror(rc));
    return {};
  }
  int w = 0;
  int h = 0;
  if (http_code != 200 || out.size() < 4 || out[0] != 0xFF ||
      out[1] != 0xD8 || !jpeg_read_dimensions(out, &w, &h) || w <= 0 ||
      h <= 0) {
    LOG(WARNING) << '[' << camera_ip << "] thumbnail hook declined (HTTP "
                 << http_code << ", " << out.size() << " bytes); using the "
                 << "built-in thumbnail";
    return {};
  }
  return out;
}

// JPEG error manager for header-only dimension reads.
struct JpegDimErr {
  jpeg_error_mgr base;  // must be first
  bool           fatal;
};

static void jpeg_dim_err_exit(j_common_ptr cinfo) {
  reinterpret_cast<JpegDimErr*>(cinfo->err)->fatal = true;
}
static void jpeg_dim_out_msg(j_common_ptr /*cinfo*/) {}

// Read JPEG image dimensions from header only (no full decompress).
// Returns false on error.
static bool jpeg_read_dimensions(const std::vector<unsigned char>& data,
                                  int* out_w, int* out_h) {
  JpegDimErr err{};
  err.fatal = false;
  jpeg_decompress_struct info{};
  info.err = jpeg_std_error(&err.base);
  err.base.error_exit     = jpeg_dim_err_exit;
  err.base.output_message = jpeg_dim_out_msg;
  jpeg_create_decompress(&info);
  jpeg_mem_src(&info,
               const_cast<unsigned char*>(
                   reinterpret_cast<const unsigned char*>(data.data())),
               static_cast<unsigned long>(data.size()));  // NOLINT(runtime/int)
  jpeg_read_header(&info, TRUE);
  *out_w = static_cast<int>(info.image_width);
  *out_h = static_cast<int>(info.image_height);
  jpeg_destroy_decompress(&info);
  return !err.fatal && *out_w > 0 && *out_h > 0;
}

}  // anonymous namespace

namespace detection_recorder_internal {

std::string pg_text_array(const std::vector<std::string>& items) {
  std::string out = "{";
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out += ',';
    out += '"';
    for (char c : items[i]) {
      if (c == '"' || c == '\\') out += '\\';
      out += c;
    }
    out += '"';
  }
  out += '}';
  return out;
}

bool insert_detection_labels(PGconn* conn,
                             const std::string& event_id,
                             const std::string& event_row_id,
                             const std::string& object_row_id,
                             const std::string& object_id,
                             const std::vector<std::string>& label_names,
                             const std::string& now_str) {
  std::vector<std::string> label_ids;
  label_ids.reserve(label_names.size());
  for (std::size_t i = 0; i < label_names.size(); ++i)
    label_ids.push_back(util::generate_uuid());
  const std::string names = pg_text_array(label_names);
  const std::string ids = pg_text_array(label_ids);
  const char* params[] = {
    event_id.c_str(), event_row_id.c_str(), object_row_id.c_str(),
    object_id.c_str(), names.c_str(), ids.c_str(), now_str.c_str()
  };
  // One statement resolves the label names -- inserting the missing ones,
  // the way Protect's createLabels does -- and writes the rows, so a label
  // that Protect's cleanupLabels deleted since the last detection is
  // created again instead of being referred to by a stale lid.  Names that
  // already exist are filtered out before the INSERT so they do not use
  // up lid sequence values.  ON CONFLICT DO NOTHING on detectionLabels
  // leaves an existing event-level row alone (one per event).
  PGresult* res = onvif::pg::ExecParamsWithTimeout(conn, -1,
    "WITH input(name, id) AS ("
    "  SELECT * FROM unnest($5::text[], $6::text[])"
    "), inserted AS ("
    "  INSERT INTO labels (id, name, \"createdAt\", \"updatedAt\")"
    "  SELECT i.id, i.name, $7::timestamptz, $7::timestamptz FROM input i"
    "   WHERE NOT EXISTS (SELECT 1 FROM labels l WHERE l.name = i.name)"
    "  ON CONFLICT (name) DO NOTHING"
    "  RETURNING lid, name"
    "), resolved AS ("
    "  SELECT array_agg(lid::int ORDER BY lid) AS lids FROM ("
    "    SELECT lid FROM inserted"
    "    UNION"
    "    SELECT l.lid FROM labels l JOIN input i ON i.name = l.name"
    "     WHERE NOT EXISTS (SELECT 1 FROM inserted n WHERE n.name = l.name)"
    "  ) found"
    ")"
    " INSERT INTO \"detectionLabels\""
    "  (id, \"eventId\", \"objectId\", labels, \"createdAt\", \"updatedAt\")"
    " SELECT r.id, $1, r.object_id, resolved.lids,"
    "        $7::timestamptz, $7::timestamptz"
    "   FROM resolved,"
    "        (VALUES ($2::text, NULL::text), ($3::text, $4::text))"
    "          AS r(id, object_id)"
    "  WHERE r.id <> '' AND resolved.lids IS NOT NULL"
    " ON CONFLICT DO NOTHING",
    7, nullptr, params, nullptr, nullptr, 0);
  const bool ok = PQresultStatus(res) == PGRES_COMMAND_OK;
  if (!ok) {
    const char* msg = res ? PQresultErrorMessage(res) : nullptr;
    LOG(ERROR) << "[pg] detectionLabels insert failed: "
               << ((msg && *msg) ? msg : PQerrorMessage(conn));
  }
  PQclear(res);
  return ok;
}

bool append_event_label(PGconn* conn,
                        const std::string& event_id,
                        const std::string& label_name,
                        const std::string& now_str) {
  const std::string label_id = util::generate_uuid();
  const char* params[] = {
    event_id.c_str(), label_name.c_str(), label_id.c_str(),
    now_str.c_str()
  };
  // Resolve (creating when missing) the lid, then add it to the event's
  // own label row.  insert_detection_labels cannot do this: its
  // ON CONFLICT DO NOTHING drops a second event-level row rather than
  // extending the first.
  PGresult* res = onvif::pg::ExecParamsWithTimeout(conn, -1,
    "WITH input(name, id) AS ("
    "  SELECT $2::text, $3::text"
    "), inserted AS ("
    "  INSERT INTO labels (id, name, \"createdAt\", \"updatedAt\")"
    "  SELECT i.id, i.name, $4::timestamptz, $4::timestamptz FROM input i"
    "   WHERE NOT EXISTS (SELECT 1 FROM labels l WHERE l.name = i.name)"
    "  ON CONFLICT (name) DO NOTHING"
    "  RETURNING lid, name"
    "), lid AS ("
    "  SELECT lid FROM inserted"
    "  UNION"
    "  SELECT l.lid FROM labels l JOIN input i ON i.name = l.name"
    "   WHERE NOT EXISTS (SELECT 1 FROM inserted n WHERE n.name = l.name)"
    "  LIMIT 1"
    ")"
    " UPDATE \"detectionLabels\""
    "   SET labels = labels || ARRAY[(SELECT x.lid::int FROM lid x)],"
    "       \"updatedAt\" = $4::timestamptz"
    " WHERE \"eventId\" = $1 AND \"objectId\" IS NULL"
    "   AND NOT (labels @> ARRAY[(SELECT x.lid::int FROM lid x)])",
    4, nullptr, params, nullptr, nullptr, 0);
  const bool ok = PQresultStatus(res) == PGRES_COMMAND_OK;
  if (!ok) {
    const char* msg = res ? PQresultErrorMessage(res) : nullptr;
    LOG(ERROR) << "[pg] event label append failed: "
               << ((msg && *msg) ? msg : PQerrorMessage(conn));
  }
  PQclear(res);
  return ok;
}

bool update_event_plate(PGconn* conn,
                        const std::string& event_id,
                        const std::string& metadata,
                        const std::string& now_str) {
  const char* params[] = {
    event_id.c_str(),
    metadata.empty() ? nullptr : metadata.c_str(),
    now_str.c_str(),
  };
  // The class list gains licensePlate once per event; the plate object's
  // detectedAreas / detectedThumbnails entries are appended to the
  // existing metadata.  An empty metadata keeps the column as it is, the
  // way insert_event's sparse path does.
  //
  // `||` and `->` share precedence and associate left to right, so each
  // concatenation needs both operands completed first: `a || b -> 'key'`
  // would parse as `(a || b) -> 'key'`, and a text key on an array is
  // NULL, which jsonb_set would propagate into the whole column.
  PGresult* res = onvif::pg::ExecParamsWithTimeout(conn, -1,
    "UPDATE events SET"
    "  \"smartDetectTypes\" = CASE"
    "    WHEN \"smartDetectTypes\"::jsonb ? 'licensePlate'"
    "    THEN \"smartDetectTypes\""
    "    ELSE (\"smartDetectTypes\"::jsonb"
    "          || '[\"licensePlate\"]'::jsonb)::json"
    "  END,"
    "  metadata = CASE WHEN $2::text IS NULL THEN metadata ELSE"
    "    jsonb_set(jsonb_set(COALESCE(metadata::jsonb, '{}'::jsonb),"
    "      '{detectedAreas}',"
    "      COALESCE(metadata::jsonb->'detectedAreas','[]'::jsonb)"
    "        || COALESCE($2::jsonb->'detectedAreas','[]'::jsonb), true),"
    "      '{detectedThumbnails}',"
    "      COALESCE(metadata::jsonb->'detectedThumbnails','[]'::jsonb)"
    "        || COALESCE($2::jsonb->'detectedThumbnails','[]'::jsonb), true)"
    "      ::json"
    "  END,"
    "  \"updatedAt\" = $3"
    " WHERE id = $1"
    "   AND NOT (\"smartDetectTypes\"::jsonb ? 'licensePlate')"
    " RETURNING id",
    3, nullptr, params, nullptr, nullptr, 0);
  const ExecStatusType st = PQresultStatus(res);
  if (st != PGRES_TUPLES_OK) {
    const char* msg = res ? PQresultErrorMessage(res) : nullptr;
    LOG(ERROR) << "[pg] event plate update failed: "
               << ((msg && *msg) ? msg : PQerrorMessage(conn));
    PQclear(res);
    return false;
  }
  const bool gained = PQntuples(res) > 0;
  PQclear(res);
  if (gained &&
      !append_event_label(conn, event_id, "smartDetectType:licensePlate",
                          now_str)) {
    LOG(WARNING) << "[pg] event " << event_id
                 << " gained licensePlate but its event-level label did not";
  }
  return gained;
}

}  // namespace detection_recorder_internal

// ============================================================
// PostgreSQL backend
// ============================================================
namespace {

struct PgBackend final : DetectionRecorder::IDbBackend {
  PGconn* conn_{nullptr};

  // Camera IP -> Protect database UUID and MAC.  Populated by register_camera()
  // before the listener starts, then read-only.
  std::map<std::string, std::string> ip_to_id_;
  std::map<std::string, std::string> ip_to_mac_;
  bool use_msr_thumb_ids_{false};

  // Spaces out reconnect attempts while the database is down and keeps
  // the journal to a few lines per outage.
  onvif::pg::ReconnectGate reconnect_{
      "pg", detection_recorder_internal::kReconnectBaseMs,
      detection_recorder_internal::kReconnectMaxMs};

  static absl::StatusOr<std::unique_ptr<PgBackend>> Create(
      const std::string& conninfo) {
    auto b = std::make_unique<PgBackend>(conninfo);
    if (!b->conn_) {
      return absl::InternalError("PostgreSQL connect failed");
    }
    return b;
  }

  explicit PgBackend(const std::string& conninfo) {
    conn_ = PQconnectdb(conninfo.c_str());
    if (PQstatus(conn_) != CONNECTION_OK) {
      PQfinish(conn_);
      conn_ = nullptr;
    }
  }

  ~PgBackend() override {
    if (conn_) PQfinish(conn_);
  }

  // Verify the expected tables are accessible.  The schema already exists
  // in UniFi Protect's database -- we never try to create it.
  absl::Status create_schema() override {
    PGresult* res = onvif::pg::ExecWithTimeout(conn_, -1,
      "SELECT 1 FROM events LIMIT 0;"
      "SELECT 1 FROM \"smartDetectObjects\" LIMIT 0;"
      "SELECT 1 FROM \"smartDetectRaws\" LIMIT 0;"
      "SELECT 1 FROM thumbnails LIMIT 0;");
    ExecStatusType st = PQresultStatus(res);
    if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK) {
      std::string msg = PQresultErrorMessage(res);
      PQclear(res);
      return absl::InternalError("PostgreSQL table check failed: " + msg);
    }
    PQclear(res);
    return absl::OkStatus();
  }

  void register_camera(const std::string& ip,
                       const std::string& id,
                       const std::string& mac) override {
    if (!id.empty())  ip_to_id_[ip]  = id;
    if (!mac.empty()) ip_to_mac_[ip] = mac;
  }

  void set_use_msr_thumbnail_ids(bool use_msr) override {
    use_msr_thumb_ids_ = use_msr;
  }

  std::string make_thumbnail_id(const std::string& camera_ip,
                                uint64_t           ts_ms) override {
    if (use_msr_thumb_ids_) {
      auto it = ip_to_mac_.find(camera_ip);
      if (it != ip_to_mac_.end() && !it->second.empty())
        return util::make_msr_thumbnail_id(it->second, ts_ms);
    }
    return util::generate_24hex_id();
  }

  bool needs_snapshot() const override { return true; }

  // Look up camera UUID; falls back to the IP string if not registered
  // (prevents a crash while still giving a diagnostic clue in the DB).
  const std::string& camera_id(const std::string& ip) const {
    auto it = ip_to_id_.find(ip);
    return (it != ip_to_id_.end()) ? it->second : ip;
  }

  // Restore a broken connection when an attempt is due.  Called before
  // every query; returns whether the connection is usable.  While it is
  // not, the query is skipped -- it could only fail -- and the gate keeps
  // reconnect attempts and log lines to a few per outage.
  bool maybe_reconnect() { return reconnect_.ensure(conn_); }

  // Return the best available error string for a failed query.
  const char* pg_errmsg(PGresult* res) const {
    // PQresultErrorMessage is empty for connection-drop failures;
    // fall back to the connection-level error string.
    const char* msg = res ? PQresultErrorMessage(res) : nullptr;
    return (msg && *msg) ? msg : PQerrorMessage(conn_);
  }

  // Execute a no-parameter DELETE and return the row count; logs on failure.
  // Returns -1 on error so callers can detect failure.
  int exec_purge(const char* sql, const char* label) {
    if (!maybe_reconnect()) return -1;
    PGresult* res = onvif::pg::ExecWithTimeout(conn_, -1, sql);
    int deleted = 0;
    if (PQresultStatus(res) == PGRES_COMMAND_OK) {
      const char* tag = PQcmdTuples(res);
      if (tag && *tag) deleted = std::atoi(tag);
    } else {
      LOG(ERROR) << "[pg] " << label << " failed: " << pg_errmsg(res);
      PQclear(res);
      return -1;
    }
    PQclear(res);
    return deleted;
  }

  // Transaction helpers.
  bool begin_txn() {
    PGresult* r = onvif::pg::ExecWithTimeout(conn_, -1, "BEGIN");
    bool ok = PQresultStatus(r) == PGRES_COMMAND_OK;
    if (!ok) LOG(ERROR) << "[pg] BEGIN failed: " << pg_errmsg(r);
    PQclear(r);
    return ok;
  }
  bool commit_txn() {
    PGresult* r = onvif::pg::ExecWithTimeout(conn_, -1, "COMMIT");
    bool ok = PQresultStatus(r) == PGRES_COMMAND_OK;
    if (!ok) LOG(ERROR) << "[pg] COMMIT failed: " << pg_errmsg(r);
    PQclear(r);
    return ok;
  }
  void rollback_txn() {
    PGresult* r = onvif::pg::ExecWithTimeout(conn_, -1, "ROLLBACK");
    if (PQresultStatus(r) != PGRES_COMMAND_OK)
      LOG(ERROR) << "[pg] ROLLBACK failed: " << pg_errmsg(r);
    PQclear(r);
  }

  // Execute a parameterized DML statement; logs errors to stderr (non-fatal).
  void exec_params(const char*        sql,
                   int                nparams,
                   const char* const* params,
                   const int*         lengths = nullptr,
                   const int*         formats = nullptr) {
    if (!maybe_reconnect()) return;
    PGresult* res = onvif::pg::ExecParamsWithTimeout(conn_, -1, sql, nparams, nullptr,
                                 params, lengths, formats, 0);
    ExecStatusType st = PQresultStatus(res);
    if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK)
      LOG(ERROR) << "[pg] query failed: " << pg_errmsg(res);
    PQclear(res);
  }

  void insert_event(const std::string& id,
                    uint64_t           ts_ms,
                    const std::string& camera_ip,
                    const std::string& sdt_json,
                    const std::string& thumb_id,
                    const std::string& now_str,
                    const std::string& metadata = "",
                    const std::string& thumb_fullfov_id = "") override {
    const std::string& cam_id = camera_id(camera_ip);
    const std::string  ts     = std::to_string(ts_ms);

    // Legacy sparse path: hardcoded "source" marker only.  Triggered when
    // protect_version < 7.1.0 (the caller passes metadata="").  The
    // marker is what coalesce_history + the orphan-purge routines key on
    // to identify our writes among Protect's own.
    if (metadata.empty()) {
      const char* params[] = {
        id.c_str(), ts.c_str(), cam_id.c_str(),
        sdt_json.c_str(), thumb_id.c_str(), now_str.c_str(), now_str.c_str()
      };
      exec_params(
        "INSERT INTO events"
        " (id, type, start, \"cameraId\", score, \"smartDetectTypes\","
        "  metadata, locked, \"thumbnailId\", \"createdAt\", \"updatedAt\")"
        " VALUES ($1, 'smartDetectZone', $2::bigint, $3, 100, $4::json,"
        "         '{\"source\":\"onvif-recorder\"}'::json, false, $5, $6, $7)",
        7, params);
      return;
    }

    // Rich path (Protect 7.1+): caller supplies the full metadata JSON.
    // The "source" marker is still embedded inside the metadata so our
    // orphan-purge / coalesce-history queries continue to identify our
    // writes -- event_enricher::BuildEnrichedMetadata is responsible for
    // including it.  thumbnailFullfovId may be empty (NULL column) when
    // we lack a full-FOV crop; otherwise it points at an MSR-format id.
    const std::string fullfov_or_null = thumb_fullfov_id;  // may be empty -> NULL
    const char* params[] = {
      id.c_str(), ts.c_str(), cam_id.c_str(),
      sdt_json.c_str(), thumb_id.c_str(), now_str.c_str(), now_str.c_str(),
      metadata.c_str(),
      fullfov_or_null.empty() ? nullptr : fullfov_or_null.c_str(),
    };
    exec_params(
      "INSERT INTO events"
      " (id, type, start, \"cameraId\", score, \"smartDetectTypes\","
      "  metadata, locked, \"thumbnailId\", \"createdAt\", \"updatedAt\","
      "  \"thumbnailFullfovId\")"
      " VALUES ($1, 'smartDetectZone', $2::bigint, $3, 100, $4::json,"
      "         $8::json, false, $5, $6, $7, $9)",
      9, params);
  }

  void insert_ring_event(const std::string& id,
                         uint64_t           start_ms,
                         uint64_t           end_ms,
                         const std::string& camera_ip,
                         const std::string& thumb_id,
                         const std::string& now_str) override {
    const std::string& cam_id = camera_id(camera_ip);
    const std::string  start  = std::to_string(start_ms);
    const std::string  end    = std::to_string(end_ms);
    const char* params[] = {
      id.c_str(), start.c_str(), end.c_str(), cam_id.c_str(),
      thumb_id.c_str(), now_str.c_str(), now_str.c_str()
    };
    // Same shape as Protect's own ring rows: no smart-detect types, score 0.
    // The source marker identifies the row as ours; the orphan purges and
    // coalescing only touch smartDetectZone rows, so they leave it alone.
    exec_params(
      "INSERT INTO events"
      " (id, type, start, \"end\", \"cameraId\", score, \"smartDetectTypes\","
      "  metadata, locked, \"thumbnailId\", \"createdAt\", \"updatedAt\")"
      " VALUES ($1, 'ring', $2::bigint, $3::bigint, $4, 0, '[]'::json,"
      "         '{\"source\":\"onvif-recorder\"}'::json, false, $5, $6, $7)",
      7, params);
  }

  void insert_smart_detect_object_area(
      const std::string& id,
      const std::string& sdo_id,
      int bbox_x1, int bbox_y1, int bbox_x2, int bbox_y2,
      uint64_t detected_at_ms,
      uint64_t last_seen_ms,
      const std::string& now_str) override {
    // TODO: derive areaIndexes from bbox intersection with the 12x10 grid,
    // not the full grid as we do here.  Until then we use full coverage so
    // the UI's "show areas" overlay renders (and the on-disk shape matches
    // event_enricher's synthesised output).
    const std::string area_idx = onvif::enricher::FullGridAreaIndexesSqlArray();
    const std::string x1 = std::to_string(bbox_x1);
    const std::string y1 = std::to_string(bbox_y1);
    const std::string x2 = std::to_string(bbox_x2);
    const std::string y2 = std::to_string(bbox_y2);
    const std::string da = std::to_string(detected_at_ms);
    const std::string la = std::to_string(last_seen_ms);
    (void)now_str;  // smartDetectObjectAreas has no createdAt/updatedAt cols.
    const char* params[] = {
      id.c_str(), sdo_id.c_str(),
      x1.c_str(), y1.c_str(), x2.c_str(), y2.c_str(),
      da.c_str(), la.c_str(),
    };
    // Embed the areaIndexes literal directly (it's a constant ARRAY[...]::int[]).
    const std::string sql =
        "INSERT INTO \"smartDetectObjectAreas\""
        " (id, \"smartDetectObjectId\", \"areaIndexes\","
        "  \"boundingX1\", \"boundingY1\", \"boundingX2\", \"boundingY2\","
        "  \"detectedAt\", \"lastSeenAt\")"
        " VALUES ($1, $2, " + area_idx + ", "
        " $3::bigint, $4::bigint, $5::bigint, $6::bigint,"
        " $7::bigint, $8::bigint)"
        " ON CONFLICT (id) DO NOTHING";
    // Best effort: the row only drives the UI's "show areas" overlay.  A
    // short timeout keeps a stalled insert from holding up the detection,
    // and the gate stops retrying while inserts are timing out.
    auto& gate = onvif::pg::AreaInsertGate();
    if (!gate.allowed()) return;
    if (!maybe_reconnect()) return;
    PGresult* res = onvif::pg::ExecParamsWithTimeout(
        conn_, onvif::pg::kBestEffortTimeoutMs, sql.c_str(), 8, nullptr,
        params, nullptr, nullptr, 0);
    gate.record(res == nullptr);
    if (res != nullptr && PQresultStatus(res) != PGRES_COMMAND_OK)
      LOG(WARNING) << "[pg] area insert failed: " << pg_errmsg(res);
    PQclear(res);
  }

  void insert_sdo(const std::string& id,
                  const std::string& event_id,
                  const std::string& thumb_id,
                  const std::string& camera_ip,
                  const std::string& obj_type,
                  const std::string& attributes,
                  uint64_t           ts_ms,
                  const std::string& now_str) override {
    const std::string& cam_id = camera_id(camera_ip);
    const std::string  ts     = std::to_string(ts_ms);
    const char* params[] = {
      id.c_str(), event_id.c_str(), thumb_id.c_str(), cam_id.c_str(),
      obj_type.c_str(), attributes.c_str(), ts.c_str(),
      now_str.c_str(), now_str.c_str()
    };
    exec_params(
      "INSERT INTO \"smartDetectObjects\""
      " (id, \"eventId\", \"thumbnailId\", \"cameraId\", type, attributes,"
      "  \"detectedAt\", metadata, \"createdAt\", \"updatedAt\")"
      " VALUES ($1, $2, $3, $4, $5, $6::json, $7::bigint,"
      "         '{}'::jsonb, $8, $9)",
      9, params);
  }

  void update_event_end(const std::string& event_id,
                        uint64_t           end_ms,
                        const std::string& now_str) override {
    const std::string ts = std::to_string(end_ms);
    const char* params[] = { ts.c_str(), now_str.c_str(), event_id.c_str() };
    exec_params(
      "UPDATE events SET \"end\" = $1::bigint, \"updatedAt\" = $2 WHERE id = $3",
      3, params);
  }

  bool add_event_plate(const std::string& event_id,
                       const std::string& metadata,
                       const std::string& now_str) override {
    if (!maybe_reconnect()) return false;
    return detection_recorder_internal::update_event_plate(
        conn_, event_id, metadata, now_str);
  }

  // Insert JPEG thumbnail directly into Protect's thumbnails table.
  // Protect serves 24-char thumbnailIds from this table (not via msp TCP).
  void insert_smart_detect_raw(const std::string& id,
                               const std::string& camera_ip,
                               uint64_t           ts_ms,
                               const std::string& obj_type,
                               const std::string& plate,
                               const std::string& now_str) override {
    const std::string& cam_id = camera_id(camera_ip);
    const std::string  ts = std::to_string(ts_ms);
    // Minimal payload matching the Protect smartDetectRaws schema.
    // coord [-1,-1,-1,-1] signals "no pixel-space bounding box available".
    const std::string payload =
        std::string("{")
        + "\"attributesForTracks\":null,"
        + "\"clockStream\":" + ts + ","
        + "\"clockStreamRate\":1000,"
        + "\"clockWall\":" + ts + ","
        + "\"descriptors\":[{"
        + "\"attributes\":null,"
        + "\"confidence\":75,"
        + "\"coord\":[-1.0,-1.0,-1.0,-1.0],"
        + "\"coord3d\":[-1.0,-1.0],"
        + "\"depth\":null,"
        + "\"duration\":0,"
        + "\"firstShownTimeMs\":" + ts + ","
        + "\"id\":\"1\","
        + "\"idleSinceTimeMs\":" + ts + ","
        + "\"licensePlate\":"
        + (plate.empty() ? std::string("null") : util::json_str(plate)) + ","
        + "\"lines\":[],"
        + "\"loiterZones\":[],"
        + "\"matchedId\":null,"
        + "\"name\":\"\","
        + "\"objectType\":\"" + obj_type + "\","
        + "\"speed\":null,"
        + "\"stationary\":false,"
        + "\"timestamp\":" + ts + ","
        + "\"zones\":[]"
        + "}],"
        + "\"edgeType\":\"none\","
        + "\"linesStatus\":null,"
        + "\"loiterZonesStatus\":null,"
        + "\"smartDetectSnapshotFullFoV\":\"\","
        + "\"smartDetectSnapshots\":null,"
        + "\"tamperStatus\":null,"
        + "\"trackerIdAttrMap\":null,"
        + "\"zonesStatus\":{}"
        + "}";
    const char* params[] = {
      id.c_str(), cam_id.c_str(), payload.c_str(),
      ts.c_str(), now_str.c_str(), now_str.c_str()
    };
    exec_params(
      "INSERT INTO \"smartDetectRaws\""
      " (id, \"cameraId\", payload, timestamp, \"createdAt\", \"updatedAt\")"
      " VALUES ($1, $2, $3::json, $4::bigint, $5, $6)",
      6, params);
  }

  // Insert one row into smartDetectTracks.  Required for the iOS
  // app's Find Anything filter to surface our events alongside native
  // first-party smart-detect events.  Payload mirrors the array of
  // track samples Protect itself writes; we only have one sample per
  // event so the array carries a single entry with [-1,-1,-1,-1] as
  // the unknown-bbox sentinel.
  void insert_smart_detect_track(const std::string& id,
                                  const std::string& event_id,
                                  const std::string& camera_ip,
                                  uint64_t           start_ms,
                                  uint64_t           end_ms,
                                  const std::string& obj_type,
                                  const std::string& plate,
                                  int                confidence,
                                  const std::string& now_str) override {
    const std::string& cam_id  = camera_id(camera_ip);
    const uint64_t duration_sec =
        (end_ms > start_ms) ? (end_ms - start_ms) / 1000 : 0;
    const std::string start_str = std::to_string(start_ms);
    const std::string end_str   = std::to_string(end_ms);
    const std::string conf_str  = std::to_string(confidence);
    const std::string dur_str   = std::to_string(duration_sec);
    const std::string payload =
        std::string("[{")
        + "\"attributes\":null,"
        + "\"confidence\":" + conf_str + ","
        + "\"coord\":[-1.0,-1.0,-1.0,-1.0],"
        + "\"coord3d\":[-1.0,-1.0],"
        + "\"depth\":null,"
        + "\"duration\":" + dur_str + ","
        + "\"firstShownTimeMs\":" + start_str + ","
        + "\"id\":\"1\","
        + "\"idleSinceTimeMs\":0,"
        + "\"licensePlate\":"
        + (plate.empty() ? std::string("null") : util::json_str(plate)) + ","
        + "\"lines\":[],"
        + "\"loiterZones\":[],"
        + "\"matchedId\":null,"
        + "\"name\":\"\","
        + "\"objectType\":\"" + obj_type + "\","
        + "\"speed\":null,"
        + "\"stationary\":false,"
        + "\"timestamp\":" + end_str + ","
        + "\"zones\":[]"
        + "}]";
    const char* params[] = {
      id.c_str(), event_id.c_str(), cam_id.c_str(),
      payload.c_str(), now_str.c_str(), now_str.c_str()
    };
    exec_params(
      "INSERT INTO \"smartDetectTracks\""
      " (id, \"eventId\", \"cameraId\", payload,"
      "  \"createdAt\", \"updatedAt\")"
      " VALUES ($1, $2, $3, $4::json, $5, $6)",
      6, params);
  }

  void insert_detection_labels(const std::string&              event_id,
                               const std::string&              object_id,
                               bool                            event_level,
                               const std::vector<std::string>& label_names,
                               const std::string&              now_str) override {
    if (label_names.empty()) return;
    if (!maybe_reconnect()) return;
    detection_recorder_internal::insert_detection_labels(
        conn_, event_id, event_level ? util::generate_uuid() : std::string(),
        object_id.empty() ? std::string() : util::generate_uuid(), object_id,
        label_names, now_str);
  }

  std::vector<IDbBackend::EventSummary> query_recent_events(int days) override {
    if (!maybe_reconnect()) return {};
    const uint64_t since_ms =
        util::now_ms() - static_cast<uint64_t>(days) * 86400000ULL;
    const std::string since_str = std::to_string(since_ms);
    const char* params[] = { since_str.c_str() };
    PGresult* res = onvif::pg::ExecParamsWithTimeout(conn_, -1,
      "SELECT e.id, e.\"cameraId\", e.\"smartDetectTypes\"::text, e.start, e.\"end\""
      " FROM events e"
      " JOIN cameras c ON c.id = e.\"cameraId\""
      "   AND (c.\"isThirdPartyCamera\" = true"
      "        OR (e.metadata::jsonb->>'source') = 'onvif-recorder')"
      " WHERE e.type = 'smartDetectZone'"
      "   AND e.\"end\" IS NOT NULL"
      "   AND e.start >= $1::bigint"
      " ORDER BY e.\"cameraId\", e.\"smartDetectTypes\"::text, e.start",
      1, nullptr, params, nullptr, nullptr, 0);
    std::vector<IDbBackend::EventSummary> result;
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
      LOG(ERROR) << "[pg] query_recent_events failed: " << pg_errmsg(res);
      PQclear(res);
      return result;
    }
    const int n = PQntuples(res);
    result.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
      IDbBackend::EventSummary e;
      e.id        = PQgetvalue(res, i, 0);
      e.camera_id = PQgetvalue(res, i, 1);
      e.sdt_json  = PQgetvalue(res, i, 2);
      e.start_ms  =
          static_cast<uint64_t>(std::stoull(PQgetvalue(res, i, 3)));
      e.end_ms    =
          static_cast<uint64_t>(std::stoull(PQgetvalue(res, i, 4)));
      result.push_back(std::move(e));
    }
    PQclear(res);
    return result;
  }

  void coalesce_events(const std::string& into_id,
                        uint64_t           new_end_ms,
                        const std::string& from_id,
                        const std::string& now_str) override {
    // Extend the surviving event's end time.
    update_event_end(into_id, new_end_ms, now_str);
    // Delete dependent rows and the merged event itself.
    // smartDetectRaws has no eventId column; delete by matching cameraId and
    // timestamp range against the event row before it is removed.
    const char* p[] = { from_id.c_str() };
    exec_params(
        "DELETE FROM \"smartDetectRaws\" sdr"
        " USING events e"
        " WHERE e.id = $1"
        "   AND sdr.\"cameraId\" = e.\"cameraId\""
        "   AND sdr.timestamp >= e.start"
        "   AND sdr.timestamp <= e.\"end\"",
        1, p);
    exec_params(
        "DELETE FROM thumbnails WHERE \"eventId\" = $1", 1, p);
    exec_params(
        "DELETE FROM \"smartDetectObjects\" WHERE \"eventId\" = $1", 1, p);
    exec_params(
        "DELETE FROM \"detectionLabels\" WHERE \"eventId\" = $1", 1, p);
    exec_params(
        "DELETE FROM events WHERE id = $1", 1, p);
  }

  // Orphan purges are bounded to the last kPurgeWindowDays.  Without a
  // bound this scanned every smartDetectRaws row ever written and
  // evaluated an unindexed metadata::jsonb->>'source' extract per row,
  // which reliably blew the 60 s statement budget on busy consoles
  // (issue #34 -- gleep52's dump logs this exact timeout on every
  // start-up, so the purge never actually ran).  Orphans are created by
  // our own coalesce/delete paths, so anything older than the window was
  // already handled by a previous run.
  static constexpr int kPurgeWindowDays = 7;

  int purge_orphaned_smart_detect_raws() override {
    return exec_purge(
        "DELETE FROM \"smartDetectRaws\" sdr"
        " USING cameras c"
        " WHERE c.id = sdr.\"cameraId\""
        "   AND sdr.timestamp > ("
        "       extract(epoch from now()) * 1000"
        "       - 7 * 86400000)::bigint"
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR EXISTS ("
        "          SELECT 1 FROM events em"
        "          WHERE em.\"cameraId\" = sdr.\"cameraId\""
        "            AND (em.metadata::jsonb->>'source') = 'onvif-recorder'"
        "          LIMIT 1"
        "        ))"
        "   AND NOT EXISTS ("
        "       SELECT 1 FROM events e"
        "       WHERE e.\"cameraId\" = sdr.\"cameraId\""
        "         AND e.type = 'smartDetectZone'"
        "         AND e.start <= sdr.timestamp"
        "         AND (e.\"end\" IS NULL OR e.\"end\" >= sdr.timestamp)"
        "   )",
        "purge_orphaned_smart_detect_raws");
  }

  int purge_orphaned_thumbnails() override {
    return exec_purge(
        "DELETE FROM thumbnails t"
        " USING cameras c"
        " WHERE c.id = t.\"cameraId\""
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR EXISTS ("
        "          SELECT 1 FROM events em"
        "          WHERE em.\"cameraId\" = t.\"cameraId\""
        "            AND (em.metadata::jsonb->>'source') = 'onvif-recorder'"
        "          LIMIT 1"
        "        ))"
        "   AND NOT EXISTS ("
        "       SELECT 1 FROM events e WHERE e.id = t.\"eventId\""
        "   )",
        "purge_orphaned_thumbnails");
  }

  int purge_orphaned_smart_detect_objects() override {
    return exec_purge(
        "DELETE FROM \"smartDetectObjects\" o"
        " USING cameras c"
        " WHERE c.id = o.\"cameraId\""
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR EXISTS ("
        "          SELECT 1 FROM events em"
        "          WHERE em.\"cameraId\" = o.\"cameraId\""
        "            AND (em.metadata::jsonb->>'source') = 'onvif-recorder'"
        "          LIMIT 1"
        "        ))"
        "   AND NOT EXISTS ("
        "       SELECT 1 FROM events e WHERE e.id = o.\"eventId\""
        "   )",
        "purge_orphaned_smart_detect_objects");
  }

  int purge_orphaned_detection_labels() override {
    // detectionLabels has no cameraId column; all orphaned rows are removed.
    return exec_purge(
        "DELETE FROM \"detectionLabels\" dl"
        " WHERE NOT EXISTS ("
        "       SELECT 1 FROM events e WHERE e.id = dl.\"eventId\""
        "   )",
        "purge_orphaned_detection_labels");
  }

  int purge_all_orphaned_rows() override {
    // Each DELETE auto-commits individually so a slow purge on one
    // table (e.g. smartDetectRaws timing out on a busy Protect DB --
    // issue #34 gleep52 dump repeatedly hit the 60s ceiling here)
    // doesn't roll back the others.  Purges are startup-once
    // housekeeping; partial progress is strictly better than an
    // all-or-nothing rollback that leaves everything for next boot.
    maybe_reconnect();
    int total = 0;
    for (const auto& step : {
        std::pair{&PgBackend::purge_orphaned_smart_detect_raws,
                  "smartDetectRaws"},
        std::pair{&PgBackend::purge_orphaned_thumbnails,
                  "thumbnails"},
        std::pair{&PgBackend::purge_orphaned_smart_detect_objects,
                  "smartDetectObjects"},
        std::pair{&PgBackend::purge_orphaned_detection_labels,
                  "detectionLabels"}}) {
      const int n = (this->*step.first)();
      if (n < 0) {
        LOG(WARNING) << "[pg] purge " << step.second
                     << " skipped (DB slow / query cancelled); "
                        "will retry next startup";
        continue;
      }
      total += n;
    }
    return total;
  }

  int purge_stale_open_events(uint64_t older_than_ms) override {
    if (!maybe_reconnect()) return 0;
    if (!begin_txn()) return 0;

    const std::string cutoff = std::to_string(
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count())
        - older_than_ms);
    const char* p[] = { cutoff.c_str() };

    // Helper: run a parameterized DELETE inside the transaction.
    // Returns false on error (caller should rollback).
    auto exec_step = [&](const char* sql, const char* label) -> bool {
      PGresult* r = onvif::pg::ExecParamsWithTimeout(
          conn_, -1, sql, 1, nullptr, p, nullptr, nullptr, 0);
      if (PQresultStatus(r) != PGRES_COMMAND_OK) {
        LOG(ERROR) << "[pg] purge_stale_open_events (" << label
                   << "): " << pg_errmsg(r);
        PQclear(r);
        return false;
      }
      PQclear(r);
      return true;
    };

    // Delete dependent rows first (smartDetectRaws by timestamp window).
    if (!exec_step(
        "DELETE FROM \"smartDetectRaws\" sdr"
        " USING events e"
        " JOIN cameras c ON c.id = e.\"cameraId\""
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR (e.metadata::jsonb->>'source') = 'onvif-recorder')"
        " WHERE e.type = 'smartDetectZone'"
        "   AND e.\"end\" IS NULL"
        "   AND e.start < $1::bigint"
        "   AND sdr.\"cameraId\" = e.\"cameraId\""
        "   AND sdr.timestamp >= e.start"
        "   AND sdr.timestamp <= e.start + 60000",
        "raws")) { rollback_txn(); return 0; }

    if (!exec_step(
        "DELETE FROM thumbnails t"
        " USING events e"
        " JOIN cameras c ON c.id = e.\"cameraId\""
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR (e.metadata::jsonb->>'source') = 'onvif-recorder')"
        " WHERE e.type = 'smartDetectZone'"
        "   AND e.\"end\" IS NULL"
        "   AND e.start < $1::bigint"
        "   AND t.\"eventId\" = e.id",
        "thumbnails")) { rollback_txn(); return 0; }

    if (!exec_step(
        "DELETE FROM \"smartDetectObjects\" o"
        " USING events e"
        " JOIN cameras c ON c.id = e.\"cameraId\""
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR (e.metadata::jsonb->>'source') = 'onvif-recorder')"
        " WHERE e.type = 'smartDetectZone'"
        "   AND e.\"end\" IS NULL"
        "   AND e.start < $1::bigint"
        "   AND o.\"eventId\" = e.id",
        "sdo")) { rollback_txn(); return 0; }

    if (!exec_step(
        "DELETE FROM \"detectionLabels\" dl"
        " USING events e"
        " JOIN cameras c ON c.id = e.\"cameraId\""
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR (e.metadata::jsonb->>'source') = 'onvif-recorder')"
        " WHERE e.type = 'smartDetectZone'"
        "   AND e.\"end\" IS NULL"
        "   AND e.start < $1::bigint"
        "   AND dl.\"eventId\" = e.id",
        "labels")) { rollback_txn(); return 0; }

    // Delete the stale event rows and return count.
    PGresult* r = onvif::pg::ExecParamsWithTimeout(conn_, -1,
        "DELETE FROM events e"
        " USING cameras c"
        " WHERE c.id = e.\"cameraId\""
        "   AND (c.\"isThirdPartyCamera\" = true"
        "        OR (e.metadata::jsonb->>'source') = 'onvif-recorder')"
        "   AND e.type = 'smartDetectZone'"
        "   AND e.\"end\" IS NULL"
        "   AND e.start < $1::bigint",
        1, nullptr, p, nullptr, nullptr, 0);
    int deleted = 0;
    if (PQresultStatus(r) == PGRES_COMMAND_OK) {
      const char* tag = PQcmdTuples(r);
      if (tag && *tag) deleted = std::atoi(tag);
    } else {
      LOG(ERROR) << "[pg] purge_stale_open_events (events): "
                 << pg_errmsg(r);
      PQclear(r);
      rollback_txn();
      return 0;
    }
    PQclear(r);

    if (!commit_txn()) return 0;
    return deleted;
  }

  void write_thumbnail(const std::string&              thumb_id,
                       const std::string&              event_id,
                       const std::string&              camera_ip,
                       uint64_t                        ts_ms,
                       const std::string&              now_str,
                       const std::vector<unsigned char>& jpeg) override {
    if (jpeg.empty()) return;

    const std::string& cam_id = camera_id(camera_ip);
    const std::string  ts     = std::to_string(ts_ms);

    // Binary parameters: thumb_id, cam_id, event_id, ts, now_str, now_str
    // + jpeg (binary, format=1)
    const char* params[7] = {
      thumb_id.c_str(),
      cam_id.c_str(),
      event_id.c_str(),
      ts.c_str(),
      now_str.c_str(),
      now_str.c_str(),
      reinterpret_cast<const char*>(jpeg.data())
    };
    const int lengths[7] = {
      0, 0, 0, 0, 0, 0,
      static_cast<int>(jpeg.size())
    };
    const int formats[7] = { 0, 0, 0, 0, 0, 0, 1 };  // $7 is binary

    if (!maybe_reconnect()) return;
    PGresult* res = onvif::pg::ExecParamsWithTimeout(conn_, -1,
      "INSERT INTO thumbnails"
      " (id, \"cameraId\", \"eventId\", timestamp, \"createdAt\","
      "  \"updatedAt\", content, \"isFullfov\")"
      " VALUES ($1, $2, $3, $4::bigint, $5, $6, $7, false)"
      " ON CONFLICT (id) DO NOTHING",
      7, nullptr, params, lengths, formats, 0);
    ExecStatusType st = PQresultStatus(res);
    if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK)
      LOG(ERROR) << "[pg] thumbnail insert failed: " << pg_errmsg(res);
    PQclear(res);
  }
};

}  // anonymous namespace

// ============================================================
// DetectionRecorder
// ============================================================

// static factory
absl::StatusOr<std::unique_ptr<DetectionRecorder>> DetectionRecorder::Create(
    const std::string& conn) {
  auto dr = std::unique_ptr<DetectionRecorder>(new DetectionRecorder());
  auto b_or = PgBackend::Create(conn);
  if (!b_or.ok()) return b_or.status();
  dr->db_ = std::move(*b_or);
  absl::Status s = dr->db_->create_schema();
  if (!s.ok()) return s;
  return dr;
}

// static factory for testing
absl::StatusOr<std::unique_ptr<DetectionRecorder>>
DetectionRecorder::CreateWithBackend(std::unique_ptr<IDbBackend> backend) {
  auto dr = std::unique_ptr<DetectionRecorder>(new DetectionRecorder());
  dr->db_ = std::move(backend);
  absl::Status s = dr->db_->create_schema();
  if (!s.ok()) return s;
  return dr;
}

DetectionRecorder::DetectionRecorder() {
  ContentionProfiler::instance().register_mutex(&mu_, "detection_recorder");
}

DetectionRecorder::~DetectionRecorder() = default;

void DetectionRecorder::maybe_emit_hourly_stats() {
  constexpr uint64_t kWindowMs = 3600000ULL;  // 1 hour
  uint64_t expected = stats_window_start_ms_.load();
  const uint64_t now = util::now_ms();
  if (expected == 0) {
    // First call: initialise the window without emitting.
    stats_window_start_ms_.compare_exchange_strong(expected, now);
    return;
  }
  if (now - expected < kWindowMs) return;
  // Try to take ownership of the emit; only one thread wins.
  if (!stats_window_start_ms_.compare_exchange_strong(expected, now)) return;

  const uint64_t events       = stats_events_.exchange(0);
  const uint64_t coalesced    = stats_coalesced_.exchange(0);
  const uint64_t rate_limited = stats_rate_limited_.exchange(0);
  const uint64_t snapshots    = stats_snapshots_.exchange(0);
  const uint64_t msr_ok       = stats_msr_ok_.exchange(0);
  const uint64_t msr_fail     = stats_msr_fail_.exchange(0);
  LOG(INFO) << "[recorder] last 1h: events=" << events
            << " coalesced=" << coalesced
            << " rate_limited=" << rate_limited
            << " snapshots=" << snapshots
            << " msr_ok=" << msr_ok
            << " msr_fail=" << msr_fail;
}

void DetectionRecorder::set_snapshot(const CameraConfig& cam) {
  absl::MutexLock lk(&mu_);
  snapshot_info_[cam.ip] = {cam.snapshot_url, cam.user, cam.password};
  db_->register_camera(cam.ip, cam.id, cam.mac);
  if (!cam.id.empty())  camera_ids_[cam.ip]  = cam.id;
  if (!cam.mac.empty()) camera_macs_[cam.ip] = cam.mac;
}

void DetectionRecorder::set_alarm_notifier(AlarmNotifier* notifier) {
  absl::MutexLock lk(&mu_);
  alarm_notifier_ = notifier;
}

void DetectionRecorder::set_msr_client(MsrClient* msr) {
  absl::MutexLock lk(&mu_);
  msr_client_ = msr;
}

void DetectionRecorder::set_msr_drop_on_failure(bool drop) {
  absl::MutexLock lk(&mu_);
  msr_drop_on_failure_ = drop;
}

void DetectionRecorder::set_msr_burst_window_ms(uint64_t ms) {
  absl::MutexLock lk(&mu_);
  msr_burst_window_ms_ = ms;
}

uint64_t DetectionRecorder::msr_calls_for_testing() const {
  return stats_msr_ok_.load() + stats_msr_fail_.load();
}

DetectionRecorder::MsrSnapshot DetectionRecorder::msr_snapshot() const {
  const uint64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  auto to_ms_since = [now_ns](uint64_t stamp_ns) -> int64_t {
    if (stamp_ns == 0) return -1;
    if (stamp_ns > now_ns) return 0;
    return static_cast<int64_t>((now_ns - stamp_ns) / 1'000'000);
  };
  MsrSnapshot s;
  s.total_ok      = stats_msr_ok_.load();
  s.total_fail    = stats_msr_fail_.load();
  s.ms_since_ok   = to_ms_since(stats_msr_last_ok_ns_.load());
  s.ms_since_fail = to_ms_since(stats_msr_last_fail_ns_.load());
  return s;
}

uint64_t DetectionRecorder::msr_burst_reuses_for_testing() const {
  return stats_msr_burst_reuses_.load();
}

void DetectionRecorder::set_detector(
    const object_detect::ObjectDetector* detector) {
  absl::MutexLock lk(&mu_);
  detector_ = detector;
}

void DetectionRecorder::set_detect_override(bool override) {
  absl::MutexLock lk(&mu_);
  detect_override_ = override;
}

void DetectionRecorder::set_use_msr_thumbnail_ids(bool use_msr) {
  absl::MutexLock lk(&mu_);
  use_msr_thumb_ids_ = use_msr;
  if (db_) db_->set_use_msr_thumbnail_ids(use_msr);
}

void DetectionRecorder::set_buffer(uint32_t pre_sec, uint32_t post_sec) {
  absl::MutexLock lk(&mu_);
  pre_buffer_ms_  = static_cast<uint64_t>(pre_sec)  * 1000;
  post_buffer_ms_ = static_cast<uint64_t>(post_sec) * 1000;
}

void DetectionRecorder::set_drop_unclassified_motion(bool drop) {
  absl::MutexLock lk(&mu_);
  drop_unclassified_motion_ = drop;
}

void DetectionRecorder::set_momentary_event_sec(uint32_t sec) {
  absl::MutexLock lk(&mu_);
  momentary_event_ms_ = static_cast<uint64_t>(sec) * 1000;
}

void DetectionRecorder::set_coalesce_window(uint32_t sec) {
  absl::MutexLock lk(&mu_);
  coalesce_window_ms_ = static_cast<uint64_t>(sec) * 1000;
}

void DetectionRecorder::set_max_events_per_hour(uint32_t n) {
  absl::MutexLock lk(&mu_);
  max_events_per_hour_ = n;
}

void DetectionRecorder::set_ubv_dir(const std::string& dir) {
  absl::MutexLock lk(&mu_);
  ubv_dir_ = dir;
  // Create the base directory if it doesn't exist (needed for legacy
  // IP-based flat paths; Protect-native paths create subdirs on demand).
  // A fresh base takes its parent's owner and capped mode, so a recorder
  // running as root does not create a root:root 0755 directory that
  // Protect's recorder cannot write into.
  struct stat st{};
  if (stat(dir.c_str(), &st) != 0 && mkdir(dir.c_str(), 0755) == 0)
    ubv::match_parent_ownership(dir, /*is_dir=*/true);
}

void DetectionRecorder::store_local_thumbnail_locked(
    const std::string& camera_ip, const std::string& cam_mac,
    const std::string& ubv_dir, const std::string& thumb_id,
    const std::string& event_id, uint64_t ts_ms, const std::string& now_str,
    const std::vector<unsigned char>& snapshot) {
  if (!ubv_dir.empty()) {
    std::string ubv_path;
    if (!cam_mac.empty()) {
      // Native Protect path: {base}/YYYY/MM/DD/{MAC}_0_thumbnails_{ts}.ubv
      // The day is the local date, matching Protect's recorder.
      std::time_t sec = static_cast<std::time_t>(ts_ms / 1000);
      std::tm tm{};
      localtime_r(&sec, &tm);
      char date_buf[16];
      std::strftime(date_buf, sizeof(date_buf), "%Y/%m/%d", &tm);
      std::string date_str(date_buf);
      auto& cached = ubv_path_cache_[cam_mac];
      if (cached.first != date_str) {
        cached.first = date_str;
        cached.second = ubv::protect_path(ubv_dir, cam_mac, ts_ms);
      }
      ubv_path = cached.second;
    } else {
      // Legacy fallback: flat directory with IP-based naming.
      ubv_path = ubv_dir + "/" + camera_ip + "_thumbnails.ubv";
    }
    auto s = ubv::append(ubv_path, {ts_ms, snapshot});
    if (!s.ok()) {
      LOG(WARNING) << "[ubv] append failed (non-fatal): " << s.message();
    }
  }
  db_->write_thumbnail(thumb_id, event_id, camera_ip, ts_ms, now_str, snapshot);
}

void DetectionRecorder::set_ring_cameras(
    const std::vector<std::string>& camera_keys) {
  absl::MutexLock lk(&mu_);
  ring_cameras_.clear();
  for (const auto& k : camera_keys) {
    if (!k.empty()) ring_cameras_[k] = true;
  }
}

void DetectionRecorder::set_ring_alarm_notifier(AlarmNotifier* notifier) {
  absl::MutexLock lk(&mu_);
  ring_alarm_notifier_ = notifier;
}

void DetectionRecorder::set_ring_event_span(uint32_t pre_ms, uint32_t post_ms) {
  absl::MutexLock lk(&mu_);
  ring_pre_ms_ = pre_ms;
  ring_post_ms_ = post_ms;
}

bool DetectionRecorder::is_ring_camera_locked(
    const std::string& camera_ip) const {
  return find_camera_setting(ring_cameras_, camera_ip) != ring_cameras_.end();
}

void DetectionRecorder::record_ring(const OnvifEvent& ev) {
  std::string snap_url, snap_user, snap_pass, cam_mac, ubv_dir;
  bool snap_insecure_tls = false;
  MsrClient* msr = nullptr;
  AlarmNotifier* notifier = nullptr;
  uint64_t pre_ms = 0, post_ms = 0;
  const uint64_t now = util::now_ms();
  {
    absl::MutexLock lk(&mu_);
    // A doorbell may repeat the press notification, and people press more
    // than once; one ring per kRingDebounceMs is plenty for a notification.
    uint64_t& last = last_ring_ms_[ev.camera_ip];
    if (last != 0 && now - last < kRingDebounceMs) {
      LOG(INFO) << '[' << ev.camera_ip << "] doorbell ring within "
                << kRingDebounceMs / 1000 << " s of the last one; ignored";
      return;
    }
    last = now;
    auto it = snapshot_info_.find(ev.camera_ip);
    if (it != snapshot_info_.end()) {
      snap_url  = it->second.url;
      snap_user = it->second.user;
      snap_pass = it->second.password;
    }
    snap_insecure_tls =
        find_camera_setting(camera_snapshot_insecure_tls_, ev.camera_ip) !=
        camera_snapshot_insecure_tls_.end();
    auto mit = camera_macs_.find(ev.camera_ip);
    if (mit != camera_macs_.end()) cam_mac = mit->second;
    ubv_dir  = ubv_dir_;
    msr      = msr_client_;
    notifier = ring_alarm_notifier_ ? ring_alarm_notifier_ : alarm_notifier_;
    pre_ms   = ring_pre_ms_;
    post_ms  = ring_post_ms_;
  }

  const uint64_t start_ms = now > pre_ms ? now - pre_ms : now;
  const uint64_t end_ms   = now + post_ms;
  const std::string event_id = util::generate_uuid();
  const std::string now_str  = util::utc_now_iso8601();

  std::vector<unsigned char> snapshot;
  if (!snap_url.empty()) {
    snapshot = fetch_snapshot(snap_url, snap_user, snap_pass,
                              snap_insecure_tls);
    if (!snapshot.empty() && !looks_like_jpeg(snapshot)) snapshot.clear();
  }
  if (snapshot.empty()) {
    log_first_per_camera(ev.camera_ip, "ring_snapshot_failed",
        "doorbell ring snapshot unavailable; the ring is recorded without "
        "a thumbnail");
  }

  std::string thumb_id;
  if (msr && !snapshot.empty() && !cam_mac.empty()) {
    thumb_id = msr->StoreSnapshot(cam_mac, snapshot.data(), snapshot.size());
  }
  const bool stored_by_msr = !thumb_id.empty();
  if (thumb_id.empty()) thumb_id = db_->make_thumbnail_id(ev.camera_ip, start_ms);

  {
    absl::MutexLock lk(&mu_);
    db_->insert_ring_event(event_id, start_ms, end_ms, ev.camera_ip, thumb_id,
                           now_str);
    if (!snapshot.empty() && !stored_by_msr) {
      store_local_thumbnail_locked(ev.camera_ip, cam_mac, ubv_dir, thumb_id,
                                   event_id, start_ms, now_str, snapshot);
    }
  }
  LOG(INFO) << '[' << ev.camera_ip << "] doorbell ring recorded (event "
            << event_id << ")";

  if (notifier && !cam_mac.empty()) {
    notifier->notify("ring", cam_mac, event_id, start_ms);
  }
}

void DetectionRecorder::on_event(const OnvifEvent& ev) {
  stats_events_.fetch_add(1);
  maybe_emit_hourly_stats();

  // --- Per-camera capability tracking and basic-motion suppression ---
  // AI events (FieldDetector, HumanShapeDetect) mark the camera as AI-capable
  // so that subsequent CellMotionDetector events are suppressed.  This avoids
  // false positives from PTZ patrol sweeps on cameras like the Dahua SD4A425DB
  // that emit CellMotionDetector/Motion during every pan.
  // MotionAlarm fires alongside CellMotionDetector on virtually all cameras;
  // it is only used as a fallback for cameras that have neither.
  std::string default_obj_type, cam_override_type;
  {
    absl::MutexLock lk(&mu_);
    if (is_ai_capable_topic(ev) && ev.property_op != "Initialized") {
      ai_capable_cameras_.insert(ev.camera_ip);
    } else if (is_cell_motion_topic(ev.topic) &&
               ev.property_op != "Initialized") {
      if (ai_capable_cameras_.count(ev.camera_ip)) return;
      cell_motion_cameras_.insert(ev.camera_ip);
    } else if (ev.topic == "tns1:VideoSource/MotionAlarm" &&
               ev.property_op != "Initialized") {
      if (ai_capable_cameras_.count(ev.camera_ip) ||
          cell_motion_cameras_.count(ev.camera_ip)) return;
    }
    // default_object_type=motion drops unclassified generic motion below,
    // as --drop_unclassified_motion does.  What it does not drop and that
    // still needs a type (a line crossing or field rule with no class) is
    // recorded with NanoDet-M's class, or as person when it finds none.
    default_obj_type = default_object_type_ == kMotionObjectType
                           ? std::string("person") : default_object_type_;
    auto it = find_camera_setting(camera_object_types_, ev.camera_ip);
    if (it != camera_object_types_.end())
      cam_override_type = it->second;
  }

  // Doorbell button on a --ring_cameras camera: a Protect ring event, not
  // a person.  Only the press (State true) matters; the release is ignored.
  if (ev.topic == kVisitorTopic) {
    bool ring = false;
    {
      absl::MutexLock lk(&mu_);
      ring = is_ring_camera_locked(ev.camera_ip);
    }
    if (ring) {
      auto st = ev.data.find("State");
      if (ev.property_op != "Initialized" && st != ev.data.end() &&
          st->second == "true") {
        record_ring(ev);
      }
      return;
    }
  }

  auto det = classify(ev, default_obj_type);
  if (!det) {
    // classify() didn't recognise this topic (or the payload was missing
    // the state field it needs).  Report it once per camera+topic so a
    // camera that only ever emits topics we don't support is visible in
    // the journal -- and therefore in every diagnostic dump -- instead
    // of looking silently dead.  The data keys go in the same line
    // because they are what a handler for the topic would need.  An
    // empty notification has no topic to add support for, so it is
    // dropped without the warning.
    // An Axis counting scenario (no "active") is not a detection either.
    const bool axis_counting = is_axis_object_analytics_topic(ev.topic) &&
                               ev.data.count("active") == 0;
    if (ev.property_op != "Initialized" &&
        !is_known_non_detection_topic(ev.topic) && !axis_counting &&
        !is_empty_notification(ev)) {
      std::string key = ev.camera_ip + "|" + ev.topic;
      if (key.size() > kMaxTopicKeyLen) key.resize(kMaxTopicKeyLen);
      bool first = false;
      bool just_capped = false;
      {
        absl::MutexLock lk(&mu_);
        if (reported_unhandled_topics_.size() >= kMaxUnhandledTopics) {
          // Report the cap once, then go quiet for the rest of the run.
          if (!unhandled_topics_capped_) {
            unhandled_topics_capped_ = true;
            just_capped = true;
          }
        } else {
          first = reported_unhandled_topics_.insert(key).second;
        }
      }
      if (just_capped) {
        LOG(WARNING) << "[unhandled-topic] reached the "
                     << kMaxUnhandledTopics << "-entry cap; suppressing "
                        "further unhandled-topic reports. A camera is "
                        "likely emitting varying or malformed topic "
                        "strings.";
      }
      if (first) {
        // Field names and values are camera-controlled and unbounded.
        // Truncate, and strip control characters -- a newline here would
        // let a camera forge additional log lines, and these lines end up
        // in diagnostic dumps that users attach to public issues.  Values
        // are worth keeping (they tell us whether a topic is stateful or
        // momentary) but they do not need to be long.
        constexpr size_t kMaxVal = 120;
        constexpr size_t kMaxLine = 600;
        auto sanitise = [](std::string t, size_t cap) {
          if (t.size() > cap) { t.resize(cap); t += "..."; }
          for (char& c : t)
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = '.';
          return t;
        };
        std::string keys;
        for (const auto& [k, v] : ev.data) {
          if (keys.size() > kMaxLine) { keys += ", ..."; break; }
          if (!keys.empty()) keys += ", ";
          keys += sanitise(k, kMaxVal) + "=" + sanitise(v, kMaxVal);
        }
        if (keys.empty()) keys = "(no data fields)";
        LOG(WARNING) << '[' << ev.camera_ip << "] unhandled ONVIF topic \""
                     << ev.topic << "\" -- no detection recorded. "
                     << "Data: " << keys
                     << ". Please report this line at "
                     << "https://github.com/danielwoz/"
                        "ubiquiti-protect-onvif-event-listener/issues "
                     << "so support can be added.";
      }
    }
    return;
  }
  if (!cam_override_type.empty())
    det->type = cam_override_type;

  // Axis Object Analytics: track the objects each scenario has active and
  // the types they opened.  An object's end only closes a type once no
  // object or other scenario still has it; an end for a scenario we never
  // saw start is ignored rather than being allowed to close an unrelated
  // event of the same type.
  if (is_axis_object_analytics_topic(ev.topic)) {
    const std::string object_id = axis_object_id_from_event(ev);
    absl::MutexLock lk(&mu_);
    if (det->started) {
      axis_scenario_start_locked(ev.camera_ip, ev.topic, object_id, det->type);
    } else {
      axis_scenario_end_locked(ev.camera_ip, ev.topic, object_id);
      return;
    }
  }

  // A disabled type is dropped before any work when the type is final
  // here: the camera classified it, or a per-camera override forces it.
  // Generic motion may still be reclassified by NanoDet-M, so it is
  // checked again once the type is settled.  A dropped "started" never
  // enters open_, so its "ended" is a no-op.
  if (!det->from_fallback || !cam_override_type.empty()) {
    absl::MutexLock lk(&mu_);
    if (is_type_disabled_locked(ev.camera_ip, det->type)) {
      if (det->started) {
        LOG(INFO) << '[' << ev.camera_ip << "] dropping "
                  << canonical_object_type(det->type)
                  << " detection (disabled object type)";
      }
      return;
    }
  }

  auto key = std::make_pair(ev.camera_ip, det->type);

  if (det->started) {
    // A plate reader in the camera, or a proxy in front of it, puts the
    // plate text on the notification that opens the detection.  An
    // "ended" notification only closes an existing event, so a plate
    // carried there has nowhere to go.
    det->plate = plate_from_event(ev);
    if (!det->plate.empty()) {
      det->plate_country = plate_country_from_event(ev);
      det->plate_confidence = plate_confidence_from_event(ev);
    }

    // 1. Coalesce / rate-limit checks then snapshot + config read (brief lock, no I/O).
    std::string snap_url, snap_user, snap_pass, ubv_dir, cam_uuid, cam_mac;
    uint64_t pre_ms;
    const object_detect::ObjectDetector* det_ptr;
    bool det_override;
    bool drop_unclassified;
    AlarmNotifier* alarm_notif;
    MsrClient* msr;
    bool msr_drop_on_failure;
    uint64_t msr_burst_window_ms;
    std::string burst_cached_id;  // empty if no recent id within window
    // Non-empty when merging this detection into an existing event row.
    std::string coalesced_event_id;
    // A momentary detection that extended a recently ended event.  It is
    // closed again below, since no "ended" message will follow.
    bool momentary_reopen = false;
    // Snapshot-source routing captured under the lock (see below).
    bool        snap_via_protect = false;
    bool        snap_insecure_tls = false;
    std::string hook_url;
    int         hook_timeout_ms = 0;
    // Last thumbnail id MSR stored for this camera and when; lets a merged
    // detection reuse its event's thumbnail when the hook is on.
    std::string last_msr_id;
    uint64_t    last_msr_age_ms = 0;
    std::string protect_url_copy;
    onvif::ProtectUserIdProvider* protect_user_id_provider_copy = nullptr;
    {
      absl::MutexLock lk(&mu_);

      // Coalescing: merge into an existing event rather than creating a new one.
      // Two cases:
      //   1. Key is already open: camera re-fired "started" before "ended".
      //      Reuse the open event so the burst stays as a single event in the DB.
      //   2. Previous detection ended recently (within coalesce_window_ms_):
      //      re-open the last event so back-to-back detections merge naturally.
      // We don't return early: an SDO + detection labels are still inserted so
      // each detection occurrence is recorded within the coalesced event.
      // Resolve the per-camera coalesce window: --camera_coalesce_window_sec
      // can bump (or drop) the window for a noisy camera (#29).
      uint64_t cam_coalesce_ms = coalesce_window_ms_;
      {
        auto cit = find_camera_setting(camera_coalesce_window_ms_,
                                       ev.camera_ip);
        if (cit != camera_coalesce_window_ms_.end())
          cam_coalesce_ms = cit->second;
      }
      if (cam_coalesce_ms > 0) {
        auto oit = open_.find(key);
        if (oit != open_.end()) {
          // Case 1: event is still open — reuse it without touching last_event_.
          coalesced_event_id = oit->second;
        } else {
          // Case 2: event ended recently — re-open it.
          //
          // A plate-bearing vehicle detection is never merged into a
          // recently ended event.  The event row holds one plate and
          // add_event_plate() refuses to overwrite it, so merging would
          // silently drop this vehicle's plate; a plate is also what
          // tells two vehicles apart.  An event that is still open
          // (case 1) is still reused: the camera re-fired its start
          // within the same detection, and there is no ended
          // notification to split on.
          const bool plate_vehicle =
              canonical_object_type(det->type) == "vehicle" &&
              !det->plate.empty();
          auto lei = last_event_.find(key);
          if (!plate_vehicle && lei != last_event_.end() &&
              lei->second.real_end_ms > 0) {
            const uint64_t cur = util::now_ms();
            if (cur >= lei->second.real_end_ms &&
                cur - lei->second.real_end_ms <= cam_coalesce_ms) {
              coalesced_event_id = lei->second.event_id;
              if (det->momentary) {
                // Momentary detections never receive "ended", so the event
                // must not enter open_; it is re-closed after the insert.
                momentary_reopen = true;
              } else {
                open_[key] = coalesced_event_id;
                lei->second.real_end_ms = 0;  // mark as re-opened
              }
            }
          }
        }
      }

      // Rate limiting: only for new events, not coalesced detections.
      if (coalesced_event_id.empty() && max_events_per_hour_ > 0) {
        auto& times = recent_event_times_[ev.camera_ip];
        const uint64_t cutoff = util::now_ms() - 3600000;
        while (!times.empty() && times.front() < cutoff) times.pop_front();
        if (times.size() >= static_cast<std::size_t>(max_events_per_hour_)) {
          LOG(WARNING) << '[' << ev.camera_ip << "] rate limit ("
                       << max_events_per_hour_ << "/h): dropping detection";
          stats_rate_limited_.fetch_add(1);
          return;
        }
      }
      if (!coalesced_event_id.empty())
        stats_coalesced_.fetch_add(1);

      auto it = snapshot_info_.find(ev.camera_ip);
      if (it != snapshot_info_.end()) {
        snap_url  = it->second.url;
        snap_user = it->second.user;
        snap_pass = it->second.password;
      }
      // --camera_snapshot_urls override: replace the path of the snapshot
      // URL (auth from the original cam config still applies).  Useful when
      // the ONVIF-advertised snapshotUrl is wrong, e.g. some Dahuas
      // advertise /onvif/snapshot which 404s while /cgi-bin/snapshot.cgi
      // works (#32).  The scheme and host:port come from the advertised
      // snapshotUrl, which names the camera's web port; the ONVIF port in
      // the camera key may differ (Reolink: ONVIF 8000, HTTP 80).
      {
        auto pit = find_camera_setting(camera_snapshot_url_paths_,
                                       ev.camera_ip);
        if (pit != camera_snapshot_url_paths_.end() && !pit->second.empty()) {
          snap_url = snapshot_url_with_path(snap_url, ev.camera_ip,
                                            pit->second);
        }
      }
      auto cit = camera_ids_.find(ev.camera_ip);
      if (cit != camera_ids_.end()) cam_uuid = cit->second;
      auto mit = camera_macs_.find(ev.camera_ip);
      if (mit != camera_macs_.end()) cam_mac = mit->second;
      ubv_dir      = ubv_dir_;
      pre_ms       = pre_buffer_ms_;
      det_ptr      = detector_;
      det_override = detect_override_;
      drop_unclassified = drop_unclassified_motion_ ||
                          default_object_type_ == kMotionObjectType;
      alarm_notif  = alarm_notifier_;
      msr          = msr_client_;
      msr_drop_on_failure = msr_drop_on_failure_;
      msr_burst_window_ms = msr_burst_window_ms_;
      snap_via_protect =
          find_camera_setting(camera_snapshot_via_protect_, ev.camera_ip) !=
          camera_snapshot_via_protect_.end();
      snap_insecure_tls =
          find_camera_setting(camera_snapshot_insecure_tls_, ev.camera_ip) !=
          camera_snapshot_insecure_tls_.end();
      hook_url        = thumbnail_hook_url_;
      hook_timeout_ms = thumbnail_hook_timeout_ms_;
      protect_url_copy = protect_url_;
      protect_user_id_provider_copy = protect_user_id_provider_;
      // Probe the burst cache while we still hold the lock.  We can't
      // know the camera_mac yet (cit/mit lookups happen above this
      // line so cam_mac is set), so do this after camera-mac resolution.
      if (msr_burst_window_ms > 0 && !cam_mac.empty()) {
        auto bit = msr_burst_cache_.find(cam_mac);
        if (bit != msr_burst_cache_.end()) {
          const uint64_t age =
              util::now_ms() > bit->second.ts_ms
                  ? util::now_ms() - bit->second.ts_ms : 0;
          if (age <= msr_burst_window_ms) {
            burst_cached_id = bit->second.id;
          }
        }
      }
      if (!hook_url.empty() && !cam_mac.empty()) {
        auto bit = msr_burst_cache_.find(cam_mac);
        if (bit != msr_burst_cache_.end()) {
          last_msr_id = bit->second.id;
          last_msr_age_ms = util::now_ms() > bit->second.ts_ms
                                ? util::now_ms() - bit->second.ts_ms : 0;
        }
      }
    }

    // 2. Compute timestamps and IDs (no lock -- needs ip_to_mac_ which is read-only).
    const uint64_t    ts_ms      = util::now_ms() - pre_ms;  // padded start
    const std::string now_str    = util::utc_now_iso8601();
    // Use the existing event ID when coalescing; generate a fresh one otherwise.
    const std::string event_id   = coalesced_event_id.empty() ? util::generate_uuid()
                                                              : coalesced_event_id;
    const std::string sdo_id     = util::generate_uuid();
    const std::string sdr_id     = util::generate_uuid();
    const std::string sdtrk_id   = util::generate_uuid();
    // thumb_id is finalised below, after a potential MSR StoreSnapshots call.
    std::string thumb_id;
    std::string sdt_json   = smart_detect_types_json(det->type);
    std::string obj_type   = sdo_type(det->type);

    // 3. Fetch snapshot if the backend needs it.
    //
    // Two possible sources:
    //   * Direct HTTP against the camera's own snapshot endpoint
    //     (snap_url + snap_user/pass).  Default path.
    //   * Protect's own /api/cameras/<id>/snapshot?ts=<ms> endpoint,
    //     when the camera IP is in --camera_snapshot_via_protect.
    //     Bypasses direct HTTP sessions -- useful for Amcrest/Dahua
    //     firmwares that limit concurrent HTTP and drop snapshot
    //     requests while RTSP is active (issue #34, field-observed).
    //     Falls back to the direct path if Protect can't serve it.
    std::vector<unsigned char> snapshot;
    // Uncropped copy for the thumbnail hook (only kept when it is on).
    std::vector<unsigned char> full_frame;
    bool hook_supplied = false;
    // Did NanoDet-M actually produce a class for this event?  Tracked out
    // here because the --drop_unclassified_motion decision must not depend
    // on whether a snapshot happened to arrive (see below).
    bool nanodet_classified = false;
    if (db_->needs_snapshot() && (!snap_url.empty() || snap_via_protect)) {
      if (snap_via_protect && !protect_url_copy.empty() &&
          protect_user_id_provider_copy && !cam_uuid.empty()) {
        LOG(INFO) << '[' << ev.camera_ip
                  << "] fetching snapshot via Protect API for camera "
                  << cam_uuid;
        snapshot = fetch_via_protect(protect_url_copy,
                                     protect_user_id_provider_copy,
                                     cam_uuid, ts_ms);
        if (snapshot.empty() && !snap_url.empty()) {
          LOG(INFO) << '[' << ev.camera_ip
                    << "] via-Protect fetch failed; falling back to "
                    << snap_url;
        }
      }
      if (snapshot.empty() && !snap_url.empty()) {
        LOG(INFO) << '[' << ev.camera_ip << "] fetching snapshot from "
                  << snap_url;
        snapshot = fetch_snapshot(snap_url, snap_user, snap_pass,
                                  snap_insecure_tls);
      }
      if (!snapshot.empty() && !looks_like_jpeg(snapshot)) {
        // Some cameras answer HTTP 200 with an error document (JSON, HTML)
        // instead of an image.  Treat that as a failed fetch.
        LOG(WARNING) << '[' << ev.camera_ip << "] snapshot is not a JPEG ("
                     << snapshot.size() << " bytes, starts \""
                     << printable_prefix(snapshot, 80) << "\")";
        snapshot.clear();
      }
      if (snapshot.empty()) {
        log_first_per_camera(ev.camera_ip, "snapshot_failed",
            "snapshot fetch failed or returned no image; thumbnails will be "
            "missing (run with --verbose for details)");
      } else {
        LOG(INFO) << '[' << ev.camera_ip << "] snapshot fetched: "
                  << snapshot.size() << " bytes";
        stats_snapshots_.fetch_add(1);
        if (!hook_url.empty() && coalesced_event_id.empty())
          full_frame = snapshot;
      }
      // Crop snapshot.
      //   default (no detector):  ONVIF bbox → crop; no bbox → full image
      //   --detect:               ONVIF bbox → crop; no bbox → NanoDet-M → smart-crop
      //   --detect_override:      NanoDet-M → smart-crop (ONVIF bbox ignored)
      if (!snapshot.empty()) {
        int img_w = 0, img_h = 0;
        if (jpeg_read_dimensions(snapshot, &img_w, &img_h)) {
          LOG(INFO) << '[' << ev.camera_ip << "] snapshot dimensions: "
                    << img_w << "x" << img_h;
          const jpeg_crop::BoundingBox* onvif_bbox =
              (ev.bbox && !det_override) ? &*ev.bbox : nullptr;
          std::optional<object_detect::Detection> det_result;
          if (det_ptr && (!onvif_bbox || det_override))
            det_result = det_ptr->detect(snapshot);
          const jpeg_crop::BoundingBox* det_bbox =
              det_result ? &det_result->bbox : nullptr;
          if (onvif_bbox) {
            LOG(INFO) << '[' << ev.camera_ip << "] using ONVIF bbox for crop";
          } else if (det_result) {
            LOG(INFO) << '[' << ev.camera_ip << "] NanoDet-M detected class_id="
                      << det_result->class_id << " ("
                      << object_detect::detection_type(det_result->class_id)
                      << ")";
          } else if (det_ptr) {
            LOG(INFO) << '[' << ev.camera_ip
                      << "] NanoDet-M returned no detection, using smart-crop";
          }
          // If this was a generic motion event (no ONVIF class) and NCNN
          // identified a security-relevant object, use its class to set the
          // detection type (person / vehicle / animal) in all tables.
          // Per-camera type overrides (cam_override_type) take priority.
          if (det_result) nanodet_classified = true;
          if (det->from_fallback && cam_override_type.empty() && det_result) {
            const std::string inferred =
                object_detect::detection_type(det_result->class_id);
            obj_type = inferred;
            sdt_json = smart_detect_types_json(inferred);
          }
          // Only crop when we have a basis: an ONVIF bbox, or a loaded
          // detector (which may yield a result or fall back to smart-crop).
          // Without either, store the full uncropped image.
          if (onvif_bbox || det_ptr) {
            const jpeg_crop::BoundingBox box =
                jpeg_crop::select_crop_box(img_w, img_h, onvif_bbox, det_bbox);
            auto cropped = jpeg_crop::crop(snapshot, box);
            if (!cropped.empty())
              snapshot = std::move(cropped);
          }
        } else {
          LOG(WARNING) << '[' << ev.camera_ip << "] failed to read JPEG "
                       << "dimensions from snapshot (" << snapshot.size()
                       << " bytes) — storing uncropped";
        }
      }
    } else if (db_->needs_snapshot() && snap_url.empty()) {
      LOG(INFO) << '[' << ev.camera_ip << "] no snapshot URL configured "
                << "— thumbnail will be missing";
    }

    // Drop unclassified generic motion when --drop_unclassified_motion is
    // set or default_object_type is motion, leaving it to Protect's own
    // motion events.  Deliberately evaluated HERE, after the snapshot
    // block, rather than inside it: a fallback event is unclassified
    // whether the snapshot arrived or not, and nesting the decision under a
    // successful fetch made the flag silently no-op on exactly the
    // firmwares it exists for -- cameras whose HTTP snapshot endpoint
    // chokes while RTSP is streaming are the ones flooding the timeline
    // with phantom "person" events in the first place.
    //
    // Analytics rules stay exempt: a line crossing or field rule trip is a
    // deliberate analytic trip, not pixel noise.  Coalescing merges are
    // left alone, since those extend an event that already exists.
    if (drop_unclassified && det->from_fallback && !det->analytic_rule &&
        cam_override_type.empty() && !nanodet_classified &&
        coalesced_event_id.empty()) {
      LOG(INFO) << '[' << ev.camera_ip
                << "] dropping unclassified motion event "
                   "(--drop_unclassified_motion or "
                   "--default_object_type=motion)";
      return;
    }

    // Disabled object types, now that NanoDet-M has had its say on generic
    // motion.  As above, merges into an existing event are left alone.
    if (det->from_fallback && cam_override_type.empty() &&
        coalesced_event_id.empty()) {
      bool disabled = false;
      {
        absl::MutexLock lk(&mu_);
        disabled = is_type_disabled_locked(ev.camera_ip, obj_type);
      }
      if (disabled) {
        LOG(INFO) << '[' << ev.camera_ip << "] dropping "
                  << canonical_object_type(obj_type)
                  << " detection (disabled object type)";
        return;
      }
    }

    // 3a. External thumbnail hook: hand the full frame to a better
    // detector / cropper and use what it returns.  Only for detections
    // that will be recorded, and only for the first detection of an
    // event (coalesced merges keep the event's thumbnail).
    // Skipped when MSR burst reuse is about to substitute a cached id,
    // which would discard whatever the hook returned.
    if (!hook_url.empty() && !full_frame.empty() &&
        !(msr && !cam_mac.empty() && !burst_cached_id.empty())) {
      const auto t0 = std::chrono::steady_clock::now();
      auto hooked = call_thumbnail_hook(hook_url, full_frame, ev.camera_ip,
                                        cam_mac, obj_type, event_id, ts_ms,
                                        hook_timeout_ms);
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0).count();
      if (!hooked.empty()) {
        LOG(INFO) << '[' << ev.camera_ip << "] thumbnail hook returned "
                  << hooked.size() << " bytes in " << ms << " ms";
        snapshot = std::move(hooked);
        hook_supplied = true;
      }
    }
    // With the hook on, a detection merged into an existing event does not
    // forward its own full frame: MSR rejects many full-size third-party
    // frames, and a run of rejections suspends MSR forwarding (and can trip
    // the wedge healer), which then drops the hook's thumbnails for the next
    // events too.  The merge reuses the thumbnail its event already stored.
    // Only applies when MSR is in use and actually holds a recent id for
    // this camera; otherwise the merge keeps its own snapshot, so the DB /
    // UBV paths never lose a thumbnail.
    if (!hook_url.empty() && !hook_supplied && !coalesced_event_id.empty() &&
        !snapshot.empty() && msr && !last_msr_id.empty()) {
      constexpr uint64_t kReuseWindowMs = 120000;
      if (last_msr_age_ms <= kReuseWindowMs) {
        thumb_id = last_msr_id;
        snapshot.clear();
      }
    }

    // 3b. Forward the cropped JPEG to MSR when configured.  MSR persists it as
    // a native UBV thumbnail and returns an id that the Protect UI serves via
    // MSP TCP — indistinguishable from first-party cameras.
    //
    // Burst-coalesce: if a recent successful MSR id is cached for this
    // camera (within msr_burst_window_ms), reuse it and skip the call.
    // Each detection still gets its own DB rows; they all reference the
    // cached thumbnail, so MSR / Protect's thumbnails table see one
    // write per burst rather than one per event.
    bool stored_by_msr = false;
    if (msr && !snapshot.empty() && !cam_mac.empty()
        && !burst_cached_id.empty()) {
      thumb_id = burst_cached_id;
      stored_by_msr = true;
      stats_msr_burst_reuses_.fetch_add(1);
      LOG(INFO) << '[' << ev.camera_ip << "] MSR burst-reuse id="
                << burst_cached_id;
    }
    if (msr && !stored_by_msr && !snapshot.empty() && !cam_mac.empty()) {
      MsrClient::Outcome msr_outcome = MsrClient::Outcome::kSkipped;
      std::string msr_id = msr->StoreSnapshot(
          cam_mac, snapshot.data(), snapshot.size(), &msr_outcome);
      if (!msr_id.empty()) {
        thumb_id = msr_id;
        stored_by_msr = true;
        LOG(INFO) << '[' << ev.camera_ip << "] MSR stored snapshot as id="
                  << msr_id;
        stats_msr_ok_.fetch_add(1);
        stats_msr_last_ok_ns_.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        // Cache for the next event in this burst (under main lock to
        // keep msr_burst_cache_ access serialised).
        if (msr_burst_window_ms > 0) {
          absl::MutexLock lk(&mu_);
          msr_burst_cache_[cam_mac] = {msr_id, util::now_ms()};
        }
      } else {
        stats_msr_fail_.fetch_add(1);
        stats_msr_last_fail_ns_.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        if (msr_outcome == MsrClient::Outcome::kRejected) {
          // MSR answered but stored nothing for this camera -- usually
          // because Protect is not recording it.  MSR is not overloaded,
          // so the contention concern below does not apply; keep the
          // image by writing it to the thumbnails table instead.
          log_first_per_camera(ev.camera_ip, "msr_rejected",
              "MSR stored no snapshot for this camera (is Protect "
              "recording it?); writing the thumbnail locally");
        } else if (msr_drop_on_failure) {
          // Dropping the snapshot is the right call here: writing it
          // ourselves into the same `thumbnails` table that Protect
          // (via MSR) is also trying to write piles contention onto a
          // hot path and is what knocks Protect's UI offline (#24).
          // Clear the snapshot so the UBV + thumbnails INSERT below
          // are skipped.  thumb_id is left empty; make_thumbnail_id()
          // below still generates a placeholder id for event/SDO rows.
          LOG(WARNING) << '[' << ev.camera_ip
                       << "] MSR StoreSnapshots failed; "
                       << "dropping snapshot (msr_drop_on_failure=true)";
          snapshot.clear();
        } else {
          LOG(WARNING) << '[' << ev.camera_ip
                       << "] MSR StoreSnapshots failed; "
                       << "falling back to local thumbnail write";
        }
      }
    }
    if (thumb_id.empty()) {
      thumb_id = db_->make_thumbnail_id(ev.camera_ip, ts_ms);
    }

    // Build attributes here, after the NanoDet override above may have
    // mutated obj_type -- Protect's Find-Anything filter joins on
    // attributes->>'objectType', so it must match the outer SDO type column.
    //
    // A plate is only written for a vehicle detection: the type may have
    // been changed by NanoDet-M or a per-camera override after the text
    // was read, and Protect has no plate object for anything else.
    const std::string plate =
        obj_type == "vehicle" ? det->plate : std::string();
    if (!plate.empty()) sdt_json = smart_detect_types_json(obj_type, plate);
    // The plate text belongs to the licensePlate object only; the vehicle
    // it was read from keeps the plain attributes.
    const std::string attributes = sdo_attributes_json(obj_type, {});

    // A plate event carries a second smartDetectObjects row typed
    // licensePlate next to the vehicle it was read from.
    const std::string plate_sdo_id =
        plate.empty() ? std::string() : util::generate_uuid();
    const std::string plate_attributes =
        plate.empty() ? std::string()
                      : sdo_attributes_json("licensePlate", plate,
                                            det->plate_country,
                                            det->plate_confidence);

    // Version gate: on Protect 7.1+, write the rich events.metadata + the
    // thumbnailFullfovId + a smartDetectObjectAreas row.  On earlier
    // versions, keep the legacy sparse path EXACTLY as before so existing
    // installs see no behavioural change.
    const bool rich_path = onvif::protect_version::IsAtLeast(7, 1, 0);

    // Build the rich events.metadata + bbox lazily; cheap when not used.
    std::string rich_metadata;
    onvif::enricher::Bbox rich_bbox{0, 0, 0, 0};
    onvif::enricher::Bbox rich_plate_bbox{0, 0, 0, 0};
    std::string rich_area_id;
    if (rich_path) {
      onvif::enricher::EventInput ein;
      ein.event_id          = event_id;
      ein.camera_id         = cam_uuid;  // populated from camera_ids_ earlier
      ein.event_type        = "smartDetectZone";
      ein.smart_detect_types = {obj_type};
      if (!plate.empty()) ein.smart_detect_types.push_back("licensePlate");
      ein.score             = 100;            // matches sparse-path literal
      ein.thumbnail_id      = thumb_id;
      ein.start_ms          = ts_ms;
      ein.end_ms            = ts_ms;
      // TODO: thread the camera's actual image dimensions through to here.
      // Defaulting matches event_enricher's default; the bbox is placeholder
      // anyway.  When we wire ONVIF tt:BoundingBox into the live path we
      // can compute the real bbox + grid intersection here too.
      ein.image_width       = 2560;
      ein.image_height      = 1440;
      ein.object_ids        = {sdo_id};
      ein.object_types      = {obj_type};
      if (!plate.empty()) {
        ein.object_ids.push_back(plate_sdo_id);
        ein.object_types.push_back("licensePlate");
        ein.plate = plate;
        ein.plate_country = det->plate_country;
        ein.plate_confidence = det->plate_confidence;
      }
      rich_metadata = onvif::enricher::BuildEnrichedMetadata(ein);
      rich_bbox = onvif::enricher::PlaceholderBbox(
          ein.image_width, ein.image_height, obj_type);
      rich_area_id = "sda-" + sdo_id;
      if (!plate.empty()) {
        rich_plate_bbox = onvif::enricher::PlaceholderBbox(
            ein.image_width, ein.image_height, "licensePlate");
      }
    }

    // Metadata for a plate that arrives on a detection coalesced into an
    // existing event: only the plate object's entries are new, and the
    // event row gains them by append.
    std::string plate_metadata;
    if (rich_path && !plate.empty() && !coalesced_event_id.empty()) {
      onvif::enricher::EventInput pin;
      pin.event_id           = event_id;
      pin.camera_id          = cam_uuid;
      pin.event_type         = "smartDetectZone";
      pin.smart_detect_types = {"vehicle", "licensePlate"};
      pin.score              = 100;
      pin.thumbnail_id       = thumb_id;
      pin.start_ms           = ts_ms;
      pin.end_ms             = ts_ms;
      pin.image_width        = 2560;
      pin.image_height       = 1440;
      pin.object_ids         = {plate_sdo_id};
      pin.object_types       = {"licensePlate"};
      pin.plate              = plate;
      pin.plate_country      = det->plate_country;
      pin.plate_confidence   = det->plate_confidence;
      plate_metadata = onvif::enricher::BuildEnrichedMetadata(pin);
    }

    // 4. INSERT into both tables, write thumbnail -- all under lock.
    bool plate_added = false;
    {
      absl::MutexLock lk(&mu_);

      if (coalesced_event_id.empty()) {
        // New event: insert event row, open it, and record rate-limit timestamp.
        // Rich path passes the enriched metadata + thumbnailFullfovId so the
        // 7.1 UI renders the bbox overlay / weather pill / etc.  Empty
        // strings (legacy path) trigger the backend's hardcoded sparse SQL.
        // TODO: thumbnailFullfovId should be a separate full-FOV snapshot;
        // for now we reuse thumb_id so the column is non-null on 7.1+.
        db_->insert_event(event_id, ts_ms, ev.camera_ip, sdt_json, thumb_id, now_str,
                          rich_metadata,
                          rich_path ? thumb_id : std::string());
        // Momentary detections are closed synchronously in step 6, so
        // they must never enter open_ -- `key` is (camera_ip, type), not
        // an event identity, and inserting here would clobber a stateful
        // detection of the same type that is still in progress, leaving
        // its row unclosed for purge_stale_open_events to delete.
        if (!det->momentary) open_[key] = event_id;
        if (max_events_per_hour_ > 0)
          recent_event_times_[ev.camera_ip].push_back(util::now_ms());
      }

      // Always insert SDO + smartDetectRaw + smartDetectTrack for every
      // detection occurrence, even when coalescing -- this records each
      // hit within the merged event.
      db_->insert_sdo(sdo_id, event_id, thumb_id, ev.camera_ip,
                      obj_type, attributes, ts_ms, now_str);
      if (!plate.empty()) {
        db_->insert_sdo(plate_sdo_id, event_id, thumb_id, ev.camera_ip,
                        "licensePlate", plate_attributes, ts_ms, now_str);
      }
      db_->insert_smart_detect_raw(sdr_id, ev.camera_ip, ts_ms, obj_type,
                                   plate, now_str);
      db_->insert_smart_detect_track(sdtrk_id, event_id, ev.camera_ip,
                                      ts_ms, ts_ms, obj_type, plate,
                                      /*confidence=*/100, now_str);
      if (rich_path) {
        db_->insert_smart_detect_object_area(
            rich_area_id, sdo_id,
            rich_bbox.x1, rich_bbox.y1, rich_bbox.x2, rich_bbox.y2,
            ts_ms, ts_ms, now_str);
        if (!plate.empty()) {
          db_->insert_smart_detect_object_area(
              "sda-" + plate_sdo_id, plate_sdo_id,
              rich_plate_bbox.x1, rich_plate_bbox.y1,
              rich_plate_bbox.x2, rich_plate_bbox.y2,
              ts_ms, ts_ms, now_str);
        }
      }

      // Insert detectionLabels rows so events appear in Protect's find-anything
      // endpoint (which does INNER JOIN on detectionLabels WHERE objectId IS NULL).
      // When coalescing, skip the event-level row (objectId IS NULL) -- the
      // surviving event already has one; only insert the SDO-level row.
      {
        std::vector<std::string> label_names = {
          "eventType:smartDetectZone",
          "smartDetectType:" + obj_type,
        };
        // The event-level row carries every class the event has, so the
        // plate shows up in Find Anything alongside the vehicle.  The
        // vehicle object's own row picks the extra label up as well,
        // which is harmless next to its smartDetectType:vehicle.
        if (!plate.empty())
          label_names.push_back("smartDetectType:licensePlate");
        if (!cam_uuid.empty()) {
          label_names.push_back("camera:" + cam_uuid);
          label_names.push_back("zone:" + cam_uuid + ":1");
        }
        db_->insert_detection_labels(event_id, sdo_id,
                                     /*event_level=*/coalesced_event_id.empty(),
                                     label_names, now_str);
        if (!plate.empty()) {
          db_->insert_detection_labels(event_id, plate_sdo_id,
                                       /*event_level=*/false,
                                       {"smartDetectType:licensePlate"},
                                       now_str);
          // The event row was written by the detection that opened it;
          // a plate arriving later (a coalesced detection) adds the class
          // to that row, its metadata and its event-level label.
          if (!coalesced_event_id.empty()) {
            plate_added =
                db_->add_event_plate(event_id, plate_metadata, now_str);
          }
        }
      }

      // Thumbnail: UBV file (if ubv_dir set) + PG thumbnails table.
      // Skipped when MSR has already stored the snapshot natively — MSR owns
      // both the UBV file and MSP TCP lookup path in that case.
      if (!snapshot.empty() && !stored_by_msr) {
        store_local_thumbnail_locked(ev.camera_ip, cam_mac, ubv_dir, thumb_id,
                                     event_id, ts_ms, now_str, snapshot);
      }
    }  // lock released

    // 5. Trigger Protect alarms (HTTP I/O, must be outside lock).  The event
    // row and any thumbnail written above already exist, so the alarm's
    // notification can resolve both.  AlarmNotifier hands the detection to
    // UniFi OS (Global Alarm Manager) or runs Protect's automations (Local).
    // Only notify for new events, not for detections coalesced into an
    // existing one -- except that a plate added to a coalesced event is
    // news to the plate alarms, so it is handed over as its own class.
    if (alarm_notif && !cam_mac.empty()) {
      if (coalesced_event_id.empty()) {
        alarm_notif->notify(obj_type, cam_mac, event_id, ts_ms,
                            plate.empty() ? std::string()
                                          : std::string("licensePlate"));
      } else if (plate_added) {
        alarm_notif->notify("licensePlate", cam_mac, event_id, ts_ms);
      }
    }

    // 6. Momentary topics (line crossing) never send an "ended"
    // notification, so close the row here with a synthetic duration
    // instead of leaving end IS NULL until purge_stale_open_events
    // *deletes* it five minutes later.  Mirrors the normal close path
    // below, but the end is derived from the event timestamp plus the
    // configured window rather than from wall-clock at close time.
    //
    // Only ever close the event THIS call opened.  `key` is
    // (camera_ip, detection_type), not an event identity, so a crossing
    // that resolves to "human" via ClassTypes shares a key with a
    // stateful HumanShapeDetect / PeopleDetect / FieldDetector detection
    // on the same camera -- and Dahua-family IVS cameras routinely run a
    // cross-line rule alongside a human-shape rule.  Closing blindly on
    // the key would either truncate that in-progress detection or, with
    // coalescing off, erase its id from open_ so its real "ended" finds
    // nothing and the row is left for purge_stale_open_events to delete.
    // Likewise, if we coalesced into an event that is still open we only
    // extended it; its lifecycle still belongs to whatever opened it.  An
    // already-ended event re-opened by this crossing has no owner, so it
    // is closed here with the new end.
    if (det->momentary && (coalesced_event_id.empty() || momentary_reopen)) {
      absl::MutexLock lk(&mu_);
      {
        const uint64_t end_ms =
            ts_ms + momentary_event_ms_ + post_buffer_ms_;
        const std::string now_str = util::utc_now_iso8601();
        db_->update_event_end(event_id, end_ms, now_str);
        // (event_id is never in open_ for momentary detections.)
        // Bookkeeping for coalescing.  real_end_ms is an *observed*
        // wall-clock instant everywhere else (the case-2 guard compares
        // it against now), so record when the crossing was seen rather
        // than the synthetic end -- ts_ms + momentary is in the future,
        // which would make the guard false and defeat the very burst
        // coalescing this is here to enable.
        last_event_[key] = {event_id, util::now_ms()};
      }
    }

  } else {
    absl::MutexLock lk(&mu_);
    end_detection_locked(ev.camera_ip, det->type);
  }
}

void DetectionRecorder::end_detection_locked(const std::string& camera_ip,
                                             const std::string& type) {
  // Detection ended -- UPDATE the open events row with end time + updatedAt.
  const auto key = std::make_pair(camera_ip, type);
  auto it = open_.find(key);
  if (it == open_.end()) return;

  const uint64_t    wall_now = util::now_ms();
  const uint64_t    end_ms   = wall_now + post_buffer_ms_;  // padded end
  const std::string now_str  = util::utc_now_iso8601();
  const std::string ended_id = it->second;

  db_->update_event_end(ended_id, end_ms, now_str);
  open_.erase(it);

  // Coalescing: remember when this detection ended (wall-clock, unpadded)
  // so the next detection within coalesce_window_ms_ can extend this event.
  last_event_[key] = {ended_id, wall_now};
}

std::string DetectionRecorder::axis_scenario_key(
    const std::string& camera_ip, const std::string& topic) const {
  std::string key = camera_ip + "|" + topic;
  if (key.size() > kMaxTopicKeyLen) key.resize(kMaxTopicKeyLen);
  return key;
}

void DetectionRecorder::axis_scenario_start_locked(
    const std::string& camera_ip, const std::string& topic,
    const std::string& object_id, const std::string& type) {
  const std::string key = axis_scenario_key(camera_ip, topic);
  auto it = axis_scenarios_.find(key);
  if (it == axis_scenarios_.end()) {
    if (axis_scenarios_.size() >= kMaxAxisScenarios) {
      if (!axis_scenarios_capped_) {
        axis_scenarios_capped_ = true;
        LOG(WARNING) << "[axis] scenario map reached its "
                     << kMaxAxisScenarios
                     << "-entry cap; further scenarios are not tracked";
      }
      return;
    }
    AxisScenarioState state;
    state.camera_ip = camera_ip;
    it = axis_scenarios_.emplace(key, std::move(state)).first;
  }

  auto& objects = it->second.objects;
  auto oit = objects.find(object_id);
  if (oit == objects.end()) {
    if (objects.size() >= kMaxAxisObjects) {
      if (!it->second.objects_capped) {
        it->second.objects_capped = true;
        LOG(WARNING) << "[axis] " << camera_ip << " reached the "
                     << kMaxAxisObjects
                     << "-object cap for a scenario; further objects are "
                        "not tracked";
      }
      return;
    }
    oit = objects.emplace(object_id, std::set<std::string>{}).first;
  }
  oit->second.insert(type);
}

void DetectionRecorder::axis_scenario_end_locked(
    const std::string& camera_ip, const std::string& topic,
    const std::string& object_id) {
  const std::string key = axis_scenario_key(camera_ip, topic);
  auto it = axis_scenarios_.find(key);
  if (it == axis_scenarios_.end()) return;

  auto& objects = it->second.objects;
  std::set<std::string> before;
  for (const auto& object : objects)
    before.insert(object.second.begin(), object.second.end());

  if (object_id.empty()) {
    objects.clear();
  } else {
    auto oit = objects.find(object_id);
    if (oit != objects.end()) {
      objects.erase(oit);
    } else if (objects.size() == 1) {
      // The start carried no objectId, or a different one; with a single
      // active object an untracked end can only mean the scenario ended.
      objects.clear();
    }
  }

  std::set<std::string> after;
  for (const auto& object : objects)
    after.insert(object.second.begin(), object.second.end());
  if (objects.empty()) axis_scenarios_.erase(it);

  for (const auto& type : before) {
    if (after.count(type)) continue;
    if (!axis_type_active_locked(camera_ip, type))
      end_detection_locked(camera_ip, type);
  }
}

bool DetectionRecorder::axis_type_active_locked(
    const std::string& camera_ip, const std::string& type) const {
  for (const auto& entry : axis_scenarios_) {
    if (entry.second.camera_ip != camera_ip) continue;
    for (const auto& object : entry.second.objects)
      if (object.second.count(type)) return true;
  }
  return false;
}

int DetectionRecorder::coalesce_history(int days) {
  uint64_t coalesce_ms;
  {
    absl::MutexLock lk(&mu_);
    coalesce_ms = coalesce_window_ms_;
  }
  if (coalesce_ms == 0) return 0;

  // Events are sorted by (camera_id, sdt_json, start_ms) by the backend query.
  auto events = db_->query_recent_events(days);
  if (events.empty()) return 0;

  int merged = 0;
  std::size_t i = 0;
  while (i < events.size()) {
    // Find the end of this (camera_id, sdt_json) group.
    std::size_t j = i + 1;
    while (j < events.size() &&
           events[j].camera_id == events[i].camera_id &&
           events[j].sdt_json  == events[i].sdt_json) {
      ++j;
    }
    // Licence-plate events are left alone: each carries a different plate,
    // and merging deletes the absorbed event's objects and payloads, so
    // its plate text would be lost.
    if (events[i].sdt_json.find("licensePlate") != std::string::npos) {
      i = j;
      continue;
    }
    // Walk events[i..j): merge adjacent events within the coalesce window.
    std::size_t base = i;
    for (std::size_t k = i + 1; k < j; ++k) {
      const auto& b = events[base];
      const auto& c = events[k];
      // within_window: overlapping OR gap <= coalesce_ms.
      // Short-circuit prevents underflow on the subtraction.
      const bool within =
          (c.start_ms <= b.end_ms) ||
          (c.start_ms - b.end_ms <= coalesce_ms);
      if (within) {
        const uint64_t    new_end  = std::max(b.end_ms, c.end_ms);
        const std::string now_str  = util::utc_now_iso8601();
        db_->coalesce_events(b.id, new_end, c.id, now_str);
        events[base].end_ms = new_end;
        ++merged;
        // Keep base at the same index so it can absorb further events.
      } else {
        base = k;
      }
    }
    i = j;
  }

  if (merged > 0)
    LOG(INFO) << "[coalesce_history] merged " << merged
              << " event(s) over the last " << days << " day(s)";
  return merged;
}

int DetectionRecorder::purge_orphaned_rows() {
  return db_->purge_all_orphaned_rows();
}

int DetectionRecorder::purge_stale_open_events(uint64_t older_than_ms) {
  return db_->purge_stale_open_events(older_than_ms);
}

void DetectionRecorder::set_default_object_type(const std::string& type) {
  std::string norm = canonical_object_type(type);
  absl::MutexLock lk(&mu_);
  default_object_type_ = std::move(norm);
}

void DetectionRecorder::set_camera_object_type(const std::string& ip,
                                                const std::string& type) {
  std::string norm = canonical_object_type(type);
  absl::MutexLock lk(&mu_);
  camera_object_types_[ip] = std::move(norm);
}

void DetectionRecorder::set_camera_coalesce_window(const std::string& ip,
                                                    uint32_t sec) {
  absl::MutexLock lk(&mu_);
  if (sec == 0)
    camera_coalesce_window_ms_.erase(ip);
  else
    camera_coalesce_window_ms_[ip] = static_cast<uint64_t>(sec) * 1000;
}

void DetectionRecorder::set_camera_snapshot_url_path(const std::string& ip,
                                                     const std::string& path) {
  absl::MutexLock lk(&mu_);
  if (path.empty())
    camera_snapshot_url_paths_.erase(ip);
  else
    camera_snapshot_url_paths_[ip] = path;
}

void DetectionRecorder::set_protect_snapshot_source(
    const std::string& base_url,
    onvif::ProtectUserIdProvider* provider) {
  absl::MutexLock lk(&mu_);
  protect_url_               = base_url;
  protect_user_id_provider_  = provider;
}

void DetectionRecorder::log_first_per_camera(const std::string& camera_ip,
                                             const std::string& reason,
                                             const std::string& message) {
  constexpr uint64_t kInterval = 3600 * 1000;
  const uint64_t now = util::now_ms();
  bool loud = false;
  {
    absl::MutexLock lk(&failure_log_mu_);
    uint64_t& last = failure_log_last_ms_[camera_ip + "|" + reason];
    if (last == 0 || now - last >= kInterval) {
      last = now;
      loud = true;
    }
  }
  if (loud) {
    LOG(ERROR) << '[' << camera_ip << "] " << message
               << " (further occurrences logged at WARNING for 1h)";
  } else {
    LOG(WARNING) << '[' << camera_ip << "] " << message;
  }
}

void DetectionRecorder::set_disabled_object_types(
    const std::set<std::string>& types) {
  std::set<std::string> norm;
  for (const auto& t : types) norm.insert(canonical_object_type(t));
  absl::MutexLock lk(&mu_);
  disabled_object_types_ = std::move(norm);
}

void DetectionRecorder::set_camera_disabled_object_types(
    const std::string& ip, const std::set<std::string>& types) {
  std::set<std::string> norm;
  for (const auto& t : types) norm.insert(canonical_object_type(t));
  absl::MutexLock lk(&mu_);
  camera_disabled_object_types_[ip] = std::move(norm);
}

bool DetectionRecorder::is_type_disabled_locked(
    const std::string& camera_ip, const std::string& type) const {
  const std::string t = canonical_object_type(type);
  auto it = find_camera_setting(camera_disabled_object_types_, camera_ip);
  const std::set<std::string>& set =
      it != camera_disabled_object_types_.end() ? it->second
                                                : disabled_object_types_;
  return set.count(t) > 0;
}

void DetectionRecorder::set_camera_snapshot_via_protect(
    const std::string& camera_ip) {
  absl::MutexLock lk(&mu_);
  camera_snapshot_via_protect_.insert(camera_ip);
}

void DetectionRecorder::set_camera_snapshot_insecure_tls(
    const std::string& camera_ip) {
  absl::MutexLock lk(&mu_);
  camera_snapshot_insecure_tls_.insert(camera_ip);
}

void DetectionRecorder::set_thumbnail_hook(const std::string& url,
                                           int timeout_ms) {
  absl::MutexLock lk(&mu_);
  thumbnail_hook_url_        = url;
  thumbnail_hook_timeout_ms_ =
      timeout_ms <= 0 ? kDefaultHookTimeoutMs
                      : std::min(std::max(timeout_ms, 1000), 30000);
}

std::vector<unsigned char> FetchSnapshotForTesting(
    const std::string& url,
    const std::string& user,
    const std::string& password,
    bool insecure_tls) {
  return fetch_snapshot(url, user, password, insecure_tls);
}

}  // namespace onvif
