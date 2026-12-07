#pragma once

#include "core/catalog.h"

#include <dxgiformat.h>

namespace gowtex {

inline constexpr char kResourceArchiveOrigin[] = "Dead Nation";

struct LinearImage {
  std::uint32_t width{};
  std::uint32_t height{};
  std::uint32_t row_pitch{};
  DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
  std::vector<std::byte> data;
};

// Dead Nation resource archives (stream.dat/patch.dat): 64-byte aligned
// records with zlib payloads. Textures are GNF with GCN-tiled surfaces.
[[nodiscard]] bool is_resource_archive(const std::filesystem::path &path);
void scan_resource_archive(std::span<const std::byte> input,
                           WadScanResult &result);
[[nodiscard]] std::vector<std::byte>
inflate_payload(const TextureOccurrence &texture,
                std::span<const std::byte> archive);
[[nodiscard]] LinearImage gnf_mip(const TextureOccurrence &texture,
                                  std::span<const std::byte> payload,
                                  std::uint32_t face, std::uint32_t mip);
[[nodiscard]] std::vector<std::byte>
gnf_to_dds(const TextureOccurrence &texture,
           std::span<const std::byte> archive);

} // namespace gowtex
