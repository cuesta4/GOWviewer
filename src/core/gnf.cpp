#include "core/gnf.h"

#include <DirectXTex.h>
#include <zlib.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace gowtex {
namespace {

constexpr std::uint32_t kTileModeThin1dThin = 13;
constexpr std::uint32_t kImageTypeCube = 11;
constexpr std::size_t kGnfPrefix = 1 + 8 + 8 + 32; // flag, GNF header, contents, T#

struct Record {
  std::uint32_t ident, comp, raw, blocks, ident2;
  std::array<char, 4> magic;
  std::uint16_t version, deps, internal, next1;
  std::uint32_t next2;

  [[nodiscard]] std::uint64_t prefix() const {
    return 40u + (std::uint64_t{deps} + internal) * 4u +
           (std::uint64_t{next1} + next2) * 8u;
  }
};
static_assert(sizeof(Record) == 36);

Record read_record(const std::byte *data) {
  Record record;
  std::memcpy(&record, data, sizeof(record));
  return record;
}

bool plausible_first_record(const Record &record) {
  return record.ident == 0 && record.ident2 == 0 && record.blocks != 0 &&
         record.prefix() + record.comp <= record.blocks * 64ull &&
         std::ranges::all_of(record.magic,
                             [](char c) { return c >= 0x20 && c < 0x7f; });
}

struct FormatInfo {
  std::uint32_t block;
  std::uint32_t bytes;
  DXGI_FORMAT dxgi;
  const char *name;
};

const FormatInfo *format_info(std::uint32_t data_format) {
  static constexpr std::pair<std::uint32_t, FormatInfo> table[] = {
      {10, {1, 4, DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8"}},
      {35, {4, 8, DXGI_FORMAT_BC1_UNORM, "BC1"}},
      {36, {4, 16, DXGI_FORMAT_BC2_UNORM, "BC2"}},
      {37, {4, 16, DXGI_FORMAT_BC3_UNORM, "BC3"}},
      {38, {4, 8, DXGI_FORMAT_BC4_UNORM, "BC4"}},
      {39, {4, 16, DXGI_FORMAT_BC5_UNORM, "BC5"}},
      {40, {4, 16, DXGI_FORMAT_BC6H_UF16, "BC6H"}},
      {41, {4, 16, DXGI_FORMAT_BC7_UNORM, "BC7"}},
  };
  for (const auto &[format, info] : table) {
    if (format == data_format)
      return &info;
  }
  return nullptr;
}

// Element order inside an 8x8 non-displayable micro tile (x0 y0 x1 y1 x2 y2).
constexpr auto kMorton = [] {
  std::array<std::uint8_t, 64> table{};
  for (std::uint32_t y = 0; y < 8; ++y)
    for (std::uint32_t x = 0; x < 8; ++x)
      table[y * 8 + x] = static_cast<std::uint8_t>(
          (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 |
          (y & 4) << 3);
  return table;
}();

std::uint32_t blocks_of(std::uint32_t pixels, std::uint32_t block) {
  return (pixels + block - 1) / block;
}

std::uint32_t align8(std::uint32_t value) { return (value + 7u) & ~7u; }

std::uint32_t level_extent(std::uint32_t extent, std::uint32_t level, bool pow2) {
  const std::uint32_t value = std::max(1u, extent >> level);
  return pow2 ? std::bit_ceil(value) : value;
}

// Thin_1dThin: each level/slice is a row-major grid of 8x8-element micro tiles.
std::uint32_t tile_pitch(const TextureOccurrence &texture, const FormatInfo &f,
                         std::uint32_t mip) {
  return align8(blocks_of(level_extent(texture.dds.width,
                                       texture.gnf.base_level + mip,
                                       texture.gnf.pow2_pad),
                          f.block));
}

std::uint64_t slice_bytes(const TextureOccurrence &texture, const FormatInfo &f,
                          std::uint32_t mip) {
  const std::uint32_t rows = align8(blocks_of(
      level_extent(texture.dds.height, texture.gnf.base_level + mip,
                   texture.gnf.pow2_pad),
      f.block));
  return std::uint64_t{tile_pitch(texture, f, mip)} * rows * f.bytes;
}

// Levels are stored largest first, each holding all slices; pow2-padded
// cubemaps reserve 8 slices per level.
std::uint64_t surface_offset(const TextureOccurrence &texture,
                             const FormatInfo &f, std::uint32_t face,
                             std::uint32_t mip) {
  const std::uint32_t slices =
      texture.face_count == 6 ? (texture.gnf.pow2_pad ? 8u : 6u) : 1u;
  std::uint64_t offset = texture.gnf.data_offset;
  for (std::uint32_t level = 0; level < mip; ++level)
    offset += slice_bytes(texture, f, level) * slices;
  return offset + slice_bytes(texture, f, mip) * face;
}

bool inflate_prefix(std::span<const std::byte> source, std::byte *output,
                    std::size_t size) {
  z_stream stream{};
  stream.next_in = reinterpret_cast<Bytef *>(const_cast<std::byte *>(source.data()));
  stream.avail_in = static_cast<uInt>(source.size());
  stream.next_out = reinterpret_cast<Bytef *>(output);
  stream.avail_out = static_cast<uInt>(size);
  if (inflateInit(&stream) != Z_OK)
    return false;
  const int result = inflate(&stream, Z_SYNC_FLUSH);
  inflateEnd(&stream);
  return stream.avail_out == 0 && (result == Z_OK || result == Z_STREAM_END);
}

void parse_texture(std::span<const std::byte> input, std::uint64_t offset,
                   const Record &record, WadScanResult &result) {
  TextureOccurrence texture;
  const auto &wad = result.wad;
  texture.wad_absolute_path = wad.absolute_path;
  texture.wad_relative_path = wad.relative_path;
  texture.wad_file_size = wad.file_size;
  texture.wad_modified_utc = wad.modified_utc;
  texture.origin = wad.origin;
  texture.chunk_index = record.ident;
  texture.chunk_offset = offset;
  texture.payload_offset = offset + record.prefix();
  texture.dds_offset = texture.payload_offset;
  texture.dds_size = record.comp;
  texture.declared_size = record.raw;
  texture.aligned_end_offset = offset + record.blocks * 64ull;
  texture.name = "TEX_" + std::to_string(record.ident);
  const auto relative = wad.relative_path.generic_u8string();
  texture.id = std::string(reinterpret_cast<const char *>(relative.data()),
                           relative.size()) +
               ":" + std::to_string(record.ident);
  texture.face_count = 1;
  texture.effective_mip_count = 1;
  texture.format_name = "UNKNOWN";

  auto &gnf = texture.gnf;
  gnf.present = true;
  gnf.compressed_size = record.comp;
  gnf.raw_size = record.raw;

  std::array<std::byte, kGnfPrefix> header{};
  const auto payload = input.subspan(texture.payload_offset, record.comp);
  bool read = false;
  if (record.raw >= kGnfPrefix && record.comp == record.raw) {
    std::memcpy(header.data(), payload.data(), kGnfPrefix);
    read = true;
  } else if (record.raw >= kGnfPrefix) {
    read = inflate_prefix(payload, header.data(), kGnfPrefix);
  }
  if (!read || std::memcmp(header.data() + 1, "GNF ", 4) != 0) {
    texture.validation_message = "missing GNF header";
    result.textures.push_back(std::move(texture));
    return;
  }
  std::uint32_t contents{};
  std::memcpy(&contents, header.data() + 5, 4);
  std::memcpy(gnf.tsharp.data(), header.data() + 17, 32);
  const auto &w = gnf.tsharp;
  gnf.data_offset = 9 + contents;
  gnf.data_format = (w[1] >> 20) & 0x3f;
  gnf.num_format = (w[1] >> 26) & 0xf;
  gnf.base_level = (w[3] >> 12) & 0xf;
  gnf.tile_mode = (w[3] >> 20) & 0x1f;
  gnf.pow2_pad = ((w[3] >> 25) & 1) != 0;
  gnf.type = (w[3] >> 28) & 0xf;
  gnf.pitch = ((w[4] >> 13) & 0x3fff) + 1;

  texture.dds.width = (w[2] & 0x3fff) + 1;
  texture.dds.height = ((w[2] >> 14) & 0x3fff) + 1;
  texture.dds.depth = 1;
  texture.dds.mipmap_count =
      std::max(gnf.base_level, (w[3] >> 16) & 0xf) - gnf.base_level + 1;
  texture.effective_mip_count = texture.dds.mipmap_count;
  texture.face_count = gnf.type == kImageTypeCube ? 6u : 1u;

  const FormatInfo *f = format_info(gnf.data_format);
  if (f)
    texture.format_name = f->name;
  if (!f) {
    texture.validation_message =
        "unsupported GCN data format " + std::to_string(gnf.data_format);
  } else if (gnf.tile_mode != kTileModeThin1dThin) {
    texture.validation_message =
        "unsupported tile mode " + std::to_string(gnf.tile_mode);
  } else {
    const std::uint64_t end =
        surface_offset(texture, *f, 0, texture.effective_mip_count);
    texture.expected_dds_size = end - gnf.data_offset;
    texture.valid = gnf.data_offset <= record.raw && end <= record.raw;
    texture.validation_message =
        texture.valid ? "ok" : "GNF payload is shorter than calculated layout";
  }
  result.textures.push_back(std::move(texture));
}

} // namespace

bool is_resource_archive(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  std::array<std::byte, 40> header{};
  return input.read(reinterpret_cast<char *>(header.data()), header.size()) &&
         plausible_first_record(read_record(header.data()));
}

void scan_resource_archive(std::span<const std::byte> input,
                           WadScanResult &result) {
  std::uint64_t offset = 0;
  while (offset + 40u <= input.size()) {
    const Record record = read_record(input.data() + offset);
    const std::uint64_t span = record.blocks * 64ull;
    if (record.ident * 64ull != offset || record.ident2 != record.ident ||
        !record.blocks || record.prefix() + record.comp > span ||
        span > input.size() - offset) {
      result.errors.push_back("invalid resource record at offset " +
                              std::to_string(offset));
      break;
    }
    if (std::memcmp(record.magic.data(), " XET", 4) == 0)
      parse_texture(input, offset, record, result);
    ++result.chunk_count;
    offset += span;
  }
}

std::vector<std::byte> inflate_payload(const TextureOccurrence &texture,
                                       std::span<const std::byte> archive) {
  const auto &gnf = texture.gnf;
  if (texture.payload_offset > archive.size() ||
      gnf.compressed_size > archive.size() - texture.payload_offset) {
    throw std::runtime_error("resource payload is outside the archive");
  }
  const auto source = archive.subspan(texture.payload_offset, gnf.compressed_size);
  if (gnf.compressed_size == gnf.raw_size)
    return {source.begin(), source.end()};
  std::vector<std::byte> output(gnf.raw_size);
  uLongf size = gnf.raw_size;
  if (uncompress(reinterpret_cast<Bytef *>(output.data()), &size,
                 reinterpret_cast<const Bytef *>(source.data()),
                 gnf.compressed_size) != Z_OK ||
      size != gnf.raw_size) {
    throw std::runtime_error("zlib inflate failed");
  }
  return output;
}

LinearImage gnf_mip(const TextureOccurrence &texture,
                    std::span<const std::byte> payload, std::uint32_t face,
                    std::uint32_t mip) {
  const FormatInfo *f = format_info(texture.gnf.data_format);
  if (!f || texture.gnf.tile_mode != kTileModeThin1dThin)
    throw std::runtime_error(texture.validation_message);
  face = std::min(face, texture.face_count - 1u);
  mip = std::min(mip, texture.effective_mip_count - 1u);
  const std::uint64_t offset = surface_offset(texture, *f, face, mip);
  if (offset > payload.size() ||
      slice_bytes(texture, *f, mip) > payload.size() - offset)
    throw std::runtime_error("GNF surface exceeds payload");

  // BC images keep whole blocks so tiny mips remain valid D3D11 textures.
  const std::uint32_t level = texture.gnf.base_level + mip;
  const std::uint32_t columns =
      blocks_of(std::max(1u, texture.dds.width >> level), f->block);
  const std::uint32_t rows =
      blocks_of(std::max(1u, texture.dds.height >> level), f->block);
  LinearImage image{columns * f->block, rows * f->block, columns * f->bytes,
                    f->dxgi, {}};
  image.data.resize(std::size_t{image.row_pitch} * rows);

  const std::size_t tile_bytes = 64u * f->bytes;
  const std::size_t tile_row_bytes = (tile_pitch(texture, *f, mip) >> 3) * tile_bytes;
  const std::byte *source = payload.data() + offset;
  for (std::uint32_t y = 0; y < rows; ++y) {
    const std::byte *tiles = source + (y >> 3) * tile_row_bytes;
    const std::uint8_t *order = kMorton.data() + (y & 7u) * 8u;
    std::byte *destination = image.data.data() + std::size_t{y} * image.row_pitch;
    for (std::uint32_t x = 0; x < columns; ++x) {
      std::memcpy(destination + std::size_t{x} * f->bytes,
                  tiles + (x >> 3) * tile_bytes + order[x & 7u] * f->bytes,
                  f->bytes);
    }
  }
  return image;
}

std::vector<std::byte> gnf_to_dds(const TextureOccurrence &texture,
                                  std::span<const std::byte> archive) {
  const FormatInfo *f = format_info(texture.gnf.data_format);
  if (!f || !texture.valid)
    throw std::runtime_error(texture.validation_message);
  const auto payload = inflate_payload(texture, archive);
  const std::size_t width = std::max(1u, texture.dds.width >> texture.gnf.base_level);
  const std::size_t height = std::max(1u, texture.dds.height >> texture.gnf.base_level);
  DirectX::ScratchImage image;
  HRESULT result =
      texture.face_count == 6
          ? image.InitializeCube(f->dxgi, width, height, 1, texture.effective_mip_count)
          : image.Initialize2D(f->dxgi, width, height, 1, texture.effective_mip_count);
  if (FAILED(result))
    throw std::runtime_error("DirectXTex image allocation failed");
  for (std::uint32_t face = 0; face < texture.face_count; ++face) {
    for (std::uint32_t mip = 0; mip < texture.effective_mip_count; ++mip) {
      const auto level = gnf_mip(texture, payload, face, mip);
      const DirectX::Image *target = image.GetImage(mip, face, 0);
      const std::size_t rows = target->slicePitch / target->rowPitch;
      const std::size_t bytes = std::min<std::size_t>(target->rowPitch, level.row_pitch);
      for (std::size_t row = 0; row < rows; ++row) {
        std::memcpy(target->pixels + row * target->rowPitch,
                    level.data.data() + row * level.row_pitch, bytes);
      }
    }
  }
  DirectX::Blob blob;
  result = DirectX::SaveToDDSMemory(image.GetImages(), image.GetImageCount(),
                                    image.GetMetadata(), DirectX::DDS_FLAGS_NONE,
                                    blob);
  if (FAILED(result))
    throw std::runtime_error("DirectXTex DDS encoding failed");
  const auto *bytes = reinterpret_cast<const std::byte *>(blob.GetBufferPointer());
  return {bytes, bytes + blob.GetBufferSize()};
}

} // namespace gowtex
