#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>

#include <huxerui/file.h>
#include <huxerui/stream.h>

namespace huxerui::alphavideo::detail {

/// Result of scanning an ISO-BMFF (MP4) byte sequence or stream for a top-level Tencent VAP `vapc` box.
struct VapcScanResult {
  /// UTF-8 JSON payload extracted from the `vapc` box when found.
  std::optional<std::string> json;
  /// Non-empty diagnostic message only when an I/O or malformed `vapc` box error occurred.
  std::string error;
};

VapcScanResult ScanMp4VapcBox(std::span<const std::byte> data);

VapcScanResult ScanMp4VapcBox(RandomAccessStream& stream);

VapcScanResult ScanMp4VapcBox(const File& file);

VapcScanResult ScanMp4VapcBox(const FileReference& reference);

} // namespace huxerui::alphavideo::detail
