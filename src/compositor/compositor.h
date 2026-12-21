#pragma once

#include <memory>
#include <optional>
#include <string>

#include <huxerui/alphavideo.h>
#include <huxerui/external_texture.h>
#include "compositor/layout_math.h"
#include "metadata/alpha_config_parser.h"

namespace huxerui::alphavideo::detail {

enum class CompositeStatus {
  /// A new premultiplied-alpha frame was published to `output`.
  Published,
  /// The source texture has no frame ready yet.
  NoFrame,
  /// The source frame was temporarily busy (e.g. Windows DXGI keyed mutex); retry briefly.
  BusyRetry,
  /// A fatal compositor/GPU failure occurred.
  Failed,
};

struct CompositeResult {
  CompositeStatus status = CompositeStatus::NoFrame;
  std::shared_ptr<ExternalTexture> output;
  std::optional<ResolvedCompositeParams> resolved;
  std::string error;
};

/// Platform-specific or test GPU/CPU alpha compositor transforming a packed source ExternalTexture into a
/// premultiplied-alpha output ExternalTexture.
class AlphaCompositor {
public:
  virtual ~AlphaCompositor() = default;

  /// Acquires the latest frame from `source`, resolves layout against the frame's physical dimensions, executes
  /// RGB+Alpha compositing, and publishes a premultiplied-alpha frame into the retained output ExternalTexture.
  virtual CompositeResult Composite(
      const ExternalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) = 0;

  /// Releases intermediate GPU/CPU buffers and finishes the current output texture mailbox without closing the device.
  virtual void Reset() noexcept = 0;
};

/// Creates the active platform GPU compositor (implemented once per target OS in `platform/<os>/src/`).
std::unique_ptr<AlphaCompositor> CreatePlatformCompositor();

} // namespace huxerui::alphavideo::detail
