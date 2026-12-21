#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include <huxerui/file.h>
#include <huxerui/media_player.h>
#include <huxerui/resource.h>

namespace huxerui::alphavideo::detail {

/// Result of resolving an AlphaVideoSource's underlying media payload into a Lib-Media MediaSource plus optional
/// extracted VAP `vapc` or AlphaPlayer `config.json` metadata.
struct StagedMediaResult {
  std::optional<media::MediaSource> media_source;
  std::optional<std::string> extracted_metadata_json;
  std::string error;

  bool Succeeded() const noexcept { return media_source.has_value(); }
};

/// Manages content-addressed temporary files (or Web Blob URLs) for packaged RawResource / RawAsset MP4 inputs.
class ResourceStager final {
public:
  ResourceStager() = default;
  ~ResourceStager();
  ResourceStager(const ResourceStager&) = delete;
  ResourceStager& operator=(const ResourceStager&) = delete;

  /// Stages raw MP4 bytes into a playable MediaSource and scans them for an embedded `vapc` box.
  StagedMediaResult StageBytes(const Bytes& bytes, const std::optional<File>& temp_root);

private:
  std::mutex mutex_;
  std::unordered_map<std::uint64_t, std::string> staged_paths_;
};

} // namespace huxerui::alphavideo::detail
