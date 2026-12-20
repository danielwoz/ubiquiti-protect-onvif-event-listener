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

#include <optional>
#include <vector>

#include "jpeg_crop.hpp"
#include "object_detect.hpp"

// ---------------------------------------------------------------------------
// Baseline (stationary-object) suppression for NanoDet-M classification.
//
// A generic motion event carries no object class, so NanoDet-M classifies
// the snapshot and the highest-confidence object wins.  On a camera that
// overlooks parked cars that object is almost always the parked car, so
// rain, headlight glare or a moving bush is recorded as "vehicle".
//
// The fix compares the event snapshot with a frame from a few seconds
// before the motion started.  A detection whose box overlaps a detection
// of the same Protect type (person / vehicle / animal / package) in that
// earlier frame was already there, so it is not what moved, and is
// removed.  Matching is per box, not per class: a car pulling up next to
// a parked car does not overlap it and is kept.  Types are compared via
// detection_type() rather than COCO class id, because NanoDet-M can flip
// a stationary vehicle between car / truck / bus from frame to frame.
// ---------------------------------------------------------------------------

namespace object_detect {

/// Intersection over union of two normalised boxes, in [0, 1].
float box_iou(const jpeg_crop::BoundingBox& a, const jpeg_crop::BoundingBox& b);

/// Returns the detections in @p current that do not overlap (IoU >=
/// @p iou_threshold) a detection of the same detection_type() in
/// @p baseline.  Order of @p current is preserved.
std::vector<Detection> suppress_baseline(const std::vector<Detection>& current,
                                         const std::vector<Detection>& baseline,
                                         float iou_threshold);

/// Highest-confidence detection in @p dets, or nullopt when empty.
std::optional<Detection> best_detection(const std::vector<Detection>& dets);

}  // namespace object_detect
