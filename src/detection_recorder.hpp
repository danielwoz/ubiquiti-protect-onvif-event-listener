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

#pragma once

#include <libpq-fe.h>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/synchronization/mutex.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "object_detect.hpp"
#include "onvif_listener.hpp"

namespace onvif {

class ProtectUserIdProvider;  // fwd-decl; used via pointer only

class AlarmNotifier;  // forward declaration; full definition in alarm_notifier.hpp
class MsrClient;      // forward declaration; full definition in msr_client.hpp

/**
 * DetectionRecorder
 *
 * Translates raw ONVIF events into human/vehicle detections and persists them
 * to a PostgreSQL database using a schema that mirrors the UniFi Protect event
 * tables, making third-party camera data structurally identical to data
 * produced by native Ubiquiti cameras.
 *
 * Supported ONVIF event formats
 * ------------------------------
 * AI events (suppress basic motion from the same camera once seen):
 *   tns1:RuleEngine/FieldDetector/ObjectsInside  (Hikvision IVS)
 *     source["Rule"]   = "Human" | "Vehicle"
 *     data["IsInside"] = "true"  | "false"
 *
 *   tns1:UserAlarm/IVA/HumanShapeDetect  (Hikvision knockoff / Dahua)
 *     data["State"]    = "true"  | "false"   (always maps to "person")
 *
 *   tns1:VehicleAlarm/IVB/VehicleDetect  (Hikvision knockoff / Dahua)
 *     data["State"]    = "true"  | "false"   (always maps to "vehicle")
 *     data["PlateNumber"] = "XX-111-X"       (optional; records the plate)
 *     data["Country"]  = "NL"                (optional; kept with the plate)
 *     data["Confidence"] = "0.93" | "93%"    (optional; 0..100 or 0..1)
 *
 *   tns1:RuleEngine/MyRuleDetector/PeopleDetect  (Reolink)
 *     data["State"]    = "true"  | "false"   (maps to "person")
 *
 *   tns1:RuleEngine/MyRuleDetector/VehicleDetect  (Reolink)
 *     data["State"]    = "true"  | "false"   (maps to "vehicle")
 *
 * Basic motion events (suppressed when camera emits AI events):
 *   tns1:RuleEngine/CellMotionDetector/Motion  (Amcrest, Lorex, UNVR etc.)
 *     data["IsMotion"] = "true"  | "false"   (maps to "person")
 *
 * Fallback motion (suppressed when camera emits CellMotionDetector or AI):
 *   tns1:VideoSource/MotionAlarm
 *     data["State"]    = "true"  | "false"   (maps to "person")
 *
 * Detection type mapping
 * ----------------------
 *   ONVIF "human"   -> smartDetectTypes ["person"],  smartDetectObjects.type "person"
 *   ONVIF "vehicle" -> smartDetectTypes ["vehicle"], smartDetectObjects.type "vehicle"
 *
 *   A vehicle event carrying PlateNumber also reports "licensePlate": the
 *   event lists both classes, a second smartDetectObjects row is typed
 *   "licensePlate" with the text in attributes.matchedName, and the
 *   smartDetectRaws / smartDetectTracks payloads carry it in licensePlate.
 *
 *   Generic motion events (CellMotionDetector, VideoSource/MotionAlarm) use the
 *   configured default_object_type (default "person") unless NanoDet-M is
 *   enabled (--detect / --detect_override), in which case the COCO class
 *   returned by the detector overrides the type (person / vehicle / animal).
 *   Per-camera overrides (set_camera_object_type) take priority over NCNN.
 *   Valid object types: person, vehicle, animal, package.  default_object_type
 *   also takes "motion": generic motion that NanoDet-M cannot classify is
 *   then not recorded, and left to Protect's own motion events.
 *
 * Backend selection
 * -----------------
 *   conn is a libpq conninfo string
 *   (e.g. "host=localhost dbname=unifi user=protect")
 *
 * Database schema (mirrors UniFi Protect, tables must already exist)
 * -----------------------------------------------------------------------
 *
 *   events (
 *     id TEXT PK,                            -- UUID v4
 *     type TEXT,                             -- 'smartDetectZone'
 *     start INTEGER/BIGINT,                  -- ms since Unix epoch
 *     end INTEGER/BIGINT,                    -- ms since Unix epoch; NULL while active
 *     cameraId TEXT,                         -- camera IP address
 *     score INTEGER DEFAULT 0,
 *     smartDetectTypes TEXT DEFAULT '[]',    -- JSON array, e.g. '["person"]'
 *     metadata TEXT DEFAULT '{}',            -- JSON object
 *     locked INTEGER DEFAULT 0,
 *     thumbnailId TEXT,                      -- '<cameraIP>-<start_ms>'
 *     thumbnailFullfovId TEXT,
 *     packageThumbnailId TEXT,
 *     packageThumbnailFullfovId TEXT,
 *     deletedAt TEXT,
 *     deletionType TEXT,
 *     userId TEXT,
 *     partitionId TEXT,
 *     createdAt TEXT NOT NULL,               -- ISO-8601 UTC
 *     updatedAt TEXT NOT NULL                -- ISO-8601 UTC
 *   )
 *
 *   smartDetectObjects (
 *     id TEXT PK,                            -- UUID v4
 *     eventId TEXT NOT NULL,                 -- -> events.id
 *     thumbnailId TEXT,                      -- '<cameraIP>-<start_ms>'
 *     cameraId TEXT NOT NULL,                -- camera IP address
 *     type TEXT NOT NULL,                    -- 'person' or 'vehicle'
 *     attributes TEXT DEFAULT '{}',          -- JSON: {"confidence":0}
 *     smartDetectObjectGroupId TEXT,
 *     detectedAt INTEGER/BIGINT NOT NULL,    -- ms since Unix epoch
 *     metadata TEXT DEFAULT '{}',            -- JSON object
 *     createdAt TEXT NOT NULL,
 *     updatedAt TEXT NOT NULL
 *   )
 *
 * Thread safety
 * -------------
 * on_event() is fully thread-safe; the OnvifListener may call it from
 * multiple camera threads simultaneously.
 * set_snapshot() must be called before the listener starts.
 */
class DetectionRecorder {
 public:
  /// Factory: connects to PostgreSQL, verifies schema. Returns error on failure.
  static absl::StatusOr<std::unique_ptr<DetectionRecorder>> Create(
      const std::string& conn);

  ~DetectionRecorder();

  DetectionRecorder(const DetectionRecorder&)            = delete;
  DetectionRecorder& operator=(const DetectionRecorder&) = delete;
  DetectionRecorder(DetectionRecorder&&)                 = delete;
  DetectionRecorder& operator=(DetectionRecorder&&)      = delete;

  /// Register snapshot credentials for a camera. Must be called before run().
  void set_snapshot(const CameraConfig& cam);

  /// Set the directory where per-camera UBV thumbnail files are written.
  /// Each camera gets its own file: <dir>/<camera_ip>_thumbnails.ubv
  /// If not called, UBV files are not written (snapshots are still fetched
  /// for the thumbnailId reference if a snapshot URL is configured).
  /// Must be called before run().
  void set_ubv_dir(const std::string& dir);

  /// Set pre/post buffer padding applied to stored timestamps.
  /// start is stored as (detection_time - pre_sec*1000).
  /// end   is stored as (detection_end_time + post_sec*1000).
  /// Defaults: 2 s pre, 2 s post. Must be called before run().
  void set_buffer(uint32_t pre_sec, uint32_t post_sec);

  /// Merge consecutive detections from the same camera into one event if the
  /// new detection starts within @p sec seconds of the previous one ending.
  /// Coalescing re-uses the existing event row instead of creating a new one.
  /// Pass 0 to disable. Default: 30 s.
  void set_coalesce_window(uint32_t sec);

  /// Synthetic duration (seconds) for momentary ONVIF events -- topics
  /// that fire once with no matching "ended" notification, of which IVS
  /// line crossing (tns1:RuleEngine/LineDetector/Crossed) is the
  /// canonical case.  The recorded event spans
  ///   (start - pre_buffer) .. (start + this + post_buffer)
  /// and is closed immediately, so it never sits with end IS NULL for
  /// purge_stale_open_events to delete.  Default 4 seconds.
  void set_momentary_event_sec(uint32_t sec);

  /// Per-camera override for the coalesce window.  Useful for noisy cameras
  /// whose onboard tracker briefly loses sight and re-fires events as "new"
  /// tracks (issue #29) -- bump the window for that camera without affecting
  /// the others.  Pass @p sec = 0 to revert to the global window for the
  /// camera.  Thread-safe.
  void set_camera_coalesce_window(const std::string& camera_ip, uint32_t sec);

  /// Per-camera override for the snapshot URL path.  When set, the recorder
  /// fetches detection thumbnails from @c http://<camera_ip>@p path instead
  /// of the URL advertised by the camera's ONVIF service (which is wrong on
  /// some models -- common on Dahua, see issue #32).  Empty @p path removes
  /// any prior override.  Thread-safe.
  void set_camera_snapshot_url_path(const std::string& camera_ip,
                                    const std::string& path);

  /// Drop new detection events from a camera once it has produced more than
  /// @p n events in the last rolling hour.  Pass 0 for unlimited. Default: 10.
  void set_max_events_per_hour(uint32_t n);

  /// Process one ONVIF event. Ignores events that are not human/vehicle
  /// detections. Thread-safe.
  void on_event(const OnvifEvent& ev);

  /// Scan the last @p days of ended events in the database and merge
  /// consecutive detections from the same camera with the same type if the
  /// gap between them is within the configured coalesce window.
  /// Returns the number of event rows deleted (merged away).
  /// Intended to be called once at startup, before run(). No-op if
  /// coalesce_window_sec is 0.
  int coalesce_history(int days = 30);

  /// Delete orphaned rows from all dependent tables (smartDetectRaws,
  /// thumbnails, smartDetectObjects, detectionLabels) in a single startup
  /// sweep.  A row is orphaned when its parent event no longer exists.
  /// smartDetectRaws uses a timestamp-range match (no eventId column);
  /// the others match directly on eventId.  thumbnails and smartDetectObjects
  /// are additionally filtered to third-party cameras; detectionLabels has no
  /// cameraId column so all orphaned rows are removed.
  /// Returns the total number of rows deleted across all tables.
  int purge_orphaned_rows();

  /// Delete stuck-open events (end IS NULL) from third-party cameras whose
  /// start timestamp is older than @p older_than_ms milliseconds.  These are
  /// left behind when the service is restarted mid-detection or when a camera
  /// fires rapid "started" events without matching "ended" events.  Dependent
  /// rows (smartDetectRaws, thumbnails, smartDetectObjects, detectionLabels)
  /// are removed first.  Returns the number of event rows deleted.
  int purge_stale_open_events(uint64_t older_than_ms = 300000);

  /// Set the object detector used to locate subjects for thumbnail cropping.
  /// If not called (or set to nullptr), falls back to the smart-crop heuristic.
  /// The detector must outlive the DetectionRecorder.
  void set_detector(const object_detect::ObjectDetector* detector);

  /// Set the alarm notifier used to trigger UniFi Protect security alarms on
  /// detection events.  If not called (or set to nullptr), alarms are not
  /// notified.  The notifier must outlive the DetectionRecorder.
  /// Must be called before run().
  void set_alarm_notifier(AlarmNotifier* notifier);

  /// Set the object type reported for generic motion events (CellMotionDetector,
  /// VideoSource/MotionAlarm) where the camera does not specify a type.
  /// Valid values: "person" (default), "vehicle", "animal", "package" and
  /// "motion".  "motion" drops such an event unless NanoDet-M classifies
  /// it, exactly as set_drop_unclassified_motion(true) does, so Protect's
  /// own motion event is its only record; other events without a class
  /// (a line crossing, a field rule) are recorded with NanoDet-M's class,
  /// or as "person" when it finds none.  Case and
  /// surrounding spaces are ignored.  Unknown values are recorded as
  /// "person"; callers validate and warn first.
  void set_default_object_type(const std::string& type);

  /// Override the detection type for all events from a specific camera IP.
  /// The per-camera type takes precedence over the ONVIF-reported type and
  /// over the default_object_type.
  /// Valid values: "person", "vehicle", "animal", "package"; an empty type
  /// sets no override.  Case and surrounding spaces are ignored.
  void set_camera_object_type(const std::string& ip, const std::string& type);

  /// When override is true the detector is always run, ignoring any ONVIF
  /// bounding box provided by the camera. Has no effect if no detector is set.
  void set_detect_override(bool override);

  /// When true, a generic motion event (CellMotionDetector / MotionAlarm)
  /// that carries no ONVIF class, has no per-camera type override, and that
  /// NanoDet-M cannot classify is discarded rather than recorded as
  /// default_object_type.  On AI cameras that already emit proper
  /// Person/Vehicle/Pet events this removes a stream of phantom "person"
  /// detections triggered by wind, IR and reflections.  Real camera AI
  /// events and --camera_object_types overrides are unaffected, as are
  /// camera analytics rules (line crossing, field rules), even without a
  /// class.  default_object_type "motion"
  /// turns the same behaviour on.  Default false.
  void set_drop_unclassified_motion(bool drop);

  /// Cameras (ONVIF host[:port] or bare host, as the other per-camera
  /// settings) whose doorbell button -- Reolink's
  /// RuleEngine/MyRuleDetector/Visitor -- is recorded as a Protect ring
  /// event and handed to UniFi OS as a ring for Ring alarms, instead of a
  /// person detection.  Empty (default) = off.
  void set_ring_cameras(const std::vector<std::string>& camera_keys);

  /// Alarm notifier used for rings only.  Lets rings reach Protect's Ring
  /// alarms when detections are not sent (--trigger_automations=false).
  /// When unset, rings use the set_alarm_notifier() one, if any.
  void set_ring_alarm_notifier(AlarmNotifier* notifier);

  /// Ring event span: @p pre_ms before the press to @p post_ms after it.
  /// The end lies in the future when written, as Protect's own ring
  /// events end after the press.  Default 5 s / 20 s.
  void set_ring_event_span(uint32_t pre_ms, uint32_t post_ms);

  /// When enabled, thumbnail IDs use the MSR "{MAC}-{timestamp_ms}" format
  /// (length != 24) matching the native Protect convention, instead of the
  /// default 24-char hex format.  Both formats are always written to the DB
  /// thumbnails table and UBV files.  Must be called before run().
  void set_use_msr_thumbnail_ids(bool use_msr);

  /// Attach an MsrClient used to store third-party thumbnails via the MSR
  /// gRPC service (RecordingAPI.StoreSnapshots).  When set and the camera
  /// has a known MAC, the detection snapshot is forwarded to MSR, the
  /// returned native id replaces the local thumbnail id, and the
  /// DB `thumbnails` insert + UBV file write are skipped — the resulting
  /// thumbnail is indistinguishable from first-party Protect thumbnails.
  /// Must be called before run().  The client must outlive the recorder.
  void set_msr_client(MsrClient* msr);

  /// When true, an MSR StoreSnapshots failure causes the detection's
  /// thumbnail to be dropped entirely instead of falling back to a direct
  /// `thumbnails`-table INSERT.  Default false (preserves prior behaviour:
  /// fall back to DB write).  The fallback path is what compounds DB
  /// contention on a busy router — Protect's own writers are blocked on
  /// the same table — so production deployments should set this to true.
  void set_msr_drop_on_failure(bool drop);

  /// When @p ms > 0 and a successful MSR StoreSnapshots id was returned
  /// for this camera within the last @p ms milliseconds, reuse that id
  /// instead of calling MSR again.  This is the queue-coalescing
  /// behaviour: bursts of detections for the same camera collapse onto
  /// a single MSR snapshot, so MSR's worker pool isn't saturated by
  /// near-duplicate snapshots.  Each event still gets its own DB rows
  /// (event/SDO/raw/track/labels), but they reference the cached MSR
  /// thumbnail.  Set to 0 to disable (default 0 — legacy behaviour:
  /// every event makes its own MSR call).
  void set_msr_burst_window_ms(uint64_t ms);

  /// Configure the Protect API base URL + X-UserId provider used to
  /// fetch snapshots via Protect's own `/api/cameras/<id>/snapshot?ts=`
  /// endpoint for cameras opted-in via set_camera_snapshot_via_protect().
  /// A camera that has that opt-in but is missing either the base URL
  /// or the provider falls back to the direct-HTTP path.
  void set_protect_snapshot_source(
      const std::string& base_url,
      onvif::ProtectUserIdProvider* provider);

  /// Route snapshot fetches for @p camera_ip through Protect's API
  /// instead of the camera's HTTP snapshot endpoint.  Intended for
  /// cameras with strict concurrent-HTTP-session limits (many Amcrest /
  /// Dahua firmwares) where hitting the /snapshot URL while RTSP is
  /// streaming causes 5xx or timeout.  Protect internally sources these
  /// from MSR (or a live frame from the recording pipeline), so no
  /// additional HTTP session is opened against the camera.
  void set_camera_snapshot_via_protect(const std::string& camera_ip);

  /// Skip TLS certificate verification on snapshot fetches for
  /// @p camera_ip.  Intended for cameras that serve their snapshot
  /// endpoint over HTTPS with a self-signed certificate, where the
  /// fetch fails before sending a request.  Only the snapshot request
  /// is affected; ONVIF event traffic is unchanged.
  void set_camera_snapshot_insecure_tls(const std::string& camera_ip);

  /// Object types (person, vehicle, animal, package) that are never
  /// recorded.  A per-camera set replaces the global one for that camera;
  /// an empty per-camera set re-enables every type on it.
  void set_disabled_object_types(const std::set<std::string>& types);
  void set_camera_disabled_object_types(const std::string& ip,
                                        const std::set<std::string>& types);

  /// POST the full-frame snapshot of every detection that will be
  /// recorded (after --drop_unclassified_motion) to @p url and, if it
  /// answers 200 with a JPEG within @p timeout_ms, store that image as
  /// the event thumbnail instead of the built-in crop.  Lets an external
  /// service (e.g. a better person detector or an LLM) produce the
  /// Protect preview.  Empty @p url disables the hook.  Any failure,
  /// timeout or non-200 answer falls back to the normal thumbnail path.
  /// The camera's event thread waits for the hook, so the event row and
  /// any alarm are written that much later.  @p timeout_ms is clamped to
  /// [1 s, 30 s]; zero or negative selects the 5 s default.
  void set_thumbnail_hook(const std::string& url, int timeout_ms);

  /// Test observability — number of times MSR was actually contacted
  /// vs. how many events triggered an MSR-eligible path.  Reset by the
  /// hourly aggregate emitter.
  uint64_t msr_calls_for_testing() const;
  uint64_t msr_burst_reuses_for_testing() const;

  // Snapshot for the WedgeHealer.  Cheap; no locks.  ms_since_ok /
  // ms_since_fail are -1 when the corresponding event has never fired.
  struct MsrSnapshot {
    uint64_t total_ok      = 0;
    uint64_t total_fail    = 0;
    int64_t  ms_since_ok   = -1;
    int64_t  ms_since_fail = -1;
  };
  MsrSnapshot msr_snapshot() const;

  // Defined in detection_recorder.cpp -- public so concrete backends in the
  // .cpp translation unit can inherit from it without friendship.
  struct IDbBackend {
    virtual ~IDbBackend() = default;

    virtual absl::Status create_schema() = 0;

    /// Register a camera's identifiers before the listener starts.
    /// Stores ip->id and ip->mac for later lookups.
    virtual void register_camera(const std::string& ip,
                                 const std::string& id,
                                 const std::string& mac) = 0;

    /// Enable MSR-format thumbnail IDs ("{MAC}-{ts_ms}", length != 24).
    virtual void set_use_msr_thumbnail_ids(bool /*use_msr*/) {}

    /// Compute the thumbnailId string for an event.
    virtual std::string make_thumbnail_id(const std::string& camera_ip,
                                          uint64_t           ts_ms) = 0;

    /// True when the backend needs a snapshot fetched on detection.
    virtual bool needs_snapshot() const = 0;

    /// Insert one row into events.  The trailing two params let callers
    /// supply a richer-than-default events.metadata JSON (used on Protect 7.1+
    /// where the UI consumes detectedAreas / detectedThumbnails / zonesStatus /
    /// weather) and a thumbnailFullfovId.  Both default to empty for the
    /// legacy path: empty metadata -> hardcoded {"source":"onvif-recorder"};
    /// empty thumb_fullfov_id -> NULL column.
    virtual void insert_event(const std::string& id,
                              uint64_t           ts_ms,
                              const std::string& camera_ip,
                              const std::string& sdt_json,
                              const std::string& thumb_id,
                              const std::string& now_str,
                              const std::string& metadata = "",
                              const std::string& thumb_fullfov_id = "") = 0;

    /// Insert a doorbell ring row into events (type 'ring', no smart
    /// detect types), as Protect writes for its own doorbells.  Default impl is a no-op.
    virtual void insert_ring_event(const std::string& /*id*/,
                                   uint64_t           /*start_ms*/,
                                   uint64_t           /*end_ms*/,
                                   const std::string& /*camera_ip*/,
                                   const std::string& /*thumb_id*/,
                                   const std::string& /*now_str*/) {}

    /// Insert one row into smartDetectObjectAreas.  Only called on Protect
    /// 7.1+ where the UI uses this table for the bbox overlay.  Default impl
    /// is a no-op for mocks / older-Protect backends.
    virtual void insert_smart_detect_object_area(
        const std::string& /*id*/,
        const std::string& /*sdo_id*/,
        int /*bbox_x1*/, int /*bbox_y1*/, int /*bbox_x2*/, int /*bbox_y2*/,
        uint64_t /*detected_at_ms*/,
        uint64_t /*last_seen_ms*/,
        const std::string& /*now_str*/) {}

    virtual void insert_sdo(const std::string& id,
                            const std::string& event_id,
                            const std::string& thumb_id,
                            const std::string& camera_ip,
                            const std::string& obj_type,
                            const std::string& attributes,
                            uint64_t           ts_ms,
                            const std::string& now_str) = 0;

    virtual void update_event_end(const std::string& event_id,
                                  uint64_t           end_ms,
                                  const std::string& now_str) = 0;

    /// Add the licensePlate class to an event row that already exists,
    /// for a plate that arrived on a detection coalesced into it.  Appends
    /// the class to smartDetectTypes, merges the plate object's
    /// detectedAreas / detectedThumbnails entries from @p metadata (empty
    /// = legacy path, metadata untouched) and adds the event-level
    /// smartDetectType:licensePlate label.  Returns true when the event
    /// gained the class, false when it already had it.
    virtual bool add_event_plate(const std::string& /*event_id*/,
                                 const std::string& /*metadata*/,
                                 const std::string& /*now_str*/) {
      return false;
    }

    /// Store a JPEG thumbnail: INSERT INTO thumbnails.
    virtual void write_thumbnail(const std::string&              thumb_id,
                                 const std::string&              event_id,
                                 const std::string&              camera_ip,
                                 uint64_t                        ts_ms,
                                 const std::string&              now_str,
                                 const std::vector<unsigned char>& jpeg) = 0;

    /// Insert one row into smartDetectRaws with a minimal payload JSON.
    /// @p plate is the licence-plate text when the event carried one;
    /// empty keeps the payload's licensePlate field null.
    virtual void insert_smart_detect_raw(const std::string& /*id*/,
                                         const std::string& /*camera_ip*/,
                                         uint64_t           /*ts_ms*/,
                                         const std::string& /*obj_type*/,
                                         const std::string& /*plate*/,
                                         const std::string& /*now_str*/) {}

    /// Insert one row into smartDetectTracks with a payload JSON
    /// describing the detection.  Native first-party events always
    /// have a row here; without it the iOS app's Find Anything filter
    /// skips the event.
    virtual void insert_smart_detect_track(const std::string& /*id*/,
                                            const std::string& /*event_id*/,
                                            const std::string& /*camera_ip*/,
                                            uint64_t           /*start_ms*/,
                                            uint64_t           /*end_ms*/,
                                            const std::string& /*obj_type*/,
                                            const std::string& /*plate*/,
                                            int                /*confidence*/,
                                            const std::string& /*now_str*/) {}

    /// Insert the `detectionLabels` rows for one detection: the event-level
    /// row (objectId NULL) when @p event_level is set, and the object-level
    /// row for @p object_id.  Both carry the lids of @p label_names, looked
    /// up -- and created when missing -- in the same statement rather than
    /// cached: Protect's hourly cleanupLabels deletes every label that no
    /// event-level row refers to, so a remembered lid can point at a
    /// deleted label.  The event-level row is what Protect's find-anything
    /// / detection-search endpoint joins on, and its camera:<id> label is
    /// what lists a third-party camera in Find Anything's camera filter.
    virtual void insert_detection_labels(
        const std::string&              /*event_id*/,
        const std::string&              /*object_id*/,
        bool                            /*event_level*/,
        const std::vector<std::string>& /*label_names*/,
        const std::string&              /*now_str*/) {}

    /// One row returned by query_recent_events().
    struct EventSummary {
      std::string id;
      std::string camera_id;
      std::string sdt_json;   // smartDetectTypes text, e.g. '["person"]'
      uint64_t    start_ms{0};
      uint64_t    end_ms{0};
    };

    /// Fetch ended (non-NULL end) smartDetectZone events from the last @p days,
    /// sorted by (camera_id, sdt_json, start_ms). Used by coalesce_history().
    virtual std::vector<EventSummary> query_recent_events(int /*days*/) {
      return {};
    }

    /// Extend the surviving event's end to new_end_ms, then delete the merged
    /// event (from_id) and its dependent rows (smartDetectObjects, thumbnails,
    /// detectionLabels, smartDetectRaws).
    virtual void coalesce_events(const std::string& /*into_id*/,
                                  uint64_t           /*new_end_ms*/,
                                  const std::string& /*from_id*/,
                                  const std::string& /*now_str*/) {}

    /// Delete smartDetectRaws rows for third-party cameras whose timestamp
    /// does not fall within any existing smartDetectZone event for that camera.
    /// Returns the number of rows deleted.
    virtual int purge_orphaned_smart_detect_raws() { return 0; }

    /// Delete thumbnails rows for third-party cameras whose eventId no longer
    /// references an existing event. Returns the number of rows deleted.
    virtual int purge_orphaned_thumbnails() { return 0; }

    /// Delete smartDetectObjects rows for third-party cameras whose eventId no
    /// longer references an existing event. Returns the number of rows deleted.
    virtual int purge_orphaned_smart_detect_objects() { return 0; }

    /// Delete detectionLabels rows whose eventId no longer references an
    /// existing event. Returns the number of rows deleted.
    virtual int purge_orphaned_detection_labels() { return 0; }

    /// Delete all orphaned rows across smartDetectRaws, thumbnails,
    /// smartDetectObjects, and detectionLabels in a single transaction.
    /// Returns the total number of rows deleted.
    virtual int purge_all_orphaned_rows() { return 0; }

    /// Delete stuck-open events (end IS NULL) for third-party cameras whose
    /// start is older than older_than_ms, plus their dependent rows.
    /// All deletes run in a single transaction.
    /// Returns the number of event rows deleted.
    virtual int purge_stale_open_events(uint64_t /*older_than_ms*/) { return 0; }
  };

  /// Factory for testing: injects a custom backend (skips PostgreSQL connect).
  static absl::StatusOr<std::unique_ptr<DetectionRecorder>> CreateWithBackend(
      std::unique_ptr<IDbBackend> backend);

 private:
  DetectionRecorder();

  struct SnapshotInfo {
    std::string url;
    std::string user;
    std::string password;
  };

  std::unique_ptr<IDbBackend> db_;
  absl::Mutex mu_;

  uint64_t pre_buffer_ms_{2000};   // subtracted from event start timestamp
  uint64_t post_buffer_ms_{2000};  // added to event end timestamp
  // Synthetic duration given to momentary ONVIF events (line crossing),
  // which fire once and never report an end.  Sits between the pre- and
  // post-buffer windows, so the recorded event spans
  //   (start - pre_buffer) .. (start + momentary + post_buffer).
  uint64_t momentary_event_ms_{4000};
  bool     drop_unclassified_motion_{false};

  // Snapshot info per camera IP -- written before run(), read-only after.
  std::map<std::string, SnapshotInfo> snapshot_info_;

  // Camera IP -> UniFi Protect UUID (from register_camera).
  // Written before run(); read-only after that.
  std::map<std::string, std::string> camera_ids_;

  // Camera IP -> MAC address (uppercase, no colons).
  // Written before run(); read-only after that.
  std::map<std::string, std::string> camera_macs_;

  // Base directory for UBV thumbnail files; empty = disabled.
  // When set, files are written using the native Protect path convention:
  //   {ubv_dir}/YYYY/MM/DD/{MAC}_0_thumbnails_{epoch_ms}.ubv
  std::string ubv_dir_;

  // Cache: MAC -> (date string "YYYY/MM/DD", resolved UBV file path).
  // Avoids directory scans on every thumbnail write.
  std::map<std::string, std::pair<std::string, std::string>> ubv_path_cache_;

  // Tracks the UUID of each open (not-yet-ended) event row in `events`.
  // Key: (camera_ip, detection_type)
  std::map<std::pair<std::string, std::string>, std::string> open_;

  // Cameras that have emitted at least one AI-level detection event
  // (FieldDetector or HumanShapeDetect).  CellMotionDetector events from
  // these cameras are suppressed to avoid PTZ-patrol false positives.
  std::set<std::string> ai_capable_cameras_;

  // Cameras that have emitted at least one CellMotionDetector event.
  // VideoSource/MotionAlarm events from these cameras are suppressed to
  // avoid double-counting (both topics fire simultaneously on most cameras).
  std::set<std::string> cell_motion_cameras_;

  // Axis Object Analytics (issue #78): per active scenario, the objects
  // that scenario has seen start and the detection types each object
  // opened.  An individual object's active=0 removes just that object, so
  // another object or another scenario can keep the event open; a
  // scenario-wide end (no objectId), or an end for an object we did not
  // see start while it is the only tracked object, clears the rest.
  // Bounded because the topic and objectId are both camera-controlled.
  struct AxisScenarioState {
    std::string camera_ip;
    std::map<std::string, std::set<std::string>> objects;  // objectId -> types
    bool objects_capped{false};
  };
  static constexpr size_t kMaxAxisScenarios = 256;
  static constexpr size_t kMaxAxisObjects   = 64;  // per scenario
  std::map<std::string, AxisScenarioState> axis_scenarios_;
  bool axis_scenarios_capped_{false};

  // "<camera_ip>|<topic>" pairs we have already reported as unhandled, so
  // the warning fires once per camera per topic instead of on every
  // event.  Cameras whose only events are on topics classify() does not
  // recognise otherwise look completely dead to the user with nothing in
  // the log to explain why (issue #45).
  // Bounded: the key embeds ev.topic, which is camera-controlled and
  // unbounded in length, so a hostile or firmware-buggy camera that
  // varies its topic per notification would otherwise grow this set
  // without limit inside a root daemon on a memory-constrained
  // appliance.  PullMessages carries up to 100 messages per ~5 s pull,
  // so that is a fast leak.  Past the cap we simply stop tracking and
  // stop warning -- by then the log has more than enough to diagnose.
  static constexpr size_t kMaxUnhandledTopics = 256;
  static constexpr size_t kMaxTopicKeyLen     = 200;
  std::set<std::string> reported_unhandled_topics_;
  bool unhandled_topics_capped_{false};

  // Optional object detector for thumbnail subject cropping.
  // Set before run(); read-only (non-owning pointer) after that.
  const object_detect::ObjectDetector* detector_{nullptr};

  // When true the detector is preferred over ONVIF-provided bounding boxes.
  bool detect_override_{false};

  // When true, thumbnail IDs use the MSR "{MAC}-{ts_ms}" format (len != 24).
  bool use_msr_thumb_ids_{false};

  // Optional alarm notifier. Set before run(); non-owning raw pointer.
  AlarmNotifier* alarm_notifier_{nullptr};

  // Optional MSR gRPC client. Set before run(); non-owning raw pointer.
  MsrClient* msr_client_{nullptr};

  // When true, on MSR failure, drop the snapshot entirely (no thumbnails
  // INSERT, no UBV write).  Default false (legacy fallback to DB write).
  bool msr_drop_on_failure_{false};

  // When > 0 and a recent MSR id is cached within this window for the
  // same camera, reuse it instead of calling MSR again.  Default 0 = off.
  uint64_t msr_burst_window_ms_{0};

  // Per-camera-mac most-recent successful MSR id and its wall-clock ms.
  struct MsrBurstCache {
    std::string id;          // last successful StoreSnapshots id
    uint64_t    ts_ms{0};    // wall-clock ms when stored
  };
  std::map<std::string, MsrBurstCache> msr_burst_cache_;

  // Test observability — counts updates as on_event flows.
  std::atomic<uint64_t> stats_msr_burst_reuses_{0};

  // Object type for generic motion events (CellMotionDetector, MotionAlarm).
  // "motion" drops them unless NanoDet-M classifies them.
  std::string default_object_type_{"person"};

  // Per-camera type overrides: all events from the keyed IP use this type.
  std::map<std::string, std::string> camera_object_types_;

  // Per-camera coalesce-window overrides (in ms).  Looked up under mu_ in
  // on_event(); absent entries fall back to coalesce_window_ms_.
  std::map<std::string, uint64_t> camera_coalesce_window_ms_;

  // Per-camera snapshot URL path overrides.  When present, on_event() rewrites
  // the snapshot URL to http://<camera_ip><path> instead of using the URL the
  // camera advertised via ONVIF.
  std::map<std::string, std::string> camera_snapshot_url_paths_;

  // Cameras opted-in to Protect-sourced snapshots via
  // set_camera_snapshot_via_protect().  When present, on_event() bypasses
  // the direct HTTP snapshot fetch and instead calls Protect's own
  // /api/cameras/<id>/snapshot?ts=<ms> endpoint.  Useful for cameras with
  // strict concurrent-HTTP-session limits (Amcrest / Dahua firmwares).
  std::set<std::string> camera_snapshot_via_protect_;

  // Cameras whose snapshot fetches skip TLS certificate verification,
  // set by set_camera_snapshot_insecure_tls().  The camera's snapshot
  // URL is still used as advertised; only peer/host verification is off.
  std::set<std::string> camera_snapshot_insecure_tls_;
  std::set<std::string> disabled_object_types_;
  std::map<std::string, std::set<std::string>> camera_disabled_object_types_;
  // Whether @p type is disabled for @p camera_ip.  Caller holds mu_.
  bool is_type_disabled_locked(const std::string& camera_ip,
                               const std::string& type) const;
  // Closes the open event for (camera_ip, type), if one is open, and
  // remembers its end for coalescing.  Caller holds mu_.
  void end_detection_locked(const std::string& camera_ip,
                            const std::string& type);
  // Axis Object Analytics scenario bookkeeping.  Caller holds mu_.
  std::string axis_scenario_key(const std::string& camera_ip,
                                const std::string& topic) const;
  void axis_scenario_start_locked(const std::string& camera_ip,
                                  const std::string& topic,
                                  const std::string& object_id,
                                  const std::string& type);
  void axis_scenario_end_locked(const std::string& camera_ip,
                                const std::string& topic,
                                const std::string& object_id);
  bool axis_type_active_locked(const std::string& camera_ip,
                               const std::string& type) const;

  // Thumbnail failures are logged at ERROR (visible without --verbose) at
  // most once per hour per (camera, reason), and at WARNING otherwise.
  void log_first_per_camera(const std::string& camera_ip,
                            const std::string& reason,
                            const std::string& message);
  absl::Mutex failure_log_mu_;
  std::map<std::string, uint64_t> failure_log_last_ms_
      ABSL_GUARDED_BY(failure_log_mu_);

  // External thumbnail hook (set_thumbnail_hook()); empty = disabled.
  std::string thumbnail_hook_url_;
  static constexpr int kDefaultHookTimeoutMs = 5000;
  int thumbnail_hook_timeout_ms_{kDefaultHookTimeoutMs};

  // Protect API base + X-UserId provider, plumbed via
  // set_protect_snapshot_source(); required whenever
  // camera_snapshot_via_protect_ is non-empty.
  std::string protect_url_;
  onvif::ProtectUserIdProvider* protect_user_id_provider_{nullptr};

  // Coalescing: last completed event per (camera_ip, detection_type).
  // real_end_ms is the wall-clock time (ms) when the detection ended, without
  // the post-buffer offset.  0 means the event has been re-opened for coalescing.
  struct LastEventInfo {
    std::string event_id;
    uint64_t    real_end_ms{0};
  };
  std::map<std::pair<std::string, std::string>, LastEventInfo> last_event_;

  // Rate limiting: wall-clock creation timestamps (ms) of recent events per
  // camera IP.  Entries older than one hour are purged before each check.
  std::map<std::string, std::deque<uint64_t>> recent_event_times_;

  uint64_t coalesce_window_ms_{30000};  // --coalesce_window_sec * 1000
  uint32_t max_events_per_hour_{10};    // 0 = unlimited

  // Hourly aggregate counters (L2 in v1.4.8).  Incremented from on_event()
  // and the snapshot+MSR write paths; flushed to the journal once every
  // 3600s.  Reset to zero after each emit.
  std::atomic<uint64_t> stats_events_{0};
  std::atomic<uint64_t> stats_coalesced_{0};
  std::atomic<uint64_t> stats_rate_limited_{0};
  std::atomic<uint64_t> stats_snapshots_{0};
  std::atomic<uint64_t> stats_msr_ok_{0};
  std::atomic<uint64_t> stats_msr_fail_{0};
  // Wall-clock timestamps of the most recent MSR OK / fail, expressed as
  // system_clock nanoseconds since epoch (0 = never seen).  Used by the
  // WedgeHealer to decide whether MSR has been unresponsive long enough
  // to warrant a targeted `systemctl restart msr.service`.
  std::atomic<uint64_t> stats_msr_last_ok_ns_{0};
  std::atomic<uint64_t> stats_msr_last_fail_ns_{0};
  std::atomic<uint64_t> stats_window_start_ms_{0};

  // Emit the hourly aggregate line if a window has elapsed.  Safe to call
  // from on_event() from any camera thread.
  void maybe_emit_hourly_stats();

  // --- Doorbell rings (--ring_cameras) ---
  static constexpr uint64_t kRingDebounceMs = 10000;
  // Keyed like the other per-camera settings; value unused.
  std::map<std::string, bool> ring_cameras_;            // protected by mu_
  std::map<std::string, uint64_t> last_ring_ms_;        // protected by mu_
  AlarmNotifier* ring_alarm_notifier_{nullptr};         // protected by mu_
  uint32_t ring_pre_ms_{5000};                          // protected by mu_
  uint32_t ring_post_ms_{20000};                        // protected by mu_
  bool is_ring_camera_locked(const std::string& camera_ip) const;
  // Record a doorbell press as a ring event and hand it to Ring alarms.
  void record_ring(const OnvifEvent& ev);
  // Write @p snapshot to the camera's UBV file and the thumbnails table.
  // Caller holds mu_.
  void store_local_thumbnail_locked(const std::string& camera_ip,
                                    const std::string& cam_mac,
                                    const std::string& ubv_dir,
                                    const std::string& thumb_id,
                                    const std::string& event_id,
                                    uint64_t ts_ms, const std::string& now_str,
                                    const std::vector<unsigned char>& snapshot);
};

/// Replace the path of a camera's advertised snapshot URL, keeping its
/// scheme and host:port.  Falls back to http://<host><path> (no port) when
/// no URL was advertised.  Used by --camera_snapshot_urls.
std::string snapshot_url_with_path(const std::string& advertised_url,
                                   const std::string& camera_key,
                                   const std::string& path);

namespace detection_recorder_internal {

/// Reconnect back-off of the recorder's database connection: 1 s doubling
/// to 5 s.  Attempts are made only when a detection or another write
/// needs the connection, and every write is skipped while it is down, so
/// a shorter cap than the motion poller's 30 s keeps the detections lost
/// after the database is back to a few seconds' worth.
constexpr int64_t kReconnectBaseMs = 1'000;
constexpr int64_t kReconnectMaxMs = 5'000;

/// PostgreSQL text[] literal for @p items, e.g. {"a","b\"c"}.  Exposed for
/// testing.
std::string pg_text_array(const std::vector<std::string>& items);

/// Insert the `detectionLabels` rows for one detection on @p conn: the
/// event-level row (objectId NULL) when @p event_row_id is non-empty, and
/// the object-level row for @p object_id when @p object_row_id is.  Both
/// carry the lids of @p label_names, which the same statement looks up in
/// `labels` and creates when missing.  Returns false and logs on failure.
/// Exposed for testing against a database.
bool insert_detection_labels(PGconn* conn,
                             const std::string& event_id,
                             const std::string& event_row_id,
                             const std::string& object_row_id,
                             const std::string& object_id,
                             const std::vector<std::string>& label_names,
                             const std::string& now_str);

/// Append @p label_name to the event-level `detectionLabels` row of
/// @p event_id, creating the label when missing.  Returns false and logs
/// on failure.  Exposed for testing against a database.
bool append_event_label(PGconn* conn,
                        const std::string& event_id,
                        const std::string& label_name,
                        const std::string& now_str);

/// Append the licensePlate class to an event row that already exists on
/// @p conn: extend smartDetectTypes, merge the plate object's detectedAreas
/// and detectedThumbnails from @p metadata (empty leaves metadata alone),
/// and add the event-level smartDetectType:licensePlate label.  Returns
/// true when the event gained the class and false when it already had it
/// or the update failed.  Exposed for testing against a database.
bool update_event_plate(PGconn* conn,
                        const std::string& event_id,
                        const std::string& metadata,
                        const std::string& now_str);

}  // namespace detection_recorder_internal

/// Test seam: fetch a camera snapshot with the recorder's HTTP options,
/// including the per-camera TLS-verification opt-out.  Not used by the
/// recorder itself; exposed so a local HTTPS server can exercise the
/// option without a live camera.
std::vector<unsigned char> FetchSnapshotForTesting(
    const std::string& url,
    const std::string& user,
    const std::string& password,
    bool insecure_tls);

}  // namespace onvif
