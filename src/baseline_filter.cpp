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

#include "baseline_filter.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace object_detect {

float box_iou(const jpeg_crop::BoundingBox& a, const jpeg_crop::BoundingBox& b) {
  if (a.w <= 0.0f || a.h <= 0.0f || b.w <= 0.0f || b.h <= 0.0f) return 0.0f;
  const float ix0 = std::max(a.x, b.x);
  const float iy0 = std::max(a.y, b.y);
  const float ix1 = std::min(a.x + a.w, b.x + b.w);
  const float iy1 = std::min(a.y + a.h, b.y + b.h);
  const float iw = std::max(0.0f, ix1 - ix0);
  const float ih = std::max(0.0f, iy1 - iy0);
  const float inter = iw * ih;
  const float uni = a.w * a.h + b.w * b.h - inter;
  return uni > 0.0f ? inter / uni : 0.0f;
}

std::vector<Detection> suppress_baseline(const std::vector<Detection>& current,
                                         const std::vector<Detection>& baseline,
                                         float iou_threshold) {
  std::vector<Detection> kept;
  kept.reserve(current.size());
  for (const auto& c : current) {
    const std::string type = detection_type(c.class_id);
    bool stationary = false;
    for (const auto& b : baseline) {
      if (detection_type(b.class_id) != type) continue;
      if (box_iou(c.bbox, b.bbox) >= iou_threshold) {
        stationary = true;
        break;
      }
    }
    if (!stationary) kept.push_back(c);
  }
  return kept;
}

std::optional<Detection> best_detection(const std::vector<Detection>& dets) {
  if (dets.empty()) return std::nullopt;
  return *std::max_element(dets.begin(), dets.end(),
                           [](const Detection& a, const Detection& b) {
                             return a.confidence < b.confidence;
                           });
}

}  // namespace object_detect
