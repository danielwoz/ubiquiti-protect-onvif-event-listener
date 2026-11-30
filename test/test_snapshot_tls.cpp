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

// Snapshot TLS verification test.
//
// Serves a JPEG over HTTPS with a self-signed certificate, then exercises
// onvif::FetchSnapshotForTesting() with verification on and off.  The
// verified fetch must fail before sending its request; the unverified one
// must return the body.  This covers the per-camera
// --camera_snapshot_insecure_tls path without a real camera.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "detection_recorder.hpp"

namespace {

std::string Runfile(const std::string& name) {
  const char* srcdir = std::getenv("TEST_SRCDIR");
  const char* workspace = std::getenv("TEST_WORKSPACE");
  if (srcdir && workspace)
    return std::string(srcdir) + "/" + workspace + "/test/" + name;
  return "test/" + name;  // manual run from the project root
}

class TlsServer {
 public:
  TlsServer(std::string cert, std::string key)
      : cert_(std::move(cert)), key_(std::move(key)) {}
  ~TlsServer() {
    if (thread_.joinable()) thread_.join();
    if (ctx_) SSL_CTX_free(ctx_);
  }

  bool Start(int connections) {
    ctx_ = SSL_CTX_new(TLS_server_method());
    if (!ctx_) return false;
    if (SSL_CTX_use_certificate_file(ctx_, cert_.c_str(),
                                     SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx_, key_.c_str(),
                                    SSL_FILETYPE_PEM) != 1) {
      return false;
    }
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;
    int on = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) ||
        listen(listen_fd_, 4)) {
      return false;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len))
      return false;
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this, connections] { Serve(connections); });
    return true;
  }

  int port() const { return port_; }
  void Join() {
    if (thread_.joinable()) thread_.join();
  }

 private:
  void Serve(int connections) {
    const std::string body = "\xff\xd8\xff\xe0 snapshot";
    const std::string response =
        "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body;
    for (int i = 0; i < connections; ++i) {
      const int fd = accept(listen_fd_, nullptr, nullptr);
      if (fd < 0) break;
      SSL* ssl = SSL_new(ctx_);
      if (ssl == nullptr) {
        close(fd);
        continue;
      }
      SSL_set_fd(ssl, fd);
      if (SSL_accept(ssl) == 1) {
        char buf[4096];
        // Read the request headers.  A client that rejected the certificate
        // closes before sending anything.
        int n = 0;
        while ((n = SSL_read(ssl, buf, sizeof(buf) - 1)) > 0) {
          buf[n] = '\0';
          if (std::strstr(buf, "\r\n\r\n") != nullptr) break;
        }
        SSL_write(ssl, response.data(), static_cast<int>(response.size()));
      }
      SSL_shutdown(ssl);
      SSL_free(ssl);
      close(fd);
    }
  }

  std::string cert_;
  std::string key_;
  SSL_CTX* ctx_ = nullptr;
  int listen_fd_ = -1;
  int port_ = 0;
  std::thread thread_;
};

int failures = 0;

void Check(bool condition, const std::string& what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

}  // namespace

int main() {
  SSL_library_init();
  SSL_load_error_strings();

  const std::string cert = Runfile("testdata/test_snapshot_cert.pem");
  const std::string key = Runfile("testdata/test_snapshot_key.pem");
  TlsServer server(cert, key);
  if (!server.Start(2)) {
    std::cerr << "FAIL: could not start the test HTTPS server\n";
    return 1;
  }
  const std::string url =
      "https://127.0.0.1:" + std::to_string(server.port()) + "/snapshot";

  const auto verified = onvif::FetchSnapshotForTesting(url, "", "", false);
  Check(verified.empty(), "self-signed certificate must fail verification");

  const auto insecure = onvif::FetchSnapshotForTesting(url, "", "", true);
  const std::string body = "\xff\xd8\xff\xe0 snapshot";
  Check(insecure.size() == body.size() &&
            std::string(insecure.begin(), insecure.end()) == body,
        "skipping TLS verification must return the snapshot body");

  server.Join();
  std::cout << (failures == 0 ? "PASS" : "FAIL") << ": snapshot TLS "
            << (failures == 0 ? "verification behaves as expected\n"
                              : "verification test failed\n");
  return failures == 0 ? 0 : 1;
}
