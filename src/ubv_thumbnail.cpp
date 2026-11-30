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

#include "ubv_thumbnail.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace ubv {

// ---------------------------------------------------------------------------
// Record type and codec constants (logical, host-byte-order values)
// ---------------------------------------------------------------------------
static constexpr uint32_t TYPE_FILE_HEADER = 0xa00009a9u;
static constexpr uint32_t TYPE_META        = 0xa0da7e04u;
static constexpr uint32_t TYPE_JPEG        = 0xa04a709au;

static constexpr uint32_t CODEC_META       = 0xfd020000u;
static constexpr uint32_t CODEC_JPEG       = 0xfd020001u;

// Byte size of the fixed record header fields (type+codec+timestamp+len).
static constexpr uint32_t RECORD_HEADER_SIZE = 20u;

// ---------------------------------------------------------------------------
// Big-endian I/O helpers
// ---------------------------------------------------------------------------
static uint32_t be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16)
       | (static_cast<uint32_t>(p[2]) <<  8) |  static_cast<uint32_t>(p[3]);
}

static uint64_t be64(const uint8_t* p) {
  return (static_cast<uint64_t>(be32(p)) << 32) | static_cast<uint64_t>(be32(p + 4));
}

static void put_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint32_t>(v >> 24); p[1] = static_cast<uint32_t>(v >> 16);
  p[2] = static_cast<uint32_t>(v >>  8); p[3] = static_cast<uint32_t>(v);
}

static void put_be64(uint8_t* p, uint64_t v) {
  put_be32(p,     static_cast<uint32_t>(v >> 32));
  put_be32(p + 4, static_cast<uint32_t>(v));
}

// ---------------------------------------------------------------------------
// Read one complete record from @p in.
// Sets eof=true and returns OkStatus on clean EOF.
// Returns error Status on partial/corrupt data.
// Sets eof=false on successful read.
// ---------------------------------------------------------------------------
struct Record {
  uint32_t             type;
  uint32_t             codec;
  uint64_t             timestamp_ms;
  std::vector<uint8_t> payload;
};

static absl::Status read_record(std::ifstream& in, Record& out, bool& eof) {
  eof = false;
  uint8_t hdr[RECORD_HEADER_SIZE];
  if (!in.read(reinterpret_cast<char*>(hdr), RECORD_HEADER_SIZE)) {
    if (in.eof() && in.gcount() == 0) {
      eof = true;
      return absl::OkStatus();
    }
    return absl::InternalError("ubv: truncated record header");
  }

  out.type         = be32(hdr + 0);
  out.codec        = be32(hdr + 4);
  out.timestamp_ms = be64(hdr + 8);
  const uint32_t n = be32(hdr + 16);

  out.payload.resize(n);
  if (n > 0) {
    in.read(reinterpret_cast<char*>(out.payload.data()), n);
    if (in.gcount() < static_cast<std::streamsize>(n)) {
      // truncated at end of file -- stop cleanly
      eof = true;
      return absl::OkStatus();
    }
  }

  uint8_t trailer[4];
  if (!in.read(reinterpret_cast<char*>(trailer), 4))
    return absl::InternalError("ubv: truncated record trailer");

  const uint32_t back_ref = be32(trailer);
  if (back_ref == RECORD_HEADER_SIZE + n) {
    // Normal case: back_ref correctly encodes 20 + payload_len.
  } else if (back_ref == 0) {
    // Some JPEG records use back_ref=0 and are followed by a small number
    // of alignment/padding bytes before the next record's 0xa0 type marker.
    // Scan forward byte-by-byte until we find the next record start.
    uint8_t b;
    for (int limit = 16; limit > 0; --limit) {
      if (!in.read(reinterpret_cast<char*>(&b), 1)) break;
      if (b == 0xa0u) {
        in.seekg(-1, std::ios::cur);
        break;
      }
    }
  } else {
    return absl::InternalError(
      "ubv: unexpected back_ref " + std::to_string(back_ref)
      + " (expected " + std::to_string(RECORD_HEADER_SIZE + n) + ')');
  }

  return absl::OkStatus();
}

// ---------------------------------------------------------------------------
// Write one record to @p out.
// ---------------------------------------------------------------------------
static void write_record(std::ofstream& out,
                         uint32_t type, uint32_t codec, uint64_t ts,
                         const uint8_t* payload, uint32_t n) {
  uint8_t hdr[RECORD_HEADER_SIZE];
  put_be32(hdr + 0,  type);
  put_be32(hdr + 4,  codec);
  put_be64(hdr + 8,  ts);
  put_be32(hdr + 16, n);

  uint8_t trailer[4];
  put_be32(trailer, RECORD_HEADER_SIZE + n);

  out.write(reinterpret_cast<const char*>(hdr), RECORD_HEADER_SIZE);
  if (n > 0)
    out.write(reinterpret_cast<const char*>(payload), n);
  out.write(reinterpret_cast<const char*>(trailer), 4);
}

// ---------------------------------------------------------------------------
// decode -- extract all JPEG frames
// ---------------------------------------------------------------------------
absl::StatusOr<std::vector<Frame>> decode(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open())
    return absl::InternalError("ubv::decode: cannot open " + path);

  std::vector<Frame> frames;
  Record rec;
  bool eof = false;
  while (true) {
    absl::Status st = read_record(in, rec, eof);
    if (!st.ok()) return st;
    if (eof) break;
    if (rec.type != TYPE_JPEG) continue;
    if (rec.payload.size() < 2
        || rec.payload[0] != 0xff || rec.payload[1] != 0xd8)
      continue;  // not a real JPEG, skip
    frames.push_back({rec.timestamp_ms, std::move(rec.payload)});
  }
  return frames;
}

// ---------------------------------------------------------------------------
// decode_one -- find a single frame by timestamp
// ---------------------------------------------------------------------------
absl::StatusOr<Frame> decode_one(const std::string& path, uint64_t timestamp_ms) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open())
    return absl::InternalError("ubv::decode_one: cannot open " + path);

  Record rec;
  bool eof = false;
  while (true) {
    absl::Status st = read_record(in, rec, eof);
    if (!st.ok()) return st;
    if (eof) break;
    if (rec.type != TYPE_JPEG)             continue;
    if (rec.timestamp_ms != timestamp_ms)  continue;
    if (rec.payload.size() < 2
        || rec.payload[0] != 0xff || rec.payload[1] != 0xd8)
      continue;
    return Frame{rec.timestamp_ms, std::move(rec.payload)};
  }
  return absl::NotFoundError(
    "ubv::decode_one: no frame with timestamp "
    + std::to_string(timestamp_ms) + " in " + path);
}

// ---------------------------------------------------------------------------
// Metadata helpers
// ---------------------------------------------------------------------------

// Build the 8-byte META record payload: {seconds_be32, nanoseconds_be32}.
// This is the frame timestamp in struct-timespec format, matching the native
// Protect UBV convention.
static void build_meta_payload(uint8_t out[8], uint64_t timestamp_ms) {
  uint32_t sec  = static_cast<uint32_t>(timestamp_ms / 1000);
  uint32_t nsec = static_cast<uint32_t>((timestamp_ms % 1000) * 1000000);
  put_be32(out,     sec);
  put_be32(out + 4, nsec);
}

// Build the 32-byte FILE_HEADER payload.  Bytes 4-7 hold the write cursor
// (total bytes written after the file-header record).  All other bytes are
// zero, matching native Protect UBV files.
static void build_file_hdr_payload(uint8_t out[32], uint32_t data_size) {
  std::memset(out, 0, 32);
  put_be32(out + 4, data_size);
}

// Size of a serialised record: 20-byte header + payload + 4-byte trailer.
static uint32_t record_size(uint32_t payload_len) {
  return RECORD_HEADER_SIZE + payload_len + 4;
}

// ---------------------------------------------------------------------------
// encode -- write frames into a new UBV file
// ---------------------------------------------------------------------------
absl::Status encode(const std::string& path, const std::vector<Frame>& frames) {
  if (frames.empty())
    return absl::InvalidArgumentError("ubv::encode: no frames provided");

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open())
    return absl::InternalError("ubv::encode: cannot open " + path);

  const uint64_t first_ts = frames.front().timestamp_ms;

  // Compute total data size after the file-header record.
  uint32_t data_size = 0;
  for (const auto& f : frames) {
    data_size += record_size(8);  // META record (8-byte payload)
    data_size += record_size(static_cast<uint32_t>(f.jpeg.size()));
  }

  // File-header record with write-cursor in payload bytes 4-7.
  uint8_t file_hdr_payload[32];
  build_file_hdr_payload(file_hdr_payload, data_size);
  write_record(out, TYPE_FILE_HEADER, CODEC_META, first_ts,
               file_hdr_payload, sizeof(file_hdr_payload));

  // One [meta + JPEG] pair per frame.
  for (const auto& f : frames) {
    uint8_t meta[8];
    build_meta_payload(meta, f.timestamp_ms);
    write_record(out, TYPE_META, CODEC_META, f.timestamp_ms,
                 meta, sizeof(meta));
    write_record(out, TYPE_JPEG, CODEC_JPEG, f.timestamp_ms,
                 f.jpeg.data(), static_cast<uint32_t>(f.jpeg.size()));
  }

  if (!out.flush())
    return absl::InternalError("ubv::encode: write error on " + path);
  return absl::OkStatus();
}

// ---------------------------------------------------------------------------
// Update the file-header write-cursor in-place (payload bytes 4-7).
// ---------------------------------------------------------------------------
static void update_file_hdr_cursor(const std::string& path,
                                   uint32_t new_data_size) {
  // The write-cursor lives at offset 24 in the file:
  //   20 (record header) + 4 (first u32 of payload, always zero) = 24.
  std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
  if (!f.is_open()) return;
  uint8_t buf[4];
  put_be32(buf, new_data_size);
  f.seekp(24, std::ios::beg);
  f.write(reinterpret_cast<const char*>(buf), 4);
}

// ---------------------------------------------------------------------------
// inherit_parent_ownership -- match a new file/dir to Protect's video tree
// ---------------------------------------------------------------------------

// Make @p path (just created, or created as root by an older version) match
// Protect's video tree: the owner and group of its parent directory, and the
// parent's permission bits capped at 02775 for directories / 0664 for files.
//
// The recorder runs as root but writes into Protect's video tree, which belongs
// to Protect's own recorder (msr: user ms, group unifi-streaming on UniFi OS).
// A day directory created as root:root 0755 stops msr creating its recording
// files for that day ("Permission denied"), so cameras silently stop saving
// video while live view and detections keep working.
//
// Works on a descriptor opened with O_NOFOLLOW, so a symlink swapped into a
// writable directory can't redirect the chown to another file; a file with
// more than one hard link is left alone, since chowning it would hand its
// other names to the video tree's owner too.  The cap means a 0777/1777
// parent never makes thumbnails world-writable.  Best effort: if any call
// fails, the path keeps its current owner and mode.
static void inherit_parent_ownership(const std::string& raw_path, bool is_dir) {
  // A trailing slash makes rfind('/') point at the path itself, so a base
  // directory just created by set_ubv_dir() would inherit its own root-owned
  // mode instead of its parent's.
  std::string path = raw_path;
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  size_t slash = path.rfind('/');
  if (slash == std::string::npos || slash == 0) return;
  struct stat parent{};
  if (stat(path.substr(0, slash).c_str(), &parent) != 0) return;
  // O_NONBLOCK keeps a FIFO swapped in place of a new file from blocking
  // the recorder; it has no effect on the regular files and directories
  // this is called for.
  int fd = open(path.c_str(),
                O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
                    (is_dir ? O_DIRECTORY : 0));
  if (fd < 0) {
    LOG(WARNING) << "ubv: open failed for " << path << ": "
                 << std::strerror(errno);
    return;
  }
  struct stat st{};
  if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) == is_dir) {
    if (!is_dir && st.st_nlink > 1) {
      LOG(WARNING) << "ubv: " << path << " has more than one hard link; "
                   << "not changing its owner or mode";
    } else {
      // fchown before fchmod: fchown on a file clears its setuid/setgid bits.
      if (geteuid() == 0 &&
          (st.st_uid != parent.st_uid || st.st_gid != parent.st_gid) &&
          fchown(fd, parent.st_uid, parent.st_gid) != 0) {
        LOG(WARNING) << "ubv: fchown failed for " << path << ": "
                     << std::strerror(errno);
      }
      const mode_t mode = is_dir ? (parent.st_mode & 02775)
                                 : (parent.st_mode & 0664);
      if ((st.st_mode & 07777) != mode && fchmod(fd, mode) != 0) {
        LOG(WARNING) << "ubv: fchmod failed for " << path << ": "
                     << std::strerror(errno);
      }
    }
  }
  close(fd);
}

// ---------------------------------------------------------------------------
// append -- add one frame to an existing UBV file (create if new)
// ---------------------------------------------------------------------------
absl::Status append(const std::string& path, const Frame& frame) {
  // Determine whether the file already exists and has content.
  bool is_new = true;
  std::streamoff existing_size = 0;
  {
    std::ifstream probe(path, std::ios::binary | std::ios::ate);
    if (probe.is_open() && probe.tellg() > 0) {
      is_new = false;
      existing_size = probe.tellg();
    }
  }

  const uint32_t file_header_record = record_size(32);
  // A file shorter than its file-header record is truncated or is not a
  // UBV at all.  Rewriting it is the only way to produce a valid file;
  // appending would leave a cursor that underflows.
  if (!is_new && existing_size < file_header_record) {
    LOG(WARNING) << "ubv: " << path
                 << " is shorter than a UBV header; rewriting it";
    is_new = true;
    existing_size = 0;
  }

  const uint32_t jpeg_len = static_cast<uint32_t>(frame.jpeg.size());
  const uint32_t pair_size = record_size(8) + record_size(jpeg_len);

  uint8_t meta[8];
  build_meta_payload(meta, frame.timestamp_ms);

  if (is_new) {
    // Create file and write the file-header record first.
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
      return absl::InternalError("ubv::append: cannot create " + path);

    uint8_t file_hdr_payload[32];
    build_file_hdr_payload(file_hdr_payload, pair_size);
    write_record(out, TYPE_FILE_HEADER, CODEC_META, frame.timestamp_ms,
                 file_hdr_payload, sizeof(file_hdr_payload));
    write_record(out, TYPE_META, CODEC_META, frame.timestamp_ms,
                 meta, sizeof(meta));
    write_record(out, TYPE_JPEG, CODEC_JPEG, frame.timestamp_ms,
                 frame.jpeg.data(), jpeg_len);

    if (!out.flush())
      return absl::InternalError("ubv::append: write error on " + path);
    inherit_parent_ownership(path, /*is_dir=*/false);
  } else {
    // Append a meta + JPEG pair to the existing file.
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out.is_open())
      return absl::InternalError("ubv::append: cannot open for append " + path);

    write_record(out, TYPE_META, CODEC_META, frame.timestamp_ms,
                 meta, sizeof(meta));
    write_record(out, TYPE_JPEG, CODEC_JPEG, frame.timestamp_ms,
                 frame.jpeg.data(), jpeg_len);

    if (!out.flush())
      return absl::InternalError("ubv::append: write error on " + path);

    // Update the file-header write-cursor to reflect all data after the
    // file-header record.  The header record itself is excluded, and the
    // 32-bit field is saturated rather than wrapped.
    const uint64_t prev_cursor =
        static_cast<uint64_t>(existing_size) - file_header_record;
    const uint64_t cursor = prev_cursor + pair_size;
    const uint32_t new_cursor =
        cursor > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(cursor);
    update_file_hdr_cursor(path, new_cursor);
  }
  return absl::OkStatus();
}

// ---------------------------------------------------------------------------
// protect_path -- build native Protect UBV thumbnail path
// ---------------------------------------------------------------------------

// Recursive mkdir (like mkdir -p).
static void mkdirs(const std::string& path) {
  struct stat st{};
  if (stat(path.c_str(), &st) == 0) return;
  // Ensure parent exists.
  size_t slash = path.rfind('/');
  if (slash != std::string::npos && slash > 0)
    mkdirs(path.substr(0, slash));
  if (mkdir(path.c_str(), 0755) == 0)
    inherit_parent_ownership(path, /*is_dir=*/true);
}

void match_parent_ownership(const std::string& path, bool is_dir) {
  inherit_parent_ownership(path, is_dir);
}

std::string protect_path(const std::string& base_dir,
                         const std::string& mac,
                         uint64_t timestamp_ms) {
  // Compute YYYY/MM/DD from timestamp in the device's local timezone.
  // Protect's recorder (msr) names its day folders by local date; using
  // UTC here made the recorder open a different folder from msr for the
  // hours around local midnight and could create it as root:root.
  std::time_t sec = static_cast<std::time_t>(timestamp_ms / 1000);
  std::tm tm{};
  localtime_r(&sec, &tm);
  char date_buf[16];
  std::strftime(date_buf, sizeof(date_buf), "%Y/%m/%d", &tm);

  std::string dir = base_dir + "/" + date_buf;
  mkdirs(dir);

  // Repair date directories an earlier version created as root:root 0755,
  // which would otherwise keep Protect's recorder locked out of that day.
  // Only YYYY, YYYY/MM and YYYY/MM/DD: never base_dir or anything above it.
  if (geteuid() == 0) {
    const std::string date(date_buf);
    for (const std::string& d : {base_dir + "/" + date.substr(0, 4),
                                 base_dir + "/" + date.substr(0, 7), dir}) {
      struct stat st{};
      if (lstat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0)
        inherit_parent_ownership(d, /*is_dir=*/true);
    }
  }

  // Look for an existing file for this MAC in today's directory.
  std::string prefix = mac + "_0_thumbnails_";
  DIR* d = opendir(dir.c_str());
  if (d) {
    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr) {
      std::string name = entry->d_name;
      if (name.compare(0, prefix.size(), prefix) == 0 &&
          name.size() > 4 &&
          name.compare(name.size() - 4, 4, ".ubv") == 0) {
        closedir(d);
        return dir + "/" + name;
      }
    }
    closedir(d);
  }

  // No existing file -- create a new path.
  return dir + "/" + prefix + std::to_string(timestamp_ms) + ".ubv";
}

}  // namespace ubv
