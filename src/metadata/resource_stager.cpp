#include "metadata/resource_stager.h"

#include "metadata/mp4_vapc_scanner.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#include <emscripten/val.h>
#endif

namespace huxerui::alphavideo::detail {

namespace {

std::uint64_t Fnv1a64(std::span<const std::byte> data) noexcept {
  std::uint64_t hash = 14695981039346656037ull;
  for (std::byte b : data) {
    hash ^= static_cast<std::uint8_t>(b);
    hash *= 1099511628211ull;
  }
  return hash;
}

std::string Hex64(std::uint64_t value) {
  std::ostringstream oss;
  oss << std::hex << std::setw(16) << std::setfill('0') << value;
  return oss.str();
}

#if defined(__EMSCRIPTEN__)
EM_JS(emscripten::EM_VAL, CreateBlobUrlForMp4, (const void* data, int size), {
  const copy = new Uint8Array(HEAPU8.subarray(data, data + size));
  const blob = new Blob([copy], {type: 'video/mp4'});
  return Emval.toHandle(URL.createObjectURL(blob));
});

EM_JS(void, RevokeBlobUrl, (const char* url), {
  try {
    URL.revokeObjectURL(UTF8ToString(url));
  } catch (_) {}
});
#endif

#if !defined(__EMSCRIPTEN__)
std::filesystem::path PathFromUtf8(std::string_view utf8) {
  return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}
#endif

} // namespace

ResourceStager::~ResourceStager() {
  std::lock_guard lock(mutex_);
  for (const auto& [hash, path] : staged_paths_) {
    (void)hash;
#if defined(__EMSCRIPTEN__)
    RevokeBlobUrl(path.c_str());
#else
    std::error_code ec;
    std::filesystem::remove(PathFromUtf8(path), ec);
#endif
  }
  staged_paths_.clear();
}

StagedMediaResult ResourceStager::StageBytes(const Bytes& bytes, const std::optional<File>& temp_root) {
  if (bytes.empty()) {
    return {std::nullopt, std::nullopt, "Alpha video raw resource payload is empty"};
  }

  std::optional<std::string> vapc_json;
  if (auto scanned = ScanMp4VapcBox(bytes); scanned.json) {
    vapc_json = std::move(scanned.json);
  }

  const std::uint64_t key = Fnv1a64(bytes) ^ (static_cast<std::uint64_t>(bytes.size()) * 0x9E3779B97F4A7C15ull);

#if defined(__EMSCRIPTEN__)
  (void)key;
  (void)temp_root;
  return {
      std::nullopt,
      std::move(vapc_json),
      "Staging RawResource/RawAsset bytes into Lib-Media MediaPlayer is unsupported on Web; "
      "use MediaHttpSource or FileReference instead",
  };
#else
  std::lock_guard lock(mutex_);
  if (auto found = staged_paths_.find(key); found != staged_paths_.end()) {
    std::error_code ec;
    if (std::filesystem::exists(PathFromUtf8(found->second), ec)) {
      return {media::MediaSource(File(found->second)), std::move(vapc_json), {}};
    }
    staged_paths_.erase(found);
  }

  std::error_code ec;
  std::filesystem::path dir = temp_root ? PathFromUtf8(temp_root->Path()) : std::filesystem::temp_directory_path(ec);
  if (ec || dir.empty()) {
    return {std::nullopt, std::nullopt, "Cannot determine temporary directory for alpha video resource staging"};
  }
  dir /= "huxerui_alphavideo_stage";
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return {std::nullopt, std::nullopt, "Cannot create temporary directory for alpha video resource staging"};
  }

  const std::filesystem::path target = dir / ("av_" + Hex64(key) + ".mp4");
  const std::filesystem::path tmp = dir / ("av_" + Hex64(key) + ".tmp");
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      return {std::nullopt, std::nullopt, "Cannot open temporary file for alpha video resource staging"};
    }
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
      return {std::nullopt, std::nullopt, "Failed while writing staged alpha video resource"};
    }
  }
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    std::filesystem::remove(target, ec);
    ec.clear();
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
      std::filesystem::remove(tmp, ec);
      return {std::nullopt, std::nullopt, "Failed to finalize staged alpha video resource"};
    }
  }

  const auto u8 = target.u8string();
  std::string utf8_path(reinterpret_cast<const char*>(u8.data()), u8.size());
  staged_paths_.emplace(key, utf8_path);
  return {media::MediaSource(File(utf8_path)), std::move(vapc_json), {}};
#endif
}

} // namespace huxerui::alphavideo::detail
