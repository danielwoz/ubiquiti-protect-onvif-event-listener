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
 * test_admin_server.cpp
 *
 * Boots AdminServer on a loopback ephemeral port and exercises the two GET
 * endpoints: /api/status (JSON) and / (HTML).  POST endpoints are not covered
 * because they shell out to systemctl / apt-get which are not available in
 * the test environment, or restart the service; handler dispatch is
 * exercised via the GET paths.  The one exception is POST /api/config
 * requests that are refused, which return before anything is written.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>  // NOLINT(build/c++11)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>  // NOLINT(build/c++11)
#include <utility>
#include <vector>

#include "absl/flags/flag.h"

#include "admin_server.hpp"
#include "json_value.hpp"
#include "protect_user_id_provider.hpp"

// Stand-ins for the binary's flags of the same names, which POST
// /api/config parses.  coalesce_window_sec precedes the object-type
// settings in the schema.
ABSL_FLAG(int32_t, coalesce_window_sec, 30, "test");
ABSL_FLAG(std::string, default_object_type, "person", "test");
ABSL_FLAG(std::string, camera_object_types, "", "test");

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const char* label) {
  if (cond) {
    ++g_pass;
  } else {
    ++g_fail;
    std::cerr << "FAIL: " << label << '\n';
  }
}

static std::string temp_dir() {
  const char* d = std::getenv("TEST_TMPDIR");
  return d ? d : "/tmp";
}

// Open a TCP socket to 127.0.0.1:port, send the raw request, read the full
// response until the peer closes.  Returns the response or empty on failure.
static std::string http_exchange(uint16_t port, const std::string& request) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return "";

  struct sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr),
                sizeof(addr)) != 0) {
    ::close(fd);
    return "";
  }

  const char* p = request.data();
  size_t remaining = request.size();
  while (remaining > 0) {
    ssize_t w = ::send(fd, p, remaining, 0);
    if (w <= 0) {
      ::close(fd);
      return "";
    }
    p += w;
    remaining -= static_cast<size_t>(w);
  }

  std::string resp;
  char buf[4096];
  while (true) {
    ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
    if (r <= 0) break;
    resp.append(buf, static_cast<size_t>(r));
  }
  ::close(fd);
  return resp;
}

static std::string http_get(uint16_t port, const std::string& path) {
  return http_exchange(port,
                       "GET " + path + " HTTP/1.1\r\n"
                       "Host: localhost\r\n"
                       "Connection: close\r\n\r\n");
}

// The body of a raw HTTP response (everything after the blank line).
static std::string http_body(const std::string& resp) {
  const size_t p = resp.find("\r\n\r\n");
  return p == std::string::npos ? std::string() : resp.substr(p + 4);
}

static bool write_text(const std::string& path, const std::string& content) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f.is_open()) return false;
  f << content;
  return f.good();
}

// The JSON object of the camera with id @p id in a camera_health body.
static std::string camera_object(const std::string& json,
                                 const std::string& id) {
  const size_t p = json.find("{\"id\":\"" + id + "\"");
  if (p == std::string::npos) return {};
  const size_t e = json.find('}', p);
  return e == std::string::npos ? std::string() : json.substr(p, e - p + 1);
}

static unifi::CameraHealth health_row(const std::string& id,
                                      const std::string& host,
                                      const std::string& mac,
                                      bool third_party) {
  unifi::CameraHealth r;
  r.id = id;
  r.name = "cam-" + id;
  r.host = host;
  r.mac = mac;
  r.is_third_party = third_party;
  return r;
}

// camera_health_json: the Share with Protect state comes from the saved
// protect_event_proxy_cameras, matched on normalised MACs, and is only
// reported for third-party cameras.
static void test_camera_health_event_proxy() {
  const std::string cfg = temp_dir() + "/admin_server_test_event_proxy.json";
  check(write_text(cfg,
                   "{\"protect_event_proxy_cameras\":"
                   "\"f0-00-00-fd-ae-d9, 112233445566\","
                   "\"camera_snapshot_insecure_tls\":\"192.168.1.109, 10.0.0.77\","
                   "\"excluded_cameras\":\"aabbccddeeff\"}"),
        "write event proxy config");
  const std::vector<unifi::CameraHealth> rows = {
      health_row("ptz", "192.168.1.109", "F0:00:00:FD:AE:D9", true),
      health_row("door", "192.168.1.108", "AABBCCDDEEFF", true),
      health_row("g4", "192.168.1.20", "112233445566", false),
      health_row("nomac", "192.168.1.50", "", true),
  };
  const std::string j = onvif::camera_health_json(rows, cfg, 42);
  check(j.find("{\"now_ms\":42,\"cameras\":[") == 0,
        "camera_health_json starts with now_ms and cameras");

  const std::string ptz = camera_object(j, "ptz");
  check(ptz.find("\"event_proxy\":true") != std::string::npos,
        "listed third-party camera is shared (MAC normalised)");
  const std::string door = camera_object(j, "door");
  check(door.find("\"event_proxy\":false") != std::string::npos,
        "unlisted third-party camera is not shared");
  check(door.find("\"excluded\":true") != std::string::npos,
        "excluded_cameras still reported next to event_proxy");
  const std::string g4 = camera_object(j, "g4");
  check(!g4.empty() && g4.find("event_proxy") == std::string::npos,
        "first-party camera has no event_proxy key even when listed");
  const std::string nomac = camera_object(j, "nomac");
  check(nomac.find("\"event_proxy\":false") != std::string::npos,
        "third-party camera without a MAC is never shared");

  check(ptz.find("\"snapshot_insecure_tls\":true") != std::string::npos,
        "listed camera skips TLS verification");
  check(door.find("\"snapshot_insecure_tls\":false") != std::string::npos,
        "unlisted third-party camera verifies TLS");
  check(!g4.empty() && g4.find("snapshot_insecure_tls") == std::string::npos,
        "first-party camera has no TLS key even when listed");

  const std::string missing = onvif::camera_health_json(
      rows, temp_dir() + "/admin_server_test_no_such_config.json", 1);
  check(camera_object(missing, "ptz").find("\"event_proxy\":false") !=
            std::string::npos,
        "missing config file shares nothing");
  check(onvif::camera_health_json({}, cfg, 7) == "{\"now_ms\":7,\"cameras\":[]}",
        "no rows gives an empty cameras array");
  ::unlink(cfg.c_str());
}

// POST /api/config refuses an unknown object type before any flag is
// parsed or the saved file is written, and a saved value it would refuse
// still loads on GET, so the admin page can show it for correcting.
static void test_config_rejects_unknown_object_types() {
  const std::string channel_path =
      temp_dir() + "/admin_server_test_object_types_channel";
  check(write_text(channel_path, "stable\n"), "write channel file");
  const std::string cfg = temp_dir() + "/admin_server_test_object_types.json";
  const std::string saved =
      "{\n  \"camera_object_types\": \"192.168.1.109=motion\"\n}\n";
  check(write_text(cfg, saved), "write object type config");

  onvif::AdminServer server;
  if (!server.start("9.9.9-test", channel_path, 0, cfg)) {
    check(false, "object type server starts");
    return;
  }
  const uint16_t port = server.port();
  auto post_config = [port](const std::string& json) {
    return http_exchange(port,
                         "POST /api/config HTTP/1.1\r\n"
                         "Host: localhost\r\n"
                         "Content-Type: application/json\r\n"
                         "Content-Length: " + std::to_string(json.size()) +
                         "\r\n"
                         "Connection: close\r\n\r\n" + json);
  };

  const std::string get = http_get(port, "/api/config");
  check(get.find("HTTP/1.1 200") != std::string::npos,
        "GET /api/config returns 200 with a refused saved value");
  check(get.find("\"override\":\"192.168.1.109=motion\"") !=
            std::string::npos,
        "GET /api/config shows the refused saved value for correcting");

  // Save & Restart posts every field, coalesce_window_sec among them,
  // which the schema lists before default_object_type.
  std::string resp = post_config(
      "{\"coalesce_window_sec\":\"90\",\"default_object_type\":\"cars\"}");
  check(resp.find("HTTP/1.1 400") != std::string::npos,
        "unknown default_object_type returns 400");
  std::string body = http_body(resp);
  check(body.find("invalid default_object_type") != std::string::npos &&
            body.find("person, vehicle, animal, package, motion") !=
                std::string::npos,
        "the 400 names the setting and its valid values");
  check(absl::GetFlag(FLAGS_coalesce_window_sec) == 30,
        "a refused save leaves the running flags untouched");

  resp = post_config("{\"camera_object_types\":\"192.168.1.109=motion\"}");
  check(resp.find("HTTP/1.1 400") != std::string::npos,
        "camera_object_types override of motion returns 400");
  body = http_body(resp);
  check(body.find("invalid camera_object_types: 192.168.1.109") !=
            std::string::npos,
        "the 400 names the camera");

  server.stop();
  std::ifstream f(cfg);
  std::stringstream now;
  now << f.rdbuf();
  check(now.str() == saved, "a refused save leaves config.json as it was");
  ::unlink(cfg.c_str());
  ::unlink(channel_path.c_str());
}

// Protect's aiport.log, in the shape Protect 7.4 writes it (names, MACs,
// addresses and times made up): only "Connection count exceed" lines
// count, the latest per camera, oldest first.
static void test_parse_aiport_unpairs() {
  const uint64_t now = 1780272000000ULL;  // 2026-06-01T00:00:00Z
  const std::string log =
      "2026-05-03T01:00:00.000Z - info: Stream started for Cam A "
      "[AA0000000001 @ 10.0.0.21]\n"
      "2026-05-03T01:00:01.000Z - error: Connection count exceed for Cam A "
      "[AA0000000001 @ 10.0.0.21] connection_exceed\n"
      "2026-05-04T03:02:01.250Z - error: Connection count exceed for "
      "Yard [north] [aa:00:00:00:00:02 @ 10.0.0.25] connection_exceed\r\n"
      "2026-05-05T10:00:00.000Z - error: Connection count exceed for Cam A "
      "[AA0000000001 @ 10.0.0.21] connection_exceed\n"
      "garbage - error: Connection count exceed for X "
      "[AA0000000003 @ h] connection_exceed\n"
      "2026-05-06T00:00:00.000Z - error: Connection count exceed for Y "
      "[NOTAMAC @ h] connection_exceed\n"
      "2026-05-06T00:00:00.000Z - error: Mixed device type for Z "
      "[AA0000000004 @ h] mixed_device_type\n"
      "2099-01-01T00:00:00.000Z - error: Connection count exceed for Cam A "
      "[AA0000000001 @ 10.0.0.21] connection_exceed\n"
      "2026-06-01T00:30:00.000Z - error: Connection count exceed for Cam A "
      "[AA0000000001 @ 10.0.0.21] connection_exceed\n"
      "2026-05-07T00:00:00.000Z - error: Connection count exceed for no "
      "brackets connection_exceed";
  const auto u = onvif::parse_aiport_unpairs(log, now);
  check(u.size() == 2, "unpairs: two cameras");
  if (u.size() != 2) return;
  check(u[0].mac == "AA0000000002" && u[0].name == "Yard [north]" &&
            u[0].time == "2026-05-04T03:02:01.250Z" &&
            u[0].time_ms == 1777863721250ULL,
        "unpairs: name with brackets, MAC normalised, CR dropped");
  check(u[1].mac == "AA0000000001" && u[1].name == "Cam A" &&
            u[1].time_ms == 1777975200000ULL,
        "unpairs: the latest line per camera, later lines ignored");

  const auto off = onvif::parse_aiport_unpairs(
      "2026-05-04T05:02:01.250+02:00 - error: Connection count exceed for "
      "Cam [AA0000000005 @ h] connection_exceed\n", now);
  check(off.size() == 1 && off[0].time_ms == 1777863721250ULL,
        "unpairs: time with a UTC offset");
  check(onvif::parse_aiport_unpairs("", now).empty(), "unpairs: empty log");
}

// GET /api/ai_port's body from Protect's /api/aiports answer (the shape
// Protect 7.4.119 serves, values made up), the database's paired cameras
// and the log's lines.
static void test_ai_port_json() {
  const std::string patch = onvif::ai_port_patch_json(true, true, "applied");
  check(patch == "{\"patching\":true,\"enabled\":true,\"outcome\":\"applied\"}",
        "ai_port: patch object");
  const uint64_t now = 1780272000000ULL;  // 2026-06-01T00:00:00Z
  const uint64_t day = 24ULL * 3600 * 1000;
  onvif::AiPortView view;
  view.patch_json = patch;
  view.aiports_status = 200;
  view.aiports_body =
      "[{\"id\":\"p1\",\"name\":\"Port \\\"1\\\"\",\"type\":\"UVC AI Port\","
      "\"marketName\":\"AI Port\",\"maxCameraCapacity\":1,"
      "\"cameraUtilization\":0.8999999999999999,\"cameraCapacity\":"
      "{\"state\":\"inconsistent\",\"qualities\":[{\"type\":\"HD\","
      "\"count\":3,\"fraction\":0.8999999999999999}]},"
      "\"pairedCameras\":[\"c1\",\"c2\",7],\"state\":\"CONNECTED\","
      "\"isAdopted\":true},"
      "{\"id\":\"p2\",\"name\":null,\"marketName\":\"AI Port Pro\","
      "\"pairedCameras\":[]}]";
  view.paired_known = true;
  view.paired = {{"c1", "Cam One", "AA0000000001", true},
                 {"c2", "Cam Two", "aa:00:00:00:00:02", false}};
  view.points = {{"c1", 0.3}};
  view.unpairs = {
      {"2026-04-01T00:00:00.000Z", now - 61 * day, "Old", "AA0000000004"},
      {"2026-05-21T00:00:00.000Z", now - 11 * day, "Cam Two", "AA0000000002"},
      {"2026-05-26T00:00:00.000Z", now - 6 * day, "Gate", "AA0000000003"}};
  view.now_ms = now;
  onvif::json::Value v;
  check(onvif::json::parse(onvif::ai_port_json(view), &v),
        "ai_port: body is JSON");
  check(v.find({"patch", "outcome"}) != nullptr &&
            v.find({"patch", "outcome"})->is_string("applied"),
        "ai_port: patch carried");
  check(v.member("protect_api") != nullptr && v.member("protect_api")->is_true() &&
            v.member("protect_api_status")->number == 200,
        "ai_port: Protect's API answered");
  const onvif::json::Value* ports = v.member("ai_ports");
  check(ports != nullptr && ports->items.size() == 2, "ai_port: two AI Ports");
  if (ports != nullptr && ports->items.size() == 2) {
    const onvif::json::Value& p = ports->items[0];
    check(p.member("name")->is_string("Port \"1\"") &&
              p.member("state")->is_string("CONNECTED"),
          "ai_port: name and state");
    check(p.member("max_points")->number == 1 &&
              p.member("used_points")->number == 0.9,
          "ai_port: capacity rounded to two decimals");
    check(p.member("camera_ids")->items.size() == 2,
          "ai_port: paired camera ids, non-strings skipped");
    const onvif::json::Value& q = ports->items[1];
    check(q.member("name")->is_string("AI Port Pro") &&
              q.member("max_points")->type == onvif::json::Value::Type::kNull &&
              q.member("used_points")->type == onvif::json::Value::Type::kNull,
          "ai_port: market name when unnamed, unknown capacity is null");
  }
  check(v.member("paired_known")->is_true(), "ai_port: pairing known");
  const onvif::json::Value* cams = v.member("paired");
  check(cams != nullptr && cams->items.size() == 2, "ai_port: two paired");
  if (cams != nullptr && cams->items.size() == 2) {
    check(cams->items[0].member("points")->number == 0.3 &&
              cams->items[0].member("third_party")->is_true(),
          "ai_port: points from Protect's API");
    check(cams->items[1].member("points")->type ==
                  onvif::json::Value::Type::kNull &&
              cams->items[1].member("third_party")->is_false(),
          "ai_port: unknown points are null");
  }
  const onvif::json::Value* un = v.member("unpaired_by_protect");
  check(un != nullptr && un->items.size() == 1 &&
            un->items[0].member("mac")->is_string("AA0000000003"),
        "ai_port: only recent unpairs of cameras not paired now");

  // The database did not answer: no camera can be said to be unpaired.
  onvif::AiPortView no_db = view;
  no_db.paired_known = false;
  no_db.paired.clear();
  check(onvif::json::parse(onvif::ai_port_json(no_db), &v) &&
            v.member("paired_known")->is_false() &&
            v.member("unpaired_by_protect")->items.empty(),
        "ai_port: database down, no unpair warnings");

  // Protect's API did not answer, or answered something else.
  onvif::AiPortView down = view;
  down.aiports_status = 0;
  down.aiports_body.clear();
  check(onvif::json::parse(onvif::ai_port_json(down), &v) &&
            v.member("protect_api")->is_false() &&
            v.member("protect_api_status")->number == 0 &&
            v.member("ai_ports")->items.empty() &&
            v.member("paired")->items.size() == 2,
        "ai_port: Protect's API down, database list still shown");
  onvif::AiPortView missing = view;
  missing.aiports_status = 404;
  missing.aiports_body.clear();
  check(onvif::json::parse(onvif::ai_port_json(missing), &v) &&
            v.member("protect_api")->is_false() &&
            v.member("protect_api_status")->number == 404,
        "ai_port: HTTP status passed on");
  onvif::AiPortView junk = view;
  junk.aiports_body = "<html>";
  check(onvif::json::parse(onvif::ai_port_json(junk), &v) &&
            v.member("protect_api")->is_false(),
        "ai_port: an answer that is not a JSON array");
}

// A one-connection stand-in for Protect's local API on 127.0.0.1: it reads
// the request, then answers @p reply after @p delay_ms, or holds the
// connection until the client gives up when @p reply is empty.
class FakeProtect {
 public:
  FakeProtect(std::string reply, int delay_ms)
      : reply_(std::move(reply)), delay_ms_(delay_ms) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    ::bind(fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    ::listen(fd_, 1);
    ::getsockname(fd_, reinterpret_cast<struct sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~FakeProtect() {
    ::shutdown(fd_, SHUT_RDWR);
    thread_.join();
    ::close(fd_);
  }
  std::string url() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }

 private:
  void serve() {
    const int c = ::accept(fd_, nullptr, nullptr);
    if (c < 0) return;
    char buf[4096];
    ::recv(c, buf, sizeof(buf), 0);
    if (reply_.empty()) {
      while (::recv(c, buf, sizeof(buf), 0) > 0) {
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
      size_t off = 0;
      while (off < reply_.size()) {
        const ssize_t n = ::send(c, reply_.data() + off, reply_.size() - off,
                                 MSG_NOSIGNAL);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
      }
    }
    ::close(c);
  }
  std::string reply_;
  int delay_ms_;
  int fd_ = -1;
  uint16_t port_ = 0;
  std::thread thread_;
};

static std::string http_ok(const std::string& body) {
  return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
         "Content-Length: " + std::to_string(body.size()) +
         "\r\nConnection: close\r\n\r\n" + body;
}

// GET /api/ai_port against a Protect that answers, stalls, or answers too
// much: the admin server gives Protect's API at most 4 s in all and reads
// at most 2 MiB.
static void test_ai_port_protect_limits() {
  onvif::ProtectUserIdProvider user("test-user",
                                    temp_dir() + "/admin_ai_port_user_id");
  struct Case {
    const char* name;
    std::string reply;
    int delay_ms;
    long want_status;  // NOLINT(runtime/int)
  };
  const std::string big = "[" + std::string(3 * 1024 * 1024, ' ') + "]";
  const std::string near_cap = "[" + std::string(2 * 1024 * 1024 - 100, ' ') + "]";
  const Case cases[] = {
      {"answers", http_ok("[]"), 0, 200},
      {"answers just under 2 MiB", http_ok(near_cap), 0, 200},
      {"stalls", "", 0, 0},
      {"answers late", http_ok("[]"), 6000, 0},
      {"answers too much", http_ok(big), 0, 0},
  };
  for (const Case& c : cases) {
    FakeProtect protect(c.reply, c.delay_ms);
    onvif::AdminServer server;
    if (!server.start("9.9.9-test", "", 0, "/nonexistent/config.json",
                      unifi::DbConfig{}, protect.url(), &user)) {
      check(false, "ai_port limits: server starts");
      return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const std::string body = http_body(http_get(server.port(), "/api/ai_port"));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    server.stop();
    onvif::json::Value v;
    const bool ok = onvif::json::parse(body, &v) &&
                    v.member("protect_api_status") != nullptr &&
                    v.member("protect_api_status")->number == c.want_status;
    if (!ok) std::cerr << "ai_port limits (" << c.name << "): " << body << '\n';
    check(ok, "ai_port limits: Protect's answer status");
    if (ms >= 5500) {
      std::cerr << "ai_port limits (" << c.name << "): " << ms << " ms\n";
    }
    check(ms < 5500, "ai_port limits: within the time budget");
  }
}

int main() {
  test_camera_health_event_proxy();
  test_config_rejects_unknown_object_types();
  test_parse_aiport_unpairs();
  test_ai_port_json();
  test_ai_port_protect_limits();

  // Set up a channel file so /api/status has something to read.
  const std::string channel_path = temp_dir() + "/admin_server_test_channel";
  {
    std::ofstream f(channel_path);
    f << "rc\n";
  }

  onvif::AdminServer server;
  server.set_ai_port_patch_fn([] {
    return onvif::ai_port_patch_json(true, false, "removed");
  });
  const bool started = server.start("9.9.9-test", channel_path, 0);
  check(started, "server starts on ephemeral port");
  if (!started) {
    std::cerr << "PASS " << g_pass << " / FAIL " << g_fail << '\n';
    return 1;
  }

  const uint16_t port = server.port();
  check(port != 0, "port() returns the OS-assigned port");

  // GET / should return the embedded HTML admin page.
  {
    const std::string req =
        "GET / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n\r\n";
    const std::string resp = http_exchange(port, req);
    check(resp.find("HTTP/1.1 200") != std::string::npos,
          "GET / returns 200");
    check(resp.find("text/html") != std::string::npos,
          "GET / advertises text/html");
    check(resp.find("<title>onvif-recorder admin</title>") != std::string::npos,
          "GET / body contains admin title");
  }

  // GET /api/ai_port: the patch state from the provider; no Protect API
  // and no database here.
  {
    const std::string resp = http_get(port, "/api/ai_port");
    check(resp.find("HTTP/1.1 200") != std::string::npos,
          "GET /api/ai_port returns 200");
    onvif::json::Value v;
    check(onvif::json::parse(http_body(resp), &v) &&
              v.find({"patch", "outcome"}) != nullptr &&
              v.find({"patch", "outcome"})->is_string("removed") &&
              v.member("protect_api")->is_false(),
          "GET /api/ai_port reports the patch state");
    check(http_get(port, "/").find("id=\"aiport-patch\"") != std::string::npos,
          "admin page has the AI Port card");
  }

  // GET /api/status should return JSON with the version and channel.
  {
    const std::string req =
        "GET /api/status HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n\r\n";
    const std::string resp = http_exchange(port, req);
    check(resp.find("HTTP/1.1 200") != std::string::npos,
          "GET /api/status returns 200");
    check(resp.find("application/json") != std::string::npos,
          "GET /api/status advertises application/json");
    // Either the dpkg-query-derived value or the compile-time fallback.
    // In the test env dpkg-query misses so the fallback is our version_.
    check(resp.find("\"version\":") != std::string::npos,
          "status body has version key");
    // The channel file we wrote says "rc" — dpkg-query fallback path writes
    // the fallback string ctx.version ("9.9.9-test") so the channel comes
    // from the file we control.
    check(resp.find("\"channel\":\"rc\"") != std::string::npos,
          "status body reports channel=rc from our file");
  }

  // Unknown path should 404.
  {
    const std::string req =
        "GET /nope HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n\r\n";
    const std::string resp = http_exchange(port, req);
    check(resp.find("HTTP/1.1 404") != std::string::npos,
          "unknown GET path returns 404");
  }

  // GET /api/config returns the schema + entries array.
  {
    const std::string req =
        "GET /api/config HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n\r\n";
    const std::string resp = http_exchange(port, req);
    check(resp.find("HTTP/1.1 200") != std::string::npos,
          "GET /api/config returns 200");
    check(resp.find("\"entries\":[") != std::string::npos,
          "config response contains entries[]");
    // verbose, detect_override, msr_url all present in the schema (added
    // across v1.4.7 and v1.4.8).
    check(resp.find("\"name\":\"verbose\"") != std::string::npos,
          "schema contains verbose");
    check(resp.find("\"name\":\"detect_override\"") != std::string::npos,
          "schema contains detect_override");
    check(resp.find("\"name\":\"msr_url\"") != std::string::npos,
          "schema contains msr_url");
    check(resp.find("\"name\":\"backfill_apply\"") != std::string::npos,
          "schema contains backfill_apply");
  }

  // GET /api/camera_health: with no DB context the handler returns an
  // empty cameras array but still 200 (degraded, not error).
  {
    const std::string req =
        "GET /api/camera_health HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n\r\n";
    const std::string resp = http_exchange(port, req);
    check(resp.find("HTTP/1.1 200") != std::string::npos,
          "GET /api/camera_health returns 200 even without DB");
    check(resp.find("\"cameras\":[]") != std::string::npos,
          "camera_health returns empty array when DB absent");
    check(resp.find("\"now_ms\":") != std::string::npos,
          "camera_health includes now_ms timestamp");
  }

  // The page has the Share with Protect column, and the generic config
  // form leaves protect_event_proxy_cameras to its tickboxes.
  {
    const std::string page = http_body(http_get(port, "/"));
    check(page.find(">Share with Protect<") != std::string::npos,
          "camera health card has a Share with Protect column");
    check(page.find("if (e.name === 'protect_event_proxy_cameras') continue;") !=
              std::string::npos,
          "config form skips protect_event_proxy_cameras");
    check(page.find("colspan=\"8\"") == std::string::npos,
          "no camera health row still spans the old column count");
    // Each shared camera's status says where Protect's events come from:
    // through onvif-recorder while a pull point was pulled recently, else
    // directly from the camera, with the hub's reason.
    check(page.find("p.last_pull_age_s <= VIA_RECORDER_PULL_AGE_S") != std::string::npos,
          "share status: via onvif-recorder only while Protect pulls");
    check(page.find("s('direct (' + why + ')'") != std::string::npos &&
              page.find("direct('handed back: ' + handedBack)") != std::string::npos,
          "share status: direct, with the reason or hand-back");
  }

  // GET /api/event_proxy without a status provider reports sharing off.
  {
    const std::string resp = http_get(port, "/api/event_proxy");
    check(resp.find("HTTP/1.1 200") != std::string::npos,
          "GET /api/event_proxy returns 200 without a provider");
    check(resp.find("application/json") != std::string::npos,
          "GET /api/event_proxy advertises application/json");
    check(http_body(resp) == "{\"mode\":\"off\"}",
          "event_proxy without a provider is {\"mode\":\"off\"}");
  }

  // A provider set after start() is served as-is; an empty reply from it
  // still reads as off.
  const std::string proxy_json =
      "{\"mode\":\"serve\",\"port\":7892,\"bound\":true,"
      "\"patch\":\"applied\",\"protect_restart_pending\":false,"
      "\"hub\":{\"ready\":true,\"cameras\":[{\"key\":\"192.168.1.109\","
      "\"ip\":\"192.168.1.109\",\"mac\":\"F00000FDAED9\",\"proxied\":true,"
      "\"accepting\":true,\"pull_points\":[]}]}}";
  server.set_event_proxy_status_fn([] { return std::string(); });
  check(http_body(http_get(port, "/api/event_proxy")) == "{\"mode\":\"off\"}",
        "empty provider reply reads as {\"mode\":\"off\"}");
  server.set_event_proxy_status_fn([proxy_json] { return proxy_json; });
  check(http_body(http_get(port, "/api/event_proxy")) == proxy_json,
        "event_proxy returns the provider's JSON");

  // /api/status carries the local patches provider's JSON as
  // "local_patches", and leaves the key out without one or when it is
  // empty; the Status card renders it.
  {
    check(http_body(http_get(port, "/api/status")).find("local_patches") ==
              std::string::npos,
          "status without a local patches provider has no local_patches");
    server.set_local_patches_status_fn([] { return std::string(); });
    check(http_body(http_get(port, "/api/status")).find("local_patches") ==
              std::string::npos,
          "empty local patches reply leaves local_patches out");
    const std::string lp =
        "{\"path\":\"/data/onvif-recorder/local-patches.json\",\"error\":\"\","
        "\"entries\":[{\"name\":\"recording hook\",\"outcome\":\"applied\"}]}";
    server.set_local_patches_status_fn([lp] { return lp; });
    const std::string body = http_body(http_get(port, "/api/status"));
    check(body.find(",\"local_patches\":" + lp + "}") != std::string::npos &&
              body.rfind("{\"version\":", 0) == 0,
          "status carries the local patches JSON as its last key");
    check(http_body(http_get(port, "/")).find(
              "rows.push(['Local patches', localPatchesText(lp)]);") !=
              std::string::npos,
          "status card shows local patches");
  }

  // The diagnostic dump carries event_proxy.json, sanitised like the
  // other files.
  {
    const std::string resp = http_get(port, "/api/diagnostic_dump");
    check(resp.find("HTTP/1.1 200") != std::string::npos,
          "GET /api/diagnostic_dump returns 200");
    const std::string tgz = temp_dir() + "/admin_server_test_dump.tar.gz";
    check(write_text(tgz, http_body(resp)), "write dump archive");
    std::string ep;
    FILE* p = ::popen(("tar -xzOf " + tgz + " ./event_proxy.json 2>/dev/null")
                          .c_str(), "r");
    if (p != nullptr) {
      char buf[4096];
      size_t n;
      while ((n = std::fread(buf, 1, sizeof(buf), p)) > 0) ep.append(buf, n);
      ::pclose(p);
    }
    check(ep.find("\"mode\":\"serve\"") != std::string::npos,
          "dump contains event_proxy.json with the provider's status");
    check(ep.find("192.168.1.109") == std::string::npos,
          "dump's event_proxy.json has camera addresses redacted");
    check(ep.find("F00000FDAED9") == std::string::npos,
          "dump's event_proxy.json has camera MACs redacted");
    ::unlink(tgz.c_str());
  }

  server.stop();
  ::unlink(channel_path.c_str());

  // The thumbnail hook URL's query string (often a token) is redacted in
  // the diagnostic dump's config.json; other keys are untouched.
  {
    const std::string cfg =
        "{\"detect\":\"true\",\"thumbnail_hook_url\":"
        "\"https://hook.example/t?token=s3cret&x=1\",\"msr_url\":\"a?b\"}";
    const std::string out =
        onvif::redact_url_queries(cfg, {"thumbnail_hook_url"});
    check(out.find("s3cret") == std::string::npos,
          "redact_url_queries removes the hook token");
    check(out.find("\"https://hook.example/t?[REDACTED]\"") !=
              std::string::npos,
          "redact_url_queries keeps scheme, host and path");
    check(out.find("\"msr_url\":\"a?b\"") != std::string::npos,
          "redact_url_queries leaves other keys alone");
    check(onvif::redact_url_queries("{\"thumbnail_hook_url\":\"\"}",
                                    {"thumbnail_hook_url"}) ==
              "{\"thumbnail_hook_url\":\"\"}",
          "redact_url_queries handles an empty URL");
  }

  std::cerr << "PASS " << g_pass << " / FAIL " << g_fail << '\n';
  return g_fail == 0 ? 0 : 1;
}
