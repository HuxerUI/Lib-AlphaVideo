#include "metadata/mp4_vapc_scanner.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace huxerui::alphavideo::detail {

namespace {

constexpr std::uint64_t kMaxVapcPayloadBytes = 4ull * 1024ull * 1024ull;
constexpr int kMaxTopLevelBoxes = 1024;

std::uint32_t ReadBe32(const std::byte* ptr) noexcept {
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(ptr[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(ptr[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(ptr[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<unsigned char>(ptr[3]));
}

std::uint64_t ReadBe64(const std::byte* ptr) noexcept {
  return (static_cast<std::uint64_t>(ReadBe32(ptr)) << 32) | static_cast<std::uint64_t>(ReadBe32(ptr + 4));
}

bool IsFourCc(const std::byte* ptr, const char (&fourcc)[5]) noexcept {
  return std::memcmp(ptr, fourcc, 4) == 0;
}

template <class ReadExact>
VapcScanResult ScanBoxes(std::uint64_t total_size, ReadExact&& read_exact) {
  std::uint64_t offset = 0;
  for (int box_index = 0; box_index < kMaxTopLevelBoxes && offset + 8 <= total_size; ++box_index) {
    std::array<std::byte, 8> header{};
    if (!read_exact(offset, header)) {
      return {{}, "Failed to read MP4 box header"};
    }
    const std::uint32_t size32 = ReadBe32(header.data());
    std::uint64_t header_size = 8;
    std::uint64_t box_size = size32;
    if (size32 == 1) {
      if (offset + 16 > total_size) {
        return {};
      }
      std::array<std::byte, 8> large{};
      if (!read_exact(offset + 8, large)) {
        return {{}, "Failed to read 64-bit MP4 box size"};
      }
      box_size = ReadBe64(large.data());
      header_size = 16;
    } else if (size32 == 0) {
      box_size = total_size - offset;
    }

    if (box_size < header_size || box_size > total_size - offset) {
      return {};
    }

    if (IsFourCc(header.data() + 4, "uuid")) {
      if (box_size < header_size + 16) {
        return {};
      }
    }

    if (IsFourCc(header.data() + 4, "vapc")) {
      const std::uint64_t payload_size = box_size - header_size;
      if (payload_size == 0 || payload_size > kMaxVapcPayloadBytes) {
        return {{}, "MP4 vapc box payload size is out of bounds"};
      }
      std::string payload(static_cast<std::size_t>(payload_size), '\0');
      std::span<std::byte> dst(reinterpret_cast<std::byte*>(payload.data()), payload.size());
      if (!read_exact(offset + header_size, dst)) {
        return {{}, "Failed to read MP4 vapc box payload"};
      }
      // Trim trailing NUL padding if authored by some VAP muxers.
      while (!payload.empty() && payload.back() == '\0') {
        payload.pop_back();
      }
      return {std::move(payload), {}};
    }

    offset += box_size;
  }
  return {};
}

} // namespace

VapcScanResult ScanMp4VapcBox(std::span<const std::byte> data) {
  return ScanBoxes(data.size(), [data](std::uint64_t offset, std::span<std::byte> dst) -> bool {
    if (offset > data.size() || dst.size() > data.size() - offset) {
      return false;
    }
    std::memcpy(dst.data(), data.data() + offset, dst.size());
    return true;
  });
}

VapcScanResult ScanMp4VapcBox(RandomAccessStream& stream) {
  auto size_result = stream.Size();
  if (!size_result.Succeeded() || !size_result.Value().has_value()) {
    return {};
  }
  const std::uint64_t total_size = *size_result.Value();
  return ScanBoxes(total_size, [&stream](std::uint64_t offset, std::span<std::byte> dst) -> bool {
    std::size_t filled = 0;
    while (filled < dst.size()) {
      auto read = stream.ReadAt(offset + filled, dst.subspan(filled));
      if (!read.Succeeded() || read.Value() == 0) {
        return false;
      }
      filled += read.Value();
    }
    return true;
  });
}

VapcScanResult ScanMp4VapcBox(const File& file) {
  auto opened = file.OpenRandomAccess(FileAccessMode::ReadOnly, FileOpenMode::OpenExisting);
  if (!opened.Succeeded()) {
    return {};
  }
  return ScanMp4VapcBox(opened.Value());
}

VapcScanResult ScanMp4VapcBox(const FileReference& reference) {
  auto opened = reference.OpenRandomAccess(FileAccessMode::ReadOnly, FileOpenMode::OpenExisting);
  if (!opened.Succeeded()) {
    return {};
  }
  return ScanMp4VapcBox(opened.Value());
}

} // namespace huxerui::alphavideo::detail
