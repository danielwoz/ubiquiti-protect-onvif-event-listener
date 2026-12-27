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

/**
 * test_detection_recorder.cpp
 *
 * End-to-end test for DetectionRecorder.
 *
 * Two SnapshotSyntheticEmulator instances stand in for real cameras.  Each
 * emulator:
 *   - serves scripted SOAP PullMessages responses (ONVIF events)
 *   - serves a real JPEG snapshot at GET /snapshot
 *
 * After the listener collects all events the following are verified via an
 * in-memory MockBackend (no PostgreSQL required):
 *
 *   events table (MockBackend::events)
 *     * 3 rows total (Human x2 + Vehicle x1)
 *     * all type = 'smartDetectZone'
 *     * all "end" IS NOT NULL (no open/orphaned rows)
 *     * smartDetectTypes: 2 x '["person"]', 1 x '["vehicle"]'
 *     * all thumbnailId IS NOT NULL
 *     * per-camera counts correct
 *
 *   smartDetectObjects table (MockBackend::sdos)
 *     * 3 rows total
 *     * 2 x type='person', 1 x type='vehicle'
 *     * all eventId references exist in events
 *
 *   smartDetectRaws table (MockBackend::sdrs)
 *     * 3 rows total
 *     * 2 x objectType="person", 1 x objectType="vehicle"
 *
 *   UBV thumbnail files
 *     * cam108 file: 2 frames (human start + vehicle start)
 *     * cam109 file: 1 frame  (human start)
 *     * every frame contains valid JPEG bytes (FF D8 magic)
 */

#include <stddef.h>   // for size_t (needed before jpeglib.h)
#include <stdio.h>    // for FILE (needed before jpeglib.h)
#include <jpeglib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/log/log_entry.h"
#include "absl/log/log_sink.h"
#include "absl/log/log_sink_registry.h"
#include "alarm_notifier.hpp"
#include "detection_recorder.hpp"
#include "json_value.hpp"
#include "object_detect.hpp"
#include "onvif_listener.hpp"
#include "pg_util.hpp"
#include "protect_version.hpp"
#include "util.hpp"
#include "ubv_thumbnail.hpp"
#include "camera_emulators.hpp"
#include "onvif_camera_emulator.hpp"

// ============================================================
// Tiny test framework
// ============================================================
static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg, const char* file, int line) {
  if (cond) {
    ++g_pass;
  } else {
    std::cerr << "  FAIL [" << file << ":" << line << "] " << msg << "\n";
    ++g_fail;
  }
}
#define CHECK(cond, msg) check((cond), (msg), __FILE__, __LINE__)

static bool run_test(const std::string& name, const std::function<void()>& fn) {
  int before = g_fail;
  std::cout << "[ RUN ] " << name << "\n";
  fn();
  bool ok = (g_fail == before);
  std::cout << (ok ? "[  OK ] " : "[FAIL ] ") << name << "\n\n";
  return ok;
}

// ============================================================
// SOAP building helpers
// ============================================================
static std::string make_create_response(const std::string& real_ip) {
  return
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<s:Envelope"
    " xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
    " xmlns:wsa5=\"http://www.w3.org/2005/08/addressing\""
    " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\">"
    "<s:Body>"
    "<tev:CreatePullPointSubscriptionResponse>"
    "<tev:SubscriptionReference>"
    "<wsa5:Address>http://" + real_ip + "/onvif/subscription</wsa5:Address>"
    "</tev:SubscriptionReference>"
    "</tev:CreatePullPointSubscriptionResponse>"
    "</s:Body>"
    "</s:Envelope>";
}

static std::string make_empty_pull_response() {
  return
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
    "            xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\">"
    "<s:Body><tev:PullMessagesResponse/></s:Body>"
    "</s:Envelope>";
}

// Camera 108 style: tns1:RuleEngine/FieldDetector/ObjectsInside
static std::string make_field_detector_response(
  const std::string& rule,
  bool               inside,
  const std::string& utc_time) {
  const std::string val = inside ? "true" : "false";
  return
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<s:Envelope"
    " xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
    " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
    " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\""
    " xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
    "<s:Body>"
    "<tev:PullMessagesResponse>"
    "<wsnt:NotificationMessage>"
    "<wsnt:Topic>tns1:RuleEngine/FieldDetector/ObjectsInside</wsnt:Topic>"
    "<wsnt:Message>"
    "<tt:Message UtcTime=\"" + utc_time + "\" PropertyOperation=\"Changed\">"
    "<tt:Source>"
    "<tt:SimpleItem Name=\"Rule\" Value=\"" + rule + "\"/>"
    "</tt:Source>"
    "<tt:Data>"
    "<tt:SimpleItem Name=\"IsInside\" Value=\"" + val + "\"/>"
    "</tt:Data>"
    "</tt:Message>"
    "</wsnt:Message>"
    "</wsnt:NotificationMessage>"
    "</tev:PullMessagesResponse>"
    "</s:Body>"
    "</s:Envelope>";
}

// Camera 108 style with ONVIF BoundingBox in the analytics event.
// Coords are in ONVIF [-1,1] space; the listener converts them to [0,1].
static std::string make_field_detector_with_bbox_response(
  const std::string& rule,
  bool               inside,
  const std::string& utc_time,
  float left_v, float top_v, float right_v, float bottom_v) {
  const std::string val = inside ? "true" : "false";
  char bbox_buf[256];
  std::snprintf(bbox_buf, sizeof(bbox_buf),
    "<tt:BoundingBox left=\"%.3f\" top=\"%.3f\" right=\"%.3f\" bottom=\"%.3f\"/>",
    left_v, top_v, right_v, bottom_v);
  return
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<s:Envelope"
    " xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
    " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
    " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\""
    " xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
    "<s:Body>"
    "<tev:PullMessagesResponse>"
    "<wsnt:NotificationMessage>"
    "<wsnt:Topic>tns1:RuleEngine/FieldDetector/ObjectsInside</wsnt:Topic>"
    "<wsnt:Message>"
    "<tt:Message UtcTime=\"" + utc_time + "\" PropertyOperation=\"Changed\">"
    "<tt:Source>"
    "<tt:SimpleItem Name=\"Rule\" Value=\"" + rule + "\"/>"
    "</tt:Source>"
    "<tt:Data>"
    "<tt:SimpleItem Name=\"IsInside\" Value=\"" + val + "\"/>"
    "</tt:Data>"
    + std::string(bbox_buf) +
    "</tt:Message>"
    "</wsnt:Message>"
    "</wsnt:NotificationMessage>"
    "</tev:PullMessagesResponse>"
    "</s:Body>"
    "</s:Envelope>";
}

// CellMotionDetector style: tns1:RuleEngine/CellMotionDetector/Motion
static std::string make_cell_motion_response(bool is_motion, const std::string& utc_time) {
  const std::string val = is_motion ? "true" : "false";
  return
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<s:Envelope"
    " xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
    " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
    " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\""
    " xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
    "<s:Body>"
    "<tev:PullMessagesResponse>"
    "<wsnt:NotificationMessage>"
    "<wsnt:Topic>tns1:RuleEngine/CellMotionDetector/Motion</wsnt:Topic>"
    "<wsnt:Message>"
    "<tt:Message UtcTime=\"" + utc_time + "\" PropertyOperation=\"Changed\">"
    "<tt:Source>"
    "<tt:SimpleItem Name=\"VideoSourceConfigurationToken\" Value=\"00000\"/>"
    "<tt:SimpleItem Name=\"VideoAnalyticsConfigurationToken\" Value=\"00000\"/>"
    "<tt:SimpleItem Name=\"Rule\" Value=\"00000\"/>"
    "</tt:Source>"
    "<tt:Data>"
    "<tt:SimpleItem Name=\"IsMotion\" Value=\"" + val + "\"/>"
    "</tt:Data>"
    "</tt:Message>"
    "</wsnt:Message>"
    "</wsnt:NotificationMessage>"
    "</tev:PullMessagesResponse>"
    "</s:Body>"
    "</s:Envelope>";
}

// Fallback: tns1:VideoSource/MotionAlarm
static std::string make_motion_alarm_response(bool state, const std::string& utc_time) {
  const std::string val = state ? "true" : "false";
  return
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<s:Envelope"
    " xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
    " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
    " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\""
    " xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
    "<s:Body>"
    "<tev:PullMessagesResponse>"
    "<wsnt:NotificationMessage>"
    "<wsnt:Topic>tns1:VideoSource/MotionAlarm</wsnt:Topic>"
    "<wsnt:Message>"
    "<tt:Message UtcTime=\"" + utc_time + "\" PropertyOperation=\"Changed\">"
    "<tt:Source>"
    "<tt:SimpleItem Name=\"VideoSourceConfigurationToken\" Value=\"VideoSourceMain\"/>"
    "</tt:Source>"
    "<tt:Data>"
    "<tt:SimpleItem Name=\"State\" Value=\"" + val + "\"/>"
    "</tt:Data>"
    "</tt:Message>"
    "</wsnt:Message>"
    "</wsnt:NotificationMessage>"
    "</tev:PullMessagesResponse>"
    "</s:Body>"
    "</s:Envelope>";
}

// Camera 109 style: tns1:UserAlarm/IVA/HumanShapeDetect
static std::string make_human_shape_response(bool state, const std::string& utc_time) {
  const std::string val = state ? "true" : "false";
  return
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<s:Envelope"
    " xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
    " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
    " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\""
    " xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
    "<s:Body>"
    "<tev:PullMessagesResponse>"
    "<wsnt:NotificationMessage>"
    "<wsnt:Topic>tns1:UserAlarm/IVA/HumanShapeDetect</wsnt:Topic>"
    "<wsnt:Message>"
    "<tt:Message UtcTime=\"" + utc_time + "\" PropertyOperation=\"Changed\">"
    "<tt:Source>"
    "<tt:SimpleItem Name=\"VideoSourceConfigurationToken\" Value=\"VideoSourceMain\"/>"
    "</tt:Source>"
    "<tt:Data>"
    "<tt:SimpleItem Name=\"State\" Value=\"" + val + "\"/>"
    "</tt:Data>"
    "</tt:Message>"
    "</wsnt:Message>"
    "</wsnt:NotificationMessage>"
    "</tev:PullMessagesResponse>"
    "</s:Body>"
    "</s:Envelope>";
}

// ============================================================
// SnapshotSyntheticEmulator
//
// Serves scripted SOAP PullMessages responses AND a JPEG snapshot at
// GET /snapshot.  The snapshot URL is http://127.0.0.1:<port>/snapshot.
// ============================================================
class SnapshotSyntheticEmulator : public OnvifCameraEmulator {
 public:
  SnapshotSyntheticEmulator(const std::string&         real_ip,
                             std::vector<std::string>   pull_responses,
                             std::vector<unsigned char> snapshot_jpeg)
    : OnvifCameraEmulator(real_ip)
    , create_resp_(make_create_response(real_ip))
    , pull_responses_(std::move(pull_responses))
    , empty_pull_(make_empty_pull_response())
    , snapshot_jpeg_(std::move(snapshot_jpeg))
  {}

  /// Full URL at which this emulator serves JPEG snapshots.
  std::string snapshot_url() const {
    return "http://127.0.0.1:" + std::to_string(port()) + "/snapshot";
  }

 protected:
  std::pair<int, std::string> handle(
    const std::string& path,
    const std::string& soap_action,
    const std::string& /*body*/) override {
    // GET /snapshot -- no SOAPAction header, just return the JPEG bytes.
    if (soap_action.empty() && path == "/snapshot") {
      return {200, std::string(
        reinterpret_cast<const char*>(snapshot_jpeg_.data()),
        snapshot_jpeg_.size())};
    }

    // SOAP dispatch: extract the last segment of the action URI.
    auto   p    = soap_action.rfind('/');
    auto   tail = (p != std::string::npos) ? soap_action.substr(p + 1) : soap_action;

    if (tail == "GetServicesRequest")
      return {200, rewrite_urls(
                     make_get_services_response(real_ip_, alarm_service_url_))};

    if (tail == "CreatePullPointSubscriptionRequest")
      return {200, rewrite_urls(create_resp_)};

    if (tail == "PullMessagesRequest" || tail == "RenewRequest") {
      std::lock_guard<std::mutex> lk(pull_mu_);
      if (pull_idx_ < pull_responses_.size())
        return {200, rewrite_urls(pull_responses_[pull_idx_++])};
      return {200, empty_pull_};
    }

    return {400, ""};
  }

 private:
  std::string              create_resp_;
  std::vector<std::string> pull_responses_;
  std::string              empty_pull_;
  std::vector<unsigned char> snapshot_jpeg_;
  std::size_t              pull_idx_{0};
  std::mutex               pull_mu_;
};

// ============================================================
// Helpers
// ============================================================

// Load a binary file into a byte vector.
static std::vector<unsigned char> load_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f.is_open()) {
    std::fprintf(stderr, "Fatal: Cannot open: %s\n", path.c_str());
    std::abort();
  }
  auto sz = static_cast<std::size_t>(f.tellg());
  f.seekg(0);
  std::vector<unsigned char> buf(sz);
  f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
  return buf;
}

// Return the directory containing this source file (compile-time path).
static std::string source_dir() {
  std::string f = __FILE__;
  auto slash = f.rfind('/');
  return (slash != std::string::npos) ? f.substr(0, slash + 1) : "./";
}

// Load ONVIF events from a parsed-event JSONL fixture.  Each line is one
// event:
//   {"camera_ip": "...", "topic": "...", "event_time": "...",
//    "property_op": "...", "data": {"name": "value", ...}}
static std::vector<onvif::OnvifEvent> load_event_fixture(
    const std::string& path) {
  std::ifstream f(path);
  if (!f.is_open()) {
    std::fprintf(stderr, "Fatal: cannot open event fixture: %s\n",
                 path.c_str());
    std::abort();
  }
  std::vector<onvif::OnvifEvent> events;
  std::string line;
  size_t line_no = 0;
  while (std::getline(f, line)) {
    ++line_no;
    if (line.empty()) continue;
    onvif::json::Value v;
    if (!onvif::json::parse(line, &v)) {
      std::fprintf(stderr, "Fatal: invalid JSON in %s:%zu\n",
                   path.c_str(), line_no);
      std::abort();
    }
    auto str = [&v](const char* name) {
      const auto* m = v.member(name);
      return (m != nullptr && m->type == onvif::json::Value::Type::kString)
                 ? m->text : std::string();
    };
    onvif::OnvifEvent ev;
    ev.camera_ip   = str("camera_ip");
    ev.topic       = str("topic");
    ev.event_time  = str("event_time");
    ev.property_op = str("property_op");
    const auto* data = v.member("data");
    if (data != nullptr &&
        data->type == onvif::json::Value::Type::kObject) {
      for (const auto& member : data->members) {
        if (member.second.type == onvif::json::Value::Type::kString)
          ev.data[member.first] = member.second.text;
      }
    }
    events.push_back(std::move(ev));
  }
  return events;
}

// Read JPEG dimensions from header only (no full decompress).
// Returns false on error.
static bool jpeg_dims(const std::vector<uint8_t>& data, int* w, int* h) {
  struct JpegErr {
    jpeg_error_mgr base;  // must be first
    bool           fatal{false};
  } err;
  jpeg_decompress_struct info{};
  info.err = jpeg_std_error(&err.base);
  err.base.error_exit = [](j_common_ptr c) {
    reinterpret_cast<JpegErr*>(c->err)->fatal = true;
  };
  err.base.output_message = [](j_common_ptr) {};
  jpeg_create_decompress(&info);
  jpeg_mem_src(&info,
               const_cast<unsigned char*>(
                   reinterpret_cast<const unsigned char*>(data.data())),
               static_cast<unsigned long>(data.size()));  // NOLINT(runtime/int)
  jpeg_read_header(&info, TRUE);
  *w = static_cast<int>(info.image_width);
  *h = static_cast<int>(info.image_height);
  jpeg_destroy_decompress(&info);
  return !err.fatal && *w > 0 && *h > 0;
}

// ============================================================
// MockBackend -- in-memory IDbBackend for testing.
//
// All mutating methods are called under DetectionRecorder::mu_ so no
// additional locking is needed here.
// ============================================================
struct MockBackend : onvif::DetectionRecorder::IDbBackend {
  struct EventRow {
    std::string id;
    std::string camera_ip;
    std::string sdt_json;   // e.g. '["person"]'
    std::string thumb_id;
    uint64_t    start_ms{0};
    bool        ended{false};
    uint64_t    end_ms{0};
  };
  struct SdoRow {
    std::string id;
    std::string event_id;
    std::string camera_ip;
    std::string obj_type;   // "person" or "vehicle"
  };
  struct SdrRow {
    std::string id;
    std::string camera_ip;
    std::string obj_type;
    std::string plate;
    uint64_t    ts_ms{0};
  };
  struct SdtRow {
    std::string id;
    std::string event_id;
    std::string camera_ip;
    std::string obj_type;
    std::string plate;
  };
  struct DetLabelRow {
    std::string      event_id;
    std::string      object_id;  // empty = NULL
    std::vector<int> lids;
  };
  struct ThumbRow {
    std::string id;
    std::string event_id;
    std::string camera_ip;
  };

  struct SdaRow {
    std::string id;
    std::string sdo_id;
    int x1{0}, y1{0}, x2{0}, y2{0};
  };

  std::vector<EventRow>   events;
  std::vector<SdoRow>     sdos;
  std::vector<SdrRow>     sdrs;
  std::vector<SdtRow>     sdts;
  std::vector<ThumbRow>   thumbs;
  std::vector<SdaRow>     sdas;
  struct RingRow {
    std::string id;
    std::string camera_ip;
    std::string thumb_id;
    uint64_t    start_ms{0};
    uint64_t    end_ms{0};
  };
  std::vector<RingRow>    rings;
  std::map<std::string, int> labels;      // name -> simulated lid
  int                        next_lid{0};
  std::vector<DetLabelRow>   det_labels;

  absl::Status create_schema() override { return absl::OkStatus(); }

  void register_camera(const std::string&, const std::string&,
                       const std::string&) override {}

  std::string make_thumbnail_id(const std::string& ip, uint64_t ts_ms) override {
    return ip + "-" + std::to_string(ts_ms);
  }

  bool needs_snapshot() const override { return true; }

  // Last metadata + thumb_fullfov_id passed to insert_event.  Tests that
  // exercise the rich (Protect 7.1+) path read these to assert the
  // version-gated branch produced the right payload; legacy-path tests
  // expect them to remain empty strings.
  std::string last_event_metadata;
  std::string last_event_thumb_fullfov_id;

  void insert_event(const std::string& id, uint64_t ts_ms,
                    const std::string& camera_ip, const std::string& sdt_json,
                    const std::string& thumb_id,
                    const std::string& /*now_str*/,
                    const std::string& metadata,
                    const std::string& thumb_fullfov_id) override {
    events.push_back({id, camera_ip, sdt_json, thumb_id, ts_ms, false, 0});
    last_event_metadata          = metadata;
    last_event_thumb_fullfov_id  = thumb_fullfov_id;
  }

  void insert_ring_event(const std::string& id, uint64_t start_ms,
                         uint64_t end_ms, const std::string& camera_ip,
                         const std::string& thumb_id,
                         const std::string& /*now_str*/) override {
    rings.push_back({id, camera_ip, thumb_id, start_ms, end_ms});
  }

  std::map<std::string, std::string> sdo_attributes;

  void insert_sdo(const std::string& id, const std::string& event_id,
                  const std::string& /*thumb_id*/, const std::string& camera_ip,
                  const std::string& obj_type, const std::string& attributes,
                  uint64_t /*ts_ms*/, const std::string& /*now_str*/) override {
    sdos.push_back({id, event_id, camera_ip, obj_type});
    sdo_attributes[id] = attributes;
  }

  void update_event_end(const std::string& event_id, uint64_t end_ms,
                        const std::string& /*now_str*/) override {
    for (auto& e : events)
      if (e.id == event_id) {
        e.ended = true; e.end_ms = end_ms; break;
      }
  }

  void write_thumbnail(const std::string& thumb_id,
                       const std::string& event_id,
                       const std::string& camera_ip,
                       uint64_t           /*ts_ms*/,
                       const std::string& /*now_str*/,
                       const std::vector<unsigned char>& /*jpeg*/) override {
    thumbs.push_back({thumb_id, event_id, camera_ip});
  }

  void insert_smart_detect_raw(const std::string& id,
                               const std::string& camera_ip,
                               uint64_t ts_ms,
                               const std::string& obj_type,
                               const std::string& plate,
                               const std::string& /*now_str*/) override {
    sdrs.push_back({id, camera_ip, obj_type, plate, ts_ms});
  }

  void insert_smart_detect_track(const std::string& id,
                                  const std::string& event_id,
                                  const std::string& camera_ip,
                                  uint64_t /*start_ms*/,
                                  uint64_t /*end_ms*/,
                                  const std::string& obj_type,
                                  const std::string& plate,
                                  int /*confidence*/,
                                  const std::string& /*now_str*/) override {
    sdts.push_back({id, event_id, camera_ip, obj_type, plate});
  }

  void insert_smart_detect_object_area(
      const std::string& id,
      const std::string& sdo_id,
      int bbox_x1, int bbox_y1, int bbox_x2, int bbox_y2,
      uint64_t /*detected_at_ms*/,
      uint64_t /*last_seen_ms*/,
      const std::string& /*now_str*/) override {
    sdas.push_back({id, sdo_id, bbox_x1, bbox_y1, bbox_x2, bbox_y2});
  }

  // Mirrors the real statement: names missing from `labels` get a fresh
  // lid, and the rows carry the lids current at the time of the call.
  void insert_detection_labels(const std::string&              event_id,
                               const std::string&              object_id,
                               bool                            event_level,
                               const std::vector<std::string>& label_names,
                               const std::string& /*now_str*/) override {
    std::vector<int> lids;
    for (const auto& name : label_names) {
      auto it = labels.find(name);
      if (it == labels.end()) it = labels.emplace(name, ++next_lid).first;
      lids.push_back(it->second);
    }
    if (lids.empty()) return;
    if (event_level) det_labels.push_back({event_id, "", lids});
    if (!object_id.empty()) det_labels.push_back({event_id, object_id, lids});
  }

  struct PlateUpgradeRow {
    std::string event_id;
    std::string metadata;
  };
  std::vector<PlateUpgradeRow> plate_upgrades;

  bool add_event_plate(const std::string& event_id,
                       const std::string& metadata,
                       const std::string& /*now_str*/) override {
    for (auto& e : events) {
      if (e.id != event_id) continue;
      if (e.sdt_json.find("licensePlate") != std::string::npos) return false;
      e.sdt_json = "[\"vehicle\",\"licensePlate\"]";
      plate_upgrades.push_back({event_id, metadata});
      return true;
    }
    return false;
  }

  std::vector<onvif::DetectionRecorder::IDbBackend::EventSummary>
  query_recent_events(int /*days*/) override {
    std::vector<onvif::DetectionRecorder::IDbBackend::EventSummary> result;
    for (const auto& e : events) {
      if (!e.ended) continue;
      onvif::DetectionRecorder::IDbBackend::EventSummary s;
      s.id        = e.id;
      s.camera_id = e.camera_ip;
      s.sdt_json  = e.sdt_json;
      s.start_ms  = e.start_ms;
      s.end_ms    = e.end_ms;
      result.push_back(std::move(s));
    }
    std::sort(result.begin(), result.end(),
      [](const onvif::DetectionRecorder::IDbBackend::EventSummary& a,
         const onvif::DetectionRecorder::IDbBackend::EventSummary& b) {
        if (a.camera_id != b.camera_id) return a.camera_id < b.camera_id;
        if (a.sdt_json  != b.sdt_json)  return a.sdt_json  < b.sdt_json;
        return a.start_ms < b.start_ms;
      });
    return result;
  }

  void coalesce_events(const std::string& into_id,
                        uint64_t           new_end_ms,
                        const std::string& from_id,
                        const std::string& now_str) override {
    update_event_end(into_id, new_end_ms, now_str);
    for (auto it = events.begin(); it != events.end(); ++it) {
      if (it->id == from_id) {
        events.erase(it);
        break;
      }
    }
  }

  // --- Orphan-purge helpers ------------------------------------------------
  //
  // Each method removes rows from the corresponding table whose parent event
  // (by id, or by timestamp range for smartDetectRaws) does not exist.

  int purge_orphaned_smart_detect_raws() override {
    const size_t before = sdrs.size();
    sdrs.erase(std::remove_if(sdrs.begin(), sdrs.end(),
                              [this](const SdrRow& r) {
      for (const auto& e : events) {
        if (e.camera_ip != r.camera_ip) continue;
        if (r.ts_ms >= e.start_ms && (!e.ended || r.ts_ms <= e.end_ms))
          return false;
      }
      return true;
    }), sdrs.end());
    return static_cast<int>(before - sdrs.size());
  }

  int purge_orphaned_thumbnails() override {
    const size_t before = thumbs.size();
    thumbs.erase(std::remove_if(thumbs.begin(), thumbs.end(),
                                [this](const ThumbRow& t) {
      for (const auto& e : events)
        if (e.id == t.event_id) return false;
      return true;
    }), thumbs.end());
    return static_cast<int>(before - thumbs.size());
  }

  int purge_orphaned_smart_detect_objects() override {
    const size_t before = sdos.size();
    sdos.erase(std::remove_if(sdos.begin(), sdos.end(),
                              [this](const SdoRow& s) {
      for (const auto& e : events)
        if (e.id == s.event_id) return false;
      return true;
    }), sdos.end());
    return static_cast<int>(before - sdos.size());
  }

  int purge_orphaned_detection_labels() override {
    const size_t before = det_labels.size();
    det_labels.erase(std::remove_if(det_labels.begin(), det_labels.end(),
                                    [this](const DetLabelRow& d) {
      for (const auto& e : events)
        if (e.id == d.event_id) return false;
      return true;
    }), det_labels.end());
    return static_cast<int>(before - det_labels.size());
  }

  int purge_all_orphaned_rows() override {
    return purge_orphaned_smart_detect_raws()
         + purge_orphaned_thumbnails()
         + purge_orphaned_smart_detect_objects()
         + purge_orphaned_detection_labels();
  }

  int purge_stale_open_events(uint64_t older_than_ms) override {
    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    const uint64_t cutoff = (now > older_than_ms) ? now - older_than_ms : 0;
    int deleted = 0;
    for (auto it = events.begin(); it != events.end(); ) {
      if (!it->ended && it->start_ms < cutoff) {
        const std::string gone_id = it->id;
        sdos.erase(std::remove_if(sdos.begin(), sdos.end(),
            [&](const SdoRow& s) { return s.event_id == gone_id; }),
            sdos.end());
        thumbs.erase(std::remove_if(thumbs.begin(), thumbs.end(),
            [&](const ThumbRow& t) { return t.event_id == gone_id; }),
            thumbs.end());
        det_labels.erase(std::remove_if(det_labels.begin(), det_labels.end(),
            [&](const DetLabelRow& d) { return d.event_id == gone_id; }),
            det_labels.end());
        it = events.erase(it);
        ++deleted;
      } else {
        ++it;
      }
    }
    return deleted;
  }
};

// ============================================================
// Shared emulator / listener helper
// ============================================================

struct TestContext {
  std::string                      ubv_dir;
  // Optional: set before run_standard_script() to inject MACs into CameraConfigs
  // so AlarmNotifier can match them against automation source filters.
  std::string                      mac108;
  std::string                      mac109;
  // Optional: UOS base URL to advertise in GetServices alarm service entries.
  // When set, OnvifListener discovers it and DetectionRecorder activates alarms.
  std::string                      alarm_service_url;
  onvif::CameraConfig              cfg108;
  onvif::CameraConfig              cfg109;
  std::unique_ptr<SnapshotSyntheticEmulator> emu108;
  std::unique_ptr<SnapshotSyntheticEmulator> emu109;
};

// Build and run emulators + listener for a standard 3-detection script.
// Returns after all 6 events (4 from cam108, 2 from cam109) have been seen.
// The recorder is expected to be fully configured by the caller before calling this.
static bool run_standard_script(TestContext& ctx,
                                onvif::DetectionRecorder& recorder) {
  const std::string dir = source_dir();

  std::vector<unsigned char> jpeg108 = load_file(dir + "testdata/snapshot_108.jpg");
  std::vector<unsigned char> jpeg109 = load_file(dir + "testdata/snapshot_109.jpg");

  std::vector<std::string> pulls_108 = {
    make_field_detector_response("Human",   true,  "2026-02-19T10:00:00Z"),
    make_field_detector_response("Vehicle", true,  "2026-02-19T10:00:01Z"),
    make_field_detector_response("Human",   false, "2026-02-19T10:00:10Z"),
    make_field_detector_response("Vehicle", false, "2026-02-19T10:00:11Z"),
  };
  std::vector<std::string> pulls_109 = {
    make_human_shape_response(true,  "2026-02-19T10:00:02Z"),
    make_human_shape_response(false, "2026-02-19T10:00:12Z"),
  };

  ctx.emu108 = std::make_unique<SnapshotSyntheticEmulator>(
    "192.168.1.108", std::move(pulls_108), jpeg108);
  ctx.emu109 = std::make_unique<SnapshotSyntheticEmulator>(
    "192.168.1.109", std::move(pulls_109), jpeg109);
  if (!ctx.alarm_service_url.empty()) {
    ctx.emu108->set_alarm_service_url(ctx.alarm_service_url);
    ctx.emu109->set_alarm_service_url(ctx.alarm_service_url);
  }
  ctx.emu108->start();
  ctx.emu109->start();

  ctx.cfg108.ip                 = ctx.emu108->local_address();
  ctx.cfg108.user               = "admin";
  ctx.cfg108.password           = "test";
  ctx.cfg108.snapshot_url       = ctx.emu108->snapshot_url();
  ctx.cfg108.retry_interval_sec = 1;
  if (!ctx.mac108.empty()) ctx.cfg108.mac = ctx.mac108;

  ctx.cfg109.ip                 = ctx.emu109->local_address();
  ctx.cfg109.user               = "user";
  ctx.cfg109.password           = "test";
  ctx.cfg109.snapshot_url       = ctx.emu109->snapshot_url();
  ctx.cfg109.retry_interval_sec = 1;
  if (!ctx.mac109.empty()) ctx.cfg109.mac = ctx.mac109;

  recorder.set_ubv_dir(ctx.ubv_dir);
  recorder.set_snapshot(ctx.cfg108);
  recorder.set_snapshot(ctx.cfg109);

  std::mutex              mu;
  std::condition_variable cv;
  std::atomic<int>        events_seen{0};
  const int               needed = 6;

  onvif::OnvifListener listener;
  listener.add_camera(ctx.cfg108);
  listener.add_camera(ctx.cfg109);

  std::thread t([&] {
    listener.run([&](const onvif::OnvifEvent& ev) {
      recorder.on_event(ev);
      if (!ev.topic.empty())
        if (++events_seen >= needed) cv.notify_one();
    });
  });

  bool timed_out;
  {
    std::unique_lock<std::mutex> lk(mu);
    timed_out = !cv.wait_for(lk, std::chrono::seconds(30),
                              [&] { return events_seen.load() >= needed; });
  }
  listener.stop();
  t.join();
  return !timed_out;
}

// ============================================================
// Tests
// ============================================================
static void test_detection_e2e(const std::string& ubv_dir) {
  TestContext ctx;
  ctx.ubv_dir = ubv_dir;

  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  bool ok = run_standard_script(ctx, recorder);

  CHECK(ok, "timed out before all detection events arrived");

  // =========================================================
  // Verify events
  // =========================================================
  int total_events = static_cast<int>(bptr->events.size());
  CHECK(total_events == 3,
        "expected 3 event rows, got " + std::to_string(total_events));

  int open_events = 0;
  for (auto& e : bptr->events) if (!e.ended) ++open_events;
  CHECK(open_events == 0,
        "expected 0 open events (no NULL end), got " + std::to_string(open_events));

  int person_events = 0, vehicle_events = 0;
  for (auto& e : bptr->events) {
    if (e.sdt_json == "[\"person\"]")  ++person_events;
    if (e.sdt_json == "[\"vehicle\"]") ++vehicle_events;
  }
  CHECK(person_events == 2,
        "expected 2 person events, got " + std::to_string(person_events));
  CHECK(vehicle_events == 1,
        "expected 1 vehicle event, got " + std::to_string(vehicle_events));

  int no_thumb = 0;
  for (auto& e : bptr->events) if (e.thumb_id.empty()) ++no_thumb;
  CHECK(no_thumb == 0,
        "expected all events to have thumbnailId, got "
        + std::to_string(no_thumb) + " without");

  int cam108_events = 0, cam109_events = 0;
  for (auto& e : bptr->events) {
    if (e.camera_ip == ctx.cfg108.ip) ++cam108_events;
    if (e.camera_ip == ctx.cfg109.ip) ++cam109_events;
  }
  CHECK(cam108_events == 2,
        "expected 2 events for cam108, got " + std::to_string(cam108_events));
  CHECK(cam109_events == 1,
        "expected 1 event for cam109, got " + std::to_string(cam109_events));

  // =========================================================
  // Verify smartDetectObjects
  // =========================================================
  int total_sdo = static_cast<int>(bptr->sdos.size());
  CHECK(total_sdo == 3,
        "expected 3 smartDetectObject rows, got " + std::to_string(total_sdo));

  int person_sdo = 0, vehicle_sdo = 0;
  for (auto& s : bptr->sdos) {
    if (s.obj_type == "person")  ++person_sdo;
    if (s.obj_type == "vehicle") ++vehicle_sdo;
  }
  CHECK(person_sdo == 2,
        "expected 2 person SDOs, got " + std::to_string(person_sdo));
  CHECK(vehicle_sdo == 1,
        "expected 1 vehicle SDO, got " + std::to_string(vehicle_sdo));

  // all eventIds must reference a known event
  int orphan_sdo = 0;
  for (auto& s : bptr->sdos) {
    bool found = false;
    for (auto& e : bptr->events) {
      if (e.id == s.event_id) {
        found = true;
        break;
      }
    }
    if (!found) ++orphan_sdo;
  }
  CHECK(orphan_sdo == 0,
        "expected no orphan SDO rows, got " + std::to_string(orphan_sdo));

  // =========================================================
  // Verify smartDetectRaws
  // =========================================================
  int total_sdr = static_cast<int>(bptr->sdrs.size());
  CHECK(total_sdr == 3,
        "expected 3 smartDetectRaws rows, got " + std::to_string(total_sdr));

  int person_sdr = 0, vehicle_sdr = 0;
  for (auto& s : bptr->sdrs) {
    if (s.obj_type == "person")  ++person_sdr;
    if (s.obj_type == "vehicle") ++vehicle_sdr;
  }
  CHECK(person_sdr == 2,
        "expected 2 person smartDetectRaws rows, got " + std::to_string(person_sdr));
  CHECK(vehicle_sdr == 1,
        "expected 1 vehicle smartDetectRaws row, got " + std::to_string(vehicle_sdr));

  int sdr_zero_ts = 0;
  for (auto& s : bptr->sdrs) if (s.ts_ms == 0) ++sdr_zero_ts;
  CHECK(sdr_zero_ts == 0,
        "expected all smartDetectRaws rows to have non-zero timestamp");

  // =========================================================
  // Verify labels table
  // =========================================================
  // Expected label names: eventType:smartDetectZone, smartDetectType:person,
  // smartDetectType:vehicle (camera:<uuid> omitted -- test configs have no id).
  {
    bool has_event_type = false, has_person = false, has_vehicle = false;
    for (const auto& kv : bptr->labels) {
      if (kv.first == "eventType:smartDetectZone") has_event_type = true;
      if (kv.first == "smartDetectType:person")    has_person     = true;
      if (kv.first == "smartDetectType:vehicle")   has_vehicle    = true;
    }
    CHECK(has_event_type,
          "expected 'eventType:smartDetectZone' label in labels table");
    CHECK(has_person,
          "expected 'smartDetectType:person' label in labels table");
    CHECK(has_vehicle,
          "expected 'smartDetectType:vehicle' label in labels table");
  }

  // =========================================================
  // Verify detectionLabels rows
  // =========================================================
  // Each detection event needs one event-level row (objectId empty) so that
  // Protect's find-anything INNER JOIN on detectionLabels returns the event.
  {
    int dl_event_rows = 0;
    for (const auto& dl : bptr->det_labels)
      if (dl.object_id.empty()) ++dl_event_rows;
    CHECK(dl_event_rows == 3,
          "expected 3 event-level detectionLabels rows (objectId NULL), got "
          + std::to_string(dl_event_rows));
  }

  // Each SDO also needs an object-level row (objectId = sdo.id).
  {
    int dl_sdo_rows = 0;
    for (const auto& dl : bptr->det_labels)
      if (!dl.object_id.empty()) ++dl_sdo_rows;
    CHECK(dl_sdo_rows == 3,
          "expected 3 object-level detectionLabels rows (objectId = sdo.id), got "
          + std::to_string(dl_sdo_rows));
  }

  // Every detectionLabels row must carry at least 2 label lids
  // (eventType:smartDetectZone + smartDetectType:<type>).
  {
    int dl_few_labels = 0;
    for (const auto& dl : bptr->det_labels)
      if (dl.lids.size() < 2) ++dl_few_labels;
    CHECK(dl_few_labels == 0,
          "expected all detectionLabels rows to carry >= 2 label lids, "
          + std::to_string(dl_few_labels) + " had fewer");
  }

  // All detectionLabels rows must reference a known event.
  {
    int orphan_dl = 0;
    for (const auto& dl : bptr->det_labels) {
      bool found = false;
      for (const auto& e : bptr->events) {
        if (e.id == dl.event_id) {
          found = true;
          break;
        }
      }
      if (!found) ++orphan_dl;
    }
    CHECK(orphan_dl == 0,
          "expected no orphan detectionLabels rows, got "
          + std::to_string(orphan_dl));
  }

  // Object-level rows must reference a known SDO.
  {
    int orphan_sdo_dl = 0;
    for (const auto& dl : bptr->det_labels) {
      if (dl.object_id.empty()) continue;
      bool found = false;
      for (const auto& s : bptr->sdos) {
        if (s.id == dl.object_id) {
          found = true;
          break;
        }
      }
      if (!found) ++orphan_sdo_dl;
    }
    CHECK(orphan_sdo_dl == 0,
          "expected no detectionLabels rows with unknown objectId, got "
          + std::to_string(orphan_sdo_dl));
  }

  // =========================================================
  // Verify buffer padding: end - start >= pre_buffer + post_buffer (4000 ms)
  // =========================================================
  {
    int padded = 0;
    for (auto& e : bptr->events)
      if (e.ended && (e.end_ms - e.start_ms) >= 4000) ++padded;
    CHECK(padded == 3,
          "expected all 3 events to have end-start >= 4000 ms (2s pre + 2s post), got "
          + std::to_string(padded));
  }

  // =========================================================
  // Verify UBV thumbnail files
  // =========================================================
  const std::string ubv108 = ubv_dir + "/" + ctx.cfg108.ip + "_thumbnails.ubv";
  const std::string ubv109 = ubv_dir + "/" + ctx.cfg109.ip + "_thumbnails.ubv";

  // cam108: 2 frames (human start + vehicle start)
  {
    auto frames_or = ubv::decode(ubv108);
    if (!frames_or.ok()) {
      CHECK(false, std::string("ubv::decode failed for cam108: ")
                   + std::string(frames_or.status().message()));
    } else {
      const auto& frames = *frames_or;
      CHECK(frames.size() == 2,
            "expected 2 UBV frames for cam108, got " + std::to_string(frames.size()));
      for (std::size_t i = 0; i < frames.size(); ++i) {
        bool valid = frames[i].jpeg.size() >= 2
                  && frames[i].jpeg[0] == 0xff
                  && frames[i].jpeg[1] == 0xd8;
        CHECK(valid, "cam108 UBV frame " + std::to_string(i) + " is not a valid JPEG");
      }
    }
  }

  // cam109: 1 frame (human start)
  {
    auto frames_or = ubv::decode(ubv109);
    if (!frames_or.ok()) {
      CHECK(false, std::string("ubv::decode failed for cam109: ")
                   + std::string(frames_or.status().message()));
    } else {
      const auto& frames = *frames_or;
      CHECK(frames.size() == 1,
            "expected 1 UBV frame for cam109, got " + std::to_string(frames.size()));
      if (!frames.empty()) {
        bool valid = frames[0].jpeg.size() >= 2
                  && frames[0].jpeg[0] == 0xff
                  && frames[0].jpeg[1] == 0xd8;
        CHECK(valid, "cam109 UBV frame 0 is not a valid JPEG");
      }
    }
  }
}

// ============================================================
// Buffer padding test -- custom pre/post values
// ============================================================
static void test_buffer_padding(const std::string& ubv_dir) {
  TestContext ctx;
  ctx.ubv_dir = ubv_dir;

  const uint32_t pre_sec  = 1;
  const uint32_t post_sec = 3;
  const uint64_t min_span = (pre_sec + post_sec) * 1000;  // 4000 ms

  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_buffer(pre_sec, post_sec);

  bool ok = run_standard_script(ctx, recorder);
  CHECK(ok, "buffer test: timed out before all events arrived");

  // All events must have end-start >= pre+post ms.
  int padded = 0;
  for (auto& e : bptr->events)
    if (e.ended && (e.end_ms - e.start_ms) >= min_span) ++padded;
  CHECK(padded == 3,
        "expected all 3 events span >= " + std::to_string(min_span)
        + " ms (1s pre + 3s post), got " + std::to_string(padded));

  // end-start should NOT be >= (pre+post+1)*1000 -- sanity upper-bound
  // (events arrive in rapid succession so the raw interval is well under 1 s).
  int over = 0;
  for (auto& e : bptr->events)
    if (e.ended && (e.end_ms - e.start_ms) >= min_span + 1000) ++over;
  CHECK(over == 0,
        "expected no events with span >= " + std::to_string(min_span + 1000)
        + " ms (raw detection too short to reach that), got "
        + std::to_string(over));
}

// ============================================================
// Run a single-camera scripted listener test.
// Drives the given emulator until `needed` non-empty-topic events arrive.
// Returns false on timeout.
static bool run_single_camera(SnapshotSyntheticEmulator& emu,
                               onvif::DetectionRecorder&  recorder,
                               int                        needed) {
  onvif::CameraConfig cfg;
  cfg.ip                 = emu.local_address();
  cfg.user               = "admin";
  cfg.password           = "password";
  cfg.snapshot_url       = emu.snapshot_url();
  cfg.retry_interval_sec = 1;
  recorder.set_snapshot(cfg);

  std::mutex              mu;
  std::condition_variable cv;
  std::atomic<int>        events_seen{0};

  onvif::OnvifListener listener;
  listener.add_camera(cfg);

  std::thread t([&] {
    listener.run([&](const onvif::OnvifEvent& ev) {
      recorder.on_event(ev);
      if (!ev.topic.empty())
        if (++events_seen >= needed) cv.notify_one();
    });
  });

  bool timed_out;
  {
    std::unique_lock<std::mutex> lk(mu);
    timed_out = !cv.wait_for(lk, std::chrono::seconds(30),
                              [&] { return events_seen.load() >= needed; });
  }
  listener.stop();
  t.join();
  return !timed_out;
}

// ============================================================
// CellMotionDetector classification test
// ============================================================
static void test_cell_motion_classification(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  const std::string real_ip = "192.168.1.200";
  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu(real_ip,
    {make_cell_motion_response(true,  "2026-03-21T10:00:00Z"),
     make_cell_motion_response(false, "2026-03-21T10:00:05Z")},
    jpeg);
  emu.start();

  onvif::CameraConfig cfg;
  cfg.ip                 = emu.local_address();
  cfg.user               = "admin";
  cfg.password           = "password";
  cfg.snapshot_url       = emu.snapshot_url();
  cfg.retry_interval_sec = 1;

  recorder.set_snapshot(cfg);

  std::mutex              mu;
  std::condition_variable cv;
  std::atomic<int>        events_seen{0};
  const int               needed = 2;

  onvif::OnvifListener listener;
  listener.add_camera(cfg);

  std::thread t([&] {
    listener.run([&](const onvif::OnvifEvent& ev) {
      recorder.on_event(ev);
      if (!ev.topic.empty())
        if (++events_seen >= needed) cv.notify_one();
    });
  });

  bool timed_out;
  {
    std::unique_lock<std::mutex> lk(mu);
    timed_out = !cv.wait_for(lk, std::chrono::seconds(30),
                              [&] { return events_seen.load() >= needed; });
  }

  listener.stop();
  t.join();

  CHECK(!timed_out, "timed out waiting for cell-motion events");
  CHECK(events_seen.load() >= 2, "expected >= 2 cell-motion events");

  int events = static_cast<int>(bptr->events.size());
  CHECK(events == 1, "expected 1 detection interval, got " + std::to_string(events));

  int person_sdo = 0;
  for (auto& s : bptr->sdos) if (s.obj_type == "person") ++person_sdo;
  CHECK(person_sdo == 1,
        "expected 1 person SDO from CellMotionDetector, got "
        + std::to_string(person_sdo));

  int sdr = static_cast<int>(bptr->sdrs.size());
  CHECK(sdr == 1,
        "cell_motion: expected 1 smartDetectRaws row, got " + std::to_string(sdr));
}

// ============================================================
// MotionAlarm fallback test
// ============================================================
static void test_motion_alarm_fallback(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.201",
    {make_motion_alarm_response(true,  "2026-03-22T10:00:00Z"),
     make_motion_alarm_response(false, "2026-03-22T10:00:05Z")},
    jpeg);
  emu.start();

  bool ok = run_single_camera(emu, recorder, 2);
  CHECK(ok, "motion_alarm_fallback: timed out");

  int events = static_cast<int>(bptr->events.size());
  CHECK(events == 1,
        "motion_alarm_fallback: expected 1 detection, got " + std::to_string(events));

  int person_sdo = 0;
  for (auto& s : bptr->sdos) if (s.obj_type == "person") ++person_sdo;
  CHECK(person_sdo == 1,
        "motion_alarm_fallback: expected 1 person SDO, got "
        + std::to_string(person_sdo));

  int sdr = static_cast<int>(bptr->sdrs.size());
  CHECK(sdr == 1,
        "motion_alarm_fallback: expected 1 smartDetectRaws row, got "
        + std::to_string(sdr));
}

// ============================================================
// CellMotionDetector suppresses MotionAlarm test
// ============================================================
static void test_cell_motion_suppresses_alarm(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.202",
    {make_cell_motion_response(true,  "2026-03-22T10:01:00Z"),
     make_motion_alarm_response(true,  "2026-03-22T10:01:00Z"),
     make_cell_motion_response(false, "2026-03-22T10:01:05Z"),
     make_motion_alarm_response(false, "2026-03-22T10:01:05Z")},
    jpeg);
  emu.start();

  bool ok = run_single_camera(emu, recorder, 4);
  CHECK(ok, "cell_motion_suppresses_alarm: timed out");

  int events = static_cast<int>(bptr->events.size());
  CHECK(events == 1,
        "cell_motion_suppresses_alarm: expected 1 detection (not 2), got "
        + std::to_string(events));

  int open_events = 0;
  for (auto& e : bptr->events) if (!e.ended) ++open_events;
  CHECK(open_events == 0,
        "cell_motion_suppresses_alarm: expected 0 open events, got "
        + std::to_string(open_events));

  int sdr = static_cast<int>(bptr->sdrs.size());
  CHECK(sdr == 1,
        "cell_motion_suppresses_alarm: expected 1 smartDetectRaws row (not 2), got "
        + std::to_string(sdr));
}

// ============================================================
// AI events suppress CellMotionDetector test
// ============================================================
static void test_ai_suppresses_cell_motion(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.203",
    {make_field_detector_response("Human", true,  "2026-03-22T10:02:00Z"),
     make_cell_motion_response(true,              "2026-03-22T10:02:00Z"),
     make_field_detector_response("Human", false, "2026-03-22T10:02:05Z"),
     make_cell_motion_response(false,             "2026-03-22T10:02:05Z")},
    jpeg);
  emu.start();

  bool ok = run_single_camera(emu, recorder, 4);
  CHECK(ok, "ai_suppresses_cell_motion: timed out");

  int events = static_cast<int>(bptr->events.size());
  CHECK(events == 1,
        "ai_suppresses_cell_motion: expected 1 detection (AI only, not 2), got "
        + std::to_string(events));

  int open_events = 0;
  for (auto& e : bptr->events) if (!e.ended) ++open_events;
  CHECK(open_events == 0,
        "ai_suppresses_cell_motion: expected 0 open events, got "
        + std::to_string(open_events));

  int person_sdo = 0;
  for (auto& s : bptr->sdos) if (s.obj_type == "person") ++person_sdo;
  CHECK(person_sdo == 1,
        "ai_suppresses_cell_motion: expected 1 person SDO, got "
        + std::to_string(person_sdo));

  int sdr = static_cast<int>(bptr->sdrs.size());
  CHECK(sdr == 1,
        "ai_suppresses_cell_motion: expected 1 smartDetectRaws row (not 2), got "
        + std::to_string(sdr));
}

// ============================================================
// Thumbnail crop-dimension test
//
// Verifies that stored UBV thumbnails have the dimensions produced by
// smart_crop (square with side == min(orig_w, orig_h)):
//   snapshot_108.jpg  2560×1440 → 1440×1440
//   snapshot_109.jpg   720×480  →  480×480
// ============================================================
static void test_thumbnail_crop_dimensions(const std::string& ubv_dir) {
  TestContext ctx;
  ctx.ubv_dir = ubv_dir;

  auto backend = std::make_unique<MockBackend>();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;

  bool ok = run_standard_script(ctx, recorder);
  CHECK(ok, "thumb_crop_dims: timed out before all events arrived");
  if (!ok) return;

  // cam108: snapshot_108.jpg 2560×1440; no ONVIF bbox, no detector →
  // stored uncropped (full 2560×1440).
  {
    const std::string ubv_path =
        ubv_dir + "/" + ctx.cfg108.ip + "_thumbnails.ubv";
    auto frames_or = ubv::decode(ubv_path);
    if (!frames_or.ok()) {
      CHECK(false, "thumb_crop_dims: ubv::decode failed for cam108: "
                   + std::string(frames_or.status().message()));
    } else {
      const auto& frames = *frames_or;
      CHECK(!frames.empty(), "thumb_crop_dims: cam108 has no UBV frames");
      for (std::size_t i = 0; i < frames.size(); ++i) {
        int w = 0, h = 0;
        bool ok_d = jpeg_dims(frames[i].jpeg, &w, &h);
        CHECK(ok_d, "thumb_crop_dims: cam108 frame " + std::to_string(i)
                    + " not a valid JPEG");
        CHECK(w == 2560 && h == 1440,
              "thumb_crop_dims: cam108 frame " + std::to_string(i)
              + " expected 2560×1440, got "
              + std::to_string(w) + "×" + std::to_string(h));
      }
    }
  }

  // cam109: snapshot_109.jpg 720×480; no ONVIF bbox, no detector →
  // stored uncropped (full 720×480).
  {
    const std::string ubv_path =
        ubv_dir + "/" + ctx.cfg109.ip + "_thumbnails.ubv";
    auto frames_or = ubv::decode(ubv_path);
    if (!frames_or.ok()) {
      CHECK(false, "thumb_crop_dims: ubv::decode failed for cam109: "
                   + std::string(frames_or.status().message()));
    } else {
      const auto& frames = *frames_or;
      CHECK(!frames.empty(), "thumb_crop_dims: cam109 has no UBV frames");
      for (std::size_t i = 0; i < frames.size(); ++i) {
        int w = 0, h = 0;
        bool ok_d = jpeg_dims(frames[i].jpeg, &w, &h);
        CHECK(ok_d, "thumb_crop_dims: cam109 frame " + std::to_string(i)
                    + " not a valid JPEG");
        CHECK(w == 720 && h == 480,
              "thumb_crop_dims: cam109 frame " + std::to_string(i)
              + " expected 720×480, got "
              + std::to_string(w) + "×" + std::to_string(h));
      }
    }
  }
}

// ============================================================
// Snapshot fetch over HTTP Digest
// ============================================================

// A camera with ONVIF authentication set to Digest challenges every request,
// snapshot GET included.  The thumbnail must still be fetched and stored.
static void test_snapshot_http_digest(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.201",
    {make_cell_motion_response(true,  "2026-03-21T10:00:00Z"),
     make_cell_motion_response(false, "2026-03-21T10:00:05Z")},
    jpeg);
  emu.require_http_digest("admin", "password");
  emu.start();

  const bool ok = run_single_camera(emu, recorder, 2);
  CHECK(ok, "snapshot_http_digest: timed out before events arrived");
  if (!ok) return;

  const std::string ubv_path =
      ubv_dir + "/" + emu.local_address() + "_thumbnails.ubv";
  auto frames_or = ubv::decode(ubv_path);
  if (!frames_or.ok()) {
    CHECK(false, "snapshot_http_digest: ubv::decode failed: "
                 + std::string(frames_or.status().message()));
    return;
  }
  const auto& frames = *frames_or;
  CHECK(!frames.empty(), "snapshot_http_digest: no thumbnails stored");
  if (frames.empty()) return;
  int w = 0, h = 0;
  CHECK(jpeg_dims(frames[0].jpeg, &w, &h),
        "snapshot_http_digest: stored frame is not a valid JPEG");
  CHECK(w == 2560 && h == 1440,
        "snapshot_http_digest: expected 2560x1440, got "
        + std::to_string(w) + "x" + std::to_string(h));
}

// ============================================================
// Thumbnail hook tests
// ============================================================

// Stands in for an external thumbnail service: any POST to /hook gets a
// fixed JPEG back; every other path is a 404.
class ThumbnailHookEmulator : public OnvifCameraEmulator {
 public:
  explicit ThumbnailHookEmulator(std::vector<unsigned char> jpeg,
                                 int delay_ms = 0)
    : OnvifCameraEmulator("127.0.0.1"), jpeg_(std::move(jpeg)),
      delay_ms_(delay_ms) {}
  // Stop the server -- waiting for a delayed reply still in flight --
  // before jpeg_ is destroyed; the base destructor would only stop it
  // afterwards.
  ~ThumbnailHookEmulator() override { stop(); }

  std::string url(const std::string& path) const {
    return "http://127.0.0.1:" + std::to_string(port()) + path;
  }
  int calls() const { return calls_.load(); }

 protected:
  std::pair<int, std::string> handle(const std::string& path,
                                     const std::string& /*soap_action*/,
                                     const std::string& body) override {
    if (path != "/hook") return {404, ""};
    calls_.fetch_add(1);
    if (body.size() < 4) return {400, ""};
    if (delay_ms_ > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
    return {200, std::string(reinterpret_cast<const char*>(jpeg_.data()),
                             jpeg_.size())};
  }

 private:
  std::vector<unsigned char> jpeg_;
  int delay_ms_;
  std::atomic<int> calls_{0};
};

// Every UBV thumbnail frame stored for @p ip must be @p want_w x @p want_h.
static void check_thumb_dims(const std::string& ubv_dir, const std::string& ip,
                             int want_w, int want_h, const std::string& tag) {
  auto frames_or = ubv::decode(ubv_dir + "/" + ip + "_thumbnails.ubv");
  if (!frames_or.ok()) {
    CHECK(false, tag + ": ubv::decode failed for " + ip + ": "
                 + std::string(frames_or.status().message()));
    return;
  }
  CHECK(!frames_or->empty(), tag + ": " + ip + " has no UBV frames");
  for (std::size_t i = 0; i < frames_or->size(); ++i) {
    int w = 0, h = 0;
    CHECK(jpeg_dims((*frames_or)[i].jpeg, &w, &h),
          tag + ": " + ip + " frame " + std::to_string(i) + " not a JPEG");
    CHECK(w == want_w && h == want_h,
          tag + ": " + ip + " frame " + std::to_string(i) + " expected "
          + std::to_string(want_w) + "x" + std::to_string(want_h) + ", got "
          + std::to_string(w) + "x" + std::to_string(h));
  }
}

// A per-test directory under @p base.  UBV files are named by camera
// ip:port, and a later test's emulator can reuse an earlier test's port,
// so a shared directory lets one test read another's frames.
static std::string fresh_subdir(const std::string& base, const std::string& name) {
  std::string tmpl = base + "/" + name + "_XXXXXX";
  if (::mkdtemp(&tmpl[0]) == nullptr) return base;
  return tmpl;
}

// A hook that answers 200 + JPEG replaces the thumbnail of every new event.
static void test_thumbnail_hook_replaces(const std::string& ubv_dir) {
  ThumbnailHookEmulator hook(
      load_file(source_dir() + "testdata/security_cam_vehicle.jpg"));  // 1050x656
  hook.start();

  TestContext ctx;
  ctx.ubv_dir = ubv_dir;
  auto backend = std::make_unique<MockBackend>();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_thumbnail_hook(hook.url("/hook"), 5000);

  bool ok = run_standard_script(ctx, recorder);
  CHECK(ok, "thumb_hook_replaces: timed out before all events arrived");
  if (!ok) return;

  CHECK(hook.calls() >= 3, "thumb_hook_replaces: expected one hook call per new "
                           "event (3), got " + std::to_string(hook.calls()));
  check_thumb_dims(ubv_dir, ctx.cfg108.ip, 1050, 656, "thumb_hook_replaces");
  check_thumb_dims(ubv_dir, ctx.cfg109.ip, 1050, 656, "thumb_hook_replaces");
}

// A hook that answers 200 with something that is not a decodable JPEG
// (here: bytes that start like one) is ignored.
static void test_thumbnail_hook_rejects_non_jpeg(const std::string& ubv_dir) {
  ThumbnailHookEmulator hook({0xFF, 0xD8, 0xFF, 0xE0, '{', '}'});
  hook.start();

  TestContext ctx;
  ctx.ubv_dir = ubv_dir;
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(
      std::make_unique<MockBackend>());
  CHECK(rec_or.ok(), "thumb_hook_non_jpeg: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_thumbnail_hook(hook.url("/hook"), 5000);

  bool ok = run_standard_script(ctx, recorder);
  CHECK(ok, "thumb_hook_non_jpeg: timed out before all events arrived");
  if (!ok) return;
  CHECK(hook.calls() >= 3, "thumb_hook_non_jpeg: hook should be called");
  check_thumb_dims(ubv_dir, ctx.cfg108.ip, 2560, 1440, "thumb_hook_non_jpeg");
  check_thumb_dims(ubv_dir, ctx.cfg109.ip, 720, 480, "thumb_hook_non_jpeg");
}

// A hook slower than its timeout is abandoned and the built-in thumbnail
// is kept.
static void test_thumbnail_hook_timeout(const std::string& ubv_dir) {
  ThumbnailHookEmulator hook(
      load_file(source_dir() + "testdata/security_cam_vehicle.jpg"), 2500);
  hook.start();

  TestContext ctx;
  ctx.ubv_dir = ubv_dir;
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(
      std::make_unique<MockBackend>());
  CHECK(rec_or.ok(), "thumb_hook_timeout: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_thumbnail_hook(hook.url("/hook"), 1000);

  bool ok = run_standard_script(ctx, recorder);
  CHECK(ok, "thumb_hook_timeout: timed out before all events arrived");
  if (!ok) return;
  CHECK(hook.calls() >= 3, "thumb_hook_timeout: hook should be called");
  check_thumb_dims(ubv_dir, ctx.cfg108.ip, 2560, 1440, "thumb_hook_timeout");
  check_thumb_dims(ubv_dir, ctx.cfg109.ip, 720, 480, "thumb_hook_timeout");
}

// A hook that fails (here a 404) leaves the built-in thumbnail in place.
static void test_thumbnail_hook_fallback(const std::string& ubv_dir) {
  ThumbnailHookEmulator hook(
      load_file(source_dir() + "testdata/security_cam_vehicle.jpg"));
  hook.start();

  TestContext ctx;
  ctx.ubv_dir = ubv_dir;
  auto backend = std::make_unique<MockBackend>();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_thumbnail_hook(hook.url("/missing"), 5000);

  bool ok = run_standard_script(ctx, recorder);
  CHECK(ok, "thumb_hook_fallback: timed out before all events arrived");
  if (!ok) return;

  CHECK(hook.calls() == 0, "thumb_hook_fallback: /hook must not have been hit");
  check_thumb_dims(ubv_dir, ctx.cfg108.ip, 2560, 1440, "thumb_hook_fallback");
  check_thumb_dims(ubv_dir, ctx.cfg109.ip, 720, 480, "thumb_hook_fallback");
}

// ============================================================
// ONVIF BoundingBox crop test
// ============================================================
static void test_onvif_bbox_crop(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.210",
    {make_field_detector_with_bbox_response(
         "Human", true,  "2026-03-24T10:00:00Z", -0.5f, -0.5f, 0.5f, 0.5f),
     make_field_detector_with_bbox_response(
         "Human", false, "2026-03-24T10:00:05Z", -0.5f, -0.5f, 0.5f, 0.5f)},
    jpeg);
  emu.start();

  onvif::CameraConfig cfg;
  cfg.ip                 = emu.local_address();
  cfg.user               = "admin";
  cfg.password           = "password";
  cfg.snapshot_url       = emu.snapshot_url();
  cfg.retry_interval_sec = 1;
  recorder.set_snapshot(cfg);

  std::mutex              mu;
  std::condition_variable cv;
  std::atomic<int>        events_seen{0};
  const int               needed = 2;

  onvif::OnvifListener listener;
  listener.add_camera(cfg);

  std::thread t([&] {
    listener.run([&](const onvif::OnvifEvent& ev) {
      recorder.on_event(ev);
      if (!ev.topic.empty())
        if (++events_seen >= needed) cv.notify_one();
    });
  });

  bool timed_out;
  {
    std::unique_lock<std::mutex> lk(mu);
    timed_out = !cv.wait_for(lk, std::chrono::seconds(30),
                              [&] { return events_seen.load() >= needed; });
  }
  listener.stop();
  t.join();

  CHECK(!timed_out, "onvif_bbox_crop: timed out");
  if (timed_out) return;

  const std::string ubv_path = ubv_dir + "/" + cfg.ip + "_thumbnails.ubv";
  auto frames_or = ubv::decode(ubv_path);
  if (!frames_or.ok()) {
    CHECK(false, "onvif_bbox_crop: ubv::decode failed: "
                 + std::string(frames_or.status().message()));
    return;
  }
  const auto& frames = *frames_or;
  CHECK(frames.size() == 1,
        "onvif_bbox_crop: expected 1 UBV frame, got "
        + std::to_string(frames.size()));
  if (frames.empty()) return;

  int w = 0, h = 0;
  bool ok_d = jpeg_dims(frames[0].jpeg, &w, &h);
  CHECK(ok_d, "onvif_bbox_crop: stored frame is not a valid JPEG");

  // smart_crop of 2560×1440 yields 1440×1440; bbox crop must differ
  CHECK(!(w == 1440 && h == 1440),
        "onvif_bbox_crop: got smart_crop dims 1440×1440 — bbox was ignored");
  CHECK(w > 0 && h > 0, "onvif_bbox_crop: zero crop dimensions");
}

// The actions member of an alarm that notifies the "test-user-id" UniFi OS
// user by push.  AlarmNotifier sends nothing for an alarm without one.
// The AlarmNotifier tests below run against a fake Protect on a Local
// Alarm Manager console: no UniFi OS (nothing listens on port 1) and the
// mode fixed to Local, so nothing on the test host is contacted.
static constexpr char kNoUos[] = "http://127.0.0.1:1";
static std::optional<bool> local_console() { return false; }

static const char kPushAction[] =
    R"("actions":[{"type":"SEND_NOTIFICATION","metadata":{"receivers":[)"
    R"({"user":"test-protect-user","ucoreUser":"test-user-id",)"
    R"("channels":["push"],"schedules":[]}]},"order":-1}])";

// ============================================================
// AlarmNotifier: single person automation fires exactly once on person detection
// ============================================================
static void test_alarm_notify_person() {
  const std::string automations =
    std::string("[{\"id\":\"aaa111\",\"enable\":true,\"deleted\":false,"
    "\"sources\":[],"
    "\"conditions\":[{\"condition\":{\"type\":\"is\",\"source\":\"person\"}}],") +
    kPushAction + "}]";

  UosEmulator uos;
  uos.set_alarms_json(automations);
  uos.start();

  onvif::ProtectUserIdProvider uid("test-user-id", "");
  onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
  notifier.set_mode_probe(local_console);
  notifier.refresh_alarms();
  notifier.notify("person", "AABBCCDDEEFF", "event-uuid-abc", 1234567890000ULL);

  const auto posted = uos.triggered_automations();
  CHECK(posted.size() == 1,
        "alarm_notify_person: expected 1 POST, got "
        + std::to_string(posted.size()));

  if (!posted.empty()) {
    CHECK(posted[0].find("aaa111") != std::string::npos,
          "alarm_notify_person: POST path missing automation ID");
  }
}

// ============================================================
// AlarmNotifier: type filtering — person automation ignores vehicle events;
// vehicle automation ignores person events
// ============================================================
static void test_alarm_type_filtering() {
  const std::string automations =
    std::string("[{\"id\":\"person_auto\",\"enable\":true,\"deleted\":false,"
    "\"sources\":[],"
    "\"conditions\":[{\"condition\":{\"type\":\"is\",\"source\":\"person\"}}],") +
    kPushAction + "},"
    "{\"id\":\"vehicle_auto\",\"enable\":true,\"deleted\":false,"
    "\"sources\":[],"
    "\"conditions\":[{\"condition\":{\"type\":\"is\",\"source\":\"vehicle\"}}]," +
    kPushAction + "}]";

  UosEmulator uos;
  uos.set_alarms_json(automations);
  uos.start();

  onvif::ProtectUserIdProvider uid("test-user-id", "");
  onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
  notifier.set_mode_probe(local_console);
  notifier.refresh_alarms();

  // Person detection → only person automation fires.
  notifier.notify("person", "112233445566", "evt-p", 1000ULL);
  {
    const auto p = uos.triggered_automations();
    CHECK(p.size() == 1,
          "alarm_type_filtering: person: expected 1 POST, got "
          + std::to_string(p.size()));
    if (!p.empty()) {
      CHECK(p[0].find("person_auto") != std::string::npos,
            "alarm_type_filtering: person POST must reference person automation");
      CHECK(p[0].find("vehicle_auto") == std::string::npos,
            "alarm_type_filtering: person POST must not reference vehicle automation");
    }
  }

  // Vehicle detection → only vehicle automation fires.
  notifier.notify("vehicle", "112233445566", "evt-v", 2000ULL);
  {
    const auto p = uos.triggered_automations();
    CHECK(p.size() == 2,
          "alarm_type_filtering: vehicle: expected 2 total POSTs, got "
          + std::to_string(p.size()));
    if (p.size() == 2) {
      CHECK(p[1].find("vehicle_auto") != std::string::npos,
            "alarm_type_filtering: vehicle POST must reference vehicle automation");
      CHECK(p[1].find("person_auto") == std::string::npos,
            "alarm_type_filtering: vehicle POST must not reference person automation");
    }
  }
}

// ============================================================
// AlarmNotifier: empty automation list → zero POSTs
// ============================================================
static void test_alarm_no_alarms() {
  UosEmulator uos;
  uos.set_alarms_json("[]");
  uos.start();

  onvif::ProtectUserIdProvider uid("test-user-id", "");
  onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
  notifier.set_mode_probe(local_console);
  notifier.refresh_alarms();
  notifier.notify("person", "AABBCCDDEEFF", "evt-x", 999ULL);

  const auto posted = uos.triggered_automations();
  CHECK(posted.empty(),
        "alarm_no_alarms: expected 0 POSTs, got " + std::to_string(posted.size()));
}

// ============================================================
// AlarmNotifier: Protect API unreachable → no crash, no POSTs
// ============================================================
static void test_alarm_uos_unreachable() {
  // Port 1 is never open for regular users; curl returns ECONNREFUSED immediately.
  onvif::ProtectUserIdProvider uid("test-user-id", "");
  onvif::AlarmNotifier notifier("http://127.0.0.1:1", &uid, "", kNoUos);
  notifier.set_mode_probe(local_console);
  notifier.refresh_alarms();  // must not crash
  notifier.notify("person", "AABBCCDDEEFF", "evt-y", 500ULL);  // must not crash
  CHECK(true, "alarm_uos_unreachable: did not crash or hang");
}

// ============================================================
// Alarm integration e2e:
//   DetectionRecorder + AlarmNotifier + camera emulators + UosEmulator
//
// Standard 3-detection script (2 person + 1 vehicle) with two real cameras.
// Verifies UOS receives exactly 3 POSTs matching the detection types and
// that every POST includes the camera MAC in the scope.
// ============================================================
static void test_alarm_integration_e2e(const std::string& ubv_dir) {
  const std::string automations =
    std::string("[{\"id\":\"person_auto\",\"enable\":true,\"deleted\":false,"
    "\"sources\":[],"
    "\"conditions\":[{\"condition\":{\"type\":\"is\",\"source\":\"person\"}}],") +
    kPushAction + "},"
    "{\"id\":\"vehicle_auto\",\"enable\":true,\"deleted\":false,"
    "\"sources\":[],"
    "\"conditions\":[{\"condition\":{\"type\":\"is\",\"source\":\"vehicle\"}}]," +
    kPushAction + "}]";

  UosEmulator uos;
  uos.set_alarms_json(automations);
  uos.start();

  onvif::ProtectUserIdProvider uid("test-user-id", "");
  onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
  notifier.set_mode_probe(local_console);
  notifier.refresh_alarms();

  TestContext ctx;
  ctx.ubv_dir           = ubv_dir;
  ctx.mac108            = "A1B2C3D4E5F6";
  ctx.mac109            = "B2C3D4E5F6A7";
  // Advertise the UOS alarm service in GetServices so the listener discovers it
  // and DetectionRecorder activates alarm notification for these cameras.
  ctx.alarm_service_url = uos.base_url();

  auto backend = std::make_unique<MockBackend>();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("alarm_integration_e2e: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_alarm_notifier(&notifier);

  bool ok = run_standard_script(ctx, recorder);
  CHECK(ok, "alarm_integration_e2e: timed out before all detection events arrived");
  if (!ok) return;

  // Standard script: cam108 emits Human+Vehicle (2 detections),
  // cam109 emits Human (1 detection).
  // With 1 person alarm + 1 vehicle alarm:
  //   2 person detections × 1 alarm = 2 POSTs
  //   1 vehicle detection × 1 alarm = 1 POST
  //   Total: 3 POSTs
  // posted_events() now returns URL paths like /api/automations/{id}/run.
  const auto posted = uos.triggered_automations();
  CHECK(posted.size() == 3,
        "alarm_integration_e2e: expected 3 POSTs (2 person + 1 vehicle), got "
        + std::to_string(posted.size()));

  int person_posts = 0, vehicle_posts = 0;
  for (const auto& path : posted) {
    if (path.find("person_auto")  != std::string::npos) ++person_posts;
    if (path.find("vehicle_auto") != std::string::npos) ++vehicle_posts;
  }
  CHECK(person_posts == 2,
        "alarm_integration_e2e: expected 2 person POSTs, got "
        + std::to_string(person_posts));
  CHECK(vehicle_posts == 1,
        "alarm_integration_e2e: expected 1 vehicle POST, got "
        + std::to_string(vehicle_posts));

  // Every notification must name the automation it fired.  Deliberately
  // not asserting the transport: with Global Alarm Manager available the
  // recorder uses the UOS notify body, and falls back to the legacy
  // /api/automations/{id}/run URL when it is not.  Both carry the id.
  for (const auto& n : posted) {
    CHECK(n.find("person_auto") != std::string::npos ||
          n.find("vehicle_auto") != std::string::npos,
          "alarm_integration_e2e: notification names no automation: " + n);
  }
}

// ============================================================
// Default object type: CellMotion with animal override → animal SDO
// ============================================================
static void test_default_object_type_animal(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);
  recorder.set_default_object_type("animal");

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.220",
    {make_cell_motion_response(true,  "2026-03-30T10:00:00Z"),
     make_cell_motion_response(false, "2026-03-30T10:00:05Z")},
    jpeg);
  emu.start();

  bool ok = run_single_camera(emu, recorder, 2);
  CHECK(ok, "default_object_type_animal: timed out");

  int events = static_cast<int>(bptr->events.size());
  CHECK(events == 1,
        "default_object_type_animal: expected 1 event, got "
        + std::to_string(events));

  int animal_sdo = 0;
  for (auto& s : bptr->sdos) if (s.obj_type == "animal") ++animal_sdo;
  CHECK(animal_sdo == 1,
        "default_object_type_animal: expected 1 animal SDO, got "
        + std::to_string(animal_sdo));

  if (!bptr->events.empty()) {
    CHECK(bptr->events[0].sdt_json == "[\"animal\"]",
          "default_object_type_animal: expected sdt_json=[\"animal\"], got "
          + bptr->events[0].sdt_json);
  }

  bool has_animal_label = false;
  for (const auto& kv : bptr->labels)
    if (kv.first == "smartDetectType:animal") has_animal_label = true;
  CHECK(has_animal_label, "default_object_type_animal: missing animal label");
}

// ============================================================
// Per-camera override: FieldDetector/Human overridden to package
// ============================================================
static void test_camera_object_type_override(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.221",
    {make_field_detector_response("Human", true,  "2026-03-30T11:00:00Z"),
     make_field_detector_response("Human", false, "2026-03-30T11:00:05Z")},
    jpeg);
  emu.start();

  // Override BEFORE run_single_camera; IP is known from local_address().
  recorder.set_camera_object_type(emu.local_address(), "package");

  bool ok = run_single_camera(emu, recorder, 2);
  CHECK(ok, "camera_object_type_override: timed out");

  int events = static_cast<int>(bptr->events.size());
  CHECK(events == 1,
        "camera_object_type_override: expected 1 event, got "
        + std::to_string(events));

  int package_sdo = 0, person_sdo = 0;
  for (auto& s : bptr->sdos) {
    if (s.obj_type == "package") ++package_sdo;
    if (s.obj_type == "person")  ++person_sdo;
  }
  CHECK(package_sdo == 1,
        "camera_object_type_override: expected 1 package SDO, got "
        + std::to_string(package_sdo));
  CHECK(person_sdo == 0,
        "camera_object_type_override: expected 0 person SDOs, got "
        + std::to_string(person_sdo));

  if (!bptr->events.empty()) {
    CHECK(bptr->events[0].sdt_json == "[\"package\"]",
          "camera_object_type_override: expected sdt_json=[\"package\"], got "
          + bptr->events[0].sdt_json);
  }
}

// ============================================================
// AlarmNotifier: animal detection fires automation with animal trigger
// ============================================================
static void test_alarm_notify_animal() {
  const std::string automations =
    std::string("[{\"id\":\"animal_auto\",\"enable\":true,\"deleted\":false,"
    "\"sources\":[],"
    "\"conditions\":[{\"condition\":{\"type\":\"is\",\"source\":\"animal\"}}],") +
    kPushAction + "}"
    ",{\"id\":\"package_auto\",\"enable\":true,\"deleted\":false,"
    "\"sources\":[],"
    "\"conditions\":[{\"condition\":{\"type\":\"is\",\"source\":\"package\"}}]," +
    kPushAction + "}]";

  UosEmulator uos;
  uos.set_alarms_json(automations);
  uos.start();

  onvif::ProtectUserIdProvider uid("test-user-id", "");
  onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
  notifier.set_mode_probe(local_console);
  notifier.refresh_alarms();

  // Animal detection → only animal automation fires.
  notifier.notify("animal", "AABBCCDDEEFF", "evt-animal", 1000ULL);
  {
    const auto p = uos.triggered_automations();
    CHECK(p.size() == 1,
          "alarm_notify_animal: expected 1 POST for animal, got "
          + std::to_string(p.size()));
    if (!p.empty()) {
      CHECK(p[0].find("animal_auto") != std::string::npos,
            "alarm_notify_animal: POST missing animal automation ID");
      CHECK(p[0].find("package_auto") == std::string::npos,
            "alarm_notify_animal: POST must not reference package automation");
    }
  }

  // Package detection → only package automation fires.
  notifier.notify("package", "AABBCCDDEEFF", "evt-package", 2000ULL);
  {
    const auto p = uos.triggered_automations();
    CHECK(p.size() == 2,
          "alarm_notify_animal: expected 2 total POSTs after package, got "
          + std::to_string(p.size()));
    if (p.size() == 2) {
      CHECK(p[1].find("package_auto") != std::string::npos,
            "alarm_notify_animal: package POST missing package automation ID");
      CHECK(p[1].find("animal_auto") == std::string::npos,
            "alarm_notify_animal: package POST must not reference animal automation");
    }
  }
}

// ============================================================
// default_object_type via VideoSource/MotionAlarm → vehicle
// Confirms the fallback_type path in classify() for MotionAlarm
// (different code path from the CellMotion test above).
// ============================================================
static void test_default_object_type_vehicle(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);
  recorder.set_default_object_type("vehicle");

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.222",
    {make_motion_alarm_response(true,  "2026-03-30T13:00:00Z"),
     make_motion_alarm_response(false, "2026-03-30T13:00:05Z")},
    jpeg);
  emu.start();

  bool ok = run_single_camera(emu, recorder, 2);
  CHECK(ok, "default_object_type_vehicle: timed out");

  CHECK(static_cast<int>(bptr->events.size()) == 1,
        "default_object_type_vehicle: expected 1 event, got "
        + std::to_string(bptr->events.size()));
  if (!bptr->events.empty()) {
    CHECK(bptr->events[0].sdt_json == "[\"vehicle\"]",
          "default_object_type_vehicle: expected sdt_json=[\"vehicle\"], got "
          + bptr->events[0].sdt_json);
  }

  int vehicle_sdo = 0;
  for (auto& s : bptr->sdos) if (s.obj_type == "vehicle") ++vehicle_sdo;
  CHECK(vehicle_sdo == 1,
        "default_object_type_vehicle: expected 1 vehicle SDO, got "
        + std::to_string(vehicle_sdo));

  bool has_label = false;
  for (const auto& kv : bptr->labels)
    if (kv.first == "smartDetectType:vehicle") has_label = true;
  CHECK(has_label, "default_object_type_vehicle: missing vehicle label");
}

// ============================================================
// default_object_type does NOT override AI-reported types.
// FieldDetector/Vehicle must still produce "vehicle" even when
// default_object_type = "animal".
// ============================================================
static void test_default_object_type_no_effect_on_ai(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);
  recorder.set_default_object_type("animal");  // must NOT affect AI events

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.223",
    {make_field_detector_response("Vehicle", true,  "2026-03-30T14:00:00Z"),
     make_field_detector_response("Vehicle", false, "2026-03-30T14:00:05Z")},
    jpeg);
  emu.start();

  bool ok = run_single_camera(emu, recorder, 2);
  CHECK(ok, "default_object_type_no_effect_on_ai: timed out");

  CHECK(static_cast<int>(bptr->events.size()) == 1,
        "default_object_type_no_effect_on_ai: expected 1 event, got "
        + std::to_string(bptr->events.size()));
  if (!bptr->events.empty()) {
    CHECK(bptr->events[0].sdt_json == "[\"vehicle\"]",
          "default_object_type_no_effect_on_ai: AI vehicle must remain vehicle, got "
          + bptr->events[0].sdt_json);
  }

  int animal_sdo = 0, vehicle_sdo = 0;
  for (auto& s : bptr->sdos) {
    if (s.obj_type == "animal")  ++animal_sdo;
    if (s.obj_type == "vehicle") ++vehicle_sdo;
  }
  CHECK(animal_sdo == 0,
        "default_object_type_no_effect_on_ai: AI vehicle must not become animal");
  CHECK(vehicle_sdo == 1,
        "default_object_type_no_effect_on_ai: expected 1 vehicle SDO, got "
        + std::to_string(vehicle_sdo));
}

// Issue #59: disabled object types are never recorded.
static onvif::OnvifEvent make_human_event(const std::string& ip,
                                          const std::string& state) {
  onvif::OnvifEvent e;
  e.camera_ip   = ip;
  e.topic       = "tns1:UserAlarm/IVA/HumanShapeDetect";
  e.event_time  = "2026-03-24T13:00:00Z";
  e.property_op = "Changed";
  e.data["State"] = state;
  return e;
}

static onvif::OnvifEvent make_motion_event(const std::string& ip) {
  onvif::OnvifEvent e;
  e.camera_ip   = ip;
  e.topic       = "tns1:RuleEngine/CellMotionDetector/Motion";
  e.event_time  = "2026-03-24T13:00:00Z";
  e.property_op = "Changed";
  e.data["IsMotion"] = "true";
  return e;
}

static void test_disabled_object_types() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "disabled_types: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);
  recorder.set_disabled_object_types({"Person", "package"});

  // Camera-classified person: dropped, and its "ended" is harmless.
  recorder.on_event(make_human_event("192.168.1.240", "true"));
  recorder.on_event(make_human_event("192.168.1.240", "false"));
  CHECK(bptr->events.empty(),
        "disabled_types: camera person event must be dropped, got " +
            std::to_string(bptr->events.size()));

  // Generic motion falls back to default_object_type (person): dropped.
  recorder.on_event(make_motion_event("192.168.1.241"));
  CHECK(bptr->events.empty(),
        "disabled_types: motion defaulting to person must be dropped");

  // A per-camera override to a disabled type is dropped too.
  recorder.set_camera_object_type("192.168.1.242", "package");
  recorder.on_event(make_motion_event("192.168.1.242"));
  CHECK(bptr->events.empty(),
        "disabled_types: override to a disabled type must be dropped");

  // A per-camera list replaces the global one; an empty list re-enables.
  recorder.set_camera_disabled_object_types("192.168.1.243", {});
  recorder.on_event(make_human_event("192.168.1.243", "true"));
  CHECK(bptr->events.size() == 1,
        "disabled_types: empty per-camera list must re-enable person, got " +
            std::to_string(bptr->events.size()));

  // Matching falls back to the bare host for host:port camera keys.
  recorder.set_camera_disabled_object_types("192.168.1.244", {"vehicle"});
  recorder.on_event(make_human_event("192.168.1.244:8000", "true"));
  CHECK(bptr->events.size() == 2,
        "disabled_types: per-camera list must apply to host:port and "
        "replace the global list, got " +
            std::to_string(bptr->events.size()));
}

// ============================================================
// Issue #50: per-camera settings are entered as a bare host (the admin UI
// saves cameras.host), but a camera whose ONVIF port is not 80 is keyed
// "host:port".  The bare-host setting must still apply.
// ============================================================
static void test_camera_setting_matches_bare_host(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "bare_host: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.232",
    {make_cell_motion_response(true,  "2026-03-30T15:00:00Z"),
     make_cell_motion_response(false, "2026-03-30T15:00:05Z")},
    jpeg);
  emu.start();
  const std::string key = emu.local_address();
  CHECK(key.find(':') != std::string::npos,
        "bare_host: emulator key should carry a port");
  recorder.set_camera_object_type(key.substr(0, key.find(':')), "animal");

  CHECK(run_single_camera(emu, recorder, 2), "bare_host: camera timed out");
  int animal_sdo = 0;
  for (auto& s : bptr->sdos)
    if (s.obj_type == "animal") ++animal_sdo;
  CHECK(animal_sdo == 1,
        "bare_host: setting for the bare host must apply to host:port, got " +
            std::to_string(animal_sdo) + " animal SDOs");
}

static void test_snapshot_url_with_path() {
  CHECK(onvif::snapshot_url_with_path(
            "http://192.168.1.200:80/cgi-bin/api.cgi?cmd=Snap",
            "192.168.1.200:8000", "/snap.jpg") ==
            "http://192.168.1.200:80/snap.jpg",
        "snapshot_url_with_path: keeps the advertised web port");
  CHECK(onvif::snapshot_url_with_path(
            "https://cam.local/onvif/snapshot", "cam.local", "cgi-bin/s.cgi") ==
            "https://cam.local/cgi-bin/s.cgi",
        "snapshot_url_with_path: keeps scheme, adds leading slash");
  CHECK(onvif::snapshot_url_with_path("", "192.168.1.200:8000", "/s.jpg") ==
            "http://192.168.1.200/s.jpg",
        "snapshot_url_with_path: no advertised URL drops the ONVIF port");
}

// ============================================================
// Multiple per-camera overrides: each camera gets its own type.
// Exercises the comma-separated ip=type parsing behaviour of
// --camera_object_types by wiring two cameras with different overrides
// to the same recorder while default_object_type stays "person".
// ============================================================
static void test_camera_object_types_multi(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);
  // default stays "person" — per-camera overrides must win

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");

  // Camera A: CellMotion, overridden to "animal"
  SnapshotSyntheticEmulator emu_a("192.168.1.230",
    {make_cell_motion_response(true,  "2026-03-30T15:00:00Z"),
     make_cell_motion_response(false, "2026-03-30T15:00:05Z")},
    jpeg);
  emu_a.start();
  recorder.set_camera_object_type(emu_a.local_address(), "animal");

  // Camera B: CellMotion, overridden to "package"
  SnapshotSyntheticEmulator emu_b("192.168.1.231",
    {make_cell_motion_response(true,  "2026-03-30T15:01:00Z"),
     make_cell_motion_response(false, "2026-03-30T15:01:05Z")},
    jpeg);
  emu_b.start();
  recorder.set_camera_object_type(emu_b.local_address(), "package");

  bool ok_a = run_single_camera(emu_a, recorder, 2);
  bool ok_b = run_single_camera(emu_b, recorder, 2);
  CHECK(ok_a, "camera_object_types_multi: camera_a timed out");
  CHECK(ok_b, "camera_object_types_multi: camera_b timed out");

  int animal_sdo = 0, package_sdo = 0, person_sdo = 0;
  for (auto& s : bptr->sdos) {
    if (s.obj_type == "animal")  ++animal_sdo;
    if (s.obj_type == "package") ++package_sdo;
    if (s.obj_type == "person")  ++person_sdo;
  }
  CHECK(animal_sdo == 1,
        "camera_object_types_multi: expected 1 animal SDO from camera_a, got "
        + std::to_string(animal_sdo));
  CHECK(package_sdo == 1,
        "camera_object_types_multi: expected 1 package SDO from camera_b, got "
        + std::to_string(package_sdo));
  CHECK(person_sdo == 0,
        "camera_object_types_multi: default_object_type must not override per-camera "
        "setting; expected 0 person SDOs, got " + std::to_string(person_sdo));

  // Verify events also carry the right sdt_json
  int animal_ev = 0, package_ev = 0;
  for (auto& e : bptr->events) {
    if (e.sdt_json == "[\"animal\"]")  ++animal_ev;
    if (e.sdt_json == "[\"package\"]") ++package_ev;
  }
  CHECK(animal_ev == 1,
        "camera_object_types_multi: expected 1 animal event, got "
        + std::to_string(animal_ev));
  CHECK(package_ev == 1,
        "camera_object_types_multi: expected 1 package event, got "
        + std::to_string(package_ev));
}

// ============================================================
// Alternate ONVIF port: camera whose HTTP API is not on port 80.
//
// CameraConfig::ip is set to "127.0.0.1:<port>" (host:port format),
// mirroring what load_cameras() now produces for cameras whose
// thirdPartyCameraInfo.port is not "80".  Verifies that OnvifListener
// correctly builds the event_service URL with the non-standard port and
// that events flow through to DetectionRecorder as normal.
// ============================================================
static void test_alt_port_camera(const std::string& ubv_dir) {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("DetectionRecorder::CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_ubv_dir(ubv_dir);

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");

  // The emulator binds to a random ephemeral port (never port 80).
  // local_address() returns "127.0.0.1:<port>", which is the host:port
  // format used by OnvifListener for non-standard-port cameras.
  SnapshotSyntheticEmulator emu("192.168.1.250",
    {make_field_detector_response("Human", true,  "2026-03-30T16:00:00Z"),
     make_field_detector_response("Human", false, "2026-03-30T16:00:05Z")},
    jpeg);
  emu.start();

  // Confirm the emulator is not on port 80 (it never is — OS always assigns
  // an ephemeral port well above 1024).
  CHECK(emu.port() != 80,
        "alt_port_camera: emulator must not bind to port 80");

  bool ok = run_single_camera(emu, recorder, 2);
  CHECK(ok, "alt_port_camera: timed out waiting for events");

  CHECK(static_cast<int>(bptr->events.size()) == 1,
        "alt_port_camera: expected 1 event, got "
        + std::to_string(bptr->events.size()));

  int person_sdo = 0;
  for (auto& s : bptr->sdos) if (s.obj_type == "person") ++person_sdo;
  CHECK(person_sdo == 1,
        "alt_port_camera: expected 1 person SDO, got "
        + std::to_string(person_sdo));
}

// ============================================================
// Coalescing: two detections in quick succession → one event row.
// Uses a 1-hour coalesce window so the test always coalesces regardless
// of how fast (or slow) the host runs.
// ============================================================
// An ONVIF topic classify() does not recognise must be dropped without
// recording anything -- and without wedging the recorder.  Cameras whose
// only events are on unsupported topics (Dahua IVS line-crossing, issue
// #45) otherwise look completely dead, so on_event() also emits a
// one-per-camera-per-topic WARNING naming the topic and its data fields.
// This test pins the no-detection contract; the log line itself is
// verified by inspection since the recorder has no log sink hook.
static void test_unhandled_topic_records_nothing() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_unhandled_topic: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;

  auto make_ev = [](const char* topic, const char* op) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = "192.168.1.201";
    ev.topic       = topic;
    ev.event_time  = "2026-03-31T10:00:00Z";
    ev.property_op = op;
    ev.data["ObjectId"] = "7";
    return ev;
  };

  // A real ONVIF topic we deliberately do not support: it is neither a
  // detection we can act on nor routine housekeeping, so it must warn.
  recorder.on_event(
      make_ev("tns1:RuleEngine/CountAggregation/Counter", "Changed"));
  CHECK(bptr->events.empty(),
        "unhandled topic must not record an event, got " +
            std::to_string(bptr->events.size()));

  // Repeats stay silent and still record nothing (the warning is
  // deduped per camera+topic, but the drop behaviour is unconditional).
  recorder.on_event(
      make_ev("tns1:RuleEngine/CountAggregation/Counter", "Changed"));
  // Known housekeeping: silently ignored, and must not warn either.
  recorder.on_event(
      make_ev("tns1:Monitoring/ProcessorUsage", "Changed"));
  CHECK(bptr->events.empty(),
        "repeat unhandled topics must not record events, got " +
            std::to_string(bptr->events.size()));

  // Initialized is the camera replaying its current state on subscribe;
  // it must not be reported as unhandled and must not record anything.
  recorder.on_event(
      make_ev("tns1:RuleEngine/CountAggregation/Counter", "Initialized"));
  CHECK(bptr->events.empty(),
        "Initialized unhandled topic must not record an event");

  // A supported topic on the same camera still works -- the unhandled
  // path must not poison later events.
  onvif::OnvifEvent good;
  good.camera_ip   = "192.168.1.201";
  good.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
  good.event_time  = "2026-03-31T10:00:05Z";
  good.property_op = "Changed";
  good.source["Rule"]   = "Human";
  good.data["IsInside"] = "true";
  recorder.on_event(good);
  CHECK(bptr->events.size() == 1,
        "supported topic after unhandled ones must still record, got " +
            std::to_string(bptr->events.size()));
}

// Collects log lines so a test can check what reached the journal.
class CaptureSink : public absl::LogSink {
 public:
  void Send(const absl::LogEntry& entry) override {
    std::lock_guard<std::mutex> lk(mu_);
    lines_.emplace_back(entry.text_message());
  }
  int count(const std::string& needle) {
    std::lock_guard<std::mutex> lk(mu_);
    int n = 0;
    for (const std::string& l : lines_)
      if (l.find(needle) != std::string::npos) ++n;
    return n;
  }

 private:
  std::mutex mu_;
  std::vector<std::string> lines_;
};

// Some cameras send an empty NotificationMessage (no Topic, empty Message)
// alongside motion.  It must be dropped without the unhandled-topic
// warning, while a real unknown topic -- or a topic-less message that does
// carry data -- is still reported.
static void test_empty_notification_is_silent() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("empty_notification: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;

  CaptureSink sink;
  absl::AddLogSink(&sink);

  onvif::OnvifEvent empty;
  empty.camera_ip  = "192.168.1.211";
  empty.event_time = "2026-03-31T10:00:00Z";
  recorder.on_event(empty);
  recorder.on_event(empty);

  onvif::OnvifEvent unknown;
  unknown.camera_ip   = "192.168.1.211";
  unknown.topic       = "tns1:RuleEngine/CountAggregation/Counter";
  unknown.event_time  = "2026-03-31T10:00:01Z";
  unknown.property_op = "Changed";
  unknown.data["Count"] = "3";
  recorder.on_event(unknown);

  onvif::OnvifEvent topicless;
  topicless.camera_ip   = "192.168.1.211";
  topicless.event_time  = "2026-03-31T10:00:02Z";
  topicless.property_op = "Changed";
  topicless.data["State"] = "true";
  recorder.on_event(topicless);

  absl::RemoveLogSink(&sink);

  CHECK(sink.count("unhandled ONVIF topic \"\" -- no detection recorded. "
                   "Data: (no data fields)") == 0,
        "an empty notification must not be reported");
  CHECK(sink.count("unhandled ONVIF topic") == 2,
        "expected 2 unhandled-topic warnings (unknown topic, topic-less data), "
        "got " + std::to_string(sink.count("unhandled ONVIF topic")));
  CHECK(sink.count("unhandled ONVIF topic \"tns1:RuleEngine/CountAggregation/"
                   "Counter\"") == 1,
        "a real unknown topic must still be reported");
  CHECK(sink.count("unhandled ONVIF topic \"\" -- no detection recorded. "
                   "Data: State=true") == 1,
        "a topic-less message with data must still be reported");
  CHECK(bptr->events.empty(),
        "empty or unhandled notifications must not record events, got " +
            std::to_string(bptr->events.size()));
}

// detectionLabels rows carry the labels as they exist when the detection
// is written.  Protect's hourly cleanupLabels deletes labels that no
// event-level row refers to (including camera:<id>, which lists a
// third-party camera in Find Anything), so the recorder hands the label
// names over on every detection instead of reusing lids it saw before.
static void test_detection_labels_follow_label_cleanup() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("label_cleanup: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(3600);

  onvif::CameraConfig cfg;
  cfg.ip = "192.168.1.212";
  cfg.id = "6a0000000000000000000212";
  recorder.set_snapshot(cfg);

  auto make_ev = [](bool started, const char* t) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = "192.168.1.212";
    ev.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
    ev.event_time  = t;
    ev.property_op = "Changed";
    ev.source["Rule"]   = "Human";
    ev.data["IsInside"] = started ? "true" : "false";
    return ev;
  };
  auto all_live = [bptr](const std::vector<int>& lids) {
    for (int lid : lids) {
      bool found = false;
      for (const auto& kv : bptr->labels) found = found || kv.second == lid;
      if (!found) return false;
    }
    return !lids.empty();
  };

  recorder.on_event(make_ev(true, "2026-03-31T10:00:00Z"));
  CHECK(bptr->det_labels.size() == 2,
        "new event: expected event-level + object-level rows, got " +
            std::to_string(bptr->det_labels.size()));
  if (bptr->det_labels.size() != 2) return;
  CHECK(bptr->det_labels[0].object_id.empty(),
        "new event: first row must be the event-level row");
  CHECK(bptr->det_labels[0].lids.size() == 4,
        "new event: expected 4 labels (eventType, smartDetectType, camera, "
        "zone), got " + std::to_string(bptr->det_labels[0].lids.size()));
  CHECK(bptr->labels.count("camera:6a0000000000000000000212") == 1,
        "new event: camera label must exist");
  CHECK(bptr->labels.count("zone:6a0000000000000000000212:1") == 1,
        "new event: zone label must exist");
  recorder.on_event(make_ev(false, "2026-03-31T10:00:01Z"));

  // cleanupLabels runs while the recorder keeps going.
  bptr->labels.clear();

  // Within the coalesce window: object-level row only, and its lids are
  // those of the labels re-created now, not the deleted ones.
  recorder.on_event(make_ev(true, "2026-03-31T10:00:02Z"));
  CHECK(bptr->events.size() == 1,
        "coalesced detection must not create a second event, got " +
            std::to_string(bptr->events.size()));
  CHECK(bptr->det_labels.size() == 3,
        "coalesced detection: expected one more (object-level) row, got " +
            std::to_string(bptr->det_labels.size()));
  if (bptr->det_labels.size() != 3) return;
  CHECK(!bptr->det_labels[2].object_id.empty(),
        "coalesced detection: added row must be object-level");
  CHECK(all_live(bptr->det_labels[2].lids),
        "coalesced detection: row must refer to labels that exist now");
  CHECK(bptr->labels.count("camera:6a0000000000000000000212") == 1,
        "camera label must be created again after the cleanup");
}

static void test_pg_text_array() {
  using onvif::detection_recorder_internal::pg_text_array;
  CHECK(pg_text_array({}) == "{}", "pg_text_array: empty");
  CHECK(pg_text_array({"camera:abc", "zone:abc:1"}) ==
            "{\"camera:abc\",\"zone:abc:1\"}",
        "pg_text_array: plain names are quoted");
  CHECK(pg_text_array({"a\"b", "c\\d", "e,f", ""}) ==
            "{\"a\\\"b\",\"c\\\\d\",\"e,f\",\"\"}",
        "pg_text_array: quotes and backslashes escaped, commas kept");
}

// Run @p sql on @p conn and return the first column of the first row
// ("" for no rows); records a failure for an SQL error.
static std::string pg_scalar(PGconn* conn, const std::string& sql) {
  PGresult* r = PQexec(conn, sql.c_str());
  std::string out;
  const ExecStatusType st = PQresultStatus(r);
  if (st == PGRES_TUPLES_OK && PQntuples(r) > 0 && PQnfields(r) > 0) {
    out = PQgetvalue(r, 0, 0);
  } else if (st != PGRES_TUPLES_OK && st != PGRES_COMMAND_OK) {
    CHECK(false, "SQL failed: " + sql + ": " + PQresultErrorMessage(r));
  }
  PQclear(r);
  return out;
}

// The label statement against a real PostgreSQL, through Protect's
// cleanupLabels and back.  Uses ONVIF_TEST_DB_CONN (or libpq's PG*
// defaults) and is skipped when no server is reachable.  Temporary tables
// shaped like Protect's shadow any real ones, so nothing outside this
// session is touched.
static void test_detection_labels_sql_db() {
  const char* env = std::getenv("ONVIF_TEST_DB_CONN");
  PGconn* c = PQconnectdb(env ? env : "");
  if (PQstatus(c) != CONNECTION_OK) {
    std::cout << "  SKIP: no postgres reachable (set ONVIF_TEST_DB_CONN)\n";
    PQfinish(c);
    return;
  }
  pg_scalar(c, "SET client_min_messages = warning");
  pg_scalar(c, "CREATE TEMP TABLE events (id varchar(255) PRIMARY KEY)");
  pg_scalar(c,
      "CREATE TEMP TABLE labels ("
      " lid bigserial UNIQUE NOT NULL, name varchar(255) UNIQUE,"
      " \"lastSeen\" bigint, id varchar(255) PRIMARY KEY,"
      " \"createdAt\" timestamptz NOT NULL,"
      " \"updatedAt\" timestamptz NOT NULL)");
  pg_scalar(c,
      "CREATE TEMP TABLE \"detectionLabels\" ("
      " \"eventId\" varchar(255) NOT NULL REFERENCES events(id)"
      "   ON UPDATE CASCADE ON DELETE CASCADE,"
      " labels integer[], id varchar(255) PRIMARY KEY,"
      " \"createdAt\" timestamptz NOT NULL,"
      " \"updatedAt\" timestamptz NOT NULL, \"objectId\" varchar(255))");
  pg_scalar(c,
      "CREATE UNIQUE INDEX ON \"detectionLabels\" (\"eventId\")"
      " WHERE \"objectId\" IS NULL");
  pg_scalar(c,
      "CREATE UNIQUE INDEX ON \"detectionLabels\" (\"eventId\", \"objectId\")"
      " WHERE \"objectId\" IS NOT NULL");
  pg_scalar(c, "INSERT INTO events VALUES ('E1'), ('E2')");

  using onvif::detection_recorder_internal::insert_detection_labels;
  const std::vector<std::string> names = {
    "eventType:smartDetectZone", "smartDetectType:person",
    "camera:CAM", "zone:CAM:1"};
  const std::string now = "2026-10-26T10:00:00.000Z";
  // Rows whose every lid names an existing label.
  const char* kLiveRows =
      "SELECT count(*) FROM \"detectionLabels\" dl"
      " WHERE cardinality(dl.labels) = (SELECT count(*) FROM labels l"
      "                                 WHERE l.lid = ANY(dl.labels))";

  CHECK(insert_detection_labels(c, "E1", "dl-e1", "dl-o1", "O1", names, now),
        "db: new event insert succeeds");
  CHECK(pg_scalar(c, "SELECT count(*) FROM labels") == "4",
        "db: the four labels are created");
  CHECK(pg_scalar(c, "SELECT count(*) FROM \"detectionLabels\"") == "2",
        "db: event-level and object-level rows written");
  CHECK(pg_scalar(c, kLiveRows) == "2", "db: rows refer to existing labels");
  CHECK(pg_scalar(c, "SELECT \"objectId\" IS NULL FROM \"detectionLabels\""
                     " WHERE id = 'dl-e1'") == "t",
        "db: event-level row has a NULL objectId");

  const std::string max_lid = pg_scalar(c, "SELECT max(lid) FROM labels");
  CHECK(insert_detection_labels(c, "E1", "", "dl-o2", "O2", names, now),
        "db: coalesced (object-level only) insert succeeds");
  CHECK(pg_scalar(c, "SELECT count(*) FROM \"detectionLabels\"") == "3",
        "db: coalesced detection adds only the object-level row");
  CHECK(pg_scalar(c, "SELECT count(*) FROM labels") == "4",
        "db: existing labels are reused");
  CHECK(pg_scalar(c, "SELECT last_value FROM labels_lid_seq") == max_lid,
        "db: existing labels do not use up lid sequence values");

  CHECK(insert_detection_labels(c, "E1", "dl-e1b", "dl-o3", "O3", names, now),
        "db: a second event-level row for an event is skipped, not an error");
  CHECK(pg_scalar(c, "SELECT count(*) FROM \"detectionLabels\""
                     " WHERE \"objectId\" IS NULL") == "1",
        "db: still one event-level row for E1");

  // E1 expires, then Protect's cleanupLabels deletes every label no
  // event-level row refers to.
  pg_scalar(c, "DELETE FROM events WHERE id = 'E1'");
  pg_scalar(c,
      "DELETE FROM labels WHERE id IN (SELECT l.id FROM labels l"
      " WHERE NOT EXISTS (SELECT 1 FROM \"detectionLabels\" dl"
      "  WHERE dl.labels @> ARRAY[l.lid::int] AND dl.\"objectId\" IS NULL)"
      " LIMIT 5000)");
  CHECK(pg_scalar(c, "SELECT count(*) FROM labels") == "0",
        "db: cleanupLabels removed the unreferenced labels");

  CHECK(insert_detection_labels(c, "E2", "dl-e2", "dl-o4", "O4", names, now),
        "db: insert after the cleanup succeeds");
  CHECK(pg_scalar(c, "SELECT count(*) FROM labels"
                     " WHERE name = 'camera:CAM'") == "1",
        "db: camera label is created again");
  CHECK(pg_scalar(c, kLiveRows) == "2",
        "db: new rows refer to the re-created labels");

  const std::vector<std::string> odd = {"smartDetectType:a\"b\\c,d"};
  CHECK(insert_detection_labels(c, "E2", "", "dl-o5", "O5", odd, now),
        "db: label name needing quoting is accepted");
  CHECK(pg_scalar(c, "SELECT count(*) FROM labels"
                     " WHERE name = 'smartDetectType:a\"b\\c,d'") == "1",
        "db: label name survives the array literal unchanged");
  PQfinish(c);
}

// add_event_plate's UPDATE against a real PostgreSQL: the class append,
// the detectedAreas / detectedThumbnails merge and the event-level label.
// The mock backend records the call without running it, so this is the
// only test that pins this SQL.
static void test_update_event_plate_sql_db() {
  const char* env = std::getenv("ONVIF_TEST_DB_CONN");
  PGconn* c = PQconnectdb(env ? env : "");
  if (PQstatus(c) != CONNECTION_OK) {
    std::cout << "  SKIP: no postgres reachable (set ONVIF_TEST_DB_CONN)\n";
    PQfinish(c);
    return;
  }
  pg_scalar(c, "SET client_min_messages = warning");
  pg_scalar(c,
      "CREATE TEMP TABLE events ("
      " id varchar(255) PRIMARY KEY, \"smartDetectTypes\" json,"
      " metadata json, \"updatedAt\" timestamptz)");
  pg_scalar(c,
      "CREATE TEMP TABLE labels ("
      " lid bigserial UNIQUE NOT NULL, name varchar(255) UNIQUE,"
      " \"lastSeen\" bigint, id varchar(255) PRIMARY KEY,"
      " \"createdAt\" timestamptz NOT NULL,"
      " \"updatedAt\" timestamptz NOT NULL)");
  pg_scalar(c,
      "CREATE TEMP TABLE \"detectionLabels\" ("
      " \"eventId\" varchar(255) NOT NULL REFERENCES events(id)"
      "   ON UPDATE CASCADE ON DELETE CASCADE,"
      " labels integer[], id varchar(255) PRIMARY KEY,"
      " \"createdAt\" timestamptz NOT NULL,"
      " \"updatedAt\" timestamptz NOT NULL, \"objectId\" varchar(255))");
  pg_scalar(c,
      "CREATE UNIQUE INDEX ON \"detectionLabels\" (\"eventId\")"
      " WHERE \"objectId\" IS NULL");

  const std::string now = "2026-11-22T00:00:00.000Z";
  pg_scalar(c,
      "INSERT INTO labels (name, id, \"createdAt\", \"updatedAt\") VALUES"
      " ('camera:CAM', 'l1', '2026-11-21T00:00:00Z',"
      " '2026-11-21T00:00:00Z'),"
      " ('smartDetectType:vehicle', 'l2', '2026-11-21T00:00:00Z',"
      " '2026-11-21T00:00:00Z')");
  pg_scalar(c,
      "INSERT INTO events VALUES ('E1', '[\"vehicle\"]'::json,"
      " '{\"source\":\"onvif-recorder\",\"weather\":{\"condition\":\"clear\"},"
      "\"detectedAreas\":[{\"id\":\"a-vehicle\",\"objectId\":\"V1\"}],"
      "\"detectedThumbnails\":[{\"id\":\"t-vehicle\",\"objectId\":\"V1\","
      "\"type\":\"vehicle\",\"name\":null}]}'::json,"
      " '2026-11-21T00:00:00Z')");
  pg_scalar(c,
      "INSERT INTO \"detectionLabels\""
      " (\"eventId\", \"objectId\", labels, id, \"createdAt\", \"updatedAt\")"
      " VALUES ('E1', NULL, (SELECT array_agg(lid::int) FROM labels),"
      " 'dl-e1', '2026-11-21T00:00:00Z', '2026-11-21T00:00:00Z')");

  using onvif::detection_recorder_internal::update_event_plate;
  const std::string plate_metadata =
      "{\"detectedAreas\":[{\"id\":\"a-plate\",\"objectId\":\"P1\"}],"
      "\"detectedThumbnails\":[{\"id\":\"t-plate\",\"objectId\":\"P1\","
      "\"type\":\"licensePlate\",\"name\":\"PJ-131-X\"}]}";
  CHECK(update_event_plate(c, "E1", plate_metadata, now),
        "db: a plate on a coalesced event gains the class");
  CHECK(pg_scalar(c, "SELECT metadata IS NOT NULL FROM events"
                     " WHERE id = 'E1'") == "t",
        "db: the plate upgrade keeps events.metadata");
  CHECK(pg_scalar(c, "SELECT metadata::jsonb->>'source' FROM events"
                     " WHERE id = 'E1'") == "onvif-recorder",
        "db: the source marker survives the plate upgrade");
  CHECK(pg_scalar(c, "SELECT metadata::jsonb->'weather'->>'condition'"
                     " FROM events WHERE id = 'E1'") == "clear",
        "db: unrelated metadata survives the plate upgrade");
  CHECK(pg_scalar(c, "SELECT jsonb_array_length("
                     "metadata::jsonb->'detectedAreas')::text"
                     " FROM events WHERE id = 'E1'") == "2",
        "db: the plate area is appended to the vehicle area");
  CHECK(pg_scalar(c,
                     "SELECT metadata::jsonb->'detectedAreas' @> "
                     "'[{\"id\":\"a-plate\"}]'::jsonb"
                     " FROM events WHERE id = 'E1'") == "t",
        "db: the appended metadata carries the plate area");
  CHECK(pg_scalar(c, "SELECT jsonb_array_length("
                     "metadata::jsonb->'detectedThumbnails')::text"
                     " FROM events WHERE id = 'E1'") == "2",
        "db: the plate thumbnail is appended to the vehicle thumbnail");
  CHECK(pg_scalar(c,
                     "SELECT metadata::jsonb->'detectedThumbnails' @> "
                     "'[{\"name\":\"PJ-131-X\"}]'::jsonb"
                     " FROM events WHERE id = 'E1'") == "t",
        "db: the appended metadata carries the plate text");
  CHECK(pg_scalar(c, "SELECT \"smartDetectTypes\"::jsonb @> "
                     "'[\"licensePlate\"]'::jsonb FROM events"
                     " WHERE id = 'E1'") == "t",
        "db: the event gains the licensePlate class");
  CHECK(pg_scalar(c, "SELECT jsonb_array_length("
                     "\"smartDetectTypes\"::jsonb)::text FROM events"
                     " WHERE id = 'E1'") == "2",
        "db: the class list keeps its vehicle entry");
  CHECK(pg_scalar(c,
                     "SELECT count(*) FROM \"detectionLabels\" dl"
                     " JOIN labels l ON l.lid::int = ANY(dl.labels)"
                     " WHERE dl.\"eventId\" = 'E1'"
                     "   AND dl.\"objectId\" IS NULL"
                     "   AND l.name = 'smartDetectType:licensePlate'") == "1",
        "db: the event-level label gains smartDetectType:licensePlate");

  CHECK(!update_event_plate(c, "E1", plate_metadata, now),
        "db: a plate already on the event reports no gain");
  CHECK(pg_scalar(c, "SELECT jsonb_array_length("
                     "metadata::jsonb->'detectedAreas')::text"
                     " FROM events WHERE id = 'E1'") == "2",
        "db: the second call does not append the plate area again");
  CHECK(pg_scalar(c, "SELECT count(*) FROM labels"
                     " WHERE name = 'smartDetectType:licensePlate'") == "1",
        "db: the second call does not create the label again");

  // The sparse/legacy path (no plate metadata) adds the class and leaves
  // the metadata column alone.
  pg_scalar(c,
      "INSERT INTO events VALUES ('E2', '[\"vehicle\"]'::json,"
      " '{\"source\":\"onvif-recorder\"}'::json,"
      " '2026-11-21T00:00:00Z')");
  CHECK(update_event_plate(c, "E2", "", now),
        "db: a legacy plate upgrade gains the class");
  CHECK(pg_scalar(c, "SELECT metadata::jsonb->>'source' FROM events"
                     " WHERE id = 'E2'") == "onvif-recorder",
        "db: a legacy plate upgrade leaves metadata untouched");
  CHECK(pg_scalar(c, "SELECT metadata::jsonb->'detectedAreas' IS NULL"
                     " FROM events WHERE id = 'E2'") == "t",
        "db: a legacy plate upgrade adds no detectedAreas");
  PQfinish(c);
}

// The recorder's reconnect back-off, driven the way on_event drives it: a
// detection every 100 ms through an outage that ends after 1 s .. 70 s.
// No write gets through while the database is down, so every moment the
// back-off waits after it is back is a detection lost.  That wait stays
// within five seconds, and the attempts during the outage stay few.
namespace recorder_reconnect {
int64_t now_ms = 0;
bool db_up = false;
bool conn_up = false;
int64_t clock() { return now_ms; }
bool up(PGconn*) { return conn_up; }
bool reset(PGconn*, std::string* error) {
  conn_up = db_up;
  if (!conn_up) *error = "FATAL: the database system is starting up";
  return conn_up;
}
}  // namespace recorder_reconnect

static void test_recorder_reconnect_after_outage() {
  namespace rr = recorder_reconnect;
  using onvif::detection_recorder_internal::kReconnectBaseMs;
  using onvif::detection_recorder_internal::kReconnectMaxMs;
  int64_t worst_wait_ms = 0;
  uint64_t worst_attempts = 0;
  for (int64_t outage_ms = 1'000; outage_ms <= 70'000; outage_ms += 1'000) {
    onvif::pg::ReconnectGate gate("recorder_reconnect", kReconnectBaseMs,
                                  kReconnectMaxMs);
    gate.set_clock_for_testing(&rr::clock);
    gate.set_conn_ops_for_testing({&rr::up, &rr::reset});
    rr::now_ms = 1'000'000;
    rr::db_up = false;
    rr::conn_up = false;
    const int64_t back_at = rr::now_ms + outage_ms;
    while (!gate.ensure(nullptr)) {
      rr::now_ms += 100;
      if (rr::now_ms >= back_at) rr::db_up = true;
    }
    worst_wait_ms = std::max(worst_wait_ms, rr::now_ms - back_at);
    if (outage_ms == 60'000) worst_attempts = gate.attempts();
  }
  CHECK(worst_wait_ms <= 5'000,
        "recorder reconnect: detections dropped for up to " +
            std::to_string(worst_wait_ms) + " ms after the database is back");
  CHECK(worst_attempts <= 20,
        "recorder reconnect: " + std::to_string(worst_attempts) +
            " reset attempts during a one-minute outage");
}

// IVS line crossing (issue #45) is momentary: one notification, never an
// "ended" one.  It must produce a *closed* event with the configured
// synthetic duration rather than a row with end IS NULL that
// purge_stale_open_events would delete five minutes later.
static void test_line_crossing_synthetic_duration() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_line_crossing: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_buffer(0, 0);              // isolate the synthetic window
  recorder.set_momentary_event_sec(6);
  recorder.set_coalesce_window(0);        // no coalescing in this test

  onvif::OnvifEvent ev;
  ev.camera_ip   = "192.168.1.202";
  ev.topic       = "tns1:RuleEngine/LineDetector/Crossed";
  ev.event_time  = "2026-03-31T10:00:00Z";
  ev.property_op = "Changed";
  ev.data["ObjectId"] = "7";

  recorder.on_event(ev);

  CHECK(bptr->events.size() == 1,
        "line crossing must record exactly one event, got " +
            std::to_string(bptr->events.size()));

  const auto& e = bptr->events.front();
  CHECK(e.end_ms != 0,
        "line-crossing event must be closed, not left open");
  CHECK(e.end_ms > e.start_ms,
        "line-crossing end must be after start");
  const uint64_t span = e.end_ms - e.start_ms;
  CHECK(span == 6000,
        "synthetic span should be 6000ms (6s window, 0 buffers), got " +
            std::to_string(span));

  // PropertyOperation="Initialized" is the camera echoing its
  // subscription set on (re)connect, not a crossing that just happened.
  // A momentary topic has no state to replay, so it must be ignored --
  // otherwise every reconnect invents an event.
  onvif::OnvifEvent init_ev = ev;
  init_ev.property_op = "Initialized";
  recorder.on_event(init_ev);
  CHECK(bptr->events.size() == 1,
        "Initialized line crossing must not record an event, got " +
            std::to_string(bptr->events.size()));

  // A second, independent crossing records its own event.
  onvif::OnvifEvent ev2 = ev;
  ev2.event_time = "2026-03-31T10:05:00Z";
  recorder.on_event(ev2);
  CHECK(bptr->events.size() == 2,
        "second crossing outside the coalesce window should record a new "
        "event, got " + std::to_string(bptr->events.size()));
}

// Reolink's MyRuleDetector family: FaceDetect maps to the same object
// type as PeopleDetect (a face implies a person), DogCatDetect maps to
// Protect's broader "animal" class.  Both were previously dropped.
static void test_reolink_face_and_animal_topics() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_reolink_topics: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);

  auto fire = [&](const char* topic, const char* ip, bool state) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = ip;
    ev.topic       = topic;
    ev.event_time  = state ? "2026-03-31T11:00:00Z" : "2026-03-31T11:00:05Z";
    ev.property_op = "Changed";
    ev.data["State"] = state ? "true" : "false";
    recorder.on_event(ev);
  };

  fire("tns1:RuleEngine/MyRuleDetector/FaceDetect",   "192.168.1.203", true);
  fire("tns1:RuleEngine/MyRuleDetector/FaceDetect",   "192.168.1.203", false);
  fire("tns1:RuleEngine/MyRuleDetector/DogCatDetect", "192.168.1.204", true);
  fire("tns1:RuleEngine/MyRuleDetector/DogCatDetect", "192.168.1.204", false);

  CHECK(bptr->events.size() == 2,
        "FaceDetect + DogCatDetect should record 2 events, got " +
            std::to_string(bptr->events.size()));

  int person = 0, animal = 0;
  for (const auto& e : bptr->events) {
    if (e.sdt_json == "[\"person\"]") ++person;
    if (e.sdt_json == "[\"animal\"]") ++animal;
  }
  CHECK(person == 1, "FaceDetect should map to person, got " +
                     std::to_string(person));
  CHECK(animal == 1, "DogCatDetect should map to animal, got " +
                     std::to_string(animal));
}

// ONVIF ClassTypes drives the object class when the camera sends it.
// The two indirect values matter most: a Face means a person is present,
// a LicensePlate means a *vehicle* is present -- not a person.
static void test_class_types_mapping() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_class_types: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);
  recorder.set_buffer(0, 0);

  struct Case { const char* cls; const char* want; const char* ip; };
  const Case cases[] = {
    {"Human",        "[\"person\"]",  "192.168.1.210"},
    {"Vehicle",      "[\"vehicle\"]", "192.168.1.211"},
    {"Animal",       "[\"animal\"]",  "192.168.1.212"},
    {"Face",         "[\"person\"]",  "192.168.1.213"},
    {"LicensePlate", "[\"vehicle\"]", "192.168.1.214"},
  };

  for (const auto& c : cases) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = c.ip;
    ev.topic       = "tns1:RuleEngine/LineDetector/Crossed";
    ev.event_time  = "2026-03-31T12:00:00Z";
    ev.property_op = "Changed";
    ev.data["ObjectId"]   = "1";
    ev.data["ClassTypes"] = c.cls;
    recorder.on_event(ev);
  }

  CHECK(bptr->events.size() == 5,
        "expected 5 classified crossings, got " +
            std::to_string(bptr->events.size()));

  for (size_t i = 0; i < bptr->events.size() && i < 5; ++i) {
    CHECK(bptr->events[i].sdt_json == cases[i].want,
          std::string("ClassTypes=") + cases[i].cls + " should map to " +
              cases[i].want + ", got " + bptr->events[i].sdt_json);
  }

  // An unrecognised ClassTypes falls back rather than inventing a class.
  onvif::OnvifEvent odd;
  odd.camera_ip   = "192.168.1.215";
  odd.topic       = "tns1:RuleEngine/LineDetector/Crossed";
  odd.event_time  = "2026-03-31T12:00:00Z";
  odd.property_op = "Changed";
  odd.data["ObjectId"]   = "1";
  odd.data["ClassTypes"] = "Spaceship";
  recorder.on_event(odd);
  CHECK(bptr->events.size() == 6,
        "unknown ClassTypes should still record via the fallback type");
}

// Issue #78: Axis Object Analytics scenario events.  The camera sends
// lower-case classTypes ("human"), active=1/0 as the scenario state, and
// may send the end without a class.
static void test_axis_object_analytics() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_axis: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_buffer(0, 0);

  constexpr char kAny[] =
      "tnsaxis:CameraApplicationPlatform/ObjectAnalytics/Device1ScenarioANY";
  constexpr char kScn1[] =
      "tnsaxis:CameraApplicationPlatform/ObjectAnalytics/Device1Scenario1";

  auto make = [](const char* ip, const char* topic, const char* active,
                 const char* cls, const char* oid = "42") {
    onvif::OnvifEvent ev;
    ev.camera_ip   = ip;
    ev.topic       = topic;
    ev.event_time  = "2026-12-06T18:40:41Z";
    ev.property_op = "Changed";
    ev.data["active"] = active;
    if (cls) ev.data["classTypes"] = cls;
    if (oid) ev.data["objectId"] = oid;
    ev.data["triggerTime"] = "2026-12-06T18:40:41Z";
    return ev;
  };
  auto event_for = [&](const std::string& id) {
    for (const auto& e : bptr->events)
      if (e.id == id) return e;
    return bptr->events.front();
  };

  // 1. The issue's exact payload records a person; an end with no class
  //    still closes it.
  recorder.on_event(make("192.168.1.230", kAny, "1", "human"));
  CHECK(bptr->events.size() == 1,
        "Axis human detection should record 1 event, got " +
            std::to_string(bptr->events.size()));
  if (bptr->events.empty()) return;
  CHECK(bptr->events[0].sdt_json == "[\"person\"]",
        "classTypes=human should map to person, got " +
            bptr->events[0].sdt_json);
  const std::string person_id = bptr->events[0].id;
  recorder.on_event(make("192.168.1.230", kAny, "0", nullptr));
  CHECK(event_for(person_id).end_ms != 0,
        "active=0 without classTypes should close the person event");

  // 2. Vehicle subtypes map to vehicle; "true"/"false" also accepted.
  recorder.on_event(make("192.168.1.231", kScn1, "true", "car"));
  CHECK(bptr->events.size() == 2, "Axis car detection should record");
  if (bptr->events.size() < 2) return;
  CHECK(bptr->events[1].sdt_json == "[\"vehicle\"]",
        "classTypes=car should map to vehicle, got " +
            bptr->events[1].sdt_json);
  const std::string vehicle_id = bptr->events[1].id;
  // The end names a different class: it must still close the vehicle.
  recorder.on_event(make("192.168.1.231", kScn1, "false", "human"));
  CHECK(event_for(vehicle_id).end_ms != 0,
        "scenario end should close the type the scenario opened");

  // 2b. Common vehicle subtypes beyond car map to vehicle.  A different
  //     camera avoids coalescing with the vehicle event just ended.
  const size_t before_van = bptr->events.size();
  recorder.on_event(make("192.168.1.237", kScn1, "1", "van"));
  CHECK(bptr->events.size() == before_van + 1,
        "Axis van detection should record");
  if (bptr->events.size() > before_van) {
    CHECK(bptr->events[before_van].sdt_json == "[\"vehicle\"]",
          "classTypes=van should map to vehicle, got " +
              bptr->events[before_van].sdt_json);
    const std::string van_id = bptr->events[before_van].id;
    recorder.on_event(make("192.168.1.237", kScn1, "0", nullptr));
    CHECK(event_for(van_id).end_ms != 0,
          "the van scenario end should close the vehicle event");
  }

  // 3. Scenario1 and ScenarioANY fire together for one person: one event.
  const size_t before = bptr->events.size();
  recorder.on_event(make("192.168.1.232", kScn1, "1", "human"));
  recorder.on_event(make("192.168.1.232", kAny,  "1", "human"));
  CHECK(bptr->events.size() == before + 1,
        "Scenario1 + ScenarioANY for one person should be one event, got " +
            std::to_string(bptr->events.size() - before));
  recorder.on_event(make("192.168.1.232", kScn1, "0", nullptr));
  if (bptr->events.size() > before)
    CHECK(bptr->events[before].end_ms == 0,
          "Scenario1 ending must not close the event while ScenarioANY is active");
  recorder.on_event(make("192.168.1.232", kAny,  "0", nullptr));
  if (bptr->events.size() > before)
    CHECK(bptr->events[before].end_ms != 0,
          "the shared person event should close when the last scenario ends");

  // 3b. Two objects in one scenario: one object's end leaves the other open.
  const size_t before_objects = bptr->events.size();
  recorder.on_event(make("192.168.1.235", kAny, "1", "human", "A"));
  recorder.on_event(make("192.168.1.235", kAny, "1", "human", "B"));
  CHECK(bptr->events.size() == before_objects + 1,
        "two objects in one scenario should stay one event, got " +
            std::to_string(bptr->events.size() - before_objects));
  if (bptr->events.size() > before_objects) {
    const std::string object_id = bptr->events[before_objects].id;
    recorder.on_event(make("192.168.1.235", kAny, "0", nullptr, "A"));
    CHECK(event_for(object_id).end_ms == 0,
          "one object's end must not close the event while another is active");
    recorder.on_event(make("192.168.1.235", kAny, "0", nullptr, "B"));
    CHECK(event_for(object_id).end_ms != 0,
          "the last object's end should close the event");
  }

  // 4. A counting scenario (totals, no "active") records nothing.
  const size_t before_count = bptr->events.size();
  onvif::OnvifEvent count;
  count.camera_ip   = "192.168.1.233";
  count.topic       = kScn1;
  count.event_time  = "2026-12-06T18:41:00Z";
  count.property_op = "Changed";
  count.data["total"] = "3";
  count.data["totalHuman"] = "2";
  recorder.on_event(count);
  CHECK(bptr->events.size() == before_count,
        "an Axis counting scenario must not record a detection");

  // 4b. Counting scenarios do not mark the camera AI-capable: a following
  //     CellMotionDetector event is still recorded.
  const size_t before_motion = bptr->events.size();
  onvif::OnvifEvent motion;
  motion.camera_ip   = "192.168.1.233";
  motion.topic       = "tns1:RuleEngine/CellMotionDetector/Motion";
  motion.event_time  = "2026-12-06T18:41:05Z";
  motion.property_op = "Changed";
  motion.data["IsMotion"] = "true";
  recorder.on_event(motion);
  CHECK(bptr->events.size() == before_motion + 1,
        "an Axis counting scenario must not suppress basic motion");

  // 5. No class at all: recorded with the default type, not dropped.
  const size_t before_default = bptr->events.size();
  recorder.on_event(make("192.168.1.234", kAny, "1", ""));
  CHECK(bptr->events.size() == before_default + 1,
        "an Axis scenario with no class should use the default type");

  // 6. An Axis end without a tracked start must not close another rule's
  //    event.  Cell motion opens the same fallback type the Axis end
  //    would use, so the old fall-through would close it.
  const size_t before_untracked = bptr->events.size();
  onvif::OnvifEvent generic;
  generic.camera_ip   = "192.168.1.236";
  generic.topic       = "tns1:RuleEngine/CellMotionDetector/Motion";
  generic.event_time  = "2026-12-06T18:42:00Z";
  generic.property_op = "Changed";
  generic.data["IsMotion"] = "true";
  recorder.on_event(generic);
  CHECK(bptr->events.size() == before_untracked + 1,
        "the generic motion event should be recorded");
  if (bptr->events.size() > before_untracked) {
    const std::string open_id = bptr->events[before_untracked].id;
    recorder.on_event(make("192.168.1.236", kAny, "0", nullptr, nullptr));
    CHECK(event_for(open_id).end_ms == 0,
          "an untracked Axis end must not close another rule's event");
  }
}

// Run the exact Axis Object Analytics payload captured in issue #78 through
// the recorder.  The fixture is parsed-event JSONL so a fuller camera capture
// can be added without changing this harness.
static void test_axis_object_analytics_fixture() {
  const auto events = load_event_fixture(
      source_dir() + "testdata/axis_object_analytics_20261206.jsonl");
  CHECK(events.size() >= 2,
        "Axis fixture should contain at least a start and an end");
  if (events.size() < 2) return;

  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_axis_fixture: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_buffer(0, 0);

  for (const auto& ev : events) recorder.on_event(ev);

  CHECK(bptr->events.size() == 1,
        "the Axis fixture should record one event, got " +
            std::to_string(bptr->events.size()));
  if (bptr->events.size() == 1) {
    CHECK(bptr->events[0].sdt_json == "[\"person\"]",
          "the Axis fixture should record a person, got " +
              bptr->events[0].sdt_json);
    CHECK(bptr->events[0].end_ms != 0,
          "the Axis fixture end should close the event");
  }
}

static void test_drop_unclassified_motion(const std::string& ubv_dir) {
  // Part 1: generic motion is dropped.
  {
    auto backend = std::make_unique<MockBackend>();
    MockBackend* bptr = backend.get();
    auto rec_or =
        onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
    CHECK(rec_or.ok(), "drop_unclassified: CreateWithBackend failed");
    onvif::DetectionRecorder& recorder = **rec_or;
    recorder.set_ubv_dir(ubv_dir);
    recorder.set_drop_unclassified_motion(true);

    auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
    SnapshotSyntheticEmulator emu("192.168.1.211",
      {make_cell_motion_response(true,  "2026-03-24T10:00:00Z"),
       make_cell_motion_response(false, "2026-03-24T10:00:05Z")},
      jpeg);
    emu.start();

    bool ok = run_single_camera(emu, recorder, 2);
    CHECK(ok, "drop_unclassified: timed out (motion)");
    int events = static_cast<int>(bptr->events.size());
    CHECK(events == 0,
          "drop_unclassified: expected 0 events for unclassified motion, got "
          + std::to_string(events));
  }

  // Part 2: a real AI event (human -> person) is still recorded.
  {
    auto backend = std::make_unique<MockBackend>();
    MockBackend* bptr = backend.get();
    auto rec_or =
        onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
    CHECK(rec_or.ok(), "drop_unclassified: CreateWithBackend failed (ai)");
    onvif::DetectionRecorder& recorder = **rec_or;
    recorder.set_ubv_dir(ubv_dir);
    recorder.set_drop_unclassified_motion(true);

    auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
    SnapshotSyntheticEmulator emu("192.168.1.212",
      {make_human_shape_response(true,  "2026-03-24T10:01:00Z"),
       make_human_shape_response(false, "2026-03-24T10:01:05Z")},
      jpeg);
    emu.start();

    bool ok = run_single_camera(emu, recorder, 2);
    CHECK(ok, "drop_unclassified: timed out (ai)");
    int events = static_cast<int>(bptr->events.size());
    CHECK(events == 1,
          "drop_unclassified: expected AI event recorded, got "
          + std::to_string(events));
    int person_sdo = 0;
    for (auto& s : bptr->sdos) if (s.obj_type == "person") ++person_sdo;
    CHECK(person_sdo == 1,
          "drop_unclassified: expected 1 person SDO, got "
          + std::to_string(person_sdo));
  }
}

// The momentary exemption: a line crossing is a deliberate analytic trip,
// not pixel noise, so --drop_unclassified_motion must not discard it even
// when the camera sends no ClassTypes and NanoDet-M isn't available.
static void test_drop_unclassified_spares_line_crossing() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "drop_unclassified/momentary: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_drop_unclassified_motion(true);
  recorder.set_coalesce_window(0);

  onvif::OnvifEvent ev;
  ev.camera_ip   = "192.168.1.213";
  ev.topic       = "tns1:RuleEngine/LineDetector/Crossed";
  ev.event_time  = "2026-03-24T10:02:00Z";
  ev.property_op = "Changed";
  ev.data["ObjectId"] = "3";          // no ClassTypes -> from_fallback
  recorder.on_event(ev);

  CHECK(bptr->events.size() == 1,
        "line crossing must survive --drop_unclassified_motion, got " +
            std::to_string(bptr->events.size()));
  // The complementary case -- generic motion actually being dropped -- is
  // covered by test_drop_unclassified_motion, which drives a camera
  // emulator so the snapshot/NanoDet path the drop hangs off is exercised.
}



// A momentary crossing must never close an unrelated stateful detection
// that happens to share its (camera, type) key.  Dahua IVS cameras run a
// cross-line rule alongside a human-shape rule, so a crossing carrying
// ClassTypes=Human lands on the same key as an in-progress person event.
static void test_momentary_does_not_close_stateful_event() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "momentary/stateful: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);   // isolate: no merging
  recorder.set_buffer(0, 0);

  const char* kCam = "192.168.1.220";

  // Person walks in -> stateful event opens and stays open.
  onvif::OnvifEvent start;
  start.camera_ip   = kCam;
  start.topic       = "tns1:UserAlarm/IVA/HumanShapeDetect";
  start.event_time  = "2026-03-24T12:00:00Z";
  start.property_op = "Changed";
  start.data["State"] = "true";
  recorder.on_event(start);
  CHECK(bptr->events.size() == 1, "stateful event should open");
  const std::string person_id = bptr->events.front().id;

  // Line crossing on the same camera, same resolved type.
  onvif::OnvifEvent cross;
  cross.camera_ip   = kCam;
  cross.topic       = "tns1:RuleEngine/LineDetector/Crossed";
  cross.event_time  = "2026-03-24T12:00:05Z";
  cross.property_op = "Changed";
  cross.data["ObjectId"]   = "1";
  cross.data["ClassTypes"] = "Human";   // -> "human", same key as above
  recorder.on_event(cross);

  // The person's event must still be open and untouched.
  for (const auto& e : bptr->events) {
    if (e.id == person_id) {
      CHECK(e.end_ms == 0,
            "stateful person event must NOT be closed by a crossing");
    }
  }

  // Person leaves -> their own end must still land.
  onvif::OnvifEvent stop = start;
  stop.event_time  = "2026-03-24T12:01:00Z";
  stop.data["State"] = "false";
  recorder.on_event(stop);

  bool closed = false;
  for (const auto& e : bptr->events)
    if (e.id == person_id && e.end_ms != 0) closed = true;
  CHECK(closed,
        "stateful person event must still close via its own ended event");
}


// Issue #60: a crossing that coalesces into a recently ended event must
// close it again.  Momentary detections never send "ended", so leaving the
// re-opened event in open_ made every later detection of the same type on
// that camera merge into it until the service restarted.
static void test_momentary_reopen_does_not_stick() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "momentary/reopen: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(1);
  recorder.set_buffer(0, 0);
  recorder.set_momentary_event_sec(6);

  const char* kCam = "192.168.1.221";
  onvif::OnvifEvent cross;
  cross.camera_ip   = kCam;
  cross.topic       = "tns1:RuleEngine/LineDetector/Crossed";
  cross.event_time  = "2026-03-24T12:00:00Z";
  cross.property_op = "Changed";
  cross.data["ObjectId"]   = "1";
  cross.data["ClassTypes"] = "Human";
  recorder.on_event(cross);
  CHECK(bptr->events.size() == 1, "momentary/reopen: first crossing records");
  const std::string first_id = bptr->events.front().id;
  const uint64_t first_end = bptr->events.front().end_ms;

  // Second crossing inside the window merges into the first event ...
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  cross.event_time = "2026-03-24T12:00:01Z";
  cross.data["ObjectId"] = "2";
  recorder.on_event(cross);
  CHECK(bptr->events.size() == 1,
        "momentary/reopen: second crossing coalesces, got " +
            std::to_string(bptr->events.size()));
  // ... and leaves it closed, extended to the second crossing.
  CHECK(bptr->events.front().end_ms > first_end,
        "momentary/reopen: coalesced crossing must extend the event end");

  // Once the window has passed, a new detection of the same type must
  // start its own event instead of merging into the crossing's.
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  onvif::OnvifEvent person;
  person.camera_ip   = kCam;
  person.topic       = "tns1:UserAlarm/IVA/HumanShapeDetect";
  person.event_time  = "2026-03-24T12:05:00Z";
  person.property_op = "Changed";
  person.data["State"] = "true";
  recorder.on_event(person);
  CHECK(bptr->events.size() == 2,
        "momentary/reopen: later detection must open a new event, got " +
            std::to_string(bptr->events.size()));
  CHECK(bptr->events.back().id != first_id,
        "momentary/reopen: later detection must not reuse the crossing event");
}


// The UOS notification path is the whole point of the thumbnail feature,
// and until UosEmulator learned these endpoints every test here silently
// exercised the legacy fallback instead.  Pin the payload schema, the
// startup registration, and the re-register-on-500 retry.
static void test_uos_notify_payload_and_retry() {
  onvif::ProtectUserIdProvider uid("test-user-id", "");

  // Part 1: payload schema + registration.
  {
    UosEmulator uos;
    uos.set_alarms_json(std::string(R"([{"id":"aaa111","name":"Front person",
      "enable":true,"conditions":[{"source":"person"}],)") +
                        kPushAction + "}]");
    uos.start();

    onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
    notifier.set_mode_probe(local_console);
    notifier.refresh_alarms();
    notifier.notify("person", "AABBCCDDEEFF", "event-uuid-abc",
                    1234567890000ULL);

    const auto regs = uos.register_bodies();
    CHECK(!regs.empty(),
          "UOS: startup must register automations with the external manager");
    CHECK(uos.rejected_internal_with_user() == 0,
          "UOS: /internal/ automation calls must not carry X-UserId "
          "(Protect 7.3 answers those with 404)");

    const auto bodies = uos.notify_bodies();
    CHECK(bodies.size() == 1,
          "UOS: expected 1 notify body, got " + std::to_string(bodies.size()));
    if (!bodies.empty()) {
      const std::string& b = bodies[0];
      // The real eventId is the entire reason this path exists -- the
      // legacy endpoint hardcodes "expectedNoEventId" so Protect can
      // never resolve a thumbnail.
      CHECK(b.find("event-uuid-abc") != std::string::npos,
            "UOS: notify body must carry the real eventId");
      CHECK(b.find("\"alarm_id\":\"aaa111\"") != std::string::npos,
            "UOS: notify body must name the automation");
      CHECK(b.find("sourceEvent") != std::string::npos,
            "UOS: notify body must carry sourceEvent for thumbnail lookup");
      // Protect 7.3 rejects a sourceEvent without `type`, and resolves
      // the camera from `camera`.
      CHECK(b.find("\"sourceEvent\":{\"type\":\"smartDetectZone\"") !=
                std::string::npos,
            "UOS: sourceEvent must carry type (required by Protect 7.3)");
      CHECK(b.find("\"smartDetectTypes\":[\"person\"]") != std::string::npos,
            "UOS: sourceEvent must carry the smart detect type");
      CHECK(b.find("test-user-id") != std::string::npos,
            "UOS: notify body must address a receiver");
    }
  }

  // Part 2: HTTP 500 ("Alarm not found") re-registers and retries.
  {
    UosEmulator uos;
    uos.set_alarms_json(std::string(R"([{"id":"bbb222","name":"Gate person",
      "enable":true,"conditions":[{"source":"person"}],)") +
                        kPushAction + "}]");
    uos.start();
    uos.set_notify_status(500);

    onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
    notifier.set_mode_probe(local_console);
    notifier.refresh_alarms();
    const size_t regs_before = uos.register_bodies().size();

    notifier.notify("person", "AABBCCDDEEFF", "event-uuid-500",
                    1234567890000ULL);

    CHECK(uos.notify_bodies().size() == 2,
          "UOS: a 500 must be retried once, got " +
              std::to_string(uos.notify_bodies().size()) + " attempt(s)");
    CHECK(uos.register_bodies().size() > regs_before,
          "UOS: a 500 must trigger a re-registration before the retry");
  }

  // Part 3: the legacy /run route refused with 400, as Protect does once
  // Global Alarm Manager is on.  On the Local path the notification still
  // goes through the automation manager and /run is not used.  (On a
  // Global console the recorder sends to UniFi OS instead; see
  // test_alarm_notifier.)
  {
    UosEmulator uos;
    uos.set_alarms_json(std::string(R"([{"id":"ccc333","name":"Drive person",
      "enable":true,"conditions":[{"source":"person"}],)") +
                        kPushAction + "}]");
    uos.set_global_alarm_manager(true);
    uos.start();

    onvif::AlarmNotifier notifier(uos.base_url(), &uid, "", kNoUos);
    notifier.set_mode_probe(local_console);
    notifier.refresh_alarms();
    notifier.notify("person", "AABBCCDDEEFF", "event-uuid-global",
                    1234567890000ULL);

    CHECK(uos.notify_bodies().size() == 1,
          "UOS/run refused: notification must go through the UOS manager, got " +
              std::to_string(uos.notify_bodies().size()));
    CHECK(uos.posted_events().empty(),
          "UOS/run refused: the refused legacy path must not be used");
    CHECK(uos.rejected_internal_with_user() == 0,
          "UOS/run refused: no /internal/ call may carry X-UserId");
  }
}


// --drop_unclassified_motion must not depend on a snapshot arriving.  It
// previously sat inside the snapshot-success block, so it silently
// no-opped whenever the fetch failed -- i.e. on exactly the flaky-snapshot
// firmwares that generate the phantom "person" events it exists to stop.
static void test_drop_unclassified_without_snapshot() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "drop/no-snapshot: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_drop_unclassified_motion(true);
  recorder.set_coalesce_window(0);
  // No set_snapshot() call at all, so there is no snapshot URL and the
  // whole fetch/crop/NanoDet block is skipped.

  onvif::OnvifEvent m;
  m.camera_ip   = "192.168.1.230";
  m.topic       = "tns1:RuleEngine/CellMotionDetector/Motion";
  m.event_time  = "2026-03-24T13:00:00Z";
  m.property_op = "Changed";
  m.data["IsMotion"] = "true";
  recorder.on_event(m);

  CHECK(bptr->events.empty(),
        "unclassified motion must be dropped even with no snapshot, got " +
            std::to_string(bptr->events.size()));

  // A real camera AI event on the same recorder is still recorded.
  onvif::OnvifEvent ai;
  ai.camera_ip   = "192.168.1.231";
  ai.topic       = "tns1:UserAlarm/IVA/HumanShapeDetect";
  ai.event_time  = "2026-03-24T13:01:00Z";
  ai.property_op = "Changed";
  ai.data["State"] = "true";
  recorder.on_event(ai);
  CHECK(bptr->events.size() == 1,
        "camera AI events must survive --drop_unclassified_motion, got " +
            std::to_string(bptr->events.size()));

  // And so is a line crossing (momentary exemption).
  onvif::OnvifEvent cross;
  cross.camera_ip   = "192.168.1.232";
  cross.topic       = "tns1:RuleEngine/LineDetector/Crossed";
  cross.event_time  = "2026-03-24T13:02:00Z";
  cross.property_op = "Changed";
  cross.data["ObjectId"] = "9";
  recorder.on_event(cross);
  CHECK(bptr->events.size() == 2,
        "line crossings must survive --drop_unclassified_motion, got " +
            std::to_string(bptr->events.size()));
}

// Generic motion events, built directly for the default_object_type tests.
static onvif::OnvifEvent make_cell_motion_event(const std::string& ip) {
  onvif::OnvifEvent e;
  e.camera_ip   = ip;
  e.topic       = "tns1:RuleEngine/CellMotionDetector/Motion";
  e.event_time  = "2026-03-24T14:00:00Z";
  e.property_op = "Changed";
  e.data["IsMotion"] = "true";
  return e;
}

static onvif::OnvifEvent make_motion_alarm_event(const std::string& ip) {
  onvif::OnvifEvent e;
  e.camera_ip   = ip;
  e.topic       = "tns1:VideoSource/MotionAlarm";
  e.event_time  = "2026-03-24T14:00:00Z";
  e.property_op = "Changed";
  e.data["State"] = "true";
  return e;
}

// Every default_object_type value records generic motion as that type,
// whatever its case and surrounding spaces.
static void test_default_object_type_each_value() {
  const std::pair<const char*, const char*> cases[] = {
    {"person", "person"}, {"vehicle", "vehicle"}, {"animal", "animal"},
    {"package", "package"}, {" Vehicle ", "vehicle"},
  };
  for (const auto& [setting, want] : cases) {
    auto backend = std::make_unique<MockBackend>();
    MockBackend* bptr = backend.get();
    auto rec_or =
        onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
    CHECK(rec_or.ok(), "default_type_each: CreateWithBackend failed");
    onvif::DetectionRecorder& recorder = **rec_or;
    recorder.set_coalesce_window(0);
    recorder.set_default_object_type(setting);

    recorder.on_event(make_cell_motion_event("192.168.1.233"));
    const std::string label =
        std::string("default_object_type=\"") + setting + "\"";
    CHECK(bptr->events.size() == 1,
          label + ": expected 1 event, got " +
              std::to_string(bptr->events.size()));
    if (bptr->events.empty()) continue;
    CHECK(bptr->events[0].sdt_json == std::string("[\"") + want + "\"]",
          label + ": expected " + want + ", got " + bptr->events[0].sdt_json);
    CHECK(!bptr->sdos.empty() && bptr->sdos[0].obj_type == want,
          label + ": smartDetectObjects type must be " + want);
  }
}

// A camera or proxy that reads plates puts the text on its vehicle event
// as a tt:SimpleItem.  The event is recorded the way Protect's own
// licence-plate events are shaped: both classes in smartDetectTypes, a
// second smartDetectObjects row typed licensePlate holding the text, the
// plate on the raw and track payloads, and a Find Anything label.  A
// plate on a non-vehicle event is dropped.
static void test_license_plate_recording() {
  onvif::protect_version::ResetForTesting();
  onvif::protect_version::SetCurrent({7, 1, 47});

  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "license_plate: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);

  onvif::OnvifEvent ev;
  ev.camera_ip   = "192.168.1.244";
  ev.topic       = "tns1:VehicleAlarm/IVB/VehicleDetect";
  ev.event_time  = "2026-11-18T10:00:00Z";
  ev.property_op = "Changed";
  ev.data["State"]       = "true";
  ev.data["PlateNumber"] = "  XX-111-X ";
  ev.data["Country"]     = " NL ";
  ev.data["Confidence"]  = "87.4%";
  recorder.on_event(ev);

  CHECK(bptr->events.size() == 1, "license_plate: expected 1 event row");
  CHECK(bptr->events[0].sdt_json == "[\"vehicle\",\"licensePlate\"]",
        "license_plate: expected both classes, got " +
            bptr->events[0].sdt_json);
  CHECK(bptr->sdos.size() == 2,
        "license_plate: expected a vehicle and a licensePlate object");
  if (bptr->sdos.size() == 2) {
    CHECK(bptr->sdos[0].obj_type == "vehicle",
          "license_plate: first object must stay the vehicle");
    CHECK(bptr->sdos[1].obj_type == "licensePlate",
          "license_plate: second object must be licensePlate");
  }
  CHECK(bptr->sdrs.size() == 1 && bptr->sdrs[0].plate == "XX-111-X",
        "license_plate: smartDetectRaws payload must carry the plate");
  CHECK(bptr->sdts.size() == 1 && bptr->sdts[0].plate == "XX-111-X",
        "license_plate: smartDetectTracks payload must carry the plate");
  CHECK(bptr->sdas.size() == 2 &&
            bptr->sdos.size() == 2 &&
            bptr->sdas[1].sdo_id == bptr->sdos[1].id,
        "license_plate: the plate object needs its own area row");
  if (bptr->sdos.size() == 2) {
    const auto& plate_attrs = bptr->sdo_attributes[bptr->sdos[1].id];
    const auto& veh_attrs   = bptr->sdo_attributes[bptr->sdos[0].id];
    CHECK(plate_attrs.find("\"matchedName\":\"XX-111-X\"") !=
              std::string::npos,
          "license_plate: plate object must carry the text in matchedName");
    CHECK(plate_attrs.find("\"capturedByAiKey\":true") != std::string::npos,
          "license_plate: plate object must be marked capturedByAiKey");
    CHECK(plate_attrs.find("\"confidence\":87") != std::string::npos,
          "license_plate: plate object must carry the reader confidence");
    CHECK(plate_attrs.find("\"plateCountry\":\"NL\"") != std::string::npos,
          "license_plate: plate object must carry the country");
    CHECK(veh_attrs.find("\"matchedName\":null") != std::string::npos,
          "license_plate: the vehicle object keeps a null matchedName");
    CHECK(veh_attrs.find("\"confidence\":100") != std::string::npos,
          "license_plate: the vehicle object keeps its own confidence");
    CHECK(veh_attrs.find("plateCountry") == std::string::npos,
          "license_plate: the vehicle object must not gain the plate country");
  }

  bool event_label = false, object_label = false;
  for (const auto& row : bptr->det_labels) {
    bool has_plate_label = false;
    for (int lid : row.lids) {
      for (const auto& [name, l] : bptr->labels) {
        if (l == lid && name == "smartDetectType:licensePlate")
          has_plate_label = true;
      }
    }
    if (!has_plate_label) continue;
    if (row.object_id.empty()) event_label = true;
    else                      object_label = true;
  }
  CHECK(event_label, "license_plate: event-level plate label missing");
  CHECK(object_label, "license_plate: plate object needs its own label row");

  // The plate object's own row carries exactly the plate label; the
  // vehicle object's row also listing it is not enough.
  bool plate_object_row = false;
  if (bptr->sdos.size() == 2) {
    for (const auto& row : bptr->det_labels) {
      if (row.object_id != bptr->sdos[1].id || row.lids.size() != 1) continue;
      for (const auto& [name, l] : bptr->labels) {
        if (l == row.lids[0] && name == "smartDetectType:licensePlate")
          plate_object_row = true;
      }
    }
  }
  CHECK(plate_object_row,
        "license_plate: the plate object needs a row with only its label");

  const std::string& md = bptr->last_event_metadata;
  CHECK(md.find("\"matchedName\":\"XX-111-X\"") != std::string::npos,
        "license_plate: metadata must carry the plate in matchedName");
  CHECK(md.find("\"name\":\"XX-111-X\"") != std::string::npos,
        "license_plate: metadata plate entry must carry the plate name");
  CHECK(md.find("\"type\":\"licensePlate\"") != std::string::npos,
        "license_plate: metadata must type the plate object");
  CHECK(md.find("\"plateCountry\":\"NL\"") != std::string::npos,
        "license_plate: metadata must carry the plate country");
  CHECK(md.find("\"confidence\":87") != std::string::npos,
        "license_plate: metadata plate entry must carry the confidence");

  // A plate attached to a person event is not something Protect can
  // represent; it must not invent a plate class or object.
  bptr->events.clear();
  bptr->sdos.clear();
  bptr->sdrs.clear();
  bptr->sdts.clear();
  onvif::OnvifEvent person;
  person.camera_ip   = "192.168.1.245";
  person.topic       = "tns1:UserAlarm/IVA/HumanShapeDetect";
  person.event_time  = "2026-11-18T10:01:00Z";
  person.property_op = "Changed";
  person.data["State"]       = "true";
  person.data["PlateNumber"] = "AB-123-CD";
  recorder.on_event(person);
  CHECK(bptr->events.size() == 1 &&
            bptr->events[0].sdt_json == "[\"person\"]",
        "license_plate: a plate on a person must not change its class");
  CHECK(bptr->sdos.size() == 1 && bptr->sdos[0].obj_type == "person",
        "license_plate: a plate on a person must not add an object");
  CHECK(bptr->sdrs.size() == 1 && bptr->sdrs[0].plate.empty(),
        "license_plate: a plate on a person must not be written");

  // An item holding only whitespace is not a plate.
  bptr->events.clear();
  bptr->sdos.clear();
  bptr->sdrs.clear();
  onvif::OnvifEvent blank;
  blank.camera_ip   = "192.168.1.246";
  blank.topic       = "tns1:VehicleAlarm/IVB/VehicleDetect";
  blank.event_time  = "2026-11-18T10:02:00Z";
  blank.property_op = "Changed";
  blank.data["State"]       = "true";
  blank.data["PlateNumber"] = "   ";
  recorder.on_event(blank);
  CHECK(bptr->events.size() == 1 &&
            bptr->events[0].sdt_json == "[\"vehicle\"]",
        "license_plate: blank item must leave the event a plain vehicle");

  // Control bytes and invalid UTF-8 are dropped rather than sent to
  // PostgreSQL, which would reject the INSERT and leave the event
  // without its objects.
  bptr->events.clear();
  bptr->sdos.clear();
  bptr->sdrs.clear();
  onvif::OnvifEvent dirty;
  dirty.camera_ip   = "192.168.1.247";
  dirty.topic       = "tns1:VehicleAlarm/IVB/VehicleDetect";
  dirty.event_time  = "2026-11-18T10:03:00Z";
  dirty.property_op = "Changed";
  dirty.data["State"] = "true";
  dirty.data["PlateNumber"] =
      std::string("A") + '\x01' + "B" + static_cast<char>(0xFF) + "C";
  recorder.on_event(dirty);
  CHECK(bptr->sdrs.size() == 1 && bptr->sdrs[0].plate == "ABC",
        "license_plate: control and invalid bytes must be dropped");

  // A plate arriving on a detection coalesced into an open event must
  // upgrade that event: its smartDetectTypes, metadata and event-level
  // label gain the class instead of the plate existing only in object
  // rows.
  recorder.set_coalesce_window(30);
  bptr->events.clear();
  bptr->sdos.clear();
  bptr->sdrs.clear();
  bptr->sdts.clear();
  bptr->sdas.clear();
  bptr->det_labels.clear();
  bptr->plate_upgrades.clear();

  onvif::OnvifEvent first;
  first.camera_ip   = "192.168.1.248";
  first.topic       = "tns1:VehicleAlarm/IVB/VehicleDetect";
  first.event_time  = "2026-11-18T10:04:00Z";
  first.property_op = "Changed";
  first.data["State"] = "true";
  recorder.on_event(first);
  CHECK(bptr->events.size() == 1 &&
            bptr->events[0].sdt_json == "[\"vehicle\"]",
        "license_plate coalesced: the first detection starts a vehicle");

  onvif::OnvifEvent later = first;
  later.event_time           = "2026-11-18T10:04:05Z";
  later.data["PlateNumber"]  = "XX-111-X";
  recorder.on_event(later);
  CHECK(bptr->events.size() == 1,
        "license_plate coalesced: the detection merges into the event");
  CHECK(bptr->events[0].sdt_json == "[\"vehicle\",\"licensePlate\"]",
        "license_plate coalesced: the event row gains the plate class");
  CHECK(bptr->plate_upgrades.size() == 1 &&
            bptr->plate_upgrades[0].event_id == bptr->events[0].id,
        "license_plate coalesced: the surviving event is upgraded once");
  if (!bptr->plate_upgrades.empty()) {
    const std::string& md = bptr->plate_upgrades[0].metadata;
    CHECK(md.find("\"matchedName\":\"XX-111-X\"") != std::string::npos &&
              md.find("\"type\":\"licensePlate\"") != std::string::npos,
          "license_plate coalesced: the plate entry reaches the metadata");
  }

  // Two cars inside the coalesce window must stay separate events.  An
  // event row holds one plate, so merging would drop the second plate.
  bptr->events.clear();
  bptr->sdos.clear();
  bptr->sdrs.clear();
  bptr->sdts.clear();
  bptr->sdas.clear();
  bptr->det_labels.clear();
  bptr->plate_upgrades.clear();

  onvif::OnvifEvent car_a = first;
  car_a.camera_ip          = "192.168.1.249";
  car_a.event_time         = "2026-11-18T10:05:00Z";
  car_a.data["PlateNumber"] = "PJ-131-X";
  recorder.on_event(car_a);
  onvif::OnvifEvent car_a_end = car_a;
  car_a_end.event_time        = "2026-11-18T10:05:13Z";
  car_a_end.data["State"]     = "false";
  car_a_end.data.erase("PlateNumber");
  recorder.on_event(car_a_end);

  onvif::OnvifEvent car_b = car_a;
  car_b.event_time          = "2026-11-18T10:05:20Z";
  car_b.data["PlateNumber"] = "AB-123-CD";
  recorder.on_event(car_b);
  onvif::OnvifEvent car_b_end = car_b;
  car_b_end.event_time        = "2026-11-18T10:05:30Z";
  car_b_end.data["State"]     = "false";
  car_b_end.data.erase("PlateNumber");
  recorder.on_event(car_b_end);

  CHECK(bptr->events.size() == 2,
        "license_plate: two cars within the coalesce window need two events, got " +
            std::to_string(bptr->events.size()));
  for (const auto& row : bptr->events) {
    CHECK(row.sdt_json == "[\"vehicle\",\"licensePlate\"]",
          "license_plate: each car's event must carry the plate class, got " +
              row.sdt_json);
  }
  CHECK(bptr->sdrs.size() == 2 &&
            bptr->sdrs[0].plate == "PJ-131-X" &&
            bptr->sdrs[1].plate == "AB-123-CD",
        "license_plate: each car must keep its own plate");

  onvif::protect_version::ResetForTesting();
}

// Country and Confidence travel as optional tt:SimpleItems next to
// PlateNumber.  Confidence accepts a 0..1 fraction or a percentage and
// lands on the plate object's attributes.confidence; an unparseable value
// falls back to the default 100.
static void test_plate_country_confidence_normalisation() {
  onvif::protect_version::ResetForTesting();
  onvif::protect_version::SetCurrent({7, 1, 47});

  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "plate_normalise: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);

  auto attributes_for = [&](const std::string& event_id) -> std::string {
    for (const auto& row : bptr->sdos) {
      if (row.event_id == event_id && row.obj_type == "licensePlate") {
        auto it = bptr->sdo_attributes.find(row.id);
        if (it != bptr->sdo_attributes.end()) return it->second;
      }
    }
    return {};
  };
  auto record = [&](const std::string& ip, const std::string& confidence,
                    const std::string& country) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = ip;
    ev.topic       = "tns1:VehicleAlarm/IVB/VehicleDetect";
    ev.event_time  = "2026-11-18T11:00:00Z";
    ev.property_op = "Changed";
    ev.data["State"]       = "true";
    ev.data["PlateNumber"] = "AB-12-CD";
    if (!confidence.empty()) ev.data["Confidence"] = confidence;
    if (!country.empty())    ev.data["Country"]    = country;
    recorder.on_event(ev);
  };

  record("192.168.1.250", "0.93", "");
  CHECK(bptr->events.size() == 1, "plate_normalise: expected one event");
  const std::string fraction = attributes_for(bptr->events[0].id);
  CHECK(fraction.find("\"confidence\":93") != std::string::npos,
        "plate_normalise: 0.93 must become 93, got " + fraction);
  CHECK(fraction.find("plateCountry") == std::string::npos,
        "plate_normalise: no country must add no key");

  record("192.168.1.251", "1", "");
  const std::string one = attributes_for(bptr->events[1].id);
  CHECK(one.find("\"confidence\":100") != std::string::npos,
        "plate_normalise: 1 must become 100, got " + one);

  record("192.168.1.252", "not-a-number", "  nz  ");
  const std::string invalid = attributes_for(bptr->events[2].id);
  CHECK(invalid.find("\"confidence\":100") != std::string::npos,
        "plate_normalise: invalid confidence keeps the default, got " +
            invalid);
  CHECK(invalid.find("\"plateCountry\":\"nz\"") != std::string::npos,
        "plate_normalise: the country is trimmed and kept, got " + invalid);

  record("192.168.1.253", "1e300", "");
  const std::string huge = attributes_for(bptr->events[3].id);
  CHECK(huge.find("\"confidence\":100") != std::string::npos,
        "plate_normalise: an out-of-range value clamps to 100, got " + huge);

  onvif::protect_version::ResetForTesting();
}

// default_object_type=motion leaves unclassified generic motion to
// Protect's own motion events, exactly as --drop_unclassified_motion
// does: camera AI events, line crossings, field rules without a class and
// per-camera overrides are still recorded.
static void test_default_object_type_motion() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "default_type_motion: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);
  recorder.set_drop_unclassified_motion(false);  // motion alone must do it
  recorder.set_default_object_type("Motion");

  recorder.on_event(make_cell_motion_event("192.168.1.234"));
  recorder.on_event(make_motion_alarm_event("192.168.1.235"));
  CHECK(bptr->events.empty(),
        "default_type_motion: unclassified motion must not be recorded, got " +
            std::to_string(bptr->events.size()));

  // Camera AI event: recorded with the camera's class.
  onvif::OnvifEvent ai;
  ai.camera_ip   = "192.168.1.236";
  ai.topic       = "tns1:RuleEngine/MyRuleDetector/VehicleDetect";
  ai.event_time  = "2026-03-24T14:01:00Z";
  ai.property_op = "Changed";
  ai.data["State"] = "true";
  recorder.on_event(ai);
  CHECK(bptr->events.size() == 1 &&
            bptr->events.back().sdt_json == "[\"vehicle\"]",
        "default_type_motion: camera AI vehicle must be recorded as vehicle");

  // Line crossing without a class: recorded, as person.
  onvif::OnvifEvent cross;
  cross.camera_ip   = "192.168.1.237";
  cross.topic       = "tns1:RuleEngine/LineDetector/Crossed";
  cross.event_time  = "2026-03-24T14:02:00Z";
  cross.property_op = "Changed";
  cross.data["ObjectId"] = "4";
  recorder.on_event(cross);
  CHECK(bptr->events.size() == 2 &&
            bptr->events.back().sdt_json == "[\"person\"]",
        "default_type_motion: line crossing must be recorded as person");

  // Field rule whose name carries no class: recorded, as person.
  onvif::OnvifEvent field;
  field.camera_ip   = "192.168.1.238";
  field.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
  field.event_time  = "2026-03-24T14:03:00Z";
  field.property_op = "Changed";
  field.source["Rule"]   = "MyFieldDetector1";
  field.data["IsInside"] = "true";
  recorder.on_event(field);
  CHECK(bptr->events.size() == 3 &&
            bptr->events.back().sdt_json == "[\"person\"]",
        "default_type_motion: field rule must be recorded as person");

  // A per-camera override still applies to that camera's motion.
  recorder.set_camera_object_type("192.168.1.239", "animal");
  recorder.on_event(make_cell_motion_event("192.168.1.239"));
  CHECK(bptr->events.size() == 4 &&
            bptr->events.back().sdt_json == "[\"animal\"]",
        "default_type_motion: per-camera override must still be recorded");

  for (const auto& sdo : bptr->sdos) {
    CHECK(sdo.obj_type != "motion",
          "default_type_motion: motion is never written as an object type");
  }
}

// NanoDet-M from the model files Bazel names in NANODET_PARAM and
// NANODET_BIN.  Null when they are not set, as when the binary is run by
// hand; the caller then skips its checks.
static std::unique_ptr<object_detect::ObjectDetector> load_nanodet() {
  const char* param = std::getenv("NANODET_PARAM");
  const char* bin   = std::getenv("NANODET_BIN");
  if (param == nullptr || bin == nullptr) return nullptr;
  auto det_or = object_detect::ObjectDetector::Load(param, bin);
  CHECK(det_or.ok(), "NanoDet-M failed to load: " +
                         std::string(det_or.status().message()));
  if (!det_or.ok()) return nullptr;
  return std::move(*det_or);
}

// With default_object_type=motion, generic motion that NanoDet-M
// classifies is recorded with the inferred class, and motion it cannot
// classify is not recorded.  Under the default "person" the same two
// snapshots are both recorded.
static void test_default_object_type_motion_nanodet(
    const std::string& ubv_dir) {
  auto detector = load_nanodet();
  if (!detector) {
    std::cout << "  (skipped: NANODET_PARAM / NANODET_BIN not set)\n";
    return;
  }
  // security_cam_vehicle.jpg holds a car; snapshot_108.jpg holds nothing
  // NanoDet-M reports.
  SnapshotSyntheticEmulator car_cam("192.168.1.240", {},
      load_file(source_dir() + "testdata/security_cam_vehicle.jpg"));
  SnapshotSyntheticEmulator empty_cam("192.168.1.241", {},
      load_file(source_dir() + "testdata/snapshot_108.jpg"));
  car_cam.start();
  empty_cam.start();

  // Runs one motion event per camera; returns camera -> smartDetectTypes.
  auto run = [&](const char* default_type) {
    auto backend = std::make_unique<MockBackend>();
    MockBackend* bptr = backend.get();
    auto rec_or =
        onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
    CHECK(rec_or.ok(), "motion_nanodet: CreateWithBackend failed");
    onvif::DetectionRecorder& recorder = **rec_or;
    recorder.set_ubv_dir(ubv_dir);
    recorder.set_coalesce_window(0);
    recorder.set_detector(detector.get());
    recorder.set_default_object_type(default_type);
    for (SnapshotSyntheticEmulator* emu : {&car_cam, &empty_cam}) {
      onvif::CameraConfig cfg;
      cfg.ip           = emu->local_address();
      cfg.user         = "admin";
      cfg.password     = "password";
      cfg.snapshot_url = emu->snapshot_url();
      recorder.set_snapshot(cfg);
    }
    recorder.on_event(make_cell_motion_event(car_cam.local_address()));
    recorder.on_event(make_cell_motion_event(empty_cam.local_address()));
    std::map<std::string, std::string> by_camera;
    for (const auto& e : bptr->events) by_camera[e.camera_ip] = e.sdt_json;
    return by_camera;
  };
  const std::string car = car_cam.local_address();
  const std::string empty = empty_cam.local_address();

  const auto motion = run("motion");
  CHECK(motion.count(car) == 1 && motion.at(car) == "[\"vehicle\"]",
        "motion_nanodet: motion NanoDet-M classifies must be recorded as "
        "vehicle");
  CHECK(motion.count(empty) == 0,
        "motion_nanodet: motion NanoDet-M cannot classify must not be "
        "recorded");

  const auto person = run("person");
  CHECK(person.count(car) == 1 && person.at(car) == "[\"vehicle\"]",
        "motion_nanodet: the person default still takes NanoDet-M's class");
  CHECK(person.count(empty) == 1 && person.at(empty) == "[\"person\"]",
        "motion_nanodet: the person default records unclassified motion "
        "as person");
}

// --ring_cameras: the Reolink doorbell press (Visitor) on a ring camera is
// recorded as a ring event with a thumbnail, not a person; a repeat press
// within the debounce window and the release are ignored.  On a camera that
// is not a ring camera the press stays a person detection.
static onvif::OnvifEvent make_visitor_event(const std::string& ip, bool state,
                                            const std::string& op = "Changed") {
  onvif::OnvifEvent e;
  e.camera_ip   = ip;
  e.topic       = "tns1:RuleEngine/MyRuleDetector/Visitor";
  e.event_time  = "2026-12-23T16:00:00Z";
  e.property_op = op;
  e.data["State"] = state ? "true" : "false";
  return e;
}

static void test_ring_cameras(const std::string& ubv_dir) {
  SnapshotSyntheticEmulator cam("192.168.1.251", {},
      load_file(source_dir() + "testdata/snapshot_108.jpg"));
  cam.start();
  const std::string ip = cam.local_address();

  auto run = [&](bool ring_camera, std::vector<onvif::OnvifEvent> evs,
                 MockBackend** out) {
    auto backend = std::make_unique<MockBackend>();
    *out = backend.get();
    auto rec_or =
        onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
    CHECK(rec_or.ok(), "ring: CreateWithBackend failed");
    auto rec = std::move(*rec_or);
    rec->set_ubv_dir(ubv_dir);
    rec->set_coalesce_window(0);
    // Keyed by bare host, as users write it; the event key carries a port.
    if (ring_camera)
      rec->set_ring_cameras({onvif::util::host_without_port(ip)});
    onvif::CameraConfig cfg;
    cfg.ip           = ip;
    cfg.user         = "admin";
    cfg.password     = "password";
    cfg.snapshot_url = cam.snapshot_url();
    rec->set_snapshot(cfg);
    for (const auto& e : evs) rec->on_event(e);
    return rec;
  };

  MockBackend* b = nullptr;
  auto r1 = run(true,
                {make_visitor_event(ip, false, "Initialized"),
                 make_visitor_event(ip, true), make_visitor_event(ip, false),
                 make_visitor_event(ip, true)},
                &b);
  CHECK(b->rings.size() == 1,
        "ring: expected one ring (initial state, release and repeat "
        "ignored), got " + std::to_string(b->rings.size()));
  CHECK(b->events.empty(), "ring: a press must not become a detection");
  CHECK(b->sdos.empty(), "ring: a press must not write a person object");
  if (!b->rings.empty()) {
    CHECK(b->rings[0].camera_ip == ip, "ring: wrong camera");
    CHECK(b->rings[0].end_ms - b->rings[0].start_ms == 25000,
          "ring: default span is 5 s before to 20 s after the press, got " +
              std::to_string(b->rings[0].end_ms - b->rings[0].start_ms));
    CHECK(b->thumbs.size() == 1 && b->thumbs[0].event_id == b->rings[0].id &&
              b->thumbs[0].id == b->rings[0].thumb_id,
          "ring: thumbnail written for the ring event");
  }

  MockBackend* b2 = nullptr;
  auto r2 = run(false, {make_visitor_event(ip, true),
                        make_visitor_event(ip, false)}, &b2);
  CHECK(b2->rings.empty(), "ring: not a ring camera, no ring");
  CHECK(b2->events.size() == 1 && b2->events[0].sdt_json == "[\"person\"]",
        "ring: not a ring camera, the press stays a person detection");
}

// The doorbell button does not mark a camera as doing its own detection,
// so its basic motion is still classified after a ring.
static void test_ring_keeps_motion(const std::string& ubv_dir) {
  SnapshotSyntheticEmulator cam("192.168.1.252", {},
      load_file(source_dir() + "testdata/snapshot_108.jpg"));
  cam.start();
  const std::string ip = cam.local_address();
  auto backend = std::make_unique<MockBackend>();
  MockBackend* b = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "ring_motion: CreateWithBackend failed");
  auto rec = std::move(*rec_or);
  rec->set_ubv_dir(ubv_dir);
  rec->set_coalesce_window(0);
  rec->set_ring_cameras({ip});
  onvif::CameraConfig cfg;
  cfg.ip = ip;
  cfg.snapshot_url = cam.snapshot_url();
  rec->set_snapshot(cfg);
  rec->on_event(make_visitor_event(ip, true));
  rec->on_event(make_cell_motion_event(ip));
  CHECK(b->rings.size() == 1, "ring_motion: expected the ring");
  CHECK(b->events.size() == 1,
        "ring_motion: motion after a ring must still be recorded, got " +
            std::to_string(b->events.size()) + " events");
}

// A field rule whose name carries no class is refined by NanoDet-M, as
// generic motion is; a class the camera sends is kept.  Under
// default_object_type=motion a field rule NanoDet-M cannot classify is
// still recorded, as person.
static void test_field_rule_nanodet(const std::string& ubv_dir) {
  auto detector = load_nanodet();
  if (!detector) {
    std::cout << "  (skipped: NANODET_PARAM / NANODET_BIN not set)\n";
    return;
  }
  // security_cam_vehicle.jpg holds a car; snapshot_108.jpg holds nothing
  // NanoDet-M reports.
  SnapshotSyntheticEmulator car_cam("192.168.1.242", {},
      load_file(source_dir() + "testdata/security_cam_vehicle.jpg"));
  SnapshotSyntheticEmulator empty_cam("192.168.1.243", {},
      load_file(source_dir() + "testdata/snapshot_108.jpg"));
  car_cam.start();
  empty_cam.start();

  // Runs one field-rule trip on @p emu; returns its smartDetectTypes, or
  // empty when nothing was recorded.
  auto run = [&](SnapshotSyntheticEmulator& emu, const char* default_type,
                 const char* class_types) {
    auto backend = std::make_unique<MockBackend>();
    MockBackend* bptr = backend.get();
    auto rec_or =
        onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
    CHECK(rec_or.ok(), "field_nanodet: CreateWithBackend failed");
    onvif::DetectionRecorder& recorder = **rec_or;
    recorder.set_ubv_dir(ubv_dir);
    recorder.set_coalesce_window(0);
    recorder.set_detector(detector.get());
    recorder.set_default_object_type(default_type);
    onvif::CameraConfig cfg;
    cfg.ip           = emu.local_address();
    cfg.user         = "admin";
    cfg.password     = "password";
    cfg.snapshot_url = emu.snapshot_url();
    recorder.set_snapshot(cfg);

    onvif::OnvifEvent ev;
    ev.camera_ip   = emu.local_address();
    ev.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
    ev.event_time  = "2026-03-24T14:03:00Z";
    ev.property_op = "Changed";
    ev.source["Rule"]   = "MyFieldDetector1";
    ev.data["IsInside"] = "true";
    if (*class_types) ev.data["ClassTypes"] = class_types;
    recorder.on_event(ev);
    return bptr->events.empty() ? std::string() : bptr->events[0].sdt_json;
  };

  CHECK(run(car_cam, "person", "") == "[\"vehicle\"]",
        "field_nanodet: a field rule with no class must take NanoDet-M's "
        "class");
  CHECK(run(car_cam, "person", "Human") == "[\"person\"]",
        "field_nanodet: the camera's ClassTypes must win over NanoDet-M");
  CHECK(run(empty_cam, "person", "") == "[\"person\"]",
        "field_nanodet: a field rule NanoDet-M cannot classify is recorded "
        "as person");
  CHECK(run(empty_cam, "motion", "") == "[\"person\"]",
        "field_nanodet: default_object_type=motion must not drop a field "
        "rule");
}

static void test_coalesce_window() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_coalesce_window: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(3600);  // 1-hour window → always coalesces in tests

  auto make_ev = [](bool started) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = "192.168.1.200";
    ev.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
    ev.event_time  = "2026-03-31T10:00:00Z";
    ev.property_op = "Changed";
    ev.source["Rule"]      = "Human";
    ev.data["IsInside"]    = started ? "true" : "false";
    return ev;
  };

  // First detection: start then end.
  recorder.on_event(make_ev(true));
  CHECK(bptr->events.size() == 1,
        "coalesce: expected 1 event after first start, got "
        + std::to_string(bptr->events.size()));
  recorder.on_event(make_ev(false));
  CHECK(bptr->events[0].ended,
        "coalesce: event should be ended after first end");

  // Second detection immediately after: must coalesce into the first event row.
  recorder.on_event(make_ev(true));
  CHECK(bptr->events.size() == 1,
        "coalesce: expected still 1 event after second start (coalesced), got "
        + std::to_string(bptr->events.size()));

  recorder.on_event(make_ev(false));
  CHECK(bptr->events.size() == 1,
        "coalesce: still 1 event after coalesced end, got "
        + std::to_string(bptr->events.size()));
  CHECK(bptr->events[0].ended,
        "coalesce: event should still be ended after coalesced end");
}

// ============================================================
// camera_coalesce_window_override: per-camera coalesce window from
// --camera_coalesce_window_sec wins over the global setting (#29).
//
// Two cameras emit start/end events with a 100 ms simulated gap.  The
// global coalesce_window is 0 (off) so the second event would normally
// create a new row, but cameraA has a per-camera override that should
// merge it.  cameraB has no override and falls through to the global
// (no coalesce) behaviour.
// ============================================================
static void test_camera_coalesce_window_override() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false,
          std::string("camera_coalesce_window_override: ")
              + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(0);                       // global: off
  recorder.set_camera_coalesce_window("192.168.1.A", 3600);  // 1 h for A
  // B has no per-camera override -> falls back to the global 0 (no coalesce)

  auto make_ev = [](const std::string& ip, bool started) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = ip;
    ev.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
    ev.event_time  = "2026-03-31T10:00:00Z";
    ev.property_op = "Changed";
    ev.source["Rule"]   = "Human";
    ev.data["IsInside"] = started ? "true" : "false";
    return ev;
  };

  // cameraA: should coalesce
  recorder.on_event(make_ev("192.168.1.A", true));
  recorder.on_event(make_ev("192.168.1.A", false));
  recorder.on_event(make_ev("192.168.1.A", true));
  size_t evs_a = 0;
  for (const auto& e : bptr->events) if (e.camera_ip == "192.168.1.A") ++evs_a;
  CHECK(evs_a == 1,
        "camera_coalesce_window_override: cameraA should have 1 event "
        "(coalesced via per-camera window), got "
        + std::to_string(evs_a));

  // cameraB: should NOT coalesce (no override, global is off)
  recorder.on_event(make_ev("192.168.1.B", true));
  recorder.on_event(make_ev("192.168.1.B", false));
  recorder.on_event(make_ev("192.168.1.B", true));
  size_t evs_b = 0;
  for (const auto& e : bptr->events) if (e.camera_ip == "192.168.1.B") ++evs_b;
  CHECK(evs_b == 2,
        "camera_coalesce_window_override: cameraB should have 2 events "
        "(no per-camera override, global coalesce off), got "
        + std::to_string(evs_b));
}

// ============================================================
// coalesce_history: pre-existing events in the DB merged on startup.
//
// Pre-loads 3 ended events for the same camera+type with sub-window gaps,
// then calls coalesce_history() and verifies 2 are merged away into 1.
// ============================================================
static void test_coalesce_history() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_coalesce_history: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_coalesce_window(3600);  // 1-hour window; all gaps in this test are <10s

  // Three events, each 10 s long, 5 s apart — all within a 1-h window.
  //   A: [100, 110)   B: [115, 125)   C: [130, 140)
  // All gaps (5 s) are well within 3600 s → should merge to one event [100, 140).
  const uint64_t T = 100000ULL;   // base time in ms
  bptr->events.push_back({"hist-A", "192.168.1.200", "[\"person\"]",
                           "", T,        true, T + 10000});
  bptr->events.push_back({"hist-B", "192.168.1.200", "[\"person\"]",
                           "", T + 15000, true, T + 25000});
  bptr->events.push_back({"hist-C", "192.168.1.200", "[\"person\"]",
                           "", T + 30000, true, T + 40000});

  const int merged = recorder.coalesce_history(30);
  CHECK(merged == 2,
        "coalesce_history: expected 2 merged, got " + std::to_string(merged));
  CHECK(bptr->events.size() == 1,
        "coalesce_history: expected 1 event remaining, got "
        + std::to_string(bptr->events.size()));
  if (!bptr->events.empty()) {
    CHECK(bptr->events[0].id.find("hist-A") != std::string::npos,
          "coalesce_history: surviving event should be hist-A");
    const uint64_t expected_end = T + 40000;
    CHECK(bptr->events[0].end_ms == expected_end,
          "coalesce_history: surviving event end should be T+40000, got "
          + std::to_string(bptr->events[0].end_ms));
  }

  // A second camera should be unaffected.
  bptr->events.push_back({"other-X", "192.168.1.201", "[\"person\"]",
                           "", T, true, T + 10000});
  const int merged2 = recorder.coalesce_history(30);
  CHECK(merged2 == 0,
        "coalesce_history: second run (no pairs within window) should merge 0, got "
        + std::to_string(merged2));
}

// ============================================================
// Rate limiting: camera is capped at N events/hour; excess dropped.
// ============================================================
static void test_rate_limit() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_rate_limit: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;
  recorder.set_max_events_per_hour(2);
  recorder.set_coalesce_window(0);  // disable coalescing so each start is independent

  auto make_ev = [](bool started) {
    onvif::OnvifEvent ev;
    ev.camera_ip   = "192.168.1.200";
    ev.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
    ev.event_time  = "2026-03-31T10:00:00Z";
    ev.property_op = "Changed";
    ev.source["Rule"]   = "Human";
    ev.data["IsInside"] = started ? "true" : "false";
    return ev;
  };

  // Send 4 start+end pairs; only the first 2 should produce event rows.
  for (int i = 0; i < 4; ++i) {
    recorder.on_event(make_ev(true));
    recorder.on_event(make_ev(false));
  }

  CHECK(bptr->events.size() == 2,
        "rate_limit: expected 2 events (limit=2/h), got "
        + std::to_string(bptr->events.size()));
}

// ============================================================
// Purge-orphaned-rows: sweep dependent tables after coalesce/rollback.
//
// Pre-populates a MockBackend with:
//   - 2 valid events (E1, E2) and matching thumb/sdo/sdr/detLabel rows
//   - 1 orphaned row in each dependent table referencing a non-existent event
// Calls purge_orphaned_rows() and verifies exactly 4 rows were removed
// (one per table) and that the valid rows survive.
// ============================================================
static void test_purge_orphaned_rows() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_purge_orphaned_rows: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;

  // Two valid events.
  const uint64_t T = 100000ULL;
  bptr->events.push_back({"E1", "192.168.1.200", "[\"person\"]", "",
                           T, true, T + 10000});
  bptr->events.push_back({"E2", "192.168.1.200", "[\"person\"]", "",
                           T + 20000, true, T + 30000});

  // Valid dependent rows.
  bptr->sdos.push_back({"sdo-1", "E1", "192.168.1.200", "person"});
  bptr->thumbs.push_back({"thumb-1", "E1", "192.168.1.200"});
  bptr->sdrs.push_back({"sdr-1", "192.168.1.200", "person", "", T + 5000});
  bptr->det_labels.push_back({"E1", "", {1}});

  // Orphaned dependent rows (parent event does not exist).
  bptr->sdos.push_back({"sdo-orphan", "GONE", "192.168.1.200", "person"});
  bptr->thumbs.push_back({"thumb-orphan", "GONE", "192.168.1.200"});
  // Orphaned sdr: timestamp outside any event window for this camera.
  bptr->sdrs.push_back({"sdr-orphan", "192.168.1.200", "person", "", T + 50000});
  bptr->det_labels.push_back({"GONE", "", {1}});

  const int deleted = recorder.purge_orphaned_rows();
  CHECK(deleted == 4,
        "purge_orphaned_rows: expected 4 deleted, got "
        + std::to_string(deleted));
  CHECK(bptr->sdos.size()       == 1, "sdos should have 1 row after purge");
  CHECK(bptr->thumbs.size()     == 1, "thumbs should have 1 row after purge");
  CHECK(bptr->sdrs.size()       == 1, "sdrs should have 1 row after purge");
  CHECK(bptr->det_labels.size() == 1,
        "det_labels should have 1 row after purge");

  // Second call with no orphans left is a no-op.
  const int deleted2 = recorder.purge_orphaned_rows();
  CHECK(deleted2 == 0,
        "purge_orphaned_rows: second run should delete 0, got "
        + std::to_string(deleted2));
}

// ============================================================
// Purge stale open events: events with end IS NULL older than N ms.
//
// Pre-populates two open events (one with start_ms far in the past, one
// recent) plus one already-ended event.  Calls purge_stale_open_events()
// with a 5-second threshold and verifies only the stale one is deleted,
// along with its dependent thumb/sdo rows.
// ============================================================
static void test_purge_stale_open_events() {
  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("test_purge_stale_open_events: CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;

  const uint64_t now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());

  // Stale open event: start 1 hour ago, never ended.
  bptr->events.push_back({"STALE", "192.168.1.200", "[\"person\"]", "",
                           now - 3600000ULL, /*ended=*/false, 0});
  // Recent open event: start 1 s ago, never ended — should survive.
  bptr->events.push_back({"FRESH", "192.168.1.200", "[\"person\"]", "",
                           now - 1000ULL, /*ended=*/false, 0});
  // Properly-ended event — should survive regardless of age.
  bptr->events.push_back({"DONE", "192.168.1.200", "[\"person\"]", "",
                           now - 7200000ULL, /*ended=*/true,
                           now - 7100000ULL});

  // Dependents attached to STALE: must be purged alongside it.
  bptr->thumbs.push_back({"thumb-stale", "STALE", "192.168.1.200"});
  bptr->sdos.push_back({"sdo-stale", "STALE", "192.168.1.200", "person"});
  bptr->det_labels.push_back({"STALE", "", {1}});
  // Dependent on FRESH: must survive.
  bptr->thumbs.push_back({"thumb-fresh", "FRESH", "192.168.1.200"});

  const int deleted = recorder.purge_stale_open_events(5000);  // 5 s threshold
  CHECK(deleted == 1,
        "purge_stale_open_events: expected 1 deleted, got "
        + std::to_string(deleted));
  CHECK(bptr->events.size() == 2,
        "purge_stale_open_events: 2 events should remain, got "
        + std::to_string(bptr->events.size()));
  // Verify the surviving events are FRESH and DONE.
  bool has_fresh = false, has_done = false, has_stale = false;
  for (const auto& e : bptr->events) {
    if (e.id == "FRESH") has_fresh = true;
    if (e.id == "DONE")  has_done  = true;
    if (e.id == "STALE") has_stale = true;
  }
  CHECK(has_fresh && has_done && !has_stale,
        "purge_stale_open_events: FRESH and DONE should survive, STALE should be gone");

  // STALE's dependents are gone; FRESH's survives.
  CHECK(bptr->thumbs.size() == 1,
        "purge_stale_open_events: 1 thumbnail should remain, got "
        + std::to_string(bptr->thumbs.size()));
  CHECK(bptr->thumbs.empty() || bptr->thumbs[0].event_id == "FRESH",
        "purge_stale_open_events: surviving thumbnail should reference FRESH");
  CHECK(bptr->sdos.empty(),
        "purge_stale_open_events: sdo-stale should be purged");
  CHECK(bptr->det_labels.empty(),
        "purge_stale_open_events: det_label for STALE should be purged");
}

// ============================================================
// MSR burst-window coalescing under slow MSR / slow DB
//
// Drives 3 STARTED+ENDED detections for one camera through a real
// SnapshotSyntheticEmulator + OnvifListener.  An MSR perform-fn stub
// sleeps 80 ms per call so a "fast" pile-up of detections cannot
// happen without coalescing.  With msr_burst_window_ms=5000 the
// expected outcome is exactly 1 actual StoreSnapshots call followed
// by 2 burst-reuses — same id stamped onto every detection without
// MSR being touched again.
// ============================================================
#include "msr_client.hpp"

namespace burst_test {
static std::atomic<int> calls_seen{0};
static std::string slow_perform(const std::string& /*mac*/,
                                const std::string& /*jpeg*/) {
  calls_seen.fetch_add(1);
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  return "BURST-IDOK";
}
}  // namespace burst_test

// SlowMockBackend wraps every mutating insert with a configurable
// sleep so the test can also confirm the queue holds while DB writes
// are in flight.  Default sleep = 0 (behaves identically to MockBackend).
struct SlowMockBackend : MockBackend {
  std::atomic<int> insert_sleep_ms{0};

  void insert_event(const std::string& id, uint64_t ts_ms,
                    const std::string& camera_ip,
                    const std::string& sdt_json,
                    const std::string& thumb_id,
                    const std::string& now_str,
                    const std::string& metadata,
                    const std::string& thumb_fullfov_id) override {
    int s = insert_sleep_ms.load();
    if (s > 0) std::this_thread::sleep_for(std::chrono::milliseconds(s));
    MockBackend::insert_event(id, ts_ms, camera_ip, sdt_json,
                              thumb_id, now_str, metadata, thumb_fullfov_id);
  }

  void write_thumbnail(const std::string& thumb_id,
                       const std::string& event_id,
                       const std::string& camera_ip,
                       uint64_t           ts_ms,
                       const std::string& now_str,
                       const std::vector<unsigned char>& jpeg) override {
    int s = insert_sleep_ms.load();
    if (s > 0) std::this_thread::sleep_for(std::chrono::milliseconds(s));
    MockBackend::write_thumbnail(thumb_id, event_id, camera_ip,
                                 ts_ms, now_str, jpeg);
  }
};

static void test_msr_burst_coalesces_under_slow_msr_and_db() {
  auto backend = std::make_unique<SlowMockBackend>();
  SlowMockBackend* bptr = backend.get();
  bptr->insert_sleep_ms.store(20);  // make DB slow too

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;

  // MSR client with slow perform-fn so each call takes 80 ms.  Without
  // burst-window coalescing this would be 3 × 80 ms = 240 ms of MSR work
  // on the camera thread (one call per STARTED detection).
  onvif::MsrClient msr("http://127.0.0.1:65535");  // url non-empty; perform-fn replaces curl
  burst_test::calls_seen.store(0);
  msr.set_perform_fn_for_testing(&burst_test::slow_perform);
  msr.set_serialize(true);  // single-flight matches production setup

  recorder.set_msr_client(&msr);
  recorder.set_msr_drop_on_failure(true);
  recorder.set_msr_burst_window_ms(5000);

  // Three STARTED+ENDED Human detections from one camera, ~5s apart so
  // the DB-level coalesce window groups them, and well within the 5 s
  // burst window so MSR-level coalesce reuses the id.
  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.205",
    {make_field_detector_response("Human", true,  "2026-03-22T10:00:00Z"),
     make_field_detector_response("Human", false, "2026-03-22T10:00:01Z"),
     make_field_detector_response("Human", true,  "2026-03-22T10:00:02Z"),
     make_field_detector_response("Human", false, "2026-03-22T10:00:03Z"),
     make_field_detector_response("Human", true,  "2026-03-22T10:00:04Z"),
     make_field_detector_response("Human", false, "2026-03-22T10:00:05Z")},
    jpeg);
  emu.start();

  // Register a MAC so MSR is actually called (the StoreSnapshot path
  // skips when cam_mac is empty).
  onvif::CameraConfig cfg;
  cfg.ip                 = emu.local_address();
  cfg.user               = "admin";
  cfg.password           = "password";
  cfg.snapshot_url       = emu.snapshot_url();
  cfg.mac                = "AABBCCDDEE05";
  cfg.retry_interval_sec = 1;
  recorder.set_snapshot(cfg);

  bool ok = run_single_camera(emu, recorder, /*needed=*/6);
  CHECK(ok, "burst_window: timed out waiting for events");

  // Burst-coalesce assertion: only the FIRST STARTED detection touches
  // MSR; the 2nd and 3rd reuse the cached id.  Total MSR perform calls
  // must be 1 even though 3 STARTED events fired and DB writes were
  // intentionally slow.
  const int actual_msr_calls = burst_test::calls_seen.load();
  CHECK(actual_msr_calls == 1,
        "burst_window: expected 1 actual MSR call, got "
        + std::to_string(actual_msr_calls));

  const uint64_t reuses = recorder.msr_burst_reuses_for_testing();
  CHECK(reuses == 2,
        "burst_window: expected 2 burst-reuses, got "
        + std::to_string(reuses));

  // Each event still produced its own SDO row — coalescing happens at
  // the MSR layer, not at the DB-row layer.  3 STARTED detections
  // ⇒ at least 3 person SDOs.
  int person_sdo = 0;
  for (auto& s : bptr->sdos) if (s.obj_type == "person") ++person_sdo;
  CHECK(person_sdo >= 3,
        "burst_window: expected >=3 person SDO rows, got "
        + std::to_string(person_sdo));

  // All thumbnail references should point at the cached MSR id — no
  // local thumbnails table inserts because msr_drop_on_failure=true and
  // MSR succeeded every time.
  CHECK(bptr->thumbs.empty(),
        "burst_window: no DB thumbnails should be written when MSR "
        "stored every snapshot, got "
        + std::to_string(bptr->thumbs.size()));
  for (auto& e : bptr->events) {
    CHECK(e.thumb_id == "BURST-IDOK",
          "burst_window: event row " + e.id +
          " should reference cached MSR id, got " + e.thumb_id);
  }
}

// Companion test: with burst-window disabled (=0, the legacy default),
// every STARTED detection makes its own MSR call.  Same scenario as
// above but with the flag off — proves the previous behaviour is
// preserved when the new feature is opted out.
static void test_msr_burst_disabled_falls_back_to_per_event() {
  auto backend = std::make_unique<SlowMockBackend>();

  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  if (!rec_or.ok()) {
    CHECK(false, std::string("CreateWithBackend failed: ")
                 + std::string(rec_or.status().message()));
    return;
  }
  onvif::DetectionRecorder& recorder = **rec_or;

  onvif::MsrClient msr("http://127.0.0.1:65535");
  burst_test::calls_seen.store(0);
  msr.set_perform_fn_for_testing(&burst_test::slow_perform);
  // serialize off so the legacy concurrent path is used.
  msr.set_serialize(false);

  recorder.set_msr_client(&msr);
  recorder.set_msr_drop_on_failure(true);
  recorder.set_msr_burst_window_ms(0);  // disabled → legacy behaviour

  auto jpeg = load_file(source_dir() + "testdata/snapshot_108.jpg");
  SnapshotSyntheticEmulator emu("192.168.1.206",
    {make_field_detector_response("Human", true,  "2026-03-22T10:00:00Z"),
     make_field_detector_response("Human", false, "2026-03-22T10:00:01Z"),
     make_field_detector_response("Human", true,  "2026-03-22T10:00:02Z"),
     make_field_detector_response("Human", false, "2026-03-22T10:00:03Z")},
    jpeg);
  emu.start();

  onvif::CameraConfig cfg;
  cfg.ip                 = emu.local_address();
  cfg.user               = "admin";
  cfg.password           = "password";
  cfg.snapshot_url       = emu.snapshot_url();
  cfg.mac                = "AABBCCDDEE06";
  cfg.retry_interval_sec = 1;
  recorder.set_snapshot(cfg);

  bool ok = run_single_camera(emu, recorder, /*needed=*/4);
  CHECK(ok, "burst_disabled: timed out");

  // 2 STARTED events with burst-window=0 ⇒ 2 MSR calls.
  const int calls = burst_test::calls_seen.load();
  CHECK(calls == 2,
        "burst_disabled: expected 2 MSR calls (legacy path), got "
        + std::to_string(calls));
  CHECK(recorder.msr_burst_reuses_for_testing() == 0,
        "burst_disabled: expected 0 burst-reuses");
}

// ============================================================
// main
// ============================================================
// ============================================================
// Protect version gating: legacy sparse path stays unchanged on <7.1.0,
// rich path fires on >=7.1.0.  The version is read from the
// protect_version atomic global, which we drive directly from the test.
// ============================================================
static void test_version_gate_legacy_path_unchanged() {
  // Simulate a controller running an older Protect (7.0.x).  Behaviour
  // MUST be byte-identical to today's sparse path: empty metadata at the
  // backend call site, no smartDetectObjectAreas row.
  onvif::protect_version::ResetForTesting();
  onvif::protect_version::SetCurrent({7, 0, 57});

  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "version_gate_legacy: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;

  onvif::OnvifEvent ev;
  ev.camera_ip   = "192.168.1.250";
  ev.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
  ev.event_time  = "2026-05-23T10:00:00Z";
  ev.property_op = "Changed";
  ev.source["Rule"]      = "Human";
  ev.data["IsInside"]    = "true";
  recorder.on_event(ev);

  CHECK(bptr->events.size() == 1, "version_gate_legacy: expected 1 event row");
  CHECK(bptr->last_event_metadata.empty(),
        "version_gate_legacy: metadata must be empty (PgBackend hardcodes sparse SQL)");
  CHECK(bptr->last_event_thumb_fullfov_id.empty(),
        "version_gate_legacy: thumbnailFullfovId must be empty");
  CHECK(bptr->sdas.empty(),
        "version_gate_legacy: smartDetectObjectAreas must NOT be inserted");

  onvif::protect_version::ResetForTesting();
}

static void test_version_gate_rich_path_on_7_1() {
  // Protect 7.1.47 controller -> rich-format writes.
  onvif::protect_version::ResetForTesting();
  onvif::protect_version::SetCurrent({7, 1, 47});

  auto backend = std::make_unique<MockBackend>();
  MockBackend* bptr = backend.get();
  auto rec_or = onvif::DetectionRecorder::CreateWithBackend(std::move(backend));
  CHECK(rec_or.ok(), "version_gate_rich: CreateWithBackend failed");
  onvif::DetectionRecorder& recorder = **rec_or;

  onvif::OnvifEvent ev;
  ev.camera_ip   = "192.168.1.251";
  ev.topic       = "tns1:RuleEngine/FieldDetector/ObjectsInside";
  ev.event_time  = "2026-05-23T10:00:00Z";
  ev.property_op = "Changed";
  ev.source["Rule"]      = "Human";
  ev.data["IsInside"]    = "true";
  recorder.on_event(ev);

  CHECK(bptr->events.size() == 1, "version_gate_rich: expected 1 event row");
  // Rich metadata payload includes the new shape.
  CHECK(!bptr->last_event_metadata.empty(),
        "version_gate_rich: metadata must be populated");
  CHECK(bptr->last_event_metadata.find("detectedAreas") != std::string::npos,
        "version_gate_rich: metadata must contain detectedAreas");
  CHECK(bptr->last_event_metadata.find("detectedThumbnails") != std::string::npos,
        "version_gate_rich: metadata must contain detectedThumbnails");
  CHECK(bptr->last_event_metadata.find("zonesStatus") != std::string::npos,
        "version_gate_rich: metadata must contain zonesStatus");
  CHECK(bptr->last_event_metadata.find("\"temperature\":21.0") != std::string::npos,
        "version_gate_rich: metadata must contain default weather");
  CHECK(!bptr->last_event_thumb_fullfov_id.empty(),
        "version_gate_rich: thumbnailFullfovId must be populated");
  CHECK(bptr->sdas.size() == 1,
        "version_gate_rich: smartDetectObjectAreas row must be inserted");
  CHECK(bptr->sdas[0].sdo_id == bptr->sdos[0].id,
        "version_gate_rich: SDA must FK to the inserted SDO");

  onvif::protect_version::ResetForTesting();
}

int main() {
  const std::string ubv_dir = "/tmp/test_dr_thumbs";

  onvif::global_init();

  // Each test gets its own UBV directory (see fresh_subdir).
  auto dir = [&] { return fresh_subdir(ubv_dir, "t"); };
  run_test("detection_e2e",             [&] { test_detection_e2e(dir()); });
  run_test("buffer_padding",            [&] { test_buffer_padding(dir()); });
  run_test("cell_motion_classification",
           [&] { test_cell_motion_classification(dir()); });
  run_test("motion_alarm_fallback",
           [&] { test_motion_alarm_fallback(dir()); });
  run_test("cell_motion_suppresses_alarm",
           [&] { test_cell_motion_suppresses_alarm(dir()); });
  run_test("ai_suppresses_cell_motion",
           [&] { test_ai_suppresses_cell_motion(dir()); });
  run_test("thumbnail_crop_dimensions",
           [&] { test_thumbnail_crop_dimensions(dir()); });
  run_test("snapshot_http_digest",
           [&] { test_snapshot_http_digest(dir()); });
  run_test("onvif_bbox_crop",
           [&] { test_onvif_bbox_crop(dir()); });
  run_test("thumbnail_hook_replaces",
           [&] { test_thumbnail_hook_replaces(dir()); });
  run_test("thumbnail_hook_fallback",
           [&] { test_thumbnail_hook_fallback(dir()); });
  run_test("thumbnail_hook_rejects_non_jpeg",
           [&] { test_thumbnail_hook_rejects_non_jpeg(dir()); });
  run_test("thumbnail_hook_timeout",
           [&] { test_thumbnail_hook_timeout(dir()); });
  run_test("alarm_notify_person",        [] { test_alarm_notify_person(); });
  run_test("alarm_type_filtering",       [] { test_alarm_type_filtering(); });
  run_test("alarm_no_alarms",            [] { test_alarm_no_alarms(); });
  run_test("alarm_uos_unreachable",      [] { test_alarm_uos_unreachable(); });
  run_test("alarm_integration_e2e",
           [&] { test_alarm_integration_e2e(dir()); });
  run_test("default_object_type_animal",
           [&] { test_default_object_type_animal(dir()); });
  run_test("default_object_type_vehicle",
           [&] { test_default_object_type_vehicle(dir()); });
  run_test("default_object_type_no_effect_on_ai",
           [&] { test_default_object_type_no_effect_on_ai(dir()); });
  run_test("camera_object_type_override",
           [&] { test_camera_object_type_override(dir()); });
  run_test("camera_object_types_multi",
           [&] { test_camera_object_types_multi(dir()); });
  run_test("disabled_object_types", [] { test_disabled_object_types(); });
  run_test("camera_setting_matches_bare_host",
           [&] { test_camera_setting_matches_bare_host(dir()); });
  run_test("snapshot_url_with_path", [] { test_snapshot_url_with_path(); });
  run_test("alarm_notify_animal",        [] { test_alarm_notify_animal(); });
  run_test("alt_port_camera",            [&] { test_alt_port_camera(dir()); });
  run_test("unhandled_topic_records_nothing",
           [] { test_unhandled_topic_records_nothing(); });
  run_test("empty_notification_is_silent",
           [] { test_empty_notification_is_silent(); });
  run_test("detection_labels_follow_label_cleanup",
           [] { test_detection_labels_follow_label_cleanup(); });
  run_test("pg_text_array", [] { test_pg_text_array(); });
  run_test("detection_labels_sql_db", [] { test_detection_labels_sql_db(); });
  run_test("update_event_plate_sql_db",
           [] { test_update_event_plate_sql_db(); });
  run_test("recorder_reconnect_after_outage",
           [] { test_recorder_reconnect_after_outage(); });
  run_test("drop_unclassified_motion",
           [&] { test_drop_unclassified_motion(dir()); });
  run_test("drop_unclassified_spares_line_crossing",
           [] { test_drop_unclassified_spares_line_crossing(); });
  run_test("drop_unclassified_without_snapshot",
           [] { test_drop_unclassified_without_snapshot(); });
  run_test("default_object_type_each_value",
           [] { test_default_object_type_each_value(); });
  run_test("license_plate_recording",
           [] { test_license_plate_recording(); });
  run_test("plate_country_confidence_normalisation",
           [] { test_plate_country_confidence_normalisation(); });
  run_test("default_object_type_motion",
           [] { test_default_object_type_motion(); });
  run_test("default_object_type_motion_nanodet",
           [&] { test_default_object_type_motion_nanodet(dir()); });
  run_test("field_rule_nanodet",
           [&] { test_field_rule_nanodet(dir()); });
  run_test("ring_cameras",
           [&] { test_ring_cameras(dir()); });
  run_test("ring_keeps_motion",
           [&] { test_ring_keeps_motion(dir()); });
  run_test("uos_notify_payload_and_retry",
           [] { test_uos_notify_payload_and_retry(); });
  run_test("momentary_does_not_close_stateful_event",
           [] { test_momentary_does_not_close_stateful_event(); });
  run_test("momentary_reopen_does_not_stick",
           [] { test_momentary_reopen_does_not_stick(); });
  run_test("class_types_mapping",
           [] { test_class_types_mapping(); });
  run_test("axis_object_analytics",
           [] { test_axis_object_analytics(); });
  run_test("axis_object_analytics_fixture",
           [] { test_axis_object_analytics_fixture(); });
  run_test("line_crossing_synthetic_duration",
           [] { test_line_crossing_synthetic_duration(); });
  run_test("reolink_face_and_animal_topics",
           [] { test_reolink_face_and_animal_topics(); });
  run_test("coalesce_window",            [] { test_coalesce_window(); });
  run_test("camera_coalesce_window_override",
           [] { test_camera_coalesce_window_override(); });
  run_test("coalesce_history",           [] { test_coalesce_history(); });
  run_test("rate_limit",                 [] { test_rate_limit(); });
  run_test("purge_orphaned_rows",        [] { test_purge_orphaned_rows(); });
  run_test("purge_stale_open_events",    [] { test_purge_stale_open_events(); });
  run_test("msr_burst_coalesces_under_slow_msr_and_db",
           [] { test_msr_burst_coalesces_under_slow_msr_and_db(); });
  run_test("msr_burst_disabled_falls_back_to_per_event",
           [] { test_msr_burst_disabled_falls_back_to_per_event(); });
  run_test("version_gate_legacy_path_unchanged",
           [] { test_version_gate_legacy_path_unchanged(); });
  run_test("version_gate_rich_path_on_7_1",
           [] { test_version_gate_rich_path_on_7_1(); });

  onvif::global_cleanup();

  std::cout << "================================================\n"
            << "Results: " << g_pass << " checks passed, "
            << g_fail    << " checks failed\n"
            << "================================================\n";

  return g_fail > 0 ? 1 : 0;
}
