#include "llm/context.hpp"
#include "util/file_kind.hpp"

#include <fstream>
#include <unordered_set>

namespace orgness::llm {
namespace {
constexpr size_t kMaxImageBytes = 10 * 1024 * 1024;
constexpr size_t kMaxImagesPerMessage = 4;

std::string Base64Encode(std::string_view bytes) {
  static constexpr char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= bytes.size()) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8) |
        static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 2]));
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back(kTab[(v >> 6) & 0x3F]);
    out.push_back(kTab[v & 0x3F]);
    i += 3;
  }
  const size_t rem = bytes.size() - i;
  if (rem == 1) {
    const uint32_t v =
        static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16;
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8);
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back(kTab[(v >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

bool IsSupportedVisionMime(std::string_view mime) {
  return mime == "image/png" || mime == "image/jpeg" || mime == "image/webp" ||
         mime == "image/gif";
}

void ExtractImageAttachments(std::string_view text,
                             const std::filesystem::path& session_dir,
                             const std::filesystem::path& fallback_dir,
                             std::vector<ImageAttachment>& out) {
  if (out.size() >= kMaxImagesPerMessage) {
    return;
  }
  bool in_block = false;
  std::unordered_set<std::string> seen_paths;
  size_t pos = 0;
  while (pos < text.size() && out.size() < kMaxImagesPerMessage) {
    const size_t nl = text.find('\n', pos);
    const std::string_view line =
        (nl == std::string_view::npos) ? text.substr(pos)
                                       : text.substr(pos, nl - pos);
    std::string_view trimmed = line;
    while (!trimmed.empty() &&
           (trimmed.front() == ' ' || trimmed.front() == '\t')) {
      trimmed.remove_prefix(1);
    }
    const std::string up = org::ToUpperAscii(trimmed);
    if (up.starts_with("#+BEGIN_")) {
      in_block = true;
    } else if (up.starts_with("#+END_")) {
      in_block = false;
    } else if (!in_block) {
      size_t i = 0;
      while (i + 7 < line.size() && out.size() < kMaxImagesPerMessage) {
        if (line[i] == '~' || line[i] == '=' || line[i] == '`') {
          const size_t close = line.find(line[i], i + 1);
          if (close != std::string_view::npos) {
            i = close + 1;
            continue;
          }
        }
        if (line[i] == '[' && line[i + 1] == '[') {
          const size_t close = line.find("]]", i + 2);
          if (close != std::string_view::npos) {
            std::string_view inner = line.substr(i + 2, close - (i + 2));
            if (const size_t split = inner.find("][");
                split != std::string_view::npos) {
              inner = inner.substr(0, split);
            }
            if (inner.starts_with("file:")) {
              const auto probe =
                  util::ProbeFileLink(inner, session_dir, fallback_dir);
              if (probe.kind == util::FileKind::Image &&
                  IsSupportedVisionMime(probe.mime)) {
                const std::string key = probe.path.string();
                std::error_code ec;
                const auto fsz = std::filesystem::file_size(probe.path, ec);
                if (!ec && fsz > 0 && fsz <= kMaxImageBytes &&
                    seen_paths.insert(key).second) {
                  std::ifstream in(probe.path, std::ios::binary);
                  std::string bytes(static_cast<size_t>(fsz), '\0');
                  if (in.read(bytes.data(), static_cast<std::streamsize>(fsz))) {
                    const std::string mime = util::DetectMimeFromBytes(bytes);
                    if (IsSupportedVisionMime(mime)) {
                      out.push_back({mime, Base64Encode(bytes)});
                    }
                  }
                }
              }
            }
            i = close + 2;
            continue;
          }
        }
        ++i;
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
}
}  // namespace

ContextResult BuildContext(const org::OrgDocument& doc,
                           std::string_view target_node_id,
                           const std::filesystem::path& session_dir,
                           const std::filesystem::path& fallback_dir,
                           bool merge_leaf_only,
                           bool include_org_tools_hint,
                           std::string_view extra_system_prompt) {
  return AssembleContext(doc, target_node_id, merge_leaf_only, include_org_tools_hint,
                         extra_system_prompt,
                         [&](std::string_view text, std::vector<ImageAttachment>& out) {
                           ExtractImageAttachments(text, session_dir, fallback_dir, out);
                         });
}

}  // namespace orgness::llm
