#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace gowtex {

inline constexpr wchar_t kDefaultInputPath[] =
    LR"(D:\GAMES\EMULATION\ISOs\PS4\CUSA01715\EXEC\WAD\PS4_LE)";

struct SupplementalCsvMetadata {
  std::string source_csv;
  std::string chunk_id;
  std::string type;
  std::string size;
  std::string debug_size;
  std::string comment;
  std::string texture_hash;
};

using SupplementalMetadataMap =
    std::unordered_map<std::string, SupplementalCsvMetadata>;

struct WadDescriptor {
  std::filesystem::path absolute_path;
  std::filesystem::path relative_path;
  std::uint64_t file_size{};
  std::string modified_utc;
  std::string origin;
};

struct TextureWrapperMetadata {
  std::uint16_t kind{};
  std::uint16_t flags{};
  std::string name;
  std::uint64_t unknown1{};
  std::uint64_t unknown2{};
  std::array<std::uint8_t, 76> raw{};
};

struct DdsMetadata {
  std::uint32_t header_size{};
  std::uint32_t flags{};
  std::uint32_t height{};
  std::uint32_t width{};
  std::uint32_t pitch_or_linear_size{};
  std::uint32_t depth{};
  std::uint32_t mipmap_count{};
  std::array<std::uint32_t, 11> reserved1{};
  std::uint32_t pixel_format_size{};
  std::uint32_t pixel_format_flags{};
  std::uint32_t fourcc{};
  std::uint32_t rgb_bit_count{};
  std::uint32_t r_mask{};
  std::uint32_t g_mask{};
  std::uint32_t b_mask{};
  std::uint32_t a_mask{};
  std::uint32_t caps{};
  std::uint32_t caps2{};
  std::uint32_t caps3{};
  std::uint32_t caps4{};
  std::uint32_t reserved2{};
  std::array<std::uint8_t, 128> raw{};
};

// GNF texture stored in a Dead Nation resource archive record.
struct GnfMetadata {
  bool present{};
  std::uint32_t compressed_size{};
  std::uint32_t raw_size{};
  std::uint32_t data_offset{}; // surface data offset in the inflated payload
  std::uint32_t data_format{}; // GCN IMG_DATA_FORMAT
  std::uint32_t num_format{};
  std::uint32_t tile_mode{};
  std::uint32_t type{}; // 9 = 2D, 11 = cube
  std::uint32_t pitch{};
  std::uint32_t base_level{};
  bool pow2_pad{};
  std::array<std::uint32_t, 8> tsharp{};
};

struct TextureOccurrence {
  std::string id;
  std::filesystem::path wad_absolute_path;
  std::filesystem::path wad_relative_path;
  std::uint64_t wad_file_size{};
  std::string wad_modified_utc;
  std::string origin;

  std::uint64_t chunk_index{};
  std::uint64_t chunk_offset{};
  std::uint64_t payload_offset{};
  std::uint64_t dds_offset{};
  std::uint32_t declared_size{};
  std::uint64_t dds_size{};
  std::uint64_t aligned_end_offset{};
  std::uint16_t chunk_type{};
  std::uint16_t chunk_subtype{};
  std::string name;

  TextureWrapperMetadata wrapper;
  DdsMetadata dds;
  GnfMetadata gnf;
  std::string format_name;
  std::uint32_t effective_mip_count{};
  std::uint32_t face_count{};
  std::uint64_t expected_dds_size{};
  bool valid{};
  std::string validation_message;
  std::size_t duplicate_count{1};
  std::string name_hash_a;
  std::string name_hash_b;
  SupplementalCsvMetadata supplemental;
  bool has_supplemental{};
};

struct WadScanResult {
  WadDescriptor wad;
  std::uint64_t chunk_count{};
  std::vector<TextureOccurrence> textures;
  std::vector<std::string> errors;
};

struct Catalog {
  std::filesystem::path root;
  std::vector<WadDescriptor> wads;
  std::vector<TextureOccurrence> textures;
  std::vector<std::string> errors;
  std::uint64_t chunk_count{};
};

class MappedFile {
public:
  explicit MappedFile(const std::filesystem::path &path);
  ~MappedFile();

  MappedFile(const MappedFile &) = delete;
  MappedFile &operator=(const MappedFile &) = delete;
  MappedFile(MappedFile &&) = delete;
  MappedFile &operator=(MappedFile &&) = delete;

  [[nodiscard]] std::span<const std::byte> bytes() const noexcept;
  [[nodiscard]] const std::filesystem::path &path() const noexcept;

private:
  std::filesystem::path path_;
  void *file_handle_{};
  void *mapping_handle_{};
  const std::byte *data_{};
  std::size_t size_{};
};

[[nodiscard]] std::vector<WadDescriptor>
enumerate_wads(const std::filesystem::path &root);
[[nodiscard]] SupplementalMetadataMap
load_supplemental_metadata(const std::filesystem::path &root);
[[nodiscard]] WadScanResult
scan_wad(const WadDescriptor &wad,
         const SupplementalMetadataMap &supplemental = {});
[[nodiscard]] Catalog scan_catalog(const std::filesystem::path &root);

[[nodiscard]] std::string dds_format_name(const DdsMetadata &dds);
[[nodiscard]] std::uint64_t
dds_mip_size(const DdsMetadata &dds, std::uint32_t width, std::uint32_t height);
[[nodiscard]] std::string bytes_to_hex(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::string normalized_key(std::string value);

} // namespace gowtex
