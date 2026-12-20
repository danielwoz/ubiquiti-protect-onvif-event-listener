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

// Stationary-object suppression: box IoU, per-type matching and best pick.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "baseline_filter.hpp"

namespace {

#define CHECK(expr) do { \
  if (!(expr)) { \
    std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
                 __FILE__, __LINE__, #expr); \
    std::exit(1); \
  } \
} while (0)

using object_detect::Detection;

// COCO ids: 0 person, 2 car, 7 truck, 16 dog.
Detection det(int cls, float x, float y, float w, float h, float conf) {
  Detection d;
  d.bbox = {x, y, w, h};
  d.class_id = cls;
  d.confidence = conf;
  return d;
}

bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

void test_iou() {
  const jpeg_crop::BoundingBox a{0.0f, 0.0f, 0.5f, 0.5f};
  CHECK(near(object_detect::box_iou(a, a), 1.0f));
  const jpeg_crop::BoundingBox far{0.6f, 0.6f, 0.2f, 0.2f};
  CHECK(near(object_detect::box_iou(a, far), 0.0f));
  // Half overlap horizontally: inter 0.25*0.5, union 0.25+0.25-0.125.
  const jpeg_crop::BoundingBox half{0.25f, 0.0f, 0.5f, 0.5f};
  CHECK(near(object_detect::box_iou(a, half), 0.125f / 0.375f));
  const jpeg_crop::BoundingBox empty{0.1f, 0.1f, 0.0f, 0.3f};
  CHECK(near(object_detect::box_iou(a, empty), 0.0f));
}

void test_parked_car_suppressed() {
  // Parked car in both frames (slight jitter): suppressed, nothing left.
  const std::vector<Detection> base = {det(2, 0.10f, 0.40f, 0.30f, 0.20f, 0.8f)};
  const std::vector<Detection> cur  = {det(2, 0.11f, 0.41f, 0.30f, 0.20f, 0.9f)};
  const auto kept = object_detect::suppress_baseline(cur, base, 0.5f);
  CHECK(kept.empty());
  CHECK(!object_detect::best_detection(kept).has_value());
}

void test_vehicle_class_flip_still_suppressed() {
  // NanoDet-M calls the same parked vehicle a car, then a truck.
  const std::vector<Detection> base = {det(2, 0.10f, 0.40f, 0.30f, 0.20f, 0.8f)};
  const std::vector<Detection> cur  = {det(7, 0.10f, 0.40f, 0.30f, 0.20f, 0.6f)};
  CHECK(object_detect::suppress_baseline(cur, base, 0.5f).empty());
}

void test_person_by_parked_car_kept() {
  // Parked car stays; a person walks past it.  The person wins even though
  // the parked car has the higher confidence.
  const std::vector<Detection> base = {det(2, 0.10f, 0.40f, 0.30f, 0.20f, 0.9f)};
  const std::vector<Detection> cur  = {
      det(2, 0.10f, 0.40f, 0.30f, 0.20f, 0.9f),
      det(0, 0.45f, 0.30f, 0.08f, 0.30f, 0.6f)};
  const auto kept = object_detect::suppress_baseline(cur, base, 0.5f);
  CHECK(kept.size() == 1);
  const auto best = object_detect::best_detection(kept);
  CHECK(best.has_value() && best->class_id == 0);
}

void test_new_car_next_to_parked_car_kept() {
  // Same type but a different place: a car arriving beside the parked one.
  const std::vector<Detection> base = {det(2, 0.10f, 0.40f, 0.30f, 0.20f, 0.9f)};
  const std::vector<Detection> cur  = {
      det(2, 0.10f, 0.40f, 0.30f, 0.20f, 0.9f),
      det(2, 0.55f, 0.42f, 0.30f, 0.20f, 0.7f)};
  const auto kept = object_detect::suppress_baseline(cur, base, 0.5f);
  CHECK(kept.size() == 1);
  CHECK(near(kept[0].bbox.x, 0.55f));
}

void test_different_type_same_place_kept() {
  // A dog where a car box was (e.g. under it) is not the stationary object.
  const std::vector<Detection> base = {det(2, 0.10f, 0.40f, 0.30f, 0.20f, 0.9f)};
  const std::vector<Detection> cur  = {det(16, 0.12f, 0.45f, 0.25f, 0.15f, 0.5f)};
  CHECK(object_detect::suppress_baseline(cur, base, 0.5f).size() == 1);
}

void test_empty_baseline_keeps_all_in_order() {
  const std::vector<Detection> cur = {
      det(0, 0.1f, 0.1f, 0.1f, 0.3f, 0.4f),
      det(2, 0.5f, 0.5f, 0.3f, 0.2f, 0.7f)};
  const auto kept = object_detect::suppress_baseline(cur, {}, 0.5f);
  CHECK(kept.size() == 2);
  CHECK(kept[0].class_id == 0 && kept[1].class_id == 2);
  CHECK(object_detect::best_detection(kept)->class_id == 2);
}

void test_threshold_boundary() {
  // IoU exactly 1/3: suppressed at 0.3, kept at 0.5.
  const std::vector<Detection> base = {det(2, 0.0f, 0.0f, 0.5f, 0.5f, 0.9f)};
  const std::vector<Detection> cur  = {det(2, 0.25f, 0.0f, 0.5f, 0.5f, 0.9f)};
  CHECK(object_detect::suppress_baseline(cur, base, 0.3f).empty());
  CHECK(object_detect::suppress_baseline(cur, base, 0.5f).size() == 1);
}

}  // namespace

int main() {
  test_iou();
  test_parked_car_suppressed();
  test_vehicle_class_flip_still_suppressed();
  test_person_by_parked_car_kept();
  test_new_car_next_to_parked_car_kept();
  test_different_type_same_place_kept();
  test_empty_baseline_keeps_all_in_order();
  test_threshold_boundary();
  std::printf("test_baseline_filter: all passed\n");
  return 0;
}
