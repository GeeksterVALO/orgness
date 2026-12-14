#include "util/checkpoints.hpp"

#include "org/document.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

namespace orgness::util {

namespace {

namespace fs = std::filesystem;

std::atomic<uint64_t> g_cp_seq{1};

constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

uint32_t Rotr(uint32_t x, uint32_t n) {
  return (x >> n) | (x << (32u - n));
}

std::string UtcTimestampNow() {
  const auto tt =
      std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc{};
#ifdef _WIN32
  ::gmtime_s(&utc, &tt);
#else
  ::gmtime_r(&tt, &utc);
#endif
  char buf[80];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                utc.tm_min, utc.tm_sec);
  return buf;
}

std::string MakeCheckpointId() {
  const uint64_t ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  const uint64_t seq = g_cp_seq.fetch_add(1, std::memory_order_relaxed);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "cp-%llx-%llu",
                static_cast<unsigned long long>(ms),
                static_cast<unsigned long long>(seq));
  return buf;
}

bool ReadFileAll(const fs::path& p, std::string& out) {
  std::ifstream in(p, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return true;
}

bool IsSafeCheckpointId(std::string_view id) {
  if (id.empty() || id.size() > 64) {
    return false;
  }
  for (char c : id) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '-' || c == '_')) {
      return false;
    }
  }
  return true;
}

}  // namespace

std::string Sha256Hex(std::string_view data) {
  std::array<uint32_t, 8> h = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };
  const uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8u;
  std::vector<uint8_t> msg(data.begin(), data.end());
  msg.push_back(0x80u);
  while ((msg.size() % 64u) != 56u) {
    msg.push_back(0u);
  }
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xffu));
  }

  std::array<uint32_t, 64> w{};
  for (size_t off = 0; off < msg.size(); off += 64) {
    for (size_t i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
             (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
             static_cast<uint32_t>(msg[off + i * 4 + 3]);
    }
    for (size_t i = 16; i < 64; ++i) {
      const uint32_t s0 =
          Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 =
          Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (size_t i = 0; i < 64; ++i) {
      const uint32_t s1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = hh + s1 + ch + kSha256K[i] + w[i];
      const uint32_t s0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }

  char hex[65];
  for (size_t i = 0; i < 8; ++i) {
    std::snprintf(hex + i * 8, 9, "%08x", h[i]);
  }
  return std::string(hex, 64);
}

fs::path CheckpointsDirForSession(const fs::path& session_path) {
  return org::ArtifactsDirForSession(session_path) / "checkpoints";
}

std::optional<std::string> SaveFileCheckpoint(
    const fs::path& session_path,
    std::string_view rel_path,
    bool existed_before,
    std::string_view before_bytes,
    std::string_view after_bytes,
    std::string* error_out) {
  if (session_path.empty() || rel_path.empty()) {
    return std::nullopt;
  }
  const std::string id = MakeCheckpointId();
  const fs::path dir = CheckpointsDirForSession(session_path) / id;
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    if (error_out) {
      *error_out = ec.message();
    }
    return std::nullopt;
  }
  if (existed_before) {
    const auto saved_blob =
        org::WriteFileAtomicSimple(dir / "before.blob", before_bytes);
    if (saved_blob.status != org::SaveStatus::Ok) {
      if (error_out) {
        *error_out = saved_blob.error;
      }
      return std::nullopt;
    }
  }
  nlohmann::json meta = {
      {"id", id},
      {"rel_path", std::string(rel_path)},
      {"existed_before", existed_before},
      {"sha256_before", existed_before ? Sha256Hex(before_bytes) : ""},
      {"sha256_after", Sha256Hex(after_bytes)},
      {"timestamp", UtcTimestampNow()},
  };
  const auto saved_meta =
      org::WriteFileAtomicSimple(dir / "meta.json", meta.dump(2) + "\n");
  if (saved_meta.status != org::SaveStatus::Ok) {
    if (error_out) {
      *error_out = saved_meta.error;
    }
    return std::nullopt;
  }
  return id;
}

std::optional<CheckpointMeta> LoadFileCheckpointMeta(
    const fs::path& session_path,
    std::string_view checkpoint_id) {
  if (session_path.empty() || !IsSafeCheckpointId(checkpoint_id)) {
    return std::nullopt;
  }
  const fs::path meta_path =
      CheckpointsDirForSession(session_path) / std::string(checkpoint_id) /
      "meta.json";
  std::string raw;
  if (!ReadFileAll(meta_path, raw)) {
    return std::nullopt;
  }
  const auto j = nlohmann::json::parse(raw, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    return std::nullopt;
  }
  CheckpointMeta m;
  m.id = j.value("id", std::string(checkpoint_id));
  m.rel_path = j.value("rel_path", std::string{});
  m.existed_before = j.value("existed_before", false);
  m.sha256_before = j.value("sha256_before", std::string{});
  m.sha256_after = j.value("sha256_after", std::string{});
  m.timestamp = j.value("timestamp", std::string{});
  if (m.rel_path.empty()) {
    return std::nullopt;
  }
  return m;
}

RevertResult RevertFileCheckpoint(const fs::path& session_path,
                                  const fs::path& workspace_dir,
                                  std::string_view checkpoint_id,
                                  bool force) {
  const auto meta = LoadFileCheckpointMeta(session_path, checkpoint_id);
  if (!meta.has_value()) {
    return {RevertResult::Status::Missing, {}, "checkpoint not found"};
  }
  std::error_code ec;
  const fs::path ws_canon = fs::weakly_canonical(workspace_dir, ec);
  if (ec || ws_canon.empty()) {
    return {RevertResult::Status::Error, meta->rel_path,
            "invalid workspace directory"};
  }
  const fs::path target = (ws_canon / meta->rel_path).lexically_normal();
  const fs::path rel_check = target.lexically_relative(ws_canon);
  if (rel_check.empty() || rel_check.generic_string().starts_with("..")) {
    return {RevertResult::Status::Error, meta->rel_path,
            "checkpoint path escapes workspace"};
  }

  if (!force) {
    const bool exists_now = fs::exists(target, ec);
    if (!exists_now) {
      return {RevertResult::Status::Conflict, meta->rel_path,
              "file was deleted after model edit"};
    }
    std::string cur_bytes;
    if (!ReadFileAll(target, cur_bytes)) {
      return {RevertResult::Status::Error, meta->rel_path,
              "cannot read current file"};
    }
    if (!meta->sha256_after.empty() &&
        Sha256Hex(cur_bytes) != meta->sha256_after) {
      return {RevertResult::Status::Conflict, meta->rel_path,
              "file was modified after model edit"};
    }
  }

  if (!meta->existed_before) {
    fs::remove(target, ec);
    if (ec) {
      return {RevertResult::Status::Error, meta->rel_path,
              "failed to delete created file: " + ec.message()};
    }
    return {RevertResult::Status::Ok, meta->rel_path, "deleted " + meta->rel_path};
  }

  const fs::path blob_path =
      CheckpointsDirForSession(session_path) / meta->id / "before.blob";
  std::string before_bytes;
  if (!ReadFileAll(blob_path, before_bytes)) {
    return {RevertResult::Status::Missing, meta->rel_path,
            "checkpoint snapshot blob missing"};
  }
  if (!target.parent_path().empty()) {
    fs::create_directories(target.parent_path(), ec);
  }
  const auto saved = org::WriteFileAtomicSimple(target, before_bytes);
  if (saved.status != org::SaveStatus::Ok) {
    return {RevertResult::Status::Error, meta->rel_path, saved.error};
  }
  return {RevertResult::Status::Ok, meta->rel_path,
          "restored " + meta->rel_path};
}

}  // namespace orgness::util
